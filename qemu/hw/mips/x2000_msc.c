/*
 * Ingenic X2000E: the MSC controllers (eMMC, SD, SDIO).  They follow the SD host controller
 * standard; this adds what Ingenic's boot loaders rely on beyond QEMU's standard model:
 *
 *  - a "stop at block gap" request while no transfer runs ends with "transfer complete"
 *    (the loader's read routine asks for it after every read and waits for the flag);
 *  - "auto CMD23" (the kernel's driver uses it for every multi-block transfer);
 *  - erase commands, which QEMU's eMMC lacks (mke2fs and the kernel's discard use them);
 *  - the card answers a stop command (CMD12) in every state, as real eMMCs do; QEMU's card
 *    stays silent outside a transfer, and the loader would wait a second each time.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "system/block-backend.h"
#include "hw/sd/sd.h"
#include "hw/sd/sdhci.h"
#include "x2000.h"

#define NIS_CMDCMP      0x0001
#define NIS_TRSCMP      0x0002
#define NIS_ERR         0x8000
#define EIS_CMDTIMEOUT  0x0001
#define REG_TRNMOD      0x0c
#define REG_CMD         0x0e
#define REG_BLKGAP      0x2a
#define TRNS_ACMD23     0x0008
#define PRNSTS_DOING    0x0300      /* a read or a write is under way */

static const MemoryRegionOps *sdhci_ops;

static uint64_t x2000_msc_read(void *opaque, hwaddr addr, unsigned size)
{
    return sdhci_ops->read(opaque, addr, size);
}

static void x2000_msc_irq(SDHCIState *s)
{
    if (s->norintsts & s->norintstsen & NIS_ERR) {
        s->norintsts |= NIS_ERR;
    }
    qemu_set_irq(s->irq, (s->norintsts & s->norintsigen) || (s->errintsts & s->errintsigen));
}

/* Erase (CMD35, CMD36, CMD38): QEMU's eMMC has none; the range reads as zeros afterwards. */
static bool x2000_msc_erase(SDHCIState *s, unsigned cmd)
{
    X2000State *m = X2000_MACHINE(qdev_get_machine());

    if (s != m->msc[0] || !m->emmc || (cmd != 35 && cmd != 36 && cmd != 38)) {
        return false;
    }
    if (cmd == 35) {
        m->erase_start = s->argument;
    } else if (cmd == 36) {
        m->erase_end = s->argument;
    } else if (m->erase_end >= m->erase_start) {
        blk_pwrite_zeroes(m->emmc, (int64_t)m->erase_start * 512,
                          ((int64_t)m->erase_end - m->erase_start + 1) * 512, BDRV_REQ_MAY_UNMAP);
    }
    s->rspreg[0] = 0x00000900;
    s->norintsts |= NIS_CMDCMP | (cmd == 38 ? NIS_TRSCMP : 0);
    x2000_msc_irq(s);
    return true;
}

static void x2000_msc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SDHCIState *s = opaque;
    bool idle = !(s->prnsts & PRNSTS_DOING);
    bool is_cmd = addr <= REG_CMD + 1 && addr + size > REG_CMD + 1;
    X2000State *m = X2000_MACHINE(qdev_get_machine());
    unsigned trnmod = 0;
    int i;
    unsigned cmd = is_cmd ? (val >> ((REG_CMD + 1 - addr) * 8)) & 0x3f : 0;

    if (is_cmd && x2000_msc_erase(s, cmd)) {
        return;
    }
    /* "auto CMD23": the host sends the block count (kept in the first register) before a multi-block command */
    /* QEMU's controller drops the "auto CMD23" bit of the transfer mode: keep it here */
    if (addr <= REG_TRNMOD && addr + size > REG_TRNMOD) {
        trnmod = val >> ((REG_TRNMOD - addr) * 8);
        for (i = 0; i < 3; i++) {
            if (m->msc[i] == s) {
                m->msc_acmd23[i] = trnmod & TRNS_ACMD23;
            }
        }
    }
    for (i = 0; i < 3; i++) {
        if (m->msc[i] == s && m->msc_acmd23[i]) {
            trnmod |= TRNS_ACMD23;
        }
    }
    if (is_cmd && (trnmod & TRNS_ACMD23) && (cmd == 18 || cmd == 25)) {
        SDRequest req = { .cmd = 23, .arg = s->sdmasysad };
        uint8_t resp[16];

        sdbus_do_command(&s->sdbus, &req, resp, sizeof(resp));
    }
    sdhci_ops->write(opaque, addr, val, size);
    if (addr <= REG_BLKGAP && addr + size > REG_BLKGAP && idle &&
        (val >> ((REG_BLKGAP - addr) * 8)) & 1) {
        s->norintsts |= NIS_TRSCMP;
        x2000_msc_irq(s);
    }
    if (is_cmd && cmd == 12 && (s->errintsts & EIS_CMDTIMEOUT)) {
        s->errintsts &= ~EIS_CMDTIMEOUT;
        if (!s->errintsts) {
            s->norintsts &= ~NIS_ERR;
        }
        s->norintsts |= NIS_CMDCMP | NIS_TRSCMP;
        s->rspreg[0] = 0x00000900;              /* ready for data, state: transfer */
        x2000_msc_irq(s);
    }
}

static const MemoryRegionOps x2000_msc_ops = {
    .read = x2000_msc_read,
    .write = x2000_msc_write,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = false },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void x2000_msc_init(Object *obj)
{
    SDHCIState *s = SYSBUS_SDHCI(obj);

    sdhci_ops = s->io_ops;
    s->io_ops = &x2000_msc_ops;
}

static const TypeInfo x2000_msc_types[] = {
    {
        .name = TYPE_X2000_MSC,
        .parent = TYPE_SYSBUS_SDHCI,
        .instance_init = x2000_msc_init,
    },
};

DEFINE_TYPES(x2000_msc_types)
