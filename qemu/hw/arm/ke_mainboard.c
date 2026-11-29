/*
 * Creality's mainboard of the Ender-3 V3 KE (CR4NS200320C13): a GD32F303RET6 that runs
 * Klipper's microcontroller firmware, talking to the Nebula Pad over USART1 (PA2/PA3).
 *
 * usage: qemu-system-arm -M ke-mainboard -kernel <firmware .bin> -serial <the pad's UART1>
 *        [-serial <where to report the motion>]
 * The firmware is the one in the printer's image, /usr/share/klipper/fw/F005/mcu0_*.bin.
 * A second -serial gets what the simulated printer does, for a program that draws it
 * (tools/printer-view.py): 250 times a second while something moves, else once a second,
 * a line "<ms> <x> <y> <z> <e> <hotend> <bed>" - millimetres as counted from the step
 * pulses, degrees Celsius.
 *
 * That file is the application only, linked at 0x08003000.  The first 12 KiB of the chip's
 * flash hold Creality's boot loader, which is not in the printer's image; what it does when
 * no update is waiting - take the application's stack pointer and entry and start it - is
 * done here by putting those two words where the chip looks for them after reset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "gd32f303.h"
#include <math.h>

#define KE_FLASH        0x08000000
#define KE_APP          0x08003000

#define TYPE_KE_MACHINE MACHINE_TYPE_NAME("ke-mainboard")
OBJECT_DECLARE_SIMPLE_TYPE(KeState, KE_MACHINE)

/*
 * What is on the board, by the chip's pins (Creality's printer.cfg for this printer, "F005"):
 *
 *   PC2/PB9  PB8/PB7  PB6/PB5  PB4/PB3   step/direction of X, Y, Z and the extruder
 *   PB12  PB13  PB14                     the X, Y, Z drivers' one-wire serial lines
 *   PA5  PA6                             X and Y end switches (low when pressed)
 *   PA1 / PC5                            hotend heater / its thermistor (ADC channel 15)
 *   PB2 / PC4                            bed heater / its thermistor (ADC channel 14)
 *   PC15                                 filament switch (low: filament present)
 *   PC13 / PC14                          CR-Touch: its control pulses / its signal
 *   PA4 / PC6                            clock / data of the HX711 that reads the strain
 *                                        gauge under the nozzle ("prtouch")
 *
 * Heights: z is the nozzle's height over the bed.  The CR-Touch's pin reaches the bed when
 * the nozzle is KE_TOUCH_Z above it; below zero the nozzle presses on the bed, and the strain
 * gauge reads the force.
 */
#define KE_TOUCH_Z      1.8         /* mm */
#define KE_GAUGE_REST   83000       /* the gauge's reading with nothing pressing */
#define KE_GAUGE_PER_MM 150000      /* how much it rises per mm the nozzle is pushed into the bed */
#define KE_GAUGE_HZ     80
enum { AXIS_X, AXIS_Y, AXIS_Z, AXIS_E, NAXIS };

typedef struct KeAxis {
    int step_pin, dir_pin;
    bool dir_low_is_up;             /* the direction pin is low for travel towards larger coordinates */
    double steps_per_mm;            /* microsteps */
    int driver;                     /* which driver's "both edges" setting applies; -1: rising edges */
    int stop_pin;                   /* end switch, -1: none */
    double stop_at;                 /* pressed at and below this coordinate */
    int64_t pos;                    /* microsteps from coordinate 0 */
} KeAxis;

typedef struct KeHeater {
    int pin;
    double watts, k_per_watt, joule_per_k;      /* power, thermal resistance to the room, heat capacity */
    double temp;
    bool on;
    int64_t since;                  /* virtual time of 'temp' */
} KeHeater;

/*
 * A stepper driver's serial line (Trinamic's one-wire UART; the board's MS35774 speak it too):
 * a request is 0x05, address, register, CRC to read, or with the top bit of the register set
 * and four data bytes to write.  A read is answered with 0x05, 0xff, register, four bytes, CRC.
 * The firmware bit-bangs the line, so the bytes are taken from the times of its edges.
 */
#define TMC_MAX_EDGES   128
typedef struct KeDriver {
    struct KeState *board;
    int pin;
    uint32_t reg[128];
    uint64_t edge_at[TMC_MAX_EDGES];    /* CPU cycle of each change of the line by the chip */
    uint8_t edge_level[TMC_MAX_EDGES];
    int nedge;
    uint64_t bits[2];               /* the answer, sent from bit 0 */
    int nbits, sent;
    uint64_t bit_cycles, reply_at;
    QEMUTimer *timer;
} KeDriver;

struct KeState {
    MachineState parent_obj;
    GD32State mcu;
    KeAxis axis[NAXIS];
    KeHeater hotend, bed;
    KeDriver driver[3];
    double room;

    /* CR-Touch */
    uint64_t touch_rise;            /* CPU cycle at which its control pin went high */
    bool touch_down, touch_mode, touch_hit;
    QEMUTimer *touch_timer;

    /* HX711 */
    uint32_t gauge_value;           /* the conversion being clocked out */
    int gauge_bit;                  /* clock pulses of this read so far */
    unsigned gauge_noise;
    QEMUTimer *gauge_timer;

    /* the report of the motion */
    CharFrontend motion;
    QEMUTimer *motion_timer;
    int64_t motion_pos[NAXIS], motion_at;
};

#define IFCNT       0x02
#define IOIN        0x06
#define CHOPCONF    0x6c
#define DRV_STATUS  0x6f

/* ---- heaters and thermistors ---- */

static void heater_advance(KeState *s, KeHeater *h)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    double dt = (now - h->since) / 1e9;
    double settle = s->room + (h->on ? h->watts * h->k_per_watt : 0);

    h->temp = settle + (h->temp - settle) * exp(-dt / (h->k_per_watt * h->joule_per_k));
    h->since = now;
}

/*
 * The reading of a 100 kOhm thermistor (EPCOS B57560G104F, as the printer's configuration
 * names it) against a 4.7 kOhm pull-up: Steinhart-Hart through the three points Klipper
 * uses for this type, so that Klipper reads back the temperature meant.
 */
static unsigned thermistor_adc(double temp)
{
    static const double t[3] = { 25, 150, 250 }, r[3] = { 100000, 1641.9, 226.15 };
    double it[3], l[3], l3[3], c1, c2, c3, x, y, res;
    int i;

    for (i = 0; i < 3; i++) {
        it[i] = 1 / (t[i] + 273.15);
        l[i] = log(r[i]);
        l3[i] = l[i] * l[i] * l[i];
    }
    c3 = ((it[0] - it[1]) - (it[0] - it[2]) * (l[0] - l[1]) / (l[0] - l[2])) /
         ((l3[0] - l3[1]) - (l3[0] - l3[2]) * (l[0] - l[1]) / (l[0] - l[2]));
    c2 = ((it[0] - it[1]) - c3 * (l3[0] - l3[1])) / (l[0] - l[1]);
    c1 = it[0] - c2 * l[0] - c3 * l3[0];
    y = (c1 - 1 / (temp + 273.15)) / (2 * c3);
    x = sqrt(pow(c2 / (3 * c3), 3) + y * y);
    res = exp(cbrt(x - y) - cbrt(x + y));
    return (unsigned)(4095 * res / (4700 + res) + 0.5);
}

static unsigned ke_adc_read(void *opaque, int channel)
{
    KeState *s = opaque;

    switch (channel) {
    case 14:
        heater_advance(s, &s->bed);
        return thermistor_adc(s->bed.temp);
    case 15:
        heater_advance(s, &s->hotend);
        return thermistor_adc(s->hotend.temp);
    case 16:                        /* the chip's own sensor: 1.43 V at 25 C, 4.3 mV less per degree */
        return (unsigned)((1.43 - (s->room + 12 - 25) * 0.0043) / 3.3 * 4095);
    }
    return 0;
}

/* ---- stepper drivers' serial lines ---- */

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

/* the chip let go of the line (to listen) or left it high for a while: take what it sent */
static void driver_request(KeDriver *d, uint64_t end, bool listening)
{
    uint8_t msg[8] = { 0 }, ans[8];
    uint64_t bt;
    uint32_t v;
    int i, n, nbit = 0, len, reg;
    uint8_t bit[128];

    n = d->nedge;
    d->nedge = 0;
    if (n < 4 || d->edge_level[0] != 0) {
        return;
    }
    bt = d->edge_at[1] - d->edge_at[0];         /* the start bit of 0x05 is one bit long */
    if (!bt) {
        return;
    }
    for (i = 0; i < n; i++) {
        uint64_t until = i + 1 < n ? d->edge_at[i + 1] : end;
        int run = (until - d->edge_at[i] + bt / 2) / bt;

        while (run-- > 0 && nbit < 128) {
            bit[nbit++] = d->edge_level[i];
        }
    }
    while (nbit < 80) {
        bit[nbit++] = 1;
    }
    for (len = 0; len < 8 && !bit[len * 10]; len++) {   /* each byte: a start bit, eight bits, a stop bit */
        for (i = 0; i < 8; i++) {
            msg[len] |= bit[len * 10 + 1 + i] << i;
        }
    }
    if (len < 4 || (msg[0] & 0xf) != 5) {
        return;
    }
    reg = msg[2] & 0x7f;
    if (msg[2] & 0x80) {
        if (len == 8 && tmc_crc(msg, 7) == msg[7]) {
            d->reg[reg] = ldl_be_p(msg + 3);
            d->reg[IFCNT] = (d->reg[IFCNT] + 1) & 0xff;
        }
        return;
    }
    if (!listening || tmc_crc(msg, 3) != msg[3]) {
        return;
    }
    v = d->reg[reg];
    if (reg == IOIN) {
        v = 0x20000040;                         /* version 0x20, as a TMC2208 */
    } else if (reg == DRV_STATUS) {
        v = 0xc0000000 | (d->reg[0x10] & 0x1f) << 16;   /* standing still, quiet mode, the hold current */
    }
    ans[0] = 0x05;
    ans[1] = 0xff;
    ans[2] = reg;
    stl_be_p(ans + 3, v);
    ans[7] = tmc_crc(ans, 7);
    d->bits[0] = d->bits[1] = 0;
    for (i = 0; i < 80; i++) {
        int b = i % 10 == 0 ? 0 : i % 10 == 9 ? 1 : ans[i / 10] >> (i % 10 - 1) & 1;

        d->bits[i / 64] |= (uint64_t)b << (i % 64);
    }
    /*
     * The firmware looks at the line once every bit time, from four bit times after it let
     * go; start in the middle between two of its looks, eight bit times on.
     */
    d->bit_cycles = bt;
    d->reply_at = end + 11 * bt + bt / 2;
    d->nbits = 80;
    d->sent = 0;
    timer_mod(d->timer, muldiv64_round_up(d->reply_at, NANOSECONDS_PER_SECOND, GD32_HZ));
}

static void driver_timer(void *opaque)
{
    KeDriver *d = opaque;
    GD32State *mcu = &d->board->mcu;

    if (!d->nbits) {                            /* the line was left high: a write has ended */
        driver_request(d, gd32_cycles(mcu), false);
        return;
    }
    if (d->sent >= d->nbits) {
        gd32_set_pin(mcu, d->pin, -1);          /* done: the line goes back to its pull-up */
        d->nbits = 0;
        return;
    }
    gd32_set_pin(mcu, d->pin, d->bits[d->sent / 64] >> (d->sent % 64) & 1);
    d->sent++;
    timer_mod(d->timer, muldiv64_round_up(d->reply_at + d->sent * d->bit_cycles, NANOSECONDS_PER_SECOND, GD32_HZ));
}

static void driver_pin(KeDriver *d, int level)
{
    uint64_t now = gd32_cycles(&d->board->mcu);

    if (d->nbits) {
        return;                                 /* we are answering */
    }
    if (level < 0) {
        driver_request(d, now, true);
        return;
    }
    if (!d->nedge && level) {
        return;                                 /* the line at rest */
    }
    if (d->nedge < TMC_MAX_EDGES) {
        d->edge_at[d->nedge] = now;
        d->edge_level[d->nedge++] = level;
    }
    /* a write ends with the line left high: twelve bit times of that (at the slowest rate used) */
    timer_mod(d->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 12 * NANOSECONDS_PER_SECOND / 9000);
}

/* ---- CR-Touch ---- */

/*
 * A BLTouch-type probe is told what to do by the width of servo pulses: 650 us pin down,
 * 1475 us pin up, 1160 us "touch mode", 2190 us reset.  Its signal: with the pin down it is
 * low until the pin is pushed in; in touch mode it is then high for as long as the pin is in
 * (and whenever the pin is up), otherwise it gives a 10 ms pulse and pulls the pin up.
 */
static void touch_update(KeState *s)
{
    gd32_set_pin(&s->mcu, GD32_PIN('C', 14), s->touch_mode ? !s->touch_down || s->touch_hit : s->touch_hit);
}

static void touch_pulse_end(void *opaque)
{
    KeState *s = opaque;

    if (!s->touch_mode) {
        s->touch_hit = false;
        touch_update(s);
    }
}

static void touch_check(KeState *s)
{
    KeAxis *z = &s->axis[AXIS_Z];

    bool pushed = z->pos / z->steps_per_mm <= KE_TOUCH_Z;

    if (!s->touch_down) {
        return;
    }
    if (s->touch_mode) {                        /* the signal follows the pin: it drops out again when lifted */
        if (s->touch_hit != pushed) {
            s->touch_hit = pushed;
            touch_update(s);
        }
    } else if (pushed && !s->touch_hit) {
        s->touch_hit = true;
        s->touch_down = false;
        timer_mod(s->touch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
        touch_update(s);
    }
}

static void touch_control(KeState *s, int level)
{
    uint64_t now = gd32_cycles(&s->mcu);
    unsigned us;

    if (level > 0) {
        s->touch_rise = now;
        return;
    }
    us = (now - s->touch_rise) / (GD32_HZ / 1000000);
    if (us > 550 && us < 750) {                 /* pin down */
        s->touch_down = true;
        s->touch_mode = s->touch_hit = false;
    } else if (us > 1375 && us < 1575) {        /* pin up */
        s->touch_down = s->touch_mode = s->touch_hit = false;
    } else if (us > 1060 && us < 1260) {        /* touch mode */
        s->touch_mode = true;
    } else if (us > 2090 && us < 2290) {        /* reset */
        s->touch_mode = s->touch_hit = false;
    } else {
        return;
    }
    touch_update(s);
    touch_check(s);
}

/* ---- the strain gauge's converter ---- */

/*
 * HX711: the data line goes low when a conversion is ready; 24 clock pulses bring it out,
 * top bit first, and one to three more choose the next conversion's input.  Then the line is
 * high until the next conversion, 1/80 s on.
 */
static void gauge_ready(void *opaque)
{
    KeState *s = opaque;
    KeAxis *z = &s->axis[AXIS_Z];
    double height = z->pos / z->steps_per_mm;
    int32_t v = KE_GAUGE_REST;

    s->gauge_noise = s->gauge_noise * 1103515245 + 12345;
    v += (int)(s->gauge_noise >> 16 & 63) - 32;
    if (height < 0) {
        v += -height * KE_GAUGE_PER_MM;
    }
    s->gauge_value = v & 0xffffff;
    s->gauge_bit = 0;
    gd32_set_pin(&s->mcu, GD32_PIN('C', 6), 0);
}

static void gauge_clock(KeState *s, int level)
{
    if (level <= 0) {
        return;
    }
    if (timer_pending(s->gauge_timer)) {
        return;                                 /* nothing ready: the line stays high */
    }
    s->gauge_bit++;
    if (s->gauge_bit <= 24) {
        gd32_set_pin(&s->mcu, GD32_PIN('C', 6), s->gauge_value >> (24 - s->gauge_bit) & 1);
    } else {
        gd32_set_pin(&s->mcu, GD32_PIN('C', 6), 1);
        timer_mod(s->gauge_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / KE_GAUGE_HZ);
    }
}

/* ---- motion ---- */

static void axis_stop_update(KeState *s, KeAxis *a)
{
    if (a->stop_pin >= 0) {
        gd32_set_pin(&s->mcu, a->stop_pin, a->pos / a->steps_per_mm <= a->stop_at ? 0 : 1);
    }
}

static void axis_step(KeState *s, KeAxis *a, int level)
{
    bool both = a->driver >= 0 && (s->driver[a->driver].reg[CHOPCONF] & (1u << 29));
    bool up = gd32_get_pin(&s->mcu, a->dir_pin) != a->dir_low_is_up;

    if (!level && !both) {
        return;
    }
    a->pos += up ? 1 : -1;
    axis_stop_update(s, a);
    if (a == &s->axis[AXIS_Z]) {
        touch_check(s);
    }
}

static void ke_pin_out(void *opaque, int pin, int level)
{
    KeState *s = opaque;
    int i;

    for (i = 0; i < NAXIS; i++) {
        if (pin == s->axis[i].step_pin && level >= 0) {
            axis_step(s, &s->axis[i], level);
            return;
        }
    }
    for (i = 0; i < 3; i++) {
        if (pin == s->driver[i].pin) {
            driver_pin(&s->driver[i], level);
            return;
        }
    }
    if (pin == GD32_PIN('C', 13)) {
        touch_control(s, level);
        return;
    }
    if (pin == GD32_PIN('A', 4)) {
        gauge_clock(s, level);
        return;
    }
    if (pin == s->hotend.pin || pin == s->bed.pin) {
        KeHeater *h = pin == s->hotend.pin ? &s->hotend : &s->bed;

        heater_advance(s, h);
        h->on = level > 0;
        return;
    }
    qemu_log_mask(LOG_TRACE, "ke: P%c%d %s\n", 'A' + pin / 16, pin % 16,
                  level < 0 ? "released" : level ? "high" : "low");
}

static void ke_board_init(KeState *s)
{
    static const KeAxis axes[NAXIS] = {
        [AXIS_X] = { GD32_PIN('C', 2), GD32_PIN('B', 9), true,  3200 / 40.0, 0, GD32_PIN('A', 5), -12, 0 },
        [AXIS_Y] = { GD32_PIN('B', 8), GD32_PIN('B', 7), false, 3200 / 60.0, 1, GD32_PIN('A', 6), -20, 0 },
        [AXIS_Z] = { GD32_PIN('B', 6), GD32_PIN('B', 5), true,  3200 / 8.0,  2, -1, 0, 0 },
        [AXIS_E] = { GD32_PIN('B', 4), GD32_PIN('B', 3), false, 3200 / 7.53, -1, -1, 0, 0 },
    };
    static const int driver_pins[3] = { GD32_PIN('B', 12), GD32_PIN('B', 13), GD32_PIN('B', 14) };
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    s->room = 24;
    memcpy(s->axis, axes, sizeof(axes));
    /* where the head was left: somewhere over the bed, the nozzle a little above it */
    s->axis[AXIS_X].pos = 110 * s->axis[AXIS_X].steps_per_mm;
    s->axis[AXIS_Y].pos = 90 * s->axis[AXIS_Y].steps_per_mm;
    s->axis[AXIS_Z].pos = 12 * s->axis[AXIS_Z].steps_per_mm;
    for (i = 0; i < NAXIS; i++) {
        axis_stop_update(s, &s->axis[i]);
    }
    /* 60 W hotend that would settle near 400 C, 300 W bed that would settle near 160 C */
    s->hotend = (KeHeater){ GD32_PIN('A', 1), 60, 6.3, 18, s->room, false, now };
    s->bed = (KeHeater){ GD32_PIN('B', 2), 300, 0.45, 550, s->room, false, now };
    for (i = 0; i < 3; i++) {
        KeDriver *d = &s->driver[i];

        d->board = s;
        d->pin = driver_pins[i];
        d->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_timer, d);
        gd32_set_idle(&s->mcu, d->pin, 1);
    }
    gd32_set_pin(&s->mcu, GD32_PIN('C', 15), 0);
    s->touch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, touch_pulse_end, s);
    touch_update(s);
    s->gauge_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gauge_ready, s);
    gd32_set_pin(&s->mcu, GD32_PIN('C', 6), 1);
    timer_mod(s->gauge_timer, now + NANOSECONDS_PER_SECOND / KE_GAUGE_HZ);
}

#define KE_MOTION_NS    (4 * SCALE_MS)

static void motion_report(void *opaque)
{
    KeState *s = opaque;
    KeAxis *a = s->axis;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool moved = false;
    int i;

    for (i = 0; i < NAXIS; i++) {
        moved |= a[i].pos != s->motion_pos[i];
        s->motion_pos[i] = a[i].pos;
    }
    if (moved || now - s->motion_at >= NANOSECONDS_PER_SECOND) {
        g_autofree char *line = NULL;

        heater_advance(s, &s->hotend);
        heater_advance(s, &s->bed);
        line = g_strdup_printf("%" PRId64 " %.3f %.3f %.3f %.3f %.1f %.1f\n", now / SCALE_MS,
                               a[AXIS_X].pos / a[AXIS_X].steps_per_mm, a[AXIS_Y].pos / a[AXIS_Y].steps_per_mm,
                               a[AXIS_Z].pos / a[AXIS_Z].steps_per_mm, a[AXIS_E].pos / a[AXIS_E].steps_per_mm,
                               s->hotend.temp, s->bed.temp);
        /* nobody listening, or not fast enough: the line is dropped, the printer does not wait */
        qemu_chr_fe_write(&s->motion, (const uint8_t *)line, strlen(line));
        s->motion_at = now;
    }
    timer_mod(s->motion_timer, now + KE_MOTION_NS);
}

static void ke_reset(void *opaque)
{
    gd32_reset(&KE_MACHINE(opaque)->mcu);
}

static void ke_init(MachineState *machine)
{
    KeState *s = KE_MACHINE(machine);

    ke_board_init(s);
    s->mcu.board = s;
    s->mcu.pin_out = ke_pin_out;
    s->mcu.adc_read = ke_adc_read;
    gd32_init(&s->mcu, OBJECT(machine), "mcu", GD32_F303, serial_hd(0));
    qemu_register_reset(ke_reset, s);
    if (serial_hd(1)) {
        qemu_chr_fe_init(&s->motion, serial_hd(1), &error_fatal);
        s->motion_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, motion_report, s);
        timer_mod(s->motion_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + KE_MOTION_NS);
    }
    if (machine->kernel_filename) {
        gd32_load_app(&s->mcu, machine->kernel_filename);
    }
    armv7m_load_kernel(s->mcu.armv7m.cpu, NULL, 0, 0);
}

/* the board's state for whoever watches: "x=110.000 y=90.000 z=12.000 e=0.000 hotend=24.0 bed=24.0 ..." */
static char *ke_get_state(Object *obj, Error **errp)
{
    KeState *s = KE_MACHINE(obj);
    KeAxis *a = s->axis;

    heater_advance(s, &s->hotend);
    heater_advance(s, &s->bed);
    return g_strdup_printf("x=%.3f y=%.3f z=%.3f e=%.3f hotend=%.1f bed=%.1f hotend_on=%d bed_on=%d "
                           "x_stop=%d y_stop=%d touch=%s%s gauge=%d",
                           a[AXIS_X].pos / a[AXIS_X].steps_per_mm, a[AXIS_Y].pos / a[AXIS_Y].steps_per_mm,
                           a[AXIS_Z].pos / a[AXIS_Z].steps_per_mm, a[AXIS_E].pos / a[AXIS_E].steps_per_mm,
                           s->hotend.temp, s->bed.temp, s->hotend.on, s->bed.on,
                           !gd32_get_pin(&s->mcu, a[AXIS_X].stop_pin), !gd32_get_pin(&s->mcu, a[AXIS_Y].stop_pin),
                           s->touch_down ? "down" : "up", s->touch_hit ? ",hit" : "",
                           (int)(s->gauge_value ^ 0x800000) - 0x800000);
}

static void ke_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_str(oc, "state", ke_get_state, NULL);
    object_class_property_set_description(oc, "state", "Positions, temperatures and switches of the simulated printer");
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };

    mc->desc = "Creality Ender-3 V3 KE mainboard (GD32F303)";
    mc->init = ke_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
}

/*
 * The K1: three microcontrollers in one emulator, on one clock - its mainboard's (mcu), the
 * tool head's (nozzle_mcu), both GD32F303, and the bed's (leveling_mcu), a GD32E230.  So far
 * as bare chips: nothing is connected to their pins yet.
 *
 * usage: qemu-system-arm -M k1-boards,mcu-fw=<mcu0_*.bin>,nozzle-fw=<noz0_*.bin>,bed-fw=<bed0_*.bin>
 *                        -serial <the K1's UART7> -serial <its UART1> -serial <its UART9>
 */
#define TYPE_K1_MACHINE MACHINE_TYPE_NAME("k1-boards")
OBJECT_DECLARE_SIMPLE_TYPE(K1State, K1_MACHINE)

enum { K1_MCU, K1_NOZZLE, K1_BED, K1_NMCU };

struct K1State {
    MachineState parent_obj;
    GD32State mcu[K1_NMCU];
    char *fw[K1_NMCU];
    QEMUTimer *turn;
};

/*
 * With the instruction count as the clock, one chip runs until the next timer of any of
 * them is due, then the next chip.  This timer keeps those turns short, so that a chip
 * answers its own timer or another chip's signal within some tens of microseconds.
 */
#define K1_TURN_NS  (25 * SCALE_US)

static void k1_turn(void *opaque)
{
    K1State *s = opaque;

    timer_mod(s->turn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + K1_TURN_NS);
}

static void k1_reset(void *opaque)
{
    K1State *s = opaque;
    int i;

    for (i = 0; i < K1_NMCU; i++) {
        gd32_reset(&s->mcu[i]);
    }
}

static void k1_init(MachineState *machine)
{
    static const char * const names[K1_NMCU] = { "mcu", "nozzle", "bed" };
    K1State *s = K1_MACHINE(machine);
    int i;

    for (i = 0; i < K1_NMCU; i++) {
        gd32_init(&s->mcu[i], OBJECT(machine), names[i], i == K1_BED ? GD32_E230 : GD32_F303, serial_hd(i));
        if (s->fw[i]) {
            gd32_load_app(&s->mcu[i], s->fw[i]);
        }
        armv7m_load_kernel(s->mcu[i].armv7m.cpu, NULL, 0, 0);
    }
    qemu_register_reset(k1_reset, s);
    s->turn = timer_new_ns(QEMU_CLOCK_VIRTUAL, k1_turn, s);
    timer_mod(s->turn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + K1_TURN_NS);
}

#define K1_FW_PROPERTY(name, index)                                             \
    static char *k1_get_##name(Object *obj, Error **errp)                       \
    {                                                                           \
        return g_strdup(K1_MACHINE(obj)->fw[index]);                            \
    }                                                                           \
    static void k1_set_##name(Object *obj, const char *value, Error **errp)     \
    {                                                                           \
        g_free(K1_MACHINE(obj)->fw[index]);                                     \
        K1_MACHINE(obj)->fw[index] = g_strdup(value);                           \
    }
K1_FW_PROPERTY(mcu, K1_MCU)
K1_FW_PROPERTY(nozzle, K1_NOZZLE)
K1_FW_PROPERTY(bed, K1_BED)

static void k1_instance_init(Object *obj)
{
    object_property_add_str(obj, "mcu-fw", k1_get_mcu, k1_set_mcu);
    object_property_set_description(obj, "mcu-fw", "Firmware of the mainboard's chip (mcu0_*.bin)");
    object_property_add_str(obj, "nozzle-fw", k1_get_nozzle, k1_set_nozzle);
    object_property_set_description(obj, "nozzle-fw", "Firmware of the tool head's chip (noz0_*.bin)");
    object_property_add_str(obj, "bed-fw", k1_get_bed, k1_set_bed);
    object_property_set_description(obj, "bed-fw", "Firmware of the bed's chip (bed0_*.bin)");
}

static void k1_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Creality K1: the chips of mainboard, tool head and bed";
    mc->init = k1_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->default_cpus = mc->min_cpus = mc->max_cpus = K1_NMCU;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
}

static const TypeInfo ke_types[] = {
    {
        .name = TYPE_KE_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(KeState),
        .class_init = ke_class_init,
        .interfaces = arm_machine_interfaces,
    }, {
        .name = TYPE_K1_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(K1State),
        .instance_init = k1_instance_init,
        .class_init = k1_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(ke_types)
