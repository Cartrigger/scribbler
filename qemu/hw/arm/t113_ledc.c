/*
 * The LED strip controller ("LEDC") of Allwinner's T113 (sun8iw20; the block of the D1, the
 * R329 and the A100): a serialiser for WS2812-type LEDs.  The program writes one word of
 * colour for each LED into a FIFO of 32, says how many LEDs there are, and the block shifts
 * them out on its one pin with the bit shapes of its timing registers.  The SPARKX i7 has a
 * strip of 20 on it (pin PE5).
 *
 * Registers, from the public Linux driver for the same block (drivers/leds/
 * leds-sun50i-a100.c) and from what Allwinner's own driver in the printers' kernel
 * ("leds_sunxi", its messages "cpu xfer", "led xfer timeout") was seen to do with them in a
 * run (SCRIBBLER_LEDC_DEBUG=2 prints every access):
 *   0x00  control: bit 0 send (reads 1 while a frame goes out, 0 again when it is out),
 *         bit 1 reset the block (FIFO and flags emptied; reads 0 again at once), bits 6-8
 *         the order in which a word's three bytes go to the LEDs (0 GRB, 1 GBR, 2 RGB,
 *         3 RBG, 4 BGR, 5 BRG), bits 16-28 how many words this frame has
 *   0x04  the shapes of a 0 bit and a 1 bit        } kept
 *   0x08  how many words have gone out
 *   0x0c  reset time, and the number of LEDs - 1   } kept
 *   0x10  wait between words                       } kept
 *   0x14  a word of colour into the FIFO
 *   0x18  DMA: bit 5 on, bits 0-4 the FIFO's request level   (kept; see below)
 *   0x1c  which flags interrupt: bit 0 frame sent, bit 1 the FIFO wants words, bit 3 the
 *         wait for words ran out, bit 4 FIFO overflow, bit 5 any at all
 *   0x20  the flags (written as 1: cleared); bits 10-15 words in the FIFO, bit 16 FIFO
 *         full, bit 17 FIFO empty
 *   0x28  wait between frames                      } kept
 *   0x2c  the block's version
 *
 * What is modelled: the words written while or before a frame is sent are counted; when as
 * many as the frame has are there, the frame takes the time the bits take on the wire
 * (24 bits of 1.25 us a LED) and "frame sent" is flagged; until then, while the FIFO has
 * fewer words than it still needs, "the FIFO wants words" is flagged.  The last frame is
 * kept for the machine's status.  A frame given over DMA (the drivers do that only for more
 * than 32 LEDs) is not modelled: no request line is raised, and such a frame is never sent.
 * The "wait for words ran out" flag is never raised.
 * The word's layout as kept here is the register's: what order its bytes mean is in the
 * control register, and the status gives each LED as red, green, blue by it.
 * Not in saved states.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "t113_ledc.h"

#define LEDC_CTRL       0x00
#define LEDC_SENT       0x08
#define LEDC_DATA       0x14
#define LEDC_INT_EN     0x1c
#define LEDC_INT_STS    0x20
#define LEDC_VERSION    0x2c

#define LEDC_FIFO       32
#define LEDC_MAX        1024

#define INT_FINISH      BIT(0)
#define INT_WANT        BIT(1)
#define INT_OVERFLOW    BIT(4)
#define INT_GLOBAL      BIT(5)

struct T113Ledc {
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *sent;
    uint32_t regs[0x40 / 4];
    uint32_t fifo[LEDC_MAX];            /* this frame's words so far (the FIFO, and what has left it) */
    unsigned words;
    uint32_t flags;
    uint32_t shown[LEDC_MAX];           /* the last frame that went out */
    unsigned shown_n, shown_order;
    uint64_t frames;
    int debug;
};

static unsigned ledc_length(T113Ledc *d)
{
    return (d->regs[LEDC_CTRL / 4] >> 16) & 0x1fff;
}

static void ledc_update(T113Ledc *d)
{
    uint32_t en = d->regs[LEDC_INT_EN / 4];

    qemu_set_irq(d->irq, (en & INT_GLOBAL) && (d->flags & en & 0x1f));
}

/* the frame is on its way or wanted: are all its words there? */
static void ledc_go(T113Ledc *d)
{
    unsigned n = ledc_length(d);

    if (!(d->regs[LEDC_CTRL / 4] & 1) || timer_pending(d->sent)) {
        return;
    }
    if (n && d->words >= n) {
        /* a LED's 24 bits take 30 us on the wire; then the strip's reset time, some 100 us */
        timer_mod(d->sent, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)n * 30 * SCALE_US + 100 * SCALE_US);
    } else {
        d->flags |= INT_WANT;
        ledc_update(d);
    }
}

static void ledc_sent(void *opaque)
{
    T113Ledc *d = opaque;
    unsigned n = MIN(ledc_length(d), LEDC_MAX);

    memcpy(d->shown, d->fifo, n * sizeof(uint32_t));
    d->shown_n = n;
    d->shown_order = (d->regs[LEDC_CTRL / 4] >> 6) & 7;
    d->frames++;
    d->regs[LEDC_SENT / 4] = n;
    d->regs[LEDC_CTRL / 4] &= ~1u;
    d->words = 0;
    d->flags = (d->flags & ~INT_WANT) | INT_FINISH;
    if (d->debug) {
        g_autoptr(GString) hex = g_string_new(NULL);
        unsigned i;

        for (i = 0; i < n; i++) {
            g_string_append_printf(hex, " %06x", d->shown[i] & 0xffffff);
        }
        fprintf(stderr, "ledc %12.6f frame %" PRIu64 " order %u:%s\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
                d->frames, d->shown_order, hex->str);
    }
    ledc_update(d);
}

static uint64_t ledc_read(void *opaque, hwaddr addr, unsigned size)
{
    T113Ledc *d = opaque;
    uint32_t v = addr < sizeof(d->regs) ? d->regs[addr / 4] : 0;

    switch (addr) {
    case LEDC_INT_STS: {
        /* what is in the FIFO: the words of a frame not yet started, at most its 32 */
        unsigned level = timer_pending(d->sent) ? 0 : MIN(d->words, LEDC_FIFO);

        v = d->flags | level << 10 | (level == LEDC_FIFO ? BIT(16) : 0) | (level == 0 ? BIT(17) : 0);
        break;
    }
    case LEDC_VERSION:
        v = 0x00010000;
        break;
    }
    if (d->debug > 1) {
        fprintf(stderr, "ledc %12.6f r %02x = %08x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, (unsigned)addr, v);
    }
    return v;
}

static void ledc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113Ledc *d = opaque;

    if (d->debug > 1) {
        fprintf(stderr, "ledc %12.6f w %02x = %08x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, (unsigned)addr, (uint32_t)value);
    }
    switch (addr) {
    case LEDC_CTRL:
        if (value & BIT(1)) {
            /* the block's reset: nothing in the FIFO, nothing under way, no flag; the settings stay */
            timer_del(d->sent);
            d->words = 0;
            d->flags = 0;
            value &= ~(BIT(1) | BIT(0));
        }
        d->regs[LEDC_CTRL / 4] = value;
        ledc_update(d);
        ledc_go(d);
        return;
    case LEDC_DATA:
        if (d->words < LEDC_MAX && !timer_pending(d->sent)) {
            d->fifo[d->words++] = value;
        } else {
            d->flags |= INT_OVERFLOW;
            ledc_update(d);
        }
        if (d->words >= ledc_length(d)) {
            d->flags &= ~INT_WANT;
        }
        ledc_go(d);
        return;
    case LEDC_INT_STS:
        d->flags &= ~(uint32_t)value;
        ledc_update(d);
        return;
    case LEDC_SENT:
    case LEDC_VERSION:
        return;
    }
    if (addr >= sizeof(d->regs)) {
        return;
    }
    d->regs[addr / 4] = value;
    if (addr == LEDC_INT_EN) {
        ledc_update(d);
    }
}

static const MemoryRegionOps ledc_ops = {
    .read = ledc_read,
    .write = ledc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

void t113_ledc_reset(T113Ledc *d)
{
    timer_del(d->sent);
    memset(d->regs, 0, sizeof(d->regs));
    d->words = 0;
    d->flags = 0;
    d->shown_n = 0;
    ledc_update(d);
}

char *t113_ledc_status(T113Ledc *d)
{
    /* which byte of a word is red, green, blue, by the control register's order (the first named goes out first: bits 23-16) */
    static const char orders[6][4] = { "GRB", "GBR", "RGB", "RBG", "BGR", "BRG" };
    const char *order = orders[d->shown_order < 6 ? d->shown_order : 0];
    GString *out = g_string_new(NULL);
    unsigned i, k;

    g_string_append_printf(out, "{\"count\": %u, \"frames\": %" PRIu64 ", \"order\": \"%s\", \"rgb\": [", d->shown_n, d->frames, order);
    for (i = 0; i < d->shown_n; i++) {
        unsigned rgb[3] = { 0, 0, 0 };

        for (k = 0; k < 3; k++) {
            unsigned byte = (d->shown[i] >> (16 - 8 * k)) & 0xff;

            rgb[order[k] == 'R' ? 0 : order[k] == 'G' ? 1 : 2] = byte;
        }
        g_string_append_printf(out, "%s\"%02x%02x%02x\"", i ? ", " : "", rgb[0], rgb[1], rgb[2]);
    }
    g_string_append(out, "]}");
    return g_string_free(out, FALSE);
}

void t113_ledc_trace(T113Ledc *d, int level)
{
    d->debug = level;
}

T113Ledc *t113_ledc_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq)
{
    T113Ledc *d = g_new0(T113Ledc, 1);
    const char *debug = scribbler_getenv("LEDC_DEBUG");

    d->irq = irq;
    d->debug = debug ? MAX(atoi(debug), 1) : 0;
    d->sent = timer_new_ns(QEMU_CLOCK_VIRTUAL, ledc_sent, d);
    memory_region_init_io(&d->mmio, NULL, &ledc_ops, d, "t113.ledc", 0x400);
    memory_region_add_subregion(sysmem, base, &d->mmio);
    return d;
}
