/*
 * The SPI controller of Allwinner's T113 (sun8iw20; "sun8i-spi", the same block on the D1,
 * H6 and others) and a SPI-NAND flash chip on its first chip select: the storage of the
 * printers that start from NAND (Creality K3, mBox, SPARKX i8).
 *
 * Both as far as the two drivers of that path go: U-Boot 2018's own SPI code for the NAND
 * (drivers/mtd/awnand/spinand/physic/spic_op.c) and the vendor kernel's spi-sunxi.c under
 * aw_spinand.  Written from those sources and from the study of the K3's binaries,
 * ~/scribbler-work/src/k3-board.md sections b.2 to b.5.
 *
 * The controller.  Registers (others keep what is written):
 *   0x04 GCR   bit 31: reset (clears itself; empties both FIFOs, ends a burst)
 *   0x08 TCR   bit 31 XCH: start a burst, reads 1 until it is through; bit 8 DHB: what comes
 *              in while the transmit part goes out is thrown away; bit 6: the select line is
 *              the program's (1) or the controller's (0); bit 7: the line's level when it is
 *              the program's
 *   0x10 IER   which bits of ISR interrupt
 *   0x14 ISR   bit 12: a burst is through (cleared by writing it); bits 0-2, 4-6: how full
 *              the FIFOs are now; bits 8-11, the FIFO errors, never happen here
 *   0x18 FCR   bits 15, 31: empty a FIFO (clear themselves); bit 8, 24: the receive, the
 *              transmit FIFO asks the DMA controller
 *   0x1c FSR   bytes in the receive FIFO (bits 0-7) and the transmit FIFO (16-23)
 *   0x30 MBC   bytes of the whole burst; reads 0 when it is through
 *   0x34 MTC   of those, to transmit
 *   0x38 BCC   bits 24-27: bytes after the transmit part during which nothing is taken in
 *   0x200 TXD  a byte into the transmit FIFO; 0x300 RXD a byte out of the receive FIFO
 * A burst: MTC bytes go out as they come into the transmit FIFO, then MBC - MTC - dummies
 * come in, into the receive FIFO (64 bytes; a full one holds the burst up).  With the
 * select line the controller's, the chip is selected for just the burst; with it the
 * program's, from bit 7 going low until it goes high - a command to the chip ends when the
 * line lets go.  The lines' number (1, 2 or 4) and the clock make no difference here.
 *
 * The flash chip: a GigaDevice GD5F2GM7UEYIG (ID c8 92; 2048 blocks of 64 pages of 2048 + 64
 * bytes, 256 MiB) - one both drivers' tables have, with nothing special about it.  Commands:
 *   ff          reset
 *   9f          read ID: after one more byte, c8 92 (and so on, repeating)
 *   0f rr       read a register; 1f rr vv write it.  a0 block protection, b0 configuration
 *               (bit 0 four lines, bit 4 ECC), c0 status (bit 0 busy - never; bit 1 write
 *               enabled; bits 2, 3 erase, program failed and 4, 5 ECC result - never), d0
 *   06, 04      write enable, disable
 *   13 a a a    page a into the page register (data and spare bytes)
 *   03 0b 3b 6b eb, column (2 bytes), one more byte: read the page register from there
 *   02 32, column (2), data: the page register all ff, then the data from the column on;
 *   84 34       the same without the ff
 *   10 a a a    program the page register into page a: bits can only go from 1 to 0
 *   d8 a a a    erase the block that page a is in
 * Its error correction is its own affair: bytes are kept as written and it never reports an
 * error.  Nothing takes time: "busy" is never seen.
 *
 * Inferred, not from the drivers' sources: the registers' values after power-on (a0 = 0x38,
 * b0 = 0x10, from GigaDevice's data sheets as remembered - the drivers write both before
 * relying on them); that reset leaves the registers alone; that the ID repeats; what a read
 * beyond the page register gives (ff).  Write enable and block protection are kept but not
 * enforced (the drivers always enable and unprotect first).
 *
 * The chip's contents are a drive ("-drive if=mtd,file=FILE,format=raw"): page after page,
 * 2048 data bytes and then the 64 spare bytes, every byte inverted - so that erased flash is
 * zeroes and the file mostly holes.  Not in saved states.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/block-backend.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "t113_dma.h"
#include "t113_spi.h"

#define NAND_PAGE       2048
#define NAND_SPARE      64
#define NAND_RAW        (NAND_PAGE + NAND_SPARE)
#define NAND_PER_BLOCK  64
#define NAND_BLOCKS     2048
#define NAND_PAGES      (NAND_BLOCKS * NAND_PER_BLOCK)

#define TYPE_T113_SPI_NAND "t113-spi-nand"
OBJECT_DECLARE_SIMPLE_TYPE(SpiNand, T113_SPI_NAND)

struct SpiNand {
    DeviceState parent_obj;
    BlockBackend *blk;
    uint8_t id[2];
    uint8_t feature[256];
    bool write_enabled;
    /* the command being received */
    uint8_t cmd;
    unsigned n;                 /* bytes of it so far, the command's own included */
    uint32_t addr;
    bool cleared;
    uint8_t page[NAND_RAW];
    bool debug;
};

static void nand_load(SpiNand *c, uint32_t page)
{
    int i;

    if (page >= NAND_PAGES || blk_pread(c->blk, (int64_t)page * NAND_RAW, NAND_RAW, c->page, 0) < 0) {
        memset(c->page, 0xff, NAND_RAW);
        return;
    }
    for (i = 0; i < NAND_RAW; i++) {
        c->page[i] = ~c->page[i];
    }
}

static void nand_program(SpiNand *c, uint32_t page)
{
    uint8_t now[NAND_RAW];
    int i;

    if (page >= NAND_PAGES || blk_pread(c->blk, (int64_t)page * NAND_RAW, NAND_RAW, now, 0) < 0) {
        return;
    }
    for (i = 0; i < NAND_RAW; i++) {
        now[i] |= (uint8_t)~c->page[i];     /* as kept, inverted: a bit can only be set */
    }
    if (blk_pwrite(c->blk, (int64_t)page * NAND_RAW, NAND_RAW, now, 0) < 0) {
        error_report("t113-spi-nand: cannot write the flash chip's file");
    }
}

static void nand_erase(SpiNand *c, uint32_t page)
{
    uint32_t first = page / NAND_PER_BLOCK * NAND_PER_BLOCK;

    if (first >= NAND_PAGES) {
        return;
    }
    if (blk_pwrite_zeroes(c->blk, (int64_t)first * NAND_RAW, (int64_t)NAND_PER_BLOCK * NAND_RAW, BDRV_REQ_MAY_UNMAP) < 0) {
        error_report("t113-spi-nand: cannot write the flash chip's file");
    }
}

static void nand_deselect(SpiNand *c)
{
    if (c->debug && c->n) {
        fprintf(stderr, "nand: %02x addr %06x, %u bytes\n", c->cmd, c->addr, c->n);
    }
    c->n = 0;
    c->cmd = 0;
}

/* one byte to the chip, and the one that comes back meanwhile */
static uint8_t nand_byte(SpiNand *c, uint8_t out)
{
    unsigned n = c->n++;
    uint8_t in = 0xff;

    if (n == 0) {
        c->cmd = out;
        c->addr = 0;
        c->cleared = false;
        switch (out) {
        case 0xff:
            c->write_enabled = false;
            break;
        case 0x06:
            c->write_enabled = true;
            break;
        case 0x04:
            c->write_enabled = false;
            break;
        }
        return in;
    }
    switch (c->cmd) {
    case 0x9f:
        /* the byte after the command is not answered (the driver's first try, without it, fails and it tries again) */
        if (n >= 2) {
            in = c->id[n % 2];
        } else {
            in = 0;
        }
        break;
    case 0x0f:
        if (n == 1) {
            c->addr = out;
        } else {
            in = c->feature[c->addr & 0xff];
            if ((c->addr & 0xff) == 0xc0) {
                in = c->write_enabled ? 2 : 0;
            }
        }
        break;
    case 0x1f:
        if (n == 1) {
            c->addr = out;
        } else if (n == 2 && (c->addr & 0xff) != 0xc0) {
            c->feature[c->addr & 0xff] = out;
        }
        break;
    case 0x13: case 0x10: case 0xd8:
        if (n <= 3) {
            c->addr = c->addr << 8 | out;
        }
        if (n == 3) {
            if (c->cmd == 0x13) {
                nand_load(c, c->addr);
            } else if (c->cmd == 0x10) {
                nand_program(c, c->addr);
                c->write_enabled = false;
            } else {
                nand_erase(c, c->addr);
                c->write_enabled = false;
            }
        }
        break;
    case 0x03: case 0x0b: case 0x3b: case 0x6b: case 0xeb:
        if (n <= 2) {
            c->addr = c->addr << 8 | out;
        } else if (n >= 4) {
            uint32_t at = (c->addr & 0xfff) + (n - 4);

            in = at < NAND_RAW ? c->page[at] : 0xff;
        }
        break;
    case 0x02: case 0x32: case 0x84: case 0x34:
        if (n <= 2) {
            c->addr = c->addr << 8 | out;
        } else {
            uint32_t at = (c->addr & 0xfff) + (n - 3);

            if (!c->cleared && (c->cmd == 0x02 || c->cmd == 0x32)) {
                memset(c->page, 0xff, NAND_RAW);
            }
            c->cleared = true;
            if (at < NAND_RAW) {
                c->page[at] = out;
            }
        }
        break;
    }
    return in;
}

/* ---- the controller ---- */

#define SPI_GCR         0x04
#define SPI_TCR         0x08
#define SPI_IER         0x10
#define SPI_ISR         0x14
#define SPI_FCR         0x18
#define SPI_FSR         0x1c
#define SPI_MBC         0x30
#define SPI_MTC         0x34
#define SPI_BCC         0x38
#define SPI_TXD         0x200
#define SPI_RXD         0x300

#define TCR_SS_OWNER    BIT(6)
#define TCR_SS_LEVEL    BIT(7)
#define TCR_DHB         BIT(8)
#define TCR_XCH         BIT(31)
#define ISR_TC          BIT(12)
#define FCR_RX_DRQ      BIT(8)
#define FCR_TX_DRQ      BIT(24)

#define FIFO            64

typedef struct Fifo {
    uint8_t b[FIFO];
    unsigned at, n;
} Fifo;

struct T113Spi {
    MemoryRegion mmio;
    qemu_irq irq;
    T113Dma *dma;
    unsigned drq;
    uint32_t regs[0x40 / 4];
    Fifo tx, rx;
    bool burst;
    uint32_t tx_left, dummy_left, rx_left;
    SpiNand *chip;
};

static void fifo_push(Fifo *f, uint8_t b)
{
    f->b[(f->at + f->n++) % FIFO] = b;
}

static uint8_t fifo_pop(Fifo *f)
{
    uint8_t b = f->b[f->at];

    f->at = (f->at + 1) % FIFO;
    f->n--;
    return b;
}

static uint32_t spi_isr(T113Spi *s)
{
    uint32_t v = s->regs[SPI_ISR / 4] & ISR_TC, fcr = s->regs[SPI_FCR / 4];

    v |= s->rx.n >= MAX(fcr & 0xff, 1) ? BIT(0) : 0;
    v |= s->rx.n == 0 ? BIT(1) : 0;
    v |= s->rx.n == FIFO ? BIT(2) : 0;
    v |= s->tx.n <= ((fcr >> 16) & 0xff) ? BIT(4) : 0;
    v |= s->tx.n == 0 ? BIT(5) : 0;
    v |= s->tx.n == FIFO ? BIT(6) : 0;
    return v;
}

static void spi_irq(T113Spi *s)
{
    qemu_set_irq(s->irq, (spi_isr(s) & s->regs[SPI_IER / 4]) != 0);
}

/* the burst goes on as far as the FIFOs let it */
static void spi_advance(T113Spi *s)
{
    while (s->burst) {
        if (s->tx_left) {
            uint8_t in;

            if (!s->tx.n) {
                break;
            }
            in = nand_byte(s->chip, fifo_pop(&s->tx));
            s->tx_left--;
            if (!(s->regs[SPI_TCR / 4] & TCR_DHB) && s->rx.n < FIFO) {
                fifo_push(&s->rx, in);
            }
        } else if (s->dummy_left) {
            nand_byte(s->chip, 0xff);
            s->dummy_left--;
        } else if (s->rx_left) {
            if (s->rx.n == FIFO) {
                break;
            }
            fifo_push(&s->rx, nand_byte(s->chip, 0xff));
            s->rx_left--;
        } else {
            s->burst = false;
            s->regs[SPI_MBC / 4] = 0;
            s->regs[SPI_ISR / 4] |= ISR_TC;
            if (!(s->regs[SPI_TCR / 4] & TCR_SS_OWNER)) {
                nand_deselect(s->chip);
            }
        }
    }
    spi_irq(s);
}

static int spi_dma_put(void *opaque, const uint8_t *buf, int len)
{
    T113Spi *s = opaque;
    int n = 0;

    if (!(s->regs[SPI_FCR / 4] & FCR_TX_DRQ)) {
        return 0;
    }
    while (n < len && s->tx.n < FIFO) {
        fifo_push(&s->tx, buf[n++]);
        spi_advance(s);
    }
    return n;
}

static int spi_dma_get(void *opaque, uint8_t *buf, int len)
{
    T113Spi *s = opaque;
    int n = 0;

    if (!(s->regs[SPI_FCR / 4] & FCR_RX_DRQ)) {
        return 0;
    }
    spi_advance(s);
    while (n < len && s->rx.n) {
        buf[n++] = fifo_pop(&s->rx);
        if (!s->rx.n) {
            spi_advance(s);
        }
    }
    return n;
}

static void spi_reset_state(T113Spi *s)
{
    s->tx.n = s->rx.n = 0;
    s->burst = false;
    s->tx_left = s->dummy_left = s->rx_left = 0;
    nand_deselect(s->chip);
}

void t113_spi_reset(T113Spi *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[SPI_TCR / 4] = 0x87;        /* the chip's own value: select line high, active low */
    spi_reset_state(s);
    spi_irq(s);
}

static uint64_t spi_read(void *opaque, hwaddr addr, unsigned size)
{
    T113Spi *s = opaque;
    uint64_t v = 0;
    unsigned i;

    if ((addr & ~3) == SPI_RXD) {
        for (i = 0; i < size; i++) {
            if (s->rx.n) {
                v |= (uint64_t)fifo_pop(&s->rx) << (i * 8);
            }
        }
        spi_advance(s);
        return v;
    }
    if (addr >= sizeof(s->regs)) {
        return 0;
    }
    switch (addr & ~3) {
    case SPI_TCR:
        v = (s->regs[SPI_TCR / 4] & ~TCR_XCH) | (s->burst ? TCR_XCH : 0);
        break;
    case SPI_ISR:
        v = spi_isr(s);
        break;
    case SPI_FSR:
        v = s->rx.n | s->tx.n << 16;
        break;
    default:
        v = s->regs[addr / 4];
        break;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void spi_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113Spi *s = opaque;
    uint32_t was, v;
    unsigned i;

    if ((addr & ~3) == SPI_TXD) {
        for (i = 0; i < size; i++) {
            if (s->tx.n < FIFO) {
                fifo_push(&s->tx, value >> (i * 8));
            }
        }
        spi_advance(s);
        return;
    }
    if (addr >= sizeof(s->regs)) {
        return;
    }
    was = s->regs[addr / 4];
    v = deposit64(was, (addr & 3) * 8, size * 8, value);
    switch (addr & ~3) {
    case SPI_GCR:
        if (v & BIT(31)) {
            spi_reset_state(s);
            v &= ~BIT(31);
        }
        s->regs[addr / 4] = v;
        break;
    case SPI_TCR:
        s->regs[addr / 4] = v & ~TCR_XCH;
        if ((v & TCR_SS_OWNER) && (v & TCR_SS_LEVEL) && !((was & TCR_SS_OWNER) && (was & TCR_SS_LEVEL))) {
            nand_deselect(s->chip);    /* the program lets go of the select line */
        }
        if ((v & TCR_XCH) && !s->burst) {
            uint32_t all = s->regs[SPI_MBC / 4] & 0xffffff, tx = s->regs[SPI_MTC / 4] & 0xffffff;
            uint32_t dummy = (s->regs[SPI_BCC / 4] >> 24) & 0xf;

            tx = MIN(tx, all);
            dummy = MIN(dummy, all - tx);
            s->tx_left = tx;
            s->dummy_left = dummy;
            /* with DHB off every byte that goes out brings one in, and they are counted as going out */
            s->rx_left = all - tx - dummy;
            s->burst = true;
        }
        spi_advance(s);
        t113_dma_request(s->dma, s->drq);
        break;
    case SPI_ISR:
        s->regs[addr / 4] = was & ~(v & ISR_TC);
        break;
    case SPI_FCR:
        if (v & BIT(15)) {
            s->rx.n = 0;
        }
        if (v & BIT(31)) {
            s->tx.n = 0;
        }
        s->regs[addr / 4] = v & ~(BIT(15) | BIT(31));
        spi_advance(s);
        t113_dma_request(s->dma, s->drq);
        break;
    default:
        s->regs[addr / 4] = v;
        break;
    }
    spi_irq(s);
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read,
    .write = spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void nand_realize(DeviceState *dev, Error **errp)
{
    SpiNand *c = T113_SPI_NAND(dev);
    int64_t want = (int64_t)NAND_PAGES * NAND_RAW;

    if (!c->blk) {
        error_setg(errp, "the flash chip needs a file for its contents (-drive if=mtd,file=FILE,format=raw)");
        return;
    }
    if (blk_getlength(c->blk) != want) {
        error_setg(errp, "the flash chip's file must be %" PRId64 " bytes (%d pages of %d + %d bytes, each byte inverted)",
                   want, NAND_PAGES, NAND_PAGE, NAND_SPARE);
        return;
    }
    if (blk_set_perm(c->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE, BLK_PERM_ALL, errp) < 0) {
        return;
    }
    c->id[0] = 0xc8;
    c->id[1] = 0x92;
    c->feature[0xa0] = 0x38;
    c->feature[0xb0] = 0x10;
    c->debug = scribbler_getenv("NAND_DEBUG") != NULL;
}

static const Property nand_properties[] = {
    DEFINE_PROP_DRIVE("drive", SpiNand, blk),
};

static void nand_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = nand_realize;
    dc->user_creatable = false;
    device_class_set_props(dc, nand_properties);
}

static const TypeInfo nand_types[] = {
    {
        .name = TYPE_T113_SPI_NAND,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(SpiNand),
        .class_init = nand_class_init,
    },
};

DEFINE_TYPES(nand_types)

T113Spi *t113_spi_nand_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq, T113Dma *dma, unsigned drq, BlockBackend *blk)
{
    T113Spi *s = g_new0(T113Spi, 1);
    T113DmaPort port = { .put = spi_dma_put, .get = spi_dma_get, .opaque = s };
    DeviceState *chip = qdev_new(TYPE_T113_SPI_NAND);

    if (blk) {
        qdev_prop_set_drive_err(chip, "drive", blk, &error_fatal);
    }
    qdev_realize_and_unref(chip, NULL, &error_fatal);
    s->chip = T113_SPI_NAND(chip);
    s->irq = irq;
    s->dma = dma;
    s->drq = drq;
    memory_region_init_io(&s->mmio, NULL, &spi_ops, s, "t113.spi0", 0x1000);
    memory_region_add_subregion(sysmem, base, &s->mmio);
    t113_dma_connect(dma, drq, &port);
    t113_spi_reset(s);
    return s;
}
