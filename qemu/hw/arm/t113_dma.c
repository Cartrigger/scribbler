/*
 * The DMA controller of Allwinner's T113 (sun8iw20; the same block as the D1's and H6's), as
 * far as the drivers of the SPI-NAND path use it: U-Boot 2018's drivers/dma/sunxi_dma.c
 * (polling) and the vendor kernel's sun6i-dma (interrupts).  Register and descriptor layout
 * from those two sources and from ~/scribbler-work/src/hi-audio.md section 2, k3-board.md b.3.
 *
 *   0x00, 0x04   which ends interrupt: four bits a channel (channels 0-7, 8-15) - bit 0 half
 *                of a descriptor (never raised here), bit 1 a descriptor's end ("package"),
 *                bit 2 the end of the list ("queue")
 *   0x10, 0x14   which have happened; a bit written as 1 is cleared
 *   0x20, 0x28   security, clock gating: keep what is written
 *   0x30         bit n: channel n is busy (U-Boot waits for it to clear)
 *   0x100 + n * 0x40, a channel:
 *     0x00       1 starts the list at the address in 0x08; 0 stops it
 *     0x04       not 0: held
 *     0x08       written: where the first descriptor is.  Read while a list runs: the link
 *                of the descriptor being done (the kernel's tx_status finds its place by it)
 *     0x0c..0x1c the descriptor being done: configuration, source, destination (as they
 *                advance), bytes left, parameter
 *
 * A descriptor is six little-endian words in memory: configuration, source, destination,
 * bytes, parameter, the next one's address (low two bits not part of it; 0xfffff800: none).
 * Configuration: bits 0-5 the source's request line, bit 8 its address stays (a device's
 * register) or counts up (memory); bits 16-21 and 24 the same for the destination.  Request
 * lines 0 and 1 are memory.  Burst lengths and widths make no difference to which bytes go
 * where, and are not looked at.
 *
 * A device is a model with a request line (t113_dma.h); a channel to or from a line nothing
 * is connected to never moves, as on the chip when the request never comes.  Memory is
 * copied at once.
 *
 * Inferred, not from a source: that the enable register reads 0 again when the list is done
 * (U-Boot writes 1 for every transfer without writing 0 between, the kernel likewise for the
 * next list, so a write of 1 starts whatever was read before).
 * Not in saved states.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/address-spaces.h"
#include "t113_dma.h"

#define DMA_CHANNELS    16
#define DMA_LINES       64
#define DMA_LINK_END    0xfffff800u

#define DMA_IRQ_PKG     2
#define DMA_IRQ_QUEUE   4

typedef struct DmaChannel {
    bool busy;
    uint32_t pause, first;
    uint32_t cfg, src, dst, left, para, link;
    uint32_t other[16];
} DmaChannel;

struct T113Dma {
    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t irq_en[2], irq_stat[2];
    uint32_t regs[0x100 / 4];
    DmaChannel ch[DMA_CHANNELS];
    T113DmaPort port[DMA_LINES];
    bool running, again;
    bool debug;
};

static void dma_irq(T113Dma *d)
{
    qemu_set_irq(d->irq, (d->irq_en[0] & d->irq_stat[0]) || (d->irq_en[1] & d->irq_stat[1]));
}

static void dma_flag(T113Dma *d, int n, uint32_t what)
{
    d->irq_stat[n / 8] |= what << (n % 8 * 4);
}

/* the descriptor at `addr` becomes the channel's; false when there is none there */
static bool dma_load(T113Dma *d, DmaChannel *c, uint32_t addr)
{
    uint32_t w[6];
    int i;

    addr &= ~3u;
    if (addr == DMA_LINK_END ||
        address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, w, sizeof(w)) != MEMTX_OK) {
        return false;
    }
    for (i = 0; i < 6; i++) {
        w[i] = le32_to_cpu(w[i]);
    }
    c->cfg = w[0];
    c->src = w[1];
    c->dst = w[2];
    c->left = w[3] & 0x01ffffff;
    c->para = w[4];
    c->link = w[5];
    return true;
}

static bool dma_is_memory(unsigned line)
{
    return line <= 1;       /* 0: the chip's own small memory, 1: the main memory */
}

/* moves what can be moved now on one channel; true if anything was */
static bool dma_step(T113Dma *d, int n)
{
    DmaChannel *c = &d->ch[n];
    uint8_t buf[4096];
    bool moved = false;

    while (c->busy && !c->pause) {
        unsigned from = c->cfg & 0x3f, to = (c->cfg >> 16) & 0x3f;
        bool from_fixed = c->cfg & BIT(8), to_fixed = c->cfg & BIT(24);
        int len = MIN(c->left, sizeof(buf)), done;

        if (c->left == 0) {
            dma_flag(d, n, DMA_IRQ_PKG);
            if (!dma_load(d, c, c->link)) {
                c->busy = false;
                c->link = DMA_LINK_END;
                dma_flag(d, n, DMA_IRQ_QUEUE);
                if (d->debug) {
                    fprintf(stderr, "dma: channel %d done\n", n);
                }
            }
            moved = true;
            continue;
        }
        if (dma_is_memory(from)) {
            if (address_space_read(&address_space_memory, c->src, MEMTXATTRS_UNSPECIFIED, buf, len) != MEMTX_OK) {
                memset(buf, 0, len);
            }
        } else if (d->port[from].get) {
            len = d->port[from].get(d->port[from].opaque, buf, len);
        } else {
            len = 0;
        }
        if (len <= 0) {
            break;                      /* the source has nothing now */
        }
        if (dma_is_memory(to)) {
            address_space_write(&address_space_memory, c->dst, MEMTXATTRS_UNSPECIFIED, buf, len);
            done = len;
        } else if (d->port[to].put && dma_is_memory(from)) {
            done = d->port[to].put(d->port[to].opaque, buf, len);
        } else {
            done = 0;                   /* device to device: none of the drivers does that */
        }
        if (done <= 0) {
            break;                      /* the destination takes nothing now */
        }
        if (!from_fixed) {
            c->src += done;
        }
        if (!to_fixed) {
            c->dst += done;
        }
        c->left -= done;
        moved = true;
    }
    return moved;
}

static void dma_run(T113Dma *d)
{
    int n;

    if (d->running) {
        d->again = true;                /* asked from inside a device's put or get */
        return;
    }
    d->running = true;
    do {
        d->again = false;
        for (n = 0; n < DMA_CHANNELS; n++) {
            if (dma_step(d, n)) {
                d->again = true;
            }
        }
    } while (d->again);
    d->running = false;
    dma_irq(d);
}

void t113_dma_request(T113Dma *d, unsigned line)
{
    int n;

    for (n = 0; n < DMA_CHANNELS; n++) {
        DmaChannel *c = &d->ch[n];

        if (c->busy && ((c->cfg & 0x3f) == line || ((c->cfg >> 16) & 0x3f) == line)) {
            dma_run(d);
            return;
        }
    }
}

void t113_dma_reset(T113Dma *d)
{
    memset(d->ch, 0, sizeof(d->ch));
    memset(d->regs, 0, sizeof(d->regs));
    memset(d->irq_en, 0, sizeof(d->irq_en));
    memset(d->irq_stat, 0, sizeof(d->irq_stat));
    dma_irq(d);
}

void t113_dma_connect(T113Dma *d, unsigned line, const T113DmaPort *port)
{
    assert(line < DMA_LINES && !dma_is_memory(line));
    d->port[line] = *port;
}

static uint64_t dma_read(void *opaque, hwaddr addr, unsigned size)
{
    T113Dma *d = opaque;

    if (addr >= 0x100 && addr < 0x100 + DMA_CHANNELS * 0x40) {
        DmaChannel *c = &d->ch[(addr - 0x100) / 0x40];

        switch (addr & 0x3c) {
        case 0x00:
            return c->busy;
        case 0x04:
            return c->pause;
        case 0x08:
            return c->busy ? c->link : c->first;
        case 0x0c:
            return c->cfg;
        case 0x10:
            return c->src;
        case 0x14:
            return c->dst;
        case 0x18:
            return c->left;
        case 0x1c:
            return c->para;
        default:
            return c->other[(addr & 0x3c) / 4];
        }
    }
    switch (addr) {
    case 0x00: case 0x04:
        return d->irq_en[addr / 4];
    case 0x10: case 0x14:
        return d->irq_stat[(addr - 0x10) / 4];
    case 0x30: {
        uint32_t v = 0;
        int n;

        for (n = 0; n < DMA_CHANNELS; n++) {
            v |= (uint32_t)d->ch[n].busy << n;
        }
        return v;
    }
    default:
        return addr < 0x100 ? d->regs[addr / 4] : 0;
    }
}

static void dma_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113Dma *d = opaque;

    if (addr >= 0x100 && addr < 0x100 + DMA_CHANNELS * 0x40) {
        int n = (addr - 0x100) / 0x40;
        DmaChannel *c = &d->ch[n];

        switch (addr & 0x3c) {
        case 0x00:
            if (value & 1) {
                c->pause = 0;
                c->busy = dma_load(d, c, c->first);
                if (d->debug) {
                    fprintf(stderr, "dma: channel %d starts at %08x: cfg %08x src %08x dst %08x bytes %u%s\n", n, c->first,
                            c->cfg, c->src, c->dst, c->left, c->busy ? "" : "  (no descriptor there)");
                }
                dma_run(d);
            } else {
                c->busy = false;        /* stopped where it is; no interrupt */
            }
            break;
        case 0x04:
            c->pause = value;
            if (!value) {
                dma_run(d);
            }
            break;
        case 0x08:
            c->first = value;
            break;
        default:
            c->other[(addr & 0x3c) / 4] = value;
            break;
        }
        return;
    }
    switch (addr) {
    case 0x00: case 0x04:
        d->irq_en[addr / 4] = value;
        break;
    case 0x10: case 0x14:
        d->irq_stat[(addr - 0x10) / 4] &= ~value;
        break;
    default:
        if (addr < 0x100) {
            d->regs[addr / 4] = value;
        }
        break;
    }
    dma_irq(d);
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read,
    .write = dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

T113Dma *t113_dma_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq)
{
    T113Dma *d = g_new0(T113Dma, 1);

    d->irq = irq;
    d->debug = scribbler_getenv("DMA_DEBUG") != NULL;
    memory_region_init_io(&d->mmio, NULL, &dma_ops, d, "t113.dma", 0x1000);
    memory_region_add_subregion(sysmem, base, &d->mmio);
    return d;
}
