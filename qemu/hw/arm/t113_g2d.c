/*
 * The 2D accelerator ("G2D") of Allwinner's T113 (sun8iw20), as far as the SPARKX i7's
 * screen program uses it: the "rotate" block, asked to copy one picture to another unturned.
 *
 * That program (display-server) draws into the frame buffer's two pictures in turn and, after
 * each one is shown, has the chip copy it over the other: 480 x 640 dots of four bytes,
 * between the IOMMU's addresses 0 and 0x12c000.  The kernel's driver (Allwinner's "g2d_rcq";
 * g2d_rotate_set_para, g2d_wait_cmd_finish) writes the job into the rotate block and waits a
 * tenth of a second for its interrupt; with nothing here that wait ran out at every redraw
 * ("G2D irq pending flag timeout"), the program then copied by itself, and the interface
 * crawled at under ten pictures a second.
 *
 * The rotate block's registers, from 0x28000, as that driver was seen to write them (the
 * machine's trace=g2d=2 prints every access) and as its public source names them:
 *   0x00  control: bit 0 on, bits 4-5 the turn (0, 90, 180, 270 degrees), bit 6 mirrored,
 *         bit 7 upside down, bit 31 start (reads 0 again when the job is done)
 *   0x04  bit 0 "done" (written as 1: cleared), bit 16 it interrupts
 *   0x20  the source's pixel format (0: four bytes a dot)
 *   0x24  its size, (height - 1) << 16 | (width - 1)
 *   0x30  bytes a line;  0x40 where it is (the IOMMU's address; 0x50 the high bits)
 *   0x84, 0x90, 0xa0  the same for the destination
 * Everything else, the mixer with its command queue among it, keeps what is written and
 * does nothing: a job given there still times out.
 *
 * Done here: a job with no turn and no mirroring, four bytes a dot, both pictures the same
 * size - the one job seen.  It is finished a millisecond after its start.  Any other job is
 * left undone and its interrupt never comes, as before: the driver's time-out and the
 * program's own way round it are then what happens.
 * Not in saved states.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "t113_g2d.h"

#define G2D_SIZE        0x30000

#define ROT             0x28000
#define ROT_CTL         (ROT + 0x00)
#define ROT_INT         (ROT + 0x04)
#define ROT_IFMT        (ROT + 0x20)
#define ROT_ISIZE       (ROT + 0x24)
#define ROT_IPITCH      (ROT + 0x30)
#define ROT_IADDR       (ROT + 0x40)
#define ROT_OSIZE       (ROT + 0x84)
#define ROT_OPITCH      (ROT + 0x90)
#define ROT_OADDR       (ROT + 0xa0)

struct T113G2d {
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *done;
    T113G2dTranslate *translate;
    void *translate_opaque;
    uint32_t regs[G2D_SIZE / 4];
    uint64_t jobs, refused;
    int debug;
};

static void g2d_update(T113G2d *g)
{
    uint32_t v = g->regs[ROT_INT / 4];

    qemu_set_irq(g->irq, (v & 1) && (v & BIT(16)));
}

/* bytes from or to a picture, by the IOMMU's addresses; false where nothing is mapped */
static bool g2d_bytes(T113G2d *g, uint32_t addr, uint8_t *buf, int len, bool write)
{
    while (len > 0) {
        int n = MIN(len, 0x1000 - (int)(addr & 0xfff));
        uint32_t at = g->translate(g->translate_opaque, addr);

        if (!at || address_space_rw(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, buf, n, write) != MEMTX_OK) {
            return false;
        }
        addr += n; buf += n; len -= n;
    }
    return true;
}

static bool g2d_copy(T113G2d *g)
{
    const uint32_t *r = g->regs;
    uint32_t ctl = r[ROT_CTL / 4], isize = r[ROT_ISIZE / 4], osize = r[ROT_OSIZE / 4];
    int w = (isize & 0xffff) + 1, h = (isize >> 16) + 1, y;
    uint32_t ipitch = r[ROT_IPITCH / 4], opitch = r[ROT_OPITCH / 4];
    g_autofree uint8_t *line = NULL;

    if ((ctl & 0xf0) || r[ROT_IFMT / 4] != 0 || isize != osize || w > 4096 || h > 4096 ||
        ipitch < (uint32_t)w * 4 || opitch < (uint32_t)w * 4 || r[(ROT_IADDR + 0x10) / 4] || r[(ROT_OADDR + 0x10) / 4]) {
        return false;                           /* a job this does not do */
    }
    line = g_malloc(w * 4);
    for (y = 0; y < h; y++) {
        if (!g2d_bytes(g, r[ROT_IADDR / 4] + y * ipitch, line, w * 4, false) ||
            !g2d_bytes(g, r[ROT_OADDR / 4] + y * opitch, line, w * 4, true)) {
            return false;
        }
    }
    return true;
}

static void g2d_done(void *opaque)
{
    T113G2d *g = opaque;
    bool ok = g2d_copy(g);

    if (g->debug) {
        const uint32_t *r = g->regs;

        fprintf(stderr, "g2d %12.6f rotate ctl %08x fmt %u %ux%u pitch %u at %08x -> %ux%u pitch %u at %08x: %s\n",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, r[ROT_CTL / 4], r[ROT_IFMT / 4],
                (r[ROT_ISIZE / 4] & 0xffff) + 1, (r[ROT_ISIZE / 4] >> 16) + 1, r[ROT_IPITCH / 4], r[ROT_IADDR / 4],
                (r[ROT_OSIZE / 4] & 0xffff) + 1, (r[ROT_OSIZE / 4] >> 16) + 1, r[ROT_OPITCH / 4], r[ROT_OADDR / 4],
                ok ? "copied" : "not done");
    }
    if (!ok) {
        g->refused++;
        return;                                 /* no "done": the driver's wait runs out */
    }
    g->jobs++;
    g->regs[ROT_CTL / 4] &= ~BIT(31);
    g->regs[ROT_INT / 4] |= 1;
    g2d_update(g);
}

static uint64_t g2d_read(void *opaque, hwaddr addr, unsigned size)
{
    T113G2d *g = opaque;
    uint32_t v = g->regs[addr / 4];

    if (g->debug > 1) {
        fprintf(stderr, "g2d %12.6f r %05x = %08x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, (unsigned)addr, v);
    }
    return v;
}

static void g2d_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113G2d *g = opaque;

    if (g->debug > 1) {
        fprintf(stderr, "g2d %12.6f w %05x = %08x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, (unsigned)addr, (uint32_t)value);
    }
    switch (addr) {
    case ROT_INT:
        g->regs[addr / 4] = (value & ~1u) | (g->regs[addr / 4] & ~(uint32_t)value & 1);
        g2d_update(g);
        return;
    case ROT_CTL:
        g->regs[addr / 4] = value;
        if (value & BIT(31)) {
            timer_mod(g->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
        }
        return;
    }
    g->regs[addr / 4] = value;
}

static const MemoryRegionOps g2d_ops = {
    .read = g2d_read,
    .write = g2d_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

void t113_g2d_reset(T113G2d *g)
{
    timer_del(g->done);
    memset(g->regs, 0, sizeof(g->regs));
    g2d_update(g);
}

void t113_g2d_trace(T113G2d *g, int level)
{
    g->debug = level;
}

T113G2d *t113_g2d_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq, T113G2dTranslate *translate, void *opaque)
{
    T113G2d *g = g_new0(T113G2d, 1);
    const char *debug = scribbler_getenv("G2D_DEBUG");

    g->irq = irq;
    g->translate = translate;
    g->translate_opaque = opaque;
    g->debug = debug ? MAX(atoi(debug), 1) : 0;
    g->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, g2d_done, g);
    memory_region_init_io(&g->mmio, NULL, &g2d_ops, g, "t113.g2d", G2D_SIZE);
    memory_region_add_subregion(sysmem, base, &g->mmio);
    return g;
}
