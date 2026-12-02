/*
 * Creality's CFS: the filament box with four spools, one to four of them on the RS-485 line
 * of a printer (Creality Hi, K2 ...; t113_rs485.c is the line).
 *
 * This is a box that answers the bus - what its firmware would say, not its firmware: the
 * frames, the commands and the box's behaviour are from Creality's programs on both ends
 * (the box's own, cfs0_000_152, decompiled; the printer's box_wrapper and auto_addr_wrapper),
 * written up in ~/scribbler-work/src/cfs.md.  Nothing here was compared with a real box.  Where a
 * number is not from those programs it says "chosen".
 *
 * A frame: f7, address, length (of what follows), a flag, the command, data, CRC-8
 * (polynomial 7) from the length on.  The flag of an answer is its status: 0 for "done".
 *
 * A box whose version begins "cfs2" is a CFS lite - the four-channel feeder of the SPARKX
 * i7, on its CAN bus (t113_rs485.c cuts the frames; answers on identifier 431): "the lite"
 * below, with what is known of it (its program cfs2_000_054 read statically:
 * ~/scribbler-work/src/cfs-work/can-lite-mini-notes.txt 2 and 4.1; the printer's side is the
 * filament box's compiled module with a few branches for it).  It is this box with other
 * numbers and a few other answers - class fa, kind 5, address 31 from the start; the state
 * answer of 4 bytes; "connect sync" (01); the odometers as four floats; 05 and 08 with a
 * byte a channel - and the same staged feed and pull.  That its feed stages, its buffer and
 * its timing are the box's is assumed: its own state machine was not read.
 *
 * A box is in its boot loader or in its program:
 * - The boot loader is what the printer's /usr/bin/mcu_util_485 finds when the printer
 *   starts: "who is there" (a1 to the class fe) is answered with kind 1, mode 1 and the
 *   chip's 12-byte number; a0 gives an address; f0 00 asks the version (25 characters,
 *   "cfs0_050_G30-cfs0_000_152": the board and the program in it - the one the printer's
 *   firmware ships, so nothing is written); f0 02 starts the program.  A real box's loader
 *   is in no firmware package: this one answers as the tool wants.  Chosen: it starts the
 *   program when told to (f0 02, or Klipper's broadcast 0b 01), never by itself.
 * - The program starts without an address (fe).  Klipper's auto_addr_wrapper.py gives it
 *   one of 01..04: a1 to fe is answered only by a box still at fe, after a random 0..1 s;
 *   a0 with the chip's number sets the address and is answered three times; a2 and a3 are
 *   answered at the address.  Command 56 (the printer's start-up script sends it to eb,
 *   "all boxes") is acknowledged and puts the box back into its boot loader 100 ms later.
 *
 * The program's commands (the box's dispatcher at 0x0800f27c; cfs.md 5.2 has them all with
 * their lengths): 01 hello, 02 the tags, 03 how much is left, 04 mode (print / idle), 05 the
 * buffer, 06 07 09 motors by hand, 08 the switches, 0a state (the printer asks one box a
 * second; the status of the answer carries events), 0b lights, 0c 50 working mode, 0d
 * pre-loading, 0e the measuring wheel, 0f tightening, 10 the feed in stages, 11 pull back,
 * 12 13 other feeds, 14 version and serial number, 15 hardware faults, 30 backlight, 51..53,
 * 55 test, 56 to the boot loader, 5b..5d factory.  A wrong length or an unknown command is
 * answered with status 1.
 *
 * What a box is made of here:
 * - Four slots.  A slot has a spool or not (the switch at its inlet), the spool a tag or not
 *   (40 characters as the box reads them: date 5, supplier 4, batch 2, material 6, colour
 *   "0RRGGBB", length in metres 4, number 6, reserve 6), an amount left.
 * - One filament path out of the box.  The filament of one slot at a time is beyond the hub;
 *   its front end is `tip` mm past the hub's light barrier.  Along the way to the nozzle:
 *   the tube, the tool head's filament switch (at `tube`), the extruder's gears, the cutter.
 *   The hub's motor pushes or pulls it; past the gears the extruder moves it.  Between the
 *   two the buffer takes up the difference: 0 mm of slack is "empty" (the filament is taut),
 *   CFS_BUFFER mm is "full".  The measuring wheel counts what leaves the box (its number
 *   falls as filament leaves, as the firmware's does).
 * - The geometry and speeds are chosen (a metre of tube, 100 mm/s), within the printer's
 *   own time-outs: 15 s for a stage of the feed, 150 s for a pull back.
 * - When its program starts, and when a spool is put in, the box draws the filament in and
 *   reads the tag ("pre-loading", mode 1; 2 s a spool, chosen), and says so in its next state
 *   answer (status 30, "completed" for the slot): that is when the printer asks for the tag.
 *   That it does this for the spools it finds at its start is inferred, not read.
 *
 * Seen on the running printers (Creality Hi 1.1.0.79, K2 1.1.7.1; ~/scribbler-work/src/
 * cfs-bringup.md): found by the update tool and by Klipper, shown on the screen with its
 * four colours, load, change and unload from the screen without an error.  Chosen or
 * inferred, and so not proven by that: the timings, the geometry, the boot loader's manner,
 * the state answer's bytes 2 and 5, what commands 5b and 5c hold, the pre-loading at start.
 *
 * With the simulated machine (printer_boards.c) the boxes share three things (CfsLink):
 * that filament is in the tool head's switch, where the extruder is, that the cutter cut.
 *
 * Description lines (the machine's cfs=FILE), numbers of boxes from 1:
 *   box SERIAL VERSION NUMBER      a box: its chip's number (24 hex digits), the version its
 *                                  boot loader says (25 characters), its serial number text
 *                                  (up to 19 characters)
 *   slot BOX LETTER WHAT [PERCENT] what is in a slot (A to D): a tag's 40 characters, or
 *                                  "unknown" (a spool without a tag), or "none"; how much
 *                                  of the spool is left
 *   climate BOX DEGREES PERCENT    temperature and humidity inside
 *   tube MM                        from a box's hub to the tool head's switch
 *   speed MM                       what the hub's motor moves in a second
 * and, as the boxes were left when the printer was last switched off (cfs_save() writes
 * them, the machine's cfs-store=FILE keeps them; they are given after the lines above):
 *   state BOX LETTER TIP BUFFER    the filament of this slot is out of the box: its front
 *                                  end so many mm past the hub, so much slack in the buffer
 *   left BOX LETTER MM             what is left on a slot's spool, where it has one
 * Empty lines and those beginning with # say nothing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef T113_RS485_TEST
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "qemu/osdep.h"
#endif
#include "creality_cfs.h"

#define MS              1000000ll
#define CFS_BUFFER      30.0            /* mm of slack between "empty" and "full" (chosen; the printer's buffer_empty_len is 30) */
#define CFS_GEARS       25.0            /* mm from the tool head's switch to the extruder's gears (chosen) */
#define CFS_CUTTER      5.0             /* mm from the gears to the cutter (chosen: the K2 pulls 10 mm back to leave the gears) */
#define CFS_JOINT       150.0           /* mm before the switch where the tubes of several boxes join (chosen) */
#define CFS_FEED_MAX    2600.0          /* "fed more than the maximum length" (the firmware's number was not read; chosen) */
#define CFS_SLICE       0.002           /* s: the motion is reckoned in steps no longer than this */

enum { MODE_IDLE, MODE_PRELOADING, MODE_PRINTING, MODE_RELOADING, MODE_ERROR, MODE_TEST };

/* what a box is busy with: an operation that takes time, most of them answered when it ends */
enum {
    OP_NONE,
    OP_TO_HUB,      /* stage 0 of the feed: the slot's filament to the hub, then the hub's motor for 3.2 s */
    OP_FEED,        /* stage 4: feed until the printer says stop (stage 6), nothing moves, too far, 25 s */
    OP_FEED_STOP,   /* stages 1, 2, command 13: feed until nothing moves any more */
    OP_BUFFER,      /* stage 6: feed until the buffer is full, 3 s at most */
    OP_FEED_MM,     /* stage 7, command 12: so many mm more */
    OP_PULL_BUFFER, /* pull until the buffer is empty, 5 s at most */
    OP_PULL_SLOT,   /* pull until the filament is back in its slot */
    OP_PRELOAD,     /* pre-loading asked for by the printer */
    OP_INSERT,      /* pre-loading by itself, of a spool put in or found at the start: no answer */
    OP_PULL_TO,     /* the kit: pull until the front end is back at op.mm (command 24 stage 1, 31 back) */
    OP_PUSH_TO,     /* the kit: push until the front end is at op.mm (24 stage 3, 31 forward) */
};

typedef struct CfsSlot {
    bool present;               /* a spool is in, its filament in the inlet */
    bool tagged;
    bool jam;                   /* the filament is stuck in the box: no motor moves it */
    bool read;                  /* pre-loaded: drawn in, its tag read */
    char tag[41];
    double total_mm, left_mm;
    uint8_t event;              /* for the next state answer: 1 put in, 2 taken out, 3 pre-loaded */
} CfsSlot;

typedef struct CfsBox {
    uint8_t uid[12];
    char version[26];
    char sn[20];
    bool off;                   /* its cable is pulled */
    bool lite;                  /* a CFS lite (head comment) */
    bool kit;                   /* the K1 family's CFS-C kit's box (cfsc_kit.c; version "cfsc...") */
    uint8_t cut_len;            /* the kit: mm pushed into the cutter module (command 26) */
    bool sync;                  /* the lite: a "connect sync" is open - the state answer tells the slots' events */
    uint8_t changed;            /* the lite: a bit a slot with an event not yet said to have changed */
    int wheel_slot;             /* the lite: the channel the odometer's count belongs to */
    bool loader;
    uint8_t loader_addr;        /* given by the printer's tool; 0: none yet */
    uint8_t addr;               /* the program's: fe until given one */
    int64_t reset_at;           /* 0, or when it falls back into its boot loader */
    int64_t loader_at;          /* with selfstart: when it came into its loader (0: not yet seen) */
    bool loader_held;           /* ... and a tool speaks the loader's protocol to it (f0): it waits to be told */
    uint32_t random;
    int temp, humidity;
    CfsSlot slot[4];
    /* the path */
    int out;                    /* the slot whose filament is beyond the hub; -1: none */
    double tip, buf, wheel;
    int hub;                    /* the hub's motor: 1 pushes, -1 pulls, 0 stands */
    bool hub_by_hand;           /* ... by command 07 */
    int64_t moved_at;           /* when the measuring wheel last turned */
    /* the program's state */
    bool printing;              /* mode "print": it feeds by itself from the buffer's switches */
    int print_slot;
    uint8_t error;
    uint8_t feed_result;        /* how the feed of stage 4 ended, for the next stage 5 */
    bool preload_on, tighten_off;
    uint8_t work_mode, number, speed[2];
    struct {
        int kind, slot, phase;
        uint8_t cmd;
        int64_t start, until;
        double from, mm;        /* the wheel when it began; how far to go */
    } op;
} CfsBox;

struct Cfs {
    int nbox;
    CfsBox box[CFS_BOXES_MAX];
    double tube, speed;
    double module_at;           /* the kit: from the hub to the cutter module's light barrier, mm ("module") */
    int64_t now;
    double e_mm, e_seen;
    uint32_t cuts, cuts_seen;
    bool machine;               /* the machine has said where its extruder is */
    int64_t selfstart;          /* ns: a box's loader starts the program by itself this long after power-on or a reset
                                   ("selfstart SECONDS"; the K1 CFS kit, whose host - AFC - never speaks to a loader); 0: never */
    CfsReply *out;              /* where answers go while a call runs */
    int nout;
};

static uint8_t cfs_crc8(const uint8_t *data, int len)
{
    uint8_t c = 0;
    int i, bit;

    for (i = 0; i < len; i++) {
        c ^= data[i];
        for (bit = 0; bit < 8; bit++) {
            c = c & 0x80 ? (uint8_t)(c << 1) ^ 7 : (uint8_t)(c << 1);
        }
    }
    return c;
}

static void cfs_say(Cfs *c, uint8_t addr, uint8_t status, uint8_t cmd, const void *data, int len, int64_t delay)
{
    CfsReply *r;

    if (c->nout >= CFS_REPLIES_MAX) {
        return;
    }
    r = &c->out[c->nout++];
    len = len > 250 ? 250 : len;
    r->data[0] = 0xf7;
    r->data[1] = addr;
    r->data[2] = len + 3;
    r->data[3] = status;
    r->data[4] = cmd;
    if (len) {
        memcpy(r->data + 5, data, len);
    }
    r->data[5 + len] = cfs_crc8(r->data + 2, len + 3);
    r->len = len + 6;
    r->delay_ns = delay;
}

Cfs *cfs_new(void)
{
    Cfs *c = calloc(1, sizeof(*c));

    c->tube = 1100;
    c->speed = 100;
    return c;
}

void cfs_free(Cfs *c)
{
    free(c);
}

int cfs_boxes(const Cfs *c)
{
    return c->nbox;
}

static bool cfs_tag_ok(const char *tag)
{
    int i;

    for (i = 0; i < 40; i++) {
        if (tag[i] < 0x21 || tag[i] > 0x7e || tag[i] == ';' || tag[i] == ':') {
            return false;
        }
    }
    return tag[40] == 0;
}

bool cfs_describe(Cfs *c, const char *line)
{
    char word[16], a[64], b[64], d[64];
    unsigned n, x, y;
    double v, w;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!strcmp(word, "box") && sscanf(line, "%*s %63s %63s %63s", a, b, d) == 3 && c->nbox < CFS_BOXES_MAX) {
        CfsBox *box = &c->box[c->nbox];
        int i;

        if (strlen(a) != 24 || strlen(b) != 25 || strlen(d) > 19) {
            return false;
        }
        memset(box, 0, sizeof(*box));
        for (i = 0; i < 12; i++) {
            if (sscanf(a + 2 * i, "%2x", &x) != 1) {
                return false;
            }
            box->uid[i] = x;
            box->random = box->random * 31 + x;
        }
        strcpy(box->version, b);
        memset(box->sn, '0', 19);               /* the box says 19 characters: zeros before a shorter one */
        memcpy(box->sn + 19 - strlen(d), d, strlen(d));
        box->loader = strncmp(b, "cfsc", 4) != 0;  /* as switched on (the kit's box: no loader at power-on, cfs-c.md 3.5) */
        box->lite = !strncmp(b, "cfs2", 4);
        box->kit = !strncmp(b, "cfsc", 4);
        box->cut_len = 35;
        box->addr = box->lite ? 0x31 : 0xfe;
        box->out = -1;
        box->temp = 25;
        box->humidity = 35;
        box->preload_on = true;
        box->number = c->nbox + 1;
        c->nbox++;
        return true;
    }
    if (!strcmp(word, "slot") && sscanf(line, "%*s %u %15s %63s", &n, a, b) == 3 && n >= 1 && n <= (unsigned)c->nbox &&
        a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        CfsSlot *s = &c->box[n - 1].slot[a[0] - 'A'], new = { .total_mm = 330000 };  /* a kilogram of 1.75 mm PLA */

        y = 100;
        if (strcmp(b, "none")) {
            new.present = true;
            if (strcmp(b, "unknown")) {
                if (strlen(b) != 40 || !cfs_tag_ok(b)) {
                    return false;
                }
                strcpy(new.tag, b);
                new.tagged = true;
                if (sscanf(b + 24, "%4u", &x) == 1 && x) {
                    new.total_mm = x * 1000.0;  /* the tag's length field: metres */
                }
            }
            if (sscanf(line, "%*s %*u %*s %*s %u", &y) == 1 && y > 100) {
                return false;
            }
            new.left_mm = new.total_mm * y / 100;
        }
        *s = new;
        return true;
    }
    if (!strcmp(word, "climate") && sscanf(line, "%*s %u %u %u", &n, &x, &y) == 3 && n >= 1 && n <= (unsigned)c->nbox && x < 100 && y <= 100) {
        c->box[n - 1].temp = x;
        c->box[n - 1].humidity = y;
        return true;
    }
    if (!strcmp(word, "state") && sscanf(line, "%*s %u %15s %lf %lf", &n, a, &v, &w) == 4 && n >= 1 && n <= (unsigned)c->nbox &&
        a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        CfsBox *box = &c->box[n - 1];

        if (box->slot[a[0] - 'A'].present && v > 0 && w >= 0 && w <= CFS_BUFFER) {
            box->out = a[0] - 'A';
            box->tip = v;
            box->buf = w;
            box->slot[box->out].read = true;
        }
        return true;
    }
    if (!strcmp(word, "left") && sscanf(line, "%*s %u %15s %lf", &n, a, &v) == 3 && n >= 1 && n <= (unsigned)c->nbox &&
        a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        CfsSlot *s = &c->box[n - 1].slot[a[0] - 'A'];

        if (s->present && v > 0 && v <= s->total_mm) {
            s->left_mm = v;
        }
        return true;
    }
    if (!strcmp(word, "module") && sscanf(line, "%*s %lf", &v) == 1 && v >= 50 && v <= 2000) {
        c->module_at = v;
        return true;
    }
    if (!strcmp(word, "selfstart") && sscanf(line, "%*s %lf", &v) == 1 && v >= 0 && v <= 60) {
        c->selfstart = (int64_t)(v * 1000) * MS;
        return true;
    }
    if (!strcmp(word, "tube") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 2400) {
        c->tube = v;
        return true;
    }
    if (!strcmp(word, "speed") && sscanf(line, "%*s %lf", &v) == 1 && v >= 10 && v <= 400) {
        c->speed = v;
        return true;
    }
    return false;
}

/* ---- the path ---- */

static double cfs_gears(const Cfs *c)
{
    return c->tube + CFS_GEARS;
}

static int box_buffer(const CfsBox *b)
{
    /* as the two switches say it: 1 full, 2 empty, 0 between */
    return b->buf >= CFS_BUFFER - 0.01 ? 1 : b->buf <= 0.01 ? 2 : 0;
}

/* the class a box answers "who is there" in, and the kind it says it is */
static uint8_t box_class(const CfsBox *b)
{
    return b->lite ? 0xfa : 0xfe;
}

static uint8_t box_kind(const CfsBox *b)
{
    return b->lite ? 5 : 1;
}

static uint8_t box_mode(const CfsBox *b)
{
    if (b->error) {
        return MODE_ERROR;
    }
    if (b->op.kind == OP_PRELOAD || b->op.kind == OP_INSERT) {
        return MODE_PRELOADING;
    }
    if (b->op.kind != OP_NONE) {
        return MODE_RELOADING;
    }
    return b->printing ? MODE_PRINTING : MODE_IDLE;
}

/*
 * The filament of a box moves for `dt` seconds while the extruder turns by `de` mm.  What
 * leaves the box is what the front end advances by plus what the buffer's slack grows by:
 * the measuring wheel counts that.
 */
static void box_move(Cfs *c, CfsBox *b, double dt, double de)
{
    double gears = cfs_gears(c), tip = b->tip, buf = b->buf, feed, moved;
    bool jam;
    int i;

    if (b->out < 0) {
        return;
    }
    jam = b->slot[b->out].jam;
    feed = jam ? 0 : b->hub * c->speed * dt;
    if (b->tip >= gears - 1e-9) {
        /* in the gears: the extruder moves it, the buffer takes the difference */
        b->tip += de;
        b->buf += feed - de;
        if (b->buf > CFS_BUFFER) {
            b->buf = CFS_BUFFER;                /* full: the hub's motor pushes against it and stands */
        } else if (b->buf < 0) {
            if (de > 0 && jam) {
                b->tip += b->buf;               /* the extruder cannot pull it out of the box: its gears slip */
            }
            b->buf = 0;                         /* taut: pulled through the box, or the motor pulls and stands */
        }
    } else if (feed >= 0) {
        double stop = de > 0 ? 1e9 : gears;     /* the gears take it only while they turn */

        for (i = 0; i < c->nbox; i++) {         /* another box's filament in the common tube: it stops at the joint */
            if (&c->box[i] != b && c->box[i].out >= 0 && c->box[i].tip > c->tube - CFS_JOINT && b->tip <= c->tube - CFS_JOINT) {
                stop = c->tube - CFS_JOINT;
            }
        }
        b->tip += feed;
        if (b->tip > stop) {
            b->buf += b->tip - stop;
            b->tip = stop;
            if (b->buf > CFS_BUFFER) {
                b->buf = CFS_BUFFER;
            }
        }
    } else {
        /* pulled back by the hub: first the slack, then the filament */
        b->buf += feed;
        if (b->buf < 0) {
            b->tip += b->buf;
            b->buf = 0;
        }
        if (b->tip <= 0) {
            b->tip = 0;
            b->out = -1;                        /* behind the hub's light barrier again: in its slot */
        }
    }
    moved = (b->tip - tip) + (b->buf - buf);
    if (moved > 1e-6 || moved < -1e-6) {
        CfsSlot *s = &b->slot[b->out >= 0 ? b->out : b->op.slot & 3];

        b->wheel -= moved;
        b->moved_at = c->now;
        s->left_mm -= moved;
        if (s->left_mm <= 0 && s->present && moved > 0) {
            s->left_mm = 0;
            s->present = false;                 /* the spool's end has gone through the inlet */
            s->read = false;
            s->event = 2;
        }
    }
}

static void op_end(CfsBox *b)
{
    b->op.kind = OP_NONE;
    if (!b->hub_by_hand) {
        b->hub = 0;
    }
}

static void op_start(Cfs *c, CfsBox *b, int kind, int slot, uint8_t cmd)
{
    b->op.kind = kind;
    b->op.slot = slot;
    b->op.phase = 0;
    b->op.cmd = cmd;
    b->op.start = c->now;
    b->op.from = b->wheel;
    b->moved_at = c->now;
    b->hub_by_hand = false;
}

/* an operation of a box, looked at after its filament has moved: is it over, and how */
static void box_op(Cfs *c, CfsBox *b)
{
    int64_t ran = c->now - b->op.start, still = c->now - b->moved_at;
    double fed = b->op.from - b->wheel;
    uint8_t mode;

    switch (b->op.kind) {
    case OP_TO_HUB:
        if (b->op.phase == 0) {
            if (ran < 1000 * MS) {
                break;                          /* the slot's motor brings it to the hub (the time: chosen) */
            }
            if (b->slot[b->op.slot].jam || !b->slot[b->op.slot].present || (b->out >= 0 && b->out != b->op.slot)) {
                if (ran >= 3000 * MS) {
                    op_end(b);
                    cfs_say(c, b->addr, 0x05, b->op.cmd, &(uint8_t){ box_mode(b) }, 1, 0);  /* blocked at the hub */
                }
                break;
            }
            if (b->out < 0) {
                b->out = b->op.slot;
                b->tip = 0;
                b->buf = 0;
            }
            b->op.phase = 1;
            b->op.until = c->now + 3200 * MS;   /* "runs the hub motor about 3.2 s" */
            b->hub = 1;
        } else if (c->now >= b->op.until) {
            op_end(b);
            mode = box_mode(b);
            cfs_say(c, b->addr, 0, b->op.cmd, &mode, 1, 0);
        }
        break;
    case OP_FEED:
        b->hub = 1;
        if (still >= 500 * MS || fed > CFS_FEED_MAX || ran >= 25000 * MS) {
            b->feed_result = fed > CFS_FEED_MAX ? 0x0b : ran >= 25000 * MS ? 0x0a : 0x0c;
            op_end(b);
        }
        break;
    case OP_FEED_STOP:
        b->hub = 1;
        if (still >= 500 * MS || ran >= 25000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, 0, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_BUFFER:
        b->hub = 1;
        if (box_buffer(b) == 1 || ran >= 3000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, box_buffer(b) == 1 ? 0 : 0x0d, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_FEED_MM:
        b->hub = 1;
        if (fed >= b->op.mm || still >= 1000 * MS || ran >= 10000 * MS) {
            op_end(b);
            if (b->op.cmd == 0x10) {            /* command 12 was answered when it began */
                cfs_say(c, b->addr, fed >= b->op.mm ? 0 : 0x0e, b->op.cmd, NULL, 0, 0);
            }
        }
        break;
    case OP_PULL_BUFFER:
        b->hub = -1;
        if (box_buffer(b) == 2 || ran >= 5000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, box_buffer(b) == 2 ? 0 : 0x13, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_PULL_SLOT:
        b->hub = -1;
        if (b->out < 0 || still >= 3000 * MS || ran >= 60000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, b->out < 0 ? 0 : 0x14, b->op.cmd, NULL, 0, 0);  /* 14: "pull back hub PE timeout" */
        }
        break;
    case OP_PRELOAD:
        if (c->now >= b->op.until) {
            int i;

            op_end(b);
            for (i = 0; i < 4; i++) {
                b->slot[i].read |= b->slot[i].present && (b->op.slot >> i & 1);
            }
            cfs_say(c, b->addr, 0, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_PULL_TO:
        b->hub = -1;
        if (b->out < 0 || b->tip <= b->op.mm || still >= 3000 * MS || ran >= 30000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, b->out < 0 || b->tip <= b->op.mm + 1 ? 0 : 0x14, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_PUSH_TO:
        b->hub = 1;
        if (b->out < 0 || b->tip >= b->op.mm || still >= 3000 * MS || ran >= 30000 * MS) {
            op_end(b);
            cfs_say(c, b->addr, b->out >= 0 && b->tip >= b->op.mm - 1 ? 0 : 0x0e, b->op.cmd, NULL, 0, 0);
        }
        break;
    case OP_INSERT:
        if (c->now >= b->op.until) {
            op_end(b);
            if (b->slot[b->op.slot].present) {
                b->slot[b->op.slot].read = true;
                b->slot[b->op.slot].event = 3;
            }
        }
        break;
    }
}

/*
 * A spool the box has not pre-loaded yet (drawn in, its tag read), when it would do that by
 * itself: -1 for none.  The printer hears of each as an event of the state answer ("completed")
 * and asks for the tag then.  (That the box's program does this also for the spools it finds
 * in it when it starts is inferred - its state handler reports what its pre-load thread
 * flags; how long it takes a spool is chosen: 2 s.)
 */
static int box_to_preload(const CfsBox *b)
{
    int i;

    if (b->loader || b->off || !b->preload_on || b->printing || b->out >= 0 || b->op.kind != OP_NONE) {
        return -1;
    }
    for (i = 0; i < 4; i++) {
        if (b->slot[i].present && !b->slot[i].read) {
            return i;
        }
    }
    return -1;
}

int cfs_at_toolhead(const Cfs *c)
{
    int i;

    for (i = 0; i < c->nbox; i++) {
        if (c->box[i].out >= 0 && c->box[i].tip >= c->tube - 1e-9) {
            return 1 + 4 * i + c->box[i].out;
        }
    }
    return 0;
}

void cfs_machine(Cfs *c, double e_mm, uint32_t cuts)
{
    if (!c->machine) {
        c->machine = true;
        c->e_seen = e_mm;
        c->cuts_seen = cuts;
    }
    c->e_mm = e_mm;
    c->cuts = cuts;
}

static void box_starts(CfsBox *b);

static void cfs_advance(Cfs *c, int64_t now)
{
    double dt = (now - c->now) / 1e9, de = c->e_mm - c->e_seen;
    int i, k, steps;
    bool moving = false;

    if (dt < 0) {
        dt = 0;
    }
    for (i = 0; i < c->nbox; i++) {
        CfsBox *b = &c->box[i];

        if (b->reset_at && now >= b->reset_at) {
            /* the chip resets itself: its boot loader again, the motors stand, the filament stays where it is */
            b->reset_at = 0;
            b->loader = true;
            b->loader_at = now;
            b->loader_held = false;
            b->loader_addr = 0;
            b->addr = b->lite ? 0x31 : 0xfe;
            b->sync = false;
            b->printing = false;
            b->hub = 0;
            b->hub_by_hand = false;
            b->op.kind = OP_NONE;
            b->error = 0;
            for (k = 0; k < 4; k++) {
                b->slot[k].read = false;
            }
        }
        if (c->selfstart && b->loader && !b->off && !b->loader_held) {
            /*
             * The K1 CFS kit's box (the description's "selfstart"): its program starts by itself
             * some seconds after power-on (mikeinredding's AFC CFS document; AFC never runs a loader).
             * The time is chosen.  A tool that speaks the loader's protocol (f0) keeps it there.
             */
            if (!b->loader_at) {
                b->loader_at = now ? now : 1;
            } else if (now - b->loader_at >= c->selfstart) {
                box_starts(b);
            }
        }
        moving |= b->hub || b->op.kind != OP_NONE;
    }
    /* the cutter cuts what is under it: the front end is now at the cutter, the rest stays in the hot end */
    if (c->cuts != c->cuts_seen) {
        for (i = 0; i < c->nbox; i++) {
            if (c->box[i].out >= 0 && c->box[i].tip > cfs_gears(c) + CFS_CUTTER) {
                c->box[i].tip = cfs_gears(c) + CFS_CUTTER;
            }
        }
        c->cuts_seen = c->cuts;
    }
    steps = moving || de ? (int)(dt / CFS_SLICE) + 1 : 1;
    if (steps > 5000) {
        steps = 5000;
    }
    for (k = 1; k <= steps; k++) {
        c->now = now - (int64_t)((steps - k) * (dt / steps) * 1e9);
        for (i = 0; i < c->nbox; i++) {
            CfsBox *b = &c->box[i];

            if (b->loader || b->off) {
                /* no program runs the hub; the extruder still moves what is in its gears */
                b->hub = 0;
            } else if (b->printing && b->op.kind == OP_NONE && !b->hub_by_hand) {
                /* mode "print": the buffer's switches run the hub's motor - empty: push; full: stand */
                if (box_buffer(b) == 2 && b->out >= 0) {
                    b->hub = 1;
                } else if (box_buffer(b) == 1 || b->out < 0) {
                    b->hub = 0;
                }
            }
            box_move(c, b, dt / steps, de / steps);
            if (!b->loader && !b->off) {
                int slot = box_to_preload(b);

                if (slot >= 0) {
                    op_start(c, b, OP_INSERT, slot, 0);
                    b->op.until = c->now + 2000 * MS;
                }
                box_op(c, b);
            }
        }
    }
    c->now = now;
    c->e_seen = c->e_mm;
}

int cfs_step(Cfs *c, int64_t now, CfsReply out[CFS_REPLIES_MAX])
{
    c->out = out;
    c->nout = 0;
    cfs_advance(c, now);
    return c->nout;
}

int64_t cfs_wake(const Cfs *c)
{
    int64_t wake = -1;
    int i;

    for (i = 0; i < c->nbox; i++) {
        const CfsBox *b = &c->box[i];

        if (b->op.kind != OP_NONE || b->hub || b->reset_at || box_to_preload(b) >= 0) {
            return 20 * MS;
        }
        if (c->selfstart && b->loader && !b->off && !b->loader_held) {
            wake = 100 * MS;                    /* its program will start by itself */
            continue;
        }
        if (b->out >= 0) {
            wake = 50 * MS;                     /* the extruder may move it */
        }
    }
    return wake;
}

/* ---- the boot loader ---- */

/*
 * The box's program starts.  The spools it finds in it are pre-loaded one by one
 * (box_to_preload()) - unless a filament is out of the box, in the tool head: then nothing
 * is drawn in and they count as read.  (A box left with a filament loaded, started again:
 * without this the pre-loading began the moment that filament was back in its slot at the
 * first change, and the printer's feed of the new one, 2.4 s later, was refused with "busy
 * pre-loading" - its key840.  The printer does the same at its end: when a box comes online
 * it asks for a pre-load and the tags only with no filament in the tool head (cfs.md 5.1),
 * and keeps what it knew of the slots.  What the box's real program does with spools it
 * finds at its start is not read from it either way.)
 */
static void box_starts(CfsBox *b)
{
    int i;

    b->loader = false;
    b->addr = b->lite ? 0x31 : 0xfe;    /* no address yet; the lite's is its own from the start */
    b->sync = false;
    for (i = 0; i < 4 && b->out >= 0; i++) {
        b->slot[i].read = b->slot[i].present;
    }
}

static void box_loader(Cfs *c, CfsBox *b, int nth, uint8_t addr, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t reply[14] = { box_kind(b), 1 };     /* a filament box; in its boot loader */

    memcpy(reply + 2, b->uid, 12);
    if (cmd == 0xa1 && addr == box_class(b)) {
        /* one after another, as the other boards' loaders are played (the tool keeps one at a time) */
        cfs_say(c, box_class(b), 0, 0xa1, reply, 14, nth * 60 * MS);
    } else if (cmd == 0xa0 && addr == box_class(b) && len >= 13 && !memcmp(data + 1, b->uid, 12)) {
        b->loader_addr = data[0];
        cfs_say(c, data[0], 0, 0xa0, reply, 14, 0);
    } else if (cmd == 0xf0 && b->loader_addr && addr == b->loader_addr && len) {
        b->loader_held = true;
        if (data[0] == 0) {
            cfs_say(c, addr, 0, 0xf0, b->version, strlen(b->version), 0);
            return;
        }
        reply[0] = 0x21;                /* a new program: not taken */
        if (data[0] == 3) {
            reply[0] = 0x04;            /* "sector size": used for an update only */
        } else if (data[0] == 6) {
            reply[0] = 0x20;            /* "erase private flash", asked of filament boxes: only logged by the tool */
        } else if (data[0] == 2) {
            reply[0] = 0x75;
            box_starts(b);
        }
        cfs_say(c, addr, 0, 0xf0, reply, 1, 0);
    } else if (cmd == 0x0b && addr == 0xff && len && data[0] == 1) {
        /* Klipper's "loader to application", sent when a box says it is in its loader */
        box_starts(b);
    }
}

/* ---- the program ---- */

static int slot_of(uint8_t mask)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (mask >> i & 1) {
            return i;
        }
    }
    return -1;
}

static void put_float(uint8_t *p, float v)
{
    uint32_t u;

    memcpy(&u, &v, 4);
    p[0] = u >> 24;
    p[1] = u >> 16;
    p[2] = u >> 8;
    p[3] = u;
}

/* the state answer (0a): its status carries what happened since the last one */
static void box_state(Cfs *c, CfsBox *b)
{
    uint8_t d[6] = { 0 }, status = 0;
    int i;

    for (i = 0; i < 4; i++) {
        d[i] = b->slot[i].event;
        status |= d[i];
    }
    if (b->lite && !(b->sync && status)) {
        /* the lite: temperature, humidity, a bit a slot that has changed since this was last asked, the mode */
        for (i = 0; i < 4; i++) {
            if (b->slot[i].event && !(b->changed >> i & 1)) {
                d[5] |= 1 << i;
                b->changed |= 1 << i;
            }
        }
        d[0] = b->temp;
        d[1] = b->humidity;
        d[2] = d[5];
        d[3] = box_mode(b);
        status = d[3] == MODE_ERROR ? b->error : d[3] == MODE_PRINTING && !b->slot[b->print_slot & 3].present ? 0x50 : 0;
        cfs_say(c, b->addr, status, 0x0a, d, 4, 0);
        return;
    }
    b->changed = 0;
    if (status) {
        for (i = 0; i < 4; i++) {
            b->slot[i].event = 0;
        }
        cfs_say(c, b->addr, 0x30, 0x0a, d, 4, 0);
        return;
    }
    d[0] = b->temp;
    d[1] = b->humidity;
    d[2] = 0;                           /* an activity flag (what sets it was not read) */
    d[3] = box_mode(b);
    d[4] = b->out >= 0 ? 1 << b->out : 0;
    d[5] = 0;
    if (d[3] == MODE_ERROR) {
        status = b->error;
    } else if (d[3] == MODE_PRINTING && !b->slot[b->print_slot & 3].present) {
        status = 0x50;                  /* the spool it prints from ran out */
    }
    cfs_say(c, b->addr, status, 0x0a, d, 6, 0);
}

/* the lengths (data + 3) the box's dispatcher insists on, by command; 0: no such command */
static int cmd_len(uint8_t cmd, bool lite)
{
    if (lite) {
        /* the lite's own table (can-lite-mini-notes.txt 4.1) */
        switch (cmd) {
        case 0x05: case 0x08: case 0x0a: case 0x0c: case 0x14: case 0x56: case 0x59:
            return 3;
        case 0x01: case 0x02: case 0x03: case 0x0f: case 0x16: case 0x51: case 0x55:
            return 4;
        case 0x04: case 0x0d: case 0x0e: case 0x11: case 0x17:
            return 5;
        case 0x0b: case 0x10:
            return 6;
        case 0x31:
            return 9;
        }
        return 0;
    }
    switch (cmd) {
    case 0x01: case 0x05: case 0x0a: case 0x0c: case 0x14: case 0x15: case 0x52: case 0x56: case 0x5b: case 0x5d:
        return 3;
    case 0x02: case 0x03: case 0x07: case 0x08: case 0x0e: case 0x0f: case 0x13: case 0x30: case 0x50: case 0x51: case 0x55:
        return 4;
    case 0x04: case 0x06: case 0x09: case 0x0b: case 0x0d: case 0x11: case 0x53:
        return 5;
    case 0x10:
        return 6;
    case 0x12:
        return 8;
    case 0x5c:
        return 0x13;
    }
    return 0;
}

static void box_command(Cfs *c, CfsBox *b, bool answer, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t d[64] = { 0 }, status = 0, padded[16];
    char text[4 * 44 + 1];
    int n = 0, i, slot, want = cmd_len(cmd, b->lite);
    uint8_t mode = box_mode(b);
    bool busy = b->op.kind != OP_NONE && b->op.kind != OP_INSERT;

    if (b->kit) {
        /* the kit's own commands (cfs-c.md 4.2; lengths as the printer sends them, not read from the box) */
        switch (cmd) {
        case 0x16:                      /* emergency stop */
            op_end(b);
            b->hub = 0;
            b->hub_by_hand = false;
            b->printing = false;
            cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            return;
        case 0x25:                      /* reset into the loader: taken, nothing more (no loader here) */
        case 0x0b:                      /* the lights */
            cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            return;
        case 0x26:                      /* how far the filament goes into the cutter */
            if (len >= 1 && data[0]) {
                b->cut_len = data[0];
            }
            cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            return;
        case 0x14:                      /* version: text to a zero byte, then the serial number */
            n = snprintf((char *)d, 12, "V1.0.0.27") + 1;
            memcpy(d + n, b->sn, 19);
            cfs_say(c, b->addr, 0, cmd, d, n + 19, 0);
            return;
        case 0x24:                      /* stage 1: back to the module's barrier; 3: into the cutter */
        case 0x31:                      /* so many mm: 00 forward, 01 back */
            if (len < 2 || busy || b->out < 0 || (cmd == 0x24 && data[1] != 1 && data[1] != 3)) {
                cfs_say(c, b->addr, b->out < 0 ? 0x08 : busy ? 3 : 1, cmd, NULL, 0, 0);
                return;
            }
            if (cmd == 0x24 && data[1] == 1) {
                op_start(c, b, OP_PULL_TO, b->out, cmd);
                b->op.mm = cfs_module_at(c);
            } else if (cmd == 0x24) {
                op_start(c, b, OP_PUSH_TO, b->out, cmd);
                b->op.mm = b->tip + b->cut_len;
            } else {
                op_start(c, b, data[0] ? OP_PULL_TO : OP_PUSH_TO, b->out, cmd);
                b->op.mm = b->tip + (data[0] ? -1 : 1) * data[len - 1];
            }
            b->hub = b->op.kind == OP_PULL_TO ? -1 : 1;
            return;                     /* answered when it is there */
        }
    }
    if (b->kit && want && len + 3 < want && len >= 1 && want - 3 <= (int)sizeof(padded)) {
        /* the kit's printer leaves trailing bytes out (10: mask and stage only, 02 for stage 7): taken as zeros */
        memset(padded, 0, sizeof(padded));
        memcpy(padded, data, len);
        data = padded;
        len = want - 3;
    }
    /* a newer printer's state question carries a byte (filament at the extruder): taken too */
    if (!want || (len + 3 != want && !(cmd == 0x0a && len == 1))) {
        if (answer) {
            cfs_say(c, b->addr, 1, cmd, NULL, 0, 0);
        }
        return;
    }
    if (b->lite) {
        /* what the lite answers otherwise than the box */
        switch (cmd) {
        case 0x01:
            b->sync = data[0] == 1;     /* "connect sync": start, or finished */
            cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            return;
        case 0x05:
        case 0x08:
            /* a byte a channel for its buffer (as the box's one: 1 full, 2 empty, 0 between; a channel not out: empty), after the inlets' mask */
            for (i = 0; i < 4; i++) {
                d[0] |= b->slot[i].present << i;
                d[1 + i] = b->out == i ? box_buffer(b) : 2;
            }
            if (answer) {
                cfs_say(c, b->addr, 0, cmd, cmd == 0x05 ? d + 1 : d, cmd == 0x05 ? 4 : 5, 0);
            }
            return;
        case 0x0c:
            d[0] = mode;
            if (answer) {
                cfs_say(c, b->addr, 0, cmd, d, 1, 0);
            }
            return;
        case 0x04:
            if (data[1] == 4) {
                /* the printer's "mode 4" after a feed it gave up (what the lite does with it was not read): taken */
                if (answer) {
                    cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
                }
                return;
            }
            break;
        case 0x0e:
            /* the odometers: a mask, then 0 to clear or else to read - four floats, a channel each */
            if (b->out >= 0 && b->out != b->wheel_slot) {
                b->wheel_slot = b->out; /* (one count is kept: it is the channel's whose filament is out) */
            }
            if (data[1] == 0) {
                if (data[0] >> (b->wheel_slot & 3) & 1) {
                    b->wheel = 0;
                }
            } else {
                /* the lite's count grows as filament goes out (the box's wheel counts the other way: the i7 took a falling count for "nothing fed", its key937) */
                put_float(d + 4 * (b->wheel_slot & 3), 0 - b->wheel);
                n = 16;
            }
            if (answer) {
                cfs_say(c, b->addr, 0, cmd, d, n, 0);
            }
            return;
        case 0x10:
            /*
             * The lite's feed stages are not the box's from 3 on (its log texts: stage 3 "ch,
             * speed", 4 "ch, speed, dist", 5 "detooth", 6 "ch, speed").  As the i7 was seen to
             * use them: 0, 1, 2 as the box's; 3 - feed on towards the tool head until told
             * otherwise; 4 - so many mm more; 5 - let go.  Assumed from that, not read.
             */
            slot = slot_of(data[0]);
            if (slot < 0 || data[1] < 3 || data[1] > 5) {
                break;                  /* as the box */
            }
            if (b->op.kind == OP_FEED || b->op.kind == OP_FEED_MM) {
                op_end(b);
                b->feed_result = 0;
                busy = false;
            }
            if (busy) {
                return;
            }
            if (data[1] == 3) {
                op_start(c, b, OP_FEED, slot, cmd);
                b->hub = 1;
                b->feed_result = 0;
            } else if (data[1] == 4) {
                op_start(c, b, OP_FEED_MM, slot, cmd);
                b->op.mm = data[2];
                b->hub = 1;
                return;                 /* answered when it has gone that far */
            }
            if (answer) {
                cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            }
            return;
        case 0x59:                      /* asked twice before a feed (the printer's "hardware status"): what it holds was not read */
        case 0x0b:                      /* "write consumed length": channel, sequence, length */
        case 0x16:
        case 0x17:
        case 0x31:
            if (answer) {
                cfs_say(c, b->addr, 0, cmd, NULL, 0, 0);
            }
            return;
        case 0x51:
            return;
        }
    }
    switch (cmd) {
    case 0x01:
    case 0x06:                          /* a slot's motor by hand: nothing here turns by it */
    case 0x0b:                          /* lights */
    case 0x30:                          /* the display's backlight */
    case 0x5d:
        break;
    case 0x02:
        for (i = 0; i < 4; i++) {
            if (data[0] >> i & 1) {
                const CfsSlot *s = &b->slot[i];

                n += sprintf(text + n, "%c:%s;", 'A' + i, !s->present ? "none" : s->tagged ? s->tag : "unknown");
            }
        }
        if (answer) {
            cfs_say(c, b->addr, 0, cmd, text, n, 0);
        }
        return;
    case 0x03:
        for (i = 0; i < 4; i++) {
            const CfsSlot *s = &b->slot[i];

            /* percent; ff: not known (not asked for, or a spool without a tag) */
            d[i] = !(data[0] >> i & 1) ? 0xff : !s->present ? 0 : !s->tagged ? 0xff : (uint8_t)(s->left_mm * 100 / s->total_mm + 0.5);
        }
        n = 4;
        break;
    case 0x04:
        if (mode == MODE_RELOADING || mode == MODE_PRELOADING) {
            status = 3;
        } else if (data[1] == 0 && (data[0] || b->print_slot >= 0)) {
            if (data[0]) {
                b->print_slot = slot_of(data[0]);
            }
            b->printing = true;
        } else if (data[1] == 1) {
            b->printing = false;
            b->hub = 0;
            b->hub_by_hand = false;
        } else {
            status = 1;
        }
        break;
    case 0x05:
        d[0] = box_buffer(b);
        n = 1;
        break;
    case 0x07:
        if (data[0] > 2) {
            status = 1;
        } else if (!busy) {
            b->hub = data[0] == 1 ? 1 : data[0] == 2 ? -1 : 0;
            b->hub_by_hand = data[0] != 0;
            b->moved_at = c->now;
        }
        break;
    case 0x08:
        if (data[0] > 1) {
            status = 1;
            break;
        }
        for (i = 0; i < 4; i++) {
            d[0] |= (data[0] ? b->out == i : b->slot[i].present) << i;
        }
        n = 1;
        break;
    case 0x09:
        b->speed[data[0] & 1] = data[1];
        n = 1;
        break;
    case 0x0a:
        if (answer) {
            box_state(c, b);
        }
        return;
    case 0x0c:
        d[0] = b->work_mode;
        n = 1;
        break;
    case 0x0d:
        if (data[1] == 0 || data[1] == 1) {
            b->preload_on = data[1];
        } else if (data[1] <= 3 && !busy) {
            int count = 0;

            for (i = 0; i < 4; i++) {
                count += (data[0] >> i & 1) && b->slot[i].present && !b->slot[i].read && b->out != i;
            }
            op_start(c, b, OP_PRELOAD, data[0] & 15, cmd);    /* (here the operation's "slot" is the mask) */
            b->op.until = c->now + count * 1000 * MS + 200 * MS;    /* a second a spool: chosen */
            return;
        } else if (data[1] <= 3) {
            return;                     /* busy: the box's program would not hear it */
        } else {
            status = 1;
        }
        break;
    case 0x0e:
        if (data[0] == 0) {
            b->wheel = 0;
        } else if (data[0] == 1) {
            put_float(d, b->wheel);
            n = 4;
        } else {
            status = 1;
        }
        break;
    case 0x0f:
        if (data[0] > 1) {
            status = 1;
        } else {
            b->tighten_off = data[0];
        }
        break;
    case 0x10:
        slot = slot_of(data[0]);
        if (data[1] == 5) {
            /* the wheel, and how the feed ended if it has */
            put_float(d, b->wheel);
            status = b->op.kind == OP_FEED ? 0 : b->feed_result;
            b->feed_result = 0;
            n = 4;
            break;
        }
        if (data[1] == 6 && b->op.kind == OP_FEED) {
            op_end(b);                  /* "feeding stop": the printer's extruder has the filament */
            b->feed_result = 0;
            busy = false;
        }
        if (busy) {
            return;
        }
        if (slot < 0 || data[1] > 7) {
            status = 1;
            break;
        }
        switch (data[1]) {
        case 0:
            if (mode == MODE_ERROR || mode == MODE_PRELOADING) {
                status = 3;
            } else if (!b->slot[slot].present) {
                /* the inlet's switch is looked at 30 times first: answered a moment later (how long: chosen) */
                d[0] = mode;
                cfs_say(c, b->addr, 0x08, cmd, d, 1, 1500 * MS);
                return;
            } else {
                op_start(c, b, OP_TO_HUB, slot, cmd);
                return;
            }
            d[0] = mode;
            n = 1;
            break;
        case 1:
        case 2:
            op_start(c, b, OP_FEED_STOP, slot, cmd);
            b->hub = 1;
            return;
        case 3:
            break;
        case 4:
            op_start(c, b, OP_FEED, slot, cmd);
            b->hub = 1;
            b->feed_result = 0;
            break;                      /* acknowledged at once */
        case 6:
            if (box_buffer(b) != 1) {
                op_start(c, b, OP_BUFFER, slot, cmd);
                b->hub = 1;
                return;
            }
            break;
        case 7:
            op_start(c, b, OP_FEED_MM, slot, cmd);
            b->op.mm = data[2];
            b->hub = 1;
            return;
        }
        break;
    case 0x11:
        if (busy) {
            return;
        }
        slot = data[0] ? slot_of(data[0]) : b->out;
        if (data[1] > 1) {
            status = 1;
        } else if (data[1] == 0) {
            if (box_buffer(b) != 2 && b->out >= 0) {
                op_start(c, b, OP_PULL_BUFFER, b->out, cmd);
                b->hub = -1;
                return;
            }
        } else if (slot >= 0 && !b->slot[slot].present) {
            status = 0x17;              /* no filament at the slot's inlet */
        } else if (slot >= 0 && b->out == slot) {
            op_start(c, b, OP_PULL_SLOT, slot, cmd);
            b->hub = -1;
            return;
        }
        break;
    case 0x12:
        if (!busy && b->out >= 0) {
            op_start(c, b, OP_FEED_MM, b->out, cmd);
            b->op.mm = data[3] << 8 | data[4];
            b->hub = 1;
        }
        break;
    case 0x13:
        if (busy) {
            return;
        }
        slot = slot_of(data[0]);
        if (slot < 0 || !b->slot[slot].present || (b->out >= 0 && b->out != slot)) {
            status = slot < 0 ? 1 : 0x08;
            break;
        }
        if (b->out < 0) {
            b->out = slot;
            b->tip = 0;
            b->buf = 0;
        }
        op_start(c, b, OP_FEED_STOP, slot, cmd);
        b->hub = 1;
        return;
    case 0x14:
        memcpy(d, b->version + 22, 3);  /* the program's three digits: shown as 1.5.2 */
        memcpy(d + 3, b->sn, 19);
        n = 22;
        break;
    case 0x15:
        for (i = 0; i < 6; i++) {       /* EEPROM, humidity sensor, measuring wheel, buffer, the two tag readers: no fault */
            d[i] = (i + 1) << 4;
        }
        n = 16;
        break;
    case 0x50:
        if (data[0] == b->work_mode) {
            status = 3;
        } else {
            b->work_mode = data[0];
            b->reset_at = c->now + 100 * MS;
        }
        break;
    case 0x51:
        b->number = data[0];
        break;
    case 0x52:
        d[0] = b->temp;
        d[1] = b->humidity;
        if (answer) {
            cfs_say(c, b->addr, 0, 0x53, d, 2, 0);
        }
        return;
    case 0x53:
        b->temp = (int8_t)data[0];
        b->humidity = data[1];
        break;
    case 0x55:
        d[0] = data[0] + 1;
        n = 1;
        break;
    case 0x56:
        b->reset_at = c->now + 100 * MS;
        break;
    case 0x5b:
        n = 8;                          /* factory: what it holds was not read */
        break;
    case 0x5c:
        n = 16;
        break;
    }
    if (answer) {
        cfs_say(c, b->addr, status, cmd, d, status ? 0 : n, 0);
    }
}

static void box_program(Cfs *c, CfsBox *b, int nth, bool crc_ok, uint8_t addr, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t reply[14] = { box_kind(b), 0 };     /* a filament box; its program runs */
    int i;

    memcpy(reply + 2, b->uid, 12);
    if (b->lite && cmd >= 0xa0 && cmd <= 0xa3) {
        /* the lite: at its own address, ff and its class; "who is there" when the range asked holds fa, from its address */
        if (!crc_ok || (addr != 0xff && addr != 0xfa && addr != b->addr)) {
            return;
        }
        if (cmd == 0xa1) {
            if (len >= 2 && data[0] <= 0xfa && data[1] >= 0xfa) {
                cfs_say(c, b->addr, 0, cmd, reply, 14, 0);
            }
        } else if (cmd == 0xa0) {
            if (len >= 13 && !memcmp(data + 1, b->uid, 12)) {
                b->addr = data[0];
                cfs_say(c, b->addr, 0, cmd, reply, 14, 0);
            }
        } else if (addr == b->addr) {
            cfs_say(c, b->addr, 0, cmd, reply, 14, 0);
        }
        return;
    }
    if (cmd >= 0xa0 && cmd <= 0xa3) {
        /* the address commands take the frame at its own address and at ff and fe */
        if (!crc_ok || (addr != 0xff && addr != 0xfe && addr != b->addr)) {
            return;
        }
        if (cmd == 0xa1) {
            /* "who has no address": only a box without one, after a random time up to a second */
            if (b->addr == 0xfe && len >= 2 && data[0] != 0xff && data[1] >= 0xfe) {
                b->random = b->random * 1103515245u + 12345u;
                cfs_say(c, 0xfe, 0, cmd, reply, 14, (b->random >> 16) % 1000 * MS);
            }
        } else if (cmd == 0xa0) {
            if (len >= 13 && !memcmp(data + 1, b->uid, 12)) {
                b->addr = data[0];
                for (i = 0; i < 3; i++) {       /* said three times, one after another */
                    cfs_say(c, b->addr, 0, cmd, reply, 14, i * MS);
                }
            }
        } else {
            cfs_say(c, b->addr, 0, cmd, reply, 14, nth * MS);
        }
        return;
    }
    /* ea: all boxes, no answer; eb: all boxes, answer (the lite also takes ff and its class) */
    if (addr != b->addr && addr != 0xea && addr != 0xeb && !(b->lite && (addr == 0xff || addr == 0xfa))) {
        return;
    }
    if (!crc_ok) {
        if (addr != 0xea) {
            cfs_say(c, b->addr, 2, cmd, NULL, 0, 0);
        }
        return;
    }
    box_command(c, b, addr != 0xea, cmd, data, len);
}

int cfs_frame(Cfs *c, int64_t now, const uint8_t *f, int len, CfsReply out[CFS_REPLIES_MAX])
{
    bool crc_ok;
    int i, loaders = 0, programs = 0;

    c->out = out;
    c->nout = 0;
    if (len < 6 || len != 3 + f[2]) {
        return 0;
    }
    cfs_advance(c, now);
    crc_ok = cfs_crc8(f + 2, len - 3) == f[len - 1];
    for (i = 0; i < c->nbox; i++) {
        CfsBox *b = &c->box[i];

        if (b->off) {
            continue;
        }
        if (b->loader) {
            if (crc_ok) {
                box_loader(c, b, loaders++, f[1], f[4], f + 5, len - 6);
            }
        } else {
            box_program(c, b, programs++, crc_ok, f[1], f[4], f + 5, len - 6);
        }
    }
    return c->nout;
}

/* ---- for the K1 family's CFS-C kit (cfsc_kit.c): what its frame layer and its cutter module need ---- */

/* box i's program runs without an address yet (the kit's box then says so by itself): its number, its kind */
bool cfs_box_unaddressed(const Cfs *c, int i, uint8_t uid[12], uint8_t *kind)
{
    const CfsBox *b = &c->box[i];

    if (i >= c->nbox || b->off || b->loader || b->addr != 0xfe) {
        return false;
    }
    memcpy(uid, b->uid, 12);
    *kind = box_kind(b);
    return true;
}

/* what box i's state push (aa, flag 00) holds: its address; temperature, humidity; the slots' switches, the joint's */
bool cfs_box_sensors(const Cfs *c, int i, uint8_t *addr, int *temp, int *humidity, uint8_t *slots, uint8_t *joint)
{
    const CfsBox *b = &c->box[i];
    int k;

    if (i >= c->nbox || b->off || b->loader || b->addr == 0xfe) {
        return false;
    }
    *addr = b->addr;
    *temp = b->temp;
    *humidity = b->humidity;
    *slots = 0;
    for (k = 0; k < 4; k++) {
        *slots |= b->slot[k].present << k;
    }
    *joint = b->out >= 0 ? 1 << b->out : 0;
    return true;
}

/* the cutter module's blade at `mm` from the hubs: what is beyond it is cut off */
void cfs_cut_at(Cfs *c, double mm)
{
    int i;

    for (i = 0; i < c->nbox; i++) {
        if (c->box[i].out >= 0 && c->box[i].tip > mm) {
            c->box[i].tip = mm;
        }
    }
}

/* filament reaches `mm` from the hubs (the cutter module's light barrier) */
bool cfs_filament_at(const Cfs *c, double mm)
{
    int i;

    for (i = 0; i < c->nbox; i++) {
        if (c->box[i].out >= 0 && c->box[i].tip >= mm) {
            return true;
        }
    }
    return false;
}

double cfs_module_at(const Cfs *c)
{
    return c->module_at > 0 ? c->module_at : 400;
}

/* ---- the person at the box ---- */

bool cfs_control(Cfs *c, int64_t now, const char *word)
{
    unsigned n;
    char letter, value[32];
    CfsBox *b;
    CfsSlot *s;
    int v;

    if (sscanf(word, "cfs%u_temp=%d", &n, &v) == 2 && n >= 1 && n <= (unsigned)c->nbox) {
        c->box[n - 1].temp = v;
        return true;
    }
    if (sscanf(word, "cfs%u_humidity=%d", &n, &v) == 2 && n >= 1 && n <= (unsigned)c->nbox) {
        c->box[n - 1].humidity = v;
        return true;
    }
    if (sscanf(word, "cfs%u=%31s", &n, value) == 2 && n >= 1 && n <= (unsigned)c->nbox) {
        b = &c->box[n - 1];
        if (!strcmp(value, "off")) {
            b->off = true;
            b->hub = 0;
            b->op.kind = OP_NONE;
        } else if (!strcmp(value, "on")) {
            if (b->off) {               /* power again: its boot loader */
                b->off = false;
                b->loader_at = 0;
                b->reset_at = now;
            }
        } else {
            return false;
        }
        return true;
    }
    if (sscanf(word, "cfs%u%c=%31s", &n, &letter, value) != 3 || n < 1 || n > (unsigned)c->nbox) {
        return false;
    }
    letter &= ~0x20;
    if (letter < 'A' || letter > 'D') {
        return false;
    }
    b = &c->box[n - 1];
    s = &b->slot[letter - 'A'];
    if (!strcmp(value, "out")) {
        if (s->present) {
            s->present = false;
            s->read = false;
            s->event = 2;
            if (b->out == letter - 'A' && b->tip < c->tube - CFS_JOINT) {
                b->out = -1;            /* pulled out of the box by hand with the spool (not from the printer's tube) */
            }
        }
    } else if (!strcmp(value, "in")) {
        if (!s->present) {
            s->present = true;
            s->jam = false;
            if (s->left_mm <= 0) {
                s->left_mm = s->total_mm;   /* a new spool */
            }
            s->read = false;            /* the box will draw it in and read its tag: box_to_preload() */
            s->event = 1;
        }
    } else if (!strcmp(value, "empty")) {
        if (s->present) {
            s->left_mm = 0;
            s->present = false;         /* the end of the filament has left the spool and passed the inlet */
            s->read = false;
            s->event = 2;
        }
    } else if (!strcmp(value, "jam")) {
        s->jam = true;
    } else if (!strcmp(value, "ok")) {
        s->jam = false;
    } else {
        return false;
    }
    return true;
}

#define PUT(...) do { if (n < max - 1) { n += snprintf(out + n, max - n, __VA_ARGS__); } if (n > max - 1) { n = max - 1; } } while (0)

bool cfs_save(const Cfs *c, char *out, int max)
{
    int n = 0, i, k;

    out[0] = 0;
    for (i = 0; i < c->nbox; i++) {
        const CfsBox *b = &c->box[i];

        /* not while it feeds a print either: what is left changes all the time then */
        if (b->hub || b->printing || (b->op.kind != OP_NONE && b->op.kind != OP_INSERT)) {
            return false;
        }
        if (b->out >= 0) {
            double nozzle = cfs_gears(c) + CFS_CUTTER + 60;     /* what went through the nozzle is not in the path */

            PUT("state %d %c %.0f %.0f\n", i + 1, 'A' + b->out, b->tip < nozzle ? b->tip : nozzle, b->buf);
        }
        for (k = 0; k < 4; k++) {
            if (b->slot[k].present) {
                PUT("left %d %c %.0f\n", i + 1, 'A' + k, b->slot[k].left_mm);
            }
        }
    }
    return true;
}

void cfs_status(const Cfs *c, char *out, int max)
{
    int n = 0, i, k;

    PUT("{\"at_toolhead\": %d, \"tube\": %g, \"boxes\": [", cfs_at_toolhead(c), c->tube);
    for (i = 0; i < c->nbox; i++) {
        const CfsBox *b = &c->box[i];
        static const char *const modes[] = { "idle", "pre-loading", "printing", "feeding", "error", "test" };
        static const char *const buffers[] = { "between", "full", "empty" };

        PUT("%s{\"kind\": \"%s\", \"address\": %d, \"connected\": %s, \"state\": \"%s\", \"mode\": \"%s\", \"buffer\": \"%s\", \"buffer_mm\": %.1f, "
            "\"wheel\": %.1f, \"temp\": %d, \"humidity\": %d, \"out\": %d, \"tip\": %.1f, \"slots\": [",
            i ? ", " : "", b->lite ? "lite" : "cfs", b->addr, b->off ? "false" : "true", b->off ? "off" : b->loader ? "boot loader" : b->addr == 0xfe ? "no address" : "running",
            modes[box_mode(b)], buffers[box_buffer(b)], b->buf, b->wheel, b->temp, b->humidity, b->out, b->out >= 0 ? b->tip : 0.0);
        for (k = 0; k < 4; k++) {
            const CfsSlot *s = &b->slot[k];

            PUT("%s{\"spool\": %s, \"tag\": \"%s\", \"left\": %d, \"jam\": %s}", k ? ", " : "", s->present ? "true" : "false",
                s->present && s->tagged ? s->tag : "", s->present ? (int)(s->left_mm * 100 / s->total_mm + 0.5) : 0, s->jam ? "true" : "false");
        }
        PUT("]}");
    }
    PUT("]}");
}
#undef PUT
