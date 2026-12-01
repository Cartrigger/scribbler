/*
 * A bxCAN-style CAN controller (bxcan.h): the register model of ST's bxCAN, which GigaDevice's
 * GD32F30x CAN0 has under other names (CTL, STAT, TSTAT, RFIFO0/1, INTEN, ERR, BT; TMI/TMP/
 * TMDATA0/1 for three mailboxes; RFIFOMI/MP/MDATA0/1 for two receive FIFOs of three; FCTL,
 * FMCFG, FSCFG, FAFIFO, FW and 28 filter banks) and WCH's CH32V20x has too.  Register offsets
 * and bits: GigaDevice's GD32F30x firmware library (gd32f30x_can.h) and ST's RM0008.
 *
 * What Creality's units' programs need of it (units-firmware-can.md 7.1): the initialisation
 * and sleep handshake (IWS / SLPWS follow IWMOD / SLPWMOD at once), three mailboxes that send in
 * the order of their identifiers or of their requests (TFO), a frame time after the request,
 * then "transmitted, no error" and "mailbox empty"; two FIFOs with the filters really deciding
 * which frame goes where (the mini routes 3a1 to FIFO 1 only; the tag reader takes everything
 * and sorts in software); FIFO full and overrun; the four interrupt lines; loop-back and silent
 * mode for the programs' own tests.  Not here: errors of any kind (every frame is acknowledged:
 * the bus always has a node that listens), time-triggered mode, time stamps, wake-up by the bus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef BXCAN_TEST
#include <stdio.h>
#include <string.h>
#else
#include "qemu/osdep.h"
#endif
#include "bxcan.h"

#define CTL_IWMOD       (1u << 0)
#define CTL_SLPWMOD     (1u << 1)
#define CTL_TFO         (1u << 2)
#define CTL_RFOD        (1u << 3)
#define CTL_SWRST       (1u << 15)
#define BT_LCMOD        (1u << 30)
#define BT_SCMOD        (1u << 31)
#define TI_TEN          (1u << 0)

bool bxcan_on_bus(const BxCan *c)
{
    return !(c->ctl & (CTL_IWMOD | CTL_SLPWMOD));
}

int64_t bxcan_frame_ns(const BxCan *c, int len, bool ext)
{
    int64_t psc = (c->bt & 0x3ff) + 1, quanta = 1 + ((c->bt >> 16 & 15) + 1) + ((c->bt >> 20 & 7) + 1);
    int64_t bits = ((ext ? 67 : 47) + 8 * len) * 6 / 5;  /* a fifth more for the stuffed bits */

    return bits * quanta * psc * 1000000000ll / (c->clock_hz ? c->clock_hz : 60000000);
}

static void irqs(BxCan *c)
{
    struct BxCanFifo *f0 = &c->fifo[0], *f1 = &c->fifo[1];

    if (!c->irq) {
        return;
    }
    c->irq(c->opaque, BXCAN_IRQ_TX, (c->inten & 1) && (c->tstat & (1u | 1u << 8 | 1u << 16)));
    c->irq(c->opaque, BXCAN_IRQ_RX0, ((c->inten >> 1 & 1) && f0->n) || ((c->inten >> 2 & 1) && f0->full) || ((c->inten >> 3 & 1) && f0->over));
    c->irq(c->opaque, BXCAN_IRQ_RX1, ((c->inten >> 4 & 1) && f1->n) || ((c->inten >> 5 & 1) && f1->full) || ((c->inten >> 6 & 1) && f1->over));
    c->irq(c->opaque, BXCAN_IRQ_SCE, false);
}

void bxcan_reset(BxCan *c)
{
    c->ctl = 0x00010002;                        /* asleep */
    c->stat = 0;
    c->tstat = 0;
    c->inten = c->err = 0;
    c->bt = 0x01230000;
    memset(c->tx, 0, sizeof(c->tx));
    memset(c->fifo, 0, sizeof(c->fifo));
    c->sending = -1;
    c->fctl = 0x2a1c0e01;
    c->fmcfg = c->fscfg = c->fafifo = c->fw = 0;
    memset(c->fr, 0, sizeof(c->fr));
    if (c->wake_at) {
        c->wake_at(c->opaque, -1);
    }
    irqs(c);
}

/* ---- receiving ---- */

/* the frame as the identifier registers have it, 32-bit filter scale */
static uint32_t id32(const BxCanFrame *f)
{
    return (f->ext ? f->id << 3 | 4 : f->id << 21) | (f->rtr ? 2 : 0);
}

/* ... and 16-bit scale: the standard identifier, RTR, IDE, the extended one's top three bits */
static uint32_t id16(const BxCanFrame *f)
{
    uint32_t std = f->ext ? f->id >> 18 : f->id, ext_top = f->ext ? f->id >> 15 & 7 : 0;

    return (std & 0x7ff) << 5 | (f->rtr ? 1 << 4 : 0) | (f->ext ? 1 << 3 : 0) | ext_top;
}

/* which filter takes the frame: its FIFO, and its number among that FIFO's filters (FMI); false: none */
static bool filter(BxCan *c, const BxCanFrame *f, int *fifo, int *fmi)
{
    int count[2] = { 0, 0 }, b, k;

    if (c->fctl & 1) {
        return false;                           /* the filters are being set up: nothing passes */
    }
    for (b = 0; b < BXCAN_BANKS; b++) {
        int to = c->fafifo >> b & 1;
        bool on = c->fw >> b & 1, list = c->fmcfg >> b & 1, wide = c->fscfg >> b & 1;
        uint32_t r0 = c->fr[b][0], r1 = c->fr[b][1];
        int n = wide ? (list ? 2 : 1) : (list ? 4 : 2);

        for (k = 0; k < n && on; k++) {
            bool hit;

            if (wide && !list) {
                hit = ((id32(f) ^ r0) & r1) == 0;
            } else if (wide) {
                hit = id32(f) == (k ? r1 : r0);
            } else if (!list) {
                uint32_t r = k ? r1 : r0;

                hit = ((id16(f) ^ (r & 0xffff)) & (r >> 16)) == 0;
            } else {
                uint32_t r = k < 2 ? r0 : r1;

                hit = id16(f) == (k & 1 ? r >> 16 : r & 0xffff);
            }
            if (hit) {
                *fifo = to;
                *fmi = count[to] + k;
                return true;
            }
        }
        count[to] += n;
    }
    return false;
}

static bool take(BxCan *c, const BxCanFrame *f)
{
    struct BxCanFifo *q;
    int fifo, fmi, at;

    if (!filter(c, f, &fifo, &fmi)) {
        return false;
    }
    q = &c->fifo[fifo];
    if (q->n == 3) {
        q->over = true;
        c->frames_lost++;
        if (c->ctl & CTL_RFOD) {
            irqs(c);
            return true;                        /* the FIFO keeps what it has; the new one is lost */
        }
        at = (q->head + 2) % 3;                 /* the newest is overwritten */
    } else {
        at = (q->head + q->n) % 3;
        q->n++;
    }
    q->m[at].ri = id32(f);
    q->m[at].rp = (f->len > 8 ? 8 : f->len) | (fmi & 0xff) << 8;
    q->m[at].d0 = f->data[0] | f->data[1] << 8 | f->data[2] << 16 | (uint32_t)f->data[3] << 24;
    q->m[at].d1 = f->data[4] | f->data[5] << 8 | f->data[6] << 16 | (uint32_t)f->data[7] << 24;
    q->full = q->n == 3;
    c->frames_in++;
    irqs(c);
    return true;
}

bool bxcan_receive(BxCan *c, const BxCanFrame *f)
{
    if (!bxcan_on_bus(c) || (c->bt & BT_LCMOD)) {
        return false;                           /* not on the bus, or in loop-back: it hears only itself */
    }
    return take(c, f);
}

/* ---- sending ---- */

/* the lower wins the bus: a standard identifier against the top 11 bits of an extended one */
static uint32_t priority(uint32_t ti)
{
    return ti & 4 ? ti >> 3 : (ti >> 21) << 18;
}

static void tx_start(BxCan *c, int64_t now)
{
    int k, best = -1;

    if (c->sending >= 0 || !bxcan_on_bus(c)) {
        return;
    }
    for (k = 0; k < 3; k++) {
        if (!(c->tx[k].ti & TI_TEN)) {
            continue;
        }
        if (best < 0) {
            best = k;
        } else if (c->ctl & CTL_TFO ? c->tx[k].order < c->tx[best].order : priority(c->tx[k].ti) < priority(c->tx[best].ti)) {
            best = k;
        }
    }
    if (best < 0) {
        if (c->wake_at) {
            c->wake_at(c->opaque, -1);
        }
        return;
    }
    c->sending = best;
    c->sent_at = now + bxcan_frame_ns(c, c->tx[best].tp & 15, c->tx[best].ti & 4);
    if (c->wake_at) {
        c->wake_at(c->opaque, c->sent_at);
    }
}

void bxcan_tick(BxCan *c, int64_t now)
{
    struct BxCanMailbox *m;
    BxCanFrame f;
    int k = c->sending, i;

    if (k < 0 || now < c->sent_at) {
        if (k >= 0 && c->wake_at) {
            c->wake_at(c->opaque, c->sent_at);
        }
        return;
    }
    m = &c->tx[k];
    c->sending = -1;
    if (m->ti & TI_TEN) {
        f.ext = m->ti >> 2 & 1;
        f.rtr = m->ti >> 1 & 1;
        f.id = f.ext ? m->ti >> 3 : m->ti >> 21;
        f.len = (m->tp & 15) > 8 ? 8 : m->tp & 15;
        for (i = 0; i < 8; i++) {
            f.data[i] = (i < 4 ? m->d0 : m->d1) >> (8 * (i & 3));
        }
        m->ti &= ~TI_TEN;
        c->tstat = (c->tstat & ~(0xffu << (8 * k))) | 3u << (8 * k);       /* transmitted, without error */
        c->frames_out++;
        if (!(c->bt & BT_SCMOD) && c->send) {
            c->send(c->opaque, &f);
        }
        if (c->bt & BT_LCMOD) {
            take(c, &f);                        /* loop-back: it receives its own */
        }
    }
    irqs(c);
    tx_start(c, now);
}

/* ---- registers ---- */

static uint32_t tstat(BxCan *c)
{
    uint32_t v = c->tstat & 0x00ffffff, empty = 0;
    int k, code = -1;

    for (k = 2; k >= 0; k--) {
        if (!(c->tx[k].ti & TI_TEN)) {
            empty |= 1 << k;
            code = k;                           /* the lowest empty one */
        }
    }
    return v | (uint32_t)(code < 0 ? 0 : code) << 24 | empty << 26;
}

uint32_t bxcan_read(BxCan *c, unsigned reg, int64_t now)
{
    if (reg >= 0x180 && reg < 0x1b0) {
        struct BxCanMailbox *m = &c->tx[(reg - 0x180) / 16];

        switch (reg & 15) {
        case 0x0: return m->ti;
        case 0x4: return m->tp;
        case 0x8: return m->d0;
        case 0xc: return m->d1;
        }
    }
    if (reg >= 0x1b0 && reg < 0x1d0) {
        struct BxCanFifo *q = &c->fifo[(reg - 0x1b0) / 16];

        if (!q->n) {
            return 0;
        }
        switch (reg & 15) {
        case 0x0: return q->m[q->head].ri;
        case 0x4: return q->m[q->head].rp;
        case 0x8: return q->m[q->head].d0;
        case 0xc: return q->m[q->head].d1;
        }
    }
    if (reg >= 0x240 && reg < 0x240 + 8 * BXCAN_BANKS) {
        return c->fr[(reg - 0x240) / 8][(reg >> 2) & 1];
    }
    switch (reg) {
    case 0x000: return c->ctl;
    case 0x004:
        /* the modes are the ones asked for; the line reads recessive */
        return (c->stat & 0x1c) | (c->ctl & CTL_IWMOD ? 1 : 0) | ((c->ctl & CTL_SLPWMOD) && !(c->ctl & CTL_IWMOD) ? 2 : 0) | 1u << 11;
    case 0x008: return tstat(c);
    case 0x00c: case 0x010:
        {
            struct BxCanFifo *q = &c->fifo[(reg - 0x00c) / 4];

            return q->n | (q->full ? 8 : 0) | (q->over ? 16 : 0);
        }
    case 0x014: return c->inten;
    case 0x018: return c->err;
    case 0x01c: return c->bt;
    case 0x200: return c->fctl;
    case 0x204: return c->fmcfg;
    case 0x20c: return c->fscfg;
    case 0x214: return c->fafifo;
    case 0x21c: return c->fw;
    }
    return 0;
}

void bxcan_write(BxCan *c, unsigned reg, uint32_t val, int64_t now)
{
    uint32_t mask = (1u << BXCAN_BANKS) - 1;

    if (reg >= 0x180 && reg < 0x1b0) {
        int k = (reg - 0x180) / 16;
        struct BxCanMailbox *m = &c->tx[k];

        switch (reg & 15) {
        case 0x0:
            if (m->ti & TI_TEN) {
                return;                         /* (a pending mailbox is not written) */
            }
            m->ti = val;
            if (val & TI_TEN) {
                m->order = ++c->asked;
                c->tstat &= ~(0x0fu << (8 * k));
                tx_start(c, now);
            }
            break;
        case 0x4: m->tp = val; break;
        case 0x8: m->d0 = val; break;
        case 0xc: m->d1 = val; break;
        }
        return;
    }
    if (reg >= 0x1b0 && reg < 0x1d0) {
        return;
    }
    if (reg >= 0x240 && reg < 0x240 + 8 * BXCAN_BANKS) {
        c->fr[(reg - 0x240) / 8][(reg >> 2) & 1] = val;
        return;
    }
    switch (reg) {
    case 0x000:
        if (val & CTL_SWRST) {
            void (*wake_at)(void *, int64_t) = c->wake_at;

            bxcan_reset(c);
            c->wake_at = wake_at;
            return;
        }
        c->ctl = val & 0x000100ff;
        if (!bxcan_on_bus(c) && c->sending >= 0) {
            c->sending = -1;                    /* (into initialisation: what was going out is given up, the mailbox still pending) */
        }
        tx_start(c, now);
        break;
    case 0x004:
        c->stat &= ~(val & 0x1c);
        break;
    case 0x008:
        {
            int k;

            for (k = 0; k < 3; k++) {
                if (val >> (8 * k) & 1) {
                    c->tstat &= ~(0x0fu << (8 * k));
                }
                if ((val >> (8 * k + 7) & 1) && (c->tx[k].ti & TI_TEN) && c->sending != k) {
                    c->tx[k].ti &= ~TI_TEN;     /* given up */
                    c->tstat = (c->tstat & ~(0x0fu << (8 * k))) | 1u << (8 * k);
                }
            }
        }
        break;
    case 0x00c: case 0x010:
        {
            struct BxCanFifo *q = &c->fifo[(reg - 0x00c) / 4];

            if (val & 8) {
                q->full = false;
            }
            if (val & 16) {
                q->over = false;
            }
            if ((val & 32) && q->n) {           /* the oldest has been read */
                q->head = (q->head + 1) % 3;
                q->n--;
                q->full = false;
            }
        }
        break;
    case 0x014: c->inten = val & 0x00038f7f; break;
    case 0x018: break;
    case 0x01c: c->bt = val & 0xc37f03ff; break;
    case 0x200: c->fctl = val; break;
    case 0x204: c->fmcfg = val & mask; break;
    case 0x20c: c->fscfg = val & mask; break;
    case 0x214: c->fafifo = val & mask; break;
    case 0x21c: c->fw = val & mask; break;
    }
    irqs(c);
}

#ifdef BXCAN_TEST

static int failed;
static BxCanFrame out[16];
static int nout, lines[4];
static int64_t wake = -1;

static void expect(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    failed += !ok;
}

static void t_send(void *o, const BxCanFrame *f) { out[nout++ % 16] = *f; }
static void t_irq(void *o, int line, bool level) { lines[line] = level; }
static void t_wake(void *o, int64_t ns) { wake = ns; }

static BxCanFrame fr(uint32_t id, bool ext, int len, const char *data)
{
    BxCanFrame f = { .id = id, .ext = ext, .len = len };

    memcpy(f.data, data, len);
    return f;
}

static void put(BxCan *c, int k, uint32_t id, int len, const char *data, int64_t now)
{
    uint32_t d[2] = { 0, 0 };
    int i;

    for (i = 0; i < len; i++) {
        d[i / 4] |= (uint32_t)(uint8_t)data[i] << (8 * (i & 3));
    }
    bxcan_write(c, 0x184 + 16 * k, len, now);
    bxcan_write(c, 0x188 + 16 * k, d[0], now);
    bxcan_write(c, 0x18c + 16 * k, d[1], now);
    bxcan_write(c, 0x180 + 16 * k, id << 21 | 1, now);
}

int main(void)
{
    BxCan c = { .send = t_send, .irq = t_irq, .wake_at = t_wake, .clock_hz = 60000000 };
    BxCanFrame f;
    uint8_t rec[16];
    int64_t now = 0;

    bxcan_reset(&c);
    expect("asleep after reset", (bxcan_read(&c, 4, now) & 3) == 2 && !bxcan_on_bus(&c));
    bxcan_write(&c, 0, 1, now);
    expect("initialisation acknowledged", (bxcan_read(&c, 4, now) & 3) == 1);
    /* the mini's set-up: 500 kbit/s at 60 MHz (prescaler 12, bs1 7, bs2 2); bank 0 32-bit mask 3a1 -> FIFO 1; bank 1 ext 0x1234 exact -> FIFO 1 */
    bxcan_write(&c, 0x1c, 0 << 24 | 1 << 20 | 6 << 16 | 11, now);
    bxcan_write(&c, 0x200, 1, now);
    bxcan_write(&c, 0x20c, 3, now);
    bxcan_write(&c, 0x214, 3, now);
    bxcan_write(&c, 0x240, 0x3a1u << 21, now);
    bxcan_write(&c, 0x244, 0xffe00004, now);
    bxcan_write(&c, 0x248, 0x1234u << 3 | 4, now);
    bxcan_write(&c, 0x24c, 0xfffffffc, now);
    bxcan_write(&c, 0x21c, 3, now);
    bxcan_write(&c, 0x200, 0, now);
    bxcan_write(&c, 0x14, 1 | 1 << 4, now);
    bxcan_write(&c, 0, 0, now);
    expect("on the bus", bxcan_on_bus(&c) && (bxcan_read(&c, 4, now) & 3) == 0);
    expect("frame time 500 kbit/s, 8 bytes: about 0.27 ms", bxcan_frame_ns(&c, 8, false) > 250000 && bxcan_frame_ns(&c, 8, false) < 280000);

    f = fr(0x3a1, false, 6, "\xf7\x01\x03\xff\x0a\x5c");
    expect("3a1 taken", bxcan_receive(&c, &f));
    f = fr(0x123, false, 2, "ab");
    expect("123 not", !bxcan_receive(&c, &f));
    f = fr(0x1234, true, 1, "x");
    expect("ext 1234 taken", bxcan_receive(&c, &f));
    expect("both in FIFO 1, its interrupt", (bxcan_read(&c, 0x10, now) & 3) == 2 && (bxcan_read(&c, 0xc, now) & 3) == 0 && lines[BXCAN_IRQ_RX1]);
    expect("the first: 3a1, 6 bytes, filter 0, data", bxcan_read(&c, 0x1c0, now) == 0x3a1u << 21 && (bxcan_read(&c, 0x1c4, now) & 0xff0f) == 6
           && bxcan_read(&c, 0x1c8, now) == 0xff0301f7);
    bxcan_write(&c, 0x10, 32, now);
    expect("the second: filter 1, extended", (bxcan_read(&c, 0x1c4, now) >> 8 & 0xff) == 1 && (bxcan_read(&c, 0x1c0, now) & 4));
    bxcan_write(&c, 0x10, 32, now);
    expect("empty, no interrupt", (bxcan_read(&c, 0x10, now) & 3) == 0 && !lines[BXCAN_IRQ_RX1]);
    f = fr(0x3a1, false, 1, "1");
    bxcan_receive(&c, &f);
    bxcan_receive(&c, &f);
    bxcan_receive(&c, &f);
    expect("full", (bxcan_read(&c, 0x10, now) & 0x1b) == 0x0b);
    bxcan_receive(&c, &f);
    expect("overrun", (bxcan_read(&c, 0x10, now) & 0x10) && c.frames_lost == 1);
    bxcan_write(&c, 0x10, 32 | 16, now);
    bxcan_write(&c, 0x10, 32, now);
    bxcan_write(&c, 0x10, 32, now);

    /* sending: 431 goes on the idle bus at once; of the two then waiting the lower identifier first */
    expect("three empty", (bxcan_read(&c, 8, now) >> 26 & 7) == 7 && (bxcan_read(&c, 8, now) >> 24 & 3) == 0);
    put(&c, 0, 0x431, 8, "\xf7\x01\x11\x00\xa0\x06\x00\x4d", now);
    put(&c, 1, 0x500, 2, "lo", now);
    put(&c, 2, 0x400, 2, "hi", now);
    expect("three pending", (bxcan_read(&c, 8, now) >> 26 & 7) == 0 && wake > 0);
    now = wake;
    bxcan_tick(&c, now);
    expect("431 out, mailbox 0 done, the next empty is 0", nout == 1 && out[0].id == 0x431 && out[0].len == 8 && out[0].data[4] == 0xa0
           && (bxcan_read(&c, 8, now) & 3) == 3 && (bxcan_read(&c, 8, now) >> 24 & 3) == 0);
    now = wake;
    bxcan_tick(&c, now);
    now = wake;
    bxcan_tick(&c, now);
    expect("then 400 before 500", nout == 3 && out[1].id == 0x400 && out[2].id == 0x500);
    bxcan_write(&c, 0x14, 1, now);
    expect("transmit interrupt", lines[BXCAN_IRQ_TX]);
    bxcan_write(&c, 8, 1 | 1 << 8 | 1 << 16, now);
    expect("cleared", !lines[BXCAN_IRQ_TX] && (bxcan_read(&c, 8, now) >> 26 & 7) == 7);

    /* loop-back: heard by itself only */
    bxcan_write(&c, 0, 1, now);
    bxcan_write(&c, 0x1c, c.bt | 1u << 30 | 1u << 31, now);
    bxcan_write(&c, 0x214, 0, now);
    bxcan_write(&c, 0, 0, now);
    put(&c, 2, 0x3a1, 3, "abc", now);
    now = wake;
    bxcan_tick(&c, now);
    expect("loop-back and silent: received, not on the bus", nout == 3 && (bxcan_read(&c, 0xc, now) & 3) == 1);

    f = fr(0x435, false, 5, "hello");
    bxcan_pack(&f, rec);
    bxcan_unpack(rec, &f);
    expect("record both ways", f.id == 0x435 && !f.ext && f.len == 5 && !memcmp(f.data, "hello", 5) && rec[1] == 4 && rec[4] == 5);
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}
#endif
