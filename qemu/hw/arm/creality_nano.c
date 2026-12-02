/*
 * Creality's CFS nano as the K3 has it (its screen calls it the "Filament Feed System"): a
 * unit with four inlets, one feed motor and a selector (a cam) that couples the feed motor to
 * one inlet at a time, on the printer's RS-485 line (t113_rs485.c is the line).
 *
 * This is a unit that answers the bus - what its firmware would say, not its firmware.  The
 * frames, the commands and the unit's behaviour are from Creality's programs on both ends:
 * the unit's own (cfs4_231_000 and cfs4_326_000, read statically) and the printer's
 * box_nano_wrapper; written up in ~/scribbler-work/src/cfs-nano.md, what the running printer then
 * showed in ~/scribbler-work/src/cfs-nano-bringup.md.  Nothing here was compared with a real unit.
 * Where a number is not from those programs it says "chosen".
 *
 * A frame: f7, address, length (of what follows), a flag, the command, data, CRC-8
 * (polynomial 7) from the length on.  The flag of an answer is its status: 0 for "done".
 *
 * The unit is in its boot loader or in its program:
 * - The boot loader is what the printer's /usr/bin/mcu_util_485 finds at power-on: "who is
 *   there" (a1 to the class fa) is answered with kind 8, mode 1 and the chip's 12-byte number;
 *   a0 gives the address 35; f0 00 asks the version (25 characters: the board and the program
 *   in it, the one the printer's firmware ships, so nothing is written); f0 02 starts the
 *   program.  The real loader is in no firmware package: this one answers as the tool wants.
 *   Chosen: it also starts the program by itself after 30 s.
 * - The program has the address fa in store, which on the wire is 35.  It takes frames to 35,
 *   eb, fa and ff.  a1 with a range that holds fa is answered from fa after a random time up
 *   to a second; a2 at 35.  Command 56 (the printer's start-up script sends it to eb) is
 *   acknowledged and resets the chip 100 ms later: the boot loader again.  So does 0b 00 to ff.
 *
 * What the unit is made of here:
 * - Four channels, A to D.  On a K3 each belongs to one hot end (A to nozzle 0 ...): its
 *   filament runs from the inlet through the unit and a tube of its own into that hot end.
 *   A channel has filament at its inlet or not; the front end of the filament is `tip` mm
 *   from the unit; an odometer counts what passes (mm, as a float; its sign by command 17).
 * - The cam stands at home, or on a channel: then the feed motor moves that channel's
 *   filament.  The state answer's last byte has a 0 bit for the channel the cam is on (at
 *   home two: the firmware's table).  "Mode print" and "let go" (command 11 stage 2, 10
 *   stage 4) turn the cam on to the next channel's place, which sets the channel free.
 * - Along a channel's way: the tool head's filament switch at `path` mm (it sees the filament
 *   of the hot end that is in the head, and nothing with the head empty), the extruder's
 *   gears NANO_GEARS mm further, the cutter, the nozzle.  The unit alone pushes a filament as
 *   far as the gears; past them the extruder moves it - of the hot end in the head only.
 *   That geometry is chosen (so are the speeds: the motor's "220" is taken as 40 mm/s); the
 *   real one is not known.
 * - By itself (the firmware's "pre-load"): 2 s after a filament appears at an inlet, in mode
 *   idle with pre-loading enabled for all four, it feeds until the filament stops against
 *   something and pulls back by the "back" distance (95 mm as the K3 sets it); the state
 *   answer then carries "pre-load done" for the channel (status 30).  The inlets that have
 *   filament when the program starts count as just put in (the firmware debounces them from
 *   "nothing"): inferred.
 * - Hardware 300 (program 326) has a buffer a channel and refills it while printing; here
 *   the buffers read "middle" and a channel's filament simply follows the extruder - which is
 *   also all that hardware 200 (program 231) does - with one exception: a filament stuck in
 *   the unit ("jam") while it is printed from.  The extruder then empties the buffer
 *   (NANO_BUFFER mm, chosen), the program's refill stalls twice (its feed_buffer_full: 16
 *   samples of 100 ms without a millimetre, a retry, and all that once more: NANO_REFILL_MS,
 *   chosen from those numbers) and it stores error 52; the buffer reads "empty" (2) meanwhile.
 * - What a person can do to a channel (nano_control):
 *     out / in   the filament pulled out of the unit, all of it / one pushed in (what was left
 *                in the tube of an earlier one that ran out is forgotten: chosen)
 *     empty      the spool's end passes the inlet.  What is ahead of it stays and goes on to
 *                the nozzle with the extruder: its rear end (`tail`) travels along; the
 *                odometer stops counting when it has passed the wheel (NANO_WHEEL mm into the
 *                unit, chosen), the head's switch opens when it has passed the switch, and
 *                the gears turn without it after that.  The unit's motor does not move what
 *                is left (nothing at the inlet: the firmware feeds nothing then).
 *     jam / ok   stuck in the unit: neither the unit's motor nor the extruder moves it, in
 *                either direction, and its odometer stands (the gears slip)
 *     clog / ok  stuck beyond the unit (a blocked hot end): as "jam" for the motors and the
 *                odometer, but the buffer stays full, so the program sees nothing wrong
 *
 * With the simulated machine (printer_boards.c) the unit shares the file the filament boxes
 * use (CfsLink): it says which hot ends have filament up to the head's switch; the machine
 * says where the extruder is, which hot end is in the head, and when the cutter has cut.
 *
 * Description lines (among the machine's cfs=FILE):
 *   unit SERIAL VERSION [NUMBER]   the unit: its chip's number (24 hex digits), the version
 *                                  its boot loader says (25 characters), its serial number
 *                                  text (4 to 19 characters; without: none, as a blank unit)
 *   inlet LETTER spool|none        what is at an inlet (A to D)
 *   path MM                        from the unit to the tool head's switch
 *   heads 1                        the printer has one tool head (the SPARKX i7; see below)
 * and, as the unit was left at the last switching off (nano_save() writes them):
 *   at LETTER MM [TAIL]            where this channel's filament ends; with TAIL: its spool ran out and
 *                                  the rear end of what is left is TAIL mm from the inlet
 * Empty lines and those beginning with # say nothing.
 *
 * "heads 1" - the unit on a printer with one tool head, as the SPARKX i7 has it on its CAN
 * bus (answers on identifier 435; t113_rs485.c cuts the frames), with the program cfs4_154.
 * What is different, from that program read statically (cfs-work/fw-nano-cfs6-ccl-notes.txt 3)
 * and from the printer's side, which is plain source there (box_cfs_nano.py, extDev.py):
 * - The four ways join just above the tool head (NANO_MERGE mm before its switch; chosen):
 *   one filament at a time can be past that place.  The head's switch sees that one, the
 *   extruder's gears move it, the cutter cuts it.  The machine is told "a filament is in the
 *   head's switch" as a filament box tells it (CfsLink at_toolhead), and tells only where the
 *   extruder is and when the cutter has cut.
 * - A change of filament: the cut, then command 1f (pull back so many mm at a speed, answered
 *   at once) while the extruder turns back, "mode idle" to end it, 11 02 to let go; then 10
 *   stage 0 for the new one until the head's switch has it, 10 stage 5 (14 mm slowly) while
 *   the extruder takes 13 mm, and the extruder alone - the printer watches the odometer.
 *   Chosen: "mode idle" stops a pull of 1f that still runs (the printer sends it for that).
 * - The program takes frames to 35, fa and ff, always answers from 35 (a1 too, at once), has
 *   no a3 and no commands 02, 03, 05 (they are not in its table: nothing is said).
 * - Pre-loading by itself feeds a filament put in to the "feed" length of command 20 from
 *   the inlet, at most to "back" mm short of where the ways join, and leaves it there
 *   (chosen; on the K3 it runs to the hot end and backs off).  The i7 was not seen to send
 *   command 20: with the program's 580 and 95 that is 95 mm short of the join.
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
#include "creality_nano.h"
#include <math.h>

#define MS              1000000ll
#define NANO_GEARS      12.0            /* mm from the tool head's switch to the extruder's gears (chosen) */
#define NANO_CUTTER     5.0             /* mm from the gears to the cutter (chosen) */
#define NANO_NOZZLE     60.0            /* mm from the gears to the nozzle's end (chosen) */
#define NANO_MM_S       (37.9 / 220)    /* mm/s for 1 of the motor's speed: 16667 steps/s at 439.5 steps/mm for "220" (the program's numbers) */
#define NANO_MM_S_ONE   (40.0 / 220)    /* ... of a unit for one tool head (other hardware, program 154: not run; chosen) */
#define NANO_CAM_MS     600             /* ... and a move of its cam (chosen) */
#define NANO_CAM_TURN_MS 1470           /* a turn of the cam: 24576 steps at that rate */
#define NANO_CAM_HOME_MS 250            /* the program looks for the cam's home flag again before it turns it (seen: 260 ms) */
#define NANO_EDGE       2.33            /* mm of filament from one edge of an odometer's signal to the next: what it counts in */
#define NANO_PUT_IN_MS  5000            /* a unit that never ran: its filaments are put in so long after the printer first asked its state */
#define NANO_FILL_MS    900             /* board 300, "mode print": feeding the channel's buffer full first (seen: 1.2 to 1.3 s with the cam) */
#define NANO_SLICE      0.002           /* s: motion is reckoned in steps no longer than this */
#define NANO_WHEEL      30.0            /* mm from the inlet's switch to the feed gear and the odometer (chosen) */
#define NANO_BUFFER     20.0            /* mm the extruder can take out of a channel's buffer before it reads "empty" (chosen) */
#define NANO_REFILL_MS  7000            /* from "buffer empty" to error 52 when the refill stalls (chosen from the program's numbers) */
#define NANO_MERGE      5.0             /* one tool head: mm from where the four ways join to the head's switch (chosen) */
#define NANO_ADDR       0x35
#define NANO_CLASS      0xfa

enum { MODE_IDLE, MODE_PRELOADING, MODE_PRINTING, MODE_FEEDING, MODE_ERROR, MODE_TEST };
enum { CAM_HOME = -1, CAM_MOVING = -2 };

enum {
    JOB_NONE,
    JOB_CAM,        /* the cam to a place */
    JOB_FEED0,      /* command 10 stage 0: cam to the channel, feed until the filament stops */
    JOB_MOVE,       /* so many mm forward or back */
    JOB_PRELOAD,    /* by itself: feed until it stops, back off */
};

typedef struct NanoChannel {
    bool present;               /* filament at the inlet */
    bool jam;                   /* stuck in the unit: its motor does not move it, the extruder cannot move it */
    bool clog;                  /* stuck beyond the unit: the same, but the unit's buffer stays full */
    double tail;                /* the spool has run out: where the rear end of what is left is (mm from the inlet); < 0: there is a spool behind it */
    double starved;             /* mm the extruder has turned without getting any of a jammed filament: the buffer's way */
    int64_t starved_at;         /* when the buffer became empty; 0: it is not */
    bool waiting;               /* put in, not yet pre-loaded */
    int64_t since;              /* when it was put in */
    double tip;
    double odo;                 /* what the odometer says: whole edges of NANO_EDGE mm */
    double passed;              /* mm of filament that have passed its wheel, back counted off */
    int sign;                   /* an edge counts +1 or -1: as command 17 said last, or the unit's own last move (forward +1, back -1) */
    bool full;                  /* board 300: the unit has pushed this filament up against something - its buffer reads "full" */
    uint8_t event;              /* for the next state answer: 1 put in, 2 taken out, 3 pre-load done */
    int64_t moved_at;
} NanoChannel;

typedef struct NanoJob {
    int kind, ch, cam, phase;
    uint8_t reply;              /* the command its end is answered as; 0: no answer */
    int dir;
    double speed, mm, from;
    int64_t start, until;
    int64_t wait;               /* more time before it is done, besides the cam's */
} NanoJob;

#define NANO_JOBS 4

struct Nano {
    bool there, off, loader;
    bool pro;                   /* board 300 (program 326): a buffer a channel; the program says it is kind 12 */
    bool path_said;
    bool fresh;                 /* never run before (no "at" line): its filaments are put in once the printer speaks to its program */
    uint8_t put_in;             /* ... those: a bit a channel */
    int64_t put_in_at;          /* ... when; 0: the printer has not spoken yet */
    bool single;                /* the printer has one tool head: the four ways join before it */
    uint8_t loader_addr, addr;
    int64_t reset_at, loader_until;
    uint8_t uid[12];
    char version[26];
    char sn[33];
    uint32_t random;
    NanoChannel ch[4];
    uint8_t mode, err;
    int cur;                    /* the channel in use */
    uint8_t enable;             /* pre-loading by itself: a bit a channel; it runs only with all four */
    uint16_t preload, back;
    uint8_t order;              /* the "channel order" flag: kept, nothing done with it */
    int cam;                    /* CAM_HOME, CAM_MOVING, or the channel it is on */
    int cog;                    /* the feed motor: 1 forward, -1 back, 0 stands */
    double cog_speed;           /* mm/s */
    bool stop;                  /* "stop" was asked of the running job */
    NanoJob job, next[NANO_JOBS];
    int nnext;
    double path;
    int64_t now;
    double e_mm, e_seen;
    uint32_t cuts, cuts_seen;
    int in_head;
    bool gripped, machine;
    CfsReply *out;
    int nout;
};

static uint8_t nano_crc8(const uint8_t *data, int len)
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

static void nano_say(Nano *n, uint8_t addr, uint8_t status, uint8_t cmd, const void *data, int len, int64_t delay)
{
    CfsReply *r;

    if (!n->out || n->nout >= CFS_REPLIES_MAX) {
        return;
    }
    r = &n->out[n->nout++];
    r->data[0] = 0xf7;
    r->data[1] = addr;
    r->data[2] = len + 3;
    r->data[3] = status;
    r->data[4] = cmd;
    if (len) {
        memcpy(r->data + 5, data, len);
    }
    r->data[5 + len] = nano_crc8(r->data + 2, len + 3);
    r->len = len + 6;
    r->delay_ns = delay;
}

/* the address the program has on the wire: 35 until it is given one of 38..3f */
static uint8_t nano_wire(const Nano *n)
{
    return n->addr == NANO_CLASS ? NANO_ADDR : n->addr;
}

static double nano_gears(const Nano *n)
{
    return n->path + NANO_GEARS;
}

/* one tool head: where the four ways join */
static double nano_merge(const Nano *n)
{
    return n->path - NANO_MERGE;
}

/* where a filament pre-loaded (and on a nozzle changer backed off) ends */
static double nano_parked(const Nano *n)
{
    if (n->single) {
        /* by itself the unit never pushes a filament to where the ways join (chosen) */
        return n->preload < nano_merge(n) - n->back ? n->preload : nano_merge(n) - n->back;
    }
    return nano_gears(n) - n->back;
}

Nano *nano_new(void)
{
    Nano *n = calloc(1, sizeof(*n));
    int i;

    n->path = 700;              /* more than the 620 mm the program feeds a filament that is put in */
    n->fresh = true;
    n->preload = 580;           /* the program 326's own numbers until the printer sets them (it sets 580 and 95) */
    n->back = 95;
    n->enable = 0x0f;
    n->cam = CAM_HOME;
    n->cur = -1;
    n->in_head = -1;
    n->addr = NANO_CLASS;
    for (i = 0; i < 4; i++) {
        n->ch[i].sign = 1;
        n->ch[i].tip = -1;      /* not said yet */
        n->ch[i].tail = -1;
    }
    return n;
}

void nano_free(Nano *n)
{
    free(n);
}

bool nano_there(const Nano *n)
{
    return n && n->there;
}

bool nano_word(const char *word)
{
    return !strcmp(word, "unit") || !strcmp(word, "inlet") || !strcmp(word, "path") || !strcmp(word, "at") || !strcmp(word, "heads");
}

bool nano_describe(Nano *n, const char *line)
{
    char word[16], a[64], b[64], d[64] = "";
    unsigned x;
    double v, w;
    int i, got;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!strcmp(word, "unit") && (got = sscanf(line, "%*s %63s %63s %63s", a, b, d)) >= 2 && !n->there) {
        if (strlen(a) != 24 || strlen(b) != 25 || (got == 3 && (strlen(d) < 4 || strlen(d) > 19))) {
            return false;
        }
        for (i = 0; i < 12; i++) {
            if (sscanf(a + 2 * i, "%2x", &x) != 1) {
                return false;
            }
            n->uid[i] = x;
            n->random = n->random * 31 + x;
        }
        strcpy(n->version, b);
        n->pro = !strncmp(b, "cfs4_300", 8);
        strcpy(n->sn, got == 3 ? d : "");
        n->there = true;
        n->loader = true;       /* as switched on */
        return true;
    }
    if (!n->there) {
        return false;
    }
    if (!strcmp(word, "inlet") && sscanf(line, "%*s %15s %63s", a, b) == 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        NanoChannel *c = &n->ch[a[0] - 'A'];

        if (strcmp(b, "spool") && strcmp(b, "none")) {
            return false;
        }
        c->present = !strcmp(b, "spool");
        return true;
    }
    if (!strcmp(word, "path") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 2400) {
        n->path = v;
        n->path_said = true;
        return true;
    }
    if (!strcmp(word, "heads") && sscanf(line, "%*s %u", &x) == 1 && (x == 1 || x == 4)) {
        n->single = x == 1;
        if (n->single && !n->path_said) {
            n->path = 500;
        }
        return true;
    }
    if (!strcmp(word, "at") && (got = sscanf(line, "%*s %15s %lf %lf", a, &v, &w)) >= 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        n->fresh = false;
        if (v >= 0 && v <= nano_gears(n) + NANO_NOZZLE) {
            n->ch[a[0] - 'A'].tip = v;
            n->ch[a[0] - 'A'].tail = got == 3 && w >= 0 && w <= v ? w : -1;
            if (n->ch[a[0] - 'A'].tail >= 0) {
                n->ch[a[0] - 'A'].present = false;      /* its spool ran out: nothing at the inlet, whatever the "inlet" line says */
            }
        }
        return true;
    }
    return false;
}

/* ---- the filaments ---- */

static void nano_set_error(Nano *n, uint8_t code)
{
    n->err = code;
    if (code) {
        n->mode = MODE_ERROR;
    }
}

static void nano_set_mode(Nano *n, uint8_t mode)
{
    n->mode = mode;
    if (mode == MODE_IDLE) {
        n->err = 0;
    }
}

/* a filament is in its tool head's switch: its front end is past it and, of one that ran out, the rear end is not */
static bool nano_at_switch(const Nano *n, const NanoChannel *c)
{
    return c->tip >= n->path - 1e-9 && c->tail < n->path;
}

int nano_loaded(const Nano *n)
{
    int i, mask = 0;

    for (i = 0; i < 4; i++) {
        mask |= nano_at_switch(n, &n->ch[i]) << i;
    }
    return mask;
}

int nano_at_toolhead(const Nano *n)
{
    int i;

    for (i = 0; n->single && i < 4; i++) {
        if (nano_at_switch(n, &n->ch[i])) {
            return 1 + i;
        }
    }
    return 0;
}

uint16_t nano_can_id(const Nano *n)
{
    return 0x435;
}

/* one tool head: the filament that is past the place where the ways join is the one "in the head" */
static void nano_single(Nano *n)
{
    int i;

    n->in_head = -1;
    for (i = 0; i < 4; i++) {
        if (n->ch[i].tip > nano_merge(n) + 1e-9 && (n->in_head < 0 || n->ch[i].tip > n->ch[n->in_head].tip)) {
            n->in_head = i;
        }
    }
    n->gripped = n->in_head >= 0;
}

void nano_machine(Nano *n, double e_mm, uint32_t cuts, int in_head, bool gripped)
{
    if (!n->machine) {
        n->machine = true;
        n->e_seen = e_mm;
        n->cuts_seen = cuts;
    }
    n->e_mm = e_mm;
    n->cuts = cuts;
    if (n->single) {
        nano_single(n);
        return;
    }
    n->in_head = in_head >= 0 && in_head < 4 ? in_head : -1;
    n->gripped = gripped && n->in_head >= 0;
}

/* the filaments move for `dt` seconds while the extruder turns by `de` mm */
static void nano_move(Nano *n, double dt, double de)
{
    double gears = nano_gears(n);
    int i;

    if (n->single) {
        nano_single(n);
    }
    for (i = 0; i < 4; i++) {
        NanoChannel *c = &n->ch[i];
        bool mounted = n->gripped && n->in_head == i;
        bool stuck = c->jam || c->clog;
        double push = n->cam == i && c->present && !stuck ? n->cog * n->cog_speed * dt : 0, moved = 0, e = mounted ? de : 0;

        if (c->tail >= gears) {
            e = 0;                              /* the end of a filament that ran out has left the gears: they turn without it */
        }

        /*
         * In the extruder's gears they move it, whatever the unit does.  A filament the unit has
         * pushed up against gears that stand (or turn back) is not in them yet: the unit can pull
         * it away again, as its pre-load does after running against the stop.
         */
        if (mounted && c->tip >= gears - 0.01 && (c->tip > gears + 0.01 || e > 0 || push >= 0)) {
            if (stuck) {
                /* it cannot be pulled out of the unit, nor pushed back into it: the gears slip.  Printing, they empty the unit's buffer */
                if (c->jam && e > 0 && n->mode == MODE_PRINTING && n->cur == i && !n->loader && !n->off) {
                    c->starved += e;
                    if (c->starved >= NANO_BUFFER && !c->starved_at) {
                        c->starved_at = n->now ? n->now : 1;
                    }
                }
                e = 0;
            }
            moved = e;
            c->tip += e;
            if (c->tip > gears + NANO_NOZZLE) {
                c->tip = gears + NANO_NOZZLE;   /* what leaves the nozzle is no longer in the way */
            } else if (c->tip < gears - 1) {
                moved += gears - 1 - c->tip;
                c->tip = gears - 1;             /* out of the gears: they turn on without it */
            }
        } else if (push) {
            double to = c->tip + push;

            if (n->single && n->in_head >= 0 && n->in_head != i && to > nano_merge(n)) {
                /* another filament is where the ways join: this one stops against it */
                to = c->tip > nano_merge(n) ? c->tip : nano_merge(n);
            } else if (to > gears && push > 0) {
                /* the gears take it only while they turn forward */
                to = e > 0 ? (to < gears + e ? to : gears + e) : gears;
                if (to < c->tip) {
                    to = c->tip;
                }
            } else if (to < 0) {
                to = 0;
            }
            moved = to - c->tip;
            c->tip = to;
        }
        if (moved > 1e-7 || moved < -1e-7) {
            if (c->tail < NANO_WHEEL) {         /* (the end of a filament that ran out has not passed the wheel) */
                /*
                 * The wheel gives an edge every NANO_EDGE mm, whichever way the filament goes, and the
                 * program adds or takes one for each as its direction byte stands: set by command 17
                 * and by every move the unit makes itself.  So what the extruder pulls back after a
                 * feed counts up.
                 */
                double before = floor(c->passed / NANO_EDGE);

                c->passed += moved;
                if (n->single) {
                    c->odo += moved * c->sign;  /* (that unit's program was not run: as before, the way itself) */
                } else {
                    c->odo += fabs(floor(c->passed / NANO_EDGE) - before) * NANO_EDGE * c->sign;
                }
                c->moved_at = n->now;
            }
            if (c->tail >= 0) {
                c->tail = c->tail + moved > 0 ? c->tail + moved : 0;
            }
        }
    }
}

/* ---- jobs ---- */

static void nano_job_end(Nano *n, uint8_t result)
{
    uint8_t reply = n->job.reply;

    n->cog = 0;
    n->job.kind = JOB_NONE;
    n->stop = false;
    if (reply) {
        nano_say(n, nano_wire(n), result, reply, NULL, 0, 0);
    }
}

static int nano_cam_place(const Nano *n, int ch)
{
    return n->single ? 45 + 90 * ch : 315 - 90 * ch;
}

/*
 * "Letting go" of a channel turns the cam on to the next place: the program's next channel, 90
 * degrees on.  On a K3 the inlets are the program's channels the other way round (A is its
 * fourth), so from A that is D's place (seen: the state answer's last byte 07 after an unload of A).
 */
static int nano_next_place(const Nano *n, int ch)
{
    return n->single ? (ch + 1) & 3 : (ch + 3) & 3;
}

static void nano_job_begin(Nano *n, const NanoJob *j)
{
    n->job = *j;
    n->job.start = n->now;
    n->job.phase = 0;
    n->stop = false;
    if (j->kind != JOB_CAM && j->ch >= 0) {
        n->job.cam = j->ch;
    }
    if (n->cam != n->job.cam) {
        /* the cam turns one way only: home is 0 degrees; the inlets' places 315, 225, 135, 45 (A is the program's channel 4 on a K3) */
        int from = n->cam < 0 ? 0 : nano_cam_place(n, n->cam), to = n->job.cam < 0 ? 360 : nano_cam_place(n, n->job.cam);

        n->cam = CAM_MOVING;
        n->job.until = n->now + (n->single ? NANO_CAM_MS : NANO_CAM_HOME_MS + (to - from + 360) % 360 * NANO_CAM_TURN_MS / 360) * MS;
    } else {
        n->job.until = n->now;
    }
    n->job.until += j->wait;
}

static void nano_job(Nano *n, int kind, int ch, int cam, uint8_t reply, int dir, double speed, double mm)
{
    NanoJob j = { .kind = kind, .ch = ch, .cam = cam, .reply = reply, .dir = dir, .speed = speed * (n->single ? NANO_MM_S_ONE : NANO_MM_S), .mm = mm };

    if (n->job.kind == JOB_NONE) {
        nano_job_begin(n, &j);
    } else if (n->nnext < NANO_JOBS) {
        n->next[n->nnext++] = j;
    }
}

/* a job with a later answer runs or waits: the firmware's "busy" */
static bool nano_busy(const Nano *n)
{
    return n->job.kind != JOB_NONE;
}

/* where the cam goes when nothing is asked of the unit: home, or to an inlet without filament */
static int nano_parking(const Nano *n)
{
    int i, count = 0;

    for (i = 0; i < 4; i++) {
        count += n->ch[i].present;
    }
    if (count == 0 || count == 4) {
        return CAM_HOME;
    }
    if (n->cam >= 0 && !n->ch[n->cam].present) {
        return n->cam;
    }
    for (i = 0; i < 4; i++) {
        if (!n->ch[i].present) {
            return i;
        }
    }
    return CAM_HOME;
}

/* the running job, looked at after the filaments have moved */
static void nano_job_run(Nano *n)
{
    NanoJob *j = &n->job;
    NanoChannel *c = &n->ch[j->ch >= 0 ? j->ch : 0];
    int64_t still;
    double went;

    if (j->kind == JOB_NONE) {
        if (n->nnext) {
            NanoJob next = n->next[0];

            memmove(n->next, n->next + 1, --n->nnext * sizeof(next));
            nano_job_begin(n, &next);
        }
        return;
    }
    if (j->phase == 0) {
        if (n->now < j->until) {
            return;
        }
        n->cam = j->cam;
        if (j->kind == JOB_CAM) {
            nano_job_end(n, 0);
            return;
        }
        j->phase = 1;
        j->from = c->tip;
        j->start = n->now;
        c->moved_at = n->now;
        if (!n->single) {
            c->sign = j->dir < 0 ? -1 : 1;
        }
        if (j->dir < 0) {
            c->full = false;
        }
        n->cog = j->dir;
        n->cog_speed = j->speed;
        return;
    }
    still = n->now - c->moved_at;
    went = (c->tip - j->from) * j->dir;
    switch (j->kind) {
    case JOB_FEED0:
        /* until it has fed all it may, is told to stop, or the odometer stands for 0.8 s (error 9), or too long (error 10) */
        if (n->stop || went >= j->mm) {
            c->full = c->full || c->tip >= nano_gears(n) - 0.01;
            nano_job_end(n, 0);
        } else if (still >= 800 * MS) {
            /*
             * It stands.  After a feed that ran, the program stops its motor and says nothing (seen
             * with program 326: a filament 2 s against the extruder's gears, no error) - the
             * printer's "stop" is on its way; one that never moved is error 9.
             */
            c->full = went >= 3;
            nano_job_end(n, 0);
            if (went < 3 || n->single) {
                nano_set_error(n, 0x09);
            }
        } else if (n->now - j->start >= (int64_t)(j->mm / j->speed * 1000 + 5000) * MS) {
            nano_job_end(n, 0);
            nano_set_error(n, 0x0a);
        }
        break;
    case JOB_MOVE:
        /* until the odometer shows the distance or "stop"; a long move ends when nothing moves for 1.2 s */
        if (n->stop || went >= j->mm - 1e-6) {
            nano_job_end(n, 0);
        } else if (j->mm > 120 && still >= 1200 * MS) {
            nano_job_end(n, 0x0a);
        } else if (n->now - j->start >= (int64_t)(j->mm / j->speed * 1000 + 1500) * MS) {
            nano_job_end(n, 0);                 /* its steps are done (what the firmware then says: not read; chosen) */
        }
        break;
    case JOB_PRELOAD:
        if (j->phase == 1) {
            bool stalled = still >= 800 * MS;

            if (!c->present || n->stop || (stalled && (went < n->back - 0.5 || !n->single))) {
                /*
                 * Given up.  A nozzle changer's unit that meets a stop before the length is fed
                 * says nothing (seen with program 326: "move_by_distance: odom not change", no event):
                 * its tubes are longer than what it feeds by itself.
                 */
                j->phase = 3;
            } else if (stalled) {
                j->phase = 2;                   /* against something: back off */
                j->from = c->tip;
                j->dir = n->cog = -1;
                c->moved_at = n->now;
                break;
            } else if (went >= j->mm) {
                c->event = 3;
                j->phase = 3;
            } else {
                break;
            }
        } else if (j->phase == 2) {
            if (went >= n->back || still >= 800 * MS) {
                c->event = 3;
                j->phase = 3;
            } else {
                break;
            }
        }
        nano_job_end(n, 0);
        c->waiting = false;
        nano_set_mode(n, MODE_IDLE);
        nano_job(n, JOB_CAM, -1, nano_parking(n), 0, 0, 0, 0);
        break;
    }
}

/*
 * Printing (program 326): the channel's buffer is empty and the refill does not move the
 * filament - twice - : error 52.  Without the jam, or out of "print", the buffer is as it was.
 */
static void nano_refill(Nano *n)
{
    int i;

    for (i = 0; i < 4; i++) {
        NanoChannel *c = &n->ch[i];

        if (!c->jam || n->mode != MODE_PRINTING || n->cur != i) {
            c->starved = 0;
            c->starved_at = 0;
        } else if (c->starved_at && n->now - c->starved_at >= NANO_REFILL_MS * MS) {
            c->starved_at = 0;
            c->starved = 0;
            nano_set_error(n, 0x52);
        }
    }
}

/* a channel's buffer as commands 05 and 08 say it: 0 middle, 2 empty */
static uint8_t nano_buffer(const NanoChannel *c)
{
    return c->starved_at ? 2 : c->full ? 1 : 0;
}

/* pre-loading by itself: idle, enabled for all four, a filament put in 2 s ago and more */
static void nano_auto(Nano *n)
{
    int i;

    if (n->mode != MODE_IDLE || n->enable != 0x0f || nano_busy(n)) {
        return;
    }
    for (i = 0; i < 4; i++) {
        NanoChannel *c = &n->ch[i];

        if (c->waiting && c->present && n->now - c->since >= 2000 * MS) {
            if (n->single && c->tip > nano_parked(n) + 1) {
                c->waiting = false;     /* it stands further in already (in the tool head): nothing done, nothing told */
                continue;
            }
            n->mode = MODE_PRELOADING;
            nano_job(n, JOB_PRELOAD, i, i, 0, 1, 150, n->single ? nano_parked(n) - c->tip : 40 + n->preload);
            return;
        }
    }
}

static void nano_inserted(Nano *n, int i)
{
    NanoChannel *c = &n->ch[i];

    c->present = true;
    c->waiting = true;
    c->since = n->now;
    c->event = 1;
}

static void nano_removed(Nano *n, int i)
{
    NanoChannel *c = &n->ch[i];

    c->present = false;
    c->waiting = false;
    c->event = 2;
    if (n->mode == MODE_PRELOADING && n->job.kind == JOB_PRELOAD && n->job.ch == i) {
        n->stop = true;
    } else if (n->mode == MODE_IDLE) {
        nano_job(n, JOB_CAM, -1, nano_parking(n), 0, 0, 0, 0);
    } else if (n->mode == MODE_PRINTING && n->cur == i) {
        nano_set_error(n, 0x50);                /* ran out while printing from it */
    }
}

/* the program starts: the inlets with filament count as just put in */
static void nano_start(Nano *n)
{
    int i;

    n->loader = false;
    n->addr = NANO_CLASS;
    n->mode = MODE_IDLE;
    n->err = 0;
    n->cur = -1;
    n->enable = 0x0f;
    n->cam = CAM_HOME;          /* (it homes its cam first; the time that takes is left out) */
    n->cog = 0;
    n->job.kind = JOB_NONE;
    n->nnext = 0;
    for (i = 0; i < 4; i++) {
        NanoChannel *c = &n->ch[i];

        c->event = 0;
        c->waiting = false;
        c->odo = 0;
        c->sign = 1;
        c->full = false;
        if (c->tip < 0) {
            c->tip = c->present && n->single ? nano_parked(n) : 0;
        }
        /*
         * The program says nothing about filaments that are at its inlets when it starts, and does
         * nothing with them (seen with programs 326 and 231): no event, no pre-load.  A printer
         * knows them from before.  Only a unit that never ran is different here: its filaments
         * are put in as a person would after switching on for the first time, NANO_PUT_IN_MS
         * after the printer has first asked the program how it stands (nano_command()) - else
         * the printer would never hear of them.  (Put in before the printer listens, it hears
         * "pre-loaded" without the "put in" before it, and does not read the spools' tags.)
         */
        if (c->present && n->single) {
            nano_inserted(n, i);
            c->since = n->now - 1500 * MS;      /* (the inlet's switch takes half a second to be believed) */
        } else if (c->present && n->fresh) {
            n->put_in |= 1 << i;
            c->present = false;
        }
    }
    n->put_in_at = 0;
}

static void nano_reset(Nano *n)
{
    n->reset_at = 0;
    n->loader = true;
    n->loader_addr = 0;
    n->loader_until = n->now + 30000 * MS;
    n->cog = 0;
    n->job.kind = JOB_NONE;
    n->nnext = 0;
    if (n->cam == CAM_MOVING) {
        n->cam = CAM_HOME;
    }
}

static void nano_advance(Nano *n, int64_t now)
{
    double dt = (now - n->now) / 1e9, de = n->e_mm - n->e_seen;
    int k, steps;

    if (dt < 0) {
        dt = 0;
    }
    if (!n->loader_until && n->loader) {
        n->loader_until = now + 30000 * MS;     /* power-on */
    }
    if (n->reset_at && now >= n->reset_at) {
        n->now = now;
        nano_reset(n);
    }
    if (n->loader && !n->off && now >= n->loader_until) {
        n->now = now;
        nano_start(n);
    }
    if (n->fresh && n->put_in_at && now >= n->put_in_at && !n->loader && !n->off) {
        int i;

        n->now = now;
        for (i = 0; i < 4; i++) {
            if (n->put_in >> i & 1) {
                n->ch[i].tip = 0;
                nano_inserted(n, i);
            }
        }
        n->fresh = false;
        n->put_in = 0;
    }
    /* the cutter cuts the filament of the hot end in the head: the rest stays in the hot end */
    if (n->cuts != n->cuts_seen) {
        if (n->gripped && n->ch[n->in_head].tip > nano_gears(n) + NANO_CUTTER) {
            n->ch[n->in_head].tip = nano_gears(n) + NANO_CUTTER;
        }
        n->cuts_seen = n->cuts;
    }
    steps = (n->cog || n->job.kind != JOB_NONE || de) ? (int)(dt / NANO_SLICE) + 1 : 1;
    if (steps > 5000) {
        steps = 5000;
    }
    for (k = 1; k <= steps; k++) {
        n->now = now - (int64_t)((steps - k) * (dt / steps) * 1e9);
        if (n->loader || n->off) {
            n->cog = 0;                         /* no program runs the motors; the extruder still moves what it has */
        }
        nano_move(n, dt / steps, de / steps);
        if (!n->loader && !n->off) {
            nano_job_run(n);
            nano_refill(n);
            nano_auto(n);
        }
    }
    n->now = now;
    n->e_seen = n->e_mm;
}

int nano_step(Nano *n, int64_t now, CfsReply out[CFS_REPLIES_MAX])
{
    n->out = out;
    n->nout = 0;
    if (n->there) {
        nano_advance(n, now);
    }
    n->out = NULL;
    return n->nout;
}

int64_t nano_wake(const Nano *n)
{
    int i;

    if (!n->there || n->off) {
        return -1;
    }
    if (n->loader) {
        return 500 * MS;
    }
    if (n->job.kind != JOB_NONE || n->nnext || n->cog || n->reset_at) {
        return 20 * MS;
    }
    for (i = 0; i < 4; i++) {
        if (n->ch[i].waiting && n->mode == MODE_IDLE && n->enable == 0x0f) {
            return 100 * MS;
        }
    }
    return 50 * MS;                             /* the extruder may move a filament */
}

/* ---- the boot loader ---- */

static void nano_loader(Nano *n, uint8_t addr, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t reply[14] = { 8, 1 };       /* a feed unit; in its boot loader */

    memcpy(reply + 2, n->uid, 12);
    if (cmd == 0xa1 && addr == NANO_CLASS) {
        nano_say(n, NANO_CLASS, 0, 0xa1, reply, 14, 0);
        n->loader_until = n->now + 30000 * MS;
    } else if (cmd == 0xa0 && addr == NANO_CLASS && len >= 13 && !memcmp(data + 1, n->uid, 12)) {
        n->loader_addr = data[0];
        nano_say(n, data[0], 0, 0xa0, reply, 14, 0);
        n->loader_until = n->now + 30000 * MS;
    } else if (cmd == 0xf0 && n->loader_addr && addr == n->loader_addr && len) {
        if (data[0] == 0) {
            nano_say(n, addr, 0, 0xf0, n->version, strlen(n->version), 0);
            return;
        }
        reply[0] = 0x21;                /* a new program: not taken */
        if (data[0] == 3) {
            reply[0] = 0x04;
        } else if (data[0] == 2) {
            reply[0] = 0x75;
            nano_start(n);
        }
        nano_say(n, addr, 0, 0xf0, reply, 1, 0);
    } else if (cmd == 0x0b && addr == 0xff && len && data[0] == 1) {
        nano_start(n);                  /* "loader to application" */
    }
}

/* ---- the program ---- */

static int nano_channel(uint8_t mask)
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

/* the cam's place as the state answer's last byte says it: a 0 bit for a channel it is on */
static uint8_t nano_cam_mask(const Nano *n)
{
    return n->cam == CAM_MOVING ? 0 : n->cam == CAM_HOME ? 0x06 : 0x0f & ~(1 << n->cam);
}

/* the least length byte (data + 3) of a command; 0: not a command the unit knows */
static int nano_cmd_len(uint8_t cmd)
{
    switch (cmd) {
    case 0x05: case 0x08: case 0x0a: case 0x0c: case 0x14: case 0x21: case 0x56: case 0x5b:
        return 3;
    case 0x02: case 0x03: case 0x0b: case 0x0f: case 0x50: case 0x51: case 0x55: case 0x57:
        return 4;
    case 0x04: case 0x0d: case 0x0e: case 0x11: case 0x17: case 0x22: case 0x5a:
        return 5;
    case 0x10: case 0x16:
        return 6;
    case 0x20:
        return 7;
    case 0x1f:
        return 8;
    case 0x06:
        return 10;
    case 0x5c:
        return 0x13;
    }
    return 0;
}

static void nano_command(Nano *n, uint8_t to, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t d[40] = { 0 }, status = 0, addr = nano_wire(n);
    char text[64];
    int count = 0, i, ch, want = nano_cmd_len(cmd);

    if (!want || (n->single && (cmd == 0x02 || cmd == 0x03 || cmd == 0x05 || cmd == 0x5a))) {
        return;                         /* not in its table: nothing is said */
    }
    if (len + 3 < want) {
        nano_say(n, addr, 1, cmd, NULL, 0, 0);
        return;
    }
    ch = len ? nano_channel(data[0]) : -1;
    switch (cmd) {
    case 0x02:
        for (i = 0; i < 4; i++) {
            if (data[0] >> i & 1) {
                count += sprintf(text + count, "%c:%s;", 'A' + i, n->ch[i].present ? "unknown" : "none");
            }
        }
        nano_say(n, addr, 0, cmd, text, count, 0);
        return;
    case 0x03:
        memset(d, 0xff, 4);
        count = 4;
        break;
    case 0x04:
        if (data[1] == 1) {
            if (n->mode == MODE_PRELOADING) {
                d[0] = 1;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            nano_set_mode(n, MODE_IDLE);
            if (n->job.kind == JOB_FEED0 || (n->single && n->job.kind == JOB_MOVE && !n->job.reply)) {
                n->stop = true;         /* (the firmware lets the feed run to its end first: left out) */
            }
            nano_job(n, JOB_CAM, -1, nano_parking(n), cmd, 0, 0, 0);
        } else if (data[1] == 0) {
            if ((n->mode != MODE_IDLE && n->mode != MODE_PRINTING) || ch < 0) {
                d[0] = n->mode;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            n->mode = MODE_PRINTING;
            n->cur = ch;
            if (n->pro) {
                /* board 300: the cam to the channel itself, its buffer fed full; it stays there and refills */
                NanoJob j = { .kind = JOB_CAM, .ch = -1, .cam = ch, .reply = cmd, .wait = NANO_FILL_MS * MS };

                n->ch[ch].full = n->ch[ch].present;
                n->ch[ch].sign = 1;
                if (n->job.kind == JOB_NONE) {
                    nano_job_begin(n, &j);
                } else if (n->nnext < NANO_JOBS) {
                    n->next[n->nnext++] = j;
                }
            } else {
                nano_job(n, JOB_CAM, -1, nano_next_place(n, ch), cmd, 0, 0, 0);   /* on to the next channel's place: this one runs free */
            }
        } else if (data[1] == 4 && ch >= 0) {
            nano_set_error(n, 3);
        }
        return;
    case 0x05:
        for (i = 0; i < 4; i++) {
            d[i] = nano_buffer(&n->ch[i]);      /* the buffers: "middle", but see nano_refill() */
        }
        count = 4;
        break;
    case 0x06:
        if (n->mode != MODE_IDLE) {
            d[0] = n->mode;
            status = 3;
            count = 1;
        }
        break;
    case 0x08:
        for (i = 0; i < 4; i++) {
            d[0] |= n->ch[i].present << i;
            d[1 + i] = nano_buffer(&n->ch[i]);
        }
        count = 5;
        break;
    case 0x0a:
        if (n->fresh && n->put_in && !n->put_in_at) {
            n->put_in_at = n->now + NANO_PUT_IN_MS * MS;
        }
        if (n->err == 0 || n->mode == MODE_IDLE) {
            for (i = 0; i < 4; i++) {
                d[i] = n->ch[i].event;
                status |= d[i];
            }
            if (status) {
                for (i = 0; i < 4; i++) {
                    n->ch[i].event = 0;
                }
                nano_say(n, addr, 0x30, cmd, d, 4, 0);
                return;
            }
        }
        d[3] = n->mode;
        for (i = 0; i < 4; i++) {
            put_float(d + 13 + 4 * i, n->ch[i].odo);
        }
        d[29] = nano_cam_mask(n);
        nano_say(n, addr, n->err, cmd, d, 30, 0);
        return;
    case 0x0b:
        if (to == 0xff && data[0] == 0) {
            n->reset_at = n->now;
        }
        return;
    case 0x0c:
        d[0] = n->mode;
        count = 1;
        break;
    case 0x0d:
        n->enable = data[1] ? n->enable | (data[0] & 15) : n->enable & ~data[0];
        break;
    case 0x0e:
        if (data[1] == 0) {
            for (i = 0; i < 4; i++) {
                if (data[0] >> i & 1) {
                    n->ch[i].odo = 0;
                }
            }
        } else if (data[1] != 2) {
            for (i = 0; i < 4; i++) {
                put_float(d + 4 * i, n->ch[i].odo);
            }
            count = 16;
        }
        break;
    case 0x0f:
        n->enable = data[0] ? 0 : 0x0f;
        break;
    case 0x10:
        if (ch < 0) {
            return;
        }
        switch (data[1]) {
        case 0:
            if (n->mode != MODE_IDLE) {
                d[0] = n->mode;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            {
                double most = n->preload + 300;

                most = most < 800 ? 800 : most > 3000 ? 3000 : most;
                n->cur = ch;
                n->mode = MODE_FEEDING;
                nano_job(n, JOB_FEED0, ch, ch, 0, 1, 220, most);
            }
            break;
        case 1:
            put_float(d, n->ch[ch].odo);
            status = n->err;
            nano_say(n, addr, status, cmd, d, 4, 0);
            return;
        case 2:
            n->stop = true;
            break;
        case 3:
        case 5:
            if (n->mode == MODE_PRELOADING || nano_busy(n)) {
                d[0] = n->mode;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            nano_job(n, JOB_MOVE, ch, ch, cmd, 1, data[1] == 3 ? 220 : 16, data[2]);
            return;
        case 4:
            if (n->mode == MODE_PRELOADING) {
                d[0] = 1;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            if (!nano_busy(n)) {
                nano_job(n, JOB_CAM, -1, nano_next_place(n, ch), cmd, 0, 0, 0);
            }
            nano_set_mode(n, MODE_IDLE);
            return;
        default:
            return;
        }
        break;
    case 0x11:
    case 0x1f:
        if (ch < 0) {
            return;
        }
        if (data[1] == 0) {
            if (n->mode != MODE_IDLE && !(cmd == 0x1f && n->mode == MODE_FEEDING)) {
                d[0] = n->mode;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            n->cur = ch;
            n->mode = MODE_FEEDING;
            nano_job(n, JOB_CAM, -1, ch, cmd, 0, 0, 0);
            return;
        }
        if (data[1] == 2) {
            if (n->mode == MODE_PRELOADING) {
                d[0] = 1;
                nano_say(n, addr, 3, cmd, d, 1, 0);
                return;
            }
            if (!nano_busy(n)) {
                nano_job(n, JOB_CAM, -1, nano_next_place(n, ch), cmd, 0, 0, 0);
            }
            nano_set_mode(n, MODE_IDLE);
            return;
        }
        if (cmd == 0x11 && data[1] == 3) {
            n->stop = true;
            break;
        }
        if (n->mode == MODE_PRELOADING || n->mode == MODE_PRINTING || nano_busy(n)) {
            d[0] = n->mode;
            nano_say(n, addr, 3, cmd, d, 1, 0);
            return;
        }
        if (cmd == 0x11) {
            /* stage 1: back 90 mm, answered at once; a stage of 4 and more is itself the distance, answered at the end */
            nano_job(n, JOB_MOVE, ch, ch, data[1] == 1 ? 0 : cmd, -1, 220, data[1] == 1 ? 90 : data[1]);
            if (data[1] != 1) {
                return;
            }
        } else {
            int speed = data[2] >= 1 && data[2] <= 220 ? data[2] : 220, mm = data[3] << 8 | data[4];

            n->mode = MODE_FEEDING;
            nano_job(n, JOB_MOVE, ch, ch, data[1] == 3 ? 0 : cmd, -1, speed, mm > 3000 ? 3000 : mm);
            if (data[1] != 3) {
                return;
            }
        }
        break;
    case 0x14:
        memcpy(d, n->version + 18, 3);  /* the program's three digits: "326" */
        if (n->sn[0]) {
            count = 3 + strlen(n->sn);
            memcpy(d + 3, n->sn, count - 3);
        } else {
            memset(d + 3, 0xff, 19);    /* a unit without a serial number written into it */
            count = 22;
        }
        break;
    case 0x16:
    case 0x17:
        if (cmd == 0x17) {
            for (i = 0; i < 4; i++) {
                if (data[0] >> i & 1) {
                    n->ch[i].sign = data[1] ? -1 : 1;
                }
            }
        }
        break;
    case 0x20:
        n->preload = data[0] << 8 | data[1];
        n->back = data[2] << 8 | data[3];
        break;
    case 0x21:
        d[0] = n->preload >> 8;
        d[1] = n->preload;
        d[2] = n->back >> 8;
        d[3] = n->back;
        count = 4;
        break;
    case 0x22:
        if (data[0] > 1) {
            return;
        }
        if (data[0] == 1) {
            n->order = data[1] & 1;
        }
        d[0] = n->order;
        count = 1;
        break;
    case 0x50:
    case 0x51:
        break;
    case 0x55:
        d[0] = data[0] + 1;
        count = 1;
        break;
    case 0x56:
        n->reset_at = n->now + 100 * MS;
        break;
    case 0x57:
        if (!((data[0] >= 1 && data[0] <= 4) || data[0] == 0xff)) {
            return;
        }
        break;
    case 0x5a:
    case 0x5c:
        status = 1;
        break;
    case 0x5b:
        memcpy(d, n->uid, 4);
        for (i = 0; i < 4; i++) {
            d[4 + i] = n->uid[4 + i] & n->uid[8 + i];
        }
        count = 8;
        break;
    }
    nano_say(n, addr, status, cmd, d, count, 0);
}

static void nano_program(Nano *n, bool crc_ok, uint8_t to, uint8_t cmd, const uint8_t *data, int len)
{
    uint8_t reply[14] = { n->pro ? 12 : 8, 0 };     /* a feed unit - board 300's program says kind 12, "CFS-Nano-Pro" to Klipper; its program runs */
    uint8_t wire = nano_wire(n);

    if (to != wire && (to != 0xeb || n->single) && to != NANO_CLASS && to != 0xff) {
        return;
    }
    if (!crc_ok) {
        if (to == wire) {
            nano_say(n, wire, 2, cmd, NULL, 0, 0);
        }
        return;
    }
    memcpy(reply + 2, n->uid, 12);
    switch (cmd) {
    case 0xa1:
        if (n->single) {
            nano_say(n, wire, 0, cmd, reply, 14, 0);
        } else if (len < 2) {
            nano_say(n, wire, 1, cmd, NULL, 0, 0);
        } else if (data[0] <= n->addr && n->addr <= data[1]) {
            n->random = n->random * 1103515245u + 12345u;
            nano_say(n, n->addr, 0, cmd, reply, 14, (n->random >> 16) % 1000 * MS);
        }
        return;
    case 0xa0:
        if (len < 13) {
            nano_say(n, wire, 1, cmd, NULL, 0, 0);
        } else if (!memcmp(data + 1, n->uid, 12)) {
            if (n->single) {
                /* the address is fixed; it says "who is there" three times, 20 ms apart */
                nano_say(n, wire, 0, 0xa1, reply, 14, 0);
                nano_say(n, wire, 0, 0xa1, reply, 14, 20 * MS);
                nano_say(n, wire, 0, 0xa1, reply, 14, 40 * MS);
                return;
            }
            if (data[0] >= 0x38 && data[0] <= 0x3f) {
                n->addr = data[0];
            }
            nano_say(n, nano_wire(n), 0, cmd, reply, 14, 0);
        }
        return;
    case 0xa2:
    case 0xa3:
        if (to == wire && !(n->single && cmd == 0xa3)) {
            nano_say(n, wire, 0, cmd, reply, 14, 0);
        }
        return;
    }
    nano_command(n, to, cmd, data, len);
}

int nano_frame(Nano *n, int64_t now, const uint8_t *f, int len, CfsReply out[CFS_REPLIES_MAX])
{
    bool crc_ok;

    n->out = out;
    n->nout = 0;
    if (!n->there || len < 6 || len != 3 + f[2]) {
        n->out = NULL;
        return 0;
    }
    nano_advance(n, now);
    crc_ok = nano_crc8(f + 2, len - 3) == f[len - 1];
    if (!n->off) {
        if (n->loader) {
            if (crc_ok) {
                nano_loader(n, f[1], f[4], f + 5, len - 6);
            }
        } else {
            nano_program(n, crc_ok, f[1], f[4], f + 5, len - 6);
        }
    }
    n->out = NULL;
    return n->nout;
}

/* ---- the person at the unit ---- */

bool nano_control(Nano *n, int64_t now, const char *word)
{
    char letter, value[32];
    NanoChannel *c;
    int i;

    if (!n->there) {
        return false;
    }
    if (sscanf(word, "nano=%31s", value) == 1) {
        if (!strcmp(value, "off")) {
            n->off = true;
            n->cog = 0;
            n->job.kind = JOB_NONE;
            n->nnext = 0;
        } else if (!strcmp(value, "on")) {
            if (n->off) {               /* power again: its boot loader */
                n->off = false;
                n->reset_at = now;
            }
        } else {
            return false;
        }
        return true;
    }
    if (sscanf(word, "nano_%c=%31s", &letter, value) != 2) {
        return false;
    }
    letter &= ~0x20;
    if (letter < 'A' || letter > 'D') {
        return false;
    }
    i = letter - 'A';
    c = &n->ch[i];
    n->now = now > n->now ? now : n->now;
    if (!strcmp(value, "out")) {
        c->tip = 0;                     /* pulled out of the unit by hand, all of it */
        c->full = false;
        c->tail = -1;
        c->jam = c->clog = false;
        if (c->present) {
            nano_removed(n, i);
        }
    } else if (!strcmp(value, "in")) {
        if (!c->present) {
            c->tip = 0;                 /* (what an earlier filament left in the tube is forgotten) */
            c->tail = -1;
            c->jam = c->clog = false;
            nano_inserted(n, i);
        }
    } else if (!strcmp(value, "empty")) {
        if (c->present) {
            nano_removed(n, i);         /* the spool's end has passed the inlet; what is ahead of it stays */
            if (c->tip > 0) {
                c->tail = 0;
            }
        }
    } else if (!strcmp(value, "jam")) {
        c->jam = true;
    } else if (!strcmp(value, "clog")) {
        c->clog = true;
    } else if (!strcmp(value, "ok")) {
        c->jam = c->clog = false;
    } else {
        return false;
    }
    return true;
}

#define PUT(...) do { if (k < max - 1) { k += snprintf(out + k, max - k, __VA_ARGS__); } if (k > max - 1) { k = max - 1; } } while (0)

bool nano_save(const Nano *n, char *out, int max)
{
    int k = 0, i;

    out[0] = 0;
    if (!n->there || (n->fresh && n->put_in)) {
        return true;                    /* (a unit that never ran is not yet one that has) */
    }
    if (n->cog || n->job.kind != JOB_NONE || n->nnext) {
        return false;
    }
    for (i = 0; i < 4; i++) {
        if (n->ch[i].tip >= 0 && n->ch[i].tail >= 0) {
            PUT("at %c %.0f %.0f\n", 'A' + i, n->ch[i].tip, n->ch[i].tail);    /* what is left of one that ran out */
        } else if (n->ch[i].tip >= 0) {
            PUT("at %c %.0f\n", 'A' + i, n->ch[i].tip);
        }
    }
    return true;
}

void nano_status(const Nano *n, char *out, int max)
{
    static const char *const modes[] = { "idle", "pre-loading", "printing", "feeding", "error", "test" };
    int k = 0, i;

    PUT("{\"connected\": %s, \"heads\": %d, \"state\": \"%s\", \"mode\": \"%s\", \"error\": %d, \"current\": %d, \"cam\": %d, \"in_head\": %d, "
        "\"gripped\": %s, \"loaded\": %d, \"path\": %g, \"slots\": [",
        n->off ? "false" : "true", n->single ? 1 : 4, n->off ? "off" : n->loader ? "boot loader" : "running", modes[n->mode % 6], n->err, n->cur, n->cam,
        n->in_head, n->gripped ? "true" : "false", nano_loaded(n), n->path);
    for (i = 0; i < 4; i++) {
        const NanoChannel *c = &n->ch[i];

        PUT("%s{\"spool\": %s, \"tip\": %.1f, \"wheel\": %.1f, \"loaded\": %s, \"jam\": %s, \"clog\": %s, \"tail\": %.1f, \"buffer\": %d}",
            i ? ", " : "", c->present ? "true" : "false", c->tip < 0 ? 0.0 : c->tip, c->odo, nano_at_switch(n, c) ? "true" : "false",
            c->jam ? "true" : "false", c->clog ? "true" : "false", c->tail, nano_buffer(c));
    }
    PUT("]}");
}
#undef PUT
