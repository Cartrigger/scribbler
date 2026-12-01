/*
 * The board of Creality's CFS mini ("smart filament rack", cfs3: two slots on the SPARKX i7's CAN
 * bus) on its chip's pins, for the unit frame (unit_frame.c, board=mini).  There is no model of
 * the mini: this board and the unit's own program are the only emulation of it.
 *
 * desc:
 *   unit NUMBER VERSION      the chip's number and the 25 characters the loader says (cfs3_013_G31-...)
 *   slot LETTER spool|none   what is at slot A or B
 *   path MM                  from the mini to the tool head's filament switch
 *   at LETTER MM             where a slot's filament ends (as `store` keeps it)
 * control: mini_a=out, =in, =empty, =jam, =ok (the frame: mini=off, =on); the launcher says cfsNa=...
 *
 * The pins, found in the emulator from the program (cfs3_000_062) and its shell, 2026-12-01 - SEEN:
 *   sensors       insert PB9 (A), PB4 (B); feed-in PB8 (A), PB3 (B): low = filament (the chip pulls
 *                 them up; driven low one by one, command 08 00 / 08 01 answered the bits)
 *   motors        A: TIMER2 CH2 / CH3, B: TIMER3 CH0 / CH1, both channels always on; at rest both at
 *                 full duty (the bridge braked), running one stays full and the other's duty falls by
 *                 the speed ("at8236_test ID SPEED DIR" with the timers read); current sense ADC1 0, 1
 *   buffer        one, ADC1 input 7: "adc_ts 7" says state 0 above 1.76 V, 1 from about 1.0 V, 2 below
 *                 (0.5 V) - read here as empty, middle, full
 *   lights        TIMER1 CH2 / CH3 (pwm5, pwm6) and PE1, PE2
 *   EEPROM        bit-banged I2C on PC11 (SCL) / PC12 (SDA): the bus cleared with nine clocks at start
 *   tag readers   FM175xx kind ("rfid[0] softReset failed"): not modelled - no tag is ever read
 * Chosen: the feed-in sensor sees a filament from FEEDIN mm on; a hand puts one in to 20 mm; full
 * duty is 50 mm/s; sense 0.3 V free and 2.2 V against a stop; the two ways join at the mini's
 * outlet, where the buffer is (MINI_BUFFER mm, 2.0 V empty to 0.6 V full); the way to the head as
 * the lite's.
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

#define MINI_BUFFER     30.0
#define MINI_GEARS      25.0
#define MINI_CUTTER     5.0
#define MINI_NOZZLE     60.0
#define MINI_JOINT      80.0            /* mm from the inlets to where the two ways join (chosen) */
#define FEEDIN          35.0            /* the feed-in sensor (chosen; SEEN: the program pre-feeds a filament put in until this sensor sees it, then backs it off ~15 mm) */
#define HAND            20.0            /* how far a hand pushes a filament in (chosen) */
#define MINI_EEPROM     2048

static const int mini_insert[2] = { GD32_PIN('B', 9), GD32_PIN('B', 4) };
static const int mini_feedin[2] = { GD32_PIN('B', 8), GD32_PIN('B', 3) };
static const int mini_pwm[2][3] = { { 2, 2, 3 }, { 3, 0, 1 } };
static const int mini_sense_adc[2] = { 0, 1 };

typedef struct MiniSlot {
    bool present, jam;
    double tip, tail;
    UnitDcMotor motor;
} MiniSlot;

typedef struct Mini {
    MiniSlot s[2];
    double path, slack;
    UnitI2c i2c;
    UnitEeprom ee;
    uint8_t eeprom[MINI_EEPROM];
    int64_t last;
    bool fresh;
    bool put_in[2];
    int64_t running_since;
    unsigned sent_before;
} Mini;

static Mini *mini(UnitFrame *u)
{
    return u->b;
}

static double gears(Mini *m)
{
    return m->path + MINI_GEARS;
}

static bool at_switch(Mini *m, const MiniSlot *s)
{
    return s->tip >= m->path - 1e-9 && s->tail < m->path;
}

/* the filament beyond the joint (-1: none): the buffer and the way to the head are its */
static int mini_out(Mini *m)
{
    int i, out = -1;

    for (i = 0; i < 2; i++) {
        if (m->s[i].tip > MINI_JOINT + 1e-9 && (out < 0 || m->s[i].tip > m->s[out].tip)) {
            out = i;
        }
    }
    return out;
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

static void moved(UnitFrame *u, int i, double mm)
{
    MiniSlot *s = &mini(u)->s[i];

    if (s->tail >= 0) {
        s->tail = MAX(s->tail + mm, 0);
    }
    u->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* the slot's motor moves `mm` of filament (back: negative); what moved */
static double feed(UnitFrame *u, int i, double mm)
{
    Mini *m = mini(u);
    MiniSlot *s = &m->s[i];
    int out = mini_out(m);
    bool held = out == i && s->tip >= gears(m) - 0.01;
    double d, done = 0;

    if (s->jam || !(s->present || s->tail >= 0) || s->tip <= 0) {
        return 0;                               /* nothing in the motor's grip (a hand puts it in to the feed-in place) */
    }
    if (mm > 0) {
        double stop = out >= 0 && out != i ? MINI_JOINT : gears(m);

        d = held ? 0 : MIN(mm, MAX(stop - s->tip, 0));
        s->tip += d;
        done += d;
        if (out == i || (out < 0 && s->tip > MINI_JOINT)) {
            d = MIN(mm - d, MAX(MINI_BUFFER - m->slack, 0));
            m->slack += d;
            done += d;
        }
    } else {
        if (out == i) {
            d = MIN(-mm, m->slack);
            m->slack -= d;
            done -= d;
            mm += d;
        }
        if (!(held && s->tip > gears(m) + 0.01)) {
            d = MIN(-mm, MAX(s->tip - 1, 0));   /* back out to just behind the inlet's sensor, not out of the mini */
            s->tip -= d;
            done -= d;
        }
    }
    moved(u, i, done);
    return done;
}

static void extrude(UnitFrame *u, int i, double mm)
{
    Mini *m = mini(u);
    MiniSlot *s = &m->s[i];
    double d;

    if (mm > 0) {
        d = MIN(mm, m->slack);
        m->slack -= d;
        if (s->jam) {
            mm = d;
        }
        s->tip = MIN(s->tip + mm, gears(m) + MINI_NOZZLE);
        moved(u, i, mm);
    } else if (s->tip > gears(m) + 0.01) {
        d = MIN(-mm, MINI_BUFFER - m->slack);
        m->slack += d;
        s->tip = MAX(s->tip + mm, gears(m) - 1);
        moved(u, i, mm);
    }
}

/* ---- the chip's side ---- */

static unsigned mini_adc(UnitFrame *u, int ch)
{
    Mini *m = mini(u);
    int i;

    if (ch == 32 + 7) {
        return unit_volts(u, 2.0 - 1.4 * m->slack / MINI_BUFFER);
    }
    for (i = 0; i < 2; i++) {
        if (ch == 32 + mini_sense_adc[i]) {
            return unit_volts(u, m->s[i].motor.sense);
        }
    }
    return 0;
}

static void mini_pin_out(UnitFrame *u, int pin, int level, int was)
{
    Mini *m = mini(u);

    if (pin == GD32_PIN('C', 11) || pin == GD32_PIN('C', 12)) {
        int out = unit_i2c_pins(&m->i2c, u->level[GD32_PIN('C', 11)] != 0, u->level[GD32_PIN('C', 12)] != 0);

        unit_set_pin(u, GD32_PIN('C', 12), out ? -1 : 0);
    }
}

static void sensors(UnitFrame *u)
{
    Mini *m = mini(u);
    int i;

    for (i = 0; i < 2; i++) {
        MiniSlot *s = &m->s[i];

        unit_set_pin(u, mini_insert[i], s->present ? 0 : -1);
        unit_set_pin(u, mini_feedin[i], (s->present || s->tail >= 0) && s->tip >= FEEDIN && s->tail < FEEDIN ? 0 : -1);
    }
}

static void mini_tick(UnitFrame *u, int64_t now)
{
    Mini *m = mini(u);
    double dt = m->last ? (now - m->last) / 1e9 : 0;
    int i;

    m->last = now;
    for (i = 0; i < 2 && dt > 0 && dt < 0.1; i++) {
        MiniSlot *s = &m->s[i];
        double a = duty(u, mini_pwm[i][0], mini_pwm[i][1]), b = duty(u, mini_pwm[i][0], mini_pwm[i][2]);
        double fwd = MAX(a - b, 0), back = MAX(b - a, 0);
        double want = s->motor.speed * dt, got = want ? feed(u, i, want) : 0;
        bool blocked = (fwd > 0 || back > 0) && fabs(got) < fabs(want) * 0.5 && fabs(want) > 1e-6;

        unit_dc_motor_step(&s->motor, fwd, back, blocked, dt);
    }
    if (m->fresh) {
        bool running = unit_running(u);
        unsigned sent = u->chip.us_sent + u->chip.can0.frames_out;

        if (!running) {
            m->sent_before = sent;
        }
        m->running_since = !running || sent == m->sent_before ? 0 : m->running_since ? m->running_since : now;
        if (m->running_since && now - m->running_since > 5 * NANOSECONDS_PER_SECOND) {
            for (i = 0; i < 2; i++) {
                m->s[i].present = m->put_in[i];
                m->s[i].tip = m->put_in[i] ? HAND : 0;
            }
            m->fresh = false;
            u->stored[0] = 0;
        }
    }
    sensors(u);
    u->store_held = m->fresh;
}

static void mini_machine(UnitFrame *u, double e, bool cut, int in_head, bool gripped)
{
    Mini *m = mini(u);
    int out = mini_out(m);

    if (out < 0) {
        return;
    }
    if (cut && m->s[out].tip > gears(m) + MINI_CUTTER) {
        m->s[out].tip = gears(m) + MINI_CUTTER;
    }
    if (e && m->s[out].tip >= gears(m) - 0.01 && m->s[out].tail < gears(m)) {
        extrude(u, out, e);
    }
}

static int mini_at_toolhead(UnitFrame *u)
{
    Mini *m = mini(u);
    int i;

    for (i = 0; i < 2; i++) {
        if (at_switch(m, &m->s[i])) {
            return 1 + i;
        }
    }
    return 0;
}

static bool mini_resting(UnitFrame *u)
{
    Mini *m = mini(u);

    return fabs(m->s[0].motor.speed) < 0.01 && fabs(m->s[1].motor.speed) < 0.01;
}

static void mini_save(UnitFrame *u, char *out, int max)
{
    Mini *m = mini(u);
    int i, k = 0;

    out[0] = 0;
    for (i = 0; i < 2; i++) {
        k += snprintf(out + k, max - k, "at %c %.0f\n", 'A' + i, m->s[i].tip);
    }
}

static void mini_init(UnitFrame *u)
{
    Mini *m = mini(u);
    int i;

    m->path = 700;
    m->fresh = true;
    m->slack = MINI_BUFFER / 2;
    memset(m->eeprom, 0xff, sizeof(m->eeprom));
    for (i = 0; i < 2; i++) {
        m->s[i].tail = -1;
        m->s[i].motor = (UnitDcMotor) { .full_speed = 50, .tau = 0.03, .free_v = 0.3, .stall_v = 2.2 };
    }
}

static bool mini_describe(UnitFrame *u, const char *line, bool store)
{
    Mini *m = mini(u);
    char word[16], a[64], b[64];
    double v;

    if (sscanf(line, "%15s", word) != 1) {
        return true;
    }
    if (store && strcmp(word, "at")) {
        return true;
    }
    if (!strcmp(word, "unit") || !strcmp(word, "climate")) {
        return true;
    }
    if (!strcmp(word, "slot") && sscanf(line, "%*s %15s %63s", a, b) == 2 && (a[0] & ~0x20) >= 'A' && (a[0] & ~0x20) <= 'B' && !a[1]) {
        if (strcmp(b, "spool") && strcmp(b, "none")) {
            return false;
        }
        m->s[(a[0] & ~0x20) - 'A'].present = !strcmp(b, "spool");
        return true;
    }
    if (!strcmp(word, "path") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 3000) {
        m->path = v;
        return true;
    }
    if (!strcmp(word, "at") && sscanf(line, "%*s %15s %lf", a, &v) == 2 && a[0] >= 'A' && a[0] <= 'B' && !a[1]) {
        m->fresh = false;
        if (v >= 0 && v <= gears(m) + MINI_NOZZLE) {
            m->s[a[0] - 'A'].tip = v;
            m->s[a[0] - 'A'].present = v > 0;
        }
        return true;
    }
    return false;
}

static void mini_start(UnitFrame *u)
{
    Mini *m = mini(u);
    int i;

    for (i = 0; i < 2; i++) {
        m->put_in[i] = m->fresh && m->s[i].present;
        if (m->fresh) {
            m->s[i].present = false;
        }
    }
    unit_eeprom_init(&m->ee, 0x50, m->eeprom, sizeof(m->eeprom));
    memset(&m->i2c, 0, sizeof(m->i2c));
    unit_i2c_add(&m->i2c, &m->ee.dev);
    gd32_set_idle(&u->chip, GD32_PIN('C', 11), 1);
    gd32_set_idle(&u->chip, GD32_PIN('C', 12), 1);
    sensors(u);
    u->store_held = m->fresh;
}

static void mini_reset(UnitFrame *u)
{
    Mini *m = mini(u);

    m->s[0].motor.speed = m->s[0].motor.sense = m->s[1].motor.speed = m->s[1].motor.sense = 0;
}

static bool mini_control(UnitFrame *u, int slot, const char *what, Error **errp)
{
    Mini *m = mini(u);
    MiniSlot *s;

    if (slot < 0 || slot > 1) {
        return false;
    }
    s = &m->s[slot];
    if (!strcmp(what, "out")) {
        s->tip = 0;
        s->tail = -1;
        s->present = s->jam = false;
    } else if (!strcmp(what, "in")) {
        if (!s->present) {
            s->tip = HAND;
            s->tail = -1;
            s->jam = false;
            s->present = true;
        }
    } else if (!strcmp(what, "empty")) {
        if (s->present) {
            s->present = false;
            s->tail = 0;
        }
    } else if (!strcmp(what, "jam")) {
        s->jam = true;
    } else if (!strcmp(what, "ok")) {
        s->jam = false;
    } else {
        return false;
    }
    sensors(u);
    return true;
}

static void mini_status(UnitFrame *u, GString *o)
{
    Mini *m = mini(u);
    int i;

    g_string_append_printf(o, ", \"path\": %g, \"out\": %d, \"at_toolhead\": %d, \"buffer_mm\": %.1f, \"slots\": [", m->path, mini_out(m),
                           mini_at_toolhead(u), m->slack);
    for (i = 0; i < 2; i++) {
        MiniSlot *s = &m->s[i];

        g_string_append_printf(o, "%s{\"spool\": %s, \"tip\": %.1f, \"tail\": %.1f, \"jam\": %s, \"motor_mm_s\": %.1f, \"sense_v\": %.2f}",
                               i ? ", " : "", s->present ? "true" : "false", s->tip, s->tail, s->jam ? "true" : "false", s->motor.speed, s->motor.sense);
    }
    g_string_append_printf(o, "], \"lights\": [%d, %d], \"i2c\": %u", u->level[GD32_PIN('E', 1)], u->level[GD32_PIN('E', 2)], m->i2c.starts);
}

const UnitBoard unit_board_mini = {
    .name = "mini",
    .title = "CFS mini",
    .flash_size = 512 * KiB,
    .program = 0x3000,
    .loader_max = 0x3000,
    .link = UNIT_LINK_CAN0,
    .state_size = sizeof(Mini),
    .control_prefix = "mini",
    .init = mini_init,
    .describe = mini_describe,
    .start = mini_start,
    .reset = mini_reset,
    .pin_out = mini_pin_out,
    .adc_read = mini_adc,
    .tick = mini_tick,
    .machine = mini_machine,
    .control = mini_control,
    .resting = mini_resting,
    .save = mini_save,
    .status = mini_status,
    .at_toolhead = mini_at_toolhead,
};
