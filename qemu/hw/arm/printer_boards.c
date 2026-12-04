/*
 * Creality printers as their microcontrollers see them: a chip that runs Klipper's firmware,
 * and a simulated printer on its pins - motors that move axes, end switches, stepper
 * drivers' serial lines, heaters and thermistors, probes, strain gauges, fans,
 * accelerometers.
 *
 * usage: qemu-system-arm -M printer-boards,desc=<file>[,chip=<number>,world=<file>] -kernel <the chip's firmware>
 *                        -icount shift=3,sleep=on,align=on -serial <its line to the SoC> [-serial <motion>]
 *
 * desc: the printer - which chips, and what is on which pin.  tools/printer-desc.py makes it
 * from the printer's own printer.cfg; run-machine.sh does all of this.
 * chip: which of the printer's chips this emulator is (0 unless given).  Each chip gets an
 * emulator of its own: several in one take turns, and a chip kept waiting for its turn
 * misses the 25 us bits of its stepper drivers' serial lines.
 * world: a file through which the emulators of one printer share where its axes are, how
 * warm it is and what a pin of one chip does to a pin of another.
 * The firmware files are in the printer's image, /usr/share/klipper/fw/.  They are the
 * application only; gd32_load_app() starts it the way Creality's boot loader does.
 *
 * The second -serial gets what the printer does, for a program that draws it
 * (tools/printer-view.py): 250 times a second while something moves, else once a second, a
 * line "<ms> <x> <y> <z> <e> <hotend> <bed>" - millimetres as counted from the step pulses,
 * degrees Celsius.
 *
 * Heights: z is the nozzle's height over the bed; below zero the nozzle presses on the bed
 * and the strain gauges read the force.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef PRINTER_BOARDS_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#else
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "system/cpu-timers.h"
#include "hw/misc/scribbler_darwin.h"
#include "qapi/visitor.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qjson.h"
#include <zlib.h>
#include "qemu/sockets.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/input.h"
#include "gd32f303.h"
#include "gd32h737.h"
#include "n32g4xx.h"
#include "rp2040.h"
#include "creality_cfs.h"
#include <math.h>
#endif
#include "../misc/scribbler_sound.h"

/*
 * ---- what needs nothing of the emulator: geometry and tables, with a test of their own ----
 * cc -DPRINTER_BOARDS_TEST -o t printer_boards.c -lm && ./t
 * The test moves these as a controller chip's firmware would under Klipper - step pulses to
 * four Z motors, looks at the probe's and the pad's switches, readings of the thermistors -
 * through a homing, a quad gantry levelling by Klipper's own arithmetic, Sovol's Z-offset
 * calibration, and a heating with the fan's speed signal.
 */

/*
 * A gantry that hangs on four Z motors, one at each corner (the Sovol SV08; Klipper's
 * [quad_gantry_level]).  The corners in Klipper's order: 0 at the first of gantry_corners,
 * 1 the same X at the far Y, 2 the far corner, 3 the far X at the near Y.  Each motor lifts
 * its corner; the gantry between them is taken to twist freely, so a point of it is as high
 * as the four corners say bilinearly - which is also what Klipper's levelling reckons with.
 */
#define NZMOTOR         4

static double gantry_height(const double x[NZMOTOR], const double y[NZMOTOR], const double h[NZMOTOR], double at_x, double at_y)
{
    double u = x[2] != x[0] ? (at_x - x[0]) / (x[2] - x[0]) : 0, v = y[1] != y[0] ? (at_y - y[0]) / (y[1] - y[0]) : 0;

    return h[0] * (1 - u) * (1 - v) + h[1] * (1 - u) * v + h[2] * u * v + h[3] * u * (1 - v);
}

/*
 * A thermistor by three points (degrees C, ohms), as Klipper's [thermistor] takes them:
 * the Steinhart-Hart coefficients through them, and the resistance at a temperature.
 */
static void thermistor_coefficients(const double t[3], const double r[3], double c[3])
{
    double it[3], l[3], l3[3];
    int i;

    for (i = 0; i < 3; i++) {
        it[i] = 1 / (t[i] + 273.15);
        l[i] = log(r[i]);
        l3[i] = l[i] * l[i] * l[i];
    }
    c[2] = ((it[0] - it[1]) - (it[0] - it[2]) * (l[0] - l[1]) / (l[0] - l[2])) /
           ((l3[0] - l3[1]) - (l3[0] - l3[2]) * (l[0] - l[1]) / (l[0] - l[2]));
    if (c[2] <= 0) {
        /*
         * No such curve goes through the three points.  Klipper then takes the curve of one
         * constant ("beta") through the first and the last ("Using thermistor beta ..." in its
         * log), and so must what it reads: the Sovol SV08's table for its bed is one of these.
         */
        c[2] = 0;
        c[1] = (it[0] - it[2]) / (l[0] - l[2]);
        c[0] = it[0] - c[1] * l[0];
        return;
    }
    c[1] = ((it[0] - it[1]) - c[2] * (l3[0] - l3[1])) / (l[0] - l[1]);
    c[0] = it[0] - c[1] * l[0] - c[2] * l3[0];
}

static double thermistor_ohms(const double c[3], double temp)
{
    double y, x;

    if (c[2] == 0) {
        return exp((1 / (temp + 273.15) - c[0]) / c[1]);
    }
    y = (c[0] - 1 / (temp + 273.15)) / (2 * c[2]);
    x = sqrt(pow(c[1] / (3 * c[2]), 3) + y * y);
    return exp(cbrt(x - y) - cbrt(x + y));
}

/* what a 12-bit converter reads of it against a pull-up to the reference */
static unsigned thermistor_reading(const double c[3], double pullup, double temp)
{
    double res = thermistor_ohms(c, temp);

    return (unsigned)(4095 * res / (pullup + res) + 0.5);
}

/* a switch the nozzle is pressed on (Sovol's "probe_pressure"): closed with the nozzle on it or lower, near its place */
static bool pad_closed(double pad_x, double pad_y, double reach, double top, double x, double y, double nozzle)
{
    return fabs(x - pad_x) <= reach && fabs(y - pad_y) <= reach && nozzle <= top;
}

/*
 * A filament selector on the tool head (the SPARKX i8's, [filament_selector_opt]): a disc
 * turned by a DC motor through a ring of npos places, each with its own pattern of three
 * light barriers, and all three dark between the places.  The tool head's firmware runs the
 * motor (two pins, forward with the first high) until it has seen the next place's pattern
 * for 10 ms, place after place, and brakes at the one it wants (selector_tick() below).
 * Forward turns the disc so that place k + 1 follows place k.
 *   selector_place: the place shown with the disc at "angle" (degrees), or -1 between places
 *   selector_turn:  the angle after "seconds" with the motor's two pins at a and b
 */
#define SEL_DEG_PER_S   180.0       /* half a second from place to place (four places) */
#define SEL_WINDOW_DEG  10.0        /* a place's pattern is seen this far either side of it */

static int selector_place(double angle, int npos)
{
    double step = 360.0 / npos, k = floor(angle / step + 0.5), off = angle - k * step;

    return fabs(off) <= SEL_WINDOW_DEG ? (int)k % npos : -1;
}

static int selector_dir(int a, int b)
{
    return a > 0 && b <= 0 ? 1 : b > 0 && a <= 0 ? -1 : 0;     /* both high: braked; both low (or let go): off */
}

static double selector_turn(double angle, int a, int b, double seconds)
{
    angle = fmod(angle + selector_dir(a, b) * SEL_DEG_PER_S * seconds, 360);
    return angle < 0 ? angle + 360 : angle;
}

/* how many timer ticks (each a quarter of a two-pulse fan's half period) between changes of a speed signal with ppr pulses a turn */
static int tach_ticks(double ppr)
{
    return ppr > 0 && ppr < 2 ? (int)(2 / ppr + 0.5) : 1;
}

/*
 * The X motor's "stalled" line with the carriage at x (cutter_update): held up against the
 * filament cutter's lever at "at" - coming down to it when the lever is at the low end
 * ("below"), coming up to it otherwise - and against the frame at "end" on the other side
 * (1e9: no such place on this line).
 */
static bool cutter_held(double at, bool below, double end, double x)
{
    return below ? x <= at || x >= end : x >= at || (end < 1e8 && x <= end);
}

/*
 * ---- the K1 Series CFS Upgrade Kit's tool head (kit_update()) ----
 * The kit's extruder has a cutter lever that the head strikes along +Y against a pin on the
 * frame at the back left, a switch that closes only near the end of the lever's travel, and a
 * filament sensor; along the same back edge are the purge chute and a wiper strip.  The head
 * goes into all of them along Y: each is a region of the back edge - an opening from x[0] to
 * x[1], beyond y_from - and what is wrong is said as it happens: a region entered from the side
 * (the head beyond its front edge but beside the opening, then moved along X into it), left
 * sideways the same way, or (min_z) entered or stood in with the nozzle less than min_z over
 * the bed (the K1's bed hangs below the head: the chute jams under it).  Regions with "side"
 * false (the wiper strip) are only counted.  The lever: touched from `touch` in Y, its switch
 * closed from `home` on (a cut), pushed beyond `end` it would break.  All of it is data from the
 * launcher (host/core/src/hardware_mods.json): the numbers there say what is measured and what
 * is chosen.
 */
#define NREGION         4
#define KIT_Z_SLACK     0.5         /* mm: min_z is a chosen safe height, not an edge (Kalico's Z and the machine's differ by the probe's offset) */

typedef struct KitRegion {
    char name[16];
    double x[2], y_from;
    double min_z;                   /* 0: the bed's height does not matter */
    bool side;                      /* entering or leaving along X beyond y_from is a collision */
} KitRegion;

/* 0: in front of the region; 1: beyond its front edge, beside its opening; 2: in it */
static int kit_where(const KitRegion *r, double x, double y)
{
    return y < r->y_from ? 0 : x >= r->x[0] && x <= r->x[1] ? 2 : 1;
}

/* the head went from `was` to `now` (kit_where) with the nozzle z over the bed: what went wrong, or NULL */
static const char *kit_wrong(const KitRegion *r, int was, int now, double z, bool *low_told)
{
    if (now != 2) {
        *low_told = false;
    }
    if (r->side && was == 1 && now == 2) {
        return "entered from the side (not straight along Y)";
    }
    if (r->side && was == 2 && now == 1) {
        return "left sideways (not straight along Y)";
    }
    if (now == 2 && r->min_z > 0 && z < r->min_z - KIT_Z_SLACK && !*low_told) {
        *low_told = true;
        return "with the bed too high (nozzle less than min_z over it): it jams under the bed";
    }
    return NULL;
}

/*
 * ---- Klipper's deadlines, as a chip sees them on its line (kw_*) ----
 * Klipper on the board must answer some of what a chip says within a time the chip keeps:
 * while homing or probing on a switch that another chip reads, each chip's "trsync" expires
 * unless the board renews it (trsync_set_timeout) before its clock - 25 ms after the chip's
 * last report - and the homing fails ("Communication timeout during homing x").  The chips'
 * emulators each keep to the host's time, but the board's Linux runs as fast as the host
 * lets it, and sometimes answers 30-40 ms late (the SPARKX i8 on the i7's board, the CR-10
 * SE, the SV08).  So each chip's emulator reads the Klipper messages on its own line - their
 * formats from the dictionary the chip's firmware sends when asked ("identify") - and keeps
 * the deadlines it has been given against its own clock.  The closer the nearest one, the
 * slower time passes for the whole printer (kw_want_pct()): by the span the board was given
 * over what is left of it, at most SCRIBBLER_LAG_SLOW times - which leaves the board about four
 * spans of the host's time (100 ms for Klipper's 25) where it had one.  Klipper's own clock
 * slows with the chips', so for it nothing has changed; it only gets more of the host's time
 * before the deadline comes.  The highest factor asked for is held for two seconds of the
 * host's time, then let go as lag lets go (2 % a millisecond): a homing is several passes,
 * and a board late in one is late in the next - on the SPARKX i8 a guard that let go at
 * once, and another at half the span, still lost half the homings; slowing throughout was
 * what had worked.
 *   Steps are kept as well (kw_step_ahead(): how far ahead of the chip's clock the queued
 * steps reach), for the state line; they do not slow time: at the end of every move that
 * reach runs down to nothing with nobody late, and the K1's "Move queue overflow" came with
 * the reach at 1.5 s and the board busy - which the board's emulator sees (cpu-timers.c).
 */
#define KW_IDS          1024            /* message ids -512 to 511 (Klipper gives some responses negative ones) */
#define KW_ID(id)       ((id) + KW_IDS / 2)
#define KW_OIDS         64
#define KW_ARGS         10
#define KW_BLOCK_MAX    64

enum { KW_NONE, KW_IDENTIFY_RESPONSE, KW_CLOCK, KW_TRSYNC_STATE, KW_RESET_STEP_CLOCK, KW_QUEUE_STEP,
       KW_TRSYNC_START, KW_TRSYNC_SET_TIMEOUT, KW_TRSYNC_TRIGGER, KW_CONFIG, KW_SHUTDOWN };
enum { KW_OID, KW_A, KW_B, KW_C };      /* where in a message the arguments that matter are */

typedef struct KwFormat {
    uint8_t kind, nargs;                /* KW_... (KW_NONE: known, of no interest) and how many arguments; nargs 0xff: unknown id */
    char type[KW_ARGS];                 /* 'v' a number, 's' bytes with their count before them */
    int8_t at[4];                       /* KW_OID ...: which argument */
} KwFormat;

typedef struct KWatch {
    KwFormat fmt[2][KW_IDS];            /* [0] to the chip (commands), [1] from it (responses) */
    bool known;                         /* the dictionary is in */
    double freq;                        /* the chip's clock, Hz (CLOCK_FREQ) */
    uint8_t buf[2][2 * KW_BLOCK_MAX];
    int len[2];
    /* the chip's clock: clk0 at the machine's time ns0 (its answers to get_clock), rate per ns */
    bool have_clk;
    int64_t ns0, rate_ns;
    uint32_t clk0, rate_clk;
    double rate;
    uint32_t step_last[KW_OIDS];        /* each stepper's last step queued */
    uint32_t step_end;                  /* ... and the latest of them */
    bool step_any;
    bool trs_on[KW_OIDS];               /* a trsync with a deadline */
    uint32_t trs_timeout[KW_OIDS], trs_report[KW_OIDS];
    /* the dictionary as it comes, zlib-compressed: identify_response's pieces */
    uint8_t *zdict;
    uint32_t zlen, zcap;
    bool zdone;                         /* whole: for the emulator to unpack (kw_dictionary()) */
    unsigned blocks;                    /* whole blocks seen, both ways */
    /* the chip's queue of moves, as its steppers' messages fill it: see kw_moves() */
    uint32_t *mv[KW_OIDS];              /* each stepper's moves not yet begun: the clock each begins at (a ring of KW_MOVES) */
    uint16_t mv_head[KW_OIDS], mv_len[KW_OIDS];
    int mv_count, mv_room;              /* how many of them in all; how many moves the chip said it has room for */
    int mv_peak;                        /* the most since it was last asked (the trace) */
    int64_t mv_early;                   /* the last move to arrive while the queue was full: how long before a place was free, ns */
    FILE *trace;                        /* SCRIBBLER_KW_TRACE: what arrives while the queue is nearly full */
    int64_t lag_us;                     /* how far the emulator is behind the host's time (told by the emulator), for the trace */
} KWatch;

static int kw_vlq(const uint8_t *p, int n, int *i, int64_t *v)
{
    uint8_t c;
    int64_t x;

    if (*i >= n) {
        return 0;
    }
    c = p[(*i)++];
    x = c & 0x7f;
    if ((c & 0x60) == 0x60) {
        x |= -0x20;
    }
    while (c & 0x80) {
        if (*i >= n) {
            return 0;
        }
        c = p[(*i)++];
        x = x * 128 + (c & 0x7f);
    }
    *v = x;
    return 1;
}

static uint16_t kw_crc16(const uint8_t *p, int n)
{
    uint16_t crc = 0xffff;
    int i;

    for (i = 0; i < n; i++) {
        uint8_t b = p[i] ^ (crc & 0xff);

        b ^= b << 4;
        crc = ((uint16_t)b << 8 | crc >> 8) ^ (b >> 4) ^ ((uint16_t)b << 3);
    }
    return crc;
}

/* a message's format, "name arg=%c arg=%u ...", under its id; to_chip: a command */
static void kw_format(KWatch *k, bool to_chip, int id, const char *f)
{
    static const struct { const char *name; uint8_t kind; const char *args[4]; } want[] = {
        { "identify_response", KW_IDENTIFY_RESPONSE, { NULL, "offset" } },
        { "clock", KW_CLOCK, { NULL, "clock" } },
        { "trsync_state", KW_TRSYNC_STATE, { "oid", "can_trigger", "clock" } },
        { "reset_step_clock", KW_RESET_STEP_CLOCK, { "oid", "clock" } },
        { "queue_step", KW_QUEUE_STEP, { "oid", "interval", "count", "add" } },
        { "trsync_start", KW_TRSYNC_START, { "oid", "report_clock" } },
        { "trsync_set_timeout", KW_TRSYNC_SET_TIMEOUT, { "oid", "clock" } },
        { "trsync_trigger", KW_TRSYNC_TRIGGER, { "oid" } },
        { "config", KW_CONFIG, { NULL, "move_count" } },
        { "shutdown", KW_SHUTDOWN, { NULL, "clock" } },
    };
    KwFormat *m;
    const char *p = f, *sp;
    size_t nl = strcspn(f, " ");
    int j, n = 0;

    if (KW_ID(id) < 0 || KW_ID(id) >= KW_IDS) {
        return;
    }
    m = &k->fmt[!to_chip][KW_ID(id)];
    memset(m, 0, sizeof(*m));
    memset(m->at, -1, sizeof(m->at));
    for (j = 0; j < (int)(sizeof(want) / sizeof(want[0])); j++) {
        if (strlen(want[j].name) == nl && !strncmp(f, want[j].name, nl)) {
            m->kind = want[j].kind;
        }
    }
    if (!strchr(f, '=')) {
        /* an "output" message, printf's way: its arguments are what its % say */
        for (sp = strchr(f, '%'); sp && n < KW_ARGS; sp = strchr(sp + 1, '%')) {
            if (sp[1] == '%') {
                sp++;
                continue;
            }
            m->type[n++] = sp[strspn(sp + 1, ".*hlu0123456789") + 1] == 's' ? 's' : 'v';
        }
        m->nargs = n;
        return;
    }
    while ((sp = strchr(p, ' ')) && n < KW_ARGS) {
        const char *eq, *arg = sp + 1;
        size_t al;

        p = arg;
        eq = strchr(arg, '=');
        if (!eq || (strchr(arg, ' ') && strchr(arg, ' ') < eq)) {
            continue;
        }
        al = eq - arg;
        m->type[n] = strstr(eq, "s") && (!strchr(eq, ' ') || strstr(eq, "s") < strchr(eq, ' ')) ? 's' : 'v';
        for (j = 0; j < (int)(sizeof(want) / sizeof(want[0])); j++) {
            int a;

            if (want[j].kind != m->kind) {
                continue;
            }
            for (a = 0; a < 4; a++) {
                if (want[j].args[a] && strlen(want[j].args[a]) == al && !strncmp(arg, want[j].args[a], al)) {
                    m->at[a] = n;
                }
            }
        }
        n++;
    }
    m->nargs = n;
}

/* forget all: a chip that starts again, a board that asks for the dictionary from its start */
static void kw_reset(KWatch *k)
{
    uint8_t *z = k->zdict;
    uint32_t zc = k->zcap;
    FILE *trace = k->trace;
    int d, i;

    for (i = 0; i < KW_OIDS; i++) {
        free(k->mv[i]);
    }
    memset(k, 0, sizeof(*k));
    k->zdict = z;
    k->zcap = zc;
    k->trace = trace;
    for (d = 0; d < 2; d++) {
        for (i = 0; i < KW_IDS; i++) {
            k->fmt[d][i].nargs = 0xff;
        }
    }
    kw_format(k, false, 0, "identify_response offset=%u data=%.*s");
    kw_format(k, true, 1, "identify offset=%u count=%c");
}

/* the chip's clock at the machine's time ns */
static uint32_t kw_clock(const KWatch *k, int64_t ns)
{
    return k->clk0 + (uint32_t)(int64_t)llround((double)(ns - k->ns0) * k->rate);
}

/*
 * The chip's queue of moves.  Every queue_step takes one place of the chip's move queue
 * (move_count in its "config" answer) and gives it back when the stepper begins that move -
 * at the last step of the move before, which is the clock the message was reckoned from.
 * Klipper keeps the same account (steppersync.c) and sends a message no sooner than its idea
 * of the chip's clock says a place is free: there is no spare place, only the time the
 * message takes.  So a move that arrives while the chip's clock is still before that moment
 * finds no place - "Move queue overflow".  Kept here: each stepper's moves not yet begun, by
 * the chip's clock at the machine's time.  (The few places digital and PWM outputs take are
 * not counted.)  Returns how many moves wait; *free_in: when the queue holds mv_room or more,
 * how long until the next place is free, ns.
 */
#define KW_MOVES        4096

static int kw_moves(KWatch *k, int64_t ns, int64_t *free_in)
{
    uint32_t now = kw_clock(k, ns);
    int32_t next = INT32_MAX;
    int i;

    for (i = 0; i < KW_OIDS; i++) {
        while (k->mv_len[i] && (int32_t)(k->mv[i][k->mv_head[i]] - now) <= 0) {
            k->mv_head[i] = (k->mv_head[i] + 1) % KW_MOVES;
            k->mv_len[i]--;
            k->mv_count--;
        }
        if (k->mv_len[i]) {
            next = MIN(next, (int32_t)(k->mv[i][k->mv_head[i]] - now));
        }
    }
    if (free_in) {
        *free_in = k->mv_room && k->mv_count >= k->mv_room && k->rate > 0 ? (int64_t)(next / k->rate) : 0;
    }
    return k->mv_count;
}

static void kw_message(KWatch *k, int dir, int kind, const int64_t *v, const int8_t *at, const uint8_t *data, int dlen, int64_t ns)
{
    int oid = at[KW_OID] >= 0 ? (int)v[at[KW_OID]] : 0;
    uint32_t a = at[KW_A] >= 0 ? (uint32_t)v[at[KW_A]] : 0;

    if (oid < 0 || oid >= KW_OIDS) {
        return;
    }
    switch (kind) {
    case KW_IDENTIFY_RESPONSE:
        if (a == 0) {
            k->zlen = 0;
            k->zdone = false;
        }
        if (a == k->zlen && !k->zdone && dlen >= 0) {
            if (k->zlen + dlen > k->zcap) {
                k->zcap = MAX(k->zcap * 2, k->zlen + dlen + 4096);
                k->zdict = realloc(k->zdict, k->zcap);
            }
            memcpy(k->zdict + k->zlen, data, dlen);
            k->zlen += dlen;
            k->zdone = dlen < 40;           /* the board asks for 40 at a time: a shorter piece is the last */
        }
        break;
    case KW_CLOCK:
        if (k->have_clk && ns - k->rate_ns > 200 * 1000 * 1000) {
            k->rate = (double)(uint32_t)(a - k->rate_clk) / (ns - k->rate_ns);
            k->rate_ns = ns;
            k->rate_clk = a;
        } else if (!k->have_clk) {
            k->rate = k->freq / 1e9;
            k->rate_ns = ns;
            k->rate_clk = a;
        }
        k->have_clk = true;
        k->ns0 = ns;
        k->clk0 = a;
        break;
    case KW_TRSYNC_STATE:
        if (at[KW_B] >= 0) {
            k->trs_report[oid] = (uint32_t)v[at[KW_B]];
        }
        if (!a) {
            k->trs_on[oid] = false;         /* it has triggered or expired: no deadline any more */
        }
        break;
    case KW_RESET_STEP_CLOCK:
        k->step_last[oid] = a;
        break;
    case KW_CONFIG:
        k->mv_room = a;
        break;
    case KW_SHUTDOWN:
        if (k->trace) {
            fprintf(k->trace, "%.6f shutdown: %d moves waiting of %d, the emulator %.3f ms behind\n", ns / 1e9, kw_moves(k, ns, NULL), k->mv_room, k->lag_us / 1e3);
            fflush(k->trace);
        }
        break;
    case KW_QUEUE_STEP:
        if (k->have_clk && k->rate > 0) {
            int64_t free_in = 0;
            int n = kw_moves(k, ns, &free_in);

            if (free_in > 0) {
                k->mv_early = free_in;
            }
            if (k->trace && k->mv_room && n >= k->mv_room - k->mv_room / 16) {
                fprintf(k->trace, "%.6f move oid=%d waiting=%d of %d free_in=%.3f ms behind=%.3f ms\n", ns / 1e9, oid, n, k->mv_room,
                        free_in / 1e6, k->lag_us / 1e3);
            }
            if (!k->mv[oid]) {
                k->mv[oid] = calloc(KW_MOVES, sizeof(uint32_t));
            }
        }
        if (at[KW_B] >= 0 && at[KW_C] >= 0) {
            int64_t count = v[at[KW_B]], add = v[at[KW_C]];
            uint32_t begins = k->step_last[oid], now = kw_clock(k, ns);

            k->step_last[oid] += (uint32_t)(count * (int64_t)a + add * count * (count - 1) / 2);
            /*
             * It waits from now until the stepper begins it.  (The first move after a rest is
             * reckoned from the last step before the rest: begun at once - and that clock, more
             * than half the counter's range ago, would read as one far ahead.)
             */
            if (k->have_clk && k->rate > 0 && (int32_t)(begins - now) > 0 && (int32_t)(begins - now) <= (int32_t)(k->step_last[oid] - now) &&
                k->mv_len[oid] < KW_MOVES) {
                k->mv[oid][(k->mv_head[oid] + k->mv_len[oid]++) % KW_MOVES] = begins;
                k->mv_count++;
                k->mv_peak = MAX(k->mv_peak, k->mv_count);
            }
            if (!k->step_any || (int32_t)(k->step_last[oid] - k->step_end) > 0) {
                k->step_end = k->step_last[oid];
            }
            k->step_any = true;
        }
        break;
    case KW_TRSYNC_START:
        k->trs_on[oid] = false;             /* a deadline comes with the next message */
        k->trs_report[oid] = a;
        break;
    case KW_TRSYNC_SET_TIMEOUT:
        k->trs_on[oid] = true;
        k->trs_timeout[oid] = a;
        break;
    case KW_TRSYNC_TRIGGER:
        k->trs_on[oid] = false;
        break;
    }
}

/* bytes on the chip's line at the machine's time ns: dir 0 to the chip, 1 from it */
static void kw_bytes(KWatch *k, int dir, const uint8_t *p, int n, int64_t ns)
{
    uint8_t *b = k->buf[dir];

    while (n > 0) {
        int take = MIN(n, (int)sizeof(k->buf[dir]) - k->len[dir]), at = 0;

        memcpy(b + k->len[dir], p, take);
        k->len[dir] += take;
        p += take;
        n -= take;
        for (;;) {
            int len, i;
            int64_t id;

            while (at < k->len[dir] && (b[at] < 5 || b[at] > KW_BLOCK_MAX)) {
                at++;
            }
            if (k->len[dir] - at < 5 || k->len[dir] - at < b[at]) {
                break;
            }
            len = b[at];
            if (b[at + len - 1] != 0x7e || kw_crc16(b + at, len - 3) != (b[at + len - 3] << 8 | b[at + len - 2])) {
                at++;
                continue;
            }
            k->blocks++;
            for (i = at + 2; i < at + len - 3 && kw_vlq(b, at + len - 3, &i, &id);) {
                const KwFormat *f = KW_ID(id) >= 0 && KW_ID(id) < KW_IDS ? &k->fmt[dir][KW_ID(id)] : NULL;
                int64_t v[KW_ARGS] = { 0 };
                const uint8_t *data = NULL;
                int a, dlen = -1;

                if (!f || f->nargs == 0xff) {
                    break;                  /* not in the dictionary (yet): the rest of the block cannot be read */
                }
                for (a = 0; a < f->nargs; a++) {
                    if (f->type[a] == 's') {
                        if (i >= at + len - 3) {
                            break;
                        }
                        dlen = b[i++];
                        data = b + i;
                        i += dlen;
                        if (i > at + len - 3) {
                            break;
                        }
                    } else if (!kw_vlq(b, at + len - 3, &i, &v[a])) {
                        break;
                    }
                }
                if (a < f->nargs) {
                    break;
                }
                if (f->kind) {
                    kw_message(k, dir, f->kind, v, f->at, data, dlen, ns);
                }
            }
            at += len;
        }
        memmove(b, b + at, k->len[dir] - at);
        k->len[dir] -= at;
        if (k->len[dir] == (int)sizeof(k->buf[dir])) {
            k->len[dir] = 0;                /* nothing readable in all of it */
        }
    }
}

/* the nearest trsync deadline from the machine's time ns, ns of the chip's time; INT64_MAX: none.  span: what the board gave */
static int64_t kw_trsync_left(KWatch *k, int64_t ns, int64_t *span)
{
    int64_t best = INT64_MAX;
    uint32_t now;
    int i;

    if (!k->have_clk || k->rate <= 0) {
        return best;
    }
    now = kw_clock(k, ns);
    for (i = 0; i < KW_OIDS; i++) {
        if (k->trs_on[i]) {
            int64_t left = (int64_t)((int32_t)(k->trs_timeout[i] - now) / k->rate);

            if (left < 0) {
                k->trs_on[i] = false;       /* passed: it expired, or ended in a way not seen here */
            } else if (left < best) {
                best = left;
                *span = (int64_t)((int32_t)(k->trs_timeout[i] - k->trs_report[i]) / k->rate);
            }
        }
    }
    return best;
}

/* how far ahead of the chip's clock the queued steps reach, ns; 0: none ahead */
static int64_t kw_step_ahead(const KWatch *k, int64_t ns)
{
    int32_t d;

    if (!k->have_clk || !k->step_any || k->rate <= 0) {
        return 0;
    }
    d = (int32_t)(k->step_end - kw_clock(k, ns));
    return d > 0 ? (int64_t)(d / k->rate) : 0;
}

/* the factor a deadline asks for, per cent: the span the board was given over what is left of it */
static int kw_want_pct(int64_t left, int64_t span, int max_pct)
{
    int64_t guard = span;

    if (left == INT64_MAX || span <= 0 || left >= guard) {
        return 100;
    }
    return left * max_pct <= guard * 100 ? max_pct : (int)(guard * 100 / left);
}

/*
 * Strain gauges under a bed (the K1 family: four, one at each corner): a stiff plate on
 * supports at the corners of a rectangle, each carrying by the lever rule - its share of a
 * load at (px, py) is the product of how near the load is to it along X and along Y.  The
 * shares of the four add up to 1.  One gauge alone carries all.
 */
static double gauge_share(int n, const double *gx, const double *gy, int me, double px, double py)
{
    double far_x = gx[me], far_y = gy[me];
    int i;

    for (i = 0; i < n; i++) {
        if (gx[i] != gx[me]) {
            far_x = gx[i];
        }
        if (gy[i] != gy[me]) {
            far_y = gy[i];
        }
    }
    return (far_x == gx[me] ? 1 : MAX(0, MIN(1, (far_x - px) / (far_x - gx[me])))) *
           (far_y == gy[me] ? 1 : MAX(0, MIN(1, (far_y - py) / (far_y - gy[me]))));
}

/*
 * An HX711's data line (and a CS1237's, read as one: the K1 family's CFS-C line reads its four
 * that way, 25 clocks and no configuration register): low when a conversion is ready; at each
 * rising clock edge the next bit, top bit first; after the 24th the line goes high, and stays
 * high until the next conversion - a 25th to 27th pulse only chooses the next one's input.
 * Pulses while no conversion waits change nothing.  hx711_rise() is the line's level after a
 * rising edge (-1: unchanged); `converting` is set when the read is over - the caller then
 * starts the next conversion - and hx711_ready() is that conversion done.
 */
typedef struct HX711Line {
    uint32_t value;                 /* the conversion being clocked out, 24 bits */
    int bit;                        /* rising edges of this read so far */
    bool converting;                /* no conversion waits: the line is high */
} HX711Line;

static int hx711_rise(HX711Line *h)
{
    if (h->converting) {
        return -1;
    }
    h->bit++;
    if (h->bit <= 24) {
        return h->value >> (24 - h->bit) & 1;
    }
    h->converting = true;
    return 1;
}

static int hx711_ready(HX711Line *h, int32_t value)
{
    h->value = (uint32_t)value & 0xffffff;
    h->bit = 0;
    h->converting = false;
    return 0;
}

/*
 * A stepper driver's serial line as its receiver takes it (Trinamic's one-wire UART; the
 * driver model is the emulator's, below).  The line is the chip's edges, in its CPU cycles.
 * A datagram begins with a fall; its first byte's low half, the sync nibble 0101 after the
 * start bit, gives the bit time - the four bits from that fall to the fall after bit 2, as
 * the driver measures it and as Klipper's tmcuart.c reckons it does (tmcuart_send_sync_event:
 * the rest of a request goes at that very rate).  Each byte is then looked at in the middle
 * of its bits from the fall of its own start bit, and the datagram is as long as its register
 * byte says (4 bytes to read, 8 to write).  So nothing hangs on how long the line rests
 * before or after a datagram: that is the time the printer's computer takes to send the
 * next request, which an emulated chip sees shorter the more its time is slowed.
 * Edges that do not begin a datagram are dropped one by one: Creality's firmware sets its pin
 * to an output before it sets it high (gd32f30x_gpio.c gpio_out_reset()), so at the end of
 * every read the line falls for about half a microsecond - a real driver's receiver finds the
 * line high again in the middle of that "start bit".
 */
#define TMC_MAX_EDGES   128
typedef struct TmcLine {
    uint64_t at[TMC_MAX_EDGES];     /* the line's changes, in the chip's CPU cycles */
    uint8_t level[TMC_MAX_EDGES];
    int n;
    uint64_t bt;                    /* the bit time of the last datagram taken; 0 before one */
} TmcLine;

static int tmc_level_at(const TmcLine *l, uint64_t t)
{
    int i, v = 1;                   /* high before the first change */

    for (i = 0; i < l->n && l->at[i] <= t; i++) {
        v = l->level[i];
    }
    return v;
}

static void tmc_drop(TmcLine *l, int k)
{
    memmove(l->at, l->at + k, (l->n - k) * sizeof(l->at[0]));
    memmove(l->level, l->level + k, (l->n - k) * sizeof(l->level[0]));
    l->n -= k;
}

/* a change of the line at `t` (the rest level, high, before any datagram is not one) */
static void tmc_edge(TmcLine *l, uint64_t t, int level)
{
    if (!l->n && level) {
        return;
    }
    if (l->n == TMC_MAX_EDGES) {
        tmc_drop(l, 1);
    }
    l->at[l->n] = t;
    l->level[l->n++] = level;
}

/*
 * The next whole datagram on the line by `now`: its length (4 or 8, its bytes in msg, the
 * end of its last stop bit in *end) and the edges it took gone; 0 if none is whole yet.  Bit
 * times outside min_bt..max_bt are no datagram's.
 */
static int tmc_take(TmcLine *l, uint64_t now, uint64_t min_bt, uint64_t max_bt, uint8_t msg[8], uint64_t *end)
{
    for (;;) {
        uint64_t t0, bt, s, after;
        int k, b, j, len = 8;
        bool ok;

        while (l->n && l->level[0] != 0) {
            tmc_drop(l, 1);
        }
        if (!l->n) {
            return 0;
        }
        t0 = l->at[0];
        if (l->n < 5) {
            if (now < t0 + 5 * max_bt) {
                return 0;               /* the sync nibble may still come */
            }
            tmc_drop(l, 1);
            continue;
        }
        bt = (l->at[4] - t0 + 2) / 4;
        ok = bt >= min_bt && bt <= max_bt;
        for (k = 1; k <= 4 && ok; k++) {
            uint64_t want = t0 + k * bt;

            ok = l->level[k] == (k & 1) && l->at[k] + bt / 2 >= want && l->at[k] <= want + bt / 2;
        }
        if (!ok) {
            tmc_drop(l, 1);
            continue;
        }
        s = t0;
        for (b = 0; b < len && ok; b++) {
            uint8_t v = 0;

            if (b) {
                /* the next start bit: the first fall after the middle of the stop bit before */
                after = s + 19 * bt / 2;
                for (k = 0; k < l->n && (l->at[k] <= after || l->level[k]); k++) {
                }
                if (k == l->n) {
                    if (now < after + 12 * bt) {
                        return 0;       /* still to come */
                    }
                    ok = false;
                    break;
                }
                s = l->at[k];
            }
            if (now < s + 19 * bt / 2) {
                return 0;               /* not all of this byte yet */
            }
            if (tmc_level_at(l, s + bt / 2) != 0 || tmc_level_at(l, s + 19 * bt / 2) != 1) {
                ok = false;             /* no start bit, or no stop bit */
                break;
            }
            for (j = 0; j < 8; j++) {
                v |= tmc_level_at(l, s + (2 * j + 3) * bt / 2) << j;
            }
            msg[b] = v;
            if (b == 2) {
                len = v & 0x80 ? 8 : 4;
            }
        }
        if (!ok) {
            tmc_drop(l, 1);
            continue;
        }
        for (k = 0; k < l->n && l->at[k] <= s + 19 * bt / 2; k++) {
        }
        tmc_drop(l, k);
        *end = s + 10 * bt;
        l->bt = bt;
        return len;
    }
}

/*
 * ---- fast heating: the printer's settings fast_heat and heat_scale ----
 *
 * A heater is a lump that goes toward room + watts * k_per_watt while it is on and toward the
 * room while it is off, with the time constant k_per_watt * joule_per_k.  Fast heating lets
 * that time pass 'boost' times faster while Klipper holds the heater at full power - heating
 * from cold - and at the real rate again as soon as Klipper backs the duty off near its
 * target: the end of the approach and the holding are as on the real printer, so its PID,
 * tuned for the real heater, does there what it does on the printer.  Cooling is real.  A
 * boosted heater still never gets hotter than its full power would hold it at.
 * 'scale' speeds the whole curve, heating and cooling at every duty: a faster heater than the
 * one the PID was tuned for (with both, full power heats at the larger of the two).
 *
 * Full power: the pin on without a break for longer than a heater's PWM cycle can be (Klipper's
 * soft PWM leaves the pin on at 100 %; pwm_cycle_time is at most the sensor's report time, as a
 * rule 0.3 s), or - a heater with max_power below 1 (the K3's bed: 0.5) - cycling, at least 30 % on, at the
 * highest duty it has had yet.  Once a heat-up's full power has ended, its boost is
 * spent: Klipper's watermark control and its PID_CALIBRATE also go from full power to off and
 * back, near the target, and that must be at the real rate (PID_CALIBRATE's first heat-up is
 * boosted; Klipper's calculation does not use its first peaks).
 *
 * The boost comes back: from the start when the heater has cooled a third of the way to the room
 * (HEAT_REARM_DOWN) from the hottest it has been since, short of full power - switched off, set
 * lower (the K1's G28 takes the nozzle from 240 to 140 C for its probing and back), not just
 * cooling from a boosted heat-up's overshoot (PID_CALIBRATE from cold: 18 C).  And within the
 * heat-up - no steeper than HEAT_RESUME_RATE, as it may be near the target now - when full
 * power comes back within HEAT_RESUME_NS hardly cooler (HEAT_RESUME_DROP), or the heater climbs
 * at full power HEAT_REARM_UP above that hottest (a higher target).  A PID cuts a boosted
 * heat-up early, far below its target: its derivative term sees the steep climb (a bed's,
 * with a large pid_Kd, at once); then it goes back to full power, and the heat-up is boosted
 * in steps (within 3 s in the test below).  Watermark and PID_CALIBRATE cool by some degrees
 * (2 * max_delta, 5 C) before full power comes back, Creality's watermark (the K1 family's
 * bed: a band of 0.3 C) from the first heat-up's overshoot, which takes longer; a PID holding
 * its target, upset by a fan, goes to full power long after.
 * The constants are from the stand-alone test below: the K1's and the SV08's PIDs reach their
 * target 4 to 6 times sooner and overshoot by no more than 1 C more than real.
 */
#define HEAT_FULL_NS    350000000LL
#define HEAT_REARM_UP   10.0
#define HEAT_REARM_DOWN (1 / 3.0)
#define HEAT_RESUME_NS  (4 * 1000000000LL)
#define HEAT_RESUME_DROP 1.0
#define HEAT_RESUME_RATE 8.0            /* C/s */

typedef struct HeatRun {
    double boost, scale;        /* how much faster: at full power, and the whole curve; 1: real */
    int64_t rise_at, fall_at;   /* the pin's last rise and fall, virtual ns; -1: not yet */
    int64_t cycle;              /* the last PWM cycle's length (rise to rise), ns; 0: none */
    bool on;                    /* the pin, as last told */
    bool full;                  /* at full power */
    double run_max;             /* the highest duty of a cycle yet; 1: on without a break (kept: a PID coming
                                   down to a lower target cycles below it, and is not at full power) */
    bool spent;                 /* this heat-up's boost is over ... */
    double spent_at;            /* ... since it was this hot */
    int64_t spent_since;        /* ... since then */
    bool resumed;               /* the boost is back within one heat-up (not from cooled down) */
    bool boosting;              /* the last stretch of time was boosted */
} HeatRun;

static void heat_run_init(HeatRun *r, double boost, double scale)
{
    *r = (HeatRun){ .boost = boost >= 1 ? boost : 1, .scale = scale >= 1 ? scale : 1, .rise_at = -1, .fall_at = -1 };
}

static void heat_full(HeatRun *r, bool full, int64_t t, double temp)
{
    if (r->full && !full && !r->spent) {
        r->spent = true;
        r->spent_at = temp;
        r->spent_since = t;
    } else if (!r->full && full && r->spent && t - r->spent_since <= HEAT_RESUME_NS && temp > r->spent_at - HEAT_RESUME_DROP) {
        r->spent = false;
        r->resumed = true;              /* full power again soon, hardly cooler: a PID's derivative cut it (see above) */
    }
    r->full = full;
}

static void heat_rearm(HeatRun *r, double temp, double room)
{
    bool full = r->full;        /* (a cycling heater's off parts too) */

    if (!r->spent) {
        return;
    }
    if (temp <= room + (r->spent_at - room) * (1 - HEAT_REARM_DOWN)) {
        r->spent = r->resumed = false;          /* a heat-up anew */
    } else if (full && temp >= r->spent_at + HEAT_REARM_UP) {
        r->spent = false;
        r->resumed = true;
    } else if (!full) {
        r->spent_at = MAX(r->spent_at, temp);   /* held, or coasting on: as hot as it has been since, short of full power */
    }
}

/*
 * The temperature at 'to' of a heater that was 'temp' at 'from', the pin as last told all the
 * while; 'settle' is where it would end up so (the room when it is off or does not heat), 'tau'
 * its time constant in seconds.
 */
static double heat_advance(HeatRun *r, double temp, double room, double settle, double tau, int64_t from, int64_t to)
{
    for (;;) {
        /* the moment it comes to full power (on long enough), or stops being there (off long enough) */
        int64_t turn = r->on && !r->full && r->rise_at >= 0 ? r->rise_at + HEAT_FULL_NS :
                       !r->on && r->full && r->fall_at >= 0 ? r->fall_at + HEAT_FULL_NS : INT64_MAX;
        int64_t until = MIN(turn, to);

        if (until > from) {
            double rate = r->scale;

            r->boosting = r->on && r->full && !r->spent && r->boost > r->scale;
            if (r->boosting) {
                rate = r->boost;
                if (r->resumed && settle > temp) {
                    /* not the first stretch: no steeper than HEAT_RESUME_RATE, it may be near the target */
                    rate = MAX(r->scale, MIN(rate, HEAT_RESUME_RATE * tau / (settle - temp)));
                }
            }
            temp = settle + (temp - settle) * exp(-(until - from) / 1e9 * rate / tau);
            from = until;
        }
        heat_rearm(r, temp, room);
        if (turn > to) {
            return temp;
        }
        if (r->on) {
            r->run_max = 1;
            heat_full(r, true, until, temp);
        } else {
            r->cycle = 0;
            heat_full(r, false, until, temp);
        }
    }
}

/* the pin goes on or off at 't', the heater 'temp' then (heat_advance'd to 't' first) */
static void heat_edge(HeatRun *r, bool on, int64_t t, double temp)
{
    if (on == r->on) {
        return;
    }
    if (on) {
        if (r->rise_at >= 0 && r->fall_at > r->rise_at && t - r->rise_at <= HEAT_FULL_NS) {
            /* a PWM cycle: judged only when as long as the one before (Klipper starts one anew where it changes the duty) */
            int64_t cycle = t - r->rise_at;

            if (r->cycle && llabs(cycle - r->cycle) * 10 <= r->cycle) {
                double duty = (double)(r->fall_at - r->rise_at) / cycle;

                r->run_max = MAX(r->run_max, duty);
                heat_full(r, duty >= 0.3 && duty >= r->run_max - 0.02, t, temp);
            }
            r->cycle = cycle;
        } else {
            r->cycle = 0;
        }
        r->rise_at = t;
    } else {
        if (r->rise_at >= 0 && t - r->rise_at >= HEAT_FULL_NS) {
            heat_full(r, false, t, temp);       /* on without a break: that ends here */
        }
        r->fall_at = t;
    }
    r->on = on;
}

#ifdef PRINTER_BOARDS_TEST

static int checks, failed;
#define CHECK(ok, ...) do { checks++; if (!(ok)) { failed++; printf("FAILED "); } else { printf("ok     "); } printf(__VA_ARGS__); printf("\n"); } while (0)

/* the SV08 as its configuration describes it */
static const double CX[4] = { -60, -60, 410, 410 }, CY[4] = { -10, 420, 420, -10 };
static const double STEPS = 200 * 16 * (80.0 / 12) / 40;       /* 533.33 a millimetre */
static const double PROBE_OFF[2] = { -17, 10 }, PROBE_Z = 2.0, PAD[2] = { 289, 361 };
static int64_t zsteps[4];       /* each Z motor's place, in microsteps: what the chip's step pulses add up to */
static double head[2];          /* the nozzle's X and Y */

static double height(double x, double y)
{
    double h[4];
    int i;

    for (i = 0; i < 4; i++) {
        h[i] = zsteps[i] / STEPS;
    }
    return gantry_height(CX, CY, h, x, y);
}

static bool probe_pin(void)     /* the inductive probe's switch: beside the nozzle */
{
    return height(head[0] + PROBE_OFF[0], head[1] + PROBE_OFF[1]) <= PROBE_Z;
}

static bool pad_pin(void)
{
    return pad_closed(PAD[0], PAD[1], 5, 0, head[0], head[1], height(head[0], head[1]));
}

static void step_all(int dir, int n)        /* Klipper moving Z: the same pulses to all four */
{
    int i;

    for (i = 0; i < 4; i++) {
        zsteps[i] += (int64_t)dir * n;
    }
}

/* a probing move as Klipper's: down a step at a time until the switch closes; how far it went (mm), then back up */
static double probe_down(bool (*closed)(void), double from)
{
    int n = 0;

    while (!closed() && n < 200000) {
        step_all(-1, 1);
        n++;
    }
    step_all(1, n);
    return from - n / STEPS;
}

static void linefit(const double a[2], const double b[2], double out[2])
{
    out[0] = (b[1] - a[1]) / (b[0] - a[0]);
    out[1] = a[1] - out[0] * a[0];
}

/* a block with one message: id (as bytes), up to four numbers (-1: none), as the line carries it */
static void kw_test_send(KWatch *k, int dir, int64_t ns, const char *id, int64_t a, int64_t b, int64_t c, int64_t d)
{
    uint8_t blk[64];
    int64_t v[4] = { a, b, c, d };
    int n = 2, i, len = strlen(id);
    uint16_t crc;

    if (id[0] == 9) {
        len = 6;                            /* the output message: its id, a number and a string of three */
    }
    memcpy(blk + n, id, len);
    n += len;
    for (i = 0; i < 4 && v[i] >= 0; i++) {
        uint32_t x = (uint32_t)v[i];
        int32_t sv = (int32_t)x;

        /* Klipper's encoding of a 32-bit number */
        if (sv >= 0xc000000 || sv < -0x4000000) {
            blk[n++] = (x >> 28 & 0x7f) | 0x80;
        }
        if (sv >= 0x180000 || sv < -0x80000) {
            blk[n++] = (x >> 21 & 0x7f) | 0x80;
        }
        if (sv >= 0x3000 || sv < -0x1000) {
            blk[n++] = (x >> 14 & 0x7f) | 0x80;
        }
        if (sv >= 0x60 || sv < -0x20) {
            blk[n++] = (x >> 7 & 0x7f) | 0x80;
        }
        blk[n++] = x & 0x7f;
    }
    blk[0] = n + 3;
    blk[1] = 0x10;
    crc = kw_crc16(blk, n);
    blk[n++] = crc >> 8;
    blk[n++] = crc & 0xff;
    blk[n++] = 0x7e;
    kw_bytes(k, dir, blk, n, ns);
}

/*
 * A TMC request as Klipper's tmcuart.c puts it on the line: each byte with its start and stop
 * bit, a change of the line only where the level changes; the first five changes (the sync
 * nibble) `late0` and `late4` cycles after their times, the rest at the rate the firmware then
 * reckons the driver measured (cfg + (late4 - late0) / 4) from the fifth.  Returns the end of
 * the last stop bit.
 */
static uint64_t tmc_put(TmcLine *l, uint64_t t, const uint8_t *msg, int len, uint64_t cfg, uint64_t late0, uint64_t late4)
{
    int bits[80], n = 0, i, b, level = 1, changes = 0;
    uint64_t bt = cfg, at = t, from = 0;

    for (i = 0; i < len; i++) {
        bits[n++] = 0;
        for (b = 0; b < 8; b++) {
            bits[n++] = msg[i] >> b & 1;
        }
        bits[n++] = 1;
    }
    for (i = 0; i < n; i++) {
        if (bits[i] != level) {
            level = bits[i];
            if (changes < 4) {
                at = t + i * cfg + (changes ? 0 : late0);
            } else if (changes == 4) {
                at = t + i * cfg + late4;
                bt = cfg + ((int64_t)late4 - (int64_t)late0) / 4;
                from = i;
            } else {
                at = t + 4 * cfg + late4 + (i - from) * bt;
            }
            tmc_edge(l, at, level);
            changes++;
        }
    }
    return t + 4 * cfg + late4 + (n - from) * bt;
}

static int tmc_take_all(TmcLine *l, uint64_t now, uint8_t got[4][8], int lens[4])
{
    uint64_t end;
    int k = 0, len;

    while (k < 4 && (len = tmc_take(l, now, 120, 30000, got[k], &end))) {
        lens[k++] = len;
    }
    return k;
}

/*
 * Fast heating under Klipper's own controls - heaters.py's ControlPID and ControlBangBang
 * (watermark), pid_calibrate.py's ControlAutoTune - driving a soft PWM pin (0.1 s cycles, a
 * duty taken 0.3 s after the reading it is from, small changes held back as set_pwm does) on
 * the simulator's model of a heater.
 */
enum { KH_PID, KH_WATERMARK, KH_AUTOTUNE, KH_CREALITY };
typedef struct KHeat {
    HeatRun r;
    double temp, room, settle_on, tau;
    int64_t at;
    int control;
    double kp, ki, kd, max_power, target;
    double prev_temp, prev_time, prev_deriv, prev_integ;
    double last_pwm, next_pwm_time;
    double pwm, pwm_next;
    int64_t pwm_from, pwm_next_at;
    bool heating;
    double peak, peak_time, peaks[64][2], cal_temp;
    int npeaks, boosts;
    bool long_temp;             /* Creality's watermark (its heaters.py ControlBangBang, the K1 family's bed) */
    double old_temp, prev_cr, coff;
    int cnt_temp;
    double hottest, reached;    /* the highest temperature; when it first came within 2 C of the target */
} KHeat;

static void kh_init(KHeat *k, int control, double watts, double k_per_watt, double joule_per_k, double boost, double scale)
{
    memset(k, 0, sizeof(*k));
    heat_run_init(&k->r, boost, scale);
    k->room = k->temp = k->prev_temp = 24;
    k->settle_on = k->room + watts * k_per_watt;
    k->tau = k_per_watt * joule_per_k;
    k->control = control;
    k->max_power = 1;
    k->pwm_next_at = INT64_MAX;
    k->reached = -1;
    k->coff = 1;
}

static void kh_set_pwm(KHeat *k, double read_time, double value)
{
    if ((read_time < k->next_pwm_time || !k->last_pwm) && fabs(value - k->last_pwm) < 0.05) {
        return;
    }
    k->next_pwm_time = read_time + 0.3 + 0.75 * 5.0;
    k->last_pwm = value;
    k->pwm_next = value;
    k->pwm_next_at = (int64_t)((read_time + 0.3) * 1e9);
}

static void kh_autotune_peaks(KHeat *k)
{
    if (k->npeaks < 64) {
        k->peaks[k->npeaks][0] = k->peak;
        k->peaks[k->npeaks++][1] = k->peak_time;
    }
    k->peak = k->heating ? 9999999. : -9999999.;
}

static void kh_control(KHeat *k, double t, double temp)
{
    if (k->control == KH_PID) {
        double dt = t - k->prev_time, deriv, integ, co, bounded;

        deriv = dt >= 1.0 ? (temp - k->prev_temp) / dt : (k->prev_deriv * (1.0 - dt) + temp - k->prev_temp) / 1.0;
        integ = MAX(0., MIN(k->max_power / (k->ki / 255), k->prev_integ + (k->target - temp) * dt));
        co = k->kp / 255 * (k->target - temp) + k->ki / 255 * integ - k->kd / 255 * deriv;
        bounded = MAX(0., MIN(k->max_power, co));
        kh_set_pwm(k, t, bounded);
        k->prev_temp = temp;
        k->prev_time = t;
        k->prev_deriv = deriv;
        if (co == bounded) {
            k->prev_integ = integ;
        }
    } else if (k->control == KH_CREALITY) {
        double a, b, tg = k->target;

        if (temp + 5.0 < tg) {
            k->long_temp = true, k->old_temp = 0, k->cnt_temp = 0;
        }
        if (temp + 0.7 > tg) {
            k->long_temp = false;
        }
        if (k->long_temp && (k->old_temp <= 0.01 || k->old_temp < temp)) {
            k->old_temp = temp, k->cnt_temp = 0;
        } else if (k->long_temp && k->old_temp > temp && ++k->cnt_temp > 10) {
            k->long_temp = false;
        }
        a = k->long_temp ? 16.1 + 1.029 * (tg - 20) : 19.1 + 1.006 * (tg - 20);
        b = k->long_temp ? 16.3 + 1.032 * (tg - 20) : 19.3 + 1.009 * (tg - 20);
        if (k->heating && temp >= b) {
            k->heating = false;
        } else if (!k->heating && temp <= a) {
            k->heating = true;
        }
        if (k->heating) {
            if (k->prev_cr > 0.1) {
                k->coff *= k->prev_cr - tg > 3 ? 0.3 : k->prev_cr - tg > 2 ? 0.5 : k->prev_cr - tg > 1.5 ? 0.65 :
                           k->prev_cr - tg > 1 ? 0.8 : k->prev_cr < tg ? 1.5 : 1;
            }
            if (temp + 1.5 < tg) {
                k->coff = 1;
            }
            k->coff = MAX(0.3, MIN(1, k->coff));
            k->prev_cr = 0;
            kh_set_pwm(k, t, k->max_power * k->coff);
        } else {
            kh_set_pwm(k, t, 0);
            k->prev_cr = MAX(k->prev_cr, temp);
        }
    } else if (k->control == KH_WATERMARK) {
        if (k->heating && temp >= k->target + 2) {
            k->heating = false;
        } else if (!k->heating && temp <= k->target - 2) {
            k->heating = true;
        }
        kh_set_pwm(k, t, k->heating ? k->max_power : 0);
    } else {
        if (k->heating && temp >= k->target) {
            k->heating = false;
            kh_autotune_peaks(k);
            k->target = k->cal_temp - 5;
        } else if (!k->heating && temp <= k->target) {
            k->heating = true;
            kh_autotune_peaks(k);
            k->target = k->cal_temp;
        }
        if (k->heating) {
            kh_set_pwm(k, t, k->max_power);
            if (temp < k->peak) {
                k->peak = temp;
                k->peak_time = t;
            }
        } else {
            kh_set_pwm(k, t, 0);
            if (temp > k->peak) {
                k->peak = temp;
                k->peak_time = t;
            }
        }
    }
}

/* Klipper's final Kp, Ki, Kd from the peaks (calc_final_pid) */
static void kh_autotune_result(KHeat *k, double pid[3])
{
    double cycles[64][2], tmp[2];
    int n = 0, i, j, pos;

    for (i = 4; i < k->npeaks; i++, n++) {
        cycles[n][0] = k->peaks[i][1] - k->peaks[i - 2][1];
        cycles[n][1] = i;
    }
    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            if (cycles[j][0] < cycles[i][0]) {
                memcpy(tmp, cycles[i], sizeof(tmp));
                memcpy(cycles[i], cycles[j], sizeof(tmp));
                memcpy(cycles[j], tmp, sizeof(tmp));
            }
        }
    }
    pos = n ? (int)cycles[n / 2][1] : 0;
    if (pos < 2) {
        pid[0] = pid[1] = pid[2] = 0;
        return;
    }
    {
        double amplitude = .5 * fabs(k->peaks[pos][0] - k->peaks[pos - 1][0]);
        double tu = k->peaks[pos][1] - k->peaks[pos - 2][1];
        double ku = 4. * k->max_power / (M_PI * amplitude);

        pid[0] = 0.6 * ku * 255;
        pid[1] = pid[0] / (0.5 * tu);
        pid[2] = pid[0] * 0.125 * tu;
    }
}

/* run it to 'until' seconds: the pin's edges to the model, a reading each 0.3 s */
static void kh_run(KHeat *k, double until)
{
    const int64_t step = 1000000, cycle = 100000000;
    int64_t end = (int64_t)(until * 1e9), t;

    for (t = k->at + step; t <= end; t += step) {
        bool on, was = k->r.boosting;

        if (t >= k->pwm_next_at) {
            k->pwm = k->pwm_next;
            k->pwm_from = k->pwm_next_at;
            k->pwm_next_at = INT64_MAX;
        }
        on = k->pwm >= 1 || (k->pwm > 0 && (t - k->pwm_from) % cycle < (int64_t)(k->pwm * cycle + 0.5));
        if (on != k->r.on || t % 300000000 == 0) {
            k->temp = heat_advance(&k->r, k->temp, k->room, k->r.on ? k->settle_on : k->room, k->tau, k->at, t);
            k->at = t;
            heat_edge(&k->r, on, t, k->temp);
            k->boosts += k->r.boosting && !was;
        }
        if (t % 300000000 == 0) {
            k->hottest = MAX(k->hottest, k->temp);
            if (k->reached < 0 && k->target > 0 && k->temp >= (k->control == KH_AUTOTUNE ? k->cal_temp : k->target) - 2) {
                k->reached = t / 1e9;
            }
            kh_control(k, t / 1e9, k->temp);
        }
    }
}

/* the buzzer's pin, as a chip's firmware drives it: what the watch tells of it */
static struct { int64_t ns; int hz, duty; } tone_said[16];
static int tone_nsaid;

static void tone_test_say(void *opaque, const char *name, int64_t wall_us, int64_t ns, int hz, int duty)
{
    if (tone_nsaid < 16) {
        tone_said[tone_nsaid].ns = ns;
        tone_said[tone_nsaid].hz = hz;
        tone_said[tone_nsaid++].duty = duty;
    }
}

/* runs the pin through edges (ns, level; ended by a time of 0 ... the test's end), calling the tick when asked for */
static void tone_test_run(ToneWatch *w, const int64_t (*edge)[2], int n, int64_t end)
{
    int64_t tick = 0;
    int i;

    for (i = 0; i <= n; i++) {
        int64_t t = i < n ? edge[i][0] : end;

        while (tick && tick <= t) {
            tick = tone_tick(w, tick);
        }
        if (i < n) {
            int64_t at = tone_edge(w, t, t / 1000, (int)edge[i][1]);

            tick = at && (!tick || at < tick) ? at : tick;
        }
    }
}

int main(void)
{
    static const double points[4][2] = { { 36, 10 }, { 36, 320 }, { 346, 320 }, { 346, 10 } };
    static const double skew[4] = { 0, 0.9, -0.6, 0.4 };
    double z[4], range = 0, zpad, zprobe, c[3], lo, hi;
    int i, round;

    /* the geometry by itself */
    {
        double h[4] = { 1, 2, 4, 3 };

        CHECK(gantry_height(CX, CY, h, -60, -10) == 1 && gantry_height(CX, CY, h, -60, 420) == 2 &&
              gantry_height(CX, CY, h, 410, 420) == 4 && gantry_height(CX, CY, h, 410, -10) == 3, "gantry: each corner is as high as its motor holds it");
        CHECK(fabs(gantry_height(CX, CY, h, 175, 205) - 2.5) < 1e-9, "gantry: the middle is the corners' mean (%g)", gantry_height(CX, CY, h, 175, 205));
    }

    /* power-on: the gantry 20 mm up and askew, as the simulator starts it */
    for (i = 0; i < 4; i++) {
        zsteps[i] = (int64_t)((20 + skew[i]) * STEPS);
    }
    /* G28 Z: Sovol homes with the probe over the bed's middle (nozzle at 191, 165) */
    head[0] = 191, head[1] = 165;
    CHECK(!probe_pin(), "homing: the probe is open 20 mm up");
    z[0] = probe_down(probe_pin, 20);
    step_all(-1, (int)((20 - z[0]) * STEPS));       /* (leave the gantry where the switch closed) */
    CHECK(probe_pin() && fabs(height(191 - 17, 165 + 10) - PROBE_Z) < 2 / STEPS, "homing: the probe closes with the gantry %g mm over the bed under it", height(174, 175));
    step_all(1, (int)(10 * STEPS));                 /* Klipper now calls this height 10 above its zero */

    /* QUAD_GANTRY_LEVEL: probe the four points, reckon as klippy/extras/quad_gantry_level.py does, move each motor */
    for (round = 0; round < 5; round++) {
        double ppx[4][2], s03[2], s12[2], a1[2], a2[2], b1[2], b2[2], s01[2], s32[2], zh[4], ave = 0;

        lo = 1e9, hi = -1e9;
        for (i = 0; i < 4; i++) {
            head[0] = points[i][0] - PROBE_OFF[0], head[1] = points[i][1] - PROBE_OFF[1];
            z[i] = probe_down(probe_pin, 10);
            lo = MIN(lo, z[i]), hi = MAX(hi, z[i]);
            ppx[i][0] = points[i][0], ppx[i][1] = z[i];
        }
        range = hi - lo;
        printf("       round %d: probed %.4f %.4f %.4f %.4f, range %.4f\n", round, z[0], z[1], z[2], z[3], range);
        if (range <= 0.05) {
            break;
        }
        linefit(ppx[0], ppx[3], s03);
        linefit(ppx[1], ppx[2], s12);
        a1[0] = points[0][1], a1[1] = s03[0] * CX[0] + s03[1];
        a2[0] = points[1][1], a2[1] = s12[0] * CX[0] + s12[1];
        linefit(a1, a2, s01);
        b1[0] = points[0][1], b1[1] = s03[0] * CX[2] + s03[1];
        b2[0] = points[1][1], b2[1] = s12[0] * CX[2] + s12[1];
        linefit(b1, b2, s32);
        zh[0] = s01[0] * CY[0] + s01[1], zh[1] = s01[0] * CY[1] + s01[1];
        zh[2] = s32[0] * CY[1] + s32[1], zh[3] = s32[0] * CY[0] + s32[1];
        for (i = 0; i < 4; i++) {
            ave += zh[i] / 4;
        }
        for (i = 0; i < 4; i++) {
            /* a corner whose probe closed late (a low figure) hangs high: Klipper lets it down by the difference */
            zsteps[i] += (int64_t)llround((zh[i] - ave) * STEPS);
        }
    }
    CHECK(round > 0 && round < 5 && range <= 0.05, "quad gantry levelling: within 0.05 mm after %d round(s) (%.4f)", round, range);
    {
        double h0 = height(CX[0], CY[0]), spread = 0;

        for (i = 1; i < 4; i++) {
            spread = MAX(spread, fabs(height(CX[i], CY[i]) - h0));
        }
        CHECK(spread < 0.02, "quad gantry levelling: the four corners within %.4f mm of each other", spread);
    }

    /* Z_OFFSET_CALIBRATION: the nozzle on the pressure switch, then the probe over the same spot */
    head[0] = PAD[0], head[1] = PAD[1];
    CHECK(!pad_pin(), "pad: open with the nozzle above it");
    zpad = probe_down(pad_pin, 10);
    head[0] = PAD[0] - PROBE_OFF[0], head[1] = PAD[1] - PROBE_OFF[1];
    zprobe = probe_down(probe_pin, 10);
    CHECK(fabs((zprobe - zpad) - PROBE_Z) < 0.02, "Z offset: the probe closes %.4f mm above where the nozzle touches (its trigger height %g)", zprobe - zpad, PROBE_Z);
    head[0] = 100, head[1] = 100;
    step_all(-1, (int)(12 * STEPS));
    CHECK(!pad_pin(), "pad: open away from its place, however low the nozzle");
    step_all(1, (int)(12 * STEPS));

    /* heating: what Klipper makes of the readings, with the same three points and pull-up */
    {
        static const double t[3] = { 25, 100, 220 }, r[3] = { 110000, 7008, 435 };
        static const double epcos_t[3] = { 25, 150, 250 }, epcos_r[3] = { 100000, 1641.9, 226.15 };
        static const double at[5] = { 25, 45, 100, 220, 250 };
        double worst = 0;

        thermistor_coefficients(t, r, c);
        for (i = 0; i < 5; i++) {
            unsigned adc = thermistor_reading(c, 11500, at[i]);
            double res = 11500.0 * adc / (4095.0 - adc), l = log(res);
            double back = 1 / (c[0] + c[1] * l + c[2] * l * l * l) - 273.15;

            worst = MAX(worst, fabs(back - at[i]));
        }
        CHECK(worst < 0.6, "thermistor table (110 k, 11.5 k pull-up): Klipper reads back within %.2f degrees from 25 to 250", worst);
        CHECK(fabs(thermistor_ohms(c, 100) - 7008) < 1, "thermistor table: 100 degrees is %.1f ohms", thermistor_ohms(c, 100));
        {
            /* the SV08's bed: no Steinhart-Hart curve through its three points; Klipper's beta is 4340.0 */
            static const double bed_t[3] = { 25, 50, 100 }, bed_r[3] = { 100000, 18085.4, 5362.6 };
            unsigned adc;
            double res;

            thermistor_coefficients(bed_t, bed_r, c);
            adc = thermistor_reading(c, 4700, 60);
            res = 4700.0 * adc / (4095.0 - adc);
            CHECK(c[2] == 0 && fabs(1 / c[1] - 4340.0) < 1 && fabs(1 / (c[0] + c[1] * log(res)) - 273.15 - 60) < 0.2,
                  "thermistor table without a curve (the SV08's bed): beta %.1f, 60 degrees read back as %.2f", 1 / c[1],
                  1 / (c[0] + c[1] * log(res)) - 273.15);
        }
        thermistor_coefficients(epcos_t, epcos_r, c);
        CHECK(thermistor_reading(c, 4700, 25) == 3911 && thermistor_reading(c, 4700, 250) == 188,
              "the built-in thermistor reads as before (%u at 25, %u at 250)", thermistor_reading(c, 4700, 25), thermistor_reading(c, 4700, 250));
    }
    /*
     * The filament selector (the SPARKX i8): its tool head's firmware as read from
     * noz0_110_G31-noz0_031_000 - shortest way round (ties forward), a 1 ms sampler, a pattern
     * held 10 ms, only the next place's, none sooner than 200 ms after the start or the last
     * place, a brake at the target, 12 s to get there - from every place to every other.
     */
    {
        int from, to, worst_ms = 0, reached = 0;
        double inside = 0;

        CHECK(selector_place(0, 4) == 0 && selector_place(90, 4) == 1 && selector_place(275, 4) == 3 && selector_place(355, 4) == 0 &&
              selector_place(45, 4) == -1 && selector_place(100.5, 4) == -1, "selector: four places 90 degrees apart, each seen 10 degrees either side");
        CHECK(fabs(selector_turn(350, 1, 0, 0.1) - 8) < 1e-9 && fabs(selector_turn(5, 0, 1, 0.1) - 347) < 1e-9 && selector_turn(5, 1, 1, 1) == 5 && selector_turn(5, -1, -1, 1) == 5,
              "selector: forward and back round the ring; braked or let go, it stands");
        for (from = 0; from < 4; from++) {
            for (to = 0; to < 4; to++) {
                double angle = from * 90.0 + (from & 1 ? 8 : -8);     /* stood where the brake left it last time */
                int cur = from, fwd = (to - from + 4) % 4, back = (from - to + 4) % 4, dir = back < fwd ? -1 : 1;
                int ms, last = -2, held = 0, since = 0, done = from == to;

                for (ms = 1; !done && ms <= 12000; ms++) {
                    int seen;

                    angle = selector_turn(angle, dir > 0, dir < 0, 0.001);
                    seen = selector_place(angle, 4);
                    held = seen == last ? held + 1 : 0;
                    last = seen;
                    if (ms - since >= 200 && held >= 10 && seen == (cur + dir + 4) % 4) {
                        cur = seen, since = ms;
                        done = cur == to;
                    }
                    worst_ms = MAX(worst_ms, ms);
                }
                reached += done && selector_place(angle, 4) == to;
                inside = MAX(inside, fabs(remainder(angle - to * 90.0, 360)));
            }
        }
        CHECK(reached == 16 && worst_ms < 3000 && inside < SEL_WINDOW_DEG,
              "selector: every place to every other, the longest in %d ms (12 s allowed), stopped within %.1f degrees of the place", worst_ms, inside);
    }
    /* the fan's speed signal: the timer ticks 4 * 4800 / 60 times a second; Klipper counts rising edges for ppr pulses a turn */
    {
        static const double ppr[2] = { 2, 1 };

        for (i = 0; i < 2; i++) {
            int ticks = 4 * 4800 / 60 * 10, level = 0, rising = 0, n, div = tach_ticks(ppr[i]);

            for (n = 1; n <= ticks; n++) {
                if (n % div == 0) {
                    level = !level;
                    rising += level;
                }
            }
            CHECK(fabs(rising / 10.0 * 60 / ppr[i] - 4800) < 10, "fan with %g pulse(s) a turn: Klipper reckons %.0f rpm", ppr[i], rising / 10.0 * 60 / ppr[i]);
        }
    }
    /*
     * The stall line as Creality's limit_pos_detect searches it (its mainboard chip steps X a
     * step at a time until the line leaves its rest level; the module adds the steps' length to
     * where it began and a correction). The Ender-3 V4's description: lever at 227.6, the frame
     * at -7.6, 80.18 steps a mm; CUT_POS_DETECT from 215, EXTRUDE_POS_DETECT from 0.
     */
    {
        const double spm = 80.18040591330494;
        double found[2];
        int dir, n;

        for (dir = 0; dir < 2; dir++) {
            double from = dir ? 215 : 0;

            for (n = 1; n < 100000 && !cutter_held(227.6, false, -7.6, from + (dir ? n : -n) / spm); n++) {
            }
            found[dir] = from + (dir ? n : -n) / spm;
        }
        CHECK(found[1] - 0.1 >= 226 && found[1] - 0.1 <= 229, "the V4's cutter: CUT_POS_DETECT finds %.3f (226..229 wanted)", found[1] - 0.1);
        CHECK(found[0] + 1.1 >= -8 && found[0] + 1.1 <= -5, "the V4's purge place: EXTRUDE_POS_DETECT finds %.3f (-8..-5 wanted)", found[0] + 1.1);
        CHECK(!cutter_held(227.6, false, -7.6, -3) && !cutter_held(227.6, false, -7.6, 110) && !cutter_held(227.6, false, -7.6, -6.5),
              "the V4's line rests where it homes (-3), prints, and purges (-6.5)");
        CHECK(!cutter_held(227.6, false, 1e9, -10) && cutter_held(227.6, false, 1e9, 228),
              "a lever at the high end without a place at the low end (as before)");
        CHECK(cutter_held(-12.9, true, 1e9, -13) && !cutter_held(-12.9, true, 1e9, 230) && cutter_held(-12.9, true, 255, 256),
              "a lever at the low end, with and without the frame at the high end (the i7, the K2)");
    }
    {
        /* the K1 CFS kit's back edge: the chute (min_z 30, side) and the wiper strip (counted only) */
        KitRegion chute = { "chute", { 142, 153 }, 221, 30, true }, wiper = { "wiper", { 153.5, 178 }, 224, 0, false };
        bool low = false;

        CHECK(kit_where(&chute, 148, 200) == 0 && kit_where(&chute, 148, 225.3) == 2 && kit_where(&chute, 165, 225.3) == 1,
              "the kit's chute: in front, in it, beside it");
        CHECK(!kit_wrong(&chute, 0, 2, 35, &low) && !kit_wrong(&chute, 2, 0, 35, &low),
              "AFC's poop with min_z / safe_loc_y: in straight along Y with the bed down, out the same way");
        CHECK(kit_wrong(&chute, 1, 2, 35, &low) && kit_wrong(&chute, 2, 1, 35, &low),
              "into or out of the chute along X beyond its front edge: a collision");
        low = false;
        CHECK(kit_wrong(&chute, 0, 2, 5, &low) && low && !kit_wrong(&chute, 2, 2, 5, &low) && !kit_wrong(&chute, 2, 0, 5, &low) && !low,
              "into the chute with the bed 5 mm under the nozzle: said once, until the head is out");
        low = false;
        CHECK(!kit_wrong(&chute, 0, 2, 29.91, &low), "the bed at min_z by Kalico's reckoning, 0.09 mm less by the machine's: nothing wrong");
        CHECK(!kit_wrong(&wiper, 1, 2, 2, &low) && !kit_wrong(&wiper, 2, 1, 2, &low),
              "the wiper strip is wiped along X: nothing wrong");
    }
    {
        /* Klipper's deadlines on a chip's line: a dictionary, a get_clock answer, a trsync and steps */
        static KWatch k;
        int64_t span = 0, left, ns;
        int pct;

        kw_reset(&k);
        {
            /* the dictionary in two pieces, as the board asks for it: 40 bytes, then the 5 left */
            uint8_t blk[64];
            int n, i, off;

            for (off = 0; off <= 40; off += 40) {
                int len = off ? 5 : 40;
                uint16_t crc;

                n = 2;
                blk[n++] = 0;                       /* identify_response */
                blk[n++] = off;
                blk[n++] = len;
                for (i = 0; i < len; i++) {
                    blk[n++] = off + i;
                }
                blk[0] = n + 3;
                blk[1] = 0x10;
                crc = kw_crc16(blk, n);
                blk[n++] = crc >> 8;
                blk[n++] = crc & 0xff;
                blk[n++] = 0x7e;
                kw_bytes(&k, 1, blk, n, 0);
            }
            CHECK(k.zdone && k.zlen == 45 && k.zdict[44] == 44, "kw: the dictionary's pieces put together (%u bytes)", k.zlen);
        }
        k.freq = 120e6;
        kw_format(&k, false, 7, "clock clock=%u");
        kw_format(&k, false, -30, "trsync_state oid=%c can_trigger=%c trigger_reason=%c clock=%u");   /* (the i8's firmware's id) */
        kw_format(&k, false, 9, "Stats %u %s");
        kw_format(&k, true, 20, "trsync_start oid=%c report_clock=%u report_ticks=%u expire_reason=%c");
        kw_format(&k, true, 21, "trsync_set_timeout oid=%c clock=%u");
        kw_format(&k, true, 22, "queue_step oid=%c interval=%u count=%hu add=%hi");
        kw_format(&k, true, 23, "reset_step_clock oid=%c clock=%u");
        kw_format(&k, true, 24, "get_clock");
        CHECK(k.fmt[0][KW_ID(22)].kind == KW_QUEUE_STEP && k.fmt[0][KW_ID(22)].nargs == 4 && k.fmt[0][KW_ID(22)].at[KW_C] == 3
              && k.fmt[1][KW_ID(9)].nargs == 2 && k.fmt[1][KW_ID(9)].type[1] == 's', "kw: formats read (queue_step's add is its fourth argument, an output's %%s a string)");
        /* the chip answers get_clock at 1 s with 120000000, then at 2 s; 120 MHz */
        kw_test_send(&k, 1, 1000000000, "\x07", 120000000u, -1, -1, -1);
        kw_test_send(&k, 1, 2000000000, "\x09\x05\x03" "abc", -1, -1, -1, -1);     /* an output message with a string */
        kw_test_send(&k, 1, 2000000000, "\x07", 240000000u, -1, -1, -1);
        CHECK(k.have_clk && fabs(k.rate - 0.12) < 1e-6 && kw_clock(&k, 2500000000) == 300000000u, "kw: the chip's clock from its answers (%.4f per ns)", k.rate);
        /* trsync started at the chip's clock 300000000, reports every 10 ms, timeout 25 ms after the report */
        kw_test_send(&k, 0, 2500000000, "\x14", 2, 300000000u, 1200000, 2);
        kw_test_send(&k, 0, 2500000000, "\x15", 2, 303000000u, -1, -1);
        ns = 2500000000 + 5000000;          /* 5 ms on: 20 left of 25 */
        left = kw_trsync_left(&k, ns, &span);
        pct = kw_want_pct(left, span, 2000);
        CHECK(left > 19900000 && left < 20100000 && span > 24900000 && span < 25100000 && pct == 125,
              "kw: 20 ms of 25 left: 25 / 20 (%.2f ms left of %.2f, %d %%)", left / 1e6, span / 1e6, pct);
        left = kw_trsync_left(&k, 2500000000 + 21000000, &span);
        pct = kw_want_pct(left, span, 2000);
        CHECK(pct > 610 && pct < 640, "kw: 4 ms left of 25: 25 / 4, %d %%", pct);
        left = kw_trsync_left(&k, 2500000000 + 24990000, &span);
        CHECK(kw_want_pct(left, span, 2000) == 2000, "kw: at the deadline: as slow as allowed");
        CHECK(kw_trsync_left(&k, 2500000000 + 26000000, &span) == INT64_MAX && !k.trs_on[2], "kw: a deadline that has passed is dropped");
        kw_test_send(&k, 1, 2600000000, "\x62", 2, 0, 0, 312000000u);   /* the chip says it is done (id -30) */
        CHECK(!k.trs_on[2], "kw: trsync_state can_trigger=0 ends it");
        /* steps: from clock 312000000, 100 steps 1200 apart (1 ms each), then 10 more with each 10 longer */
        kw_test_send(&k, 0, 2600000000, "\x17", 1, 312000000u, -1, -1);
        kw_test_send(&k, 0, 2600000000, "\x16", 1, 1200, 100, 0);
        kw_test_send(&k, 0, 2600000000, "\x16", 1, 1200, 10, 10);
        CHECK(k.step_last[1] == 312000000u + 120000 + 12000 + 450, "kw: queue_step reckoned as the chip does (last step at %u)", k.step_last[1]);
        CHECK(llabs(kw_step_ahead(&k, 2600000000) - 1103750) < 1000, "kw: the steps reach %.3f ms ahead", kw_step_ahead(&k, 2600000000) / 1e6);
        /* the chip's queue of moves: the first move begins at once, the second waits until the first's last step, 1 ms on */
        kw_format(&k, false, 10, "config is_config=%c crc=%u is_shutdown=%c move_count=%hu");
        kw_test_send(&k, 1, 2600000000, "\x0a", 1, 5, 0, 1024);
        CHECK(k.mv_room == 1024, "kw: the chip's room for moves from its config answer (%d)", k.mv_room);
        CHECK(kw_moves(&k, 2600000000, NULL) == 1, "kw: one move waits in the chip's queue (%d)", kw_moves(&k, 2600000000, NULL));
        CHECK(kw_moves(&k, 2601100000, NULL) == 0, "kw: ... and none once the stepper has begun it (%d)", kw_moves(&k, 2601100000, NULL));
    }
    {
        /*
         * Four gauges under a 220 mm bed, at its corners 15 mm in (the K1C on its CFS-C
         * line), read as its bed chip's firmware reads them (bed0_110_G21): per gauge, clock
         * low and look at the data line; low: 24 rising edges, each bit taken after the
         * falling edge, and a 25th; high: not ready, next pass.  The nozzle goes down at
         * 5 mm/s at (60, 150), touching at t = 0.5 s; the gauges convert 80 times a second.
         */
        const double gx[4] = { 15, 205, 15, 205 }, gy[4] = { 15, 15, 205, 205 }, per_mm = 450000;
        const int64_t conv = 12500000, pass = 2000000;
        HX711Line h[4] = { 0 };
        int64_t ready_at[4], t;
        int32_t first[4] = { 0 }, last[4] = { 0 };
        double sum = 0, at_mid = 0, z = 0;
        int32_t want[4] = { 0 };
        int i, reads[4] = { 0 }, busy_reads = 0, n_read, bad_end = 0, bad_value = 0;

        for (i = 0; i < 4; i++) {
            sum += gauge_share(4, gx, gy, i, 60, 150);
            at_mid += fabs(gauge_share(4, gx, gy, i, 110, 110) - 0.25);
        }
        CHECK(fabs(sum - 1) < 1e-12 && at_mid < 1e-12 && gauge_share(4, gx, gy, 0, 15, 15) == 1 && gauge_share(4, gx, gy, 3, 15, 15) == 0,
              "four gauges: the shares add up to 1 (%.6f), a quarter each in the middle, all on the corner pressed", sum);
        for (i = 0; i < 4; i++) {
            h[i].converting = true;
            ready_at[i] = conv + i * 1000000;
        }
        for (t = 0; t < 1000000000; t += pass) {
            z = 2.5 - 5 * t / 1e9;                       /* the nozzle's height over the bed */
            for (i = 0; i < 4; i++) {
                int line = 1, b;
                uint32_t v = 0;

                if (h[i].converting && t >= ready_at[i]) {
                    want[i] = 83000 + (int32_t)(z < 0 ? -z * per_mm * gauge_share(4, gx, gy, i, 60, 150) : 0);
                    line = hx711_ready(&h[i], want[i]);
                } else if (!h[i].converting) {
                    line = 0;
                }
                if (line) {
                    /* not ready: the firmware clocks nothing; a clock now would change nothing */
                    busy_reads += hx711_rise(&h[i]) == -1;
                    continue;
                }
                for (b = 0, n_read = 0; b < 25; b++) {
                    int l = hx711_rise(&h[i]);

                    line = l < 0 ? line : l;
                    if (b < 24) {
                        v = v << 1 | line;
                        n_read++;
                    }
                }
                ready_at[i] = t + conv;
                last[i] = (int32_t)(v << 8) >> 8;
                if (!reads[i]++) {
                    first[i] = last[i];
                }
                bad_end += n_read != 24 || line != 1 || !h[i].converting;
                bad_value += last[i] != want[i];
            }
        }
        for (i = 0, sum = 0; i < 4; i++) {
            sum += last[i] - 83000;
        }
        CHECK(!bad_end && !bad_value, "HX711: every read gives the conversion's value, and leaves the line high, a conversion under way");
        CHECK(first[0] == 83000 && first[3] == 83000 && reads[0] >= 70 && reads[0] <= 80 && busy_reads > 0,
              "HX711: rest reads 83000; %d reads a second, the clock ignored while converting (%d times)", reads[0], busy_reads);
        CHECK(last[2] > last[0] && last[0] > last[3] && last[2] > last[1] && fabs(sum - -z * per_mm) < 0.03 * -z * per_mm,
              "four gauges: pressed %.3f mm at (60, 150): %d %d %d %d over rest, the nearest corner most, %.0f together",
              -z, last[0] - 83000, last[1] - 83000, last[2] - 83000, last[3] - 83000, sum);
    }
    {
        /* a TMC driver's line: the K1's mainboard chip at 120 MHz, 40000 baud: 3000 cycles a bit */
        static const uint8_t rd[4] = { 0xf5, 0x03, 0x02, 0x25 };          /* read IFCNT of the driver at address 3 */
        static const uint8_t wr[8] = { 0xf5, 0x03, 0x90, 0x00, 0x08, 0x18, 0x10, 0x56 };
        TmcLine l = { 0 };
        uint8_t got[4][8];
        int lens[4], n;
        uint64_t end, e2;

        end = tmc_put(&l, 1000000, rd, 4, 3000, 0, 0);
        n = tmc_take_all(&l, end, got, lens);
        CHECK(n == 1 && lens[0] == 4 && !memcmp(got[0], rd, 4) && l.bt == 3000 && !l.n,
              "TMC line: a read request, taken when the chip lets go (bit time %d)", (int)l.bt);
        end = tmc_put(&l, 2000000, wr, 8, 3000, 0, 0);
        n = tmc_take_all(&l, end - 3000, got, lens);
        CHECK(n == 0, "TMC line: a write is not whole before the middle of its last stop bit");
        e2 = tmc_put(&l, end + 3000, rd, 4, 3000, 0, 0);       /* the read a bit time after the write */
        n = tmc_take_all(&l, e2, got, lens);
        CHECK(n == 2 && lens[0] == 8 && !memcmp(got[0], wr, 8) && lens[1] == 4 && !memcmp(got[1], rd, 4),
              "TMC line: a write and a read straight after it are two datagrams (%d)", n);
        tmc_edge(&l, 3000000, 0);                               /* the firmware's pin set to an output before it is set high */
        tmc_edge(&l, 3000055, 1);
        end = tmc_put(&l, 3000055 + 113300, rd, 4, 3000, 0, 0);
        n = tmc_take_all(&l, end, got, lens);
        CHECK(n == 1 && lens[0] == 4 && !memcmp(got[0], rd, 4),
              "TMC line: a fall of 55 cycles 0.9 ms before a read is no datagram, the read is taken");
        end = tmc_put(&l, 4000000, wr, 8, 3000, 900, 300);     /* the start bit 0.3 us late, the sync nibble's end on time */
        n = tmc_take_all(&l, end, got, lens);
        CHECK(n == 1 && lens[0] == 8 && !memcmp(got[0], wr, 8) && l.bt == 2850,
              "TMC line: a late first change: the bit time as the firmware reckons it (%d), the write taken", (int)l.bt);
        end = tmc_put(&l, 5000000, wr, 8, 3000, 0, 1400);      /* the sync nibble's end 1.4 us late: 3350 a bit after it */
        n = tmc_take_all(&l, end, got, lens);
        CHECK(n == 1 && lens[0] == 8 && !memcmp(got[0], wr, 8) && l.bt == 3350,
              "TMC line: a late fifth change: the rest at the firmware's new rate (%d), the write taken", (int)l.bt);
        tmc_edge(&l, 6000000, 0);
        tmc_edge(&l, 6000700, 1);
        tmc_edge(&l, 6009000, 0);
        tmc_edge(&l, 6012000, 1);
        n = tmc_take_all(&l, 6400000, got, lens);
        CHECK(n == 0 && !l.n, "TMC line: changes that are no datagram are dropped by the time a sync nibble would have been whole");
    }

    /* fast heating: the K1's hot end PID on the default hot end, real and boosted 20 times */
    {
        KHeat real, fast, w_real, w_fast, m_real, m_fast, c_real, c_fast;
        double pid_real[3], pid_fast[3], lo, hi;
        int i;

        kh_init(&real, KH_PID, 60, 6.3, 18, 1, 1);
        kh_init(&fast, KH_PID, 60, 6.3, 18, 20, 1);
        for (i = 0; i < 2; i++) {
            KHeat *k = i ? &fast : &real;

            k->kp = 25.013, k->ki = 2.566, k->kd = 60.966, k->target = 220;
            kh_run(k, 300);
            lo = 999, hi = 0;
            while (k->at < 600e9) {
                kh_run(k, k->at / 1e9 + 1);
                lo = MIN(lo, k->temp), hi = MAX(hi, k->temp);
            }
            printf("       hot end PID to 220 C, %s: within 2 C after %.1f s, hottest %.1f, held at %.1f..%.1f, %d boosted stretches\n",
                   i ? "fast_heat" : "real", k->reached, k->hottest, lo, hi, k->boosts);
            CHECK(lo > 218.5 && hi < 221.5, "fast heating: the PID holds the hot end at 220 (%s)", i ? "boosted" : "real");
        }
        CHECK(fast.reached > 0 && fast.reached < real.reached / 3, "fast heating: the hot end gets there more than 3 times sooner (%.1f s, %.1f s)",
              fast.reached, real.reached);
        CHECK(fast.hottest <= MAX(real.hottest, 220) + 3, "fast heating: no more than 3 C over what the real heat-up reaches (%.1f, %.1f)",
              fast.hottest, real.hottest);

        /* the K1's G28 in a print: the nozzle from 240 to 140 C for the probing, then back: boosted again */
        {
            double back[2], hottest[2];
            int boosted = 0;

            for (i = 0; i < 2; i++) {
                KHeat *k = i ? &fast : &real;
                int before;
                double was;

                kh_init(k, KH_PID, 60, 6.3, 18, i ? 20 : 1, 1);
                k->kp = 25.013, k->ki = 2.566, k->kd = 60.966, k->target = 240;
                kh_run(k, 200);
                k->target = 140;
                kh_run(k, 400);
                before = k->boosts, was = k->at / 1e9, k->target = 240, k->reached = -1, k->hottest = 0;
                kh_run(k, 600);
                back[i] = k->reached - was, hottest[i] = k->hottest, boosted = k->boosts - before;
            }
            printf("       hot end 240 -> 140 -> 240 C: back in %.1f s real (hottest %.1f), %.1f s fast_heat (hottest %.1f, %d boosted stretches)\n",
                   back[0], hottest[0], back[1], hottest[1], boosted);
            CHECK(boosted && back[1] < back[0] / 2 && hottest[1] <= hottest[0] + 1,
                  "fast heating: a nozzle set lower by 100 C and back is boosted back");
        }

        /* a bed PID with a strong derivative term (the SV08's): it cuts the boost at once, and resumes it */
        kh_init(&w_real, KH_PID, 300, 0.45, 550, 1, 1);
        kh_init(&w_fast, KH_PID, 300, 0.45, 550, 20, 1);
        for (i = 0; i < 2; i++) {
            KHeat *k = i ? &w_fast : &w_real;

            k->kp = 73.571, k->ki = 1.820, k->kd = 783.849, k->target = 100;
            kh_run(k, 900);
        }
        printf("       bed PID to 100 C: real %.1f s (hottest %.1f), fast_heat %.1f s (hottest %.1f, %d boosted stretches)\n",
               w_real.reached, w_real.hottest, w_fast.reached, w_fast.hottest, w_fast.boosts);
        CHECK(w_fast.reached > 0 && w_fast.reached < w_real.reached / 4 && w_fast.hottest <= w_real.hottest + 2,
              "fast heating: a bed PID with a strong derivative term gets there 4 times sooner, no more than 2 C hotter");

        /* the K1 family's bed: Creality's own watermark, which holds within 0.3 C */
        for (i = 0; i < 2; i++) {
            double target = i ? 100 : 60;

            kh_init(&w_real, KH_CREALITY, 300, 0.45, 550, 1, 1);
            kh_init(&w_fast, KH_CREALITY, 300, 0.45, 550, 20, 1);
            w_real.target = w_fast.target = target;
            kh_run(&w_real, 600);
            kh_run(&w_fast, 600);
            lo = 999, hi = 0;
            while (w_fast.at < 900e9) {
                kh_run(&w_fast, w_fast.at / 1e9 + 1);
                lo = MIN(lo, w_fast.temp), hi = MAX(hi, w_fast.temp);
            }
            printf("       bed, Creality's watermark, to %g C: real %.1f s (hottest %.1f), fast_heat %.1f s (hottest %.1f, %d boosted stretches, "
                   "held at %.1f..%.1f)\n", target, w_real.reached, w_real.hottest, w_fast.reached, w_fast.hottest, w_fast.boosts, lo, hi);
            CHECK(w_fast.reached > 0 && w_fast.reached < w_real.reached / 5 && w_fast.hottest <= MAX(w_real.hottest, target) + 3 &&
                  hi - lo < 1, "fast heating: Creality's watermark to %g C: 5 times sooner, no more than 3 C over, held as real", target);
        }

        /* the bed under watermark control (Klipper's): its heat-up boosted, its holding not */
        kh_init(&w_real, KH_WATERMARK, 300, 0.45, 550, 1, 1);
        kh_init(&w_fast, KH_WATERMARK, 300, 0.45, 550, 20, 1);
        w_real.target = w_fast.target = 60;
        kh_run(&w_real, 900);
        kh_run(&w_fast, 900);
        printf("       bed watermark to 60 C: real %.1f s (hottest %.1f), fast_heat %.1f s (hottest %.1f, %d boosted stretches)\n",
               w_real.reached, w_real.hottest, w_fast.reached, w_fast.hottest, w_fast.boosts);
        CHECK(w_fast.reached < w_real.reached / 5 && w_fast.boosts == 1 && w_fast.hottest < 66,
              "fast heating: a watermark bed is boosted in its heat-up only (%d), not while it holds", w_fast.boosts);

        /* max_power 0.8: full power is cycling at the highest duty */
        kh_init(&m_real, KH_PID, 60, 6.3, 18, 1, 1);
        kh_init(&m_fast, KH_PID, 60, 6.3, 18, 20, 1);
        for (i = 0; i < 2; i++) {
            KHeat *k = i ? &m_fast : &m_real;

            k->kp = 25.013, k->ki = 2.566, k->kd = 60.966, k->target = 220, k->max_power = 0.8;
            kh_run(k, 600);
        }
        printf("       hot end PID, max_power 0.8: real %.1f s, fast_heat %.1f s (hottest %.1f, %.1f)\n",
               m_real.reached, m_fast.reached, m_real.hottest, m_fast.hottest);
        CHECK(m_fast.reached > 0 && m_fast.reached < m_real.reached / 3 && m_fast.hottest <= MAX(m_real.hottest, 220) + 3,
              "fast heating: a heater with max_power 0.8 is boosted too");

        /* PID_CALIBRATE at 220: the same result with the boost as without */
        /*
         * The 0.3 s readings alone move the result by some 8 % (a real one from a room 1.4 C
         * warmer differs so): what fast heating gives must be among what real heat-ups from
         * rooms of 22 to 25 C give.
         */
        lo = 1e9, hi = 0;
        {
            double range[3][2] = { { 1e9, 0 }, { 1e9, 0 }, { 1e9, 0 } };
            bool inside = true;
            int j;

            for (i = 0; i < 5; i++) {
                KHeat *k = i < 4 ? &c_real : &c_fast;

                kh_init(k, KH_AUTOTUNE, 60, 6.3, 18, i < 4 ? 1 : 20, 1);
                k->room = k->temp = i < 4 ? 22 + i : 24;
                k->cal_temp = k->target = 220;
                while (k->npeaks < 14 && k->at < 3600e9) {
                    kh_run(k, k->at / 1e9 + 1);
                }
                kh_autotune_result(k, i < 4 ? pid_real : pid_fast);
                for (j = 0; j < 3 && i < 4; j++) {
                    range[j][0] = MIN(range[j][0], pid_real[j]), range[j][1] = MAX(range[j][1], pid_real[j]);
                }
            }
            for (j = 0; j < 3; j++) {
                inside &= pid_fast[j] >= range[j][0] * 0.98 && pid_fast[j] <= range[j][1] * 1.02;
            }
            printf("       PID_CALIBRATE 220: real Kp %.1f..%.1f Ki %.2f..%.2f Kd %.1f..%.1f (%.0f s), fast_heat Kp %.1f Ki %.2f Kd %.1f (%.0f s, %d boosted)\n",
                   range[0][0], range[0][1], range[1][0], range[1][1], range[2][0], range[2][1], c_real.at / 1e9,
                   pid_fast[0], pid_fast[1], pid_fast[2], c_fast.at / 1e9, c_fast.boosts);
            CHECK(inside && c_fast.boosts == 1, "fast heating: PID_CALIBRATE comes to the real values (only its first heat-up boosted)");
        }
    }
    /* the buzzer: an active one switched on for 10 ms (the SV08's BEEP), then a piezo driven at 2 kHz, 1 kHz, and held on */
    {
        ToneWatch w = { .name = "beeper", .own_hz = TONE_ACTIVE_HZ, .say = tone_test_say };
        static int64_t e[600][2];
        int n = 0, k;

        e[n][0] = 1; e[n++][1] = 0;
        e[n][0] = 100000000; e[n++][1] = 1;
        e[n][0] = 110000000; e[n++][1] = 0;
        tone_test_run(&w, e, n, 200000000);
        CHECK(tone_nsaid == 2 && tone_said[0].ns == 100000000 && tone_said[0].hz == TONE_ACTIVE_HZ && tone_said[0].duty == 100 &&
              tone_said[1].ns == 110000000 && tone_said[1].hz == 0 && w.changes == 1,
              "an active buzzer on for 10 ms: %d Hz from %.1f ms to %.1f ms, told %d times", tone_said[0].hz, tone_said[0].ns / 1e6, tone_said[1].ns / 1e6, tone_nsaid);

        w = (ToneWatch){ .name = "beeper", .own_hz = 0, .say = tone_test_say };
        tone_nsaid = n = 0;
        e[n][0] = 1; e[n++][1] = 0;
        for (k = 0; k < 200; k++) {             /* 100 ms of 2 kHz at 50 % from 1 s */
            e[n][0] = 1000000000 + k * 500000LL; e[n++][1] = 1;
            e[n][0] = 1000000000 + k * 500000LL + 250000; e[n++][1] = 0;
        }
        for (k = 0; k < 50; k++) {              /* at once 50 ms of 1 kHz at 25 % */
            e[n][0] = 1100000000 + k * 1000000LL; e[n++][1] = 1;
            e[n][0] = 1100000000 + k * 1000000LL + 250000; e[n++][1] = 0;
        }
        e[n][0] = 1300000000; e[n++][1] = 1;    /* held on for 20 ms: a piezo says nothing */
        e[n][0] = 1320000000; e[n++][1] = 0;
        tone_test_run(&w, e, n, 1500000000);
        CHECK(tone_nsaid == 3 && tone_said[0].ns == 1000000000 && tone_said[0].hz == 2000 && tone_said[0].duty == 50 &&
              tone_said[1].hz == 1000 && tone_said[1].duty == 25 && tone_said[1].ns >= 1100000000 && tone_said[1].ns <= 1101000000 &&
              tone_said[2].hz == 0 && tone_said[2].ns == 1149250000 && w.changes == 1,
              "a piezo at 2 kHz for 100 ms, then 1 kHz for 50 ms: %d Hz %d %% at %.2f ms, %d Hz %d %% at %.2f ms, silent at %.2f ms; told %d times",
              tone_said[0].hz, tone_said[0].duty, tone_said[0].ns / 1e6, tone_said[1].hz, tone_said[1].duty, tone_said[1].ns / 1e6,
              tone_said[2].ns / 1e6, tone_nsaid);
    }

    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}

#else   /* the emulator's part: to the end of the file */

#define TYPE_BOARDS_MACHINE MACHINE_TYPE_NAME("printer-boards")
OBJECT_DECLARE_SIMPLE_TYPE(BoardState, BOARDS_MACHINE)

#define NMCU            5           /* the Snapmaker U1 has five: the mainboard's and one in each of four tool heads */
#define NDRIVER         8           /* the Sovol SV08 has seven: X, Y, four on Z, the extruder */
#define NFAN            10          /* the hot end's, the model's, and (the Hi) a second on the model fan's drive; the Snapmaker U1: two in each of four heads, and the chamber's */
#define NFAN_FIRST       3           /* ... of which a description always names this many */
#define NGAUGE          4
#define NLED            2
#define NACCEL          2           /* the Hi: one on the tool head, one on the bed */
#define LED_MAX         64          /* lights in a strip, at most */
#define NHOTEND_MORE    3           /* hot ends besides the first (the K3 has four, one in the head and three in a rack) */
#define NI2C            2
#define NLEVEL          16
#define NPLACE          4           /* places in a nozzle changer's rack */
#define NBUTTON         3
#define NANALOG         32          /* analogue inputs that are held at a level */
#define NUNWIRED        8           /* thermistors of the configuration that nothing simulated is on */
#define P(mcu, port, n) ((mcu) << 8 | GD32_PIN(port, n))    /* a pin of one of the printer's chips */
#define NOPIN           (-1)

enum { AXIS_X, AXIS_Y, AXIS_Z, AXIS_E, NAXIS };

typedef struct Axis {
    int step_pin, dir_pin;
    bool dir_low_is_up;             /* the direction pin is low for travel towards larger coordinates */
    double steps_per_mm;            /* microsteps */
    int driver;                     /* its driver; -1: none that matters (steps on rising edges) */
    int stop_pin;                   /* end switch, NOPIN: none */
    double stop_at;                 /* pressed at and below this coordinate */
    bool stop_high;                 /* pressed, the switch's line is high (the Hi's Y); else low */
    bool stop_above;                /* the switch is at the high end of the axis: pressed at and above stop_at (the SPARKX i7's X and Y) */
    /*
     * A motor the mainboard's chip drives itself (the K3: no driver chip; "motor" in the
     * description, from the configuration's [mclib] section): a coil's resistance (ohm) and
     * inductance (H), the back-EMF for 1 rad/s of the shaft (V), full steps a turn, and what
     * the current-sense amplifier gives for 1 A (V).  motor_r 0: none.
     */
    double motor_r, motor_l, motor_km, motor_sense;
    int motor_steps;
    int motor_microsteps;           /* microsteps in one of its full steps */
    double motor_amps;              /* the current it is run with ordinarily: frame_give is for that */
} Axis;

typedef struct Heater {
    int pin;
    int adc_mcu, adc_channel;       /* where its thermistor is read */
    double watts, k_per_watt, joule_per_k;      /* power, thermal resistance to the room, heat capacity */
    double temp;
    bool on;
    bool low;                       /* it heats with its pin low (Klipper's "!heater_pin": the SPARKX i8's own board) */
    int64_t since;                  /* virtual time of 'temp' */
    /* its thermistor, where the description gives one ("thermistor_tables"): Steinhart-Hart
       coefficients and the pull-up it is read against; pullup 0: the built-in one, thermistor_adc() */
    double table[3], pullup;
    HeatRun run;                    /* fast heating (in the emulator whose pin it is) */
    bool told;                      /* ... its heat-up's boost said in the log */
} Heater;

typedef struct AccelDesc {          /* an accelerometer on four pins of a chip, or cs NOPIN */
    int cs, clk, mosi, miso;
    bool lis2dw;                    /* an LIS2DW12 (the Hi's); else an ADXL345 (the K1's) */
    bool lsm6dso;                   /* an LSM6DSO(E) (the K3's): accelerometer and gyroscope, a queue of tagged words */
    int map[3];                     /* which of the printer's axes the chip's x, y, z measure: 1..3, minus: reversed */
    /*
     * What shakes it: the printer's travel in X, in Y.  On the tool head of a printer whose
     * head goes both ways (the K1) both; where the bed is what travels in Y (the Hi), the
     * one on the tool head feels X only and the one screwed under the bed Y only.
     */
    bool feels[2];
    /* one on a hardware SPI bus of its chip (the Snapmaker U1's: "bus"; clk, mosi and miso NOPIN), and
       the tool head it sits in where each head has a dock ("head"; -1: on the carriage itself) */
    int bus, head;
} AccelDesc;

/* probes a person fitted (`scribbler attach`): probe_attached.c.inc */
#define NAPROBE         2
enum { AP_SERVO = 1, AP_SWITCH };
typedef struct AProbe {
    int kind;                       /* AP_SERVO (BLTouch, CR-Touch), AP_SWITCH (inductive, Tap) */
    char name[17], variant[12];
    int pin[2];                     /* control (servo only), signal */
    double off[2], z, spread, hyst, drift;
    bool low;                       /* a switch that pulls its line low when it triggers */
    uint32_t seed;
} AProbe;
typedef struct AProbeRun {          /* what one emulator keeps of an attached probe */
    struct BoardState *board;
    int index;
    uint64_t rise;                  /* chip cycle at which its control pin went high */
    bool high;
    char last;                      /* the servo command last acted on, 0: none */
    int64_t last_at;
    int strokes;                    /* of the self-test */
    QEMUTimer *timer, *timer2;      /* the trigger pulse's end; the self-test's next stroke */
} AProbeRun;

typedef struct BoardDesc {
    const char *desc;
    int nmcu;
    const char *mcu_name[NMCU];
    const char *behind[NMCU];           /* RS-485 boards on the chip's second serial port, as t113_rs485.c describes them; or NULL */
    GD32Family family[NMCU];
    bool stm32[NMCU];                   /* an STM32F103 on USB (the Sovol SV08's two): family GD32_F303 with stm32f103() */
    int at32[NMCU];                     /* an Artery chip (the Snapmaker U1's): AT32_F403A, AT32_F415 (at32.c); 0: not one */
    bool rp2040[NMCU];                  /* a Raspberry Pi RP2040 (the BTT Eddy's; rp2040.c), on USB; pins gpio0-29 */
    /*
     * The FlashForge Creator 5's chips: "family": "n32g455" / "n32g430" (n32g4xx.c), and its
     * mainboard's "gd32h737" with "board": "creator5" (gd32h737.c: USART0, its motors' routes).
     * Their firmware is a .hex, which says where it goes.  "boot_stage": false starts an N32's
     * application directly instead of FlashForge's boot stage holding it until it is woken.
     */
    bool creator5[NMCU];
    bool no_boot_stage[NMCU];
    /*
     * CoreXY: the X and Y entries are the two belt motors, A = x + y and B = x - y.
     * Sensorless: no end switches; a motor that is driven against the end of its travel
     * stalls and its driver says so on its DIAG pin.
     */
    bool corexy, sensorless;
    double travel[2][2];            /* X and Y: where the carriage hits the frame */
    /*
     * How far a motor goes on turning once the carriage stands against the frame, mm of X and
     * of Y: the belts give.  0: not at all (a stepper driver's stall line says so at once).
     * For the K3, whose mainboard chip finds the frame by its motors' back-EMF: see axis_step().
     */
    double frame_give[2];
    /* Z without a switch too (the Snapmaker U1: the bed is let down until its motor stalls): the nozzle's
       height over the bed at which the bed stands on the frame's bottom; 0: Z has a switch or a probe */
    double z_stall_at;
    /*
     * Something that stops the carriage short of the frame: X ends at xstop while Y is between
     * xstop_y[0] and [1] (the K3's filament cutter, which the head presses in until it can go
     * no further - Creality's CUT_XPOS_CALC looks for that place).  xstop_y equal: none.
     */
    double xstop, xstop_y[2];
    double start[3];                /* where the head is at power-on */
    Axis axis[NAXIS];
    int ndriver;
    struct {
        int tx_pin, rx_pin;         /* the serial line: one wire (the same pin twice) or two */
        int diag_pin;
        uint8_t version;            /* 0x20: TMC2208 and the like, 0x21: TMC2209 */
        /* a driver on an SPI bus of its chip instead (a TMC2240, version 0x40: the Snapmaker U1's X and Y): the
           bus's number there, the pin that selects it (NOPIN: on a serial line, as above) */
        int spi_bus, cs_pin;
        bool diag_low;              /* its stall line is low while it says "stalled" (Klipper's "!" before diag0_pin) */
    } driver[NDRIVER];
    Heater hotend, bed;
    Heater hotend_more[NHOTEND_MORE];   /* further hot ends, each with a heater and a thermistor of its own */
    int nhotend_more;
    double heat_boost, heat_scale;      /* fast heating ("heat": {"fast", "scale"}; see heat_advance): 1, 1 real */
    int chamber_mcu, chamber_channel;   /* a third thermistor, or -1 */
    int touch_control, touch_signal;    /* CR-Touch, or NOPIN */
    int ngauge;
    double gauge_per_mm;            /* how much the readings rise, together, per mm the nozzle is pushed into the bed */
    struct {
        int clock_pin, data_pin;    /* an HX711's, or NOPIN: */
        bool cs1237;                /* a CS1237 instead (the Hi): see gauge_clock_cs1237() */
        int adc_mcu, adc_channel;   /* the gauge's amplifier on an analogue input */
        double x, y;                /* where under the bed it sits; with one gauge it is the nozzle's own */
    } gauge[NGAUGE];
    int held_low[4];                /* switches that say "filament is there" */
    int held_high[4];               /* ... and such that say so by a high level (the SV08's); they share held_low's numbers from 0 */
    struct {
        int drive[2];               /* the pins that switch it on (either), NOPIN: none */
        bool drive_low;             /* it runs while its pin is low (the Hi's model fan: "!PA11") */
        int tach;                   /* its speed signal: two pulses a turn, */
        int tach_ticks;             /* or fewer ("ppr"): it changes at every so-many-th tick of the fans' timer */
    } fan[NFAN];
    int wire[2];                    /* two pins joined by a trace (the probe's step/pressure line), or NOPIN */
    /*
     * Switches at the far end of Z, one for each of two Z motors (the Hi: light barriers the
     * bed is let down onto, by a routine of the chip's firmware that sets the bed level by
     * them - "z_align").  Only one Z motor is simulated: both switch at the same height.
     */
    int zlimit_pin[2];
    double zlimit_at;               /* pressed at this height of the nozzle over the bed, and above */
    bool zlimit_high;               /* pressed, the line is high */
    int cutter_pin;                 /* the X motor's "stalled" line, or NOPIN */
    double cutter_at;               /* the filament cutter's lever: X meets it here */
    bool cutter_below;              /* ... coming down (the lever is at the low end of X), not up */
    double cutter_end;              /* where X meets the frame on the same line: at the high end with the lever at the low end,
                                       at the low end (with the lever at the high end), 1e9: nowhere */
    /* the silicone strip the nozzle is wiped on, fixed to the frame at the nozzle's height: the
       nozzle sensor feels it, most on the strip's middle line (wiper_y), nothing wiper_reach away */
    double wiper_x[2], wiper_y, wiper_reach, wiper_counts;
    /* the K1 CFS kit's tool head (kit_update()): its cutter lever, struck along +Y at X lever_x[0..1]
       (fitted when lever_x[1] > lever_x[0]), and the regions of the back edge */
    struct {
        double lever_x[2], lever_touch, lever_home, lever_end;
        int nregion;
        KitRegion region[NREGION];
    } kit;
    double bed_size[2];             /* the bed's size, mm */
    struct {                        /* thermistors that only feel the room, or mcu -1 */
        int mcu, channel;
    } extra_adc[4];
    struct {                        /* thermistors nothing simulated is on ("unwired_sensors"): they read as unplugged */
        int mcu, channel;
        char what[96];              /* "PC5 (heater_generic chamber_heater's sensor)" */
    } unwired[NUNWIRED];
    int nunwired;
    /*
     * A coil around each tool head's nozzle (the Snapmaker U1's probe; "coils"): an oscillator on a
     * pin that the head's chip counts (at32.c, "the coil").  See board_count_hz().  pin NOPIN: none.
     */
    struct {
        int pin, head;
        double hz;                  /* its frequency with nothing near */
    } coil[NPLACE];
    /*
     * The mains watch (the Snapmaker U1's power-loss recovery; "mains"): a signal from the power
     * supply on a capture input of the mainboard's chip, and a line to each tool head's chip that
     * is low while there is power.  See mains_tick().  pin NOPIN: none.
     */
    struct {
        int pin, lost[NPLACE];
        double hz, high;            /* the signal's frequency, and the share of its period it is high */
    } mains;
    /*
     * Filament feeders with wheels that the filament turns on its way to a tool head (the Snapmaker
     * U1's; "feeders"): each wheel a pin of the mainboard's chip that pulses as the filament
     * passes.  See feeder_wheels().  nfeeder 0: none.
     */
    struct {
        int head, wheel[2];
        double mm;                  /* filament from one edge on a wheel's pin to the next */
    } feeder[NPLACE];
    int nfeeder;
    /*
     * Tool heads that each have a dock (the Snapmaker U1; "docks"): see docks_update().  n 0: none.
     * From the configuration: where the carriage stands when it is in a head's dock (x, y:
     * [extruder] xy_park_position), the sideways travel that latches the head onto the carriage
     * (`latch`, with its sign: horizontal_move_x, to the right for extruder_grab_dir True), how far
     * the firmware comes back from the end of it (retract_x_dist), and each head's own extruder
     * motor (ext; head 0's is the E axis).  Not from the configuration (marked guesses in cfg.rs):
     * what a millimetre of the nozzle pressed in does to its coil's frequency (hz_per_mm), the
     * bed's calibration hole under the build plate (hole: x, y, radius as the nozzle's middle can
     * go, depth) and the plate's thickness.
     */
    struct {
        int n;
        double x[NPLACE], y[NPLACE], latch[NPLACE], retract[NPLACE];
        double off[NPLACE][3];      /* how each head's nozzle sits against the carriage's place at the start, mm */
        double hz_per_mm;
        double hole[4], plate;
        struct {
            int step_pin, dir_pin, driver;
            bool dir_low_is_up;
        } ext[NPLACE];
    } dock;
    struct {                        /* analogue inputs something on the board holds at a level ("analog"): 0 to 4095 */
        int mcu, channel, value;
        /* one that says where a tool head is (the Snapmaker U1's docks and heads): the head's number,
           and the level while that head is on the carriage instead of in its dock; head -1: always `value` */
        int head, carried;
        /* what it senses (docks): SENSE_DOCK the dock's own sensor - `carried` while the head is not in the dock;
           SENSE_ACTIVE the head's contact pins on the carriage's; SENSE_LATCHED the head's latch; SENSE_FILAMENT
           filament in the head (`carried`: none, control filamentN=out).  0: by the head on the carriage alone */
        int sense;
    } analog[NANALOG];
    int nanalog;
    struct {                        /* a probe that is a switch: closed with the nozzle at z and lower; or pin NOPIN */
        int pin;
        bool invert;                /* low when closed */
        double z;
        double off[2];              /* where it is beside the nozzle ("probe_offset"): it reads the height there */
    } probe;
    /*
     * Four Z motors, one at each corner of a gantry (the SV08; "z_motors"): see
     * gantry_height().  The first is the Z axis' own motor (axis[AXIS_Z], the world's
     * pos[AXIS_Z]); the others have a place of their own (the world's zpos).  nz 0: one Z
     * motor, as on every other printer.
     */
    int nz;
    struct {
        int step_pin, dir_pin;
        bool dir_low_is_up;
        double steps_per_mm;
        int driver;
    } zmotor[NZMOTOR];
    double zmotor_x[NZMOTOR], zmotor_y[NZMOTOR];
    /* a switch the nozzle is pressed on ("pad"; Sovol's probe_pressure): closed with the nozzle
       at its top or lower within reach of its place; pin NOPIN: none */
    struct {
        int pin;
        bool low;                   /* closed, its line is low */
        double x, y, reach, top;
    } pad;
    /*
     * A small screen that one of the chips draws itself, with a knob to turn and press (the
     * SV08's: a UC1701 of 128 x 64 dots on a software SPI bus; "lcd").  clk NOPIN: none.
     */
    struct {
        int cs, a0, rst, clk, mosi, enc[2], click, beeper;
        bool click_low;
    } lcd;
    /*
     * A buzzer on a pin that Klipper drives ([output_pin beeper]; "buzzer"), or NOPIN.  pwm: the
     * configuration drives it with a square wave (a piezo disc: silent while the pin only
     * stays on); else it sounds by itself while its pin is on.
     */
    int buzzer;
    bool buzzer_pwm;
    struct {                        /* strips of WS2812 lights ("NeoPixel"), or pin NOPIN */
        int pin, count;
    } led[NLED];
    AccelDesc accel[NACCEL];
    struct {                        /* a PCF8574 (eight pins behind an I2C address) on two pins of a chip, or scl NOPIN */
        int scl, sda;
        uint8_t address;
        uint8_t pins;               /* what its eight pins are held at from outside */
    } i2c[NI2C];
    struct {                        /* pins something on the board holds at a level: switches as they stand */
        int pin, level;
    } level[NLEVEL];
    int nlevel;
    /*
     * A nozzle changer (the K3): a rack of places along the back, each for one hot end, and a
     * tool head that takes one out and puts it back - see changer_update().  nplace 0: none.
     */
    struct {
        int nplace;
        double place_x[NPLACE], place_y;    /* where the head stands when it is in a place */
        int place_pin[NPLACE];              /* a place's switch: at place_on while a hot end sits there */
        int head_pin;                       /* the head's: a hot end is in it */
        int clamp_pin;                      /* the clamp's: it is open */
        bool place_on, head_on, clamp_on;   /* the level each of those has when what it says is so */
        int clamp_enable;                   /* the pin that switches the motor on that works the clamp (the extruder's) */
        bool clamp_enable_on;
        double clamp_travel;                /* mm of filament the extruder runs backwards to open it */
        int in_head;                        /* the hot end in the head at power-on; -1: none */
        /*
         * What a hot end carried by the head runs into (the empty head goes past all of it): the
         * rack's front, at Y = front, but for the places' openings - from slot[0] to slot[1] in X
         * about each place's middle - through which it goes on to the place.  front 0: nothing.
         */
        double front, slot[2];
        struct {                            /* buttons on the rack that the head presses: by going to x and below (toward -1), */
            int pin;                        /* or to y and beyond (toward 1), near the other coordinate */
            bool on;
            double x, y;
            int axis, toward;
        } button[NBUTTON];
    } changer;
    /*
     * An eddy-current sensor in the bed's corner that the nozzle is passed over (the K3: it
     * finds each nozzle's place by it): an oscillator whose coil is at x, y, switched on by a
     * pin, its output on a timer's capture input of the chip.  See board_capture_hz().
     */
    struct {
        int capture_pin, enable_pin;        /* capture NOPIN: none */
        double x, y;
        double hz, rise;                    /* its frequency with nothing near, and how much higher with a nozzle on it */
        double width, reach;                /* how wide the nozzle's effect is, mm, and how fast it falls off with height */
    } eddy;
    /* a printer fitted with filament boxes (CFS): see box_tick() */
    bool box;
    int box_filament;               /* which of held_low is the switch the boxes' filament arrives in */
    int box_cut_switch;             /* the switch that says the cutter's blade is at rest, or NOPIN */
    bool cut_rest_high;             /* ... by a high level (without boxes only: the description's "cut_switch_high") */
    int box_paths;                  /* 0: boxes with one filament path to the tool head; 4: a feed unit with a filament for
                                       each hot end of a nozzle changer (the K3's CFS nano, creality_nano.c) */
    /* a filament selector on the tool head (selector_place()): its motor's two pins, its three light
       barriers, and their levels at each place and between places; sel_npos 0: none */
    struct {
        int npos;
        int motor[2], photo[3];
        uint8_t level[8][3], dark[3];
    } sel;
    AProbe aprobe[NAPROBE];         /* probes a person fitted ("probes"): probe_attached.c.inc */
    int naprobe;
} BoardDesc;

/* what heaters are made of, where the description does not say: 60 W in the hotend that would
 * settle near 400 C, 300 W under the bed that would settle near 160 C */
static const Heater hotend_default = { NOPIN, 0, 0, 60, 6.3, 18 };
static const Heater bed_default = { NOPIN, 0, 0, 300, 0.45, 550 };

#define TOUCH_Z         1.8         /* mm: the CR-Touch's pin reaches the bed with the nozzle this high */
#define GAUGE_REST      83000       /* a gauge's reading with nothing pressing */
#define GAUGE_HZ        80
/*
 * Gauges under the bed also weigh the bed: when the Z motors push it up they read more, by
 * this much for 1 mm/s^2.  (The K1 shakes its bed to see that the gauges are alive, and wants
 * a spread of 250 from 500 mm/s^2.)
 */
#define GAUGE_BED_INERTIA   1.5
/*
 * Something put on the bed (control bed_weight=GRAMS: Kalico's LOAD_CELL_CALIBRATE wants a known
 * weight): the gauges under it read this much more per gram, together.  Inferred, not measured:
 * Kalico refuses a calibration whose readings differ by less than 1 % of the four HX711s' range
 * (4 x 2^23), and SimpleAF's wiki says ~6 kg is needed on a K1, "at a pinch 4.5 kg" - about
 * 80 counts a gram (4.5 kg: 1.07 %).  The nozzle pushed 1 mm into the bed is 1875 g so.
 */
#define GAUGE_PER_GRAM      80.0
#define FAN_RPM         4800        /* a fan that is switched on */

/*
 * A stepper driver's serial line (Trinamic's one-wire UART; the KE's MS35774 speak it too):
 * a request is 0x05, address, register, CRC to read, or with the top bit of the register set
 * and four data bytes to write.  A read is answered with 0x05, 0xff, register, four bytes, CRC.
 * The firmware bit-bangs the line, so the bytes are taken from the times of its edges.
 */
typedef struct Driver {
    struct BoardState *board;
    int tx_pin, rx_pin, diag_pin;
    uint8_t version;
    uint32_t reg[128];
    TmcLine line;                   /* what the chip has put on the line, not yet taken */
    bool read_waits;                /* the last datagram taken was a read, not answered yet: */
    uint8_t read_reg;
    uint64_t read_bt, read_end;     /* its bit time, the end of its last stop bit */
    uint64_t bits[2];               /* the answer, sent from bit 0 */
    int nbits, sent;
    uint64_t bit_cycles, reply_at;
    QEMUTimer *timer, *stall_timer;
    /* on an SPI bus (driver_spi_byte()): the datagram coming in, and the one going out with it */
    int spi_bus, cs_pin;
    bool diag_low;
    uint8_t spi_in[5], spi_out[5];
    int spi_n;
    /* on a chip's serial port (board_uart_out()): the datagram coming, the answer going, after a while */
    uint8_t ubuf[8], ureply[8];
    int ulen, uart;
    QEMUTimer *uart_timer;
} Driver;

typedef struct Gauge {
    struct BoardState *board;
    int index;
    uint32_t value;                 /* the conversion being clocked out */
    int bit;                        /* clock pulses of this read so far */
    QEMUTimer *timer;
    /* a CS1237's: */
    bool ready;                     /* a conversion waits to be read */
    int64_t last_clock;
    int from_chip;                  /* what the chip drives the data line to while it is its output */
    uint8_t command, shift, config; /* the register access under way; the configuration register */
    double z[2];                    /* the bed's height at the last two conversions */
    int64_t z_at;
    HX711Line hx;                   /* an HX711's (gauge_clock()) */
} Gauge;

/*
 * What the chips of one printer have in common: where the axes are, how warm things are, the
 * trace between two boards.  Each chip runs in an emulator of its own (-M ...,chip=N), at
 * full speed and to its own exact clock - three in one emulator take turns, and a chip kept
 * waiting for its turn misses the 25 us bits of its stepper drivers' serial lines.  The
 * emulators share this through a file (world=PATH); every field has one writer, the
 * emulator of the chip whose pins move it.
 */
/*
 * Accelerometers: an ADXL345 (the K1's, on the tool head) or LIS2DW12s (the Hi's: one on the
 * tool head, one under the bed).  What one measures is made here: what it sits on - the tool
 * head, the bed - hangs on its belt like a mass on a spring, a little damped, and what the
 * chip feels is how the spring pulls.  So a resonance test finds a resonance - at accel_hz, a
 * different one for the travel in X and in Y - and gravity is on the chip's axis that points up.
 */
#define ACCEL_FIFO  32              /* both chips queue 32 measurements */
typedef struct Accel {
    BoardState *board;
    const AccelDesc *d;
    QEMUTimer *timer;
    bool selected, clk, mosi, read, multi;
    int nbit, nbyte;
    uint8_t in, out, addr;
    uint8_t reg[0x80];
    int16_t fifo[ACCEL_FIFO][3], cur[3];
    int head, count;
    double x[2], v[2];              /* where the mass is and how fast, mm and mm/s */
    double was[2][2];               /* where the head was at the last two measurements */
    double knock[2];                /* the speed it met the frame with, mm/s; 0: no knock under way */
    int64_t knock_at[2];
    unsigned noise;
    bool slow;                      /* time is slowed for it */
    int unread;                     /* measurements lost in a row because nobody takes them */
    /* an LIS2DW's: */
    bool on;                        /* it measures into its queue */
    bool lost, fresh;               /* the queue ran over; a measurement nobody has fetched */
    /* an LSM6DSO's queue: words of a tag and three numbers */
    struct {
        uint8_t tag;
        int16_t v[3];
    } *words;
    int word_head, word_count;
    uint8_t word_tag;               /* the tag of the word last taken out (its numbers are in cur) */
    double due[2];                  /* how much of a word each sensor (accelerometer, gyroscope) is owed */
    QEMUTimer *talk_timer;          /* it has not been spoken to for a while: see lsm_talked_to() */
    bool arm_watch;                 /* being set up for a homing by the knock: see lsm_arm_pct() */
    double arm_x, arm_y, arm_moved; /* where the head was at the first word; how far it has gone since, mm */
    int arm_peak_pct;
    int64_t arm_since;
} Accel;
static const double accel_hz[2] = { 52, 43 };
#define ACCEL_DAMPING   0.07
#define ACCEL_LSB       (9806.65 * 0.0039)  /* an ADXL345's: mm/s^2 for one count */

/*
 * LIS2DW12 (ST).  The registers Klipper's lis2dw.py and the chip's firmware use:
 *   0x0f WHO_AM_I      reads 0x44
 *   0x20 CTRL1         bits 7-4 how often it measures (9: 1600 a second), bits 3-2 the mode
 *                      (1: "high performance", 14 bits), bits 1-0 which low-power mode
 *   0x21 CTRL2         bit 2 (set at power-on): the address counts up by itself in a
 *                      transfer of several bytes; bit 6: back to the power-on state
 *   0x25 CTRL6         bits 5-4 the range: +-2, 4, 8, 16 g; the rest is filters
 *   0x27 STATUS        bit 0: a new measurement
 *   0x28-0x2d OUT      x, y, z, low byte first: 14 bits at the top of 16.  One count of the
 *                      14 is 0.244 mg at +-2 g, twice that for each range above it
 *   0x2e FIFO_CTRL     bits 7-5 the queue: 0 none ("bypass"), 6 "continuous" - when it is
 *                      full the oldest is lost; bits 4-0 a fill level to flag
 *   0x2f FIFO_SAMPLES  bits 5-0 how many are queued (to 32), bit 6 some were lost, bit 7 the
 *                      fill level is reached
 * With the queue on, the output registers give its oldest measurement.
 * SPI as the ADXL345's but for the address byte: bit 7 read, seven bits of address.
 */
#define LIS_WHO_AM_I        0x0f
#define LIS_CTRL1           0x20
#define LIS_CTRL2           0x21
#define LIS_CTRL6           0x25
#define LIS_STATUS          0x27
#define LIS_OUT             0x28
#define LIS_FIFO_CTRL       0x2e
#define LIS_FIFO_SAMPLES    0x2f
#define LIS_LSB_2G          (9806.65 * 0.000244)    /* mm/s^2 for one count of the 14 bits, at +-2 g */

/*
 * LSM6DSO / LSM6DSOE (ST): an accelerometer and a gyroscope with one queue for both.  The
 * registers Creality's lsm6dsoe.py, its imu_home_collision and the K3's tool head firmware use
 * (~/scribbler-work/src/k3-work/toolhead-and-others-notes.md, B.2 and C):
 *   0x07 FIFO_CTRL1    the queue's fill level to flag ("watermark"), low 8 bits
 *   0x08 FIFO_CTRL2    bit 0 its ninth bit; bit 7: the queue holds no more than that level
 *   0x09 FIFO_CTRL3    how often each sensor's measurement is queued: bits 3-0 the
 *                      accelerometer's, 7-4 the gyroscope's (0 not, 1 12.5 a second, 2 26, 3 52,
 *                      4 104, 5 208, 6 417, 7 833, 8 1667, 9 3333, 10 6667)
 *   0x0a FIFO_CTRL4    bits 2-0 the queue: 0 off (and emptied), 6 "continuous": when full the
 *                      oldest word is lost
 *   0x0f WHO_AM_I      reads 0x6c
 *   0x10 CTRL1_XL      bits 7-4 the accelerometer's rate (as above; 0 off), bits 3-2 its range:
 *                      0 +-2 g, 1 +-16 g, 2 +-4 g, 3 +-8 g - 0.061 mg a count at +-2 g
 *   0x11 CTRL2_G       the gyroscope's rate and range
 *   0x12 CTRL3_C       bit 2 (set at power-on): the address counts up in a transfer; bit 0:
 *                      back to the power-on state
 *   0x13, 0x15, 0x18   filters and interfaces: kept
 *   0x3a FIFO_STATUS1  how many words are queued, low 8 bits
 *   0x3b FIFO_STATUS2  bits 1-0 the two bits above; bit 7 the fill level is reached, bit 6
 *                      words were lost
 *   0x78 FIFO_DATA_OUT_TAG   bits 7-3 what the oldest word is: 1 gyroscope, 2 accelerometer
 *   0x79-0x7e          its three numbers, low byte first
 * The queue has room for 512 words.  A word is taken from it when its tag is read (the real
 * chip moves on after the last byte; the firmware reads all seven in one transfer).  Every
 * register written reads back as written: the host checks each one.
 * The gyroscope: the tool head does not turn; its words are noise about zero.
 */
#define LSM_FIFO_CTRL1      0x07
#define LSM_FIFO_CTRL2      0x08
#define LSM_FIFO_CTRL3      0x09
#define LSM_FIFO_CTRL4      0x0a
#define LSM_WHO_AM_I        0x0f
#define LSM_CTRL1_XL        0x10
#define LSM_CTRL3_C         0x12
#define LSM_OUT_G           0x22
#define LSM_OUT_A           0x28
#define LSM_FIFO_STATUS1    0x3a
#define LSM_FIFO_STATUS2    0x3b
#define LSM_FIFO_TAG        0x78
#define LSM_WORDS           512
#define LSM_LSB_2G          (9806.65 * 0.000061)    /* mm/s^2 for one count, at +-2 g */

typedef struct World {
    int64_t pos[4];                 /* each axis: microsteps from coordinate 0 */
    double temp[2];                 /* hotend, bed */
    int32_t wire[2];                /* what each end of the trace is driven to; -1: not driven */
    int32_t touch_down, touch_mode, touch_hit;      /* the CR-Touch: its pin is out, it is in touch mode, pushed in */
    int32_t slow;                   /* why time is slowed for the whole printer: SLOW_... */
    int32_t heat_on;                /* bit 0 the hotend, bit 1 the bed: being heated right now */
    int32_t fan_run;                /* a bit for each fan with a speed signal: turning */
    int32_t probe_hit;              /* the switch probe is closed */
    /* what the person at the printer does to it: the machine's "control" property */
    int32_t filament_out;           /* a bit for each filament switch: nothing in it */
    int32_t fan_blocked;            /* a bit for each fan: held, does not turn */
    int32_t therm_open;             /* bit 0 the hotend's thermistor, bit 1 the bed's: unplugged */
    int32_t heater_dead;            /* likewise: the heater does not heat */
    float bed_tilt[2], bed_bow;     /* the bed is not flat: mm higher at the right, at the back, in the middle */
    float bed_load;                 /* grams resting on the middle of the bed (control bed_weight=) */
    /* what the light strips were last told: three or four bytes a light, as sent */
    int32_t led_bytes[NLED];
    uint8_t led[NLED][LED_MAX * 4];
    int32_t lag_us[NMCU];           /* how far each chip's emulator is behind the time it should keep */
    uint32_t lag_seq[NMCU];         /* counts its reports of that: a chip that stops counting is gone */
    int64_t beat_rt[NMCU];          /* each chip's emulator alive: the host's time, written each ms by a thread of its own (stall_beat) */
    int32_t lag_pct;                /* the factor by which time is slowed for the one furthest behind */
    int32_t notify_port[NMCU];      /* where each chip's emulator listens for "look", if they tell each other by UDP */
    double temp_more[NHOTEND_MORE]; /* the further hot ends; in heat_on, therm_open and heater_dead they are bits 2 and up */
    /* a nozzle changer: where each hot end is (the place's number, or NPLACE: in the head), whether the clamp is
       open (the tool head's chip knows), whether the head's switch sees a hot end (the mainboard's chip works it out) */
    int32_t hotend_at[NPLACE], clamp_open, head_sees;
    /* a gantry on four Z motors: where the second, third and fourth are, in microsteps (the first: pos[AXIS_Z]) */
    int64_t zpos[NZMOTOR];
    int32_t pad_hit;                /* the nozzle's pressure switch is closed */
    double sel_angle;               /* a filament selector's disc, degrees: 0 is its first place */
    int32_t sel_dir;                /* ... and its motor: 1 forward, -1 back, 0 standing */
    /* tool heads that each have a dock (the Snapmaker U1): the one on the carriage, counted from 1; 0: every head
       is in its dock.  Set by hand for now (control tool=N | none): the docks' latches are not simulated yet */
    int32_t tool_on;
    /* ... and the rest of the docks (docks_update(); new fields at the end): heads taken away by hand and docks
       whose latch is jammed (a bit each), the dock the carriage stands in, well enough aligned for its pins to
       touch the head there (from 1; 0: none), the build plate taken off the bed, each head's nozzle against
       the carriage's place (mm), and each head's own extruder: microsteps made while it was not on the carriage */
    int32_t head_out, dock_jam, dock_in, plate_off;
    float head_off[NPLACE][3];
    int64_t epos[NPLACE];
    int32_t mains_off;              /* the mains are cut (control mains=off): see mains_tick() */
    int64_t fpos[NPLACE];           /* all that each head's extruder has moved, wherever the head was, microsteps: see feeder_wheels() */
    /* probes a person fitted (probe_attached.c.inc): each one's state (AP_DOWN ...), the height its next
       trigger comes at, how many approaches it has had (its scatter's place in its sequence) */
    int32_t ap_state[NAPROBE];
    float ap_trip[NAPROBE];
    uint32_t ap_count[NAPROBE];
} World;

/* an accelerometer's reason is its chip's own: two measure at once (the Hi's, on two chips) and one stops */
enum { SLOW_PROBE = 2, SLOW_ACCEL = 4 };
#define SLOW_ACCEL_ON(chip) (SLOW_ACCEL << (chip))
#define SLOW_ACCEL_ANY      (SLOW_ACCEL_ON(NMCU) - SLOW_ACCEL)

/*
 * A PCF8574 on an I2C bus that the chip's firmware makes by hand on two of its pins (the K3's
 * mainboard: it tells Klipper which nozzle each of the four hot ends has, two bits each).
 * The bus: both lines are pulled high and only ever pulled low or let go.  A transfer starts
 * with the data line falling while the clock is high and ends with it rising while the clock
 * is high; in between a bit is put on the data line while the clock is low and read while it
 * is high, top bit first, and after every eight the receiver answers with a ninth: low for
 * "taken".  The first byte is the device's address and, in its lowest bit, "read".
 * The chip: a byte written is its eight pins' output latch; a byte read is the pins
 * themselves, which are high where the latch is high and nothing outside pulls them low.
 */
typedef struct I2cDev {
    struct BoardState *board;
    int scl_pin, sda_pin;
    uint8_t address, pins, latch;
    bool present;
    bool scl, sda;                  /* the lines as the chip drives them (let go: high) */
    enum { I2C_IDLE, I2C_ADDRESS, I2C_WRITE, I2C_READ } state;
    int nbit;                       /* clock pulses of this byte so far */
    uint8_t shift;
    bool more;                      /* the chip took the byte read and wants another */
} I2cDev;

typedef struct McuLink {            /* what a chip is given to find its board by */
    struct BoardState *board;
    int index;
} McuLink;


struct BoardState {
    MachineState parent_obj;
    const BoardDesc *d;
    GD32State mcu[NMCU];
    McuLink link[NMCU];
    char *desc_path;
    int chip;                       /* the chip this emulator runs */
    bool bootloader;                /* it starts in Creality's boot loader (gd32f303.c) */
    char *boot_hw;                  /* ... which says this as its own half of the version ("mcu0_120_G32") */
    char *boot_flash;               /* ... and takes a new program, kept in this file */
    char *sim_fw;                   /* the chip is simulated, not emulated: its firmware file, for the dictionary (klipper_sim_board.c.inc) */
    struct SimChip *sim;
    bool line_rate;                 /* its serial line carries bytes at the baud rate, not at once */
    char *world_path;
    World *w, own_world;
    int notify_fd, peer_fd[NMCU];   /* how the printer's emulators tell each other to look at what they share */
    int32_t wire_seen;

    Axis axis[NAXIS];
    Heater hotend, bed;
    Heater hotend_more[NHOTEND_MORE];
    I2cDev i2c[NI2C];
    Driver driver[NDRIVER];
    double room;

    /* CR-Touch */
    uint64_t touch_rise;            /* CPU cycle at which its control pin went high */
    QEMUTimer *touch_timer;

    /* HX711s */
    Gauge gauge[NGAUGE];
    unsigned gauge_noise;

    /* fans' speed signals */
    int64_t fan_on_at[NFAN];           /* when its drive was last seen high */
    bool fan_high[NFAN], fan_tach[NFAN];
    /* the screen a chip draws, and its knob (lcd_clock() and below) */
    struct {
        QemuConsole *con;
        uint8_t ram[8][132];
        uint8_t page, col, byte, nbits, want;   /* want: the next command byte is this command's value */
        bool on, invert, mirror, upright, all, dirty;
        QEMUTimer *knob_timer, *click_timer;
        int knob_turns, knob_phase;             /* detents still to turn (minus: the other way); where in the four steps of one */
        bool pressed;
    } lcd;
    /* the buzzer (buzzer_pin()): what it does, as found from its pin; when it began to sound */
    ToneWatch tone;
    QEMUTimer *tone_timer;
    int64_t tone_since;
    /* a descent of Z towards a switch probe that another chip reads (probe_descent()) */
    int64_t down_steps, down_at;
    bool down_slow;
    unsigned fan_tick_n[NFAN];
    QEMUTimer *fan_timer;

    /* light strips: the bits as they come */
    struct {
        uint64_t rise, fall;
        int nbits;
        uint8_t byte;
    } led[NLED];

    /* keeping the chips' emulators together: see lag_tick() */
    QEMUTimer *lag_timer;
    uint32_t lag_seen[NMCU];
    int lag_quiet[NMCU], lag_peak_pct, lag_peak_us, lag_worst;
    int64_t lag_since;
    /* the mains watch's signal: see mains_tick() */
    QEMUTimer *mains_timer;
    bool mains_high;
    int mains_lost;                 /* what the tool heads' lines were last told; -1: nothing yet */
    int8_t wheel_told[NPLACE];      /* the feeders' wheels: the level last told; -1: nothing yet */
    /* Klipper's deadlines on this chip's line: see kw_tick() */
    KWatch kw;
    QEMUTimer *kw_timer;
    int kw_pct, kw_peak_pct, kw_top;    /* the factor asked for now, the most in this episode, the one held */
    int64_t kw_top_rt;                  /* ... since when (host's time) */
    int stall_chip;                     /* the chip found silent in this episode; -1 none */
    int64_t stall_rt;                   /* ... since when */
    int64_t stall_back_rt;              /* ... when it ran again (its first beat after); 0: still silent */
    uint32_t stall_seq;                 /* ... its lag_seq then: a later report tells whether it has caught up */
    int64_t kw_rt, kw_since, kw_least;  /* when it was last reckoned (host's time); the episode's start; least time left, ns */
    bool kw_armed;                      /* a deadline is open: said in ScribblerClock.armed, for the board's emulator */

    Accel accel[NACCEL];

    /* motors the chip drives itself: see board_motor_sense() */
    struct {
        double i[2];                /* the two coils' currents, A */
        double angle, speed;        /* the rotor's electrical angle (rad) and its speed (rad/s) */
    } motor[3];
    bool axis_blocked[NAXIS];       /* its last step ran against the frame */
    double clamp_way;               /* a nozzle changer's clamp: how far the extruder has run backwards since it was switched on, mm */
    bool clamp_motor, clamp_was;    /* that motor is on; the clamp as changer_update() last saw it */
    bool eddy_on;                   /* the eddy-current sensor's oscillator is switched on */
    int64_t asked[2];               /* with frame_give: where the X and Y motors' steps would have the carriage, frame or not */
    int refused[2];                 /* steps in a row that the motor could not make */
    bool asked_known;
    double dock_y_was;              /* docks_update(): the carriage's Y at the step before */

    /* can=ID: the chip's CAN controller on a bus in another program, a frame a bxcan.h record (attachments: usb_can.c) */
    char *can_id;
    uint8_t uid_tag;                /* uid=N: the chip's 96-bit number differs by this (byte 10), so two such boards differ */
    Rp2040 *rp;                     /* the chip is an RP2040 (rp2040.c): the GD32State holds it, rp2040.c runs it */
    CharFrontend can_be;
    uint8_t can_rec[BXCAN_RECORD];
    int can_have;

    /* the report of the motion */
    CharFrontend motion;
    QEMUTimer *motion_timer;
    int64_t motion_pos[NAXIS], motion_at;
    int32_t motion_head;            /* motion_report(): tool_on and dock_in as last said, + 1 (0: not said yet) */
    int64_t motion_head_at;

    /* filament boxes: see box_tick() */
    CfsLink *box_link;
    QEMUTimer *box_timer;
    bool box_cut;                   /* the cutter's lever is pushed home */
    int8_t stop_told[NAXIS];        /* an end switch on another chip: what that chip was last told of it (0 nothing, 1 open, 2 pressed) */
    int8_t cut_told;                /* ... and the switch at the filament cutter, on a printer without boxes */
    /* the K1 CFS kit's head (kit_update(), on the chip that steps X): where the head was against each
       region, the bed-too-high told; counts; the last thing that went wrong */
    int8_t kit_at[NREGION];
    bool kit_low[NREGION];
    int kit_entries[NREGION], kit_wrongs[NREGION];
    int kit_strikes, kit_cuts, kit_broken;
    bool kit_touched, kit_home, kit_past;
    char kit_last[200];
    /* a filament selector (selector_tick()): its motor's pins as the chip drives them, when the disc was last moved */
    int sel_pin[2];
    int64_t sel_at;
    QEMUTimer *sel_timer;
    /* probes a person fitted (probe_attached.c.inc) */
    AProbeRun ap[NAPROBE];
    bool ap_down_slow;
    int64_t ap_down_at;
};

#define IFCNT       0x02
#define IOIN        0x06
#define CHOPCONF    0x6c
#define DRV_STATUS  0x6f

/* ---- pins of the printer's chips ---- */

static void board_notify(BoardState *s, int pin);
static bool box_lever(BoardState *s, double mm);
#define kit_lever(d)    ((d)->kit.lever_x[1] > (d)->kit.lever_x[0])
static void kit_update(BoardState *s);
#define BOX_LEVER_MM    3.0         /* the switch at the cutter lets go this far before the lever stops the head */
static void axis_stop_update(BoardState *s, int axis);
static void probe_update(BoardState *s);
static void pad_update(BoardState *s);
static void ap_look(BoardState *s);
static void ap_check(BoardState *s);
static void ap_descent(BoardState *s, bool up);
static void ap_descent_rest(BoardState *s, int64_t now);
static bool i2c_pin(I2cDev *d, int pin, int level);

static void board_slow(BoardState *s, int reason, bool on, const char *why);
static void probe_descent(BoardState *s, bool up);
static void lcd_clock(BoardState *s, int level);
static void buzzer_pin(BoardState *s, int level);
static void lcd_reset(BoardState *s);
static void probe_descent_rest(BoardState *s, int64_t now);
static void changer_update(BoardState *s);
static void changer_head(BoardState *s);
static void docks_update(BoardState *s);
struct Accel;
static uint8_t accel_spi_byte(struct Accel *a, uint8_t in);
enum { SENSE_HEAD, SENSE_DOCK, SENSE_ACTIVE, SENSE_LATCHED, SENSE_FILAMENT };
static bool head_sense(BoardState *s, int head, int sense);

static GD32State *pin_mcu(BoardState *s, int pin)
{
    return &s->mcu[pin >> 8];
}

/* is the pin one of a chip that runs in this emulator? */
static bool pin_here(BoardState *s, int pin)
{
    return pin != NOPIN && s->chip == pin >> 8;
}

static void pin_set(BoardState *s, int pin, int level)
{
    if (pin_here(s, pin)) {
        gd32_set_pin(pin_mcu(s, pin), pin & 0xff, level);
    }
}

static int pin_get(BoardState *s, int pin)
{
    return pin_here(s, pin) ? gd32_get_pin(pin_mcu(s, pin), pin & 0xff) : 0;
}

/* ---- where things are ---- */

static double coordinate(BoardState *s, int axis)
{
    Axis *a = s->axis;
    int64_t *pos = s->w->pos;

    if (s->d->corexy && axis <= AXIS_Y) {
        double ma = pos[AXIS_X] / a[AXIS_X].steps_per_mm, mb = pos[AXIS_Y] / a[AXIS_Y].steps_per_mm;

        return axis == AXIS_X ? (ma + mb) / 2 : (ma - mb) / 2;
    }
    return pos[axis] / a[axis].steps_per_mm;
}

/* ---- heaters and thermistors ---- */

/*
 * How high the nozzle is over the bed under it.  The bed is flat unless the person at the
 * printer says otherwise ("control": bed_tilt_x, bed_tilt_y, bed_bow - mm at the edge and in
 * the middle); then probes find it where it is, and a mesh shows its shape.
 */
/* (the same for something beside the nozzle - a probe - that many millimetres off in X and Y) */
static double height_beside(BoardState *s, double off_x, double off_y)
{
    World *w = s->w;
    const BoardDesc *d = s->d;
    double z = coordinate(s, AXIS_Z);

    if (d->nz) {
        /* a gantry on four motors: as high here as its corners say */
        double h[NZMOTOR];
        int i;

        h[0] = z;
        for (i = 1; i < NZMOTOR; i++) {
            h[i] = w->zpos[i] / d->zmotor[i].steps_per_mm;
        }
        z = gantry_height(d->zmotor_x, d->zmotor_y, h, coordinate(s, AXIS_X) + off_x, coordinate(s, AXIS_Y) + off_y);
    }
    if (w->bed_tilt[0] || w->bed_tilt[1] || w->bed_bow) {
        double u = (coordinate(s, AXIS_X) + off_x) / (s->d->bed_size[0] / 2) - 1, v = (coordinate(s, AXIS_Y) + off_y) / (s->d->bed_size[1] / 2) - 1;

        z -= w->bed_tilt[0] * u + w->bed_tilt[1] * v + w->bed_bow * (1 - (u * u + v * v) / 2);
    }
    return z;
}

static double nozzle_height(BoardState *s)
{
    return height_beside(s, 0, 0);
}

/* a heater's number: 0 the (first) hot end, 1 the bed, 2 and up the further hot ends */
static int heater_slot(BoardState *s, Heater *h)
{
    return h == &s->hotend ? 0 : h == &s->bed ? 1 : 2 + (int)(h - s->hotend_more);
}

static Heater *heater_at(BoardState *s, int slot)
{
    return slot == 0 ? &s->hotend : slot == 1 ? &s->bed : &s->hotend_more[slot - 2];
}

static void heater_advance(BoardState *s, Heater *h)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    double dt = (now - h->since) / 1e9;
    int slot = heater_slot(s, h);
    double *shared = slot < 2 ? &s->w->temp[slot] : &s->w->temp_more[slot - 2];
    bool heats = h->on && !(s->w->heater_dead >> slot & 1);
    double settle = s->room + (heats ? h->watts * h->k_per_watt : 0);

    if (!pin_here(s, h->pin)) {
        h->temp = *shared;                      /* another emulator's: as it last said */
        return;
    }
    if (h->run.boost > 1 || h->run.scale > 1) {
        /* fast heating (see heat_advance) */
        double from = h->temp;

        h->temp = heat_advance(&h->run, h->temp, s->room, settle, h->k_per_watt * h->joule_per_k, h->since, now);
        if (!h->run.spent && !h->run.resumed && !h->run.full) {
            h->told = false;                    /* before a heat-up */
        } else if (h->run.boosting && !h->told) {
            /* once a heat-up (not each stretch of it, not each PWM cycle) */
            fprintf(stderr, "fast heating: heater %d at full power, %.1f C at %.3f s: %g times faster until it is backed off\n",
                    slot, from, h->since / 1e9, MAX(h->run.boost, h->run.scale));
            h->told = true;
        }
    } else {
        h->temp = settle + (h->temp - settle) * exp(-dt / (h->k_per_watt * h->joule_per_k));
    }
    h->since = now;
    *shared = h->temp;
}

/*
 * The reading of a 100 kOhm thermistor (EPCOS B57560G104F, as the printers' configurations
 * name it) against a 4.7 kOhm pull-up: Steinhart-Hart through the three points Klipper
 * uses for this type, so that Klipper reads back the temperature meant.
 */
static unsigned thermistor_adc(double temp)
{
    static const double t[3] = { 25, 150, 250 }, r[3] = { 100000, 1641.9, 226.15 };
    double c[3];

    thermistor_coefficients(t, r, c);
    return thermistor_reading(c, 4700, temp);
}

static unsigned board_adc_read(void *opaque, int channel)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    int i;

    for (i = 0; i < 2 + s->d->nhotend_more; i++) {
        Heater *h = heater_at(s, i);

        if (h->adc_mcu == l->index && h->adc_channel == channel) {
            if (s->w->therm_open >> i & 1) {
                return 4095;                    /* unplugged: only the pull-up is left */
            }
            heater_advance(s, h);
            return h->pullup > 0 ? thermistor_reading(h->table, h->pullup, h->temp) : thermistor_adc(h->temp);
        }
    }
    for (i = 0; i < 4; i++) {
        if (s->d->extra_adc[i].mcu == l->index && s->d->extra_adc[i].channel == channel) {
            heater_advance(s, &s->bed);
            return thermistor_adc(s->room + (s->bed.temp - s->room) * 0.1);
        }
    }
    for (i = 0; i < s->d->nanalog; i++) {
        if (s->d->analog[i].mcu == l->index && s->d->analog[i].channel == channel) {
            return s->d->analog[i].head >= 0 && head_sense(s, s->d->analog[i].head, s->d->analog[i].sense) ? s->d->analog[i].carried : s->d->analog[i].value;
        }
    }
    if (s->d->chamber_mcu == l->index && s->d->chamber_channel == channel) {
        heater_advance(s, &s->bed);             /* the chamber: the room, a little warmed by the bed */
        return thermistor_adc(s->room + (s->bed.temp - s->room) * 0.15);
    }
    for (i = 0; i < s->d->ngauge; i++) {
        /*
         * A sensor on an analogue input (CR-10 SE: the "ceramic pressure sensitive" piece
         * behind the nozzle).  Nothing at rest, more the harder the nozzle is pressed.  No
         * noise, no resting level: Creality's probe code calls a change of 2 a touch, and
         * took one count of noise, and a steady 3500, for one ("mistrigger").
         */
        if (s->d->gauge[i].clock_pin == NOPIN && s->d->gauge[i].adc_mcu == l->index &&
            s->d->gauge[i].adc_channel == channel) {
            double height = nozzle_height(s);

            return height < 0 ? MIN(-height * s->d->gauge_per_mm, 4095) : 0;
        }
    }
    for (i = 0; i < s->d->nunwired; i++) {
        /*
         * A thermistor the configuration names on an input nothing simulated is on: unplugged,
         * only the pull-up (full scale) - Klipper then says the sensor is open, where 0 would
         * read as a short (thousands of degrees).  Said once.  Other free inputs stay at 0.
         */
        if (s->d->unwired[i].mcu == l->index && s->d->unwired[i].channel == channel) {
            static uint32_t told;

            if (!(told >> i & 1)) {
                told |= 1u << i;
                fprintf(stderr, "%s: nothing simulated on this pin - it reads as unplugged\n", s->d->unwired[i].what);
            }
            return 4095;
        }
    }
    if (s->d->family[l->index] == GD32_H737) {
        /*
         * An H737's own sensor is input 18 of its third converter (the firmware's table of
         * analogue pins, "ADC_TEMPERATURE").  What it reads at which temperature is not
         * known here; the K3's configuration does not ask for it.
         */
        return channel == GD32H737_ADC(2, 18) ? 1000 : 0;
    }
    if (channel == 16) {            /* the chip's own sensor: 1.43 V at 25 C, 4.3 mV less per degree */
        return (unsigned)((1.43 - (s->room + 12 - 25) * 0.0043) / 3.3 * 4095);
    }
    return 0;
}

/* ---- stepper drivers' serial lines ---- */

static bool tmc_trace;      /* SCRIBBLER_TMC_TRACE=1: the line's edges and the datagrams taken from them, on stderr */

static uint8_t tmc_crc(const uint8_t *d, int n)
{
    uint8_t crc = 0;
    int i, b;

    for (i = 0; i < n; i++) {
        for (b = 0; b < 8; b++) {
            crc = ((crc >> 7) ^ (d[i] >> b & 1)) ? (crc << 1) ^ 7 : crc << 1;
        }
    }
    return crc;
}

static void driver_trace_edges(Driver *d, uint64_t now, const char *why)
{
    TmcLine *l = &d->line;
    GString *g = g_string_new(NULL);
    int k;

    g_string_append_printf(g, "tmc %d %s at %" PRIu64 " (%" PRId64 " ns), edges %d:", (int)(d - d->board->driver), why, now,
                           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), l->n);
    for (k = 0; k < l->n; k++) {
        g_string_append_printf(g, " %c%" PRId64, l->level[k] ? '+' : '-', (int64_t)(l->at[k] - now));
    }
    fprintf(stderr, "%s\n", g->str);
    g_string_free(g, true);
}

/* a whole datagram from the chip, its last stop bit ending at `end`: a write is done, a read kept to be answered */
static void driver_datagram(Driver *d, const uint8_t *msg, int len, uint64_t bt, uint64_t end)
{
    bool ok = tmc_crc(msg, len - 1) == msg[len - 1] && (msg[0] & 0xf) == 5;

    if (tmc_trace) {
        fprintf(stderr, "tmc %d datagram bt=%" PRIu64 " %02x %02x %02x %02x", (int)(d - d->board->driver), bt,
                msg[0], msg[1], msg[2], msg[3]);
        if (len == 8) {
            fprintf(stderr, " %02x %02x %02x %02x", msg[4], msg[5], msg[6], msg[7]);
        }
        fprintf(stderr, ": %s\n", !ok ? "bad CRC" : msg[2] & 0x80 ? "written" : "a read");
    }
    if (!ok) {
        return;
    }
    if (msg[2] & 0x80) {
        d->reg[msg[2] & 0x7f] = ldl_be_p(msg + 3);
        d->reg[IFCNT] = (d->reg[IFCNT] + 1) & 0xff;
        return;
    }
    d->read_reg = msg[2];
    d->read_bt = bt;
    d->read_end = end;
    d->read_waits = true;
}

/* the answer to a read of `reg`: sync, master address, register, value, CRC */
static void driver_reply(Driver *d, int reg, uint8_t ans[8])
{
    uint32_t v = d->reg[reg];

    if (reg == IOIN) {
        v = d->version << 24 | 0x40;
    } else if (reg == DRV_STATUS) {
        v = 0xc0000000 | (d->reg[0x10] & 0x1f) << 16;   /* standing still, quiet mode, the hold current */
    }
    ans[0] = 0x05;
    ans[1] = 0xff;
    ans[2] = reg;
    stl_be_p(ans + 3, v);
    ans[7] = tmc_crc(ans, 7);
}

/* the chip let go of the line at `now` to listen: the answer to its read */
static void driver_answer(Driver *d, uint64_t now)
{
    GD32State *mcu = pin_mcu(d->board, d->tx_pin);
    uint64_t bt = d->read_bt;
    uint8_t ans[8];
    int i;

    driver_reply(d, d->read_reg, ans);
    d->bits[0] = d->bits[1] = 0;
    for (i = 0; i < 80; i++) {
        int b = i % 10 == 0 ? 0 : i % 10 == 9 ? 1 : ans[i / 10] >> (i % 10 - 1) & 1;

        d->bits[i / 64] |= (uint64_t)b << (i % 64);
    }
    /*
     * The firmware looks at the line once every bit time, from four bit times after it let
     * go, for up to 64 bit times; start in the middle between two of its looks, eight bit
     * times on.  At the request's own rate: the firmware reads at the rate it sent at.
     */
    d->bit_cycles = bt;
    d->reply_at = now + 11 * bt + bt / 2;
    d->nbits = 80;
    d->sent = 0;
    timer_mod(d->timer, gd32_cycles_time(mcu, d->reply_at));
}

/*
 * A driver on a chip's own serial port instead of pins the firmware works itself (the Creator
 * 5's eBoard: its TMC2209 on USART3, which sends on PB10 - FlashForge's firmware and Kalico's
 * both drive it so): the chip hands over whole bytes (GD32State.uart_out, n32g4xx.c); a
 * datagram is taken when it is complete (4 bytes a read, 8 a write), and a read answered 50 us
 * later - after the chip's own echo on the one wire, which it hears itself.
 */
static void driver_uart_answer(void *opaque)
{
    Driver *d = opaque;

    n32_uart_in(pin_mcu(d->board, d->tx_pin), d->uart, d->ureply, 8);
}

static void board_uart_out(void *opaque, int uart, uint8_t b)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    int tx = l->index << 8 | (uart == 3 ? GD32_PIN('B', 10) : GD32_PIN('A', 2)), i;
    bool wired = false;

    for (i = 0; i < s->d->ndriver; i++) {
        wired |= s->driver[i].tx_pin == tx && s->driver[i].uart_timer;
    }
    if (wired && b == 0x05) {
        /* the wire quiet before a request: what the chip had not taken is gone (the firmware
         * re-arms its DMA read for each request [c5_eboard.c]; a reply it missed would
         * otherwise sit in the ring and put every frame after out of step) */
        n32_uart_clear(pin_mcu(s, tx), uart);
    }
    if (wired) {
        /* the driver's one wire joins the port's sender and receiver, and the chip hears
         * its own request on it (the firmware's DMA read captures the echo with the answer
         * [c5_eboard.c]; its pins are each on a side of the wire, so the USART's own
         * half-duplex echo does not happen) */
        uint8_t echo = b;

        n32_uart_in(pin_mcu(s, tx), uart, &echo, 1);
    }

    for (i = 0; i < s->d->ndriver; i++) {
        Driver *d = &s->driver[i];

        if (d->tx_pin != tx || !d->uart_timer || (!d->ulen && b != 0x05)) {
            continue;
        }
        /* several drivers on one wire and all at one address (the Creator 5's four extruders):
         * the first is the wire's one voice - with all of them answering, the datagrams' answers
         * overrun what the firmware's DMA read takes, and every frame after is out of step */
        if (d > &s->driver[0] && d > d->board->driver && (d - 1)->tx_pin == tx && (d - 1)->uart_timer) {
            continue;
        }
        d->ubuf[d->ulen++] = b;
        if ((d->ulen == 4 && !(d->ubuf[2] & 0x80)) || d->ulen == 8) {
            driver_datagram(d, d->ubuf, d->ulen, 0, 0);
            if (d->read_waits) {
                d->read_waits = false;
                driver_reply(d, d->read_reg, d->ureply);
                d->uart = uart;
                timer_mod(d->uart_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_US);
            }
            d->ulen = 0;
        }
    }
}

/*
 * Take the whole datagrams the chip has sent by `now`.  `listening`: the chip waits for an
 * answer now - it let go of its one wire, or with a wire each way left its line high for a
 * while.  A read is answered if it was the last datagram and the chip let go soon after it:
 * Creality's firmware pulls the line low for a few cycles as it lets go (it sets the pin's
 * output low before it makes it an input), which looks like the start of another datagram
 * but never is one.
 */
static void driver_request(Driver *d, uint64_t now, bool listening)
{
    GD32State *mcu = pin_mcu(d->board, d->tx_pin);
    uint8_t msg[8];
    uint64_t end;
    int len;

    if (tmc_trace && d->line.n) {
        driver_trace_edges(d, now, listening ? "listens" : "looks");
    }
    /* a bit from one to 250 microseconds long: Trinamic's drivers take 9000 baud to about 750 kbaud */
    while ((len = tmc_take(&d->line, now, mcu->hz / 1000000, mcu->hz / 4000, msg, &end))) {
        d->read_waits = false;      /* a read followed by another datagram is not waited for */
        driver_datagram(d, msg, len, d->line.bt, end);
    }
    if (!listening) {
        return;
    }
    if (d->read_waits && now <= d->read_end + 16 * d->read_bt) {
        driver_answer(d, now);
    } else if (d->read_waits && tmc_trace) {
        fprintf(stderr, "tmc %d: the read of %02x not waited for\n", (int)(d - d->board->driver), d->read_reg);
    }
    d->read_waits = false;
    d->line.n = 0;                  /* what was not a datagram by now never will be */
}

static void driver_timer(void *opaque)
{
    Driver *d = opaque;
    BoardState *s = d->board;
    GD32State *mcu = pin_mcu(s, d->tx_pin);

    if (!d->nbits) {
        /*
         * The line was left high.  On one wire that is the end of a write (before a read the
         * chip lets go of the line); with a wire each way it ends every request.
         */
        driver_request(d, gd32_cycles(mcu), d->rx_pin != d->tx_pin);
        return;
    }
    if (d->sent >= d->nbits) {
        pin_set(s, d->rx_pin, d->rx_pin == d->tx_pin ? -1 : 1);     /* done: the line is high again */
        d->nbits = 0;
        return;
    }
    pin_set(s, d->rx_pin, d->bits[d->sent / 64] >> (d->sent % 64) & 1);
    d->sent++;
    timer_mod(d->timer, gd32_cycles_time(mcu, d->reply_at + d->sent * d->bit_cycles));
}

static void driver_pin(Driver *d, int level)
{
    GD32State *mcu = pin_mcu(d->board, d->tx_pin);
    TmcLine *l = &d->line;
    uint64_t now = gd32_cycles(mcu), bt = 0;

    if (d->nbits) {
        return;                                 /* we are answering */
    }
    if (level < 0) {
        driver_request(d, now, true);
        return;
    }
    if (level == 0 && l->n) {
        driver_request(d, now, false);          /* a fall may begin the next datagram: those before it are whole */
    }
    tmc_edge(l, now, level);
    if (!l->n) {
        return;                                 /* the line at rest */
    }
    /*
     * Whatever is whole by twelve bit times after the line last changed is taken then (the
     * chip gives up waiting for an answer after 64): this datagram's bit time once its sync
     * nibble is in, else the last one's, else that at the slowest rate used (9000 baud).  (Not
     * a "sync nibble" that begins with the firmware's glitch, far longer than any bit.)
     */
    if (l->n >= 5 && !l->level[0]) {
        bt = (l->at[4] - l->at[0]) / 4;
        bt = bt <= mcu->hz / 4000 ? bt : 0;
    }
    bt = bt ? bt : l->bt ? l->bt : mcu->hz / 9000;
    timer_mod(d->timer, gd32_cycles_time(mcu, now + 12 * bt));
}

/* a motor driven against the end of its travel: its driver's DIAG pin says "stalled" for a while */
static void driver_stall(Driver *d)
{
    pin_set(d->board, d->diag_pin, !d->diag_low);
    timer_mod(d->stall_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
}

static void driver_stall_end(void *opaque)
{
    Driver *d = opaque;

    pin_set(d->board, d->diag_pin, d->diag_low);
}

/*
 * A stepper driver on an SPI bus (Trinamic's TMC2240, as Klipper's tmc2240.py speaks to it; the
 * TMC2130 and TMC5160 speak the same way).  A datagram is 40 bits while the driver is selected:
 * the register's address, its top bit set to write, and four bytes of data.  What comes back
 * with it is the answer to the datagram BEFORE: a status byte, and the data of the register
 * that one read (or the data it wrote) - so Klipper reads a register by asking twice.
 * IOIN (0x04) has the chip's version in its top byte (0x40); DRV_STATUS (0x6f) says "standing
 * still".  A stall is told on the DIAG0 pin (driver_stall()), not here.
 */
#define TMC2240_IOIN    0x04

static uint8_t driver_spi_byte(Driver *d, uint8_t out)
{
    uint8_t back = d->spi_out[d->spi_n];

    d->spi_in[d->spi_n++] = out;
    if (d->spi_n == 5) {
        int reg = d->spi_in[0] & 0x7f;
        uint32_t v;

        d->spi_n = 0;
        if (d->spi_in[0] & 0x80) {
            d->reg[reg] = ldl_be_p(d->spi_in + 1);
        }
        v = d->reg[reg];
        if (reg == TMC2240_IOIN) {
            v = (uint32_t)d->version << 24;
        } else if (reg == DRV_STATUS) {
            v = 0x80000000 | (d->reg[0x10] & 0x1f) << 16;       /* standing still, the hold current */
        }
        d->spi_out[0] = 0x08;                   /* status: standing still, no error, no reset since */
        stl_be_p(d->spi_out + 1, v);
    }
    return back;
}

/*
 * ---- tool heads that each have a dock (the Snapmaker U1) ----
 * Four heads; each is in its dock at the back, on the carriage, or taken away by hand.  Nothing
 * in a dock moves: the carriage alone fetches a head and brings it back [u1-klipper
 * klippy/kinematics/extruder.py, _cmd_SWITCH_EXTRUDER; the figures are the configuration's]:
 *   fetching: empty, it goes to the dock's X, in along Y to the dock's depth (xy_park_position),
 *     then sideways by horizontal_move_x, which latches the head on, back by retract_x_dist, and out;
 *   bringing back: it goes in with the head at that last X, sideways back to the dock's X, which
 *     lets the head go, and out.
 * So here: the carriage "stands in" a dock once it has come in to within DOCK_SEAT_MM of the
 * dock's depth and was then within DOCK_ALIGN_MM of the X it should have had (the dock's X when
 * empty, the latched X with that dock's head); standing in it, sideways travel past the last
 * half of the retract distance latches (empty carriage, the head there) and travel back to within
 * half of it of the dock's X lets go.  A carriage that came in misaligned moves nothing - on a
 * real printer it would have struck the head or the dock; a jammed dock's latch (control
 * dockN=jam) does not change either way.  A head is only ever let go in its own dock.
 * The three sensors a head has, as Snapmaker's park_detector reads them: the dock's (a Hall sensor
 * on the hub board, the main chip's ADC) sees the head within DOCK_SENSE_MM of its dock; the
 * head's "active" input is its contact pins on the carriage's - on the carriage, or with the
 * carriage standing in its dock; its "grab valid" input is the latch.
 * NOT from a real printer: the three tolerances, and that latching is by travel alone.
 */
#define DOCK_SEAT_MM    0.5
#define DOCK_ALIGN_MM   1.0
#define DOCK_SENSE_MM   3.0

static bool head_sense(BoardState *s, int head, int sense)
{
    const typeof(s->d->dock) *k = &s->d->dock;
    World *w = s->w;
    bool on = w->tool_on == head + 1, out = w->head_out >> head & 1;

    switch (sense) {
    case SENSE_DOCK:                            /* the dock's sensor does not see its head */
        if (out || !on || head >= k->n) {
            return out;
        }
        return !(coordinate(s, AXIS_Y) >= k->y[head] - DOCK_SENSE_MM &&
                 fabs(coordinate(s, AXIS_X) - k->x[head] - k->latch[head] / 2) <= fabs(k->latch[head]) / 2 + DOCK_SENSE_MM);
    case SENSE_ACTIVE:
        return !out && (on || w->dock_in == head + 1);
    case SENSE_LATCHED:
        return !out && on;
    case SENSE_FILAMENT:
        return w->filament_out >> head & 1;
    default:
        return on;
    }
}

/* the carriage has moved (in the emulator of the chip that steps X and Y) */
static void docks_update(BoardState *s)
{
    const typeof(s->d->dock) *k = &s->d->dock;
    World *w = s->w;
    double x, y, was = s->dock_y_was;
    int i, in = w->dock_in - 1, on = w->tool_on - 1;

    if (!k->n) {
        return;
    }
    x = coordinate(s, AXIS_X);
    y = coordinate(s, AXIS_Y);
    s->dock_y_was = y;
    if (in >= 0 && y < k->y[in] - DOCK_SEAT_MM) {
        in = -1;                                /* drawn out of the dock */
    }
    for (i = 0; in < 0 && i < k->n; i++) {
        if (y >= k->y[i] - DOCK_SEAT_MM && was < k->y[i] - DOCK_SEAT_MM) {
            /* it comes in: empty at the dock's X to a head that is there, or with this dock's head at its latched X */
            double want = on == i ? k->x[i] + k->latch[i] - copysign(k->retract[i], k->latch[i]) : k->x[i];

            if ((on == i || (on < 0 && !(w->head_out >> i & 1))) && fabs(x - want) <= DOCK_ALIGN_MM) {
                in = i;
            } else if (fabs(x - k->x[i] - k->latch[i] / 2) <= fabs(k->latch[i]) / 2 + 3 * DOCK_ALIGN_MM) {
                fprintf(stderr, "docks: the carriage (%s) came into dock %d at X %.2f, not at %.2f: nothing latches\n",
                        on < 0 ? "empty" : "with a head", i, x, want);
            }
        }
    }
    if (in >= 0 && !(w->dock_jam >> in & 1)) {
        double u = (x - k->x[in]) * (k->latch[in] < 0 ? -1 : 1), full = fabs(k->latch[in]);

        if (on < 0 && !(w->head_out >> in & 1) && u >= full - k->retract[in] / 2) {
            on = in;                            /* latched on */
            fprintf(stderr, "docks: head %d latched onto the carriage\n", in);
        } else if (on == in && u <= k->retract[in] / 2) {
            on = -1;                            /* let go, into its dock */
            fprintf(stderr, "docks: head %d let go in its dock\n", in);
        }
    }
    if (w->dock_in != in + 1) {
        qatomic_set(&w->dock_in, in + 1);
    }
    if (w->tool_on != on + 1) {
        qatomic_set(&w->tool_on, on + 1);
    }
}

/*
 * The nozzles' coils (the Snapmaker U1; at32.c asks for the frequency at every measurement).
 * What the firmware does with them says what they are - a sensor of the nozzle TOUCHING, not of
 * the bed's nearness [u1-klipper klippy/extras/probe_inductance_coil.py, inductance_coil.py,
 * src/stm32/inductance_coil.c; printer.cfg, xyz_offset_calibration.cfg]:
 * - every probing move first takes the frequency of that moment as its rest and stops at a change
 *   of relative_trigger_freq (300 Hz) in EITHER direction (trigger_mode 1), with a z_offset of
 *   -0.05 mm on the first head: the nozzle is 0.05 mm INTO the bed when the coil says 300 Hz;
 * - the offsets between the four nozzles are found with the build plate taken off, in a round
 *   hole of the bed at X 13 Y 234.5: Z down in it, up by 0.7 mm, then sideways along Y from
 *   points 6 mm around its middle until the frequency changes - ten places on a circle, whose
 *   middle is the nozzle's own X and Y; nozzles are cleaned and cooled before, as for a probe
 *   that touches;
 * - the plate's presence: probing over that hole (X 13 Y 233) gives the same height as beside it
 *   (Y 220) with the plate on, and one deeper by more than 1.1 mm with it off.
 * So the model: the frequency is the coil's rest (the middle of the configuration's range) plus
 * hz_per_mm for every millimetre the nozzle is pressed against the plate, the bare bed, the
 * hole's bottom or its wall - 6000 Hz/mm, which is the configuration's 300 Hz at 0.05 mm.
 * MODELLED FROM THE DRIVER'S EXPECTATIONS, not measured on a printer: that the change is
 * proportional and upwards, the same sideways as down; the hole's radius and depth and the
 * plate's thickness (cfg.rs's guesses); no noise, no temperature drift, no sag of the plate over
 * the hole.  A head in its dock touches nothing.
 */
#define COIL_PRESS_MAX  1.0         /* mm: beyond this the frequency rises no further */
#define HOLE_WALL_MM    1.0         /* the hole's wall: this far beyond its radius the bed's top begins */

/* how far head `head`'s nozzle is pressed against something, mm (0: it is free); *clear: how far over the
   highest thing near it the nozzle is - the frequency cannot change before it has come down that far */
static double nozzle_press(BoardState *s, int head, double *clear)
{
    const typeof(s->d->dock) *k = &s->d->dock;
    World *w = s->w;
    double x, y, z, top = 0, floor, side = 1e3;

    *clear = 1e3;
    if (w->tool_on != head + 1) {
        return 0;
    }
    x = coordinate(s, AXIS_X) + w->head_off[head][0];
    y = coordinate(s, AXIS_Y) + w->head_off[head][1];
    z = height_beside(s, w->head_off[head][0], w->head_off[head][1]) + w->head_off[head][2];
    if (w->plate_off) {
        top = -k->plate;
    }
    floor = top;
    if (w->plate_off && k->hole[2] > 0) {
        double r = hypot(x - k->hole[0], y - k->hole[1]);

        if (r < k->hole[2] + HOLE_WALL_MM) {
            floor = top - k->hole[3];
            if (z < top) {                      /* down in the hole: its wall is beside the nozzle */
                side = k->hole[2] - r;
            }
        }
    }
    *clear = MAX(0, z - top);
    return MIN(MAX(0, floor - z) + MAX(0, -side), COIL_PRESS_MAX);
}

static int coil_of(BoardState *s, int mcu, int chip_pin)
{
    int i;

    for (i = 0; i < NPLACE; i++) {
        if (s->d->coil[i].pin == P(mcu, 'A', 0) + chip_pin - GD32_PIN('A', 0)) {
            return i;
        }
    }
    return -1;
}

static double board_count_hz(void *opaque, int chip_pin)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    int i = coil_of(s, l->index, chip_pin);
    double clear;

    return i < 0 ? 0 : s->d->coil[i].hz + s->d->dock.hz_per_mm * nozzle_press(s, s->d->coil[i].head, &clear);
}

/*
 * For how long (ns) that frequency cannot change: at32.c then leaves out the measurements in
 * between, which would all be the same - the firmware's sums are what they would have been, at a
 * fraction of the emulator's work.  A head in its dock: COIL_PARKED_NS (it must be fetched
 * first).  The one on the carriage: the time its nozzle needs to whatever is nearest under it at
 * the fastest Z can go, at most COIL_FREE_NS; touching or down in the calibration hole: 0.
 */
#define COIL_PARKED_NS  (20 * SCALE_MS)
#define COIL_FREE_NS    (5 * SCALE_MS)
#define COIL_Z_MM_S     40.0

static int64_t board_count_steady(void *opaque, int chip_pin)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    int i = coil_of(s, l->index, chip_pin);
    double clear;

    if (i < 0 || s->w->tool_on != s->d->coil[i].head + 1) {
        return COIL_PARKED_NS;
    }
    if (nozzle_press(s, s->d->coil[i].head, &clear) > 0) {
        return 0;
    }
    return MIN(COIL_FREE_NS, (int64_t)(clear / COIL_Z_MM_S * NANOSECONDS_PER_SECOND));
}

/* a byte on SPI bus `bus` of a chip: what the device selected there sends back with it (none: the line idles high) */
static uint8_t board_spi_bus_byte(void *opaque, int bus, uint8_t out)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    int i;

    for (i = 0; i < s->d->ndriver; i++) {
        Driver *d = &s->driver[i];

        if (d->cs_pin != NOPIN && d->cs_pin >> 8 == l->index && d->spi_bus == bus && !pin_get(s, d->cs_pin)) {
            return driver_spi_byte(d, out);
        }
    }
    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        if (a->timer && a->d->bus == bus && a->d->cs >> 8 == l->index && a->selected) {
            return accel_spi_byte(a, out);
        }
    }
    return 0xff;
}

/* ---- CR-Touch ---- */

/*
 * A BLTouch-type probe is told what to do by the width of servo pulses: 650 us pin down,
 * 1475 us pin up, 1160 us "touch mode", 2190 us reset.  Its signal: with the pin down it is
 * low until the pin is pushed in; in touch mode it is then high for as long as the pin is in
 * (and whenever the pin is up), otherwise it gives a 10 ms pulse and pulls the pin up.
 */
static void touch_update(BoardState *s)
{
    World *w = s->w;

    pin_set(s, s->d->touch_signal, w->touch_mode ? !w->touch_down || w->touch_hit : w->touch_hit);
    board_notify(s, s->d->touch_signal);        /* the signal may be another emulator's pin (the Z motor's is not the probe's chip) */
    board_slow(s, SLOW_PROBE, w->touch_down && s->d->touch_signal >> 8 != s->axis[AXIS_Z].step_pin >> 8,
               w->touch_down ? "the probe's pin is out" : "the probe's pin is in");
}

static void touch_pulse_end(void *opaque)
{
    BoardState *s = opaque;

    if (!s->w->touch_mode) {
        s->w->touch_hit = false;
        touch_update(s);
    }
}

static void touch_check(BoardState *s)
{
    bool pushed = nozzle_height(s) <= TOUCH_Z;

    if (!s->w->touch_down || s->d->touch_signal == NOPIN) {
        return;
    }
    if (s->w->touch_mode) {                        /* the signal follows the pin: it drops out again when lifted */
        if (s->w->touch_hit != pushed) {
            s->w->touch_hit = pushed;
            touch_update(s);
        }
    } else if (pushed && !s->w->touch_hit) {
        s->w->touch_hit = true;
        s->w->touch_down = false;
        timer_mod(s->touch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        touch_update(s);
    }
}

static void touch_control(BoardState *s, int level)
{
    GD32State *mcu = pin_mcu(s, s->d->touch_control);
    uint64_t now = gd32_cycles(mcu);
    unsigned us;

    if (level > 0) {
        s->touch_rise = now;
        return;
    }
    us = (now - s->touch_rise) / (mcu->hz / 1000000);
    if (us > 550 && us < 750) {                 /* pin down */
        s->w->touch_down = true;
        s->w->touch_mode = s->w->touch_hit = false;
    } else if (us > 1375 && us < 1575) {        /* pin up */
        s->w->touch_down = s->w->touch_mode = s->w->touch_hit = false;
    } else if (us > 1060 && us < 1260) {        /* touch mode */
        s->w->touch_mode = true;
    } else if (us > 2090 && us < 2290) {        /* reset */
        s->w->touch_mode = s->w->touch_hit = false;
    } else {
        return;
    }
    touch_update(s);
    touch_check(s);
}

/* ---- the strain gauges' converters ---- */

/*
 * HX711: the data line goes low when a conversion is ready; 24 clock pulses bring it out,
 * top bit first, and one to three more choose the next conversion's input.  Then the line is
 * high until the next conversion, 1/80 s on.
 *
 * One gauge (the KE) carries the nozzle and reads all of the force.  Several (the K1) sit
 * under the bed and share it by how near the nozzle is to each.
 */
static void gauge_ready(void *opaque)
{
    Gauge *g = opaque;
    BoardState *s = g->board;
    const BoardDesc *d = s->d;
    double height = nozzle_height(s), share = 1;
    int32_t v = GAUGE_REST;

    s->gauge_noise = s->gauge_noise * 1103515245 + 12345;
    v += (int)(s->gauge_noise >> 16 & 63) - 32;
    if (d->ngauge > 1) {
        double gx[NGAUGE], gy[NGAUGE];
        int i;

        for (i = 0; i < d->ngauge; i++) {
            gx[i] = d->gauge[i].x;
            gy[i] = d->gauge[i].y;
        }
        share = gauge_share(d->ngauge, gx, gy, g->index, coordinate(s, AXIS_X), coordinate(s, AXIS_Y));
    }
    if (height < 0) {
        v += -height * d->gauge_per_mm * share;
    }
    if (d->ngauge > 1 && s->w->bed_load) {
        double gx[NGAUGE], gy[NGAUGE];
        int i;

        for (i = 0; i < d->ngauge; i++) {
            gx[i] = d->gauge[i].x;
            gy[i] = d->gauge[i].y;
        }
        v += s->w->bed_load * GAUGE_PER_GRAM * gauge_share(d->ngauge, gx, gy, g->index, d->bed_size[0] / 2, d->bed_size[1] / 2);
    }
    if (d->wiper_reach > 0 && d->ngauge == 1) {
        /* the nozzle dragged through the wiping strip (the K2's PRES_CHECK wants to see that) */
        double x = coordinate(s, AXIS_X), off = fabs(coordinate(s, AXIS_Y) - d->wiper_y);

        if (x >= d->wiper_x[0] && x <= d->wiper_x[1] && off < d->wiper_reach) {
            v += d->wiper_counts * (1 - off / d->wiper_reach);
        }
    }
    if (d->ngauge > 1) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        double dt = (now - g->z_at) / 1e9;

        if (g->z_at && dt < 0.1) {
            v += -(height - 2 * g->z[0] + g->z[1]) / (dt * dt) * GAUGE_BED_INERTIA;
        } else {
            g->z[0] = height;
        }
        g->z[1] = g->z[0];
        g->z[0] = height;
        g->z_at = now;
    }
    if (d->gauge[g->index].cs1237) {
        if (g->bit && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - g->last_clock < 300 * SCALE_US) {
            /* in the middle of being read: this conversion is ready a moment later */
            timer_mod(g->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
            return;
        }
        g->ready = true;
        g->value = v & 0xffffff;
        g->bit = 0;
        pin_set(s, d->gauge[g->index].data_pin, 0);
        return;
    }
    g->value = v & 0xffffff;
    pin_set(s, d->gauge[g->index].data_pin, hx711_ready(&g->hx, v));
}

/*
 * A CS1237 (the Hi's nozzle sensor, read by the tool head's chip for Creality's prtouch_v3;
 * ~/scribbler-work/src/hi-prtouch-v3.md has what the firmware does with it, pulse by pulse).
 * As the HX711: "ready" is the data line low; 24 bits on rising clock edges, top bit first.
 * Three more pulses end the read: the line is high until the next conversion, 1/1280 s on -
 * the chip's firmware has no clock of its own for this, the line is its sample clock.
 * If pulses go on, it is an access to the configuration register: pulses 30 to 36 take a
 * command from the chip, a bit at each falling edge (0x65 write, 0x56 read), 37 turns the
 * line round, 38 to 45 are the register's 8 bits - written, or read (set at the rising edge
 * and held: the firmware looks after the falling one) - and the 46th ends it.  The firmware
 * writes its setting and reads it until it comes back the same, at every start of a probing.
 */
#define CS1237_HZ   1280

static void gauge_clock_cs1237(Gauge *g, int level)
{
    BoardState *s = g->board;
    int data = s->d->gauge[g->index].data_pin;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (level <= 0) {
        /* falling: the chip's bits are taken */
        if (g->bit >= 30 && g->bit <= 36) {
            g->command = g->command << 1 | (g->from_chip > 0);
        } else if (g->bit >= 38 && g->bit <= 45 && g->command == 0x65) {
            g->shift = g->shift << 1 | (g->from_chip > 0);
        }
        return;
    }
    if (g->bit && now - g->last_clock > SCALE_MS) {
        g->bit = 0;                             /* a read given up half way */
    }
    g->last_clock = now;
    g->bit++;
    if (g->bit <= 24) {
        pin_set(s, data, g->value >> (24 - g->bit) & 1);
    } else if (g->bit <= 27) {
        pin_set(s, data, 1);
        if (g->bit == 27) {
            g->ready = false;
            g->command = g->shift = 0;
            if (!timer_pending(g->timer)) {
                timer_mod(g->timer, now + NANOSECONDS_PER_SECOND / CS1237_HZ);
            }
        }
    } else if (g->bit >= 38 && g->bit <= 45 && g->command == 0x56) {
        pin_set(s, data, g->config >> (45 - g->bit) & 1);
    } else if (g->bit >= 46) {
        if (g->command == 0x65) {
            g->config = g->shift;
        }
        pin_set(s, data, 1);
        g->bit = 0;
    }
}

static void gauge_clock(Gauge *g, int level)
{
    BoardState *s = g->board;
    int data = s->d->gauge[g->index].data_pin;

    if (s->d->gauge[g->index].cs1237) {
        gauge_clock_cs1237(g, level);
        return;
    }
    if (level > 0 && !g->hx.converting) {
        pin_set(s, data, hx711_rise(&g->hx));
        if (g->hx.converting) {
            timer_mod(g->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / GAUGE_HZ);
        }
    }
}

/* ---- fans ---- */

/*
 * A fan's speed signal is a square wave, two pulses a turn, for as long as the fan runs.  It
 * is driven with pulses of its own (the speed setting), so "runs" is: was driven within the
 * last tenth of a second.
 *   The tick runs only while a fan whose signal is on this chip runs (fan_wanted()), and is
 * started again by its drive (board_pin_out()): a chip's emulator whose fans stand still is not
 * woken 320 times a second for nothing - each wake of an idle chip costs the host tens of
 * microseconds (the Snapmaker U1's five chips, 2026-12).
 */
#define FAN_TICK_NS     (NANOSECONDS_PER_SECOND * 60 / (FAN_RPM * 4))

static bool fan_wanted(BoardState *s, int64_t now)
{
    int i;

    for (i = 0; i < NFAN; i++) {
        if (s->d->fan[i].tach != NOPIN && pin_here(s, s->d->fan[i].tach) &&
            (s->fan_high[i] || now - s->fan_on_at[i] < 100 * SCALE_MS)) {
            return true;
        }
    }
    return false;
}

static void fan_tick(void *opaque)
{
    BoardState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    for (i = 0; i < NFAN; i++) {
        if (s->d->fan[i].tach == NOPIN) {
            continue;
        }
        if (!pin_here(s, s->d->fan[i].tach)) {
            continue;
        }
        if ((s->fan_high[i] || now - s->fan_on_at[i] < 100 * SCALE_MS) && !(s->w->fan_blocked >> i & 1)) {
            if (s->d->fan[i].tach_ticks > 1 && ++s->fan_tick_n[i] % s->d->fan[i].tach_ticks) {
                continue;                       /* fewer pulses a turn: not at every tick */
            }
            s->fan_tach[i] = !s->fan_tach[i];
            pin_set(s, s->d->fan[i].tach, s->fan_tach[i]);
            qatomic_or(&s->w->fan_run, 1 << i);
        } else {
            qatomic_and(&s->w->fan_run, ~(1 << i));
        }
    }
    if (fan_wanted(s, now)) {
        timer_mod(s->fan_timer, now + FAN_TICK_NS);
    }
}

/* ---- accelerometers ---- */

static void accel_slow(Accel *a, bool slow, const char *why);

/* nanoseconds from one measurement to the next; 0: it does not measure by itself */
static double lsm_rate(int code)
{
    static const double hz[11] = { 0, 12.5, 26, 52, 104, 208, 417, 833, 1667, 3333, 6667 };

    return code < 11 ? hz[code] : 0;
}

static int accel_period(Accel *a)
{
    if (a->d->lsm6dso) {
        /* the faster of the two sensors' queueing rates; nothing while the queue is off */
        double hz = MAX(lsm_rate(a->reg[LSM_FIFO_CTRL3] & 15), lsm_rate(a->reg[LSM_FIFO_CTRL3] >> 4));

        return hz > 0 && (a->reg[LSM_FIFO_CTRL4] & 7) ? NANOSECONDS_PER_SECOND / hz : 0;
    }
    if (a->d->lis2dw) {
        int odr = a->reg[LIS_CTRL1] >> 4, mode = a->reg[LIS_CTRL1] >> 2 & 3;
        double hz = odr < 2 ? 12.5 * odr : 12.5 * (1 << (MIN(odr, 9) - 2));

        if (mode == 0) {                        /* low power: 200 a second at most, and 1.6 for the slowest */
            hz = odr == 1 ? 1.6 : MIN(hz, 200);
        }
        return mode < 2 && hz > 0 ? NANOSECONDS_PER_SECOND / hz : 0;    /* mode 2: one measurement when asked */
    } else {
        int rate = a->reg[0x2c] & 15;

        return NANOSECONDS_PER_SECOND / 3200 << (15 - MAX(rate, 6));
    }
}

/* what the chip's three axes read for these accelerations along the printer's, mm/s^2 */
static void accel_counts(Accel *a, const double *acc, int16_t *e)
{
    static const int lsm_range[4] = { 1, 8, 2, 4 };
    bool lis = a->d->lis2dw, lsm = a->d->lsm6dso;
    double lsb = lsm ? LSM_LSB_2G * lsm_range[a->reg[LSM_CTRL1_XL] >> 2 & 3] :
                 lis ? LIS_LSB_2G * (1 << (a->reg[LIS_CTRL6] >> 4 & 3)) : ACCEL_LSB;
    int top = lsm ? 32767 : lis ? 8191 : 4095, i;

    for (i = 0; i < 3; i++) {
        int m = a->d->map[i], n;

        a->noise = a->noise * 1103515245 + 12345;
        n = lrint(acc[abs(m) - 1] / lsb * (m < 0 ? -1 : 1)) + (int)(a->noise >> 16 & 3) - 1;
        n = MAX(-top, MIN(top, n));
        e[i] = lis ? n * 4 : n;                 /* the LIS2DW's 14 bits are the top ones of 16 */
    }
}

/* where the thing it is screwed to is, in X (0) or Y (1): the carriage - or, in a tool head that has a dock
   and is not on the carriage, that dock, which does not move */
static double accel_at(Accel *a, int i)
{
    BoardState *s = a->board;
    int head = a->d->head;

    if (head >= 0 && head < s->d->dock.n && s->w->tool_on != head + 1) {
        return i ? s->d->dock.y[head] : s->d->dock.x[head] + s->d->dock.latch[head];
    }
    return coordinate(s, i);
}

/* measuring starts: from rest, where the belts hold the head and the bed */
static void accel_start(Accel *a)
{
    a->unread = 0;
    a->x[0] = a->was[0][0] = a->was[0][1] = accel_at(a, AXIS_X);
    a->x[1] = a->was[1][0] = a->was[1][1] = accel_at(a, AXIS_Y);
    a->v[0] = a->v[1] = 0;
    a->knock[0] = a->knock[1] = 0;
    a->head = a->count = 0;
    a->lost = false;
    a->due[0] = a->due[1] = 0;
    timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + accel_period(a));
}

/* an LSM6DSO queues a word; full (512 words, or the fill level if the queue is held to that): the oldest is lost */
static void lsm_queue(Accel *a, int tag, const int16_t *v)
{
    int level = a->reg[LSM_FIFO_CTRL1] | (a->reg[LSM_FIFO_CTRL2] & 1) << 8;
    int room = (a->reg[LSM_FIFO_CTRL2] & 0x80) && level ? level : LSM_WORDS;
    typeof(a->words[0]) *w;

    while (a->word_count >= room) {
        a->word_head = (a->word_head + 1) % LSM_WORDS;
        a->word_count--;
        a->lost = true;
    }
    w = &a->words[(a->word_head + a->word_count++) % LSM_WORDS];
    w->tag = tag << 3;
    memcpy(w->v, v, sizeof(w->v));
}

/*
 * The knock of the carriage meeting the frame.  The spring above is the belt between motor and
 * head: it says how the head shakes when the motors shake it.  Against the frame the head is
 * stopped by the frame itself, which is far stiffer: it goes from its speed to rest within a
 * millisecond, and rings.  Taken as a damped oscillation at KNOCK_HZ that starts with the
 * head's speed: v * w * exp(-d w t) * sin(w t) against the travel - some 7 g at 40 mm/s.
 * (What a real K3's frame does is not known; Creality's homing by this knock wants more than
 * 0.8 g within the 10 to 20 ms before the motor is found stalled, and silence before.)
 * Seen here by the head's coordinate arriving at the end of travel and staying.
 */
#define KNOCK_HZ        300.0
#define KNOCK_DAMPING   0.15

static double accel_knock(Accel *a, int i, double dt)
{
    BoardState *s = a->board;
    const BoardDesc *d = s->d;
    double c = accel_at(a, i), w = 2 * M_PI * KNOCK_HZ, out = 0;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* (the end of travel to within a microstep or so: the head's place is kept in the motors' steps) */
    if (d->sensorless && !a->knock[i] && fabs(c - a->was[i][0]) > 1e-9 &&
        (fabs(c - d->travel[i][0]) < 0.005 || fabs(c - d->travel[i][1]) < 0.005 ||
         (i == 0 && fabs(c - d->xstop) < 0.005 && coordinate(s, AXIS_Y) > d->xstop_y[0] && coordinate(s, AXIS_Y) < d->xstop_y[1]))) {
        /* arrived: with the speed of the measurement before this one (this one's way was cut short) */
        double v = (a->was[i][0] - a->was[i][1]) / dt;

        if (fabs(v) > 1) {
            a->knock[i] = v;
            a->knock_at[i] = now;
        }
    }
    if (a->knock[i]) {
        double t = (now - a->knock_at[i]) / 1e9 + dt / 2;

        out = -a->knock[i] * w * exp(-KNOCK_DAMPING * w * t) * sin(w * t);
        if (t > 0.1) {
            a->knock[i] = 0;
        }
    }
    a->was[i][1] = a->was[i][0];
    a->was[i][0] = c;
    return out;
}

static void accel_sample(void *opaque)
{
    Accel *a = opaque;
    BoardState *s = a->board;
    int period = accel_period(a), i;
    double dt = period / 1e9, acc[3] = { 0, 0, 9806.65 };

    if (!period) {
        return;
    }
    for (i = 0; i < 2; i++) {
        double w = 2 * M_PI * accel_hz[i];

        if (!a->d->feels[i]) {
            continue;
        }
        acc[i] = w * w * (accel_at(a, i) - a->x[i]) - 2 * ACCEL_DAMPING * w * a->v[i];
        a->v[i] += acc[i] * dt;
        a->x[i] += a->v[i] * dt;
        acc[i] += accel_knock(a, i, dt);
    }
    if (a->d->lsm6dso) {
        /* each sensor's word at its own rate: the gyroscope's first, then the accelerometer's */
        double hz = 1e9 / period;
        int16_t v[3];

        a->due[1] += lsm_rate(a->reg[LSM_FIFO_CTRL3] >> 4) / hz;
        if (a->due[1] >= 0.999) {
            a->due[1] -= 1;
            for (i = 0; i < 3; i++) {
                a->noise = a->noise * 1103515245 + 12345;
                v[i] = (int)(a->noise >> 16 & 7) - 3;
            }
            lsm_queue(a, 1, v);
        }
        a->due[0] += lsm_rate(a->reg[LSM_FIFO_CTRL3] & 15) / hz;
        if (a->due[0] >= 0.999) {
            a->due[0] -= 1;
            accel_counts(a, acc, v);
            lsm_queue(a, 2, v);
            if (scribbler_getenv("ACCEL_DEBUG")) {
                fprintf(stderr, "accel %.6f head %.4f %.4f counts %d %d %d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
                        coordinate(s, AXIS_X), coordinate(s, AXIS_Y), v[0], v[1], v[2]);
            }
        }
        timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period);
        return;
    }
    if (a->count == ACCEL_FIFO) {               /* full: the oldest is lost */
        a->head = (a->head + 1) % ACCEL_FIFO;
        a->count--;
        a->lost = true;
        if (++a->unread * dt > 1) {
            accel_slow(a, false, "nobody reads");
        }
    }
    accel_counts(a, acc, a->fifo[(a->head + a->count++) % ACCEL_FIFO]);
    a->fresh = true;
    timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period);
}

/*
 * Time passes slower for all the printer's emulators (the SoC's too) while the simulated
 * printer does something that Klipper on the emulated SoC cannot keep up with at full speed:
 * - an accelerometer measures: the head shaken at up to 133 Hz, every step computed in
 *   Python, 3200 measurements a second coming in (it ends in "Move queue overflow");
 * - a CR-Touch's pin is out and the probe is on another chip than the Z motor: Klipper
 *   then has 25 ms to pass each chip's "still homing" on to the other, and the emulated
 *   SoC now and then takes 14 ("Communication timeout during homing z").
 *   Half speed was not enough for that: the reports are then further apart as well, and
 *   what is left for the SoC to be late by grows from 13 to 20 ms only; it was late by 19.
 * SCRIBBLER_BUSY_SLOW is the factor for the first, SCRIBBLER_PROBE_SLOW for the second; 1, and
 * neither given, leaves time alone.  Both were needed (2 and 3) until the SoC's emulator got
 * its indexed TLB lookup; since 2026-12-01 neither is set by default anywhere: time slows
 * by itself as far as the board needs (cpu-timers.c: its processors busy; kw_*: Klipper's
 * deadlines).  They stay as floors for a computer slower than that can make up for, and so
 * does SCRIBBLER_IMU_SLOW (the K3's LSM6DSO; 3 until 2026-12-01, now 1 unless given: the deadline
 * of its homing by the knock is watched, lsm_arm_pct()).  With both at once the larger counts.  Every
 * change is reported on the emulator's stderr.
 */
static int slow_factor_pct(const char *name, int otherwise)
{
    const char *env = scribbler_getenv(name);

    return env && atof(env) >= 1 ? atof(env) * 100 + 0.5 : otherwise;
}

/* the largest of the factors anything asks for is the one in force, for all of the printer's emulators */
static int board_slow_apply(BoardState *s)
{
    int32_t now = qatomic_read(&s->w->slow);
    int pct = MAX(now & SLOW_ACCEL_ANY ? (s->d->accel[0].lsm6dso ? slow_factor_pct("IMU_SLOW", 100) : slow_factor_pct("BUSY_SLOW", 100)) : 0,
                  now & SLOW_PROBE ? slow_factor_pct("PROBE_SLOW", 100) : 0);

    pct = MAX(pct, qatomic_read(&s->w->lag_pct));
    cpu_clock_set_slow(pct > 100 ? pct : 0);
    return pct;
}

static void board_slow(BoardState *s, int reason, bool on, const char *why)
{
    int32_t old = on ? qatomic_fetch_or(&s->w->slow, reason) : qatomic_fetch_and(&s->w->slow, ~reason);
    int pct;

    if (!!(old & reason) == on) {
        return;
    }
    pct = board_slow_apply(s);
    fprintf(stderr, "%s at %.3f s: %s; time now passes at 1/%.3g\n", reason & SLOW_ACCEL_ANY ? "accelerometer" : "probe",
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, why, MAX(pct, 100) / 100.0);
}

/*
 * The mains, as the Snapmaker U1's firmware watches them for its power-loss recovery
 * (u1-klipper src/stm32/power_loss_check.c).  The mainboard's chip has a signal from the power
 * supply on a timer's capture input (PB7, TMR4 channel 2, both edges; the timer counts 0.1 ms
 * and every edge sets it back to 0): with no edge for power_loss_trigger_time (25 ms) the timer
 * runs over, and once a print is on the chip saves the steppers' places to its flash, pulls its
 * outputs to their safe levels and tells Klipper, which stops ("mcu: Power loss triggered").
 * From the two times between edges it also tells 110 V from 230 V mains (high for more than
 * duty_threshold, 0.6, of the period: 230 V) for the bed's PID.  Each tool head's chip looks at
 * a line of its own every 2 ms (PB8): high twice running is power lost.
 *   What the circuit is nobody has published.  Assumed: a detector across the rectified mains,
 * so two pulses a mains cycle - 100 Hz at 50 Hz mains - high for 0.7 of the period, which the
 * firmware reads as 230 V; and the heads' lines low while there is power.  control mains=off
 * cuts it: the signal stays low with no more edges, and the heads' lines go high; =on.
 */
static void mains_tick(void *opaque)
{
    BoardState *s = opaque;
    const typeof(s->d->mains) *m = &s->d->mains;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), period = NANOSECONDS_PER_SECOND / m->hz;

    if (s->w->mains_off && !s->mains_high) {
        timer_mod(s->mains_timer, now + SCALE_MS);      /* nothing comes; looked at again for =on */
        return;
    }
    s->mains_high = !s->mains_high;
    pin_set(s, m->pin, s->mains_high);
    gd32_capture(pin_mcu(s, m->pin), m->pin & 0xff);
    timer_mod(s->mains_timer, now + llround(period * (s->mains_high ? m->high : 1 - m->high)));    /* (whole ms stay whole) */
}

/* the tool heads' "power lost" lines, each in its own chip's emulator */
static void mains_lines(BoardState *s)
{
    int i, lost = s->w->mains_off != 0;

    if (s->d && lost != s->mains_lost) {
        s->mains_lost = lost;
        for (i = 0; i < NPLACE; i++) {
            pin_set(s, s->d->mains.lost[i], lost);
        }
    }
}

/*
 * The feeders' wheels (the Snapmaker U1's [filament_feed left/right], two channels each).  The
 * filament of each tool head runs over two small wheels in its feeder, each with a sensor that
 * gives 6 pulses a turn (31.4 mm of filament), counted by the mainboard's chip.  The firmware
 * reads them while it loads - "did the extruder take the filament: 20 mm fed, at least 2 pulses"
 * - and against the feeder's motor.  Here the filament is always in the head (the heads'
 * filament sensors say so unless control filamentN=out), so the wheels turn as that head's
 * extruder moves it, both alike.  The feeder's own motor, its speed signal and the port's
 * sensor are not simulated (the port reads "filament in").
 */
static void feeder_wheels(BoardState *s)
{
    const BoardDesc *d = s->d;
    int i, n;

    for (i = 0; d && i < d->nfeeder; i++) {
        double mm = s->w->fpos[d->feeder[i].head] / s->axis[AXIS_E].steps_per_mm;
        int level = (int64_t)floor(mm / d->feeder[i].mm) & 1;

        if (level != s->wheel_told[i]) {
            s->wheel_told[i] = level;
            for (n = 0; n < 2; n++) {
                pin_set(s, d->feeder[i].wheel[n], level);
            }
        }
    }
}

/*
 * Keeping the chips' emulators together.  Each keeps to the host's time by itself, and on a
 * busy host one falls behind - the tool head's first, it computes all the time - and then
 * runs to catch up.  Klipper, which reckons each chip's clock from the SoC's, sees that
 * chip's clock bend, and a print ends in "Internal error in MCU 'nozzle_mcu' stepcompress"
 * (a step before the last one).  So every chip's emulator says each millisecond how far
 * behind it is, and the first chip's slows time for all of the printer's emulators, the
 * SoC's too, by as much as the one furthest behind needs: while one is more than 1.5 ms
 * behind, 3 % slower every millisecond, at most SCRIBBLER_LAG_SLOW times (20; 1: never); once
 * all are within half a millisecond, 2 % faster every millisecond.  Klipper sees none of
 * it: all its clocks slow as one.
 *   The factor must be free to go as high as it takes.  With at most 4 and a host busier
 * than that could make up for, a chip was 1.9 s behind when the host had time again - and
 * ran to catch up, which bent its clock just as falling behind does.
 */
#define LAG_TICK_NS     SCALE_MS
#define LAG_FREE_US     1500
/*
 * The next whole millisecond of the machine's time after `now`.  The emulator's own timers that
 * run every millisecond or every few (lag_tick(), kw_tick() at rest, motion_report()) are kept
 * on that grid so that they come due together: an idle chip is then woken once a millisecond
 * for all of them, not once for each (each wake costs the host tens of microseconds).
 */
#define MS_GRID_NEXT(now)   ((now) - (now) % SCALE_MS + SCALE_MS)
#define LAG_CLOSE_US    500
#define LAG_GONE_TICKS  500

static void lag_tick(void *opaque)
{
    BoardState *s = opaque;
    World *w = s->w;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t lag = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT) - now) / 1000;
    int i;

    w->lag_us[s->chip] = MAX(lag, 0);
    w->lag_seq[s->chip]++;
    probe_descent_rest(s, now);
    ap_descent_rest(s, now);
    mains_lines(s);
    feeder_wheels(s);
    if (s->chip == 0) {
        int max_pct = slow_factor_pct("LAG_SLOW", 2000), worst = 0, worst_chip = 0, want, cur = MAX(w->lag_pct, 100);

        for (i = 0; i < s->d->nmcu; i++) {
            uint32_t seq = w->lag_seq[i];

            s->lag_quiet[i] = seq == s->lag_seen[i] ? s->lag_quiet[i] + 1 : 0;
            s->lag_seen[i] = seq;
            if (s->lag_quiet[i] < LAG_GONE_TICKS && w->lag_us[i] > worst) {
                worst = w->lag_us[i];
                worst_chip = i;
            }
        }
        want = worst > LAG_FREE_US ? MIN(max_pct, cur + cur * 3 / 100 + 1) :
               worst < LAG_CLOSE_US ? MAX(100, cur - cur * 2 / 100 - 1) : cur;
        if (want != cur) {
            qatomic_set(&w->lag_pct, want > 100 ? want : 0);
            board_slow_apply(s);
            if (cur <= 100) {
                s->lag_since = now;
                s->lag_peak_pct = s->lag_peak_us = 0;
            }
            if (want > s->lag_peak_pct) {
                s->lag_peak_pct = want;
                s->lag_worst = worst_chip;
            }
            s->lag_peak_us = MAX(s->lag_peak_us, worst);
            if (want <= 100) {
                fprintf(stderr, "lag at %.3f s: %s was up to %.1f ms behind; time passed at down to 1/%.3g for %.2f s\n",
                        now / 1e9, s->d->mcu_name[s->lag_worst], s->lag_peak_us / 1e3, s->lag_peak_pct / 100.0,
                        (now - s->lag_since) / 1e9);
            }
        }
    }
    timer_mod(s->lag_timer, MS_GRID_NEXT(now));
}

/*
 * Klipper's deadlines (kw_*, above): the dictionary unpacked when the chip has sent all of it,
 * and every millisecond of the chip's time - more often as a deadline comes near - the factor
 * this chip asks for (ScribblerClock.chip_pct, through cpu_clock_ask_slow()).  Each episode is a
 * line on the emulator's stderr, as lag's are.
 */
static void kw_dictionary(BoardState *s)
{
    KWatch *k = &s->kw;
    static const char *const groups[] = { "commands", "responses", "output" };
    uLongf size = 1 << 20;
    g_autofree char *text = g_malloc(size + 1);
    QObject *o;
    QDict *d, *config;
    int g;

    k->zdone = false;
    if (uncompress((Bytef *)text, &size, k->zdict, k->zlen) != Z_OK) {
        return;
    }
    text[size] = 0;
    o = qobject_from_json(text, NULL);
    d = qobject_to(QDict, o);
    if (!d) {
        qobject_unref(o);
        return;
    }
    for (g = 0; g < 3; g++) {
        QDict *group = qdict_get_qdict(d, groups[g]);
        const QDictEntry *e;

        for (e = group ? qdict_first(group) : NULL; e; e = qdict_next(group, e)) {
            QNum *id = qobject_to(QNum, qdict_entry_value(e));
            int64_t v;

            if (id && qnum_get_try_int(id, &v)) {
                kw_format(k, g == 0, v, qdict_entry_key(e));
            }
        }
    }
    config = qdict_get_qdict(d, "config");
    if (config && qdict_haskey(config, "CLOCK_FREQ")) {
        QObject *f = qdict_get(config, "CLOCK_FREQ");

        k->freq = qobject_type(f) == QTYPE_QNUM ? qnum_get_double(qobject_to(QNum, f)) : atof(qdict_get_try_str(config, "CLOCK_FREQ") ?: "0");
    }
    k->known = k->freq > 0;
    qobject_unref(d);
    if (k->known) {
        qatomic_or(&cpu_clock_shared()->klipper, 1 << s->chip);
    }
}

static void board_line_bytes(void *board, bool to_chip, const uint8_t *buf, int size)
{
    BoardState *s = ((McuLink *)board)->board;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->kw.lag_us = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT) - now) / 1000;
    kw_bytes(&s->kw, !to_chip, buf, size, now);
    if (s->kw.zdone) {
        kw_dictionary(s);
    }
}

/* some chip of the printer asks for time to pass slower, for a deadline of Klipper's */
static bool kw_late(void)
{
    const ScribblerClock *c = cpu_clock_shared();
    int i;

    for (i = 0; i < SCRIBBLER_CLOCK_CHIPS; i++) {
        if (qatomic_read(&c->chip_pct[i]) > 100) {
            return true;
        }
    }
    return false;
}

/*
 * The K3's homing by the knock (imu_home_collision) has a deadline of Creality's own, not a
 * trsync: the tool head's LSM6DSO is set up - some fifty register transfers, each a round
 * trip between Klipper on the board and the chip - while the axis is already backing off for
 * its second approach, and the mainboard must be told to watch the steps before the axis has
 * gone LSM_ARM_MM (its firmware counts 8 mm from where the axis is when told, and the way back
 * is 10).  Told later, the recording never begins and the homing falls back on its default
 * correction after 3 s.  The transfers are round trips, not work: a busy board does not show
 * it.  So from the first word spoken to the chip (lsm_talked_to()) the way the head has gone
 * is the deadline, as kw_want_pct() reckons a trsync's: the way it was given over the way
 * left - 1 at the start, 2 at half of it, as slow as allowed at the end - until it is
 * measuring, or the way is gone (told in time or not, slowing can no longer help).  Until
 * 2026-12-01 time ran at a third throughout (SCRIBBLER_IMU_SLOW, now a floor that is 1 unless set).
 */
#define LSM_ARM_MM      2.0

static int lsm_arm_pct(BoardState *s, int64_t now, int max_pct)
{
    int i, pct = 100;

    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        if (!a->arm_watch) {
            continue;
        }
        a->arm_moved = hypot(coordinate(s, AXIS_X) - a->arm_x, coordinate(s, AXIS_Y) - a->arm_y);
        if (a->on || a->arm_moved >= LSM_ARM_MM) {
            a->arm_watch = false;
            if (a->arm_peak_pct > 100) {
                fprintf(stderr, "accelerometer set up at %.3f s: the head had gone %.2f mm (%s); time passed at down to 1/%.3g for %.2f s\n",
                        now / 1e9, MIN(a->arm_moved, 99.0), a->on ? "measuring" : "the way was gone",
                        a->arm_peak_pct / 100.0, (now - a->arm_since) / 1e9);
            }
            continue;
        }
        a->arm_peak_pct = MAX(a->arm_peak_pct, kw_want_pct((LSM_ARM_MM - a->arm_moved) * 1e6, LSM_ARM_MM * 1e6, max_pct));
        pct = MAX(pct, kw_want_pct((LSM_ARM_MM - a->arm_moved) * 1e6, LSM_ARM_MM * 1e6, max_pct));
    }
    return pct;
}

/*
 * Another chip's emulator stalled.  The host stops a whole emulator now and then - descheduled,
 * or its memory being swapped back in: seen once for 167 ms on the K1C's mainboard chip during
 * a probe, while the bed chip's trsync waited for it ("Communication timeout during homing").
 * Lag (lag_tick()) cannot see it in time - it is reckoned in chip 0's emulator, which may be the
 * stalled one, and only once the stalled one runs again - and the deadline guard (kw_*) only
 * rises in the last milliseconds of a span.  So each chip's emulator has a thread of its own
 * that writes the host's time into the world every millisecond (stall_beat: a thread, not a
 * timer of the main loop, which a chip bit-banging its drivers' lines keeps waiting for tens
 * of milliseconds - those are not stalls), and every one watches the others' beats: one
 * silent for STALL_NS asks for the most at once, until it beats again and has caught up -
 * its own lag report, made after it ran again, within LAG_FREE_US (at most STALL_CATCH_NS) -
 * and then lets go as lag does (kw_tick(): 2 % a millisecond, no hold).  Only while Klipper
 * runs; a chip silent for 2 s is taken to be gone (switched off), not stalled.
 * SCRIBBLER_STALL_WATCH=0 switches it off; =2 has it watch without Klipper too (`scribbler timing`,
 * whose chips run a program of ours: what the watch makes of this computer's waits).
 *   The request is not held for 2 s as a deadline's is.  It was until 2026-12-01: on a host
 * loaded by other work (load 20-30) a beat thread now and then waits more than 8 ms for a
 * processor, and every such wait restarted the 2 s hold at the most - the printer sat at 20
 * for minutes with its emulators idle (the "cfs0 Hi"'s two-colour job), and stayed there until
 * the gaps came less often than every two seconds.  A frozen chip is covered as before while
 * it is silent and until it has caught up; a wait of a few milliseconds costs a few tens of
 * milliseconds slowed, not two seconds.
 */
#define STALL_NS        (8 * SCALE_MS)
#define STALL_GONE_NS   (2 * NANOSECONDS_PER_SECOND)
#define STALL_CATCH_NS  (NANOSECONDS_PER_SECOND)

static void *stall_beat(void *opaque)
{
    BoardState *s = opaque;

#ifdef __APPLE__
    /* (macOS puts a thread's waits off by its standing, up to 9 ms for this one: a thread that only keeps time says so) */
    scribbler_mac_thread_keeps_time(SCALE_MS);
#endif
    for (;;) {
        qatomic_set(&s->w->beat_rt[s->chip], get_clock_realtime());
        qemu_sleep_ns_precise(SCALE_MS);        /* (g_usleep() but on Windows and macOS: 1 ms there, not 1 to 2 - or 9, or 15.6, every beat a "stall") */
    }
    return NULL;
}

static int stall_pct(BoardState *s, int64_t rt, int max_pct)
{
    static int on = -1;
    int64_t now = get_clock_realtime(), longest = 0;
    int i, silent = -1;

    if (on < 0) {
        on = !scribbler_getenv("STALL_WATCH") ? 1 : atoi(scribbler_getenv("STALL_WATCH"));
    }
    if (!on || !s->d || !s->w || (on != 2 && !qatomic_read(&cpu_clock_shared()->klipper))) {
        return 100;
    }
    for (i = 0; i < s->d->nmcu && i < NMCU; i++) {
        int64_t beat = qatomic_read(&s->w->beat_rt[i]);

        if (i != s->chip && beat && now - beat > STALL_NS && now - beat < STALL_GONE_NS && now - beat > longest) {
            longest = now - beat;
            silent = i;
        }
    }
    if (silent >= 0 && s->stall_chip < 0) {
        s->stall_chip = silent;
        s->stall_rt = qatomic_read(&s->w->beat_rt[silent]);
        s->stall_back_rt = 0;
    } else if (silent < 0 && s->stall_chip >= 0) {
        int c = s->stall_chip;

        if (!s->stall_back_rt) {
            /* it runs again: now it must catch up, which its next lag reports tell */
            s->stall_back_rt = qatomic_read(&s->w->beat_rt[c]);
            s->stall_seq = qatomic_read(&s->w->lag_seq[c]);
        }
        if ((qatomic_read(&s->w->lag_seq[c]) != s->stall_seq && qatomic_read(&s->w->lag_us[c]) <= LAG_FREE_US) ||
            now - s->stall_back_rt > STALL_CATCH_NS) {
            fprintf(stderr, "stall at %.3f s: %s's emulator did not run for %.1f ms of the host's time, caught up in %.1f ms more; "
                    "time slowed to 1/%.3g meanwhile\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, s->d->mcu_name[c],
                    (s->stall_back_rt - s->stall_rt) / 1e6, (now - s->stall_back_rt) / 1e6, max_pct / 100.0);
            s->stall_chip = -1;
        }
    }
    return s->stall_chip >= 0 ? max_pct : 100;
}

static void kw_tick(void *opaque)
{
    BoardState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), rt = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    int64_t span = 0, left = s->kw.known ? kw_trsync_left(&s->kw, now, &span) : INT64_MAX, next = SCALE_MS;
    int max_pct = slow_factor_pct("LAG_SLOW", 2000), want = kw_want_pct(left, span, max_pct), cur = MAX(s->kw_pct, 100);
    int arm = s->d ? lsm_arm_pct(s, now, max_pct) : 100;
    bool open = left != INT64_MAX || arm > 100;

    if (s->kw.have_clk && s->kw.mv_count) {
        kw_moves(&s->kw, now, NULL);        /* (begun moves leave here too: the clock's count wraps in seconds) */
    }
    want = MAX(want, arm);
    if (want >= s->kw_top) {
        /* only a deadline's factor is held: a stall's lasts as the stall does (stall_pct()) */
        s->kw_top = want;
        s->kw_top_rt = rt;
    }
    want = MAX(want, stall_pct(s, rt, max_pct));
    if (want < cur && s->kw_rt) {
        /* back down as lag does: 2 % a millisecond - of the host's time, which the factor stretches; a deadline's held 2 s first */
        int down = MAX(100, (int)(cur * exp(-0.0202 * (rt - s->kw_rt) / 1e6)));

        if (rt - s->kw_top_rt < 2 * NANOSECONDS_PER_SECOND) {
            down = MAX(down, s->kw_top);
        }
        cur = MAX(want, down);
        if (cur < s->kw_top) {
            s->kw_top = cur;
        }
    } else {
        cur = want;
    }
    s->kw_rt = rt;
    if (open != s->kw_armed) {
        s->kw_armed = open;
        if (s->kw_armed) {
            qatomic_or(&cpu_clock_shared()->armed, 1 << s->chip);
        } else {
            qatomic_and(&cpu_clock_shared()->armed, ~(1 << s->chip));
        }
    }
    if (cur > 100 && s->kw_pct <= 100) {
        s->kw_since = now;
        s->kw_peak_pct = 0;
        s->kw_least = INT64_MAX;
    }
    if (cur > 100) {
        s->kw_peak_pct = MAX(s->kw_peak_pct, cur);
        s->kw_least = MIN(s->kw_least, left);
    } else if (s->kw_pct > 100) {
        if (s->kw_least != INT64_MAX) {
            fprintf(stderr, "Klipper late at %.3f s: a trsync deadline was down to %.1f ms away; time passed at down to 1/%.3g for %.2f s\n",
                    now / 1e9, s->kw_least / 1e6, s->kw_peak_pct / 100.0, (now - s->kw_since) / 1e9);
        }
    }
    if (cur != s->kw_pct) {
        s->kw_pct = cur;
        cpu_clock_ask_slow(s->chip, cur);
    }
    if (left != INT64_MAX) {
        next = MAX(MIN(next, left / 8), 20 * SCALE_US);
    }
    if (arm > 100) {
        next = MIN(next, 250 * SCALE_US);
    }
    timer_mod(s->kw_timer, next == SCALE_MS ? MS_GRID_NEXT(now) : now + next);
}

/*
 * An accelerometer: slow from the first measurement taken to the chip being told to stop -
 * or reset, or left alone for a second with its queue running over (Klipper shut down in
 * the middle of it).
 */
static void accel_slow(Accel *a, bool slow, const char *why)
{
    BoardState *s = a->board;
    int i;

    if (slow != a->slow) {
        a->slow = slow;
        for (i = 0; i < NACCEL; i++) {          /* another on the same chip still measures */
            slow |= s->accel[i].slow;
        }
        board_slow(s, SLOW_ACCEL_ON(s->chip), slow, why);
    }
}

/* an LIS2DW as it is when power comes on: measuring nothing, no queue */
static void lis2dw_reset(Accel *a)
{
    static const double rest[3] = { 0, 0, 9806.65 };

    timer_del(a->timer);
    memset(a->reg, 0, sizeof(a->reg));
    a->reg[LIS_CTRL2] = 0x04;
    a->on = a->lost = a->fresh = false;
    a->head = a->count = 0;
    accel_counts(a, rest, a->cur);
    accel_slow(a, false, "reset");
}

/*
 * After a write to its control registers: it measures into its queue while it has a rate
 * and the queue is on.  (Klipper sets the rate once and leaves it; with the queue off the
 * real chip goes on measuring into its output registers alone.  Here it then rests, and
 * the registers keep saying what a chip lying still says: nothing computes 1600 times a
 * second for a chip nobody reads.)
 */
static void lis2dw_run(Accel *a)
{
    static const double rest[3] = { 0, 0, 9806.65 };
    bool on = accel_period(a) && a->reg[LIS_FIFO_CTRL] >> 5;

    if (on && !a->on) {
        a->on = true;
        accel_start(a);
    } else if (!on && a->on) {
        a->on = false;
        timer_del(a->timer);
        a->head = a->count = 0;
        a->lost = a->fresh = false;
        accel_counts(a, rest, a->cur);
        accel_slow(a, false, "stopped");
    }
}

static uint8_t lis2dw_reg_read(Accel *a, int addr)
{
    int fth = a->reg[LIS_FIFO_CTRL] & 31;

    switch (addr) {
    case LIS_WHO_AM_I:
        return 0x44;
    case LIS_STATUS:
        return a->fresh;
    case LIS_OUT:
        /*
         * The oldest measurement in the queue, which is taken from it with the first byte
         * (as the ADXL345's here; the real chip moves on after the last).  From an empty
         * queue: the last one again.  (The chip's firmware fetches one every time it
         * looks, then asks how many are left.)
         */
        if (a->count) {
            a->unread = 0;
            a->fresh = a->lost = false;
            accel_slow(a, true, "measuring");
            memcpy(a->cur, a->fifo[a->head], sizeof(a->cur));
            a->head = (a->head + 1) % ACCEL_FIFO;
            a->count--;
        }
        /* fall through */
    case LIS_OUT + 1 ... LIS_OUT + 5:
        return a->cur[(addr - LIS_OUT) / 2] >> (addr & 1 ? 8 : 0);
    case LIS_FIFO_SAMPLES:
        return a->count | a->lost << 6 | (fth && a->count >= fth) << 7;
    default:
        return addr < ARRAY_SIZE(a->reg) ? a->reg[addr] : 0;
    }
}

static void lis2dw_reg_write(Accel *a, int addr, uint8_t value)
{
    if (addr >= ARRAY_SIZE(a->reg) || addr == LIS_WHO_AM_I || (addr >= LIS_STATUS && addr <= LIS_OUT + 5) ||
        addr == LIS_FIFO_SAMPLES) {
        return;                                 /* not there, or only to be read */
    }
    if (addr == LIS_CTRL2 && (value & 0x40)) {
        lis2dw_reset(a);
        return;
    }
    a->reg[addr] = addr == LIS_CTRL2 ? value & 0x3f : value;    /* "boot" and "reset" read back 0 */
    lis2dw_run(a);
}

/* an LSM6DSO as it is when power comes on */
static void lsm_reset(Accel *a)
{
    timer_del(a->timer);
    memset(a->reg, 0, sizeof(a->reg));
    a->reg[LSM_CTRL3_C] = 0x04;
    a->reg[0x18] = 0xe0;                        /* CTRL9_XL */
    a->on = a->lost = false;
    a->word_head = a->word_count = 0;
    a->word_tag = 0;
    memset(a->cur, 0, sizeof(a->cur));
    if (a->talk_timer) {
        timer_del(a->talk_timer);
        accel_slow(a, false, "reset");
    }
}

/*
 * After a write to its registers: it measures into its queue while the queue is on and a
 * sensor is queued.  Queueing switched off (FIFO_CTRL3 = 0: the firmware does that at the end
 * of a homing recording) leaves in the queue what is there; the queue switched off empties it.
 */
static void lsm_run(Accel *a)
{
    bool on = accel_period(a) != 0;

    if (!(a->reg[LSM_FIFO_CTRL4] & 7)) {
        a->word_head = a->word_count = 0;
        a->lost = false;
    }
    if (on && !a->on) {
        int head = a->word_head, count = a->word_count;

        a->on = true;
        accel_start(a);
        a->word_head = head;
        a->word_count = count;
    } else if (!on && a->on) {
        a->on = false;
        timer_del(a->timer);
    }
}

/*
 * The chip counts as in use (accel_slow(): the reason "accelerometer" in the state; time slowed
 * only by a floor, SCRIBBLER_IMU_SLOW, if one is given) from the first word spoken to it until it has
 * stopped measuring and been left alone for a second; the first word also starts the watch of
 * the deadline below (lsm_arm_pct()).  Why from the first word: Creality's homing by
 * the knock (imu_home_collision) sets the chip up - some fifty register transfers - while the
 * axis is already backing off for its second approach, and the mainboard must be told to
 * watch the steps before the axis has gone 2 mm (its firmware counts 8 mm from where the axis
 * is when told, and the way back is 10).  Klipper in the emulated SoC takes several times
 * longer over those transfers than on the printer, was told too late three times out of four,
 * and the homing fell back on its default correction after waiting 3 s for a recording that
 * never began.
 */
static void lsm_talked_to(Accel *a)
{
    if (!a->slow && !a->on) {
        /* the first word after a quiet second: the deadline in lsm_arm_pct() begins */
        a->arm_watch = true;
        a->arm_x = coordinate(a->board, AXIS_X);
        a->arm_y = coordinate(a->board, AXIS_Y);
        a->arm_moved = 0;
        a->arm_peak_pct = 100;
        a->arm_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    accel_slow(a, true, "set up or measuring");
    timer_mod(a->talk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND);
}

static void lsm_left_alone(void *opaque)
{
    Accel *a = opaque;

    if (a->on) {
        timer_mod(a->talk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND);
    } else {
        accel_slow(a, false, "left alone");
    }
}

static uint8_t lsm_reg_read(Accel *a, int addr)
{
    static const double rest[3] = { 0, 0, 9806.65 };
    int level = a->reg[LSM_FIFO_CTRL1] | (a->reg[LSM_FIFO_CTRL2] & 1) << 8;
    int16_t now[3];
    uint8_t v;

    switch (addr) {
    case LSM_WHO_AM_I:
        lsm_talked_to(a);
        return 0x6c;
    case 0x1e:                                  /* STATUS_REG: both sensors have a measurement */
        return 3;
    case LSM_OUT_G ... LSM_OUT_G + 5:
        return 0;
    case LSM_OUT_A ... LSM_OUT_A + 5:           /* outside the queue: a chip lying still */
        accel_counts(a, rest, now);
        return now[(addr - LSM_OUT_A) / 2] >> (addr & 1 ? 8 : 0);
    case LSM_FIFO_STATUS1:
        return a->word_count & 0xff;
    case LSM_FIFO_STATUS2:
        v = (a->word_count >> 8 & 3) | (level && a->word_count >= level) << 7 | a->lost << 6 |
            (a->word_count >= LSM_WORDS) << 5;
        a->lost = false;
        return v;
    case LSM_FIFO_TAG:
        if (a->word_count) {
            a->word_tag = a->words[a->word_head].tag;
            memcpy(a->cur, a->words[a->word_head].v, sizeof(a->cur));
            a->word_head = (a->word_head + 1) % LSM_WORDS;
            a->word_count--;
        }
        return a->word_tag;
    case LSM_FIFO_TAG + 1 ... LSM_FIFO_TAG + 6:
        return a->cur[(addr - LSM_FIFO_TAG - 1) / 2] >> (addr & 1 ? 0 : 8);
    default:
        return addr < ARRAY_SIZE(a->reg) ? a->reg[addr] : 0;
    }
}

static void lsm_reg_write(Accel *a, int addr, uint8_t value)
{
    if (addr >= ARRAY_SIZE(a->reg) || addr == LSM_WHO_AM_I || (addr >= 0x1a && addr <= 0x55) || addr >= LSM_FIFO_TAG) {
        return;                                 /* not there, or only to be read */
    }
    if (addr == LSM_CTRL3_C && (value & 1)) {
        lsm_reset(a);
        return;
    }
    a->reg[addr] = value;
    lsm_talked_to(a);
    lsm_run(a);
}

static uint8_t accel_reg_read(Accel *a, int addr)
{
    if (a->d->lsm6dso) {
        return lsm_reg_read(a, addr);
    }
    if (a->d->lis2dw) {
        return lis2dw_reg_read(a, addr);
    }
    switch (addr) {
    case 0x00:
        return 0xe5;
    case 0x32:                                  /* reading a measurement takes it from the queue */
        if (a->count) {
            a->unread = 0;
            if (a->reg[0x2d] & 8) {             /* not for what is fetched after it was told to stop */
                accel_slow(a, true, "measuring");
            }
            memcpy(a->cur, a->fifo[a->head], sizeof(a->cur));
            a->head = (a->head + 1) % ACCEL_FIFO;
            a->count--;
        }
        /* fall through */
    case 0x33 ... 0x37:
        return a->cur[(addr - 0x32) / 2] >> (addr & 1 ? 8 : 0);
    case 0x39:
        return a->count;
    default:
        return a->reg[addr];
    }
}

static void accel_reg_write(Accel *a, int addr, uint8_t value)
{
    bool was = a->reg[0x2d] & 8;

    if (a->d->lsm6dso) {
        lsm_reg_write(a, addr, value);
        return;
    }
    if (a->d->lis2dw) {
        lis2dw_reg_write(a, addr, value);
        return;
    }
    a->reg[addr] = value;
    if (addr == 0x2d && (value & 8) && !was) {  /* measure */
        accel_start(a);
    } else if (addr == 0x2d && !(value & 8)) {
        timer_del(a->timer);
        accel_slow(a, false, "stopped");
    }
}

/*
 * SPI, clock high at rest: the chip puts its bit out on the falling edge, takes one in on the
 * rising.  The first byte is the register: its top bit says read; an ADXL345 has six bits of
 * address and counts it up in a longer transfer if the bit between says so, an LIS2DW has
 * seven and counts up unless its CTRL2 says not to.
 */
/* a whole byte has come in (a->in): the register's address, or what is written to it; a->out is what goes out with the next */
static void accel_byte(Accel *a)
{
    const AccelDesc *d = a->d;
    int top = d->lis2dw || d->lsm6dso ? 0x7f : 0x3f;
    if (a->nbyte++ == 0) {
        a->addr = a->in & top;
        a->read = a->in & 0x80;
        a->multi = d->lsm6dso ? a->reg[LSM_CTRL3_C] & 4 : d->lis2dw ? a->reg[LIS_CTRL2] & 4 : a->in & 0x40;
    } else {
        if (!a->read) {
            accel_reg_write(a, a->addr, a->in);
        }
        if (a->multi) {
            a->addr = (a->addr + 1) & top;
        }
    }
    a->out = a->read ? accel_reg_read(a, a->addr) : 0;
}

/* one on a hardware SPI bus (board_spi_bus_byte()): a byte in, and the one that goes out with it */
static uint8_t accel_spi_byte(Accel *a, uint8_t in)
{
    uint8_t back = a->out;

    a->in = in;
    accel_byte(a);
    return back;
}

static bool accel_pin(Accel *a, int pin, int level)
{
    BoardState *s = a->board;
    const AccelDesc *d = a->d;

    if (!a->timer) {
        return false;
    }
    if (pin == d->mosi) {
        a->mosi = level > 0;
    } else if (pin == d->cs) {
        a->selected = level == 0;
        a->nbit = a->nbyte = 0;
        a->out = 0;
    } else if (pin == d->clk) {
        bool clk = level != 0;

        if (clk == a->clk || !a->selected) {
            a->clk = clk;
            return true;
        }
        a->clk = clk;
        if (!clk) {
            pin_set(s, d->miso, a->out >> 7);
            a->out <<= 1;
            return true;
        }
        a->in = a->in << 1 | a->mosi;
        if (++a->nbit < 8) {
            return true;
        }
        a->nbit = 0;
        accel_byte(a);
    } else {
        return false;
    }
    return true;
}

/* ---- what one emulator of the printer tells another ---- */

/*
 * How the emulators of one printer tell each other: a named pipe of each beside the shared
 * file, or - where there are no such pipes (Windows), or with SCRIBBLER_NOTIFY=port to try that
 * way elsewhere - a UDP port of each on this computer, its number in the shared file.
 */
static bool notify_by_port(void)
{
#ifdef _WIN32
    return true;
#else
    static int by_port = -1;

    if (by_port < 0) {
        by_port = g_strcmp0(scribbler_getenv("NOTIFY"), "port") == 0;
    }
    return by_port;
#endif
}

/*
 * The emulators of one printer's chips share a file.  When one changes something there that
 * moves a pin of another's chip - the trace between two boards, the probe's signal - it
 * says so through the other's pipe (the shared file's name and the chip's number), and
 * that one looks.  (Looking every 20 us instead cost each emulator a processor, and a chip
 * that then falls 25 ms behind its neighbour fails Klipper's homing across two chips:
 * "Communication timeout during homing".)
 */
static void board_look(void *opaque)
{
    BoardState *s = opaque;
    const BoardDesc *d = s->d;
    World *w = s->w;
    char buf[64];

    while (s->notify_fd >= 0 && (notify_by_port() ? recv(s->notify_fd, buf, sizeof(buf), 0)
                                                  : read(s->notify_fd, buf, sizeof(buf))) > 0) {
    }
    if (d->wire[0] != NOPIN && pin_here(s, d->wire[0]) != pin_here(s, d->wire[1])) {
        int far_end = pin_here(s, d->wire[0]) ? 1 : 0;
        int32_t level = w->wire[far_end];

        if (level != s->wire_seen) {
            s->wire_seen = level;
            pin_set(s, d->wire[!far_end], level);
        }
    }
    if (pin_here(s, d->touch_signal)) {
        pin_set(s, d->touch_signal, w->touch_mode ? !w->touch_down || w->touch_hit : w->touch_hit);
    }
    probe_update(s);
    ap_look(s);
    pad_update(s);
    {
        int i;

        for (i = 0; i < 4; i++) {               /* a switch is held low by the filament in it */
            pin_set(s, d->held_low[i], w->filament_out >> i & 1);
            pin_set(s, d->held_high[i], !(w->filament_out >> i & 1));   /* ... or high */
        }
    }
    changer_update(s);
    changer_head(s);
    {
        int i;

        for (i = 0; i < NAXIS; i++) {           /* an end switch here of an axis that another chip steps */
            if (pin_here(s, s->axis[i].stop_pin) && !pin_here(s, s->axis[i].step_pin)) {
                axis_stop_update(s, i);
            }
        }
    }
    if (!d->box && pin_here(s, d->box_cut_switch)) {
        pin_set(s, d->box_cut_switch, box_lever(s, BOX_LEVER_MM) != d->cut_rest_high);    /* see cutter_update() */
    }
}

/* tell the emulator that has this pin, if it is not this one */
static void board_notify(BoardState *s, int pin)
{
    int chip = pin >> 8;

    if (pin == NOPIN || pin_here(s, pin) || !s->world_path) {
        return;
    }
    if (notify_by_port()) {
        struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                                  .sin_port = htons(s->w->notify_port[chip]) };

        if (to.sin_port && s->notify_fd >= 0) {     /* nobody there: it will look by itself when it starts */
            sendto(s->notify_fd, "", 1, 0, (struct sockaddr *)&to, sizeof(to));
        }
        return;
    }
#ifndef _WIN32
    if (s->peer_fd[chip] < 0) {
        g_autofree char *path = g_strdup_printf("%s.%d", s->world_path, chip);

        s->peer_fd[chip] = open(path, O_WRONLY | O_NONBLOCK);
    }
    if (s->peer_fd[chip] >= 0 && write(s->peer_fd[chip], "", 1) < 0 && errno != EAGAIN) {
        close(s->peer_fd[chip]);                /* gone; a new one will look by itself when it starts */
        s->peer_fd[chip] = -1;
    }
#endif
}

/* ---- filament boxes ---- */

/*
 * A printer fitted with filament boxes (CFS).  The boxes are on the RS-485 line of the
 * printer's Linux board, in that board's emulator (creality_cfs.c); with this machine they
 * share a file beside the world's (CfsLink: the world's name with ".cfs"), which each
 * emulator looks at every few ms of its time:
 * - the filament a box feeds arrives in the tool head's filament switch and leaves it when
 *   the box has pulled it back: the box says so, and the first chip's emulator turns it into
 *   the world's filament_out bit of that switch, as "control" would (with boxes fitted, that
 *   switch is theirs: filament0=out by hand does not hold);
 * - the boxes are told where the extruder is, and when the cutter has cut: the tool head has
 *   pushed the cutter's lever to within BOX_CUT_MM of where the X motor stalls on it;
 * - the switch at the cutter ([box] switch_pin; the description's "box": "cut_switch") says
 *   the blade is at rest by pulling its pin low, and lets go while the lever is pushed in by
 *   BOX_LEVER_MM and more.  (That it is this way round: the Hi's firmware complains "cutter
 *   should not trigger at pre_cut_pos" when the switch does not read "there" away from the
 *   lever, and has always read this pin low.  How far the lever travels is chosen.)
 * With "paths": 4 in the description's "box" it is not boxes but a feed unit with a filament
 * for each hot end of a nozzle changer (the K3's CFS nano, creality_nano.c): the unit says
 * which hot ends have filament up to the head's switch, and is also told which hot end is in
 * the head.
 * The description has "box" only for a printer with boxes: nothing of this runs otherwise.
 */
#define BOX_TICK_NS     (5 * SCALE_MS)
#define BOX_CUT_MM      1.0
#define BOX_RACK_MM     8.0         /* the head is "in the rack" within this of the places' Y */

static bool box_lever(BoardState *s, double mm)
{
    const BoardDesc *d = s->d;
    double x = coordinate(s, AXIS_X);

    if (kit_lever(d)) {
        /* the K1 CFS kit's lever: struck along +Y; its switch (and the cut) only from "home" on */
        return x >= d->kit.lever_x[0] && x <= d->kit.lever_x[1] && coordinate(s, AXIS_Y) >= d->kit.lever_home;
    }
    if (d->xstop_y[1] > d->xstop_y[0]) {
        /* the K3's cutter: what stops the head at the end of X, between two places in Y */
        double y = coordinate(s, AXIS_Y);

        return x >= d->xstop - mm && y > d->xstop_y[0] && y < d->xstop_y[1];
    }
    return d->cutter_at < 1e8 && (d->cutter_below ? x <= d->cutter_at + mm : x >= d->cutter_at - mm);
}

static void box_tick(void *opaque)
{
    BoardState *s = opaque;
    const BoardDesc *d = s->d;
    CfsLink *l = s->box_link;
    int i;

    if (s->chip == 0) {
        /* this emulator speaks for the machine, and for the boxes to the machine */
        bool cut = box_lever(s, BOX_CUT_MM), out = !qatomic_read(&l->at_toolhead);

        if (d->box_paths) {
            /*
             * A feed unit with a filament for each hot end: the head's switch sees the filament of
             * the hot end that is in the head; the extruder moves that filament - but not while
             * the head stands in the rack, where the same motor works the clamp.
             */
            int held = -1;

            for (i = 0; i < d->changer.nplace; i++) {
                if (s->w->hotend_at[i] == NPLACE) {
                    held = i;
                }
            }
            out = !(held >= 0 && (qatomic_read(&l->loaded) >> held & 1));
            qatomic_set(&l->in_head, held);
            qatomic_set(&l->gripped, held >= 0 && coordinate(s, AXIS_Y) < d->changer.place_y - BOX_RACK_MM);
        }
        l->e_mm = coordinate(s, AXIS_E);
        if (cut && !s->box_cut) {
            qatomic_set(&l->cuts, l->cuts + 1);
        }
        s->box_cut = cut;
        qatomic_set(&l->cut_pressed, box_lever(s, BOX_LEVER_MM));
        qatomic_set(&l->machine_seq, l->machine_seq + 1);
        if (qatomic_read(&l->box_seq) && out != !!(s->w->filament_out >> d->box_filament & 1)) {
            if (out) {
                qatomic_or(&s->w->filament_out, 1 << d->box_filament);
            } else {
                qatomic_and(&s->w->filament_out, ~(1 << d->box_filament));
            }
            board_look(s);
            for (i = 0; i < d->nmcu; i++) {
                board_notify(s, P(i, 'A', 0));
            }
        }
    }
    if (pin_here(s, d->box_cut_switch)) {
        pin_set(s, d->box_cut_switch, qatomic_read(&l->cut_pressed));
    }
    timer_mod(s->box_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BOX_TICK_NS);
}

static void box_init(BoardState *s)
{
    g_autofree char *path = s->world_path ? g_strdup_printf("%s.cfs", s->world_path) : NULL;

    if (!s->d->box || !path) {
        return;
    }
    s->box_link = cpu_clock_share_file(path, sizeof(CfsLink));
    if (!s->box_link) {
        error_report("world: cannot share %s", path);
        exit(1);
    }
    s->box_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, box_tick, s);
    timer_mod(s->box_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BOX_TICK_NS);
}

/* ---- a probe that is a switch ---- */

static void probe_update(BoardState *s)
{
    if (s->d->probe.pin != NOPIN) {
        pin_set(s, s->d->probe.pin, !!s->w->probe_hit ^ s->d->probe.invert);
    }
}

static void pad_update(BoardState *s)
{
    if (s->d->pad.pin != NOPIN) {
        pin_set(s, s->d->pad.pin, !!s->w->pad_hit ^ s->d->pad.low);
    }
}

static void pad_check(BoardState *s)
{
    const BoardDesc *d = s->d;
    int hit;

    if (d->pad.pin == NOPIN) {
        return;
    }
    hit = pad_closed(d->pad.x, d->pad.y, d->pad.reach, d->pad.top, coordinate(s, AXIS_X), coordinate(s, AXIS_Y), nozzle_height(s));
    if (hit != s->w->pad_hit) {
        s->w->pad_hit = hit;
        pad_update(s);
        board_notify(s, d->pad.pin);
    }
}

static void probe_check(BoardState *s)
{
    int hit = height_beside(s, s->d->probe.off[0], s->d->probe.off[1]) <= s->d->probe.z;

    if (s->d->probe.pin != NOPIN && hit != s->w->probe_hit) {
        s->w->probe_hit = hit;
        probe_update(s);
        board_notify(s, s->d->probe.pin);
    }
}

/* ---- light strips ---- */

/*
 * WS2812: each bit is a pulse, long for 1 (0.8 us) and short for 0 (0.35 us); the first 24
 * (or 32) bits are for the first light, and a pause of 50 us and more starts over.  What
 * arrives is kept as it comes; which byte is which colour the strip's owner knows.
 */
static void led_pin(BoardState *s, int n, int level)
{
    GD32State *mcu = pin_mcu(s, s->d->led[n].pin);
    uint64_t now = gd32_cycles(mcu);
    typeof(s->led[0]) *l = &s->led[n];

    if (level > 0) {
        if ((now - l->fall) * 1000000000ull / mcu->hz > 50000) {
            l->nbits = 0;
        }
        l->rise = now;
    } else if (level == 0 && l->rise) {
        int at = l->nbits / 8;

        l->byte = l->byte << 1 | ((now - l->rise) * 1000000000ull / mcu->hz > 550);
        l->rise = 0;
        l->fall = now;
        if (++l->nbits % 8 == 0 && at < LED_MAX * 4) {
            s->w->led[n][at] = l->byte;
            if (at + 1 > s->w->led_bytes[n] || at == 0) {
                s->w->led_bytes[n] = MAX(at + 1, at == 0 ? 1 : s->w->led_bytes[n]);
            }
        }
    }
}

/* ---- a PCF8574 on a hand-made I2C bus ---- */

static void i2c_sda(I2cDev *d, bool low)
{
    pin_set(d->board, d->sda_pin, low ? 0 : -1);
}

/* an edge of one of the chip's pins; false: not this device's */
static bool i2c_pin(I2cDev *d, int pin, int level)
{
    bool high = level != 0;                     /* let go: the pull-up has it */

    if (!d->present) {
        return false;
    }
    if (pin == d->sda_pin) {
        bool was = d->sda;

        d->sda = high;
        if (d->scl && was != high) {            /* the data line moved with the clock high: start, or stop */
            d->state = high ? I2C_IDLE : I2C_ADDRESS;
            d->nbit = 0;
            d->shift = 0;
            i2c_sda(d, false);
        }
        return true;
    }
    if (pin != d->scl_pin) {
        return false;
    }
    if (high == d->scl) {
        return true;
    }
    d->scl = high;
    if (d->state == I2C_IDLE) {
        return true;
    }
    if (high) {
        /* the clock rose: the bit on the line counts */
        if (++d->nbit > 8) {
            d->more = !d->sda;                  /* reading: low, and the chip wants another byte */
        } else if (d->state != I2C_READ) {
            d->shift = d->shift << 1 | d->sda;
        }
        return true;
    }
    /* the clock fell: the next bit may be put out */
    if (d->nbit == 8) {
        if (d->state == I2C_ADDRESS && d->shift >> 1 != d->address) {
            d->state = I2C_IDLE;                /* somebody else is meant */
        } else if (d->state == I2C_READ) {
            i2c_sda(d, false);                  /* the chip's turn: has it taken the byte? */
        } else {
            if (d->state == I2C_WRITE) {
                d->latch = d->shift;
            }
            i2c_sda(d, true);                   /* taken */
        }
    } else if (d->nbit == 9) {
        if (d->state == I2C_ADDRESS) {
            d->state = d->shift & 1 ? I2C_READ : I2C_WRITE;
            d->more = true;
        }
        if (d->state == I2C_READ && !d->more) {
            d->state = I2C_IDLE;
        }
        d->nbit = 0;
        d->shift = d->state == I2C_READ ? d->latch & d->pins : 0;
        i2c_sda(d, d->state == I2C_READ && !(d->shift & 0x80));
    } else if (d->state == I2C_READ && d->nbit > 0) {
        i2c_sda(d, !(d->shift << d->nbit & 0x80));
    }
    return true;
}

/* ---- motion ---- */

static void axis_stop_update(BoardState *s, int axis)
{
    Axis *a = &s->axis[axis];
    bool pressed = a->stop_above ? coordinate(s, axis) >= a->stop_at : coordinate(s, axis) <= a->stop_at;

    if (a->stop_pin == NOPIN || pin_here(s, a->stop_pin)) {
        pin_set(s, a->stop_pin, pressed == a->stop_high);
    } else if (s->stop_told[axis] != pressed + 1) {
        /*
         * The switch is on another chip than the one that steps the motor (the SPARKX i7's X
         * switch, on the tool head): that chip's emulator is told when the switch changes,
         * and puts the level on its pin (board_look).
         */
        s->stop_told[axis] = pressed + 1;
        board_notify(s, a->stop_pin);
    }
}

/*
 * The filament cutter's lever stands at the end of X.  The Hi finds it with its closed-loop X
 * motor: the drive says "stalled" on a line of its own (high) when the carriage is held up,
 * and Creality's MOTOR_CHECK_CUT_POS (~/scribbler-work/src/hi-cut-pos.md) goes at it from X 250
 * a tenth of a millimetre further each time until that line rises.  Only the rise counts; the
 * line is held for as long as the carriage is against the lever (what a real drive does with
 * it, held or a pulse, is not known).
 */
static void cutter_update(BoardState *s)
{
    const BoardDesc *d = s->d;

    if (d->cutter_pin != NOPIN) {
        double x = coordinate(s, AXIS_X);
        /*
         * The K2's lever stands at the low end of X, and the axis is homed by the same line
         * at the other end, where the carriage meets the frame: held up at either.  The
         * Ender-3 V4's lever is at the high end, and its firmware finds the place it purges
         * at by running the carriage against the frame at the low end, on the same line
         * (EXTRUDE_POS_DETECT): there "end" is below the lever.
         */
        pin_set(s, d->cutter_pin, cutter_held(d->cutter_at, d->cutter_below, d->cutter_end, x));
    }
    /*
     * The switch at the cutter (the description's "cut_switch": the Ender-3 V4's [box] switch_pin)
     * on a printer without filament boxes - with boxes box_tick() works it: low with the blade at
     * rest, let go while the lever is pushed in; or the other way round (cut_rest_high: the V4's
     * configuration reads the pin as it is, and its firmware wants it high - "cut sensor
     * detected" - before the search and low after).  It is on the tool head's chip, X is stepped by
     * the mainboard's: that emulator tells the other one when it changes, which reads it off the
     * carriage's place itself (board_look()).
     */
    if (!d->box && d->box_cut_switch != NOPIN) {
        bool pressed = box_lever(s, BOX_LEVER_MM);

        if (pin_here(s, d->box_cut_switch)) {
            pin_set(s, d->box_cut_switch, pressed != d->cut_rest_high);
        } else if (s->cut_told != pressed + 1) {
            s->cut_told = pressed + 1;
            board_notify(s, d->box_cut_switch);
        }
    }
}

/*
 * The K1 CFS kit's tool head (head comment at kit_where()): on the chip that steps X - every
 * step of X, Y or Z - the lever's strikes and cuts are counted and the regions of the back edge
 * watched.  What goes wrong is said on the emulator's error output (run/<chip>.err) and kept for
 * the status ("kit").  The lever's switch is cutter_update()'s, as any cutter switch.
 */
static void kit_update(BoardState *s)
{
    const BoardDesc *d = s->d;
    double x, y, z;
    int i;

    if ((!kit_lever(d) && !d->kit.nregion) || !pin_here(s, s->axis[AXIS_X].step_pin)) {
        return;
    }
    x = coordinate(s, AXIS_X);
    y = coordinate(s, AXIS_Y);
    z = coordinate(s, AXIS_Z);
    if (kit_lever(d)) {
        bool in = x >= d->kit.lever_x[0] && x <= d->kit.lever_x[1];
        bool touched = in && y >= d->kit.lever_touch, home = in && y >= d->kit.lever_home;
        bool past = in && d->kit.lever_end > 0 && y > d->kit.lever_end;

        s->kit_strikes += touched && !s->kit_touched;
        s->kit_cuts += home && !s->kit_home;
        if (past && !s->kit_past) {
            s->kit_broken++;
            snprintf(s->kit_last, sizeof(s->kit_last), "cutter lever pushed past its end (Y %.2f > %.2f) at X %.2f", y, d->kit.lever_end, x);
            fprintf(stderr, "kit: %s\n", s->kit_last);
        }
        s->kit_touched = touched;
        s->kit_home = home;
        s->kit_past = past;
    }
    for (i = 0; i < d->kit.nregion; i++) {
        const KitRegion *r = &d->kit.region[i];
        int now = kit_where(r, x, y);
        const char *wrong = kit_wrong(r, s->kit_at[i], now, z, &s->kit_low[i]);

        s->kit_entries[i] += now == 2 && s->kit_at[i] != 2;
        if (wrong) {
            s->kit_wrongs[i]++;
            snprintf(s->kit_last, sizeof(s->kit_last), "%s: %s at X %.2f Y %.2f Z %.2f", r->name, wrong, x, y, z);
            fprintf(stderr, "kit: %s\n", s->kit_last);
        }
        s->kit_at[i] = now;
    }
}

static void zlimit_update(BoardState *s)
{
    const BoardDesc *d = s->d;
    int i;

    for (i = 0; i < 2; i++) {
        pin_set(s, d->zlimit_pin[i], (coordinate(s, AXIS_Z) >= d->zlimit_at) == d->zlimit_high);
    }
}

/*
 * ---- a nozzle changer (the K3) ----
 * Four hot ends, each in its place in a rack along the back of the printer; one tool head.
 * What Creality's nozzle_manager does with it, and what it wants to see, is written up in
 * ~/scribbler-work/src/k3-controller.md, 4 (from its compiled module).  The mechanics below are
 * inferred from that - nothing in the firmware describes them - and are what makes its
 * sequences come out:
 *   The head drives into a place from the front (Y up to place_y) and stands there on the
 * place's hot end.  Its clamp grips: the hot end is the head's.  The head then shifts sideways
 * (6 mm in X) - the hot end is out of its place - and backs out.  Putting back is that in
 * reverse, the clamp opening when the hot end is in its place again.
 *   The clamp is worked by the extruder's motor: run backwards by clamp_travel (a figure of
 * ours, 3 mm of filament: the firmware asks for up to 5.5 and stops at the switch) it opens
 * the clamp, and holds it open while it stays switched on; switched off, the clamp springs
 * shut.  (Run forwards again it lets the clamp back by as much: also ours.)
 *   Switches: one a place, "a hot end sits here"; one in the head, "a hot end is in the head" -
 * which it also says when the open head stands on a hot end in a place; one on the clamp,
 * "open".  Three buttons on the rack that the head presses when it is told to calibrate.
 *   A hot end's heater and thermistor are its own wherever it is (four fixed pins each on the
 * mainboard's chip; how a hot end is connected in the rack and in the head is not known).
 *   Not modelled: a hot end let go of outside a place (it stays in the head), two hot ends in
 * one place, the head running into the rack with the clamp shut.
 * The mainboard's emulator, which has the place switches and moves X and Y, keeps where the
 * hot ends are; the tool head's has the clamp and the two switches on the head.
 */
#define CHANGER_STANDS  1.5         /* mm in X: within this of a place's middle the head stands in it */
#define CHANGER_SITS    3.0         /* a hot end carried by the head is in a place within this (it is out at 6) */
#define CHANGER_DEPTH   1.1         /* mm in Y short of place_y from which the head is in the rack */

static int changer_level(bool so, bool on)
{
    return so == on;
}

static void changer_update(BoardState *s)
{
    const typeof(s->d->changer) *c = &s->d->changer;
    World *w = s->w;
    double x, y;
    bool open = w->clamp_open, sees;
    int n, j, held = -1, stands = -1;

    if (!c->nplace || !pin_here(s, c->place_pin[0])) {
        return;
    }
    x = coordinate(s, AXIS_X);
    y = coordinate(s, AXIS_Y);
    for (n = 0; n < c->nplace; n++) {
        if (w->hotend_at[n] == NPLACE) {
            held = n;
        }
        if (fabs(x - c->place_x[n]) <= CHANGER_STANDS && y >= c->place_y - CHANGER_DEPTH) {
            stands = n;
        }
    }
    if (stands >= 0) {
        int there = -1;

        for (n = 0; n < c->nplace; n++) {
            if (w->hotend_at[n] == stands) {
                there = n;
            }
        }
        if (held < 0 && there >= 0 && s->clamp_was && !open) {
            w->hotend_at[there] = NPLACE;       /* the clamp shut on the hot end the head stands on */
            held = there;
        } else if (held >= 0 && there < 0 && open) {
            w->hotend_at[held] = stands;        /* it opened with the carried hot end in a free place */
            held = -1;
        }
    }
    s->clamp_was = open;
    sees = held >= 0;
    for (j = 0; j < c->nplace; j++) {
        bool sits = held >= 0 && fabs(x - c->place_x[j]) <= CHANGER_SITS && y >= c->place_y - CHANGER_DEPTH;

        for (n = 0; n < c->nplace; n++) {
            sits |= w->hotend_at[n] == j;
        }
        pin_set(s, c->place_pin[j], changer_level(sits, c->place_on));
        sees |= sits && stands == j;
    }
    for (j = 0; j < NBUTTON; j++) {
        const typeof(c->button[0]) *b = &c->button[j];
        bool pressed = b->axis == 0 ? (b->toward < 0 ? x <= b->x : x >= b->x) && fabs(y - b->y) <= 3 :
                                      (b->toward < 0 ? y <= b->y : y >= b->y) && fabs(x - b->x) <= 3;

        pin_set(s, b->pin, changer_level(pressed, b->on));
    }
    if (sees != !!w->head_sees) {
        w->head_sees = sees;
        board_notify(s, c->head_pin);
    }
}

/* the tool head's side: the clamp by the extruder's motor, the two switches on the head */
static void changer_head(BoardState *s)
{
    const typeof(s->d->changer) *c = &s->d->changer;
    bool open;

    if (!c->nplace || !pin_here(s, c->clamp_pin)) {
        return;
    }
    open = s->clamp_motor && s->clamp_way >= c->clamp_travel;
    pin_set(s, c->clamp_pin, changer_level(open, c->clamp_on));
    pin_set(s, c->head_pin, changer_level(s->w->head_sees, c->head_on));
    if (open != !!s->w->clamp_open) {
        s->w->clamp_open = open;
        board_notify(s, c->place_pin[0]);
        changer_update(s);                      /* (one emulator for both chips: nobody to tell) */
    }
}

/*
 * A step of X's or Y's motor where the frame gives (frame_give; the K3).  Its mainboard chip
 * knows the end of an axis only by the motor no longer turning.  A motor does not stop the
 * moment the carriage meets the frame: it goes on, stretching its belt, until the belt pulls
 * as hard as the motor can - and only then stands still and is noticed.  Creality's firmware
 * reckons with it: its accelerometer homing measures the time from the knock to the stall and
 * takes that way off again, 0.3 to 1.0 mm, and where it cannot measure it assumes 0.5 mm in X
 * and 0.7 mm in Y - which is where frame_give comes from (cfg.rs).
 *   So: the steps say where the carriage is asked to be; it is there, but no further than the
 * frame; while it is asked up to frame_give beyond, the motors turn all the same (the belt
 * stretches, and comes back when the steps do); a step that asks for more is lost - the
 * motor stalls (axis_blocked: no back-EMF, board_motor_sense()).
 */
/*
 * How far the carriage can go, asked to be at at[]: the frame; the filament cutter's stop
 * (xstop); and, with a hot end in the head, a nozzle changer's rack - its front, and inside a
 * place's opening the opening's sides.  Where it is now decides which of those it is up against.
 */
static void give_bounds(BoardState *s, const double at[2], double lo[2], double hi[2])
{
    const BoardDesc *d = s->d;
    const typeof(d->changer) *c = &d->changer;
    double x = coordinate(s, AXIS_X), y = coordinate(s, AXIS_Y);
    bool carries = false;
    int i, in = -1, toward = -1;

    for (i = 0; i < 2; i++) {
        lo[i] = d->travel[i][0];
        hi[i] = d->travel[i][1];
    }
    if (at[1] > d->xstop_y[0] && at[1] < d->xstop_y[1]) {
        hi[0] = MIN(hi[0], d->xstop);
    }
    for (i = 0; i < c->nplace && c->front > 0; i++) {
        carries |= s->w->hotend_at[i] == NPLACE;
        if (x >= c->place_x[i] + c->slot[0] - 1e-6 && x <= c->place_x[i] + c->slot[1] + 1e-6) {
            in = i;
        }
        if (at[0] >= c->place_x[i] + c->slot[0] && at[0] <= c->place_x[i] + c->slot[1]) {
            toward = i;
        }
    }
    if (!carries) {
        return;
    }
    if (y > c->front + 1e-6 && in >= 0) {
        /* in a place's opening: its sides */
        lo[0] = MAX(lo[0], c->place_x[in] + c->slot[0]);
        hi[0] = MIN(hi[0], c->place_x[in] + c->slot[1]);
    } else if (toward < 0 || in != toward) {
        hi[1] = MIN(hi[1], c->front);           /* before the rack's front, not at an opening */
    }
}

/* the carriage where the steps ask it to be (s->asked), but no further than the frame and what else stops it */
static void axis_give_place(BoardState *s)
{
    const BoardDesc *d = s->d;
    Axis *a = s->axis;
    double at[2], held[2], lo[2], hi[2];
    int i;

    if (d->corexy) {
        double ma = s->asked[0] / a[AXIS_X].steps_per_mm, mb = s->asked[1] / a[AXIS_Y].steps_per_mm;

        at[0] = (ma + mb) / 2;
        at[1] = (ma - mb) / 2;
    } else {
        at[0] = s->asked[0] / a[AXIS_X].steps_per_mm;
        at[1] = s->asked[1] / a[AXIS_Y].steps_per_mm;
    }
    give_bounds(s, at, lo, hi);
    for (i = 0; i < 2; i++) {
        held[i] = MAX(lo[i], MIN(hi[i], at[i]));
    }
    if (d->corexy) {
        s->w->pos[AXIS_X] = llrint((held[0] + held[1]) * a[AXIS_X].steps_per_mm);
        s->w->pos[AXIS_Y] = llrint((held[0] - held[1]) * a[AXIS_Y].steps_per_mm);
    } else {
        s->w->pos[AXIS_X] = llrint(held[0] * a[AXIS_X].steps_per_mm);
        s->w->pos[AXIS_Y] = llrint(held[1] * a[AXIS_Y].steps_per_mm);
    }
    cutter_update(s);
    kit_update(s);
    changer_update(s);
}

static void axis_step_give(BoardState *s, int axis, bool up)
{
    const BoardDesc *d = s->d;
    Axis *a = s->axis;
    int64_t asked[2];
    double at[2], held[2], lo[2], hi[2];
    int i;

    if (!s->asked_known) {
        s->asked[0] = s->w->pos[AXIS_X];
        s->asked[1] = s->w->pos[AXIS_Y];
        s->asked_known = true;
    }
    asked[0] = s->asked[0] + (axis == AXIS_X ? (up ? 1 : -1) : 0);
    asked[1] = s->asked[1] + (axis == AXIS_Y ? (up ? 1 : -1) : 0);
    if (d->corexy) {
        double ma = asked[0] / a[AXIS_X].steps_per_mm, mb = asked[1] / a[AXIS_Y].steps_per_mm;

        at[0] = (ma + mb) / 2;
        at[1] = (ma - mb) / 2;
    } else {
        at[0] = asked[0] / a[AXIS_X].steps_per_mm;
        at[1] = asked[1] / a[AXIS_Y].steps_per_mm;
    }
    give_bounds(s, at, lo, hi);
    for (i = 0; i < 2; i++) {
        /*
         * (how far the belt gives goes with how hard the motor pulls: with the current it is
         * run at just now - Creality's searches for the rack and the cutter turn it down)
         */
        int m = (a[axis].step_pin & 0xff) % 16 / 4;
        double pull = a[axis].motor_amps > 0 && m < 3 ? hypot(s->motor[m].i[0], s->motor[m].i[1]) / a[axis].motor_amps : 1;

        held[i] = MAX(lo[i], MIN(hi[i], at[i]));
        if (fabs(at[i] - held[i]) > d->frame_give[i] * MAX(0.2, MIN(2, pull))) {
            /*
             * The belt gives no more: the motor does not turn.  A stepper that is driven on
             * regardless does not stand for long: when the field has gone two full steps
             * more (half of its four-step round past where the rotor pulls hardest; with one
             * full step the homing at 50 mm/s lost steps before the firmware saw the stall,
             * and a Y homing then left X 0.4 mm off), the rotor falls back into step - four full steps behind
             * where it was asked to be, the belt slack again by as much - with a jolt, and
             * is carried along anew.  (Homing never gets there: the stall is noticed within
             * a few milliseconds.  A slow search for an obstacle does, and Creality's
             * looks for exactly these jolts with the accelerometer.)
             */
            s->axis_blocked[axis] = true;
            if (a[axis].motor_microsteps && ++s->refused[axis] >= 2 * a[axis].motor_microsteps) {
                s->refused[axis] = 0;
                s->asked[axis] -= (up ? 1 : -1) * 4 * a[axis].motor_microsteps;
                if (scribbler_getenv("WIRE_DEBUG")) {
                    fprintf(stderr, "motor at %.6f s: %s's falls back four full steps at x %.3f y %.3f\n",
                            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, axis == AXIS_X ? "stepper_x" : "stepper_y", held[0], held[1]);
                }
                axis_give_place(s);
            }
            return;
        }
    }
    s->axis_blocked[axis] = false;
    s->refused[axis] = 0;
    s->asked[0] = asked[0];
    s->asked[1] = asked[1];
    axis_give_place(s);
    axis_stop_update(s, axis);
}

static void axis_step(BoardState *s, int axis, int level)
{
    const BoardDesc *d = s->d;
    Axis *a = &s->axis[axis];
    bool both = a->driver >= 0 && (s->driver[a->driver].reg[CHOPCONF] & (1u << 29));
    bool up = pin_get(s, a->dir_pin) != a->dir_low_is_up;

    if (!level && !both) {
        return;
    }
    if (axis <= AXIS_Y && (d->frame_give[0] > 0 || d->frame_give[1] > 0)) {
        axis_step_give(s, axis, up);
        return;
    }
    if (axis == AXIS_E) {
        s->w->fpos[0] += up ? 1 : -1;
    }
    if (axis == AXIS_E && d->dock.n && s->w->tool_on != 1) {
        s->w->epos[0] += up ? 1 : -1;           /* the first head's extruder turns in its dock: nothing lands on the part */
        return;
    }
    s->w->pos[axis] += up ? 1 : -1;
    if (d->sensorless && axis <= AXIS_Y) {
        double x = coordinate(s, AXIS_X), y = coordinate(s, AXIS_Y);

        if (x < d->travel[0][0] || x > d->travel[0][1] || y < d->travel[1][0] || y > d->travel[1][1]) {
            s->w->pos[axis] -= up ? 1 : -1;     /* against the frame: the motor does not turn */
            s->axis_blocked[axis] = true;
            if (a->driver >= 0) {               /* (a motor the chip drives itself has no driver to say so) */
                driver_stall(&s->driver[a->driver]);
            }
            return;
        }
    }
    if (axis == AXIS_Z && d->z_stall_at > 0 && coordinate(s, AXIS_Z) > d->z_stall_at) {
        s->w->pos[axis] -= up ? 1 : -1;         /* the bed is at the bottom: the motor does not turn */
        s->axis_blocked[axis] = true;
        if (a->driver >= 0) {
            driver_stall(&s->driver[a->driver]);
        }
        return;
    }
    s->axis_blocked[axis] = false;
    axis_stop_update(s, axis);
    if (axis == AXIS_X || (kit_lever(d) && axis <= AXIS_Y)) {
        cutter_update(s);                       /* (the K1 kit's lever is struck along Y) */
    }
    if ((kit_lever(d) || d->kit.nregion) && axis <= AXIS_Z) {
        kit_update(s);
    }
    if (axis <= AXIS_Y) {
        changer_update(s);
        docks_update(s);
    }
    if (axis == AXIS_E && d->changer.nplace && s->clamp_motor) {
        /* the extruder's motor works the changer's clamp */
        s->clamp_way = MAX(0, MIN(2 * d->changer.clamp_travel, s->clamp_way + (up ? -1 : 1) / a->steps_per_mm));
        changer_head(s);
    }
    if (axis == AXIS_Z) {
        probe_descent(s, up);
        zlimit_update(s);
        touch_check(s);
        probe_check(s);
        pad_check(s);
        if (d->naprobe) {
            ap_descent(s, up);
            ap_check(s);
        }
    } else if (axis <= AXIS_Y && (d->nz || d->pad.pin != NOPIN)) {
        /* under a gantry that is not level, and beside a pad, going sideways changes what they read */
        probe_check(s);
        pad_check(s);
    }
    if (axis <= AXIS_Y && d->naprobe) {
        ap_check(s);                            /* an attached probe beside the nozzle: over another part of the bed */
    }
}

/*
 * A switch probe on another chip than the Z motor (the Sovol SV08's, on its tool head): while
 * Z comes down on it Klipper has its 25 ms to pass each chip's "still homing" on to the
 * other, as with a CR-Touch (touch_update()) - and nothing here says that it is probing but
 * the descent itself.  So: from Z's first step down until it goes up again or has stood for
 * 50 ms, time passes slower by SCRIBBLER_PROBE_SLOW.  (A print's hop back down is slowed too:
 * a few tens of milliseconds each.)  Seen without it on the SV08: "Communication timeout
 * during homing z", Klipper on the emulated board silent for 26 ms in the middle of the
 * exchange; and with the slowing only after the first half millimetre: the same in a
 * levelling's first hundred milliseconds, Klipper 12 ms late while it sent the move's steps.
 */
#define DESCENT_REST_NS (50 * SCALE_MS)

static void probe_descent(BoardState *s, bool up)
{
    const BoardDesc *d = s->d;

    if (d->probe.pin == NOPIN || d->probe.pin >> 8 == s->axis[AXIS_Z].step_pin >> 8) {
        return;
    }
    if (up) {
        s->down_steps = 0;
        if (s->down_slow) {
            s->down_slow = false;
            board_slow(s, SLOW_PROBE, false, "Z goes up again");
        }
        return;
    }
    s->down_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->down_steps++;
    if (!s->down_slow) {
        s->down_slow = true;
        board_slow(s, SLOW_PROBE, true, "Z comes down on a probe that another chip reads");
    }
}

static void probe_descent_rest(BoardState *s, int64_t now)
{
    if (s->down_steps && now - s->down_at > DESCENT_REST_NS) {
        s->down_steps = 0;
        if (s->down_slow) {
            s->down_slow = false;
            board_slow(s, SLOW_PROBE, false, "Z stands");
        }
    }
}

#include "probe_attached.c.inc"

/* a step of the second, third or fourth motor of a gantry on four */
static void zmotor_step(BoardState *s, int n, int level)
{
    const BoardDesc *d = s->d;
    bool both = d->zmotor[n].driver >= 0 && d->zmotor[n].driver < NDRIVER && (s->driver[d->zmotor[n].driver].reg[CHOPCONF] & (1u << 29));
    bool up = pin_get(s, d->zmotor[n].dir_pin) != d->zmotor[n].dir_low_is_up;

    if (!level && !both) {
        return;
    }
    s->w->zpos[n] += up ? 1 : -1;
    touch_check(s);
    probe_check(s);
    pad_check(s);
    if (d->naprobe) {
        ap_check(s);
    }
}

/*
 * ---- motors the mainboard's chip drives itself (the K3's X, Y and Z) ----
 * No driver chips: the chip switches each coil between its bridges and measures the coil's
 * current, 20000 times a second, and its firmware regulates the current to turn with the
 * angle Klipper's steps command (~/scribbler-work/src/k3-controller.md, 2).  Here is the motor as
 * those two see it: asked at every measurement (gd32h737.c) with the voltages the coils had
 * since the one before, it says what the two current-sense inputs read.
 *   A coil is a resistance and an inductance in a row with the voltage the turning rotor
 * makes in it (the back-EMF): over a step of time t at constant voltage v the current goes
 * i -> i * k + (v - e) / R * (1 - k), k = exp(-R t / L).
 *   The rotor: a two-phase stepper's rotor stands where the coils' field points (no load
 * here: no friction, no inertia to speak of at these speeds), so its electrical angle follows
 * the angle of the current vector (i0, i1) - through a tracker that follows angle and speed
 * (natural frequency 200 Hz, so that it turns smoothly through the microsteps and is not a
 * step behind at speed).  Turning at w (electrical rad/s) it makes e = K w (-sin a, cos a)
 * in the two coils, K = motor_km / (full steps a turn / 4): a quarter turn ahead of the
 * current, which is what an unloaded motor's back-EMF is.
 *   Against the frame (the axis' last step did not move it: axis_step()) the rotor stands
 * still wherever the field points: no back-EMF.  That is all the firmware has to find the end
 * of an axis by ("stall": current times back-EMF below a threshold [0x0 in the mainboard's
 * firmware]); the IMU on the tool head then tells it when exactly.
 *   The sense input: the amplifier's 1.65 V for no current, motor_sense V/A; the resistor sits
 * in the bridge's supply, so it sees the coil's current the way round the bridge is switched:
 * times the sign of the voltage applied (the firmware turns it back by the same rule [0xe9c]).
 * Left out: torque, inertia, load angle, resonance, the bridges' dead time, saturation, heat.
 * With the bridges off the current dies away and nothing is induced (the diodes' path is not
 * modelled).
 */
#define MOTOR_TRACK_HZ  200.0
#define MOTOR_SENSE_MID 1.65

/*
 * ---- a filament selector on the tool head (the SPARKX i8) ----
 *
 * As the tool head's firmware drives it (read from noz0_110_G31-noz0_031_000, its handlers of
 * selector_sel and its 1 ms sampler): the motor on two plain output pins - forward with the
 * first high, back with the second, braked with both high, off with both low (20 ms after a
 * stop); the three light barriers read as one pattern, which must stay 10 ms, and only the
 * pattern of the next place in the direction of travel counts, not sooner than 200 ms after
 * the start or the last place.  The firmware learns where the disc is only once, when Klipper
 * configures it (an unknown pattern counts as the first place), so the disc keeps its angle
 * across the chip's restarts (it is in the world, as the person at the printer would find it).
 * The disc stands where the motor left it: no inertia, no detent.
 */
static void selector_show(BoardState *s)
{
    const BoardDesc *d = s->d;
    int k = selector_place(s->w->sel_angle, d->sel.npos), i;

    for (i = 0; i < 3; i++) {
        pin_set(s, d->sel.photo[i], k < 0 ? d->sel.dark[i] : d->sel.level[k][i]);
    }
}

/* the disc turned on to now, by the motor as its pins have stood since it was last looked at */
static void selector_move(BoardState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->w->sel_angle = selector_turn(s->w->sel_angle, s->sel_pin[0], s->sel_pin[1], (now - s->sel_at) / 1e9);
    s->sel_at = now;
}

static void selector_tick(void *opaque)
{
    BoardState *s = opaque;

    selector_move(s);
    selector_show(s);
    if (s->w->sel_dir) {
        timer_mod(s->sel_timer, s->sel_at + SCALE_MS);
    }
}

static void selector_pin(BoardState *s, int which, int level)
{
    selector_move(s);
    s->sel_pin[which] = level;
    s->w->sel_dir = selector_dir(s->sel_pin[0], s->sel_pin[1]);
    selector_show(s);
    if (s->w->sel_dir) {
        timer_mod(s->sel_timer, s->sel_at + SCALE_MS);
    } else {
        timer_del(s->sel_timer);
    }
}

static void board_motor_sense(void *opaque, int motor, bool driven, const double volts[2], double seconds, double sense[2])
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    typeof(s->motor[0]) *m = &s->motor[motor];
    const Axis *a = NULL;
    double k, e[2], amp, wn = 2 * M_PI * MOTOR_TRACK_HZ;
    int i, axis = -1;

    sense[0] = sense[1] = MOTOR_SENSE_MID;
    for (i = 0; i < NAXIS && motor < 3; i++) {
        if (s->axis[i].motor_r > 0 && s->axis[i].step_pin == P(l->index, 'J', 4 * motor)) {
            a = &s->axis[i];
            axis = i;
        }
    }
    if (!a || seconds <= 0) {
        return;
    }
    e[0] = e[1] = 0;
    if (driven) {
        double kv = a->motor_km / (a->motor_steps / 4.0) * m->speed;

        e[0] = -kv * sin(m->angle);
        e[1] = kv * cos(m->angle);
    }
    k = exp(-a->motor_r * seconds / a->motor_l);
    for (i = 0; i < 2; i++) {
        m->i[i] = m->i[i] * k + (driven ? (volts[i] - e[i]) / a->motor_r * (1 - k) : 0);
        sense[i] = MOTOR_SENSE_MID + (driven && volts[i] < 0 ? -1 : 1) * m->i[i] * a->motor_sense;
    }
    amp = hypot(m->i[0], m->i[1]);
    if (s->axis_blocked[axis] || !driven || amp < 0.05) {
        m->speed = 0;               /* held by the frame, or no field to follow */
    } else {
        double err = remainder(atan2(m->i[1], m->i[0]) - m->angle, 2 * M_PI);

        m->speed += wn * wn * err * seconds;
        m->angle = remainder(m->angle + (m->speed + 2 * wn * err) * seconds, 2 * M_PI);
    }
}

/*
 * The eddy-current sensor's frequency (the K3; gd32h737.c asks for it).  From the firmware and
 * Creality's xyz_offset module only what they accept is known: 1.0 to 1.5 MHz, and a change
 * of 8 to 100 kHz between "nozzle away" and "nozzle over the sensor" that has one smooth
 * maximum as the nozzle is passed across (~/scribbler-work/src/k3-controller.md 4.6).  So, ours:
 * the description's hz with nothing near, and with the nozzle's tip at distance r from the
 * coil's middle and height z over it, rise * exp(-r^2 / 2 width^2) * exp(-z / reach) more -
 * metal near the coil raises an oscillator's frequency.  Every hot end's tip is where the
 * head is (no hot end is a little off, which is what the printer measures this for).
 */
static double board_capture_hz(void *opaque, int chip_pin)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    const typeof(s->d->eddy) *e = &s->d->eddy;
    double dx, dy, z;

    if (e->capture_pin != (l->index << 8 | chip_pin) || !s->eddy_on) {
        return 0;
    }
    dx = coordinate(s, AXIS_X) - e->x;
    dy = coordinate(s, AXIS_Y) - e->y;
    z = MAX(0, nozzle_height(s));
    return e->hz + e->rise * exp(-(dx * dx + dy * dy) / (2 * e->width * e->width)) * exp(-z / e->reach);
}

static void board_pin_out(void *opaque, int chip_pin, int level)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    const BoardDesc *d = s->d;
    int pin = l->index << 8 | chip_pin, i, k;

    if (pin == d->lcd.clk) {
        lcd_clock(s, level);
        return;
    }
    if (pin == d->buzzer && d->buzzer != NOPIN) {
        buzzer_pin(s, level);
        return;
    }
    if (d->lcd.clk != NOPIN && (pin == d->lcd.mosi || pin == d->lcd.cs || pin == d->lcd.a0 || pin == d->lcd.rst)) {
        if (pin == d->lcd.rst && level == 0) {
            lcd_reset(s);
        }
        return;                                 /* looked at when the clock rises */
    }
    for (i = 0; i < NAXIS; i++) {
        if (pin == s->axis[i].step_pin && level >= 0) {
            axis_step(s, i, level);
            return;
        }
    }
    for (i = 1; i < d->nz; i++) {
        if (pin == d->zmotor[i].step_pin && level >= 0) {
            zmotor_step(s, i, level);
            return;
        }
    }
    for (i = 1; i < d->dock.n; i++) {
        /* the further tool heads' extruders: what the one on the carriage feeds is the E axis' filament */
        if (pin == d->dock.ext[i].step_pin && level >= 0) {
            int dr = d->dock.ext[i].driver;
            bool up = pin_get(s, d->dock.ext[i].dir_pin) != d->dock.ext[i].dir_low_is_up;

            if (level || (dr >= 0 && (s->driver[dr].reg[CHOPCONF] & (1u << 29)))) {
                *(s->w->tool_on == i + 1 ? &s->w->pos[AXIS_E] : &s->w->epos[i]) += up ? 1 : -1;
                s->w->fpos[i] += up ? 1 : -1;
            }
            return;
        }
    }
    for (i = 0; i < d->ndriver; i++) {
        if (pin == s->driver[i].tx_pin && s->driver[i].timer) {
            driver_pin(&s->driver[i], level);
            return;
        }
    }
    if (d->sel.npos && (pin == d->sel.motor[0] || pin == d->sel.motor[1])) {
        selector_pin(s, pin == d->sel.motor[1], level);
        return;
    }
    if (pin == d->touch_control) {
        touch_control(s, level);
        return;
    }
    if (d->naprobe && ap_pin_out(s, pin, level)) {
        return;
    }
    if (d->eddy.capture_pin != NOPIN && pin == d->eddy.enable_pin) {
        s->eddy_on = level > 0;
        return;
    }
    if (d->changer.nplace && pin == d->changer.clamp_enable) {
        bool on = level >= 0 && (level > 0) == d->changer.clamp_enable_on;

        if (on != s->clamp_motor) {
            s->clamp_motor = on;
            s->clamp_way = 0;                   /* off: the clamp springs shut; on: it starts from shut */
            changer_head(s);
        }
        return;
    }
    for (i = 0; i < d->ngauge; i++) {
        if (pin == d->gauge[i].clock_pin && s->gauge[i].timer) {
            gauge_clock(&s->gauge[i], level);
            return;
        }
        if (pin == d->gauge[i].data_pin && d->gauge[i].cs1237) {
            s->gauge[i].from_chip = level;      /* the chip's turn on the data line */
            return;
        }
    }
    /*
     * Two accelerometers on one chip may share clock and data lines: each is shown the
     * edge, the one whose select line is low takes it.
     */
    for (i = k = 0; i < NACCEL; i++) {
        k |= accel_pin(&s->accel[i], pin, level);
    }
    if (k) {
        return;
    }
    for (i = 0; i < NLED; i++) {
        if (pin == d->led[i].pin) {
            led_pin(s, i, level);
            return;
        }
    }
    for (i = 0; i < NI2C; i++) {
        if (i2c_pin(&s->i2c[i], pin, level)) {
            return;
        }
    }
    for (i = 0; i < 2 + d->nhotend_more; i++) {
        Heater *h = heater_at(s, i);

        if (pin != h->pin) {
            continue;
        }
        heater_advance(s, h);
        h->on = (level > 0) != h->low;
        heat_edge(&h->run, h->on, h->since, h->temp);
        if (h->on) {
            qatomic_or(&s->w->heat_on, 1 << i);
        } else {
            qatomic_and(&s->w->heat_on, ~(1 << i));
        }
        return;
    }
    {
        bool a_fan = false;

        for (i = 0; i < NFAN * 2; i++) {        /* two fans may hang on one pin: no early way out */
            if (pin == d->fan[i / 2].drive[i % 2]) {
                bool on = (level > 0) != d->fan[i / 2].drive_low;

                s->fan_high[i / 2] = on;
                if (on) {
                    s->fan_on_at[i / 2] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                    if (s->fan_timer && !timer_pending(s->fan_timer) && fan_wanted(s, s->fan_on_at[i / 2])) {
                        timer_mod(s->fan_timer, s->fan_on_at[i / 2] + FAN_TICK_NS);
                    }
                }
                a_fan = true;
            }
        }
        if (a_fan) {
            return;
        }
    }
    for (i = 0; i < 2; i++) {
        if (pin == d->wire[i]) {                /* what one chip puts on the trace the other reads */
            if (scribbler_getenv("WIRE_DEBUG")) {
                fprintf(stderr, "wire at %.6f s: %s %s (its pull: %d)\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, d->mcu_name[l->index],
                        level < 0 ? "lets go" : level ? "high" : "low", gd32_pin_pull(pin_mcu(s, pin), pin & 0xff));
            }
            if (level < 0) {
                /* let go: what is left on the trace from this end is the chip's own pull resistor, if it is on */
                level = gd32_pin_pull(pin_mcu(s, pin), pin & 0xff);
            }
            s->w->wire[i] = level;
            pin_set(s, d->wire[!i], level);
            board_notify(s, d->wire[!i]);
            return;
        }
    }
    qemu_log_mask(LOG_TRACE, "%s: P%c%d %s\n", d->mcu_name[l->index], 'A' + chip_pin / 16, chip_pin % 16,
                  level < 0 ? "released" : level ? "high" : "low");
}

/*
 * ---- a screen the chip draws itself, and its knob ----
 * The Sovol SV08's standard screen: a UC1701 LCD of 128 x 64 dots that the main controller
 * chip writes over a software SPI bus (clock, data, chip select, and "A0": low for a command
 * byte, high for a byte of picture), first by Sovol's start code (a boot picture) and then by
 * Klipper's display code through its spi_send commands.  A byte is taken bit by bit on the
 * clock's rising edges while chip select is low.
 *   The controller's memory: 8 pages of 132 columns, a byte a column, bit 0 the top dot.
 *   Commands: 0xb0+n page, 0x10+n and 0x00+n the column's high and low half, 0xa0/0xa1
 *   columns left to right or mirrored, 0xc0/0xc8 rows bottom up or top down, 0xa6/0xa7 dark
 *   on light or inverted, 0xa4/0xa5 normal or every dot on, 0xae/0xaf off or on, 0xe2 reset;
 *   0x81, 0xf8, 0xac and 0xad take a second byte (contrast, booster, indicator), which is
 *   ignored here.
 *   Klipper sets it up with 0xa0 and 0xc8, and so does Sovol's start code: that is "upright".
 * The picture is the emulator's display (a QEMU console, so "-vnc" shows it), four pixels a
 * dot.  The knob: a turn of the mouse wheel is one detent - the two encoder lines go through
 * their four steps, 5 ms apart (Klipper looks every 2 ms) - and the left button is the press.
 *   The beeper beside it is the printer's buzzer: buzzer_pin() below.
 */
#define LCD_W       128
#define LCD_H       64
#define LCD_ZOOM    4
#define LCD_DARK    0xff10206c      /* the panel: blue, its dots white */
#define LCD_LIGHT   0xfff4f8ff
#define LCD_OFF     0xff081030
#define KNOB_STEP_NS (5 * SCALE_MS)

static void lcd_reset(BoardState *s)
{
    memset(s->lcd.ram, 0, sizeof(s->lcd.ram));
    s->lcd.page = s->lcd.col = s->lcd.nbits = s->lcd.want = 0;
    s->lcd.on = s->lcd.invert = s->lcd.mirror = s->lcd.all = false;
    s->lcd.upright = true;
    s->lcd.dirty = true;
}

static void lcd_byte(BoardState *s, uint8_t b, bool picture)
{
    if (picture) {
        s->lcd.ram[s->lcd.page & 7][MIN(s->lcd.col, 131)] = b;
        s->lcd.col = MIN(s->lcd.col + 1, 131);
        s->lcd.dirty = true;
        return;
    }
    if (s->lcd.want) {
        s->lcd.want = 0;
        return;
    }
    switch (b) {
    case 0x00 ... 0x0f: s->lcd.col = (s->lcd.col & 0xf0) | (b & 15); break;
    case 0x10 ... 0x1f: s->lcd.col = (s->lcd.col & 0x0f) | (b & 15) << 4; break;
    case 0xb0 ... 0xbf: s->lcd.page = b & 15; break;
    case 0xa0: case 0xa1: s->lcd.mirror = b & 1; break;
    case 0xc0: case 0xc8: s->lcd.upright = b & 8; break;
    case 0xa6: case 0xa7: s->lcd.invert = b & 1; break;
    case 0xa4: case 0xa5: s->lcd.all = b & 1; break;
    case 0xae: case 0xaf: s->lcd.on = b & 1; break;
    case 0xe2: lcd_reset(s); break;
    case 0x81: case 0xf8: case 0xac: case 0xad: s->lcd.want = b; break;
    }
    s->lcd.dirty = true;
}

/*
 * The buzzer on a controller chip's pin ([output_pin beeper]: the SV08's, beside its LCD).
 * What it does is found from the pin's edges (ToneWatch, ../misc/scribbler_sound.h) and told
 * to the launcher, which plays it; here it is counted, said on stderr with how long it
 * sounded, and in "status" ("beeper": on, beeps, hz).
 */
static void buzzer_say(void *opaque, const char *name, int64_t wall_us, int64_t ns, int hz, int duty)
{
    BoardState *s = opaque;

    if (hz && !s->tone_since) {
        s->tone_since = ns ? ns : 1;
    } else if (!hz && s->tone_since) {
        fprintf(stderr, "beeper at %.3f s: sounded for %.1f ms (%u so far)\n", ns / 1e9, (ns - s->tone_since) / 1e6, s->tone.changes);
        s->tone_since = 0;
    }
    sound_log(name, wall_us, ns, hz, duty);
}

static void buzzer_arm(BoardState *s, int64_t at)
{
    if (at && !timer_pending(s->tone_timer)) {
        timer_mod(s->tone_timer, at);
    }
}

static void buzzer_tick(void *opaque)
{
    BoardState *s = opaque;

    buzzer_arm(s, tone_tick(&s->tone, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

static void buzzer_pin(BoardState *s, int level)
{
    if (!s->tone_timer) {
        s->tone.name = "beeper";
        s->tone.own_hz = s->d->buzzer_pwm ? 0 : TONE_ACTIVE_HZ;
        s->tone.say = buzzer_say;
        s->tone.opaque = s;
        s->tone_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, buzzer_tick, s);
    }
    buzzer_arm(s, tone_edge(&s->tone, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), g_get_real_time(), level));
}

static void lcd_clock(BoardState *s, int level)
{
    const BoardDesc *d = s->d;

    if (level != 1 || (d->lcd.cs != NOPIN && pin_get(s, d->lcd.cs))) {
        if (d->lcd.cs != NOPIN && pin_get(s, d->lcd.cs)) {
            s->lcd.nbits = 0;                   /* not selected: a byte half sent is forgotten */
        }
        return;
    }
    s->lcd.byte = s->lcd.byte << 1 | pin_get(s, d->lcd.mosi);
    if (++s->lcd.nbits == 8) {
        s->lcd.nbits = 0;
        lcd_byte(s, s->lcd.byte, d->lcd.a0 != NOPIN && pin_get(s, d->lcd.a0));
    }
}

static bool lcd_draw(void *opaque)
{
    BoardState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->lcd.con);
    int x, y, i;

    if (!s->lcd.dirty || surface_width(surface) != LCD_W * LCD_ZOOM || surface_height(surface) != LCD_H * LCD_ZOOM) {
        return true;
    }
    s->lcd.dirty = false;
    for (y = 0; y < LCD_H; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)surface_data(surface) + y * LCD_ZOOM * surface_stride(surface));
        int ry = s->lcd.upright ? y : LCD_H - 1 - y;

        for (x = 0; x < LCD_W; x++) {
            int col = s->lcd.mirror ? 131 - x : x;
            bool dot = (s->lcd.ram[ry / 8][col] >> (ry % 8) & 1) || s->lcd.all;
            uint32_t c = !s->lcd.on ? LCD_OFF : dot != s->lcd.invert ? LCD_LIGHT : LCD_DARK;

            for (i = 0; i < LCD_ZOOM; i++) {
                row[x * LCD_ZOOM + i] = c;
            }
        }
        for (i = 1; i < LCD_ZOOM; i++) {
            memcpy((uint8_t *)row + i * surface_stride(surface), row, LCD_W * LCD_ZOOM * 4);
        }
    }
    qemu_console_update(s->lcd.con, 0, 0, LCD_W * LCD_ZOOM, LCD_H * LCD_ZOOM);
    return true;
}

static void lcd_invalidate(void *opaque)
{
    BoardState *s = opaque;

    s->lcd.dirty = true;
}

static const GraphicHwOps lcd_ops = {
    .gfx_update = lcd_draw,
    .invalidate = lcd_invalidate,
};

/* the encoder's two lines in the four steps of a detent, one way round */
static void knob_step(void *opaque)
{
    static const uint8_t lines[4][2] = { { 0, 1 }, { 0, 0 }, { 1, 0 }, { 1, 1 } };
    BoardState *s = opaque;
    const BoardDesc *d = s->d;
    bool back = s->lcd.knob_turns < 0;

    if (!s->lcd.knob_turns) {
        return;
    }
    pin_set(s, d->lcd.enc[back], lines[s->lcd.knob_phase][0]);
    pin_set(s, d->lcd.enc[!back], lines[s->lcd.knob_phase][1]);
    if (++s->lcd.knob_phase == 4) {
        s->lcd.knob_phase = 0;
        s->lcd.knob_turns += back ? 1 : -1;
    }
    if (s->lcd.knob_turns) {
        timer_mod(s->lcd.knob_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + KNOB_STEP_NS);
    }
}

static void knob_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    BoardState *s = BOARDS_MACHINE(qdev_get_machine());
    const BoardDesc *d = s->d;

    if (evt->type != INPUT_EVENT_KIND_BTN) {
        return;
    }
    if (evt->btn.button == INPUT_BUTTON_LEFT && d->lcd.click != NOPIN) {
        pin_set(s, d->lcd.click, evt->btn.down != d->lcd.click_low);
    } else if ((evt->btn.button == INPUT_BUTTON_WHEEL_UP || evt->btn.button == INPUT_BUTTON_WHEEL_DOWN) && evt->btn.down &&
               d->lcd.enc[0] != NOPIN && d->lcd.enc[1] != NOPIN) {
        /* a few detents may wait their turn; a wheel spun round does not go on for seconds */
        /*
         * Which way: the wheel down is a turn to the right, and that goes down a list in
         * Sovol's menu (their Klipper has the two ways exchanged against Klipper's own, with
         * the encoder's pins named the other way round in their printer.cfg; which of the
         * board's two lines leads on a real SV08 turned clockwise has not been seen - this
         * is chosen so that right is down the list with Sovol's firmware and configuration).
         */
        int way = evt->btn.button == INPUT_BUTTON_WHEEL_UP ? 1 : -1;

        if (!s->lcd.knob_turns) {
            s->lcd.knob_turns = way;
            knob_step(s);
        } else if ((s->lcd.knob_turns > 0) == (way > 0) && abs(s->lcd.knob_turns) < 8) {
            s->lcd.knob_turns += way;
        }
    }
}

static const QemuInputHandler knob_input = {
    .name = "the printer's knob",
    .mask = INPUT_EVENT_MASK_BTN,
    .event = knob_event,
};

static void lcd_init(BoardState *s)
{
    const BoardDesc *d = s->d;
    int i;

    if (d->lcd.clk == NOPIN || !pin_here(s, d->lcd.clk)) {
        return;
    }
    lcd_reset(s);
    s->lcd.con = qemu_graphic_console_create(NULL, 0, &lcd_ops, s);
    qemu_console_resize(s->lcd.con, LCD_W * LCD_ZOOM, LCD_H * LCD_ZOOM);
    s->lcd.knob_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, knob_step, s);
    for (i = 0; i < 2; i++) {
        if (d->lcd.enc[i] != NOPIN) {
            pin_set(s, d->lcd.enc[i], 1);
        }
    }
    if (d->lcd.click != NOPIN) {
        pin_set(s, d->lcd.click, d->lcd.click_low);
    }
    qemu_input_handler_activate(qemu_input_handler_register(DEVICE(&s->mcu[s->chip].armv7m), &knob_input));
}

static void board_init(BoardState *s)
{
    const BoardDesc *d = s->d;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    s->room = 24;
    memcpy(s->axis, d->axis, sizeof(s->axis));
    if (s->chip == 0) {
        /*
         * The emulator with the first chip sets the scene: where the head was left -
         * somewhere over the bed, the nozzle a little above it - and a cold printer.
         */
        if (d->corexy) {
            s->w->pos[AXIS_X] = (d->start[0] + d->start[1]) * s->axis[AXIS_X].steps_per_mm;
            s->w->pos[AXIS_Y] = (d->start[0] - d->start[1]) * s->axis[AXIS_Y].steps_per_mm;
        } else {
            s->w->pos[AXIS_X] = d->start[0] * s->axis[AXIS_X].steps_per_mm;
            s->w->pos[AXIS_Y] = d->start[1] * s->axis[AXIS_Y].steps_per_mm;
        }
        s->w->pos[AXIS_Z] = d->start[2] * s->axis[AXIS_Z].steps_per_mm;
        s->w->pos[AXIS_E] = 0;
        {
            /* a gantry on four motors is not level when it is switched on: its corners this much (mm) off the first */
            static const double askew[NZMOTOR] = { 0, 0.9, -0.6, 0.4 };

            for (i = 1; i < d->nz; i++) {
                s->w->zpos[i] = (d->start[2] + askew[i]) * d->zmotor[i].steps_per_mm;
            }
            s->w->pad_hit = 0;
        }
        s->w->temp[0] = s->w->temp[1] = s->room;
        for (i = 0; i < NHOTEND_MORE; i++) {
            s->w->temp_more[i] = s->room;
        }
        s->w->wire[0] = s->w->wire[1] = -1;
        s->w->touch_down = s->w->touch_mode = s->w->touch_hit = 0;
        s->w->slow = 0;
        s->w->lag_pct = 0;
        memset(s->w->lag_us, 0, sizeof(s->w->lag_us));
        s->w->heat_on = s->w->fan_run = s->w->probe_hit = 0;
        s->w->filament_out = s->w->fan_blocked = s->w->therm_open = s->w->heater_dead = 0;
        s->w->bed_tilt[0] = s->w->bed_tilt[1] = s->w->bed_bow = 0;
        for (i = 0; i < NPLACE; i++) {
            s->w->hotend_at[i] = i == d->changer.in_head ? NPLACE : i;
        }
        s->w->clamp_open = s->w->head_sees = 0;
        /* tool heads with docks: all in their docks, the plate on, the nozzles where the description puts them */
        s->w->tool_on = s->w->head_out = s->w->dock_jam = s->w->dock_in = s->w->plate_off = 0;
        for (i = 0; i < NPLACE; i++) {
            s->w->epos[i] = 0;
            for (int c = 0; c < 3; c++) {
                s->w->head_off[i][c] = d->dock.off[i][c];
            }
        }
        memset(s->w->led_bytes, 0, sizeof(s->w->led_bytes));
        s->w->sel_angle = 0;                    /* a filament selector at its first place */
        ap_world_reset(s);                      /* attached probes: stowed, untriggered */
    }
    probe_update(s);
    for (i = 0; i < NAXIS; i++) {
        axis_stop_update(s, i);
    }
    zlimit_update(s);
    cutter_update(s);
    s->hotend = d->hotend;
    s->bed = d->bed;
    s->hotend.temp = s->bed.temp = s->room;
    s->hotend.since = s->bed.since = now;
    for (i = 0; i < d->nhotend_more; i++) {
        s->hotend_more[i] = d->hotend_more[i];
        s->hotend_more[i].temp = s->room;
        s->hotend_more[i].since = now;
    }
    for (i = 0; i < 2 + d->nhotend_more; i++) {
        heat_run_init(&heater_at(s, i)->run, d->heat_boost, d->heat_scale);
    }
    for (i = 0; i < NI2C; i++) {
        I2cDev *dev = &s->i2c[i];

        dev->board = s;
        dev->scl_pin = d->i2c[i].scl;
        dev->sda_pin = d->i2c[i].sda;
        dev->address = d->i2c[i].address;
        dev->pins = d->i2c[i].pins;
        dev->latch = 0xff;
        dev->scl = dev->sda = true;
        dev->present = pin_here(s, dev->scl_pin) && pin_here(s, dev->sda_pin);
        if (dev->present) {                     /* the bus's pull-up resistors */
            gd32_set_idle(pin_mcu(s, dev->scl_pin), dev->scl_pin & 0xff, 1);
            gd32_set_idle(pin_mcu(s, dev->sda_pin), dev->sda_pin & 0xff, 1);
        }
    }
    for (i = 0; i < d->nlevel; i++) {
        pin_set(s, d->level[i].pin, d->level[i].level);
    }
    changer_update(s);
    changer_head(s);
    for (i = 0; i < d->ndriver; i++) {
        Driver *dr = &s->driver[i];

        dr->board = s;
        dr->tx_pin = d->driver[i].tx_pin;
        dr->rx_pin = d->driver[i].rx_pin;
        dr->diag_pin = d->driver[i].diag_pin;
        dr->version = d->driver[i].version;
        dr->spi_bus = d->driver[i].spi_bus;
        dr->cs_pin = d->driver[i].cs_pin;
        dr->diag_low = d->driver[i].diag_low;
        if (dr->cs_pin != NOPIN) {
            /* on an SPI bus: no serial line to listen on */
            if (pin_here(s, dr->cs_pin)) {
                dr->stall_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_stall_end, dr);
                pin_set(s, dr->diag_pin, dr->diag_low);
            }
            continue;
        }
        if (!pin_here(s, dr->tx_pin)) {
            continue;
        }
        dr->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_timer, dr);
        dr->uart_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_uart_answer, dr);
        tmc_trace = g_strcmp0(scribbler_getenv("TMC_TRACE"), "1") == 0;
        dr->stall_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_stall_end, dr);
        if (dr->rx_pin == dr->tx_pin) {
            gd32_set_idle(pin_mcu(s, dr->rx_pin), dr->rx_pin & 0xff, 1);
        } else {
            pin_set(s, dr->rx_pin, 1);
        }
        pin_set(s, dr->diag_pin, 0);
    }
    for (i = 0; i < 4; i++) {
        pin_set(s, d->held_low[i], 0);
        pin_set(s, d->held_high[i], 1);
    }
    pad_update(s);
    for (i = 0; i < NFAN; i++) {
        s->fan_on_at[i] = -NANOSECONDS_PER_SECOND;
        pin_set(s, d->fan[i].tach, 0);
    }
    s->fan_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fan_tick, s);
    timer_mod(s->fan_timer, now + SCALE_MS);
    if (s->world_path) {
        s->lag_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lag_tick, s);
        timer_mod(s->lag_timer, now + NANOSECONDS_PER_SECOND);     /* not while the emulators are being started */
    }
    s->mains_lost = -1;
    memset(s->wheel_told, -1, sizeof(s->wheel_told));
    if (s->d && pin_here(s, s->d->mains.pin) && s->d->mains.hz > 0) {
        s->mains_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mains_tick, s);
        timer_mod(s->mains_timer, now + SCALE_MS);
    }
    kw_reset(&s->kw);
    if (scribbler_getenv("KW_TRACE") && s->d) {
        /* SCRIBBLER_KW_TRACE=PREFIX: the moves that arrive with the chip's queue nearly full, into PREFIX-CHIP.log */
        g_autofree char *path = g_strdup_printf("%s-%s.log", scribbler_getenv("KW_TRACE"), s->d->mcu_name[s->chip]);

        s->kw.trace = fopen(path, "a");
    }
    s->stall_chip = -1;
    if (s->world_path) {
        QemuThread beat;

        qatomic_set(&s->w->beat_rt[s->chip], get_clock_realtime());
        qemu_thread_create(&beat, "stall-beat", stall_beat, s, QEMU_THREAD_DETACHED);
    }
    s->kw_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kw_tick, s);
    timer_mod(s->kw_timer, now + NANOSECONDS_PER_SECOND);
    s->touch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, touch_pulse_end, s);
    touch_update(s);
    ap_init(s);
    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        a->board = s;
        a->d = &d->accel[i];
        if (!pin_here(s, a->d->cs)) {
            continue;
        }
        a->clk = true;
        a->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, accel_sample, a);
        if (a->d->lsm6dso) {
            a->words = g_malloc0(sizeof(a->words[0]) * LSM_WORDS);
            a->talk_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lsm_left_alone, a);
            lsm_reset(a);
        } else if (a->d->lis2dw) {
            lis2dw_reset(a);
        } else {
            a->reg[0x2c] = 0x0a;
        }
    }
    for (i = 0; i < d->ngauge; i++) {
        Gauge *g = &s->gauge[i];

        g->board = s;
        g->index = i;
        if (!pin_here(s, d->gauge[i].clock_pin)) {
            continue;
        }
        g->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gauge_ready, g);
        g->hx.converting = true;                /* the first conversion is under way */
        pin_set(s, d->gauge[i].data_pin, 1);
        timer_mod(g->timer, now + NANOSECONDS_PER_SECOND / GAUGE_HZ + i * SCALE_MS);
    }
    if (d->sel.npos && pin_here(s, d->sel.motor[0])) {
        /* the selector's motor stands until the chip drives it; its light barriers show where the disc is */
        s->sel_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, selector_tick, s);
        s->sel_pin[0] = s->sel_pin[1] = 0;
        s->sel_at = now;
        s->w->sel_dir = 0;
        selector_show(s);
    }
}

#define MOTION_NS   (4 * SCALE_MS)

static void motion_report(void *opaque)
{
    BoardState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool moved = false;
    int i;

    for (i = 0; i < NAXIS; i++) {
        moved |= s->w->pos[i] != s->motion_pos[i];
        s->motion_pos[i] = s->w->pos[i];
    }
    if (s->d->dock.n) {
        /*
         * Tool heads with docks: which head the carriage carries (-1: none) and which dock it
         * stands in (-1: none), as a line of its own, "head <ms> <carried> <dock>", before the
         * axes' line of the moment it changed - the axes' lines do not say whose filament E is.
         * Said again every second: a listener that came late learns it.
         */
        int32_t head = 1 + s->w->tool_on + (s->w->dock_in << 8);

        if (head != s->motion_head || now - s->motion_head_at >= NANOSECONDS_PER_SECOND) {
            g_autofree char *line = g_strdup_printf("head %" PRId64 " %d %d\n", now / SCALE_MS, s->w->tool_on - 1, s->w->dock_in - 1);

            moved |= head != s->motion_head;    /* (with the axes' line, even if the latch took it standing) */
            qemu_chr_fe_write(&s->motion, (const uint8_t *)line, strlen(line));
            s->motion_head = head;
            s->motion_head_at = now;
        }
    }
    if (moved || now - s->motion_at >= NANOSECONDS_PER_SECOND) {
        g_autofree char *line = NULL;

        heater_advance(s, &s->hotend);
        heater_advance(s, &s->bed);
        line = g_strdup_printf("%" PRId64 " %.3f %.3f %.3f %.3f %.1f %.1f\n", now / SCALE_MS,
                               coordinate(s, AXIS_X), coordinate(s, AXIS_Y), coordinate(s, AXIS_Z),
                               coordinate(s, AXIS_E), s->hotend.temp, s->bed.temp);
        /* nobody listening, or not fast enough: the line is dropped, the printer does not wait */
        qemu_chr_fe_write(&s->motion, (const uint8_t *)line, strlen(line));
        s->motion_at = now;
    }
    timer_mod(s->motion_timer, MS_GRID_NEXT(now) + MOTION_NS - SCALE_MS);     /* (on the millisecond grid: see lag_tick()) */
}

static void board_reset(void *opaque)
{
    BoardState *s = opaque;
    int i;

    if (s->rp) {
        rp2040_reset(s->rp);
    } else {
        gd32_reset(&s->mcu[s->chip]);
    }
    for (i = 0; i < NACCEL; i++) {              /* the chip that reads it starts over: nothing is being measured */
        Accel *a = &s->accel[i];

        if (!a->timer) {
            continue;
        }
        if (a->d->lsm6dso) {
            lsm_reset(a);
        } else if (a->d->lis2dw) {
            lis2dw_reset(a);
        } else {
            timer_del(a->timer);
            a->reg[0x2d] = 0;
            accel_slow(a, false, "reset");
        }
    }
    if (pin_here(s, s->d->touch_control)) {     /* a probe loses its orders with its chip: the pin goes in */
        s->w->touch_down = s->w->touch_mode = s->w->touch_hit = 0;
        touch_update(s);
    }
    ap_chip_reset(s);
}

/* ---- a printer's description as a file ---- */

static void desc_put_pin(GString *o, const char *key, int pin)
{
    if (pin == NOPIN) {
        g_string_append_printf(o, "\"%s\": null, ", key);
    } else {
        g_string_append_printf(o, "\"%s\": \"%d:P%c%d\", ", key, pin >> 8, 'A' + (pin & 0xff) / 16, (pin & 0xff) % 16);
    }
}

static void desc_put_heater(GString *o, const char *key, const Heater *h)
{
    g_string_append_printf(o, "\"%s\": {", key);
    desc_put_pin(o, "pin", h->pin);
    if (h->low) {
        g_string_append(o, "\"heat_low\": true, ");
    }
    g_string_append_printf(o, "\"adc_mcu\": %d, \"adc_channel\": %d, \"watts\": %g, \"k_per_watt\": %g, \"joule_per_k\": %g}, ",
                           h->adc_mcu, h->adc_channel, h->watts, h->k_per_watt, h->joule_per_k);
}

/* the description in use, in the form desc=FILE takes */
static char *boards_get_description(Object *obj, Error **errp)
{
    const BoardDesc *d = BOARDS_MACHINE(obj)->d;
    GString *o = g_string_new("{");
    int i, k;

    if (!d) {
        return g_string_free(o, false);
    }
    g_string_append_printf(o, "\"name\": \"%s\", \"mcus\": [", d->desc);
    for (i = 0; i < d->nmcu; i++) {
        g_string_append_printf(o, "%s{\"name\": \"%s\", \"family\": \"%s\"}", i ? ", " : "", d->mcu_name[i],
                               d->rp2040[i] ? "rp2040" :
                               d->at32[i] == AT32_F403A ? "at32f403a" : d->at32[i] == AT32_F415 ? "at32f415" :
                               d->stm32[i] ? "stm32f103" : d->family[i] == GD32_E230 ? "gd32e230" : d->family[i] == GD32_H737 ? "gd32h737" :
                               d->family[i] == GD32_N32G455 ? "n32g455" : d->family[i] == GD32_N32G430 ? "n32g430" : "gd32f303");
    }
    g_string_append_printf(o, "], \"corexy\": %s, \"sensorless\": %s, \"travel\": [[%g, %g], [%g, %g]], \"start\": [%g, %g, %g], ",
                           d->corexy ? "true" : "false", d->sensorless ? "true" : "false", d->travel[0][0], d->travel[0][1],
                           d->travel[1][0], d->travel[1][1], d->start[0], d->start[1], d->start[2]);
    if (d->frame_give[0] > 0 || d->frame_give[1] > 0) {
        g_string_append_printf(o, "\"frame_give\": [%g, %g], ", d->frame_give[0], d->frame_give[1]);
    }
    if (d->xstop_y[1] > d->xstop_y[0]) {
        g_string_append_printf(o, "\"x_stop\": {\"x\": %g, \"y0\": %g, \"y1\": %g}, ", d->xstop, d->xstop_y[0], d->xstop_y[1]);
    }
    g_string_append(o, "\"axes\": [");
    for (i = 0; i < NAXIS; i++) {
        const Axis *a = &d->axis[i];

        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "step", a->step_pin);
        desc_put_pin(o, "dir", a->dir_pin);
        desc_put_pin(o, "stop", a->stop_pin);
        g_string_append_printf(o, "\"dir_low_is_up\": %s, \"steps_per_mm\": %.6g, \"driver\": %d, \"stop_at\": %g, "
                               "\"stop_high\": %s",
                               a->dir_low_is_up ? "true" : "false", a->steps_per_mm, a->driver, a->stop_at,
                               a->stop_high ? "true" : "false");
        if (a->stop_above) {
            g_string_append(o, ", \"stop_above\": true");
        }
        if (a->motor_r > 0) {
            g_string_append_printf(o, ", \"motor\": {\"ohm\": %g, \"henry\": %g, \"volt_per_rad_s\": %g, \"full_steps\": %d, "
                                   "\"microsteps\": %d, \"amps\": %g, \"sense_volt_per_amp\": %g}", a->motor_r, a->motor_l, a->motor_km, a->motor_steps,
                                   a->motor_microsteps, a->motor_amps, a->motor_sense);
        }
        g_string_append(o, "}");
    }
    g_string_append(o, "], \"drivers\": [");
    for (i = 0; i < d->ndriver; i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "tx", d->driver[i].tx_pin);
        desc_put_pin(o, "rx", d->driver[i].rx_pin);
        desc_put_pin(o, "diag", d->driver[i].diag_pin);
        if (d->driver[i].cs_pin != NOPIN) {
            desc_put_pin(o, "cs", d->driver[i].cs_pin);
            g_string_append_printf(o, "\"spi\": %d, \"diag_low\": %s, ", d->driver[i].spi_bus, d->driver[i].diag_low ? "true" : "false");
        }
        g_string_append_printf(o, "\"version\": %d}", d->driver[i].version);
    }
    g_string_append(o, "], ");
    desc_put_heater(o, "hotend", &d->hotend);
    desc_put_heater(o, "bed", &d->bed);
    if (d->heat_boost > 1 || d->heat_scale > 1) {
        g_string_append_printf(o, "\"heat\": {\"fast\": %g, \"scale\": %g}, ", d->heat_boost, d->heat_scale);
    }
    if (d->nhotend_more) {
        g_string_append(o, "\"hotends\": [");
        for (i = 0; i < d->nhotend_more; i++) {
            g_string_append_printf(o, "%s{", i ? ", " : "");
            desc_put_pin(o, "pin", d->hotend_more[i].pin);
            g_string_append_printf(o, "\"adc_mcu\": %d, \"adc_channel\": %d, \"watts\": %g, \"k_per_watt\": %g, \"joule_per_k\": %g}",
                                   d->hotend_more[i].adc_mcu, d->hotend_more[i].adc_channel, d->hotend_more[i].watts,
                                   d->hotend_more[i].k_per_watt, d->hotend_more[i].joule_per_k);
        }
        g_string_append(o, "], ");
    }
    for (i = k = 0; i < NI2C; i++) {
        if (d->i2c[i].scl == NOPIN) {
            continue;
        }
        g_string_append_printf(o, "%s{\"type\": \"pcf8574\", ", k++ ? ", " : "\"i2c\": [");
        desc_put_pin(o, "scl", d->i2c[i].scl);
        desc_put_pin(o, "sda", d->i2c[i].sda);
        g_string_append_printf(o, "\"address\": %d, \"pins\": %d}", d->i2c[i].address, d->i2c[i].pins);
    }
    if (k) {
        g_string_append(o, "], ");
    }
    if (d->nlevel) {
        g_string_append(o, "\"levels\": [");
        for (i = 0; i < d->nlevel; i++) {
            g_string_append_printf(o, "%s{", i ? ", " : "");
            desc_put_pin(o, "pin", d->level[i].pin);
            g_string_append_printf(o, "\"level\": %d}", d->level[i].level);
        }
        g_string_append(o, "], ");
    }
    if (d->chamber_mcu >= 0) {
        g_string_append_printf(o, "\"chamber\": {\"mcu\": %d, \"channel\": %d}, ", d->chamber_mcu, d->chamber_channel);
    }
    if (d->eddy.capture_pin != NOPIN) {
        g_string_append(o, "\"eddy\": {");
        desc_put_pin(o, "capture", d->eddy.capture_pin);
        desc_put_pin(o, "enable", d->eddy.enable_pin);
        g_string_append_printf(o, "\"x\": %g, \"y\": %g, \"hz\": %g, \"rise\": %g, \"width\": %g, \"reach\": %g}, ",
                               d->eddy.x, d->eddy.y, d->eddy.hz, d->eddy.rise, d->eddy.width, d->eddy.reach);
    }
    if (d->changer.nplace) {
        const typeof(d->changer) *c = &d->changer;

        g_string_append_printf(o, "\"changer\": {\"place_y\": %g, \"place_on\": %s, \"places\": [", c->place_y, c->place_on ? "true" : "false");
        for (i = 0; i < c->nplace; i++) {
            g_string_append_printf(o, "%s{", i ? ", " : "");
            desc_put_pin(o, "pin", c->place_pin[i]);
            g_string_append_printf(o, "\"x\": %g}", c->place_x[i]);
        }
        g_string_append(o, "], ");
        desc_put_pin(o, "head", c->head_pin);
        desc_put_pin(o, "clamp", c->clamp_pin);
        desc_put_pin(o, "clamp_motor", c->clamp_enable);
        g_string_append_printf(o, "\"head_on\": %s, \"clamp_on\": %s, \"clamp_motor_on\": %s, \"clamp_travel\": %g, \"in_head\": %d, \"front\": %g, \"slot\": [%g, %g], \"buttons\": [",
                               c->head_on ? "true" : "false", c->clamp_on ? "true" : "false", c->clamp_enable_on ? "true" : "false",
                               c->clamp_travel, c->in_head, c->front, c->slot[0], c->slot[1]);
        for (i = k = 0; i < NBUTTON; i++) {
            if (c->button[i].pin == NOPIN) {
                continue;
            }
            g_string_append_printf(o, "%s{", k++ ? ", " : "");
            desc_put_pin(o, "pin", c->button[i].pin);
            g_string_append_printf(o, "\"on\": %s, \"x\": %g, \"y\": %g, \"axis\": \"%s\", \"toward\": %d}", c->button[i].on ? "true" : "false",
                                   c->button[i].x, c->button[i].y, c->button[i].axis ? "y" : "x", c->button[i].toward);
        }
        g_string_append(o, "]}, ");
    }
    if (d->touch_control != NOPIN) {
        g_string_append(o, "\"touch\": {");
        desc_put_pin(o, "control", d->touch_control);
        desc_put_pin(o, "signal", d->touch_signal);
        g_string_append(o, "\"\": 0}, ");
    }
    g_string_append_printf(o, "\"gauge_per_mm\": %g, \"gauges\": [", d->gauge_per_mm);
    for (i = 0; i < d->ngauge; i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "clock", d->gauge[i].clock_pin);
        desc_put_pin(o, "data", d->gauge[i].data_pin);
        if (d->gauge[i].clock_pin == NOPIN) {
            g_string_append_printf(o, "\"adc_mcu\": %d, \"adc_channel\": %d, ", d->gauge[i].adc_mcu, d->gauge[i].adc_channel);
        }
        g_string_append_printf(o, "\"cs1237\": %s, \"x\": %g, \"y\": %g}", d->gauge[i].cs1237 ? "true" : "false",
                               d->gauge[i].x, d->gauge[i].y);
    }
    g_string_append(o, "], \"held_low\": {");
    for (i = 0; i < 4; i++) {
        desc_put_pin(o, (const char *[]){ "0", "1", "2", "3" }[i], d->held_low[i]);
    }
    g_string_append(o, "\"\": 0}, \"fans\": [");
    for (i = 0; i < NFAN && (i < NFAN_FIRST || d->fan[i].tach != NOPIN || d->fan[i].drive[0] != NOPIN); i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "drive0", d->fan[i].drive[0]);
        desc_put_pin(o, "drive1", d->fan[i].drive[1]);
        desc_put_pin(o, "tach", d->fan[i].tach);
        g_string_append_printf(o, "\"drive_low\": %s}", d->fan[i].drive_low ? "true" : "false");
    }
    g_string_append(o, "], \"z_limits\": {");
    desc_put_pin(o, "0", d->zlimit_pin[0]);
    desc_put_pin(o, "1", d->zlimit_pin[1]);
    g_string_append_printf(o, "\"at\": %g, \"high\": %s}, \"cutter\": {", d->zlimit_at, d->zlimit_high ? "true" : "false");
    desc_put_pin(o, "stalled", d->cutter_pin);
    g_string_append_printf(o, "\"at\": %g, \"below\": %s, \"end\": %g}, \"wiper\": {\"x0\": %g, \"x1\": %g, \"y\": %g, \"reach\": %g, \"counts\": %g}, \"wire\": {",
                           d->cutter_at, d->cutter_below ? "true" : "false", d->cutter_end, d->wiper_x[0], d->wiper_x[1], d->wiper_y, d->wiper_reach, d->wiper_counts);
    desc_put_pin(o, "0", d->wire[0]);
    desc_put_pin(o, "1", d->wire[1]);
    g_string_append(o, "\"\": 0}, ");
    if (d->sel.npos) {
        g_string_append(o, "\"selector\": {");
        desc_put_pin(o, "motor1", d->sel.motor[0]);
        desc_put_pin(o, "motor2", d->sel.motor[1]);
        for (i = 0; i < 3; i++) {
            desc_put_pin(o, (const char *[]){ "photo0", "photo1", "photo2" }[i], d->sel.photo[i]);
        }
        g_string_append_printf(o, "\"dark\": [%d, %d, %d], \"places\": [", d->sel.dark[0], d->sel.dark[1], d->sel.dark[2]);
        for (i = 0; i < d->sel.npos; i++) {
            g_string_append_printf(o, "%s[%d, %d, %d]", i ? ", " : "", d->sel.level[i][0], d->sel.level[i][1], d->sel.level[i][2]);
        }
        g_string_append(o, "]}, ");
    }
    g_string_append(o, "\"accels\": [");
    for (i = k = 0; i < NACCEL; i++) {
        const AccelDesc *a = &d->accel[i];

        if (a->cs == NOPIN) {
            continue;
        }
        g_string_append_printf(o, "%s{\"type\": \"%s\", ", k++ ? ", " : "", a->lsm6dso ? "lsm6dso" : a->lis2dw ? "lis2dw" : "adxl345");
        desc_put_pin(o, "cs", a->cs);
        desc_put_pin(o, "clk", a->clk);
        desc_put_pin(o, "mosi", a->mosi);
        desc_put_pin(o, "miso", a->miso);
        g_string_append_printf(o, "\"map\": [%d, %d, %d], \"feels\": \"%s%s\"}", a->map[0], a->map[1], a->map[2],
                               a->feels[0] ? "x" : "", a->feels[1] ? "y" : "");
    }
    g_string_append_printf(o, "], \"bed_size\": [%g, %g], \"probe\": {", d->bed_size[0], d->bed_size[1]);
    desc_put_pin(o, "pin", d->probe.pin);
    g_string_append_printf(o, "\"invert\": %s, \"z\": %g}, \"leds\": [", d->probe.invert ? "true" : "false", d->probe.z);
    for (i = 0; i < NLED; i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "pin", d->led[i].pin);
        g_string_append_printf(o, "\"count\": %d}", d->led[i].count);
    }
    g_string_append(o, "]}");
    return g_string_free(o, false);
}

/* the description being read: a pin's port depends on what its chip is */
static const BoardDesc *desc_reading;

static int desc_pin(const QDict *o, const char *key)
{
    const char *v = o ? qdict_get_try_str(o, key) : NULL;
    int mcu, n;
    char port;

    if (!v) {
        return NOPIN;
    }
    /* an RP2040's pins: "<chip>:gpio<n>", 0 to 29 (port A for 0-15, B for 16-29: rp2040.h) */
    if (sscanf(v, "%d:gpio%d", &mcu, &n) == 2 && mcu >= 0 && mcu < NMCU && n >= 0 && n < RP2040_NGPIO) {
        return P(mcu, 'A' + n / 16, n % 16);
    }
    /* an H737 has ports to K; its port J is where the K3's firmware has the motors it drives itself */
    if (sscanf(v, "%d:P%c%d", &mcu, &port, &n) != 3 || mcu < 0 || mcu >= NMCU || port < 'A' ||
        port > (desc_reading && desc_reading->family[mcu] == GD32_H737 ? 'K' : 'G') || n < 0 || n > 15) {
        error_report("desc: \"%s\" is not a pin (\"<chip>:P<port><number>\")", v);
        exit(1);
    }
    return P(mcu, port, n);
}

static double desc_num(const QDict *o, const char *key, double otherwise)
{
    QNum *n = o ? qobject_to(QNum, qdict_get(o, key)) : NULL;

    return n ? qnum_get_double(n) : otherwise;
}

static double desc_item(const QList *l, int index, double otherwise)
{
    const QListEntry *e;
    int i = 0;

    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            if (i++ == index) {
                QNum *n = qobject_to(QNum, qlist_entry_obj(e));
                QList *sub = qobject_to(QList, qlist_entry_obj(e));

                return n ? qnum_get_double(n) : sub ? 0 : otherwise;
            }
        }
    }
    return otherwise;
}

static void desc_heater(const QDict *o, Heater *h, const Heater *otherwise)
{
    *h = *otherwise;
    h->pin = desc_pin(o, "pin");
    h->adc_mcu = desc_num(o, "adc_mcu", 0);
    h->adc_channel = desc_num(o, "adc_channel", 0);
    h->watts = desc_num(o, "watts", otherwise->watts);
    h->k_per_watt = desc_num(o, "k_per_watt", otherwise->k_per_watt);
    h->joule_per_k = desc_num(o, "joule_per_k", otherwise->joule_per_k);
    h->low = o && qdict_get_try_bool(o, "heat_low", false);
}

static void desc_accel(const QDict *o, AccelDesc *a)
{
    const char *feels = qdict_get_try_str(o, "feels") ?: "xy";
    int i;

    a->cs = desc_pin(o, "cs");
    a->clk = desc_pin(o, "clk");
    a->mosi = desc_pin(o, "mosi");
    a->miso = desc_pin(o, "miso");
    a->lis2dw = !g_strcmp0(qdict_get_try_str(o, "type"), "lis2dw");
    a->lsm6dso = !g_strcmp0(qdict_get_try_str(o, "type"), "lsm6dso");
    for (i = 0; i < 3; i++) {
        int m = desc_item(qdict_get_qlist(o, "map"), i, i + 1);

        a->map[i] = abs(m) >= 1 && abs(m) <= 3 ? m : i + 1;
    }
    a->feels[0] = strchr(feels, 'x');
    a->feels[1] = strchr(feels, 'y');
    a->bus = desc_num(o, "bus", -1);
    a->head = desc_num(o, "head", -1);
}

static const BoardDesc *desc_load(const char *path)
{
    g_autofree char *text = NULL;
    Error *err = NULL;
    BoardDesc *d = g_new0(BoardDesc, 1);
    const QDict *o, *sub;
    const QList *l;
    const QListEntry *e;
    int i;

    if (!path || !g_file_get_contents(path, &text, NULL, NULL)) {
        error_report("desc: give the printer's description, desc=FILE (tools/printer-desc.py makes one)");
        exit(1);
    }
    o = qobject_to(QDict, qobject_from_json(text, &err));
    if (!o) {
        error_report("desc: %s: %s", path, err ? error_get_pretty(err) : "not a description");
        exit(1);
    }
    d->desc = g_strdup(qdict_get_try_str(o, "name") ?: path);
    l = qdict_get_qlist(o, "mcus");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nmcu < NMCU) {
                d->behind[d->nmcu] = g_strdup(qdict_get_try_str(sub, "behind"));
                d->mcu_name[d->nmcu] = g_strdup(qdict_get_try_str(sub, "name") ?: "mcu");
                d->stm32[d->nmcu] = !g_strcmp0(qdict_get_try_str(sub, "family"), "stm32f103");
                d->rp2040[d->nmcu] = !g_strcmp0(qdict_get_try_str(sub, "family"), "rp2040");
                d->at32[d->nmcu] = !g_strcmp0(qdict_get_try_str(sub, "family"), "at32f403a") ? AT32_F403A :
                                   !g_strcmp0(qdict_get_try_str(sub, "family"), "at32f415") ? AT32_F415 : 0;
                d->creator5[d->nmcu] = !g_strcmp0(qdict_get_try_str(sub, "board"), "creator5");
                d->no_boot_stage[d->nmcu] = !qdict_get_try_bool(sub, "boot_stage", true);
                d->family[d->nmcu++] = !g_strcmp0(qdict_get_try_str(sub, "family"), "gd32e230") ? GD32_E230 :
                                       !g_strcmp0(qdict_get_try_str(sub, "family"), "gd32h737") ? GD32_H737 :
                                       !g_strcmp0(qdict_get_try_str(sub, "family"), "n32g455") ? GD32_N32G455 :
                                       !g_strcmp0(qdict_get_try_str(sub, "family"), "n32g430") ? GD32_N32G430 : GD32_F303;
            }
        }
    }
    if (!d->nmcu) {
        error_report("desc: %s names no chip (\"mcus\")", path);
        exit(1);
    }
    desc_reading = d;
    d->corexy = qdict_get_try_bool(o, "corexy", false);
    d->sensorless = qdict_get_try_bool(o, "sensorless", false);
    d->z_stall_at = MAX(0, desc_num(o, "z_stall_at", 0));
    l = qdict_get_qlist(o, "travel");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            if (i < 2) {
                d->travel[i][0] = desc_item(qobject_to(QList, qlist_entry_obj(e)), 0, 0);
                d->travel[i][1] = desc_item(qobject_to(QList, qlist_entry_obj(e)), 1, 220);
                i++;
            }
        }
    }
    for (i = 0; i < 3; i++) {
        d->start[i] = desc_item(qdict_get_qlist(o, "start"), i, i < 2 ? 110 : 20);
    }
    for (i = 0; i < 2; i++) {
        d->frame_give[i] = MAX(0, desc_item(qdict_get_qlist(o, "frame_give"), i, 0));
    }
    sub = qdict_get_qdict(o, "x_stop");
    d->xstop = desc_num(sub, "x", 0);
    d->xstop_y[0] = desc_num(sub, "y0", 0);
    d->xstop_y[1] = desc_num(sub, "y1", 0);
    for (i = 0; i < NAXIS; i++) {
        d->axis[i] = (Axis){ NOPIN, NOPIN, false, 80, -1, NOPIN, 0 };
    }
    l = qdict_get_qlist(o, "axes");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NAXIS) {
                const QDict *motor = qdict_get_qdict(sub, "motor");

                d->axis[i] = (Axis){ desc_pin(sub, "step"), desc_pin(sub, "dir"), qdict_get_try_bool(sub, "dir_low_is_up", false),
                                     desc_num(sub, "steps_per_mm", 80), desc_num(sub, "driver", -1), desc_pin(sub, "stop"),
                                     desc_num(sub, "stop_at", 0), qdict_get_try_bool(sub, "stop_high", false),
                                     qdict_get_try_bool(sub, "stop_above", false) };
                if (motor && desc_num(motor, "ohm", 0) > 0 && desc_num(motor, "henry", 0) > 0) {
                    d->axis[i].motor_r = desc_num(motor, "ohm", 0);
                    d->axis[i].motor_l = desc_num(motor, "henry", 0);
                    d->axis[i].motor_km = desc_num(motor, "volt_per_rad_s", 0);
                    d->axis[i].motor_steps = MAX(4, desc_num(motor, "full_steps", 200));
                    d->axis[i].motor_microsteps = MAX(0, desc_num(motor, "microsteps", 0));
                    d->axis[i].motor_amps = MAX(0, desc_num(motor, "amps", 0));
                    d->axis[i].motor_sense = desc_num(motor, "sense_volt_per_amp", 0.375);
                }
                i++;
            }
        }
    }
    l = qdict_get_qlist(o, "drivers");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->ndriver < NDRIVER) {
                d->driver[d->ndriver].tx_pin = desc_pin(sub, "tx");
                d->driver[d->ndriver].rx_pin = desc_pin(sub, "rx");
                d->driver[d->ndriver].diag_pin = desc_pin(sub, "diag");
                d->driver[d->ndriver].cs_pin = desc_pin(sub, "cs");
                d->driver[d->ndriver].spi_bus = desc_num(sub, "spi", 0);
                d->driver[d->ndriver].diag_low = qdict_get_try_bool(sub, "diag_low", false);
                d->driver[d->ndriver++].version = desc_num(sub, "version", 0x21);
            }
        }
    }
    desc_heater(qdict_get_qdict(o, "hotend"), &d->hotend, &hotend_default);
    desc_heater(qdict_get_qdict(o, "bed"), &d->bed, &bed_default);
    /* fast heating, from the printer's settings fast_heat and heat_scale (the launcher puts it in) */
    d->heat_boost = MAX(1, MIN(100, desc_num(qdict_get_qdict(o, "heat"), "fast", 1)));
    d->heat_scale = MAX(1, MIN(10, desc_num(qdict_get_qdict(o, "heat"), "scale", 1)));
    l = qdict_get_qlist(o, "hotends");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nhotend_more < NHOTEND_MORE) {
                desc_heater(sub, &d->hotend_more[d->nhotend_more++], &hotend_default);
            }
        }
    }
    for (i = 0; i < NI2C; i++) {
        d->i2c[i].scl = d->i2c[i].sda = NOPIN;
    }
    l = qdict_get_qlist(o, "i2c");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NI2C && !g_strcmp0(qdict_get_try_str(sub, "type"), "pcf8574")) {
                d->i2c[i].scl = desc_pin(sub, "scl");
                d->i2c[i].sda = desc_pin(sub, "sda");
                d->i2c[i].address = desc_num(sub, "address", 0x20);
                d->i2c[i++].pins = desc_num(sub, "pins", 0xff);
            }
        }
    }
    l = qdict_get_qlist(o, "levels");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nlevel < NLEVEL && desc_pin(sub, "pin") != NOPIN) {
                d->level[d->nlevel].pin = desc_pin(sub, "pin");
                d->level[d->nlevel++].level = desc_num(sub, "level", 0) != 0;
            }
        }
    }
    sub = qdict_get_qdict(o, "changer");
    d->changer.in_head = -1;
    if (sub) {
        typeof(d->changer) *c = &d->changer;
        const QDict *pin;

        c->place_y = desc_num(sub, "place_y", 0);
        c->place_on = qdict_get_try_bool(sub, "place_on", false);
        l = qdict_get_qlist(sub, "places");
        if (l) {
            QLIST_FOREACH_ENTRY(l, e) {
                pin = qobject_to(QDict, qlist_entry_obj(e));
                if (pin && c->nplace < NPLACE) {
                    c->place_pin[c->nplace] = desc_pin(pin, "pin");
                    c->place_x[c->nplace++] = desc_num(pin, "x", 0);
                }
            }
        }
        c->head_pin = desc_pin(sub, "head");
        c->head_on = qdict_get_try_bool(sub, "head_on", false);
        c->clamp_pin = desc_pin(sub, "clamp");
        c->clamp_on = qdict_get_try_bool(sub, "clamp_on", false);
        c->clamp_enable = desc_pin(sub, "clamp_motor");
        c->clamp_enable_on = qdict_get_try_bool(sub, "clamp_motor_on", false);
        c->clamp_travel = desc_num(sub, "clamp_travel", 3);
        c->in_head = desc_num(sub, "in_head", -1);
        c->front = desc_num(sub, "front", 0);
        c->slot[0] = desc_item(qdict_get_qlist(sub, "slot"), 0, 0);
        c->slot[1] = desc_item(qdict_get_qlist(sub, "slot"), 1, 0);
        for (i = 0; i < NBUTTON; i++) {
            c->button[i].pin = NOPIN;
        }
        l = qdict_get_qlist(sub, "buttons");
        i = 0;
        if (l) {
            QLIST_FOREACH_ENTRY(l, e) {
                pin = qobject_to(QDict, qlist_entry_obj(e));
                if (pin && i < NBUTTON) {
                    c->button[i].pin = desc_pin(pin, "pin");
                    c->button[i].on = qdict_get_try_bool(pin, "on", false);
                    c->button[i].x = desc_num(pin, "x", 0);
                    c->button[i].y = desc_num(pin, "y", 0);
                    c->button[i].axis = !g_strcmp0(qdict_get_try_str(pin, "axis"), "y");
                    c->button[i++].toward = desc_num(pin, "toward", 1) < 0 ? -1 : 1;
                }
            }
        }
    }
    sub = qdict_get_qdict(o, "eddy");
    d->eddy.capture_pin = desc_pin(sub, "capture");
    d->eddy.enable_pin = desc_pin(sub, "enable");
    d->eddy.x = desc_num(sub, "x", 0);
    d->eddy.y = desc_num(sub, "y", 0);
    d->eddy.hz = desc_num(sub, "hz", 1200000);
    d->eddy.rise = desc_num(sub, "rise", 40000);
    d->eddy.width = MAX(0.1, desc_num(sub, "width", 1.5));
    d->eddy.reach = MAX(0.1, desc_num(sub, "reach", 1.0));
    sub = qdict_get_qdict(o, "chamber");
    d->chamber_mcu = desc_num(sub, "mcu", -1);
    d->chamber_channel = desc_num(sub, "channel", 0);
    sub = qdict_get_qdict(o, "touch");
    d->touch_control = desc_pin(sub, "control");
    d->touch_signal = desc_pin(sub, "signal");
    d->gauge_per_mm = desc_num(o, "gauge_per_mm", 150000);
    l = qdict_get_qlist(o, "gauges");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->ngauge < NGAUGE) {
                d->gauge[d->ngauge].cs1237 = qdict_get_try_bool(sub, "cs1237", false);
                d->gauge[d->ngauge].clock_pin = desc_pin(sub, "clock");
                d->gauge[d->ngauge].data_pin = desc_pin(sub, "data");
                d->gauge[d->ngauge].adc_mcu = desc_num(sub, "adc_mcu", -1);
                d->gauge[d->ngauge].adc_channel = desc_num(sub, "adc_channel", -1);
                d->gauge[d->ngauge].x = desc_num(sub, "x", 0);
                d->gauge[d->ngauge++].y = desc_num(sub, "y", 0);
            }
        }
    }
    sub = qdict_get_qdict(o, "held_low");
    for (i = 0; i < 4; i++) {
        d->held_low[i] = desc_pin(sub, (const char *[]){ "0", "1", "2", "3" }[i]);
    }
    sub = qdict_get_qdict(o, "held_high");
    for (i = 0; i < 4; i++) {
        d->held_high[i] = desc_pin(sub, (const char *[]){ "0", "1", "2", "3" }[i]);
    }
    for (i = 0; i < NFAN; i++) {
        d->fan[i].drive[0] = d->fan[i].drive[1] = d->fan[i].tach = NOPIN;
    }
    l = qdict_get_qlist(o, "fans");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NFAN) {
                d->fan[i].drive[0] = desc_pin(sub, "drive0");
                d->fan[i].drive[1] = desc_pin(sub, "drive1");
                d->fan[i].drive_low = qdict_get_try_bool(sub, "drive_low", false);
                d->fan[i].tach_ticks = tach_ticks(desc_num(sub, "ppr", 2));
                d->fan[i++].tach = desc_pin(sub, "tach");
            }
        }
    }
    sub = qdict_get_qdict(o, "wire");
    d->wire[0] = desc_pin(sub, "0");
    d->wire[1] = desc_pin(sub, "1");
    sub = qdict_get_qdict(o, "z_limits");
    d->zlimit_pin[0] = desc_pin(sub, "0");
    d->zlimit_pin[1] = desc_pin(sub, "1");
    d->zlimit_at = desc_num(sub, "at", 1e9);
    d->zlimit_high = sub ? qdict_get_try_bool(sub, "high", true) : true;
    sub = qdict_get_qdict(o, "cutter");
    d->cutter_pin = desc_pin(sub, "stalled");
    d->cutter_at = desc_num(sub, "at", 1e9);
    d->cutter_below = sub && qdict_get_try_bool(sub, "below", false);
    d->cutter_end = desc_num(sub, "end", 1e9);
    sub = qdict_get_qdict(o, "box");            /* filament boxes are fitted */
    d->box = sub != NULL;
    d->box_filament = desc_num(sub, "filament", 0);
    d->box_cut_switch = desc_pin(sub, "cut_switch");
    if (d->box_cut_switch == NOPIN) {
        d->box_cut_switch = desc_pin(o, "cut_switch");      /* ... a printer without boxes that has it simulated */
        d->cut_rest_high = qdict_get_try_bool(o, "cut_switch_high", false);
    }
    d->box_paths = desc_num(sub, "paths", 0);
    sub = qdict_get_qdict(o, "selector");      /* a filament selector on the tool head */
    d->sel.motor[0] = desc_pin(sub, "motor1");
    d->sel.motor[1] = desc_pin(sub, "motor2");
    for (i = 0; i < 3; i++) {
        d->sel.photo[i] = desc_pin(sub, (const char *[]){ "photo0", "photo1", "photo2" }[i]);
        d->sel.dark[i] = sub ? desc_item(qdict_get_qlist(sub, "dark"), i, 0) != 0 : 0;
    }
    l = sub ? qdict_get_qlist(sub, "places") : NULL;
    d->sel.npos = 0;
    if (l && d->sel.motor[0] != NOPIN && d->sel.motor[1] != NOPIN && d->sel.photo[2] != NOPIN) {
        QLIST_FOREACH_ENTRY(l, e) {
            QList *lv = qobject_to(QList, qlist_entry_obj(e));

            if (lv && d->sel.npos < 8) {
                for (i = 0; i < 3; i++) {
                    d->sel.level[d->sel.npos][i] = desc_item(lv, i, 0) != 0;
                }
                d->sel.npos++;
            }
        }
    }
    sub = qdict_get_qdict(o, "wiper");
    d->wiper_x[0] = desc_num(sub, "x0", 0);
    d->wiper_x[1] = desc_num(sub, "x1", 0);
    d->wiper_y = desc_num(sub, "y", 0);
    d->wiper_reach = desc_num(sub, "reach", 0);
    d->wiper_counts = desc_num(sub, "counts", 0);
    sub = qdict_get_qdict(o, "kit");            /* the K1 CFS kit's tool head (kit_update()) */
    {
        QDict *lever = sub ? qdict_get_qdict(sub, "lever") : NULL;

        d->kit.lever_x[0] = desc_num(lever, "x0", 0);
        d->kit.lever_x[1] = desc_num(lever, "x1", 0);
        d->kit.lever_touch = desc_num(lever, "touch", 1e9);
        d->kit.lever_home = desc_num(lever, "home", 1e9);
        d->kit.lever_end = desc_num(lever, "end", 0);
        l = sub ? qdict_get_qlist(sub, "regions") : NULL;
        d->kit.nregion = 0;
        if (l) {
            QLIST_FOREACH_ENTRY(l, e) {
                QDict *r = qobject_to(QDict, qlist_entry_obj(e));

                if (r && d->kit.nregion < NREGION) {
                    KitRegion *k = &d->kit.region[d->kit.nregion++];

                    g_strlcpy(k->name, qdict_get_try_str(r, "name") ?: "?", sizeof(k->name));
                    k->x[0] = desc_num(r, "x0", 0);
                    k->x[1] = desc_num(r, "x1", 0);
                    k->y_from = desc_num(r, "y_from", 1e9);
                    k->min_z = desc_num(r, "min_z", 0);
                    k->side = qdict_get_try_bool(r, "side", false);
                }
            }
        }
    }
    /* accelerometers: "accels", a list; "accel" is one ADXL345 on the tool head, as descriptions had it before */
    for (i = 0; i < NACCEL; i++) {
        d->accel[i].cs = NOPIN;
    }
    i = 0;
    sub = qdict_get_qdict(o, "accel");
    if (sub && desc_pin(sub, "cs") != NOPIN) {
        desc_accel(sub, &d->accel[i++]);
    }
    l = qdict_get_qlist(o, "accels");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NACCEL && desc_pin(sub, "cs") != NOPIN) {
                desc_accel(sub, &d->accel[i++]);
            }
        }
    }
    for (i = 0; i < 2; i++) {
        d->bed_size[i] = desc_item(qdict_get_qlist(o, "bed_size"), i, 220);
        d->bed_size[i] = d->bed_size[i] > 0 ? d->bed_size[i] : 220;
    }
    for (i = 0; i < 4; i++) {
        d->extra_adc[i].mcu = -1;
    }
    l = qdict_get_qlist(o, "thermistors");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < 4) {
                d->extra_adc[i].mcu = desc_num(sub, "mcu", -1);
                d->extra_adc[i++].channel = desc_num(sub, "channel", 0);
            }
        }
    }
    /* thermistors of the configuration on inputs nothing is on (cfg.rs unwired_sensors) */
    l = qdict_get_qlist(o, "unwired_sensors");
    d->nunwired = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nunwired < NUNWIRED) {
                d->unwired[d->nunwired].mcu = desc_num(sub, "mcu", -1);
                d->unwired[d->nunwired].channel = desc_num(sub, "channel", 0);
                snprintf(d->unwired[d->nunwired++].what, sizeof(d->unwired[0].what), "%s (%s's sensor)",
                         qdict_get_try_str(sub, "pin") ?: "?", qdict_get_try_str(sub, "section") ?: "?");
            }
        }
    }
    for (i = 0; i < NPLACE; i++) {
        d->coil[i].pin = NOPIN;
    }
    l = qdict_get_qlist(o, "coils");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NPLACE) {
                d->coil[i].pin = desc_pin(sub, "pin");
                d->coil[i].head = desc_num(sub, "head", i);
                d->coil[i++].hz = desc_num(sub, "hz", 0);
            }
        }
    }
    l = qdict_get_qlist(o, "feeders");
    d->nfeeder = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nfeeder < NPLACE) {
                const QList *wheels = qdict_get_qlist(sub, "wheels");
                const QListEntry *we;
                int n = 0;

                i = d->nfeeder++;
                d->feeder[i].head = MIN(MAX(desc_num(sub, "head", i), 0), NPLACE - 1);
                d->feeder[i].mm = MAX(desc_num(sub, "mm", 2.618), 0.01);
                d->feeder[i].wheel[0] = d->feeder[i].wheel[1] = NOPIN;
                if (wheels) {
                    QLIST_FOREACH_ENTRY(wheels, we) {
                        if (n < 2) {
                            d->feeder[i].wheel[n++] = desc_pin(qobject_to(QDict, qlist_entry_obj(we)), "pin");
                        }
                    }
                }
            }
        }
    }
    d->mains.pin = NOPIN;
    for (i = 0; i < NPLACE; i++) {
        d->mains.lost[i] = NOPIN;
    }
    sub = qdict_get_qdict(o, "mains");
    if (sub) {
        d->mains.pin = desc_pin(sub, "pin");
        d->mains.hz = desc_num(sub, "hz", 100);
        d->mains.high = MIN(MAX(desc_num(sub, "high", 0.7), 0.05), 0.95);
        l = qdict_get_qlist(sub, "lost");
        i = 0;
        if (l) {
            QLIST_FOREACH_ENTRY(l, e) {
                QDict *line = qobject_to(QDict, qlist_entry_obj(e));

                if (line && i < NPLACE) {
                    d->mains.lost[i++] = desc_pin(line, "pin");
                }
            }
        }
    }
    sub = qdict_get_qdict(o, "docks");
    l = sub ? qdict_get_qlist(sub, "heads") : NULL;
    d->dock.n = 0;
    if (l) {
        const QDict *hole = qdict_get_qdict(sub, "hole");

        d->dock.hz_per_mm = desc_num(sub, "hz_per_mm", 6000);
        d->dock.plate = MAX(0, desc_num(sub, "plate", 0));
        if (hole) {
            d->dock.hole[0] = desc_num(hole, "x", 0);
            d->dock.hole[1] = desc_num(hole, "y", 0);
            d->dock.hole[2] = MAX(0, desc_num(hole, "radius", 0));
            d->dock.hole[3] = MAX(0, desc_num(hole, "depth", 0));
        }
        QLIST_FOREACH_ENTRY(l, e) {
            const QDict *h = qobject_to(QDict, qlist_entry_obj(e));

            if (h && d->dock.n < NPLACE) {
                i = d->dock.n++;
                d->dock.x[i] = desc_num(h, "x", 0);
                d->dock.y[i] = desc_num(h, "y", 0);
                d->dock.latch[i] = desc_num(h, "latch", 10);
                d->dock.retract[i] = MAX(0.1, MIN(fabs(d->dock.latch[i]) / 2, desc_num(h, "retract", 1.5)));
                for (int c = 0; c < 3; c++) {
                    d->dock.off[i][c] = desc_item(qdict_get_qlist(h, "offset"), c, 0);
                }
                d->dock.ext[i].step_pin = desc_pin(h, "step");
                d->dock.ext[i].dir_pin = desc_pin(h, "dir");
                d->dock.ext[i].dir_low_is_up = qdict_get_try_bool(h, "dir_low_is_up", false);
                d->dock.ext[i].driver = desc_num(h, "driver", -1);
            }
        }
    }
    l = qdict_get_qlist(o, "analog");
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && d->nanalog < NANALOG) {
                d->analog[d->nanalog].mcu = desc_num(sub, "mcu", -1);
                d->analog[d->nanalog].channel = desc_num(sub, "channel", 0);
                d->analog[d->nanalog].head = desc_num(sub, "head", -1);
                d->analog[d->nanalog].sense = desc_num(sub, "sense", SENSE_HEAD);
                d->analog[d->nanalog].carried = MAX(0, MIN(4095, desc_num(sub, "carried", 0)));
                d->analog[d->nanalog++].value = MAX(0, MIN(4095, desc_num(sub, "value", 0)));
            }
        }
    }
    sub = qdict_get_qdict(o, "probe");
    d->probe.pin = desc_pin(sub, "pin");
    d->probe.invert = sub && qdict_get_try_bool(sub, "invert", false);
    d->probe.z = desc_num(sub, "z", 2);
    d->probe.off[0] = desc_item(qdict_get_qlist(o, "probe_offset"), 0, 0);
    d->probe.off[1] = desc_item(qdict_get_qlist(o, "probe_offset"), 1, 0);
    /* a gantry on four Z motors; the nozzle's pressure switch; the heaters' own thermistors */
    l = qdict_get_qlist(o, "z_motors");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NZMOTOR) {
                d->zmotor[i].step_pin = desc_pin(sub, "step");
                d->zmotor[i].dir_pin = desc_pin(sub, "dir");
                d->zmotor[i].dir_low_is_up = qdict_get_try_bool(sub, "dir_low_is_up", false);
                d->zmotor[i].steps_per_mm = desc_num(sub, "steps_per_mm", 400);
                d->zmotor[i].driver = desc_num(sub, "driver", -1);
                d->zmotor_x[i] = desc_num(sub, "x", 0);
                d->zmotor_y[i] = desc_num(sub, "y", 0);
                i++;
            }
        }
    }
    d->nz = i == NZMOTOR ? NZMOTOR : 0;
    sub = qdict_get_qdict(o, "pad");
    d->pad.pin = desc_pin(sub, "pin");
    d->pad.low = sub && qdict_get_try_bool(sub, "low", false);
    d->pad.x = desc_num(sub, "x", 0);
    d->pad.y = desc_num(sub, "y", 0);
    d->pad.reach = desc_num(sub, "reach", 5);
    d->pad.top = desc_num(sub, "z", 0);
    sub = qdict_get_qdict(o, "lcd");
    d->lcd.clk = desc_pin(sub, "clk");
    d->lcd.mosi = desc_pin(sub, "mosi");
    d->lcd.cs = desc_pin(sub, "cs");
    d->lcd.a0 = desc_pin(sub, "a0");
    d->lcd.rst = desc_pin(sub, "rst");
    d->lcd.enc[0] = desc_pin(sub, "encoder_a");
    d->lcd.enc[1] = desc_pin(sub, "encoder_b");
    d->lcd.click = desc_pin(sub, "click");
    d->lcd.click_low = sub && qdict_get_try_bool(sub, "click_low", false);
    d->lcd.beeper = desc_pin(sub, "beeper");
    d->buzzer = d->lcd.beeper;                  /* (a description from before "buzzer") */
    sub = qdict_get_qdict(o, "buzzer");
    if (sub) {
        d->buzzer = desc_pin(sub, "pin");
        d->buzzer_pwm = qdict_get_try_bool(sub, "pwm", false);
    }
    sub = qdict_get_qdict(o, "thermistor_tables");
    for (i = 0; i < 2; i++) {
        const QDict *t = sub ? qdict_get_qdict(sub, i ? "bed" : "hotend") : NULL;
        const QList *points = t ? qdict_get_qlist(t, "points") : NULL;
        Heater *h = i ? &d->bed : &d->hotend;
        double at[3], ohms[3];
        int k = 0;

        if (points) {
            QLIST_FOREACH_ENTRY(points, e) {
                const QList *point = qobject_to(QList, qlist_entry_obj(e));

                if (point && k < 3) {
                    at[k] = desc_item(point, 0, 0);
                    ohms[k++] = desc_item(point, 1, 0);
                }
            }
        }
        if (k == 3 && ohms[0] > 0 && ohms[1] > 0 && ohms[2] > 0 && desc_num(t, "pullup", 0) > 0) {
            thermistor_coefficients(at, ohms, h->table);
            h->pullup = desc_num(t, "pullup", 4700);
        }
    }
    for (i = 0; i < NLED; i++) {
        d->led[i].pin = NOPIN;
    }
    l = qdict_get_qlist(o, "leds");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NLED) {
                d->led[i].pin = desc_pin(sub, "pin");
                d->led[i++].count = desc_num(sub, "count", 1);
            }
        }
    }
    ap_desc_read(d, o);                         /* probes a person fitted */
    return d;
}

#include "klipper_sim_board.c.inc"

/* ---- can=ID: the chip's CAN controller (CAN0; an AT32F403A's CAN2) on a bus elsewhere ---- */

static void boards_can_sent(void *board, const BxCanFrame *f)
{
    BoardState *s = ((McuLink *)board)->board;
    uint8_t rec[BXCAN_RECORD];

    bxcan_pack(f, rec);
    qemu_chr_fe_write_all(&s->can_be, rec, sizeof(rec));
}

static int boards_can_room(void *opaque)
{
    BoardState *s = opaque;

    return BXCAN_RECORD - s->can_have;
}

static void boards_can_receive(void *opaque, const uint8_t *buf, int size)
{
    BoardState *s = opaque;

    while (size > 0) {
        int n = MIN(size, BXCAN_RECORD - s->can_have);

        memcpy(s->can_rec + s->can_have, buf, n);
        s->can_have += n;
        buf += n;
        size -= n;
        if (s->can_have == BXCAN_RECORD) {
            BxCanFrame f;

            bxcan_unpack(s->can_rec, &f);
            s->can_have = 0;
            gd32_can_receive(&s->mcu[s->chip], &f);     /* (one its filters do not take: as on a bus, nobody minds) */
        }
    }
}

static void boards_can_join(BoardState *s)
{
    Chardev *chr = s->can_id && *s->can_id ? qemu_chr_find(s->can_id) : NULL;

    if (!s->can_id || !*s->can_id) {
        return;
    }
    if (!chr) {
        error_report("can: no character device \"%s\"", s->can_id);
        exit(1);
    }
    if (!qemu_chr_fe_init(&s->can_be, chr, &error_fatal)) {
        exit(1);
    }
    qemu_chr_fe_set_handlers(&s->can_be, boards_can_room, boards_can_receive, NULL, NULL, s, NULL, true);
    s->mcu[s->chip].can_sent = boards_can_sent;
}

static void boards_get_uid(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint8_t tag = BOARDS_MACHINE(obj)->uid_tag;

    visit_type_uint8(v, name, &tag, errp);
}

static void boards_set_uid(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &BOARDS_MACHINE(obj)->uid_tag, errp);
}

static char *boards_get_can(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->can_id);
}

static void boards_set_can(Object *obj, const char *value, Error **errp)
{
    g_free(BOARDS_MACHINE(obj)->can_id);
    BOARDS_MACHINE(obj)->can_id = g_strdup(value);
}

static void boards_init(MachineState *machine)
{
    BoardState *s = BOARDS_MACHINE(machine);
    const BoardDesc *d = desc_load(s->desc_path);
    GD32State *mcu = &s->mcu[s->chip];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    s->d = d;
    if (s->chip < 0 || s->chip >= d->nmcu) {
        error_report("chip: this printer has chips 0 to %d", d->nmcu - 1);
        exit(1);
    }
    s->w = &s->own_world;
    if (s->world_path) {
        s->w = cpu_clock_share_file(s->world_path, sizeof(World));
        if (!s->w) {
            error_report("world: cannot share %s", s->world_path);
            exit(1);
        }
    } else if (d->nmcu > 1) {
        error_report("world: this printer has %d chips; their emulators need a file to share (world=FILE)", d->nmcu);
        exit(1);
    }
    s->link[s->chip] = (McuLink){ s, s->chip };
    mcu->board = &s->link[s->chip];
    mcu->pin_out = board_pin_out;
    mcu->adc_read = board_adc_read;
    mcu->motor_sense = board_motor_sense;
    mcu->capture_hz = board_capture_hz;
    mcu->spi_bus_byte = board_spi_bus_byte;
    mcu->count_hz = board_count_hz;
    mcu->count_steady = board_count_steady;
    mcu->line_bytes = board_line_bytes;
    if (d->rp2040[s->chip]) {
        /* an RP2040 (rp2040.c): its USB cable is the first "serial"; its firmware a .uf2 or the flash's image */
        s->rp = rp2040_init(mcu, OBJECT(machine), d->mcu_name[s->chip], s->chip, s->uid_tag, serial_hd(0));
        if (machine->kernel_filename) {
            rp2040_load(s->rp, machine->kernel_filename);
        }
        goto chip_made;
    }
    mcu->uart_out = board_uart_out;
    if (d->stm32[s->chip]) {
        /* its line to the printer is its USB port: the first "serial" is that cable (usb_chip_link.h), no UART */
        stm32f103(mcu, s->chip, serial_hd(0));
    } else if (d->at32[s->chip] == AT32_F403A) {
        /* Klipper's line is its UART, the first "serial"; its USB port's cable (a CAN bridge that names the firmware) the third, if any */
        at32f403a(mcu, s->chip, serial_hd(2));
    } else if (d->at32[s->chip] == AT32_F415) {
        at32f415(mcu, s->chip, serial_hd(0));   /* on USB alone, as an STM32F103 */
    }
    mcu->h7_creator5 = d->creator5[s->chip];
    if (s->uid_tag) {
        mcu->uid[10] = s->uid_tag;              /* (before gd32_init(), which puts the number where the program reads it) */
    }
    gd32_init(mcu, OBJECT(machine), d->mcu_name[s->chip], d->family[s->chip],
              d->stm32[s->chip] || d->at32[s->chip] == AT32_F415 ? NULL : serial_hd(0));
    if (d->behind[s->chip]) {
        /* RS-485 boards on this chip's second serial port (the K2's extruder drive) */
        char *bad = NULL;

        if (!gd32_behind(mcu, d->behind[s->chip], &bad)) {
            error_report("desc: chip \"%s\": \"behind\": not understood: %s", d->mcu_name[s->chip], bad ?: "");
            exit(1);
        }
    }
    if (machine->kernel_filename && (d->stm32[s->chip] || d->at32[s->chip])) {
        stm32_load(mcu, machine->kernel_filename);  /* (an Artery chip's firmware too is its flash from the start) */
    } else if (machine->kernel_filename && (d->family[s->chip] == GD32_N32G455 || d->family[s->chip] == GD32_N32G430)) {
        /* the application where FlashForge's boot stage looks for it; a .hex says so itself */
        uint32_t app = gd32_load_image(mcu, machine->kernel_filename, d->family[s->chip] == GD32_N32G430 ? N32G430_APP : N32G455_APP);

        n32_set_app(mcu, app, !d->no_boot_stage[s->chip]);
    } else if (machine->kernel_filename && (d->creator5[s->chip] || g_str_has_suffix(machine->kernel_filename, ".hex"))) {
        /* a whole image (the Creator 5's mainboard: linked at the start of the flash, no boot loader) */
        gd32_load_image(mcu, machine->kernel_filename, 0x08000000);
    } else if (machine->kernel_filename) {
        gd32_load_app(mcu, machine->kernel_filename);
    }
chip_made:
    if (s->sim_fw) {
        sim_chip_init(s);           /* no firmware runs: a model of it has the line and the pins */
    }
    gd32_line_rate(mcu, s->line_rate);
    boards_can_join(s);
    if (s->bootloader) {
        /* Creality's firmware files are named by what the boot loader says: board-firmware.bin */
        g_autofree char *base = g_path_get_basename(machine->kernel_filename ?: s->sim_fw ?: "");

        gd32_boot_loader(mcu, base);
        gd32_boot_loader_writable(mcu, s->boot_hw, s->boot_flash);
    }
    armv7m_load_kernel(mcu->armv7m.cpu, NULL, 0, 0);
#ifndef _WIN32
    for (i = 0; i < d->nmcu; i++) {
        /*
         * A printer whose mainboard chip drives the motors itself (the K3) finds the ends of X
         * and Y by the knock the tool head's accelerometer feels - on another chip, in another
         * emulator.  Each emulator runs up to 3 ms ahead of the host's clock and then waits; so
         * one sees the other's motion up to 3 ms early or late, and to the accelerometer a
         * head travelling at 40 mm/s was jumping by a tenth of a millimetre: it shook by
         * 0.8 g, as much as the knock.  A quarter of a millisecond for these.
         */
        if (d->family[i] == GD32_H737) {
            icount_align_advance_ns = 250 * SCALE_US;
        }
    }
#endif
    /*
     * Before board_init(): that sets pins, and a pin of another chip's is told to that chip's
     * emulator (board_notify()) through peer_fd[] - which, still zero, was the standard input:
     * the write failed, descriptor 0 was closed, and the next file opened took its place.  On
     * macOS that ended the emulator at once (the lifeline's read of descriptor 0 came back with
     * an error: the CR-10 SE's mainboard chip did not start); on Linux nobody saw it.
     */
    s->notify_fd = -1;
    for (i = 0; i < NMCU; i++) {
        s->peer_fd[i] = -1;
    }
    board_init(s);
    qemu_register_reset(board_reset, s);
    s->wire_seen = -1;
    if (s->world_path && notify_by_port()) {
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        socklen_t len = sizeof(a);

        s->notify_fd = qemu_socket(AF_INET, SOCK_DGRAM, 0);
        if (s->notify_fd < 0 || bind(s->notify_fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
            getsockname(s->notify_fd, (struct sockaddr *)&a, &len) < 0 ||
            !qemu_set_blocking(s->notify_fd, false, NULL)) {
            error_report("world: no UDP port on this computer to be told by");
            exit(1);
        }
        s->w->notify_port[s->chip] = ntohs(a.sin_port);
        qemu_set_fd_handler(s->notify_fd, board_look, NULL, s);
        board_look(s);
    } else if (s->world_path) {
#ifndef _WIN32
        g_autofree char *path = g_strdup_printf("%s.%d", s->world_path, s->chip);

        unlink(path);
        if (mkfifo(path, 0600) < 0 || (s->notify_fd = open(path, O_RDWR | O_NONBLOCK)) < 0) {
            error_report("world: cannot make %s", path);
            exit(1);
        }
        qemu_set_fd_handler(s->notify_fd, board_look, NULL, s);
        board_look(s);
#endif
    }
    if (serial_hd(1)) {
        qemu_chr_fe_init(&s->motion, serial_hd(1), &error_fatal);
        s->motion_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, motion_report, s);
        timer_mod(s->motion_timer, now + MOTION_NS);
    }
    box_init(s);
    lcd_init(s);
}

/* the printer's state for whoever watches: "x=110.000 y=90.000 z=12.000 e=0.000 hotend=24.0 bed=24.0 ..." */
static char *boards_get_state(Object *obj, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);
    const BoardDesc *d = s->d;
    GString *out = g_string_new(NULL);
    int i;

    if (!d) {
        return g_string_free(out, false);
    }
    heater_advance(s, &s->hotend);
    heater_advance(s, &s->bed);
    g_string_printf(out, "x=%.3f y=%.3f z=%.3f e=%.3f hotend=%.1f bed=%.1f hotend_on=%d bed_on=%d",
                    coordinate(s, AXIS_X), coordinate(s, AXIS_Y), coordinate(s, AXIS_Z), coordinate(s, AXIS_E),
                    s->hotend.temp, s->bed.temp, s->hotend.on, s->bed.on);
    for (i = 0; i < d->nhotend_more; i++) {
        heater_advance(s, &s->hotend_more[i]);
        g_string_append_printf(out, " hotend%d=%.1f hotend%d_on=%d", i + 1, s->hotend_more[i].temp, i + 1, s->hotend_more[i].on);
    }
    if (pin_here(s, s->axis[AXIS_X].stop_pin)) {
        g_string_append_printf(out, " x_stop=%d y_stop=%d",
                               !!pin_get(s, s->axis[AXIS_X].stop_pin) == s->axis[AXIS_X].stop_high,
                               !!pin_get(s, s->axis[AXIS_Y].stop_pin) == s->axis[AXIS_Y].stop_high);
    }
    for (i = 0; i < d->ndriver; i++) {
        if (pin_here(s, s->driver[i].diag_pin)) {
            g_string_append_printf(out, " stall%d=%d", i, pin_get(s, s->driver[i].diag_pin));
        }
    }
    if (d->touch_signal != NOPIN) {
        g_string_append_printf(out, " touch=%s%s", s->w->touch_down ? "down" : "up", s->w->touch_hit ? ",hit" : "");
    }
    for (i = 0; i < d->ngauge; i++) {
        g_string_append_printf(out, " gauge%s=%d", d->ngauge > 1 ? (const char *[]){ "0", "1", "2", "3" }[i] : "",
                               (int)(s->gauge[i].value ^ 0x800000) - 0x800000);
    }
    if (s->lag_timer) {
        g_string_append_printf(out, " behind=");
        for (i = 0; i < d->nmcu; i++) {
            g_string_append_printf(out, "%s%.1f", i ? "/" : "", s->w->lag_us[i] / 1e3);
        }
        g_string_append_printf(out, "ms slowed=%.2f", MAX(s->w->lag_pct, 100) / 100.0);
    }
    {
        /* the factor in force and who asks for what: the board, being busy; each chip, for Klipper's deadlines */
        const ScribblerClock *c = cpu_clock_shared();

        g_string_append_printf(out, " factor=%.2f board=%d%%busy/%.2f", MAX(cpu_clock_slow_pct, 100) / 100.0,
                               qatomic_read(&c->board_busy) / 10, MAX(qatomic_read(&c->board_pct), 100) / 100.0);
        for (i = 0; i < d->nmcu && i < SCRIBBLER_CLOCK_CHIPS; i++) {
            g_string_append_printf(out, "%s%.2f", i ? "/" : " deadlines=", MAX(qatomic_read(&c->chip_pct[i]), 100) / 100.0);
        }
        g_string_append_printf(out, " armed=%x core=%.2f", qatomic_read(&c->armed), MAX(qatomic_read(&c->core_pct), 100) / 100.0);
        if (s->kw.known) {
            g_string_append_printf(out, " steps_ahead=%.0fms", kw_step_ahead(&s->kw, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) / 1e6);
        }
        /* this chip's queue of moves (kw_moves(): now, the most so far, of how many), and the bytes that waited for its time (gd32f303.c) */
        if (s->kw.mv_room) {
            g_string_append_printf(out, " moves=%d/%d/%d", kw_moves(&s->kw, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), NULL), s->kw.mv_peak, s->kw.mv_room);
        }
        g_string_append_printf(out, " held=%" PRIu64 "/%.1fms", s->mcu[s->chip].hq_held, s->mcu[s->chip].hq_longest / 1e6);
    }
    return g_string_free(out, false);
}


/*
 * What the person at the printer does to it, while it runs: words "name=value" with spaces
 * between.  filament0=out|in (the first filament switch, 1 the second ...), fan0=blocked|ok,
 * hotend_sensor=open|ok and bed_sensor (the thermistor unplugged), hotend_heater=dead|ok and
 * bed_heater, bed_tilt_x= bed_tilt_y= bed_bow= (mm: the bed higher at the right, at the back,
 * in the middle), bed_weight= (grams put on the middle of the bed; 0 takes it away).  Given to any of the printer's emulators; all of them hear of it.
 */
static void boards_set_control(Object *obj, const char *value, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    World *w = s->w;
    int i, n;

    if (!s->d) {
        return;
    }
    for (i = 0; words[i]; i++) {
        char *eq = strchr(words[i], '=');
        const char *v = eq ? eq + 1 : "";
        bool yes = !strcmp(v, "out") || !strcmp(v, "blocked") || !strcmp(v, "open") || !strcmp(v, "dead") || !strcmp(v, "1");
        int32_t *bits = NULL;

        if (!eq) {
            continue;
        }
        *eq = 0;
        n = 0;
        if (sscanf(words[i], "filament%d", &n) == 1) {
            bits = &w->filament_out;
        } else if (sscanf(words[i], "fan%d", &n) == 1) {
            bits = &w->fan_blocked;
        } else if (!strcmp(words[i], "hotend_sensor") || !strcmp(words[i], "bed_sensor")) {
            bits = &w->therm_open;
            n = words[i][0] == 'b';
        } else if (!strcmp(words[i], "hotend_heater") || !strcmp(words[i], "bed_heater")) {
            bits = &w->heater_dead;
            n = words[i][0] == 'b';
        } else if (!strcmp(words[i], "tool")) {
            /* which tool head is on the carriage (0 to 3), or "none": all in their docks */
            w->tool_on = g_ascii_isdigit(v[0]) ? MIN(atoi(v), 3) + 1 : 0;
            w->head_out &= ~(w->tool_on ? 1 << (w->tool_on - 1) : 0);
        } else if (g_str_has_suffix(words[i], "_offset") && sscanf(words[i], "head%d", &n) == 1 && n >= 0 && n < NPLACE) {
            /* head2_offset=0.1/-0.05/0.02: how that head's nozzle sits against the carriage's place, mm in X, Y, Z */
            g_auto(GStrv) part = g_strsplit(v, "/", 3);
            int k;

            for (k = 0; k < 3 && part[k]; k++) {
                w->head_off[n][k] = g_ascii_strtod(part[k], NULL);
            }
        } else if (sscanf(words[i], "head%d", &n) == 1 && n >= 0 && n < NPLACE) {
            /* head1=out: taken away by hand, from its dock or off the carriage; =in: put back into its dock */
            if (!strcmp(v, "out")) {
                w->head_out |= 1 << n;
                if (w->tool_on == n + 1) {
                    w->tool_on = 0;
                }
            } else {
                w->head_out &= ~(1 << n);
            }
        } else if (sscanf(words[i], "dock%d", &n) == 1 && n >= 0 && n < NPLACE) {
            /* dock1=jam: its latch neither takes hold nor lets go; =ok */
            w->dock_jam = !strcmp(v, "jam") ? w->dock_jam | 1 << n : w->dock_jam & ~(1 << n);
        } else if (!strcmp(words[i], "plate")) {
            w->plate_off = !strcmp(v, "off");   /* the build plate taken off the bed; =on */
        } else if (!strcmp(words[i], "mains")) {
            w->mains_off = !strcmp(v, "off");   /* the mains cut, for the firmware's power-loss recovery; =on */
        } else if (!strcmp(words[i], "bed_tilt_x")) {
            w->bed_tilt[0] = g_ascii_strtod(v, NULL);
        } else if (!strcmp(words[i], "bed_tilt_y")) {
            w->bed_tilt[1] = g_ascii_strtod(v, NULL);
        } else if (!strcmp(words[i], "bed_bow")) {
            w->bed_bow = g_ascii_strtod(v, NULL);
        } else if (!strcmp(words[i], "bed_weight")) {
            w->bed_load = MAX(g_ascii_strtod(v, NULL), 0);    /* grams on the bed's middle; 0 or "off": taken away */
        } else {
            error_setg(errp, "control: \"%s\" is not something that can be done to the printer", words[i]);
            return;
        }
        if (bits && n >= 0 && n < 8) {
            if (yes) {
                qatomic_or(bits, 1 << n);
            } else {
                qatomic_and(bits, ~(1 << n));
            }
        }
    }
    board_look(s);
    for (i = 0; i < s->d->nmcu; i++) {
        board_notify(s, P(i, 'A', 0));
    }
}

/* everything about the simulated printer at this moment, for a program that shows it: JSON */
static char *boards_get_status(Object *obj, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);
    const BoardDesc *d = s->d;
    GString *o = g_string_new("{");
    World *w;
    int i, k, n;

    if (!d) {
        return g_string_free(o, false);
    }
    w = s->w;
    heater_advance(s, &s->hotend);
    heater_advance(s, &s->bed);
    /*
     * Why time is slowed, in words for the person at the window (gui/main.cpp explains each on
     * hover): the floors set by hand while the accelerometer measures or a probe comes down,
     * a chip's emulator behind the host's clock (lag_tick), the board's processors busy
     * (board-watch), the SoC's own core behind, a deadline of Klipper's between chips near or
     * a chip's emulator stalled (kw_tick, stall_pct).  Joined by ", ".
     */
    {
        const char *why[7];
        g_autofree char *joined = NULL;
        int nwhy = 0;

        if (w->slow & SLOW_ACCEL_ANY) {
            why[nwhy++] = "measuring vibrations";
        }
        if (w->slow & SLOW_PROBE) {
            why[nwhy++] = "probing";
        }
        if (w->lag_pct > 100) {
            why[nwhy++] = "your computer is busy";
        }
        if (qatomic_read(&cpu_clock_shared()->board_pct) > 100) {
            why[nwhy++] = "printer's computer busy";
        }
        if (qatomic_read(&cpu_clock_shared()->core_pct) > 100) {
            why[nwhy++] = "co-processor behind";
        }
        if (kw_late()) {
            why[nwhy++] = "keeping chips in sync";
        }
        why[nwhy] = NULL;
        joined = g_strjoinv(", ", (char **)why);
        g_string_append_printf(o, "\"x\": %.3f, \"y\": %.3f, \"z\": %.3f, \"e\": %.3f, \"hotend\": %.1f, \"bed\": %.1f, "
                               "\"heating\": [%d, %d], \"slow\": %.2f, \"slow_for\": \"%s\", \"behind_ms\": [",
                               coordinate(s, AXIS_X), coordinate(s, AXIS_Y), coordinate(s, AXIS_Z), coordinate(s, AXIS_E),
                               s->hotend.temp, s->bed.temp, w->heat_on & 1, w->heat_on >> 1 & 1,
                               MAX(cpu_clock_slow_pct, 100) / 100.0, joined);
    }
    for (i = 0; i < d->nmcu; i++) {
        g_string_append_printf(o, "%s%.1f", i ? ", " : "", w->lag_us[i] / 1e3);
    }
    g_string_append(o, "], \"fans\": [");
    for (i = n = 0; i < NFAN; i++) {
        if (d->fan[i].tach != NOPIN) {
            g_string_append_printf(o, "%s{\"turning\": %s, \"blocked\": %s}", n++ ? ", " : "",
                                   w->fan_run >> i & 1 ? "true" : "false", w->fan_blocked >> i & 1 ? "true" : "false");
        }
    }
    g_string_append(o, "], \"filament\": [");
    for (i = n = 0; i < 4; i++) {
        if (d->held_low[i] != NOPIN || d->held_high[i] != NOPIN) {
            g_string_append_printf(o, "%s%s", n++ ? ", " : "", w->filament_out >> i & 1 ? "false" : "true");
        }
    }
    g_string_append_printf(o, "], \"sensors_open\": [%s, %s], \"heaters_dead\": [%s, %s], "
                           "\"bed_shape\": {\"tilt_x\": %g, \"tilt_y\": %g, \"bow\": %g}",
                           w->therm_open & 1 ? "true" : "false", w->therm_open & 2 ? "true" : "false",
                           w->heater_dead & 1 ? "true" : "false", w->heater_dead & 2 ? "true" : "false",
                           w->bed_tilt[0], w->bed_tilt[1], w->bed_bow);
    if (d->heat_boost > 1 || d->heat_scale > 1) {
        /* fast heating: as the printer was started with (the heaters' own state is in each one's emulator) */
        g_string_append_printf(o, ", \"heat\": {\"fast\": %g, \"scale\": %g}", d->heat_boost, d->heat_scale);
    }
    if (kit_lever(d) || d->kit.nregion) {
        /* the K1 CFS kit's head: counted by the chip that steps X (the status is asked of the first) */
        g_string_append_printf(o, ", \"kit\": {\"lever\": {\"touched\": %s, \"home\": %s, \"strikes\": %d, \"cuts\": %d, \"past_end\": %d}, \"regions\": [",
                               s->kit_touched ? "true" : "false", s->kit_home ? "true" : "false", s->kit_strikes, s->kit_cuts, s->kit_broken);
        for (i = 0; i < d->kit.nregion; i++) {
            g_string_append_printf(o, "%s{\"name\": \"%s\", \"in\": %s, \"entries\": %d, \"wrong\": %d}", i ? ", " : "",
                                   d->kit.region[i].name, s->kit_at[i] == 2 ? "true" : "false", s->kit_entries[i], s->kit_wrongs[i]);
        }
        g_string_append(o, "], \"last_wrong\": ");
        if (s->kit_last[0]) {
            g_string_append_printf(o, "\"%s\"}", s->kit_last);
        } else {
            g_string_append(o, "null}");
        }
    }
    if (d->touch_signal != NOPIN) {
        g_string_append_printf(o, ", \"touch\": {\"out\": %s, \"pushed\": %s}", w->touch_down ? "true" : "false",
                               w->touch_hit ? "true" : "false");
    }
    if (d->probe.pin != NOPIN) {
        g_string_append_printf(o, ", \"probe\": %s", w->probe_hit ? "true" : "false");
    }
    ap_status(s, o);
    if (d->nz) {
        /* the gantry's four corners, mm over the bed's level, in Klipper's order of the Z motors */
        g_string_append_printf(o, ", \"gantry\": [%.4f", w->pos[AXIS_Z] / s->axis[AXIS_Z].steps_per_mm);
        for (i = 1; i < d->nz; i++) {
            g_string_append_printf(o, ", %.4f", w->zpos[i] / d->zmotor[i].steps_per_mm);
        }
        g_string_append(o, "]");
    }
    if (d->pad.pin != NOPIN) {
        g_string_append_printf(o, ", \"pad\": %s", w->pad_hit ? "true" : "false");
    }
    if (d->sel.npos) {
        /* a filament selector: the disc's angle, the place it shows (from 1; 0: between places), its motor */
        g_string_append_printf(o, ", \"selector\": {\"angle\": %.1f, \"place\": %d, \"motor\": %d}", w->sel_angle,
                               selector_place(w->sel_angle, d->sel.npos) + 1, w->sel_dir);
    }
    if (d->buzzer != NOPIN && pin_here(s, d->buzzer)) {
        g_string_append_printf(o, ", \"beeper\": {\"on\": %s, \"beeps\": %u, \"hz\": %d}", s->tone.said_hz ? "true" : "false",
                               s->tone.changes, s->tone.said_hz);
    }
    if (d->dock.n) {
        /* tool heads with docks: where each is ("dock", "carriage", "out"), the dock the carriage stands in (-1: none),
           jammed docks, filament in each head, the build plate, each nozzle against the carriage's place */
        g_string_append(o, ", \"docks\": {\"at\": [");
        for (i = 0; i < d->dock.n; i++) {
            g_string_append_printf(o, "%s\"%s\"", i ? ", " : "", w->head_out >> i & 1 ? "out" : w->tool_on == i + 1 ? "carriage" : "dock");
        }
        g_string_append_printf(o, "], \"tool\": %d, \"in\": %d, \"jammed\": [", w->tool_on - 1, w->dock_in - 1);
        for (i = 0; i < d->dock.n; i++) {
            g_string_append_printf(o, "%s%s", i ? ", " : "", w->dock_jam >> i & 1 ? "true" : "false");
        }
        g_string_append(o, "], \"filament\": [");     /* each head's own filament sensor: filament in it */
        for (i = 0; i < d->dock.n; i++) {
            g_string_append_printf(o, "%s%s", i ? ", " : "", w->filament_out >> i & 1 ? "false" : "true");
        }
        g_string_append_printf(o, "], \"plate\": %s, \"x\": [", w->plate_off ? "false" : "true");
        for (i = 0; i < d->dock.n; i++) {
            g_string_append_printf(o, "%s%g", i ? ", " : "", d->dock.x[i]);
        }
        g_string_append_printf(o, "], \"y\": %g, \"offsets\": [", d->dock.y[0]);
        for (i = 0; i < d->dock.n; i++) {
            g_string_append_printf(o, "%s[%g, %g, %g]", i ? ", " : "", w->head_off[i][0], w->head_off[i][1], w->head_off[i][2]);
        }
        g_string_append(o, "]}");
    }
    if (d->mains.pin != NOPIN) {
        /* a printer that watches the mains: whether they are there (control mains=off cuts them) */
        g_string_append_printf(o, ", \"mains\": %s", w->mains_off ? "false" : "true");
    }
    if (d->changer.nplace) {
        /* the nozzle changer: its places, and where each hot end is (the place's number; the number of places: in the head) */
        g_string_append_printf(o, ", \"changer\": {\"place_y\": %g, \"place_x\": [", d->changer.place_y);
        for (i = 0; i < d->changer.nplace; i++) {
            g_string_append_printf(o, "%s%g", i ? ", " : "", d->changer.place_x[i]);
        }
        g_string_append(o, "], \"at\": [");
        for (i = 0; i < d->changer.nplace; i++) {
            g_string_append_printf(o, "%s%d", i ? ", " : "", w->hotend_at[i] == NPLACE ? d->changer.nplace : w->hotend_at[i]);
        }
        g_string_append_printf(o, "], \"clamp_open\": %s, \"head_sees\": %s}", w->clamp_open ? "true" : "false",
                               w->head_sees ? "true" : "false");
    }
    g_string_append(o, ", \"leds\": [");
    for (i = n = 0; i < NLED; i++) {
        if (d->led[i].pin != NOPIN) {
            g_string_append_printf(o, "%s[", n++ ? ", " : "");
            for (k = 0; k < MIN(w->led_bytes[i], LED_MAX * 4); k++) {
                g_string_append_printf(o, "%s%d", k ? ", " : "", w->led[i][k]);
            }
            g_string_append(o, "]");
        }
    }
    g_string_append(o, "]}");
    return g_string_free(o, false);
}

static char *boards_get_desc(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->desc_path);
}

static void boards_set_desc(Object *obj, const char *value, Error **errp)
{
    g_free(BOARDS_MACHINE(obj)->desc_path);
    BOARDS_MACHINE(obj)->desc_path = g_strdup(value);
}

static char *boards_get_world(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->world_path);
}

static void boards_set_world(Object *obj, const char *value, Error **errp)
{
    g_free(BOARDS_MACHINE(obj)->world_path);
    BOARDS_MACHINE(obj)->world_path = g_strdup(value);
}

static void boards_get_chip(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    int64_t chip = BOARDS_MACHINE(obj)->chip;

    visit_type_int(v, name, &chip, errp);
}

static void boards_set_chip(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    int64_t chip;

    if (visit_type_int(v, name, &chip, errp)) {
        BOARDS_MACHINE(obj)->chip = chip;
    }
}


static bool boards_get_bootloader(Object *obj, Error **errp)
{
    return BOARDS_MACHINE(obj)->bootloader;
}

static void boards_set_bootloader(Object *obj, bool value, Error **errp)
{
    BOARDS_MACHINE(obj)->bootloader = value;
}

static char *boards_get_boot_hw(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->boot_hw);
}

static void boards_set_boot_hw(Object *obj, const char *value, Error **errp)
{
    g_free(BOARDS_MACHINE(obj)->boot_hw);
    BOARDS_MACHINE(obj)->boot_hw = g_strdup(value);
}

static char *boards_get_boot_flash(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->boot_flash);
}

static void boards_set_boot_flash(Object *obj, const char *value, Error **errp)
{
    g_free(BOARDS_MACHINE(obj)->boot_flash);
    BOARDS_MACHINE(obj)->boot_flash = g_strdup(value);
}

static bool boards_get_line_rate(Object *obj, Error **errp)
{
    return BOARDS_MACHINE(obj)->line_rate;
}

static void boards_set_line_rate(Object *obj, bool value, Error **errp)
{
    BOARDS_MACHINE(obj)->line_rate = value;
}

static void boards_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), ARM_CPU_TYPE_NAME("cortex-m7"), NULL };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "A Creality printer's chip and the printer on its pins, as described in a file (desc=FILE from tools/printer-desc.py)";
    mc->init = boards_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->default_cpus = mc->min_cpus = mc->max_cpus = 1;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "desc", boards_get_desc, boards_set_desc);
    object_class_property_set_description(oc, "desc", "The file that describes the printer (tools/printer-desc.py)");
    object_class_property_add(oc, "chip", "int", boards_get_chip, boards_set_chip, NULL, NULL);
    object_class_property_set_description(oc, "chip", "Which of the printer's chips this emulator is (0 unless given)");
    object_class_property_add_bool(oc, "bootloader", boards_get_bootloader, boards_set_bootloader);
    object_class_property_set_description(oc, "bootloader", "The chip answers as Creality's boot loader until the "
                                          "printer's system starts its firmware (the Hi's mcu_update expects that)");
    object_class_property_add_str(oc, "boot-hw", boards_get_boot_hw, boards_set_boot_hw);
    object_class_property_set_description(oc, "boot-hw", "With bootloader=on: the loader's own half of the version it "
                                          "says (\"mcu0_120_G32\"); the other half is the program's own, at 0x200 in it");
    object_class_property_add_str(oc, "boot-flash", boards_get_boot_flash, boards_set_boot_flash);
    object_class_property_set_description(oc, "boot-flash", "With bootloader=on: the loader takes a new program (01 fe), "
                                          "keeps it in this file and starts it on 02 fd");
    object_class_property_add_bool(oc, "line-rate", boards_get_line_rate, boards_set_line_rate);
    object_class_property_set_description(oc, "line-rate", "Bytes from the printer's system reach the chip no faster than "
                                          "the line's baud rate carries them (Klipper reckons with that)");
    object_class_property_add_str(oc, "world", boards_get_world, boards_set_world);
    object_class_property_set_description(oc, "world", "A file through which the emulators of one printer's chips share "
                                          "where its axes are, how warm it is and what one chip's pin does to another's");
    object_class_property_add_str(oc, "state", boards_get_state, NULL);
    object_class_property_set_description(oc, "state", "Positions, temperatures and switches of the simulated printer");
    object_class_property_add_str(oc, "status", boards_get_status, NULL);
    object_class_property_set_description(oc, "status", "The simulated printer at this moment, as JSON");
    object_class_property_add_str(oc, "control", NULL, boards_set_control);
    object_class_property_set_description(oc, "control", "What the person at the printer does to it: filament0=out, fan0=blocked, "
                                          "hotend_sensor=open, bed_heater=dead, bed_tilt_x=0.3, bed_bow=0.2 ...");
    object_class_property_add_str(oc, "sim", boards_get_sim, boards_set_sim);
    object_class_property_set_description(oc, "sim", "The chip is simulated: this is its firmware file, read for its dictionary and not run (no -kernel)");
    object_class_property_add_str(oc, "can", boards_get_can, boards_set_can);
    object_class_property_set_description(oc, "can", "A character device that is the bus of the chip's CAN controller: "
                                          "frames as 16-byte records both ways (bxcan.h)");
    object_class_property_add(oc, "uid", "uint8", boards_get_uid, boards_set_uid, NULL, NULL);
    object_class_property_set_description(oc, "uid", "Makes the chip's 96-bit number differ (byte 10): two boards of one "
                                          "description, e.g. CAN nodes Klipper tells apart by it");
    object_class_property_add_str(oc, "sim-state", boards_get_sim_state, NULL);
    object_class_property_set_description(oc, "sim-state", "\"emulated\", or what the simulated chip is doing");
    object_class_property_add_str(oc, "description", boards_get_description, NULL);
    object_class_property_set_description(oc, "description", "The printer's description in use, in the form desc=FILE takes");
}

static const TypeInfo boards_types[] = {
    {
        .name = TYPE_BOARDS_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(BoardState),
        .class_init = boards_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(boards_types)

#endif  /* PRINTER_BOARDS_TEST */
