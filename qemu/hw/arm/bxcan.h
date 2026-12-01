/*
 * A CAN controller of the bxCAN kind (bxcan.c): ST's, GigaDevice's CAN0/CAN1 in the GD32F30x and
 * WCH's in the CH32V20x share the register model.  Plain C, no QEMU: a chip's model embeds it and
 * gives it the bus, its interrupt lines and the time.  A test of its own:
 *   cc -DBXCAN_TEST -o bxcantest bxcan.c && ./bxcantest
 *
 * Also the form a CAN frame takes on a socket between emulators (bxcan_pack / bxcan_unpack): 16
 * bytes, the identifier as a 32-bit little-endian word (bit 31: 29-bit identifier, bit 30: remote
 * request), the number of data bytes, three bytes of nothing, eight of data.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_BXCAN_H
#define HW_ARM_BXCAN_H

#include <stdint.h>
#include <stdbool.h>

typedef struct BxCanFrame {
    uint32_t id;                /* 11 bits, or 29 with `ext` */
    bool ext, rtr;
    uint8_t len;
    uint8_t data[8];
} BxCanFrame;

#define BXCAN_RECORD    16

static inline void bxcan_pack(const BxCanFrame *f, uint8_t out[BXCAN_RECORD])
{
    uint32_t id = (f->id & (f->ext ? 0x1fffffff : 0x7ff)) | (f->ext ? 1u << 31 : 0) | (f->rtr ? 1u << 30 : 0);
    int i;

    for (i = 0; i < 4; i++) {
        out[i] = id >> (8 * i);
    }
    out[4] = f->len > 8 ? 8 : f->len;
    out[5] = out[6] = out[7] = 0;
    for (i = 0; i < 8; i++) {
        out[8 + i] = f->data[i];
    }
}

static inline void bxcan_unpack(const uint8_t in[BXCAN_RECORD], BxCanFrame *f)
{
    uint32_t id = in[0] | in[1] << 8 | in[2] << 16 | (uint32_t)in[3] << 24;
    int i;

    f->ext = id >> 31 & 1;
    f->rtr = id >> 30 & 1;
    f->id = id & (f->ext ? 0x1fffffff : 0x7ff);
    f->len = in[4] > 8 ? 8 : in[4];
    for (i = 0; i < 8; i++) {
        f->data[i] = in[8 + i];
    }
}

/* the controller's interrupt lines */
enum { BXCAN_IRQ_TX, BXCAN_IRQ_RX0, BXCAN_IRQ_RX1, BXCAN_IRQ_SCE };

#define BXCAN_BANKS     28

typedef struct BxCan {
    /* given by the chip */
    void *opaque;
    void (*send)(void *opaque, const BxCanFrame *f);    /* a frame is out on the bus (acknowledged: always) */
    void (*irq)(void *opaque, int line, bool level);
    void (*wake_at)(void *opaque, int64_t ns);          /* call bxcan_tick() then (-1: nothing waits) */
    uint32_t clock_hz;                                  /* the clock the bit timing divides (APB1) */

    uint32_t ctl, stat, tstat, inten, err, bt;
    struct BxCanMailbox {
        uint32_t ti, tp, d0, d1;
        uint64_t order;                                 /* when it was asked to send */
    } tx[3];
    int sending;                                        /* the mailbox whose frame is on the bus; -1: none */
    int64_t sent_at;                                    /* ... when it will have gone */
    uint64_t asked;
    struct BxCanFifo {
        struct { uint32_t ri, rp, d0, d1; } m[3];
        int head, n;
        bool full, over;
    } fifo[2];
    uint32_t fctl, fmcfg, fscfg, fafifo, fw;
    uint32_t fr[BXCAN_BANKS][2];
    unsigned frames_out, frames_in, frames_lost;        /* counted, for a status */
} BxCan;

void bxcan_reset(BxCan *c);
uint32_t bxcan_read(BxCan *c, unsigned reg, int64_t now);
void bxcan_write(BxCan *c, unsigned reg, uint32_t val, int64_t now);
/* a frame from another node on the bus; false: not taken (no filter passes it, or the controller is not on the bus) */
bool bxcan_receive(BxCan *c, const BxCanFrame *f);
void bxcan_tick(BxCan *c, int64_t now);
/* how long a frame of so many data bytes is on the bus with this bit timing, ns */
int64_t bxcan_frame_ns(const BxCan *c, int len, bool ext);
bool bxcan_on_bus(const BxCan *c);

#endif
