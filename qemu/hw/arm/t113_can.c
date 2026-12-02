/*
 * The CAN controller of Allwinner's T113 (sun8iw20; two of them, 0x02504000 and 0x02504400):
 * the design of the A10's ("sun4i-can": an SJA1000 in behaviour, 32-bit registers in a layout
 * of its own) as the D1 has it, with the acceptance filter at 0x28/0x2c.  The SPARKX i7's
 * filament units hang on the second one.
 *
 * Registers, from Linux drivers/net/can/sun4i_can.c (its "allwinner,sun20i-d1-can" variant);
 * the printers' kernel has Allwinner's own driver for the block ("sunxi-can"), whose
 * messages and register use are that driver's (~/scribbler-work/src/i7-board.md 2.6):
 *   0x00  mode: bit 0 reset mode (the controller is off the bus; set at power-on), bit 1
 *         listen only, bit 2 loop-back, bit 3 one filter, bit 4 sleep
 *   0x04  command (written): bit 0 send the frame in the buffer, bit 1 give that up, bit 2
 *         the frame at the head of the receive queue has been read, bit 3 forget the
 *         overrun, bit 4 send and receive it oneself
 *   0x08  status: bit 0 a received frame waits, bit 1 one was lost (overrun), bit 2 the
 *         send buffer is free, bit 3 the last frame went out, bit 4 receiving, bit 5
 *         sending, bit 6 error counters at their limit, bit 7 bus off
 *   0x0c  what has happened (a bit written as 1 is cleared): bit 0 a frame came, bit 1 the
 *         send buffer became free, bit 2 error warning, bit 3 overrun, bit 4 wake-up, bit 5
 *         error passive, bit 6 arbitration lost, bit 7 bus error
 *   0x10  which of those interrupt
 *   0x14  bus timing; 0x18 error warning limit; 0x1c error counters: kept
 *   0x20  how many received frames wait; 0x24 where the first is: kept
 *   0x28, 0x2c  acceptance code and mask (a mask bit 1: that bit does not matter)
 *   0x40..0x70  thirteen words, a byte each: written, the frame to send; read, the frame at
 *         the head of the receive queue.  Word 0: bits 0-3 the number of data bytes, bit 6
 *         a remote request, bit 7 a 29-bit identifier.  11 bits: identifier >> 3, then its
 *         low three bits in bits 5-7, data from word 3.  29 bits: >> 21, >> 13, >> 5, the
 *         low five in bits 3-7, data from word 5.
 *   0x180..0x1b0  the send buffer read back
 *
 * The bus: every frame sent is acknowledged, a frame time after the request (47 bits and 8
 * a data byte, a fifth more for stuffing, at the bit rate of the timing register and the
 * 50 MHz the printers' driver reckons with) - as if a node were there that only listens.
 * A real bus with no other node acknowledges nothing: the controller would count errors
 * and go bus-off; error counters, error flags and bus-off are never raised here.  What is
 * sent is handed to whoever listens (t113_can_listen); it is never received back, except
 * when the controller asks for that itself (command bit 4, loop-back mode).  Frames from
 * other nodes (t113_can_receive) wait in a queue of 16 - the chip's buffer is 64 bytes -
 * and pass the acceptance filter first: an 11-bit identifier is compared in the code's and
 * mask's top 11 bits (one filter), which with the mask the firmware sets lets everything in.
 * Not in saved states.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "t113_can.h"

#define CAN_MSEL        0x00
#define CAN_CMD         0x04
#define CAN_STA         0x08
#define CAN_INT         0x0c
#define CAN_INTEN       0x10
#define CAN_BTIME       0x14
#define CAN_RMCNT       0x20
#define CAN_ACPC        0x28
#define CAN_ACPM        0x2c
#define CAN_BUF         0x40
#define CAN_BUF_END     0x74
#define CAN_RBACK       0x180
#define CAN_RBACK_END   0x1b4

#define MSEL_RESET      BIT(0)
#define MSEL_LISTEN     BIT(1)
#define MSEL_LOOPBACK   BIT(2)

#define CMD_SEND        BIT(0)
#define CMD_ABORT       BIT(1)
#define CMD_RELEASE     BIT(2)
#define CMD_CLEAR_ORUN  BIT(3)
#define CMD_SELF        BIT(4)

#define STA_RBUF_RDY    BIT(0)
#define STA_ORUN        BIT(1)
#define STA_TBUF_RDY    BIT(2)
#define STA_TRANS_OVER  BIT(3)
#define STA_TRANS_BUSY  BIT(5)

#define INT_RBUF        BIT(0)
#define INT_TBUF        BIT(1)
#define INT_ORUN        BIT(3)

#define CAN_QUEUE       16
#define CAN_KEPT        16
#define CAN_CLOCK_HZ    50000000

typedef struct CanSeen {
    double at;
    bool sent;
    T113CanFrame f;
} CanSeen;

struct T113Can {
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *out;
    uint32_t regs[0x200 / 4];
    uint32_t flags;
    uint8_t txbuf[13];
    bool sending, self, sent_ok, overrun;
    T113CanFrame queue[CAN_QUEUE];
    unsigned head, waiting;
    void (*sent)(void *opaque, const T113CanFrame *f);
    void *sent_opaque;
    uint64_t n_sent, n_received, n_lost;
    CanSeen kept[CAN_KEPT];
    unsigned kept_n;
    int debug;
};

static double can_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9;
}

static void can_update(T113Can *c)
{
    qemu_set_irq(c->irq, (c->flags & c->regs[CAN_INTEN / 4] & 0xff) != 0);
}

static unsigned can_bitrate(T113Can *c)
{
    uint32_t t = c->regs[CAN_BTIME / 4];
    unsigned brp = (t & 0x3ff) + 1, seg1 = ((t >> 16) & 0xf) + 1, seg2 = ((t >> 20) & 0x7) + 1;

    return CAN_CLOCK_HZ / (brp * (1 + seg1 + seg2));
}

static void can_keep(T113Can *c, bool sent, const T113CanFrame *f)
{
    CanSeen *k = &c->kept[c->kept_n++ % CAN_KEPT];

    k->at = can_now();
    k->sent = sent;
    k->f = *f;
    if (c->debug) {
        char hex[17] = "";
        int i;

        for (i = 0; i < f->len; i++) {
            sprintf(hex + 2 * i, "%02x", f->data[i]);
        }
        fprintf(stderr, "can %12.6f %c %0*x%s [%u] %s\n", k->at, sent ? '>' : '<', f->extended ? 8 : 3, f->id,
                f->remote ? " R" : "", f->len, hex);
    }
}

/* a frame as the buffer's thirteen words have it, and back */
static void can_to_words(const T113CanFrame *f, uint8_t *w)
{
    int at;

    memset(w, 0, 13);
    w[0] = f->len | (f->remote ? BIT(6) : 0) | (f->extended ? BIT(7) : 0);
    if (f->extended) {
        w[1] = f->id >> 21;
        w[2] = f->id >> 13;
        w[3] = f->id >> 5;
        w[4] = (f->id << 3) & 0xf8;
        at = 5;
    } else {
        w[1] = f->id >> 3;
        w[2] = (f->id << 5) & 0xe0;
        at = 3;
    }
    memcpy(w + at, f->data, MIN(f->len, 8));
}

static void can_from_words(const uint8_t *w, T113CanFrame *f)
{
    int at;

    memset(f, 0, sizeof(*f));
    f->len = MIN(w[0] & 0xf, 8);
    f->remote = w[0] & BIT(6);
    f->extended = w[0] & BIT(7);
    if (f->extended) {
        f->id = (uint32_t)w[1] << 21 | w[2] << 13 | w[3] << 5 | w[4] >> 3;
        at = 5;
    } else {
        f->id = w[1] << 3 | w[2] >> 5;
        at = 3;
    }
    if (!f->remote) {
        memcpy(f->data, w + at, f->len);
    }
}

static bool can_running(T113Can *c)
{
    return !(c->regs[CAN_MSEL / 4] & MSEL_RESET);
}

static bool can_accepts(T113Can *c, const T113CanFrame *f)
{
    uint32_t code = c->regs[CAN_ACPC / 4], mask = c->regs[CAN_ACPM / 4];
    uint32_t id = f->extended ? f->id << 3 : f->id << 21;
    uint32_t care = f->extended ? 0xfffffff8u : 0xffe00000u;

    return ((id ^ code) & ~mask & care) == 0;
}

static bool can_put(T113Can *c, const T113CanFrame *f)
{
    if (!can_running(c)) {
        return false;
    }
    if (!can_accepts(c, f)) {
        return true;                    /* on the bus, and not for this controller */
    }
    if (c->waiting == CAN_QUEUE) {
        c->overrun = true;
        c->n_lost++;
        c->flags |= INT_ORUN;
        can_update(c);
        return false;
    }
    c->queue[(c->head + c->waiting++) % CAN_QUEUE] = *f;
    c->n_received++;
    can_keep(c, false, f);
    c->flags |= INT_RBUF;
    can_update(c);
    return true;
}

static void can_out(void *opaque)
{
    T113Can *c = opaque;
    T113CanFrame f;

    can_from_words(c->txbuf, &f);
    c->sending = false;
    c->sent_ok = true;
    c->n_sent++;
    can_keep(c, true, &f);
    if (c->self) {
        can_put(c, &f);
    }
    c->flags |= INT_TBUF;
    can_update(c);
    if (c->sent && !(c->regs[CAN_MSEL / 4] & (MSEL_LISTEN | MSEL_LOOPBACK))) {
        c->sent(c->sent_opaque, &f);
    }
}

static uint64_t can_read(void *opaque, hwaddr addr, unsigned size)
{
    T113Can *c = opaque;
    uint32_t v = addr < sizeof(c->regs) ? c->regs[addr / 4] : 0;

    switch (addr) {
    case CAN_CMD:
        v = 0;
        break;
    case CAN_STA:
        v = (c->waiting ? STA_RBUF_RDY : 0) | (c->overrun ? STA_ORUN : 0) | (c->sending ? STA_TRANS_BUSY : STA_TBUF_RDY) |
            (c->sent_ok ? STA_TRANS_OVER : 0);
        break;
    case CAN_INT:
        v = c->flags;
        break;
    case CAN_RMCNT:
        v = c->waiting;
        break;
    case CAN_BUF ... CAN_BUF_END - 1:
        if (can_running(c) && c->waiting) {
            uint8_t w[13];

            can_to_words(&c->queue[c->head], w);
            v = w[(addr - CAN_BUF) / 4];
        } else {
            v = c->txbuf[(addr - CAN_BUF) / 4];
        }
        break;
    case CAN_RBACK ... CAN_RBACK_END - 1:
        v = c->txbuf[(addr - CAN_RBACK) / 4];
        break;
    }
    if (c->debug > 1) {
        fprintf(stderr, "can %12.6f r %03x = %08x\n", can_now(), (unsigned)addr, v);
    }
    return v;
}

static void can_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113Can *c = opaque;

    if (c->debug > 1) {
        fprintf(stderr, "can %12.6f w %03x = %08x\n", can_now(), (unsigned)addr, (uint32_t)value);
    }
    switch (addr) {
    case CAN_MSEL:
        if ((value & MSEL_RESET) && can_running(c)) {
            /* off the bus: nothing under way, nothing waiting */
            timer_del(c->out);
            c->sending = false;
            c->waiting = 0;
            c->flags &= ~(INT_RBUF | INT_TBUF);
        }
        c->regs[CAN_MSEL / 4] = value;
        can_update(c);
        return;
    case CAN_CMD:
        if (!can_running(c)) {
            return;
        }
        if (value & CMD_ABORT) {
            timer_del(c->out);
            c->sending = false;
        }
        if ((value & (CMD_SEND | CMD_SELF)) && !c->sending) {
            unsigned bits = (47 + 8 * (c->txbuf[0] & 0xf)) * 6 / 5, rate = can_bitrate(c);

            c->sending = true;
            c->sent_ok = false;
            c->self = (value & CMD_SELF) || (c->regs[CAN_MSEL / 4] & MSEL_LOOPBACK);
            timer_mod(c->out, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)bits * NANOSECONDS_PER_SECOND / (rate >= 1000 && rate <= 1000000 ? rate : 500000));
        }
        if ((value & CMD_RELEASE) && c->waiting) {
            c->head = (c->head + 1) % CAN_QUEUE;
            if (--c->waiting) {
                c->flags |= INT_RBUF;
            }
        }
        if (value & CMD_CLEAR_ORUN) {
            c->overrun = false;
        }
        can_update(c);
        return;
    case CAN_STA:
    case CAN_RMCNT:
        return;
    case CAN_INT:
        c->flags &= ~(uint32_t)value;
        if (c->waiting) {
            c->flags |= INT_RBUF;       /* a frame that waits goes on saying so */
        }
        can_update(c);
        return;
    case CAN_BUF ... CAN_BUF_END - 1:
        c->txbuf[(addr - CAN_BUF) / 4] = value;
        return;
    }
    if (addr < sizeof(c->regs)) {
        c->regs[addr / 4] = value;
    }
    if (addr == CAN_INTEN) {
        can_update(c);
    }
}

static const MemoryRegionOps can_ops = {
    .read = can_read,
    .write = can_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

void t113_can_reset(T113Can *c)
{
    timer_del(c->out);
    memset(c->regs, 0, sizeof(c->regs));
    memset(c->txbuf, 0, sizeof(c->txbuf));
    c->regs[CAN_MSEL / 4] = MSEL_RESET;
    c->flags = 0;
    c->sending = c->sent_ok = c->overrun = false;
    c->head = c->waiting = 0;
    can_update(c);
}

void t113_can_listen(T113Can *c, void (*sent)(void *opaque, const T113CanFrame *f), void *opaque)
{
    c->sent = sent;
    c->sent_opaque = opaque;
}

bool t113_can_receive(T113Can *c, const T113CanFrame *f)
{
    return can_put(c, f);
}

int t113_can_room(T113Can *c)
{
    return can_running(c) ? CAN_QUEUE - c->waiting : 0;
}

char *t113_can_status(T113Can *c)
{
    uint32_t mode = c->regs[CAN_MSEL / 4];
    GString *out = g_string_new(NULL);
    unsigned i, n = MIN(c->kept_n, CAN_KEPT);

    g_string_append_printf(out, "{\"mode\": \"%s\", \"bitrate\": %u, \"sent\": %" PRIu64 ", \"received\": %" PRIu64
                           ", \"lost\": %" PRIu64 ", \"waiting\": %u, \"last\": [",
                           mode & MSEL_RESET ? "reset" : mode & MSEL_LISTEN ? "listen" : mode & MSEL_LOOPBACK ? "loopback" : "normal",
                           can_running(c) ? can_bitrate(c) : 0, c->n_sent, c->n_received, c->n_lost, c->waiting);
    for (i = 0; i < n; i++) {
        const CanSeen *k = &c->kept[(c->kept_n - n + i) % CAN_KEPT];
        int b;

        g_string_append_printf(out, "%s{\"t\": %.6f, \"dir\": \"%s\", \"id\": \"%x\", \"data\": \"", i ? ", " : "", k->at,
                               k->sent ? "tx" : "rx", k->f.id);
        for (b = 0; b < k->f.len; b++) {
            g_string_append_printf(out, "%02x", k->f.data[b]);
        }
        g_string_append(out, "\"}");
    }
    g_string_append(out, "]}");
    return g_string_free(out, FALSE);
}

void t113_can_trace(T113Can *c, int level)
{
    c->debug = level;
}

T113Can *t113_can_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq)
{
    T113Can *c = g_new0(T113Can, 1);
    const char *debug = scribbler_getenv("CAN_DEBUG");

    c->irq = irq;
    c->debug = debug ? MAX(atoi(debug), 1) : 0;
    c->out = timer_new_ns(QEMU_CLOCK_VIRTUAL, can_out, c);
    memory_region_init_io(&c->mmio, NULL, &can_ops, c, "t113.can", 0x400);
    memory_region_add_subregion(sysmem, base, &c->mmio);
    t113_can_reset(c);
    return c;
}
