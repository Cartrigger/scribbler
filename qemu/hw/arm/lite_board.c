/*
 * The board of Creality's CFS lite (cfs2: the SPARKX i7's four-slot box, on its CAN bus) on its
 * chip's pins, for the unit frame (unit_frame.c, board=lite): four brushed feed motors with
 * current sense, an odometer and an inlet switch a slot, a buffer a slot read as one voltage,
 * red and white lights, a humidity sensor and an EEPROM on bit-banged I2C.
 *
 * desc: the box, in the lines the model (creality_cfs.c) has where they mean the same:
 *   unit NUMBER VERSION      the chip's number and the 25 characters the loader says (cfs2_030_G31-...)
 *   slot LETTER spool|none   what is at slot A..D's inlet
 *   path MM                  from the box to the tool head's filament switch (the four ways join
 *                            LITE_MERGE mm before it: one filament at a time beyond)
 *   climate RH CELSIUS       what the humidity sensor reads
 *   at LETTER MM [TAIL]      where a slot's filament ends (as `store` keeps it)
 * control: cfs1a=out, =in, =empty, =jam, =ok (the frame: cfs1=off, =on).
 *
 * The pins, from the program (cfs2_000_054; units-firmware-can.md 1.2 for its tables) and SEEN in
 * the emulator with its own shell (2026-12-01: "motor N DIR SPEED" with the timers read, "fila_state"
 * with pins driven, "buffer N" with voltages given, "odom get N" with edges made):
 *   motors        M0 TIMER3 CH0 / CH1 (PD12 / PD13), M1 TIMER3 CH2 / CH3 (PD14 / PD15),
 *                 M2 TIMER2 CH2 / CH3 (PC8 / PC9), M3 TIMER2 CH0 / CH1 (PC6 / PC7): one channel
 *                 enabled, its duty the speed ("motor N 1": the second channel)
 *   current sense ADC1 inputs 14, 15, 9, 8 for M0..M3
 *   inlets        PA10, PA9, PA8, PE15 for slots A..D: low = filament
 *   buffers       ADC1 inputs 0, 1, 3, 2: the program's ranges below 1.2 V "error" (tangled), to
 *                 1.5 V "empty", to 1.82 V "middle", above "full"
 *   odometers     PA4, PA5, PC1, PA6: an edge every 2.33 mm (the program's factor), either way
 *   lights        red PE8, PE7, PE10, PE9; white PE14, PE13, PE12, PE11
 *   I2C           two buses, SCL / SDA PD10 / PD11 and PE5 / PE6 (the program clears both with nine
 *                 clocks at its start); on each here the AHT30 (0x38) and a 2 KiB EEPROM (0x50)
 *   tag readers   on PB6 / PB7 and others (FM15L013 / FM176xx): not modelled - no tag is ever read
 * Chosen (the program does not fix them): a motor moves 60 mm/s of filament at full duty; its
 * sense voltage is 0.3 V turning freely and 2.2 V against a stop, at full duty; a buffer takes 30 mm
 * and reads 1.30 V empty to 2.20 V full; the way to the head as the one-head nano's.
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

#define LITE_BUFFER     30.0            /* mm of a slot's buffer (chosen) */
#define LITE_GEARS      25.0            /* as creality_cfs.c: from the head's switch to the extruder's gears */
#define LITE_CUTTER     5.0
#define LITE_NOZZLE     60.0
#define LITE_MERGE      150.0           /* as creality_cfs.c's joint of several tubes (chosen) */
#define LITE_WHEEL      30.0            /* from the inlet to the motor and its odometer */
#define LITE_MM_EDGE    2.33
#define LITE_EEPROM     2048

static const int lite_inlet[4] = { GD32_PIN('A', 10), GD32_PIN('A', 9), GD32_PIN('A', 8), GD32_PIN('E', 15) };
static const int lite_wheel_pin[4] = { GD32_PIN('A', 4), GD32_PIN('A', 5), GD32_PIN('C', 1), GD32_PIN('A', 6) };
static const int lite_red[4] = { GD32_PIN('E', 8), GD32_PIN('E', 7), GD32_PIN('E', 10), GD32_PIN('E', 9) };
static const int lite_white[4] = { GD32_PIN('E', 14), GD32_PIN('E', 13), GD32_PIN('E', 12), GD32_PIN('E', 11) };
static const int lite_buffer_adc[4] = { 0, 1, 3, 2 };
static const int lite_sense_adc[4] = { 14, 15, 9, 8 };
/* the PWM channel pairs: timer (1 = TIMER1, index into GD32State.tim + 1), channels */
static const int lite_pwm[4][3] = { { 3, 0, 1 }, { 3, 2, 3 }, { 2, 2, 3 }, { 2, 0, 1 } };

typedef struct LiteSlot {
    bool present, jam;
    double tip, tail, slack, wheel;
    int wheel_level;
    UnitDcMotor motor;
} LiteSlot;

typedef struct Lite {
    LiteSlot s[4];
    double path;
    UnitI2c i2c[2];
    UnitAht aht[2];
    UnitEeprom ee[2];
    uint8_t eeprom[LITE_EEPROM];
    double rh, celsius;
    int64_t last;
    bool fresh;
    bool put_in[4];
    int64_t running_since;
    unsigned sent_before;
} Lite;

static Lite *lite(UnitFrame *u)
{
    return u->b;
}

static double gears(Lite *l)
{
    return l->path + LITE_GEARS;
}

static bool at_switch(Lite *l, const LiteSlot *s)
{
    return s->tip >= l->path - 1e-9 && s->tail < l->path;
}

/* the filament in the head: the one furthest past the joint (-1: none) */
static int lite_head(Lite *l)
{
    int i, head = -1;

    for (i = 0; i < 4; i++) {
        if (l->s[i].tip > l->path - LITE_MERGE + 1e-9 && (head < 0 || l->s[i].tip > l->s[head].tip)) {
            head = i;
        }
    }
    return head;
}

static double duty(UnitFrame *u, int timer, int ch)
{
    GD32Timer *t = &u->chip.tim[timer - 1];
    double car = (t->reg[0x2c / 4] & 0xffff) + 1;

    if (!(t->reg[0] & 1) || !(t->reg[0x20 / 4] >> (4 * ch) & 1)) {
        return 0;
    }
    return MIN((t->reg[0x34 / 4 + ch] & 0xffff) / car, 1.0);
}

static void wheel_update(UnitFrame *u, int i)
{
    LiteSlot *s = &lite(u)->s[i];
    int level = (int64_t)floor(s->wheel / LITE_MM_EDGE) & 1;

    if (level != s->wheel_level) {
        s->wheel_level = level;
        unit_set_pin(u, lite_wheel_pin[i], level);
    }
}

static void passed(UnitFrame *u, int i, double mm)
{
    LiteSlot *s = &lite(u)->s[i];

    if (!mm) {
        return;
    }
    if (s->tail < LITE_WHEEL) {
        s->wheel += mm;
        wheel_update(u, i);
    }
    if (s->tail >= 0) {
        s->tail = MAX(s->tail + mm, 0);
    }
    u->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* the motor pushes (+) or pulls (-) `mm`; how much moved (a stop: less) */
static double feed(UnitFrame *u, int i, double mm)
{
    Lite *l = lite(u);
    LiteSlot *s = &l->s[i];
    int head = lite_head(l);
    double d, moved = 0;
    bool held = head == i && s->tip >= gears(l) - 0.01;            /* the extruder's gears have it */

    if (s->jam || !(s->present || (s->tail >= 0 && s->tail < LITE_WHEEL)) || s->tip < 0) {
        return 0;
    }
    if (mm > 0) {
        double stop = head >= 0 && head != i ? l->path - LITE_MERGE : gears(l);

        d = held ? 0 : MIN(mm, MAX(stop - s->tip, 0));
        s->tip += d;
        passed(u, i, d);
        moved += d;
        d = MIN(mm - d, MAX(LITE_BUFFER - s->slack, 0));
        s->slack += d;
        passed(u, i, d);
        moved += d;
    } else {
        d = MIN(-mm, s->slack);
        s->slack -= d;
        passed(u, i, -d);
        moved -= d;
        mm += d;
        if (!(held && s->tip > gears(l) + 0.01)) {
            d = MIN(-mm, MAX(s->tip, 0));
            s->tip -= d;
            passed(u, i, -d);
            moved -= d;
        }
    }
    return moved;
}

/* the extruder turns by `mm` with this filament in its gears: the buffer gives, then it is dragged through */
static void extrude(UnitFrame *u, int i, double mm)
{
    Lite *l = lite(u);
    LiteSlot *s = &l->s[i];
    double d;

    if (mm > 0) {
        d = MIN(mm, s->slack);
        s->slack -= d;
        if (s->jam) {
            mm = d;
        } else {
            passed(u, i, mm - d);
        }
        s->tip = MIN(s->tip + mm, gears(l) + LITE_NOZZLE);
    } else if (s->tip > gears(l) + 0.01) {
        d = MIN(-mm, LITE_BUFFER - s->slack);
        s->slack += d;
        passed(u, i, mm + d);
        s->tip = MAX(s->tip + mm, gears(l) - 1);
    }
}

/* ---- the chip's side ---- */

static unsigned lite_adc(UnitFrame *u, int ch)
{
    Lite *l = lite(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (ch == 32 + lite_buffer_adc[i]) {
            return unit_volts(u, 1.30 + 0.90 * l->s[i].slack / LITE_BUFFER);
        }
        if (ch == 32 + lite_sense_adc[i]) {
            return unit_volts(u, l->s[i].motor.sense);
        }
    }
    return 0;
}

static void lite_bus_pins(UnitFrame *u, int bus)
{
    Lite *l = lite(u);
    int scl = bus ? GD32_PIN('E', 5) : GD32_PIN('D', 10), sda = bus ? GD32_PIN('E', 6) : GD32_PIN('D', 11);
    int out = unit_i2c_pins(&l->i2c[bus], u->level[scl] != 0, u->level[sda] != 0);

    unit_set_pin(u, sda, out ? -1 : 0);
}

static void lite_pin_out(UnitFrame *u, int pin, int level, int was)
{
    if (pin == GD32_PIN('D', 10) || pin == GD32_PIN('D', 11)) {
        lite_bus_pins(u, 0);
    } else if (pin == GD32_PIN('E', 5) || pin == GD32_PIN('E', 6)) {
        lite_bus_pins(u, 1);
    }
}

static void lite_tick(UnitFrame *u, int64_t now)
{
    Lite *l = lite(u);
    double dt = l->last ? (now - l->last) / 1e9 : 0;
    int i;

    l->last = now;
    for (i = 0; i < 4 && dt > 0 && dt < 0.1; i++) {
        LiteSlot *s = &l->s[i];
        double a = duty(u, lite_pwm[i][0], lite_pwm[i][1]), b = duty(u, lite_pwm[i][0], lite_pwm[i][2]);
        double want = s->motor.speed * dt, got;
        bool blocked;

        /* a motor that pushes a filament with nowhere to go (or nothing to move) stands */
        got = want ? feed(u, i, want) : 0;
        blocked = (a > 0 || b > 0) && fabs(got) < fabs(want) * 0.5 && fabs(want) > 1e-6;
        unit_dc_motor_step(&s->motor, a, b, blocked, dt);
    }
    if (l->fresh) {
        /* as the nano's: a box that never ran gets its filaments once its program has answered for 5 s */
        bool running = unit_running(u);
        unsigned sent = u->chip.us_sent + u->chip.can0.frames_out;

        if (!running) {
            l->sent_before = sent;
        }
        l->running_since = !running || sent == l->sent_before ? 0 : l->running_since ? l->running_since : now;
        if (l->running_since && now - l->running_since > 5 * NANOSECONDS_PER_SECOND) {
            for (i = 0; i < 4; i++) {
                l->s[i].present = l->put_in[i];
            }
            l->fresh = false;
            u->stored[0] = 0;
        }
    }
    for (i = 0; i < 4; i++) {
        unit_set_pin(u, lite_inlet[i], l->s[i].present ? 0 : 1);
    }
    u->store_held = l->fresh;
}

static void lite_machine(UnitFrame *u, double e, bool cut, int in_head, bool gripped)
{
    Lite *l = lite(u);
    int head = lite_head(l);

    if (head < 0) {
        return;
    }
    if (cut && l->s[head].tip > gears(l) + LITE_CUTTER) {
        l->s[head].tip = gears(l) + LITE_CUTTER;
    }
    if (e && l->s[head].tip >= gears(l) - 0.01 && l->s[head].tail < gears(l)) {
        extrude(u, head, e);
    }
}

static int lite_at_toolhead(UnitFrame *u)
{
    Lite *l = lite(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (at_switch(l, &l->s[i])) {
            return 1 + i;                       /* box 1, slot i */
        }
    }
    return 0;
}

static bool lite_resting(UnitFrame *u)
{
    Lite *l = lite(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (fabs(l->s[i].motor.speed) > 0.01) {
            return false;
        }
    }
    return true;
}

static void lite_save(UnitFrame *u, char *out, int max)
{
    Lite *l = lite(u);
    int i, k = 0;

    out[0] = 0;
    for (i = 0; i < 4 && k < max - 40; i++) {
        LiteSlot *s = &l->s[i];

        k += s->tail >= 0 ? snprintf(out + k, max - k, "at %c %.0f %.0f\n", 'A' + i, s->tip, s->tail)
                          : snprintf(out + k, max - k, "at %c %.0f\n", 'A' + i, s->tip);
    }
}

/* ---- the description ---- */

static void lite_init(UnitFrame *u)
{
    Lite *l = lite(u);
    int i;

    l->path = 700;
    l->rh = 35;
    l->celsius = 25;
    l->fresh = true;
    memset(l->eeprom, 0xff, sizeof(l->eeprom));
    for (i = 0; i < 4; i++) {
        l->s[i].tail = -1;
        l->s[i].slack = LITE_BUFFER / 2;
        l->s[i].wheel_level = -1;
        l->s[i].motor = (UnitDcMotor) { .full_speed = 60, .tau = 0.03, .free_v = 0.3, .stall_v = 2.2 };
    }
}

static bool lite_describe(UnitFrame *u, const char *line, bool store)
{
    Lite *l = lite(u);
    char word[16], a[64], b[64];
    double v, w;
    int got;

    if (sscanf(line, "%15s", word) != 1) {
        return true;
    }
    if (store && strcmp(word, "at")) {
        return true;
    }
    if (!strcmp(word, "unit")) {
        return true;
    }
    if (!strcmp(word, "slot") && sscanf(line, "%*s %15s %63s", a, b) == 2 && (a[0] & ~0x20) >= 'A' && (a[0] & ~0x20) <= 'D' && !a[1]) {
        if (strcmp(b, "spool") && strcmp(b, "none")) {
            return false;
        }
        l->s[(a[0] & ~0x20) - 'A'].present = !strcmp(b, "spool");
        return true;
    }
    if (!strcmp(word, "path") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 3000) {
        l->path = v;
        return true;
    }
    if (!strcmp(word, "climate") && sscanf(line, "%*s %lf %lf", &v, &w) == 2) {
        l->rh = v;
        l->celsius = w;
        return true;
    }
    if (!strcmp(word, "at") && (got = sscanf(line, "%*s %15s %lf %lf", a, &v, &w)) >= 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        LiteSlot *s = &l->s[a[0] - 'A'];

        l->fresh = false;
        if (v >= 0 && v <= gears(l) + LITE_NOZZLE) {
            s->tip = v;
            s->tail = got == 3 && w >= 0 && w <= v ? w : -1;
        }
        return true;
    }
    return false;
}

static void lite_start(UnitFrame *u)
{
    Lite *l = lite(u);
    int i, bus;

    for (i = 0; i < 4; i++) {
        l->put_in[i] = l->fresh ? l->s[i].present : false;
        if (l->fresh) {
            l->s[i].present = false;
        } else if (l->s[i].tail < 0) {
            l->s[i].present = l->s[i].present || l->s[i].tip > 0;
        }
        wheel_update(u, i);
        unit_set_pin(u, lite_inlet[i], l->s[i].present ? 0 : 1);
    }
    for (bus = 0; bus < 2; bus++) {
        unit_aht_init(&l->aht[bus], l->rh, l->celsius);
        unit_eeprom_init(&l->ee[bus], 0x50, l->eeprom, sizeof(l->eeprom));
        memset(&l->i2c[bus], 0, sizeof(l->i2c[bus]));
        unit_i2c_add(&l->i2c[bus], &l->aht[bus].dev);
        unit_i2c_add(&l->i2c[bus], &l->ee[bus].dev);
        gd32_set_idle(&u->chip, bus ? GD32_PIN('E', 6) : GD32_PIN('D', 11), 1);    /* the buses' pull-ups */
        gd32_set_idle(&u->chip, bus ? GD32_PIN('E', 5) : GD32_PIN('D', 10), 1);
    }
    u->store_held = l->fresh;
}

static void lite_reset(UnitFrame *u)
{
    Lite *l = lite(u);
    int i;

    for (i = 0; i < 4; i++) {
        l->s[i].motor.speed = l->s[i].motor.sense = 0;
    }
}

static bool lite_control(UnitFrame *u, int slot, const char *what, Error **errp)
{
    Lite *l = lite(u);
    LiteSlot *s;

    if (slot < 0 || slot > 3) {
        return false;
    }
    s = &l->s[slot];
    if (!strcmp(what, "out")) {
        s->tip = 0;
        s->tail = -1;
        s->present = s->jam = false;
        s->slack = LITE_BUFFER / 2;
    } else if (!strcmp(what, "in")) {
        if (!s->present) {
            s->tip = 0;
            s->tail = -1;
            s->jam = false;
            s->present = true;
        }
    } else if (!strcmp(what, "empty")) {
        if (s->present) {
            s->present = false;
            s->tail = s->tip > 0 ? 0 : -1;
        }
    } else if (!strcmp(what, "jam")) {
        s->jam = true;
    } else if (!strcmp(what, "ok")) {
        s->jam = false;
    } else {
        return false;
    }
    return true;
}

static void lite_status(UnitFrame *u, GString *o)
{
    Lite *l = lite(u);
    int i;

    g_string_append_printf(o, ", \"path\": %g, \"head\": %d, \"at_toolhead\": %d, \"humidity\": %.0f, \"temperature\": %.1f, \"slots\": [",
                           l->path, lite_head(l), lite_at_toolhead(u), l->rh, l->celsius);
    for (i = 0; i < 4; i++) {
        LiteSlot *s = &l->s[i];

        g_string_append_printf(o, "%s{\"spool\": %s, \"tip\": %.1f, \"tail\": %.1f, \"wheel\": %.1f, \"buffer_mm\": %.1f, \"jam\": %s, "
                               "\"motor_mm_s\": %.1f, \"sense_v\": %.2f, \"red\": %d, \"white\": %d}", i ? ", " : "",
                               s->present ? "true" : "false", s->tip, s->tail, s->wheel, s->slack, s->jam ? "true" : "false",
                               s->motor.speed, s->motor.sense, u->level[lite_red[i]], u->level[lite_white[i]]);
    }
    g_string_append_printf(o, "], \"i2c\": [%u, %u]", l->i2c[0].starts, l->i2c[1].starts);
}

const UnitBoard unit_board_lite = {
    .name = "lite",
    .title = "filament box",
    .flash_size = 512 * KiB,
    .program = 0x3000,
    .loader_max = 0x3000,
    .data_pages = 0,
    .link = UNIT_LINK_CAN0,
    .state_size = sizeof(Lite),
    .control_prefix = "cfs1",
    .init = lite_init,
    .describe = lite_describe,
    .start = lite_start,
    .reset = lite_reset,
    .pin_out = lite_pin_out,
    .adc_read = lite_adc,
    .tick = lite_tick,
    .machine = lite_machine,
    .control = lite_control,
    .resting = lite_resting,
    .save = lite_save,
    .status = lite_status,
    .at_toolhead = lite_at_toolhead,
};
