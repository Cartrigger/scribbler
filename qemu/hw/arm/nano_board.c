/*
 * The board of Creality's CFS nano filament unit (the K3's "Filament Feed System") on its chip's
 * pins, for the unit frame (unit_frame.c, board=nano; the machine cfs-nano-unit): two stepper
 * drivers, the selector cam with its home sensor, four filaments with their inlet sensors,
 * buffers and odometer wheels, four lights.
 *
 * desc: the unit, in the lines creality_nano.c takes (so one description serves both):
 *   unit NUMBER VERSION     the chip's 12-byte number (24 hex digits) and the 25 characters the
 *                           loader shall say; their first 12 are the board (cfs4_300_G31: with
 *                           buffers; cfs4_200_G31: without)
 *   inlet LETTER spool|none what is at an inlet (A to D)
 *   path MM                 from the unit to the tool head's filament switch (700: the program feeds a
 *                           filament 620 mm in by itself when it is put in, and must not meet a stop on that way)
 *   at LETTER MM [TAIL]     where this channel's filament ends (as `store` keeps it)
 *   order reversed|straight which of the program's channels an inlet is: A = CH4 .. D = CH1
 *                           (reversed, as a K3 tells the unit by command 22), or A = CH1
 * control: nano_a=out, =in, =empty, =jam, =clog, =ok (the frame: nano=off, =on).
 *
 * The board, from the program (cfs4_326_000 and cfs4_231_000, read statically;
 * ~/scribbler-work/src/cfs-nano-firmware.md has the addresses):
 *   cam stepper    enable PB0 (low: on), direction PB1 (high: forward), step PB2; 24576 steps a turn
 *   feed stepper   enable PB5, direction PA10, step PC8; 12288 steps for 27.96 mm of filament
 *   cam's home     PC7 low while the cam's flag is in the sensor; the program takes as zero the
 *                  place 816 steps into the flag
 *   inlets         ADC channels 14, 15, 6, 7 for CH1..CH4: filament when below 1.80 V
 *   buffers        ADC channels 10..13 (board 300): above 2.00 V "full", below 1.60 V "empty"
 *   odometers      PB12..PB15: an edge every 2.33 mm of filament, either way
 *   lights         four of the WS2812 kind on PA0, sent by TIMER1 and DMA0 channel 1
 * Chosen (the program does not say): the flag is 24 degrees wide; the feed gear has the
 * filament of the channel whose place (45, 135, 225, 315 degrees) the cam is within 10 degrees
 * of, and a channel it does not have runs free; a buffer has NANO_BUFFER mm of travel and its
 * sensor reads 1.0 V empty to 2.6 V full; an inlet reads 1.0 V with filament and 2.6 V without;
 * the way from the unit to a hot end as creality_nano.c has it (path, gears, cutter, nozzle).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qapi/error.h"
#include "unit_frame.h"
#include "unit_bus.h"
#include <math.h>

#define CAM_TURN        24576           /* steps */
#define CAM_FLAG        816             /* steps from the flag's edge to the program's zero, and as many beyond (chosen) */
#define CAM_GRIP        683             /* steps (10 degrees) either side of a channel's place where the gear has its filament (chosen) */
#define CAM_START       6827            /* where the cam stands when the unit is first switched on: 100 degrees (chosen) */
#define FEED_STEPS_MM   (12288 / 27.96)
#define WHEEL_MM_EDGE   2.33            /* mm of filament from one edge of an odometer's signal to the next */
#define NANO_BUFFER     30.0            /* mm of travel of a channel's buffer (chosen) */
#define NANO_GEARS      12.0            /* as creality_nano.c: from the head's switch to the extruder's gears */
#define NANO_CUTTER     5.0
#define NANO_NOZZLE     60.0
#define NANO_WHEEL      30.0            /* from the inlet to the feed gear and the wheel */
#define NANO_MERGE      5.0             /* one tool head: as creality_nano.c, from where the ways join to the head's switch */

#define PIN_CAM_EN      GD32_PIN('B', 0)
#define PIN_CAM_DIR     GD32_PIN('B', 1)
#define PIN_CAM_STEP    GD32_PIN('B', 2)
#define PIN_FEED_EN     GD32_PIN('B', 5)
#define PIN_FEED_DIR    GD32_PIN('A', 10)
#define PIN_FEED_STEP   GD32_PIN('C', 8)
#define PIN_HOME        GD32_PIN('C', 7)
#define PIN_WHEEL       GD32_PIN('B', 12)   /* CH1; CH2 to CH4 on the next pins */

typedef struct Filament {
    bool present;               /* at the inlet */
    bool jam, clog;
    double tip;                 /* mm from the unit to its front end */
    double tail;                /* its far end, when the spool has run out; -1: on a spool */
    double slack;               /* how far the buffer is pushed in, 0 (empty) to NANO_BUFFER */
    double wheel;               /* mm that have passed the wheel, back counted off */
} Filament;

typedef struct Nano {
    bool buffers;               /* board 300 */
    bool single;                /* one tool head: the four ways join NANO_MERGE mm before its switch (the SPARKX i7) */
    bool reversed;
    double path;
    Filament f[4];              /* by inlet: A to D, which is hot end 0 to 3 */
    int64_t cam;                /* steps from the program's zero */
    int home_level;
    uint64_t cam_steps, feed_steps;
    int wheel_level[4];
    uint32_t lights[4];         /* by the program's channel, as sent: 0xRRGGBB */
    unsigned light_frames;
    bool fresh;                 /* a unit that never ran (nothing kept of it): its filaments are put in once its program runs */
    bool put_in[4];
    int64_t running_since;
    unsigned sent_before;
} Nano;

static Nano *nano(UnitFrame *u)
{
    return u->b;
}

/* ---- which is which ---- */

static int slot_of(Nano *s, int channel)
{
    return s->reversed ? 3 - channel : channel;
}

/* the program's channel whose filament the feed gear has; -1: none */
static int cam_channel(Nano *s)
{
    int64_t at = ((s->cam % CAM_TURN) + CAM_TURN) % CAM_TURN;
    int ch;

    for (ch = 0; ch < 4; ch++) {
        int64_t place = CAM_TURN / 8 + ch * (CAM_TURN / 4);

        if (llabs(at - place) <= CAM_GRIP) {
            return ch;
        }
    }
    return -1;
}

static double gears(Nano *s)
{
    return s->path + NANO_GEARS;
}

static bool at_switch(Nano *s, const Filament *f)
{
    return f->tip >= s->path - 1e-9 && f->tail < s->path;
}

/* ---- what the chip reads ---- */

static void home_update(UnitFrame *u)
{
    Nano *s = nano(u);
    int64_t at = ((s->cam % CAM_TURN) + CAM_TURN) % CAM_TURN;
    int level = !(at < CAM_FLAG || at >= CAM_TURN - CAM_FLAG);      /* low: the flag is in the sensor */

    if (level != s->home_level) {
        s->home_level = level;
        unit_set_pin(u, PIN_HOME, level);
    }
}

static void wheel_update(UnitFrame *u, int slot)
{
    Nano *s = nano(u);
    int channel = slot_of(s, slot);
    int level = (int64_t)floor(s->f[slot].wheel / WHEEL_MM_EDGE) & 1;

    if (level != s->wheel_level[channel]) {
        s->wheel_level[channel] = level;
        unit_set_pin(u, PIN_WHEEL + channel, level);
    }
}

static unsigned nano_adc_read(UnitFrame *u, int adc)
{
    static const int inlet[4] = { 14, 15, 6, 7 };
    Nano *s = nano(u);
    int ch;

    for (ch = 0; ch < 4; ch++) {
        Filament *f = &s->f[slot_of(s, ch)];

        if (adc == inlet[ch]) {
            return unit_volts(u, f->present ? 1.0 : 2.6);
        }
        if (adc == 10 + ch) {
            return s->buffers ? unit_volts(u, 1.0 + 1.6 * f->slack / NANO_BUFFER) : 0;
        }
    }
    return 0;
}

/* ---- the filaments ---- */

/* `mm` of this filament pass the wheel (back: negative) */
static void passed(UnitFrame *u, int slot, double mm)
{
    Filament *f = &nano(u)->f[slot];

    if (!mm) {
        return;
    }
    if (f->tail < NANO_WHEEL) {                 /* (the end of one that ran out has not passed the wheel yet) */
        f->wheel += mm;
        wheel_update(u, slot);
    }
    if (f->tail >= 0) {
        f->tail = MAX(f->tail + mm, 0);
    }
    u->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/*
 * Which filament is in the head (-1: none) and whether the extruder's gears can have it: on a
 * nozzle changer the machine says (CfsLink in_head, gripped); with one tool head it is the one
 * that has come furthest past the place where the ways join.
 */
static int head_of(UnitFrame *u, bool *gripped)
{
    Nano *s = nano(u);
    int i, head = -1;

    if (!s->single) {
        *gripped = qatomic_read(&u->link->gripped);
        return qatomic_read(&u->link->in_head);
    }
    for (i = 0; i < 4; i++) {
        if (s->f[i].tip > s->path - NANO_MERGE + 1e-9 && (head < 0 || s->f[i].tip > s->f[head].tip)) {
            head = i;
        }
    }
    *gripped = head >= 0;
    return head;
}

/* the hot end of this filament is in the head and the extruder's gears have it */
static bool in_gears(UnitFrame *u, int slot)
{
    Nano *s = nano(u);
    bool gripped;

    return head_of(u, &gripped) == slot && gripped && s->f[slot].tip >= gears(s) - 0.01 && s->f[slot].tail < gears(s);
}

/* the feed gear turns by `mm` of filament with this channel's in it */
static void feed(UnitFrame *u, int slot, double mm)
{
    Nano *s = nano(u);
    Filament *f = &s->f[slot];
    double room = s->buffers ? NANO_BUFFER : 0, d;

    if (f->jam || f->clog || !(f->present || (f->tail >= 0 && f->tail < NANO_WHEEL)) || f->tip < 0) {
        return;                                 /* stuck, or nothing there: the gear turns, the wheel does not */
    }
    if (mm > 0) {
        /* forward: the front end runs on until something stops it - the hot end's gears -, then the buffer takes what comes */
        d = in_gears(u, slot) ? 0 : MIN(mm, MAX(gears(s) - f->tip, 0));
        if (s->single) {
            bool gripped;
            int head = head_of(u, &gripped);

            if (head >= 0 && head != slot) {
                d = MIN(d, MAX(s->path - NANO_MERGE - f->tip, 0));   /* another filament has the way beyond the joint */
            }
        }
        f->tip += d;
        passed(u, slot, d);
        mm -= d;
        d = MIN(mm, MAX(room - f->slack, 0));
        f->slack += d;
        passed(u, slot, d);
    } else {
        /* back: first what the buffer holds, then the filament itself, unless the extruder's gears hold it */
        d = MIN(-mm, f->slack);
        f->slack -= d;
        passed(u, slot, -d);
        mm += d;
        if (!(in_gears(u, slot) && f->tip > gears(s) + 0.01)) {
            d = MIN(-mm, MAX(f->tip, 0));
            f->tip -= d;
            passed(u, slot, -d);
        }
    }
}

/* the extruder turns by `mm` with this filament in its gears */
static void extrude(UnitFrame *u, int slot, double mm)
{
    Nano *s = nano(u);
    Filament *f = &s->f[slot];
    bool held = cam_channel(s) >= 0 && slot_of(s, cam_channel(s)) == slot;     /* the unit's gear has it too */
    double room = s->buffers ? NANO_BUFFER : 0, d;

    if (!(f->tip > gears(s) + 0.01 || mm > 0)) {
        return;                                 /* at the gears, and they turn back: not taken */
    }
    if (f->clog) {
        return;
    }
    if (mm > 0) {
        d = held || f->jam ? MIN(mm, f->slack) : 0;
        f->slack -= d;
        if (f->jam) {
            mm = d;                             /* no more comes than the buffer had: the gears slip */
        } else {
            passed(u, slot, mm - d);            /* the rest is pulled through the unit (through a gear that holds it, too: chosen) */
        }
        f->tip = MIN(f->tip + mm, gears(s) + NANO_NOZZLE);
    } else {
        d = held || f->jam ? MIN(-mm, MAX(room - f->slack, 0)) : 0;
        f->slack += d;
        if (f->jam) {
            mm = -d;
        } else {
            passed(u, slot, mm + d);
        }
        f->tip += mm;
        if (f->tip < gears(s) - 1) {
            f->tip = gears(s) - 1;              /* out of the gears: they turn on without it */
        }
    }
}

/* ---- the chip's pins ---- */

static void nano_pin_out(UnitFrame *u, int pin, int level, int was)
{
    Nano *s = nano(u);

    if (level != 1 || was == 1) {
        return;
    }
    /* a rising edge: a step, if that motor's driver is on */
    if (pin == PIN_CAM_STEP && u->level[PIN_CAM_EN] == 0) {
        s->cam += u->level[PIN_CAM_DIR] == 1 ? 1 : -1;
        s->cam_steps++;
        home_update(u);
    } else if (pin == PIN_FEED_STEP && u->level[PIN_FEED_EN] == 0) {
        int ch = cam_channel(s);

        s->feed_steps++;
        if (ch >= 0) {
            feed(u, slot_of(s, ch), (u->level[PIN_FEED_DIR] == 1 ? 1 : -1) / FEED_STEPS_MM);
        }
    }
}

/* what DMA0's channel 1 has sent to TIMER1: the lights' bits as pulse widths (150 counts a bit) */
static void nano_dma_frame(UnitFrame *u, int channel, const uint16_t *data, int n)
{
    Nano *s = nano(u);

    if (channel != 1) {
        return;
    }
    ws2812_decode(data, n, 75, s->lights, 4);
    s->light_frames++;
}

/* ---- time ---- */

static bool motors_on(UnitFrame *u)
{
    return u->level[PIN_CAM_EN] == 0 || u->level[PIN_FEED_EN] == 0;
}

static void nano_machine(UnitFrame *u, double e, bool cut, int head, bool gripped)
{
    Nano *s = nano(u);

    if (s->single) {
        head = head_of(u, &gripped);
    }
    if (cut) {
        /* the cutter cuts the filament of the hot end in the head: the rest stays in the hot end */
        if (gripped && head >= 0 && head < 4 && s->f[head].tip > gears(s) + NANO_CUTTER) {
            s->f[head].tip = gears(s) + NANO_CUTTER;
        }
    }
    if (e && head >= 0 && head < 4 && in_gears(u, head)) {
        extrude(u, head, e);
    }
}

static void nano_tick(UnitFrame *u, int64_t now)
{
    Nano *s = nano(u);
    int i;

    if (s->fresh) {
        /*
         * The program says nothing about filaments that are at its inlets when it starts: a
         * printer knows them from before.  At the very first start a person puts them in, 5 s
         * after the program has first said something on the line - else the printer would never
         * hear of them.
         */
        bool running = unit_running(u);

        /* ... has answered the printer (put in before the printer listens, it would hear "pre-loaded" without the "put in" before it) */
        unsigned sent = u->chip.us_sent + u->chip.can0.frames_out;     /* on RS-485 bytes, on CAN frames */

        if (!running) {
            s->sent_before = sent;              /* (what the boot loader said) */
        }
        s->running_since = !running || sent == s->sent_before ? 0 : s->running_since ? s->running_since : now;
        if (s->running_since && now - s->running_since > 5 * NANOSECONDS_PER_SECOND) {
            for (i = 0; i < 4; i++) {
                s->f[i].present = s->put_in[i];
            }
            s->fresh = false;
            u->stored[0] = 0;                   /* written down: it has run */
        }
    }
    u->store_held = s->fresh;
}

static int nano_loaded(UnitFrame *u)
{
    Nano *s = nano(u);
    int i, loaded = 0;

    for (i = 0; i < 4; i++) {
        loaded |= at_switch(s, &s->f[i]) << i;
    }
    return loaded;
}

static int nano_at_toolhead(UnitFrame *u)
{
    Nano *s = nano(u);
    int i;

    for (i = 0; s->single && i < 4; i++) {
        if (at_switch(s, &s->f[i])) {
            return 1 + i;
        }
    }
    return 0;
}

static bool nano_resting(UnitFrame *u)
{
    return !motors_on(u);
}

static void nano_save(UnitFrame *u, char *out, int max)
{
    Nano *s = nano(u);
    int i, k = 0;

    out[0] = 0;
    for (i = 0; i < 4; i++) {
        Filament *f = &s->f[i];

        if (f->tip >= 0 && k < max - 40) {
            k += f->tail >= 0 ? snprintf(out + k, max - k, "at %c %.0f %.0f\n", 'A' + i, f->tip, f->tail)
                              : snprintf(out + k, max - k, "at %c %.0f\n", 'A' + i, f->tip);
        }
    }
}

static void nano_reset(UnitFrame *u)
{
    /* the motors do not move by themselves: the cam keeps its angle, the filaments their places */
}

/* ---- the description ---- */

static void nano_init(UnitFrame *u)
{
    Nano *s = nano(u);
    int i;

    s->path = 700;
    s->reversed = true;
    s->fresh = true;
    s->buffers = true;
    for (i = 0; i < 4; i++) {
        s->f[i].tip = 0;
        s->f[i].tail = -1;
        s->f[i].slack = NANO_BUFFER / 2;
    }
}

static bool nano_describe(UnitFrame *u, const char *line, bool store)
{
    Nano *s = nano(u);
    char word[16], a[64], b[64];
    double v, w;
    int got;

    if (sscanf(line, "%15s", word) != 1) {
        return true;
    }
    if (store && strcmp(word, "at")) {
        return true;                            /* only where the filaments ended is taken from the store */
    }
    if (!strcmp(word, "unit") && sscanf(line, "%*s %*s %63s", b) == 1) {
        /* board 300 has a buffer a channel; 200 none, and 015 (the CAN builds) none either: no buffer channel table in its data [units-firmware-can.md 5] */
        s->buffers = strncmp(b, "cfs4_200", 8) != 0 && strncmp(b, "cfs4_015", 8) != 0;
        return true;
    }
    if (!strcmp(word, "heads") && sscanf(line, "%*s %lf", &v) == 1 && (v == 1 || v == 4)) {
        s->single = v == 1;
        return true;
    }
    if (!strcmp(word, "inlet") && sscanf(line, "%*s %15s %63s", a, b) == 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        if (strcmp(b, "spool") && strcmp(b, "none")) {
            return false;
        }
        s->f[a[0] - 'A'].present = !strcmp(b, "spool");
        return true;
    }
    if (!strcmp(word, "path") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 2400) {
        s->path = v;
        return true;
    }
    if (!strcmp(word, "order") && sscanf(line, "%*s %63s", a) == 1 && (!strcmp(a, "reversed") || !strcmp(a, "straight"))) {
        s->reversed = !strcmp(a, "reversed");
        return true;
    }
    if (!strcmp(word, "at") && (got = sscanf(line, "%*s %15s %lf %lf", a, &v, &w)) >= 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        Filament *f = &s->f[a[0] - 'A'];

        s->fresh = false;
        if (v >= 0 && v <= gears(s) + NANO_NOZZLE) {
            f->tip = v;
            f->tail = got == 3 && w >= 0 && w <= v ? w : -1;
            if (f->tail >= 0) {
                f->present = false;
            }
        }
        return true;
    }
    /* lines for the model only, or for other boards of the same file */
    return !strcmp(word, "boot") || !strcmp(word, "tag") || !strcmp(word, "tagused");
}

static void nano_start(UnitFrame *u)
{
    Nano *s = nano(u);
    int i;

    for (i = 0; i < 4 && !s->buffers; i++) {
        s->f[i].slack = 0;
    }
    for (i = 0; i < 4 && s->fresh; i++) {
        s->put_in[i] = s->f[i].present;
        s->f[i].present = false;
    }
    u->store_held = s->fresh;
    s->cam = CAM_START;
    s->home_level = -1;
    home_update(u);
    for (i = 0; i < 4; i++) {
        s->wheel_level[i] = -1;
        wheel_update(u, i);
    }
}

/* what a person does to the unit: the model's words */
static bool nano_control(UnitFrame *u, int slot, const char *what, Error **errp)
{
    Nano *s = nano(u);
    Filament *f;

    if (slot < 0 || slot > 3) {
        return false;
    }
    f = &s->f[slot];
    if (!strcmp(what, "out")) {
        f->tip = 0;                             /* pulled out of the unit by hand, all of it */
        f->tail = -1;
        f->present = f->jam = f->clog = false;
        f->slack = s->buffers ? NANO_BUFFER / 2 : 0;
    } else if (!strcmp(what, "in")) {
        if (!f->present) {
            f->tip = 0;
            f->tail = -1;
            f->jam = f->clog = false;
            f->present = true;
        }
    } else if (!strcmp(what, "empty")) {
        if (f->present) {
            f->present = false;                 /* the spool's end has passed the inlet; what is ahead of it stays */
            f->tail = f->tip > 0 ? 0 : -1;
        }
    } else if (!strcmp(what, "jam")) {
        f->jam = true;
    } else if (!strcmp(what, "clog")) {
        f->clog = true;
    } else if (!strcmp(what, "ok")) {
        f->jam = f->clog = false;
    } else {
        return false;
    }
    return true;
}

static void nano_status(UnitFrame *u, GString *o)
{
    Nano *s = nano(u);
    CfsLink *l = u->link;
    int64_t at = ((s->cam % CAM_TURN) + CAM_TURN) % CAM_TURN;
    int i, ch = cam_channel(s);

    g_string_append_printf(o, ", \"heads\": %d, \"cam\": %d, \"cam_degrees\": %.1f, "
                           "\"cam_home\": %s, \"in_head\": %d, \"gripped\": %s, \"loaded\": %d, \"path\": %g, "
                           "\"cam_motor\": %s, \"feed_motor\": %s, \"cam_steps\": %" PRIu64 ", \"feed_steps\": %" PRIu64 ", "
                           "\"light_frames\": %u, \"lights\": [",
                           s->single ? 1 : 4, ch < 0 ? -1 : slot_of(s, ch), at * 360.0 / CAM_TURN, s->home_level ? "false" : "true", qatomic_read(&l->in_head),
                           qatomic_read(&l->gripped) ? "true" : "false", qatomic_read(&l->loaded), s->path,
                           u->level[PIN_CAM_EN] == 0 ? "true" : "false", u->level[PIN_FEED_EN] == 0 ? "true" : "false",
                           s->cam_steps, s->feed_steps, s->light_frames);
    for (i = 0; i < 4; i++) {
        g_string_append_printf(o, "%s\"%06x\"", i ? ", " : "", s->lights[slot_of(s, i)]);
    }
    g_string_append(o, "], \"slots\": [");
    for (i = 0; i < 4; i++) {
        Filament *f = &s->f[i];

        g_string_append_printf(o, "%s{\"spool\": %s, \"tip\": %.1f, \"wheel\": %.1f, \"loaded\": %s, \"jam\": %s, \"clog\": %s, \"tail\": %.1f, "
                               "\"buffer_mm\": %.1f}", i ? ", " : "", f->present ? "true" : "false", f->tip < 0 ? 0.0 : f->tip, f->wheel,
                               at_switch(s, f) ? "true" : "false", f->jam ? "true" : "false", f->clog ? "true" : "false", f->tail, f->slack);
    }
    g_string_append(o, "]");
}

const UnitBoard unit_board_nano = {
    .name = "nano",
    .title = "feed unit",
    .flash_size = 256 * KiB,
    .program = 0x4000,
    .loader_max = 0x3800,               /* (0x08003800: a page a sibling of the nano's program, the CFS Pro's, writes to) */
    .data_pages = 5 * 0x800,
    .link = UNIT_LINK_USART1,
    .state_size = sizeof(Nano),
    .control_prefix = "nano",
    .init = nano_init,
    .describe = nano_describe,
    .start = nano_start,
    .reset = nano_reset,
    .pin_out = nano_pin_out,
    .adc_read = nano_adc_read,
    .dma_frame = nano_dma_frame,
    .tick = nano_tick,
    .machine = nano_machine,
    .control = nano_control,
    .resting = nano_resting,
    .save = nano_save,
    .status = nano_status,
    .loaded = nano_loaded,
    .at_toolhead = nano_at_toolhead,
};

/* the same unit's CAN builds (cfs4_015: the SPARKX i7 / i8, V3 Neo): the program's link to the printer is CAN0 */
const UnitBoard unit_board_nano_can = {
    .name = "nano-can",
    .title = "feed unit",
    .flash_size = 256 * KiB,
    .program = 0x4000,
    .loader_max = 0x3800,
    .data_pages = 5 * 0x800,
    .link = UNIT_LINK_CAN0,
    .state_size = sizeof(Nano),
    .control_prefix = "nano",
    .init = nano_init,
    .describe = nano_describe,
    .start = nano_start,
    .reset = nano_reset,
    .pin_out = nano_pin_out,
    .adc_read = nano_adc_read,
    .dma_frame = nano_dma_frame,
    .tick = nano_tick,
    .machine = nano_machine,
    .control = nano_control,
    .resting = nano_resting,
    .save = nano_save,
    .status = nano_status,
    .loaded = nano_loaded,
    .at_toolhead = nano_at_toolhead,
};
