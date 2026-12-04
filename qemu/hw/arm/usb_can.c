/*
 * A USB-to-CAN adapter a user plugs into a printer's USB socket, with a CAN bus behind it
 * (`scribbler attach ID usb-can`): the hardware for trying CAN devices on a printer that was never
 * sold with a CAN port.  Nothing of the host's USB or CAN.
 *
 * The adapter is a candleLight: USB 1d50:606f, one vendor interface with a bulk IN pipe 0x81 and a
 * bulk OUT pipe 0x02 - what Linux's gs_usb binds to; a full-speed device only, 32-byte packets,
 * as the real one (an STM32F072) is: behind a USB 2.0 hub it runs through the hub's transaction
 * translator.  Written from the protocol as the gs_usb
 * driver and the candleLight firmware document it (no code of either is in here):
 *   control requests to the interface (vendor, little-endian words):
 *     0 HOST_FORMAT   the host's byte order (0x0000beef): taken
 *     1 BITTIMING     prop_seg, phase_seg1, phase_seg2, sjw, brp: the bit rate is
 *                     48 MHz / (brp * (1 + prop_seg + phase_seg1 + phase_seg2))
 *     2 MODE          mode (0 reset, 1 start), flags (1 listen only, 2 loop-back, 4 triple sample)
 *     3 BERR          taken (error frames are always sent)
 *     4 BT_CONST      (in) features, clock, the timing limits: candleLight's 48 MHz, tseg1 1-16,
 *                     tseg2 1-8, sjw 4, brp 1-1024; features listen only, loop-back, triple sample,
 *                     identify
 *     5 DEVICE_CONFIG (in) one channel; software and hardware versions
 *     6 TIMESTAMP     (in) microseconds of the machine's time
 *     7 IDENTIFY      taken (the real one blinks its lights)
 *   anything else stalls: the later requests (GET_STATE, BT_CONST_EXT, ...) are only asked of an
 *   adapter whose features say it has them, and none of those are said.
 *   A CAN frame is one 20-byte transfer either way: echo_id, can_id (Linux's: bit 31 29-bit
 *   identifier, bit 30 remote, bit 29 error frame), dlc, channel, flags, reserved, 8 data bytes.
 *   A frame from the printer goes onto the bus and comes back on the IN pipe with its echo_id
 *   once it is out (that is how the driver counts it sent and frees its slot); frames from the
 *   bus come with echo_id ffffffff.  An IN transfer with nothing to give is NAKed.
 * Classic CAN only (11- or 29-bit identifiers, remote frames, 0 to 8 bytes): the printers'
 * kernels 5.10 and 5.16 have no CAN FD in gs_usb, and 6.1's uses it only with an adapter that
 * says FD; no hardware timestamps (20-byte frames).
 *
 * The bus is made here, one to an adapter.  On it:
 *   - the adapter (the printer);
 *   - scribbler's test peer: always there, acknowledges every frame as a listening node does,
 *     and sends what the property `send` is given ("123#DEADBEEF": cansend's words - three hex
 *     digits a standard identifier, eight an extended one, "R" a remote frame);
 *   - units=ID[:ID...]: character devices that are nodes in other programs - a unit's emulator
 *     or anything on a socket - with each frame as a 16-byte record both ways (bxcan.h).
 * Frames go out one at a time, a frame's time at the bus's rate apart (47 bits, 67 with a 29-bit
 * identifier, 8 a data byte, a fifth more for stuffing), each to every node but its sender.
 * bitrate=N is the bus's rate (500000); the property `control` "bitrate=N" changes it while it
 * runs (as if the other nodes had been set to another rate).
 * When the rate the printer set is not the bus's (within 1 %), nothing passes: the printer's
 * frames meet no acknowledgement - each is held, as a controller retrying, and answered with an
 * error frame (no ACK; error counters, warning and passive as the counter rises) - and what is
 * on the bus is not received by it.  Listen-only: the printer's frames are held, quietly.
 * Loop-back: the printer also gets its own frames as received.
 *
 * tap=FILE: what happens on the bus, as text - the machine's time in seconds, who sent it
 * ("printer", "peer", a unit's character device's id), the frame as ID#DATA; "x" lines for frames that did not pass and
 * why, "#" lines for what happened to the adapter.  status: JSON (the rate the printer set, the
 * bus's, passing, the controller's state, counters, the USB address).
 *
 * A bus alone, -device scribbler-can-bus,id=ID,units=A:B,bitrate=N,tap=FILE: the same bus with
 * no adapter on it - for a printer's own CAN controller, which is in its chip's emulator
 * (printer_boards.c can=ID: the U1's CAN connector on its main chip), and units in other
 * emulators; /machine/peripheral/ID has send, control and status.
 *
 * A test without QEMU: cc -DUSB_CAN_TEST -o usbcantest usb_can.c && ./usbcantest
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef USB_CAN_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#define UC_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/core/qdev-properties.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "qom/object.h"
#define UC_PRINTF(a, b) G_GNUC_PRINTF(a, b)
#endif
#include "bxcan.h"

/* ---- the adapter and its bus, plain C ---- */

#define GS_FRAME        20
#define GS_CLOCK        48000000u
#define GS_ECHO_RX      0xffffffffu
#define UC_IN_MAX       256             /* frames waiting for the IN pipe */
#define UC_BUS_MAX      256             /* frames waiting for the bus */
#define UC_HELD_MAX     32              /* the printer's frames nobody acknowledged */
#define UC_NODES        10              /* printer, peer, 8 units */

/* Linux's can_id bits and error frame contents (linux/can.h, linux/can/error.h: the interface) */
#define CANID_EFF       0x80000000u
#define CANID_RTR       0x40000000u
#define CANID_ERR       0x20000000u
#define CANERR_CRTL     0x00000004u
#define CANERR_ACK      0x00000020u
#define CANERR_CNT      0x00000200u
#define CANERR_CRTL_TX_WARNING  0x08
#define CANERR_CRTL_TX_PASSIVE  0x20

/* the MODE request's flags, and BT_CONST's features */
#define GS_LISTEN_ONLY  0x01
#define GS_LOOP_BACK    0x02
#define GS_TRIPLE       0x04
#define GS_IDENTIFY     0x20
#define GS_FEATURES     (GS_LISTEN_ONLY | GS_LOOP_BACK | GS_TRIPLE | GS_IDENTIFY)

enum { NODE_PRINTER, NODE_PEER, NODE_UNIT0 };
enum { ST_ACTIVE, ST_WARNING, ST_PASSIVE };

typedef struct UcCore UcCore;

struct UcCore {
    /* given by whoever has it */
    void *opaque;
    void (*say)(void *opaque, const char *line);                        /* a tap line, without the time */
    void (*to_unit)(void *opaque, int unit, const BxCanFrame *f);      /* a frame for a unit's node */
    int nunits;
    char unit_name[UC_NODES - NODE_UNIT0][24];     /* how the tap names each unit's node; "": unitN */
    bool no_adapter;                    /* a bus alone (scribbler-can-bus): no node is the adapter */

    uint32_t bitrate;                   /* the bus's */
    bool started;
    uint32_t flags;
    uint32_t timing[5];                 /* prop_seg, phase_seg1, phase_seg2, sjw, brp as set */
    uint32_t set_rate;                  /* what that makes; 0: never set */
    uint8_t in[UC_IN_MAX][GS_FRAME];
    int in_head, in_n;
    struct UcOnBus {
        BxCanFrame f;
        int from;
        uint32_t echo;
        int64_t due;
    } bus[UC_BUS_MAX];
    int nbus;
    int64_t free_at;
    struct {
        BxCanFrame f;
        uint32_t echo;
    } held[UC_HELD_MAX];
    int nheld;
    unsigned tec, rec;
    int state;
    uint64_t to_bus, from_bus, peer_sent, peer_heard, units_sent, not_passed, dropped, errors;
};

static void UC_PRINTF(2, 3) uc_say(UcCore *c, const char *fmt, ...)
{
    char line[256];
    va_list ap;

    if (!c->say) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    c->say(c->opaque, line);
}

/* "123#DEADBEEF", "12345678#", "123#R" */
static void uc_format(const BxCanFrame *f, char *out, size_t size)
{
    int n = snprintf(out, size, f->ext ? "%08X#" : "%03X#", f->id), i;

    if (f->rtr) {
        snprintf(out + n, size - n, "R%s", f->len ? (char[]) { (char)('0' + f->len), 0 } : "");
        return;
    }
    for (i = 0; i < f->len && n + 3 < (int)size; i++) {
        n += snprintf(out + n, size - n, "%02X", f->data[i]);
    }
}

static int uc_hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* cansend's words; false: not such */
static bool uc_parse(const char *text, BxCanFrame *f)
{
    const char *hash = strchr(text, '#'), *p;
    uint32_t id = 0;

    memset(f, 0, sizeof(*f));
    if (!hash || (hash - text != 3 && hash - text != 8)) {
        return false;
    }
    for (p = text; p < hash; p++) {
        if (uc_hex(*p) < 0) {
            return false;
        }
        id = id << 4 | uc_hex(*p);
    }
    f->ext = hash - text == 8;
    if (id > (f->ext ? 0x1fffffffu : 0x7ffu)) {
        return false;
    }
    f->id = id;
    p = hash + 1;
    if (*p == 'R' || *p == 'r') {
        f->rtr = true;
        f->len = p[1] >= '0' && p[1] <= '8' && !p[2] ? p[1] - '0' : 0;
        return !p[1] || (p[1] >= '0' && p[1] <= '8' && !p[2]);
    }
    while (*p) {
        if (*p == '.') {
            p++;
            continue;
        }
        if (uc_hex(p[0]) < 0 || uc_hex(p[1]) < 0 || f->len >= 8) {
            return false;
        }
        f->data[f->len++] = uc_hex(p[0]) << 4 | uc_hex(p[1]);
        p += 2;
    }
    return true;
}

static int64_t uc_frame_ns(uint32_t bitrate, const BxCanFrame *f)
{
    int64_t bits = (f->ext ? 67 : 47) + (f->rtr ? 0 : 8 * f->len);

    bits += bits / 5;
    return bitrate ? bits * 1000000000LL / bitrate : 0;
}

static bool uc_rate_ok(const UcCore *c)
{
    uint32_t a = c->set_rate, b = c->bitrate;

    return a && b && (uint64_t)(a > b ? a - b : b - a) * 100 <= b;
}

/* the printer's adapter takes part in the bus (sends and receives) */
static bool uc_passing(const UcCore *c)
{
    return c->started && uc_rate_ok(c);
}

static const char *uc_why(const UcCore *c)
{
    static char why[128];

    if (!c->started) {
        return "the printer's interface is down";
    }
    if (!uc_rate_ok(c)) {
        snprintf(why, sizeof(why), "the printer's adapter is at %u bit/s, the bus at %u", c->set_rate, c->bitrate);
        return why;
    }
    return "";
}

static const char *uc_node_name(const UcCore *c, int node, char *buf, size_t size)
{
    if (node == NODE_PRINTER) {
        return "printer";
    }
    if (node == NODE_PEER) {
        return "peer";
    }
    if (c->unit_name[node - NODE_UNIT0][0]) {
        return c->unit_name[node - NODE_UNIT0];
    }
    snprintf(buf, size, "unit%d", node - NODE_UNIT0 + 1);
    return buf;
}

static void uc_gs_frame(uint8_t out[GS_FRAME], uint32_t echo, const BxCanFrame *f, uint32_t extra_id)
{
    uint32_t id = f->id | (f->ext ? CANID_EFF : 0) | (f->rtr ? CANID_RTR : 0) | extra_id;
    int i;

    memset(out, 0, GS_FRAME);
    for (i = 0; i < 4; i++) {
        out[i] = echo >> (8 * i);
        out[4 + i] = id >> (8 * i);
    }
    out[8] = f->len;
    memcpy(out + 12, f->data, 8);
}

static void uc_to_printer(UcCore *c, const uint8_t frame[GS_FRAME])
{
    if (c->in_n >= UC_IN_MAX) {
        c->dropped++;
        return;
    }
    memcpy(c->in[(c->in_head + c->in_n) % UC_IN_MAX], frame, GS_FRAME);
    c->in_n++;
}

/* the next frame for the IN pipe; false: none */
static bool uc_take_in(UcCore *c, uint8_t out[GS_FRAME])
{
    if (!c->in_n) {
        return false;
    }
    memcpy(out, c->in[c->in_head], GS_FRAME);
    c->in_head = (c->in_head + 1) % UC_IN_MAX;
    c->in_n--;
    return true;
}

static void uc_queue(UcCore *c, const BxCanFrame *f, int from, uint32_t echo, int64_t now)
{
    struct UcOnBus *b;

    if (c->nbus >= UC_BUS_MAX) {
        c->dropped++;
        return;
    }
    if (c->free_at < now) {
        c->free_at = now;
    }
    c->free_at += uc_frame_ns(c->bitrate, f);
    b = &c->bus[c->nbus++];
    b->f = *f;
    b->from = from;
    b->echo = echo;
    b->due = c->free_at;
}

/* an error frame to the printer: nobody acknowledged its frame */
static void uc_no_ack(UcCore *c)
{
    BxCanFrame e = { .len = 8 };
    uint32_t id = CANERR_ACK | CANERR_CNT;
    int was = c->state;

    if (c->tec < 128) {
        c->tec += 8;
    }
    c->state = c->tec >= 128 ? ST_PASSIVE : c->tec >= 96 ? ST_WARNING : ST_ACTIVE;
    if (c->state != was) {
        id |= CANERR_CRTL;
        e.data[1] = c->state == ST_PASSIVE ? CANERR_CRTL_TX_PASSIVE : CANERR_CRTL_TX_WARNING;
    }
    e.data[6] = c->tec;
    e.data[7] = c->rec;
    c->errors++;
    if (c->started) {
        uint8_t g[GS_FRAME];

        uc_gs_frame(g, GS_ECHO_RX, &e, CANID_ERR | id);
        uc_to_printer(c, g);
    }
}

static void uc_reset(UcCore *c)
{
    c->started = false;
    c->flags = 0;
    c->in_n = 0;
    c->nheld = 0;
    c->tec = c->rec = 0;
    c->state = ST_ACTIVE;
}

static void uc_init(UcCore *c, uint32_t bitrate)
{
    c->bitrate = bitrate;
    c->free_at = 0;
    c->nbus = 0;
    memset(c->timing, 0, sizeof(c->timing));
    c->set_rate = 0;
    uc_reset(c);
}

/* the held frames go out once the rate agrees again */
static void uc_release(UcCore *c, int64_t now)
{
    int i;

    if (!uc_passing(c) || (c->flags & GS_LISTEN_ONLY) || !c->nheld) {
        return;
    }
    uc_say(c, "# %d held frame(s) of the printer's go out now", c->nheld);
    for (i = 0; i < c->nheld; i++) {
        uc_queue(c, &c->held[i].f, NODE_PRINTER, c->held[i].echo, now);
    }
    c->nheld = 0;
    c->tec = 0;
    c->state = ST_ACTIVE;
}

static void uc_set_bitrate(UcCore *c, uint32_t bitrate, int64_t now)
{
    c->bitrate = bitrate;
    uc_say(c, "# the bus is at %u bit/s now%s%s", bitrate, uc_passing(c) || !c->started ? "" : ": nothing passes - ", uc_why(c));
    uc_release(c, now);
}

/* a 20-byte frame from the printer (the OUT pipe) */
static void uc_from_printer(UcCore *c, const uint8_t *g, int n, int64_t now)
{
    uint8_t frame[GS_FRAME] = { 0 };
    uint32_t echo, id;
    BxCanFrame f = { 0 };
    char text[40];

    memcpy(frame, g, n < GS_FRAME ? n : GS_FRAME);
    echo = frame[0] | frame[1] << 8 | frame[2] << 16 | (uint32_t)frame[3] << 24;
    id = frame[4] | frame[5] << 8 | frame[6] << 16 | (uint32_t)frame[7] << 24;
    f.ext = id & CANID_EFF;
    f.rtr = id & CANID_RTR;
    f.id = id & (f.ext ? 0x1fffffff : 0x7ff);
    f.len = frame[8] > 8 ? 8 : frame[8];
    memcpy(f.data, frame + 12, 8);
    uc_format(&f, text, sizeof(text));
    if (!c->started || (id & CANID_ERR)) {
        uc_say(c, "x printer %s not sent: %s", text, c->started ? "an error frame is not sent" : "the interface is down");
        c->not_passed++;
        return;
    }
    if (!uc_passing(c) || (c->flags & GS_LISTEN_ONLY)) {
        bool quiet = c->flags & GS_LISTEN_ONLY;

        uc_say(c, "x printer %s not acknowledged: %s", text, quiet ? "the adapter is listen-only" : uc_why(c));
        c->not_passed++;
        if (c->nheld < UC_HELD_MAX) {
            c->held[c->nheld].f = f;
            c->held[c->nheld].echo = echo;
            c->nheld++;
        } else {
            c->dropped++;
        }
        if (!quiet) {
            uc_no_ack(c);
        }
        return;
    }
    uc_queue(c, &f, NODE_PRINTER, echo, now);
}

/* a frame from the peer or a unit, to go onto the bus; false: the bus's queue is full */
static bool uc_from_node(UcCore *c, int node, const BxCanFrame *f, int64_t now)
{
    if (c->nbus >= UC_BUS_MAX) {
        c->dropped++;
        return false;
    }
    if (node == NODE_PEER) {
        c->peer_sent++;
    } else {
        c->units_sent++;
    }
    uc_queue(c, f, node, 0, now);
    return true;
}

/* the frames whose time on the bus is over reach the others; the next time something is due (-1: none) */
static int64_t uc_run(UcCore *c, int64_t now)
{
    while (c->nbus && c->bus[0].due <= now) {
        struct UcOnBus b = c->bus[0];
        char text[40], buf[16];
        const char *who = uc_node_name(c, b.from, buf, sizeof(buf));
        uint8_t g[GS_FRAME];
        int i;

        memmove(c->bus, c->bus + 1, --c->nbus * sizeof(c->bus[0]));
        uc_format(&b.f, text, sizeof(text));
        uc_say(c, "%s %s", who, text);
        if (b.from != NODE_PEER) {
            c->peer_heard++;
        }
        for (i = 0; i < c->nunits; i++) {
            if (b.from != NODE_UNIT0 + i && c->to_unit) {
                c->to_unit(c->opaque, i, &b.f);
            }
        }
        if (c->no_adapter) {
            continue;
        }
        if (b.from == NODE_PRINTER) {
            c->to_bus++;
            if (c->started) {
                uc_gs_frame(g, b.echo, &b.f, 0);
                uc_to_printer(c, g);            /* the echo: it went out */
                if (c->flags & GS_LOOP_BACK) {
                    uc_gs_frame(g, GS_ECHO_RX, &b.f, 0);
                    uc_to_printer(c, g);
                }
            }
        } else if (uc_passing(c)) {
            uc_gs_frame(g, GS_ECHO_RX, &b.f, 0);
            uc_to_printer(c, g);
            c->from_bus++;
        } else {
            uc_say(c, "x %s %s not received by the printer: %s", who, text, uc_why(c));
            c->not_passed++;
        }
    }
    return c->nbus ? c->bus[0].due : -1;
}

/*
 * A vendor request to the interface: `in` from the device to the host.  The answer's length
 * (in), 0 (out: taken), -1: stall.
 */
static int uc_control(UcCore *c, bool in, int request, uint8_t *data, int length, int64_t now)
{
    uint32_t w[10];
    int i, n;

    switch (request | (in ? 0x100 : 0)) {
    case 0:                                     /* HOST_FORMAT */
    case 3:                                     /* BERR */
        return 0;
    case 7:                                     /* IDENTIFY */
        uc_say(c, "# identify %s (the real adapter blinks)", length >= 4 && data[0] ? "on" : "off");
        return 0;
    case 1:                                     /* BITTIMING */
        if (length < 20) {
            return -1;
        }
        for (i = 0; i < 5; i++) {
            c->timing[i] = data[4 * i] | data[4 * i + 1] << 8 | data[4 * i + 2] << 16 | (uint32_t)data[4 * i + 3] << 24;
        }
        n = 1 + c->timing[0] + c->timing[1] + c->timing[2];
        c->set_rate = c->timing[4] ? GS_CLOCK / (c->timing[4] * n) : 0;
        uc_say(c, "# bit timing set: %u bit/s (prop %u, phase %u + %u, sjw %u, brp %u); the bus is at %u%s", c->set_rate,
               c->timing[0], c->timing[1], c->timing[2], c->timing[3], c->timing[4], c->bitrate, uc_rate_ok(c) ? "" : " - they differ: nothing will pass");
        return 0;
    case 2: {                                   /* MODE */
        uint32_t mode, flags;

        if (length < 8) {
            return -1;
        }
        mode = data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24;
        flags = data[4] | data[5] << 8 | data[6] << 16 | (uint32_t)data[7] << 24;
        if (mode == 1) {
            uc_reset(c);
            c->started = true;
            c->flags = flags & GS_FEATURES;
            uc_say(c, "# started%s%s%s at %u bit/s%s%s", flags & GS_LISTEN_ONLY ? ", listen-only" : "", flags & GS_LOOP_BACK ? ", loop-back" : "",
                   flags & ~GS_FEATURES & 0xff ? ", unknown flags ignored" : "", c->set_rate,
                   uc_rate_ok(c) ? "" : ": nothing passes - ", uc_rate_ok(c) ? "" : uc_why(c));
        } else {
            if (c->started) {
                uc_say(c, "# stopped");
            }
            uc_reset(c);
        }
        return 0;
    }
    case 0x100 | 4:                             /* BT_CONST */
        w[0] = GS_FEATURES;
        w[1] = GS_CLOCK;
        w[2] = 1; w[3] = 16;                    /* tseg1 */
        w[4] = 1; w[5] = 8;                     /* tseg2 */
        w[6] = 4;                               /* sjw */
        w[7] = 1; w[8] = 1024; w[9] = 1;        /* brp */
        n = length < 40 ? length : 40;
        for (i = 0; i < n; i++) {
            data[i] = w[i / 4] >> (8 * (i % 4));
        }
        return n;
    case 0x100 | 5:                             /* DEVICE_CONFIG: reserved x3, channels - 1, software version, hardware version */
        memset(w, 0, 12);
        w[1] = 2;
        w[2] = 1;
        n = length < 12 ? length : 12;
        for (i = 0; i < n; i++) {
            data[i] = w[i / 4] >> (8 * (i % 4));
        }
        return n;
    case 0x100 | 6: {                           /* TIMESTAMP */
        uint32_t us = (uint32_t)(now / 1000);

        n = length < 4 ? length : 4;
        for (i = 0; i < n; i++) {
            data[i] = us >> (8 * i);
        }
        return n;
    }
    }
    return -1;
}

static const char *uc_state_name(const UcCore *c)
{
    return c->state == ST_PASSIVE ? "error-passive" : c->state == ST_WARNING ? "error-warning" : "error-active";
}

/* the adapter and its bus as JSON (without the USB address) */
static void uc_status(const UcCore *c, char *out, size_t size)
{
    snprintf(out, size, "\"chip\": \"gs_usb\", \"started\": %s, \"bitrate_set\": %u, \"bitrate\": %u, \"passing\": %s, \"why\": \"%s\", "
             "\"listen_only\": %s, \"loop_back\": %s, \"state\": \"%s\", \"tec\": %u, \"rec\": %u, \"held\": %d, "
             "\"to_bus\": %" PRIu64 ", \"from_bus\": %" PRIu64 ", \"peer_sent\": %" PRIu64 ", \"peer_heard\": %" PRIu64 ", "
             "\"units\": %d, \"units_sent\": %" PRIu64 ", \"not_passed\": %" PRIu64 ", \"errors\": %" PRIu64 ", \"dropped\": %" PRIu64,
             c->started ? "true" : "false", c->set_rate, c->bitrate, uc_passing(c) ? "true" : "false", uc_why(c),
             c->flags & GS_LISTEN_ONLY ? "true" : "false", c->flags & GS_LOOP_BACK ? "true" : "false", uc_state_name(c), c->tec, c->rec,
             c->nheld, c->to_bus, c->from_bus, c->peer_sent, c->peer_heard, c->nunits, c->units_sent, c->not_passed, c->errors, c->dropped);
}

#ifdef USB_CAN_TEST

/* ---- the test: what Linux's gs_usb does at probe, `ip link set canN up type can bitrate R`, cansend, candump ---- */

static int fails, checks;
static char said[64][160];
static int nsaid;
static BxCanFrame unit_got[16];
static int nunit_got;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void t_say(void *opaque, const char *line)
{
    if (nsaid < 64) {
        snprintf(said[nsaid++], sizeof(said[0]), "%s", line);
    }
}

static void t_unit(void *opaque, int unit, const BxCanFrame *f)
{
    if (nunit_got < 16) {
        unit_got[nunit_got++] = *f;
    }
}

static bool t_said(const char *part)
{
    int i;

    for (i = 0; i < nsaid; i++) {
        if (strstr(said[i], part)) {
            return true;
        }
    }
    return false;
}

static void t_words(uint8_t *out, const uint32_t *w, int n)
{
    int i;

    for (i = 0; i < 4 * n; i++) {
        out[i] = w[i / 4] >> (8 * (i % 4));
    }
}

static uint32_t t_word(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* the driver's ifup: bit timing for a rate (as the kernel's calculation picks for 48 MHz), then MODE start */
static void t_up(UcCore *c, uint32_t rate, uint32_t flags)
{
    /* 500 kbit/s: brp 6, 16 quanta (prop 6, ps1 7, ps2 2); 1 Mbit/s: brp 3; 250 kbit/s: brp 12 */
    uint32_t bt[5] = { 6, 7, 2, 1, 48000000 / (16 * rate) };
    uint32_t mode[2] = { 1, flags };
    uint8_t d[20];

    t_words(d, bt, 5);
    CHECK(uc_control(c, false, 1, d, 20, 0) == 0, "BITTIMING taken");
    t_words(d, mode, 2);
    CHECK(uc_control(c, false, 2, d, 8, 0) == 0, "MODE taken");
}

static void t_send(UcCore *c, uint32_t echo, uint32_t can_id, int dlc, const uint8_t *data, int64_t now)
{
    uint8_t g[GS_FRAME] = { 0 };
    uint32_t w[2] = { echo, can_id };

    t_words(g, w, 2);
    g[8] = dlc;
    memcpy(g + 12, data, dlc);
    uc_from_printer(c, g, GS_FRAME, now);
}

int main(void)
{
    UcCore c = { .say = t_say, .to_unit = t_unit, .nunits = 1 };
    uint8_t d[64], g[GS_FRAME];
    uint32_t hf[1] = { 0x0000beef };
    BxCanFrame f;
    char text[40];
    int64_t t = 1000000, next;
    int n;

    uc_init(&c, 500000);

    /* the probe: HOST_FORMAT, DEVICE_CONFIG, BT_CONST */
    t_words(d, hf, 1);
    CHECK(uc_control(&c, false, 0, d, 4, t) == 0, "HOST_FORMAT");
    n = uc_control(&c, true, 5, d, 12, t);
    CHECK(n == 12 && d[3] == 0 && t_word(d + 4) == 2 && t_word(d + 8) == 1, "DEVICE_CONFIG: one channel, versions");
    n = uc_control(&c, true, 4, d, 40, t);
    CHECK(n == 40 && t_word(d) == GS_FEATURES && t_word(d + 4) == 48000000 && t_word(d + 8) == 1 && t_word(d + 12) == 16
          && t_word(d + 16) == 1 && t_word(d + 20) == 8 && t_word(d + 24) == 4 && t_word(d + 28) == 1 && t_word(d + 32) == 1024
          && t_word(d + 36) == 1, "BT_CONST");
    CHECK(uc_control(&c, true, 11, d, 8, t) == -1, "an unknown request (GET_STATE) stalls");
    CHECK(uc_control(&c, false, 1, d, 8, t) == -1, "a short BITTIMING stalls");

    /* a frame before the interface is up: not sent */
    t_send(&c, 0, 0x123, 2, (uint8_t[]) { 1, 2 }, t);
    CHECK(c.nbus == 0 && t_said("x printer 123#0102 not sent: the interface is down"), "down: not sent");

    /* up at 500 kbit/s: a frame goes out, its echo comes back when its time on the bus is over */
    t_up(&c, 500000, 0);
    CHECK(c.started && c.set_rate == 500000 && uc_passing(&c), "up at 500000: %u", c.set_rate);
    t_send(&c, 3, 0x123, 4, (uint8_t[]) { 0xde, 0xad, 0xbe, 0xef }, t);
    next = uc_run(&c, t);
    CHECK(next == t + (47 + 32 + (47 + 32) / 5) * 2000, "the frame's time on the bus: %" PRId64, next - t);
    CHECK(!uc_take_in(&c, g), "no echo before the frame is out");
    uc_run(&c, next);
    CHECK(uc_take_in(&c, g) && t_word(g) == 3 && t_word(g + 4) == 0x123 && g[8] == 4 && g[12] == 0xde && g[15] == 0xef, "the echo");
    CHECK(t_said("printer 123#DEADBEEF") && nunit_got == 1 && unit_got[0].id == 0x123 && unit_got[0].len == 4, "the tap and the unit heard it");
    CHECK(c.to_bus == 1 && c.peer_heard == 1, "counted");

    /* an extended remote frame */
    t_send(&c, 4, CANID_EFF | CANID_RTR | 0x1abcdef0, 0, NULL, t);
    uc_run(&c, t + 10000000);
    CHECK(uc_take_in(&c, g) && t_word(g) == 4 && t_word(g + 4) == (CANID_EFF | CANID_RTR | 0x1abcdef0), "extended remote echo");
    CHECK(t_said("printer 1ABCDEF0#R"), "the tap: extended remote");

    /* the peer sends: the printer receives it with echo_id ffffffff */
    CHECK(uc_parse("7E8#0102030405060708", &f) && f.id == 0x7e8 && f.len == 8 && !f.ext, "parse standard");
    uc_from_node(&c, NODE_PEER, &f, t);
    uc_run(&c, t + 20000000);
    CHECK(uc_take_in(&c, g) && t_word(g) == GS_ECHO_RX && t_word(g + 4) == 0x7e8 && g[8] == 8 && g[19] == 8, "the peer's frame received");
    CHECK(nunit_got == 3 && unit_got[2].id == 0x7e8, "the unit heard the peer's frame too");
    /* a unit sends: the printer receives it, the unit does not hear itself */
    f.id = 0x431;
    f.len = 1;
    uc_from_node(&c, NODE_UNIT0, &f, t);
    uc_run(&c, t + 30000000);
    CHECK(uc_take_in(&c, g) && t_word(g + 4) == 0x431 && nunit_got == 3 && t_said("unit1 431#01"), "a unit's frame");

    /* parse / format */
    CHECK(uc_parse("12345678#", &f) && f.ext && f.id == 0x12345678 && f.len == 0, "parse extended");
    CHECK(uc_parse("123#R", &f) && f.rtr && f.len == 0, "parse remote");
    CHECK(uc_parse("123#R4", &f) && f.rtr && f.len == 4, "parse remote with a length");
    CHECK(uc_parse("123#11.22.33", &f) && f.len == 3 && f.data[2] == 0x33, "parse with dots");
    CHECK(!uc_parse("800#00", &f) && !uc_parse("12#00", &f) && !uc_parse("123#001", &f) && !uc_parse("123#000000000000000000", &f)
          && !uc_parse("123", &f) && !uc_parse("12G#", &f), "bad words refused");
    f = (BxCanFrame) { .id = 0x5, .len = 2, .data = { 0xab, 0x01 } };
    uc_format(&f, text, sizeof(text));
    CHECK(!strcmp(text, "005#AB01"), "format: %s", text);

    /* loop-back: the echo and the frame as received */
    t_up(&c, 500000, GS_LOOP_BACK);
    t_send(&c, 7, 0x100, 1, (uint8_t[]) { 9 }, t + 40000000);
    uc_run(&c, t + 50000000);
    CHECK(uc_take_in(&c, g) && t_word(g) == 7 && uc_take_in(&c, g) && t_word(g) == GS_ECHO_RX && t_word(g + 4) == 0x100, "loop-back");

    /* the printer at 250 kbit/s on a 500 kbit/s bus: nothing passes */
    t_up(&c, 250000, 0);
    CHECK(c.set_rate == 250000 && !uc_passing(&c) && t_said("they differ"), "mismatch seen");
    nsaid = 0;
    t_send(&c, 9, 0x123, 1, (uint8_t[]) { 1 }, t + 60000000);
    CHECK(c.nbus == 0 && c.nheld == 1 && t_said("not acknowledged: the printer's adapter is at 250000 bit/s, the bus at 500000"), "held");
    CHECK(uc_take_in(&c, g) && (t_word(g + 4) & (CANID_ERR | CANERR_ACK | CANERR_CNT)) == (CANID_ERR | CANERR_ACK | CANERR_CNT) && g[18] == 8,
          "an error frame: no ACK, tec 8");
    CHECK(!uc_take_in(&c, g), "no echo");
    f = (BxCanFrame) { .id = 0x222, .len = 0 };
    uc_from_node(&c, NODE_PEER, &f, t + 60000000);
    uc_run(&c, t + 70000000);
    CHECK(!uc_take_in(&c, g) && t_said("x peer 222# not received by the printer"), "the peer's frame not received: %s", said[nsaid - 1]);
    for (n = 0; n < 15; n++) {
        t_send(&c, 10 + n, 0x123, 0, NULL, t + 80000000);
    }
    while (uc_take_in(&c, g)) {
        if (t_word(g + 4) & CANERR_CRTL) {
            CHECK(g[13] == CANERR_CRTL_TX_WARNING || g[13] == CANERR_CRTL_TX_PASSIVE, "a state change: %02x", g[13]);
        }
    }
    CHECK(c.state == ST_PASSIVE && c.tec == 128, "error-passive: %s %u", uc_state_name(&c), c.tec);
    /* the bus is set to the printer's rate: what was held goes out, echoed */
    uc_set_bitrate(&c, 250000, t + 90000000);
    CHECK(uc_passing(&c) && c.nheld == 0 && c.nbus == 16 && c.state == ST_ACTIVE, "released: %d on the bus", c.nbus);
    uc_run(&c, t + 200000000);
    for (n = 0; uc_take_in(&c, g); n++) {
        CHECK(t_word(g) == (uint32_t)(n ? 9 + n : 9), "echo %d: %u", n, t_word(g));
    }
    CHECK(n == 16, "16 echoes: %d", n);

    /* reset (ifdown): held and queued for the printer forgotten */
    d[0] = 0;
    memset(d, 0, 8);
    CHECK(uc_control(&c, false, 2, d, 8, t) == 0 && !c.started, "reset");
    t_send(&c, 30, 0x1, 0, NULL, t);
    CHECK(c.nbus == 0, "down again");

    /* the status */
    uc_status(&c, (char *)d, 0);
    {
        char st[1024];

        uc_status(&c, st, sizeof(st));
        CHECK(strstr(st, "\"started\": false") && strstr(st, "\"bitrate\": 250000") && strstr(st, "\"why\": \"the printer's interface is down\""), "%s", st);
    }

    printf("usb_can: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}

#else

/* ---- what the adapter and a bus alone share: the units' sockets, the time, the tap ---- */

#define TYPE_SCRIBBLER_USB_CAN "scribbler-usb-can"
OBJECT_DECLARE_SIMPLE_TYPE(UsbCan, SCRIBBLER_USB_CAN)
#define TYPE_SCRIBBLER_CAN_BUS "scribbler-can-bus"
OBJECT_DECLARE_SIMPLE_TYPE(CanBusObj, SCRIBBLER_CAN_BUS)

#define UC_UNITS        (UC_NODES - NODE_UNIT0)

typedef struct UcHost UcHost;

typedef struct UcUnit {
    UcHost *h;
    int n;
    CharFrontend be;
    uint8_t rec[BXCAN_RECORD];
    int have;
} UcUnit;

struct UcHost {
    UcCore core;
    UcUnit unit[UC_UNITS];
    QEMUTimer *timer;
    FILE *tap;
    USBDevice *dev;                     /* the adapter's; NULL: a bus alone */
};

static int64_t uc_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void uc_tap(void *opaque, const char *line)
{
    UcHost *h = opaque;

    if (h->tap) {
        fprintf(h->tap, "%.6f %s\n", uc_now() / 1e9, line);
        fflush(h->tap);
    }
}

static void uc_unit_write(void *opaque, int unit, const BxCanFrame *f)
{
    UcHost *h = opaque;
    uint8_t rec[BXCAN_RECORD];

    bxcan_pack(f, rec);
    qemu_chr_fe_write(&h->unit[unit].be, rec, sizeof(rec));
}

/* after the core was given something: its timer, and the IN pipe woken if frames wait */
static void uc_after(UcHost *h)
{
    int64_t next = uc_run(&h->core, uc_now());

    if (next < 0) {
        timer_del(h->timer);
    } else {
        timer_mod(h->timer, next);
    }
    if (h->dev && h->core.in_n) {
        usb_wakeup(usb_ep_get(h->dev, USB_TOKEN_IN, 1), 0);
    }
}

static void uc_timer(void *opaque)
{
    uc_after(opaque);
}

static int uc_unit_can_receive(void *opaque)
{
    UcUnit *u = opaque;

    return BXCAN_RECORD - u->have;
}

static void uc_unit_receive(void *opaque, const uint8_t *buf, int size)
{
    UcUnit *u = opaque;
    UcHost *h = u->h;

    while (size > 0) {
        int n = MIN(size, BXCAN_RECORD - u->have);
        BxCanFrame f;

        memcpy(u->rec + u->have, buf, n);
        u->have += n;
        buf += n;
        size -= n;
        if (u->have < BXCAN_RECORD) {
            break;
        }
        u->have = 0;
        bxcan_unpack(u->rec, &f);
        uc_from_node(&h->core, NODE_UNIT0 + u->n, &f, uc_now());
    }
    uc_after(h);
}

static bool uc_host_start(UcHost *h, const char *units, const char *tap_file, uint32_t bitrate, Error **errp)
{
    int i;

    if (bitrate < 1000 || bitrate > 1000000) {
        error_setg(errp, "bitrate: the bus's rate, 1000 to 1000000");
        return false;
    }
    uc_init(&h->core, bitrate);
    h->core.opaque = h;
    h->core.say = uc_tap;
    h->core.to_unit = uc_unit_write;
    if (units && *units) {
        g_auto(GStrv) ids = g_strsplit(units, ":", -1);

        for (i = 0; ids[i]; i++) {
            Chardev *chr = qemu_chr_find(ids[i]);

            if (i >= UC_UNITS) {
                error_setg(errp, "units: %d at most", UC_UNITS);
                return false;
            }
            if (!chr) {
                error_setg(errp, "units: no character device \"%s\"", ids[i]);
                return false;
            }
            h->unit[i].h = h;
            h->unit[i].n = i;
            snprintf(h->core.unit_name[i], sizeof(h->core.unit_name[i]), "%s", ids[i]);
            if (!qemu_chr_fe_init(&h->unit[i].be, chr, errp)) {
                return false;
            }
            qemu_chr_fe_set_handlers(&h->unit[i].be, uc_unit_can_receive, uc_unit_receive, NULL, NULL, &h->unit[i], NULL, true);
            h->core.nunits = i + 1;
        }
    }
    if (tap_file && *tap_file) {
        h->tap = fopen(tap_file, "a");
        if (!h->tap) {
            warn_report("tap: cannot write %s", tap_file);
        }
    }
    h->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, uc_timer, h);
    return true;
}

static void uc_host_stop(UcHost *h)
{
    int i;

    uc_say(&h->core, "# %s", h->dev ? "pulled out" : "the bus is gone");
    if (h->timer) {
        timer_free(h->timer);
        h->timer = NULL;
    }
    for (i = 0; i < h->core.nunits; i++) {
        qemu_chr_fe_deinit(&h->unit[i].be, false);
    }
    h->core.nunits = 0;
    if (h->tap) {
        fclose(h->tap);
        h->tap = NULL;
    }
}

static bool uc_host_control(UcHost *h, const char *value, Error **errp)
{
    unsigned long rate;
    char *end;

    if (strncmp(value, "bitrate=", 8) || (rate = strtoul(value + 8, &end, 10), *end) || rate < 1000 || rate > 1000000) {
        error_setg(errp, "control: bitrate=N (the bus's rate, 1000 to 1000000)");
        return false;
    }
    uc_set_bitrate(&h->core, rate, uc_now());
    uc_after(h);
    return true;
}

static void uc_host_send(UcHost *h, const char *value, Error **errp)
{
    BxCanFrame f;

    if (!h->timer) {
        error_setg(errp, "send: the bus is not running");
        return;
    }
    if (!uc_parse(value, &f)) {
        error_setg(errp, "send: ID#DATA - three hex digits (a standard identifier, up to 7FF) or eight (an extended one), '#', "
                   "up to 8 bytes in hex (123#DEADBEEF), or R for a remote frame (123#R) - not \"%s\"", value);
        return;
    }
    if (!uc_from_node(&h->core, NODE_PEER, &f, uc_now())) {
        error_setg(errp, "send: the bus has %d frames waiting already", UC_BUS_MAX);
        return;
    }
    uc_after(h);
}

/* ---- the USB device ---- */

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL, STR_IFACE };

struct UsbCan {
    USBDevice dev;
    UcHost h;
    uint32_t bitrate;
    char *units, *tap_file;
};

static const USBDescStrings uc_strings = {
    [STR_MANUFACTURER] = "bytewerk",
    [STR_PRODUCT] = "candleLight USB to CAN adapter",
    [STR_SERIAL] = "SCRIBBLERCAN",
    [STR_IFACE] = "gs_usb interface",
};

#define UC_IFACE(size) { \
    .bInterfaceNumber = 0, .bNumEndpoints = 2, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0xff, .bInterfaceProtocol = 0xff, \
    .iInterface = STR_IFACE, \
    .eps = (USBDescEndpoint[]) { \
        { .bEndpointAddress = USB_DIR_IN | 0x01, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = (size) }, \
        { .bEndpointAddress = USB_DIR_OUT | 0x02, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = (size) }, \
    } }

static const USBDescIface uc_iface_full = UC_IFACE(32);

#define UC_DEVICE(ep0, iface) { \
    .bcdUSB = 0x0200, .bMaxPacketSize0 = (ep0), .bNumConfigurations = 1, \
    .confs = (USBDescConfig[]) { { .bNumInterfaces = 1, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE, \
                                   .bMaxPower = 75, .nif = 1, .ifs = (iface) } } }

static const USBDescDevice uc_full = UC_DEVICE(64, &uc_iface_full);

static const USBDesc uc_desc = {
    .id = { .idVendor = 0x1d50, .idProduct = 0x606f, .bcdDevice = 0x0000, .iManufacturer = STR_MANUFACTURER,
            .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL },
    .full = &uc_full,
    .str = uc_strings,
};

static void uc_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    UsbCan *s = SCRIBBLER_USB_CAN(dev);
    int n;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    if ((request >> 8 & 0x7f) != 0x41 && (request >> 8 & 0x7f) != 0x40) {
        p->status = USB_RET_STALL;              /* not a vendor request to the interface or the device */
        return;
    }
    n = uc_control(&s->h.core, request & (USB_DIR_IN << 8), request & 0xff, data, length, uc_now());
    if (n < 0) {
        p->status = USB_RET_STALL;
        return;
    }
    if (request & (USB_DIR_IN << 8)) {
        p->actual_length = n;
    }
    uc_after(&s->h);
}

static void uc_handle_data(USBDevice *dev, USBPacket *p)
{
    UsbCan *s = SCRIBBLER_USB_CAN(dev);

    if (p->pid == USB_TOKEN_OUT && p->ep->nr == 2) {
        uint8_t f[GS_FRAME] = { 0 };

        if (s->h.core.nbus >= UC_BUS_MAX - 1) {
            p->status = USB_RET_NAK;            /* the bus is busy: the host tries again */
            return;
        }
        usb_packet_copy(p, f, MIN(p->iov.size, GS_FRAME));
        uc_from_printer(&s->h.core, f, GS_FRAME, uc_now());
        uc_after(&s->h);
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep->nr == 1) {
        uint8_t f[GS_FRAME];

        if (p->iov.size < GS_FRAME || !uc_take_in(&s->h.core, f)) {
            p->status = USB_RET_NAK;
            return;
        }
        usb_packet_copy(p, f, GS_FRAME);
        return;
    }
    p->status = USB_RET_STALL;
}

static void uc_handle_reset(USBDevice *dev)
{
    uc_reset(&SCRIBBLER_USB_CAN(dev)->h.core);
}

static void uc_set_control(Object *obj, const char *value, Error **errp)
{
    UsbCan *s = SCRIBBLER_USB_CAN(obj);

    if (uc_host_control(&s->h, value, errp)) {
        s->bitrate = s->h.core.bitrate;
    }
}

static void uc_set_send(Object *obj, const char *value, Error **errp)
{
    uc_host_send(&SCRIBBLER_USB_CAN(obj)->h, value, errp);
}

static char *uc_get_status(Object *obj, Error **errp)
{
    UsbCan *s = SCRIBBLER_USB_CAN(obj);
    char core[1024];

    uc_status(&s->h.core, core, sizeof(core));
    return g_strdup_printf("{%s, \"address\": %d}", core, s->dev.addr);
}

static void uc_realize(USBDevice *dev, Error **errp)
{
    UsbCan *s = SCRIBBLER_USB_CAN(dev);
    const char *id = DEVICE(dev)->id;

    s->h.dev = dev;
    if (!uc_host_start(&s->h, s->units, s->tap_file, s->bitrate, errp)) {
        return;
    }
    if (!dev->serial) {
        /* how the launcher tells this adapter from other gs_usb devices of the printer (the U1's main chip) */
        dev->serial = g_strdup_printf("SCRIBBLERCAN%s%s", id ? "-" : "", id ? id : "");
    }
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    uc_say(&s->h.core, "# plugged in: gs_usb (1d50:606f, a candleLight), the bus at %u bit/s, %d unit(s) on it", s->bitrate, s->h.core.nunits);
}

static void uc_unrealize(USBDevice *dev)
{
    uc_host_stop(&SCRIBBLER_USB_CAN(dev)->h);
}

static const Property uc_properties[] = {
    DEFINE_PROP_UINT32("bitrate", UsbCan, bitrate, 500000),
    DEFINE_PROP_STRING("units", UsbCan, units),
    DEFINE_PROP_STRING("tap", UsbCan, tap_file),
};

static void uc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = uc_realize;
    uc->unrealize = uc_unrealize;
    uc->product_desc = "USB to CAN adapter (candleLight, gs_usb) with a CAN bus";
    uc->usb_desc = &uc_desc;
    uc->handle_reset = uc_handle_reset;
    uc->handle_control = uc_handle_control;
    uc->handle_data = uc_handle_data;
    dc->desc = "A USB-to-CAN adapter (candleLight, gs_usb) with a CAN bus behind it: a test peer and nodes in other programs";
    dc->hotpluggable = true;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    device_class_set_props(dc, uc_properties);
    object_class_property_add_str(oc, "control", NULL, uc_set_control);
    object_class_property_add_str(oc, "send", NULL, uc_set_send);
    object_class_property_add_str(oc, "status", uc_get_status, NULL);
}

/*
 * ---- a bus alone: -device scribbler-can-bus,id=ID,units=A:B,bitrate=N,tap=FILE ----
 * A CAN bus whose nodes are all elsewhere - a printer's own CAN controller in its chip's emulator
 * (printer_boards.c can=), units' emulators - with the test peer and the tap; QOM
 * /machine/peripheral/ID has send, control and status as the adapter has.  A device on no bus
 * (as QEMU's generic loader is), given at the start.
 */

struct CanBusObj {
    DeviceState parent;
    UcHost h;
    uint32_t bitrate;
    char *units, *tap_file;
};

static void cb_realize(DeviceState *dev, Error **errp)
{
    CanBusObj *b = SCRIBBLER_CAN_BUS(dev);

    if (!uc_host_start(&b->h, b->units, b->tap_file, b->bitrate, errp)) {
        return;
    }
    b->h.core.no_adapter = true;
    uc_say(&b->h.core, "# a bus at %u bit/s, %d node(s) on it besides the test peer", b->bitrate, b->h.core.nunits);
}

static void cb_unrealize(DeviceState *dev)
{
    CanBusObj *b = SCRIBBLER_CAN_BUS(dev);

    if (b->h.timer) {
        uc_host_stop(&b->h);
    }
}

static void cb_set_control(Object *obj, const char *value, Error **errp)
{
    CanBusObj *b = SCRIBBLER_CAN_BUS(obj);

    if (!b->h.timer) {
        error_setg(errp, "control: the bus is not running");
    } else if (uc_host_control(&b->h, value, errp)) {
        b->bitrate = b->h.core.bitrate;
    }
}

static void cb_set_send(Object *obj, const char *value, Error **errp)
{
    uc_host_send(&SCRIBBLER_CAN_BUS(obj)->h, value, errp);
}

static char *cb_get_status(Object *obj, Error **errp)
{
    CanBusObj *b = SCRIBBLER_CAN_BUS(obj);
    char core[1024];

    uc_status(&b->h.core, core, sizeof(core));
    return g_strdup_printf("{%s, \"adapter\": false}", core);
}

static const Property cb_properties[] = {
    DEFINE_PROP_UINT32("bitrate", CanBusObj, bitrate, 500000),
    DEFINE_PROP_STRING("units", CanBusObj, units),
    DEFINE_PROP_STRING("tap", CanBusObj, tap_file),
};

static void cb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cb_realize;
    dc->unrealize = cb_unrealize;
    dc->desc = "A CAN bus with a test peer, whose nodes are in other programs (a chip's CAN controller, units)";
    dc->user_creatable = true;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, cb_properties);
    object_class_property_add_str(oc, "control", NULL, cb_set_control);
    object_class_property_add_str(oc, "send", NULL, cb_set_send);
    object_class_property_add_str(oc, "status", cb_get_status, NULL);
}

static const TypeInfo uc_types[] = {
    {
        .name = TYPE_SCRIBBLER_USB_CAN,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(UsbCan),
        .class_init = uc_class_init,
    },
    {
        .name = TYPE_SCRIBBLER_CAN_BUS,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(CanBusObj),
        .class_init = cb_class_init,
    },
};

DEFINE_TYPES(uc_types)

#endif
