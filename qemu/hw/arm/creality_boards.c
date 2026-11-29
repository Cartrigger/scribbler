/*
 * Creality printers as their microcontrollers see them: the chips that run Klipper's
 * firmware, and a simulated printer on their pins - motors that move axes, end switches,
 * stepper drivers' serial lines, heaters and thermistors, probes, strain gauges.
 *
 *   -M ke-mainboard   Ender-3 V3 KE: one GD32F303 on the mainboard (CR4NS200320C13)
 *   -M k1-boards      K1: GD32F303 on the mainboard and in the tool head, GD32E230 under the bed
 *
 * usage: qemu-system-arm -M ke-mainboard -kernel <mcu0_*.bin> -serial <the pad's UART1> [-serial <motion>]
 *        qemu-system-arm -M k1-boards,chip=<0, 1 or 2>,world=<file> -kernel <that chip's firmware>
 *                        -serial <its line to the SoC> [-serial <motion>]        (once for each chip)
 * The firmware files are in the printer's image, /usr/share/klipper/fw/.  They are the
 * application only; gd32_load_app() starts it the way Creality's boot loader does.
 *
 * The last -serial gets what the
 * printer does, for a program that draws it (tools/printer-view.py): 250 times a second
 * while something moves, else once a second, a line "<ms> <x> <y> <z> <e> <hotend> <bed>" -
 * millimetres as counted from the step pulses, degrees Celsius.
 *
 * A printer is a BoardDesc below: which chips, and what is on which pin, taken from
 * Creality's printer.cfg for it.  Heights: z is the nozzle's height over the bed; below zero
 * the nozzle presses on the bed and the strain gauges read the force.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "system/cpu-timers.h"
#include "qapi/visitor.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qjson.h"
#include <sys/mman.h>
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "gd32f303.h"
#include <math.h>

#define TYPE_BOARDS_MACHINE MACHINE_TYPE_NAME("creality-boards")
OBJECT_DECLARE_TYPE(BoardState, BoardsClass, BOARDS_MACHINE)

#define NMCU            3
#define NDRIVER         4
#define NGAUGE          4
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
} Axis;

typedef struct Heater {
    int pin;
    int adc_mcu, adc_channel;       /* where its thermistor is read */
    double watts, k_per_watt, joule_per_k;      /* power, thermal resistance to the room, heat capacity */
    double temp;
    bool on;
    int64_t since;                  /* virtual time of 'temp' */
} Heater;

typedef struct BoardDesc {
    const char *desc;
    int nmcu;
    const char *mcu_name[NMCU];
    GD32Family family[NMCU];
    /*
     * CoreXY: the X and Y entries are the two belt motors, A = x + y and B = x - y.
     * Sensorless: no end switches; a motor that is driven against the end of its travel
     * stalls and its driver says so on its DIAG pin.
     */
    bool from_file;                 /* not a printer: stands for one described in a file (desc=FILE) */
    bool corexy, sensorless;
    double travel[2][2];            /* X and Y: where the carriage hits the frame */
    double start[3];                /* where the head is at power-on */
    Axis axis[NAXIS];
    int ndriver;
    struct {
        int tx_pin, rx_pin;         /* the serial line: one wire (the same pin twice) or two */
        int diag_pin;
        uint8_t version;            /* 0x20: TMC2208 and the like, 0x21: TMC2209 */
    } driver[NDRIVER];
    Heater hotend, bed;
    int chamber_mcu, chamber_channel;   /* a third thermistor, or -1 */
    int touch_control, touch_signal;    /* CR-Touch, or NOPIN */
    int ngauge;
    double gauge_per_mm;            /* how much the readings rise, together, per mm the nozzle is pushed into the bed */
    struct {
        int clock_pin, data_pin;
        double x, y;                /* where under the bed it sits; with one gauge it is the nozzle's own */
    } gauge[NGAUGE];
    int held_low[4];                /* switches that say "filament is there" */
    struct {
        int drive[2];               /* the pins that switch it on (either), NOPIN: none */
        int tach;                   /* its speed signal: two pulses a turn */
    } fan[2];
    int wire[2];                    /* two pins joined by a trace (the probe's step/pressure line), or NOPIN */
    struct {                        /* ADXL345 on the tool head, or cs NOPIN */
        int cs, clk, mosi, miso;
        int map[3];                 /* which of the printer's axes the chip's x, y, z measure: 1..3, minus: reversed */
    } accel;
} BoardDesc;

/*
 * Ender-3 V3 KE (printer.cfg "F005"): Cartesian, the bed moves in Y.
 *   PC2/PB9  PB8/PB7  PB6/PB5  PB4/PB3   step/direction of X, Y, Z and the extruder
 *   PB12  PB13  PB14                     the X, Y, Z drivers' one-wire serial lines
 *   PA5  PA6                             X and Y end switches (low when pressed)
 *   PA1 / PC5, PB2 / PC4                 hotend, bed: heater / thermistor (ADC channels 15, 14)
 *   PC15                                 filament switch
 *   PC13 / PC14                          CR-Touch: control pulses / signal
 *   PA4 / PC6                            clock / data of the HX711 on the nozzle's strain gauge
 */
static const BoardDesc ke_desc = {
    .desc = "Creality Ender-3 V3 KE mainboard (GD32F303)",
    .nmcu = 1, .mcu_name = { "mcu" }, .family = { GD32_F303 },
    .start = { 110, 90, 12 },
    .axis = {
        [AXIS_X] = { P(0, 'C', 2), P(0, 'B', 9), true,  3200 / 40.0, 0, P(0, 'A', 5), -12 },
        [AXIS_Y] = { P(0, 'B', 8), P(0, 'B', 7), false, 3200 / 60.0, 1, P(0, 'A', 6), -20 },
        [AXIS_Z] = { P(0, 'B', 6), P(0, 'B', 5), true,  3200 / 8.0,  2, NOPIN },
        [AXIS_E] = { P(0, 'B', 4), P(0, 'B', 3), false, 3200 / 7.53, -1, NOPIN },
    },
    .ndriver = 3,
    .driver = {
        { P(0, 'B', 12), P(0, 'B', 12), NOPIN, 0x20 }, { P(0, 'B', 13), P(0, 'B', 13), NOPIN, 0x20 },
        { P(0, 'B', 14), P(0, 'B', 14), NOPIN, 0x20 },
    },
    /* 60 W hotend that would settle near 400 C, 300 W bed that would settle near 160 C */
    .hotend = { P(0, 'A', 1), 0, 15, 60, 6.3, 18 },
    .bed = { P(0, 'B', 2), 0, 14, 300, 0.45, 550 },
    .chamber_mcu = -1,
    .touch_control = P(0, 'C', 13), .touch_signal = P(0, 'C', 14),
    .ngauge = 1, .gauge_per_mm = 150000, .gauge = { { P(0, 'A', 4), P(0, 'C', 6) } },
    .held_low = { P(0, 'C', 15), NOPIN, NOPIN, NOPIN },
    .fan = { { { NOPIN, NOPIN }, NOPIN }, { { NOPIN, NOPIN }, NOPIN } },
    .wire = { NOPIN, NOPIN },
    .accel = { NOPIN },
};

/*
 * K1 (printer.cfg "K1_CR4CU220812S12"): CoreXY, the bed moves in Z, no end switches.
 * Chip 0 the mainboard's (mcu), 1 the tool head's (nozzle_mcu), 2 the bed's (leveling_mcu).
 *   0: PC2/PB9  PB8/PB7  PB6/PB5          step/direction of the belt motors A, B and of Z
 *   0: PA9  PA10  PA11 / PB12 PB13 PB14   their drivers' serial lines / DIAG pins
 *   0: PB10 / PC4, PC5                    bed heater / its thermistor (channel 14), the chamber's (15)
 *   0: PC15, 1: PA10                      filament switches
 *   0: PC10 - 2: PB1                      the line by which the probe ties steps to pressure samples
 *   1: PB1/PB0, PB10 > PB11               extruder step/direction, its driver's serial line (out, in)
 *   1: PB7 / PA0                          hotend heater / its thermistor (channel 0)
 *   1: PB5 > PB4, 0: PB2 > PC6            fans with a speed signal: heat break, mainboard
 *                                         (switched on together: "multi_pin heater_fans")
 *   1: PA4  PA5  PA7  PA6                 ADXL345 accelerometer: select, clock, data in, data out
 *   2: PA5/PA1 PA2/PA0 PA6/PA3 PA7/PA4    clock/data of the four HX711 under the bed's corners
 */
static const BoardDesc k1_desc = {
    .desc = "Creality K1: the chips of mainboard, tool head and bed",
    .nmcu = 3, .mcu_name = { "mcu", "nozzle", "bed" }, .family = { GD32_F303, GD32_F303, GD32_E230 },
    .corexy = true, .sensorless = true,
    .travel = { { -5.5, 229.2 }, { -0.7, 226.5 } },
    .start = { 110, 110, 30 },
    .axis = {
        [AXIS_X] = { P(0, 'C', 2), P(0, 'B', 9), true, 6400 / 72.0, 0, NOPIN },
        [AXIS_Y] = { P(0, 'B', 8), P(0, 'B', 7), true, 6400 / 72.0, 1, NOPIN },
        [AXIS_Z] = { P(0, 'B', 6), P(0, 'B', 5), true, 3200 * 3.2 / 8.0, 2, NOPIN },
        [AXIS_E] = { P(1, 'B', 1), P(1, 'B', 0), false, 3200 / 6.9, 3, NOPIN },
    },
    .ndriver = 4,
    .driver = {
        { P(0, 'A', 9), P(0, 'A', 9), P(0, 'B', 12), 0x21 }, { P(0, 'A', 10), P(0, 'A', 10), P(0, 'B', 13), 0x21 },
        { P(0, 'A', 11), P(0, 'A', 11), P(0, 'B', 14), 0x21 }, { P(1, 'B', 10), P(1, 'B', 11), NOPIN, 0x21 },
    },
    .hotend = { P(1, 'B', 7), 1, 0, 60, 6.3, 18 },
    .bed = { P(0, 'B', 10), 0, 14, 300, 0.45, 550 },
    .chamber_mcu = 0, .chamber_channel = 15,
    .touch_control = NOPIN, .touch_signal = NOPIN,
    /*
     * How stiff is a guess.  It does not show in the mesh: the probe takes the last reading
     * before the rise for the touch, to one reading (6.3 ms, at 2.5 mm/s 0.016 mm - the
     * scatter of a flat bed's mesh here), and then adds a correction of its own that falls
     * from 0.08 mm at the front row to nothing at the back.
     */
    .ngauge = 4, .gauge_per_mm = 1500000,
    .gauge = {
        { P(2, 'A', 5), P(2, 'A', 1), 15, 15 }, { P(2, 'A', 2), P(2, 'A', 0), 205, 15 },
        { P(2, 'A', 6), P(2, 'A', 3), 15, 205 }, { P(2, 'A', 7), P(2, 'A', 4), 205, 205 },
    },
    .held_low = { P(0, 'C', 15), P(1, 'A', 10), NOPIN, NOPIN },
    .fan = { { { P(1, 'B', 5), NOPIN }, P(1, 'B', 4) }, { { P(0, 'B', 2), NOPIN }, P(0, 'C', 6) } },
    .wire = { P(0, 'C', 10), P(2, 'B', 1) },
    /* printer.cfg: "axes_map: x,-z,y" */
    .accel = { P(1, 'A', 4), P(1, 'A', 5), P(1, 'A', 7), P(1, 'A', 6), { 1, 3, -2 } },
};

/* any printer: described in a file that tools/printer-desc.py makes from the printer's printer.cfg */
static const BoardDesc file_desc = {
    .desc = "A Creality printer's chips, as described in a file (desc=FILE from tools/printer-desc.py)",
    .nmcu = NMCU, .from_file = true,
};

#define TOUCH_Z         1.8         /* mm: the CR-Touch's pin reaches the bed with the nozzle this high */
#define GAUGE_REST      83000       /* a gauge's reading with nothing pressing */
#define GAUGE_HZ        80
/*
 * Gauges under the bed also weigh the bed: when the Z motors push it up they read more, by
 * this much for 1 mm/s^2.  (The K1 shakes its bed to see that the gauges are alive, and wants
 * a spread of 250 from 500 mm/s^2.)
 */
#define GAUGE_BED_INERTIA   1.5
#define FAN_RPM         4800        /* a fan that is switched on */

/*
 * A stepper driver's serial line (Trinamic's one-wire UART; the KE's MS35774 speak it too):
 * a request is 0x05, address, register, CRC to read, or with the top bit of the register set
 * and four data bytes to write.  A read is answered with 0x05, 0xff, register, four bytes, CRC.
 * The firmware bit-bangs the line, so the bytes are taken from the times of its edges.
 */
#define TMC_MAX_EDGES   128
typedef struct Driver {
    struct BoardState *board;
    int tx_pin, rx_pin, diag_pin;
    uint8_t version;
    uint32_t reg[128];
    uint64_t edge_at[TMC_MAX_EDGES];    /* CPU cycle of each change of the line by the chip */
    uint8_t edge_level[TMC_MAX_EDGES];
    int nedge;
    uint64_t bits[2];               /* the answer, sent from bit 0 */
    int nbits, sent;
    uint64_t bit_cycles, reply_at;
    QEMUTimer *timer, *stall_timer;
} Driver;

typedef struct Gauge {
    struct BoardState *board;
    int index;
    uint32_t value;                 /* the conversion being clocked out */
    int bit;                        /* clock pulses of this read so far */
    QEMUTimer *timer;
    double z[2];                    /* the bed's height at the last two conversions */
    int64_t z_at;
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
 * ADXL345.  What it measures is made here: the tool head hangs on the belts like a mass on
 * a spring, a little damped, and what the chip feels is how the spring pulls.  So a
 * resonance test finds a resonance - at ACCEL_HZ, a different one for X and for Y.
 */
#define ACCEL_FIFO  32
typedef struct Accel {
    BoardState *board;
    QEMUTimer *timer;
    bool selected, clk, mosi, read, multi;
    int nbit, nbyte;
    uint8_t in, out, addr;
    uint8_t reg[0x40];
    int16_t fifo[ACCEL_FIFO][3], cur[3];
    int head, count;
    double x[2], v[2];              /* where the head is and how fast, mm and mm/s */
    unsigned noise;
    bool slow;                      /* time is slowed for it */
    int unread;                     /* measurements lost in a row because nobody takes them */
} Accel;
static const double accel_hz[2] = { 52, 43 };
#define ACCEL_DAMPING   0.07
#define ACCEL_LSB       (9806.65 * 0.0039)  /* mm/s^2 for one count */

typedef struct World {
    int64_t pos[4];                 /* each axis: microsteps from coordinate 0 */
    double temp[2];                 /* hotend, bed */
    int32_t wire[2];                /* what each end of the trace is driven to; -1: not driven */
} World;

typedef struct McuLink {            /* what a chip is given to find its board by */
    struct BoardState *board;
    int index;
} McuLink;

struct BoardsClass {
    MachineClass parent_class;
    const BoardDesc *desc;
};

struct BoardState {
    MachineState parent_obj;
    const BoardDesc *d;
    GD32State mcu[NMCU];
    McuLink link[NMCU];
    char *fw[NMCU];
    QEMUTimer *turn;
    char *desc_path;
    int chip;                       /* the one chip this emulator runs; -1: all of the printer's */
    char *world_path;
    World *w, own_world;
    QEMUTimer *wire_timer;
    int32_t wire_seen;

    Axis axis[NAXIS];
    Heater hotend, bed;
    Driver driver[NDRIVER];
    double room;

    /* CR-Touch */
    uint64_t touch_rise;            /* CPU cycle at which its control pin went high */
    bool touch_down, touch_mode, touch_hit;
    QEMUTimer *touch_timer;

    /* HX711s */
    Gauge gauge[NGAUGE];
    unsigned gauge_noise;

    /* fans' speed signals */
    int64_t fan_on_at[2];           /* when its drive was last seen high */
    bool fan_high[2], fan_tach[2];
    QEMUTimer *fan_timer;

    Accel accel;

    /* the report of the motion */
    CharFrontend motion;
    QEMUTimer *motion_timer;
    int64_t motion_pos[NAXIS], motion_at;
};

#define IFCNT       0x02
#define IOIN        0x06
#define CHOPCONF    0x6c
#define DRV_STATUS  0x6f

/* ---- pins of the printer's chips ---- */

static GD32State *pin_mcu(BoardState *s, int pin)
{
    return &s->mcu[pin >> 8];
}

/* is the pin one of a chip that runs in this emulator? */
static bool pin_here(BoardState *s, int pin)
{
    return pin != NOPIN && (s->chip < 0 || s->chip == pin >> 8);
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

static void heater_advance(BoardState *s, Heater *h)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    double dt = (now - h->since) / 1e9;
    double settle = s->room + (h->on ? h->watts * h->k_per_watt : 0);

    if (!pin_here(s, h->pin)) {
        h->temp = s->w->temp[h == &s->bed];     /* another emulator's: as it last said */
        return;
    }
    h->temp = settle + (h->temp - settle) * exp(-dt / (h->k_per_watt * h->joule_per_k));
    h->since = now;
    s->w->temp[h == &s->bed] = h->temp;
}

/*
 * The reading of a 100 kOhm thermistor (EPCOS B57560G104F, as the printers' configurations
 * name it) against a 4.7 kOhm pull-up: Steinhart-Hart through the three points Klipper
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

static unsigned board_adc_read(void *opaque, int channel)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    Heater *h[2] = { &s->hotend, &s->bed };
    int i;

    for (i = 0; i < 2; i++) {
        if (h[i]->adc_mcu == l->index && h[i]->adc_channel == channel) {
            heater_advance(s, h[i]);
            return thermistor_adc(h[i]->temp);
        }
    }
    if (s->d->chamber_mcu == l->index && s->d->chamber_channel == channel) {
        heater_advance(s, &s->bed);             /* the chamber: the room, a little warmed by the bed */
        return thermistor_adc(s->room + (s->bed.temp - s->room) * 0.15);
    }
    if (channel == 16) {            /* the chip's own sensor: 1.43 V at 25 C, 4.3 mV less per degree */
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
static void driver_request(Driver *d, uint64_t end, bool listening)
{
    GD32State *mcu = pin_mcu(d->board, d->tx_pin);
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
    if (!listening || len != 4 || tmc_crc(msg, 3) != msg[3]) {
        return;
    }
    v = d->reg[reg];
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
    d->bits[0] = d->bits[1] = 0;
    for (i = 0; i < 80; i++) {
        int b = i % 10 == 0 ? 0 : i % 10 == 9 ? 1 : ans[i / 10] >> (i % 10 - 1) & 1;

        d->bits[i / 64] |= (uint64_t)b << (i % 64);
    }
    /*
     * The firmware looks at the line once every bit time, from four bit times after it let
     * go, for up to 64 bit times; start in the middle between two of its looks, eight bit
     * times on.
     */
    d->bit_cycles = bt;
    d->reply_at = end + 11 * bt + bt / 2;
    d->nbits = 80;
    d->sent = 0;
    timer_mod(d->timer, muldiv64_round_up(d->reply_at, NANOSECONDS_PER_SECOND, mcu->hz));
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
    timer_mod(d->timer, muldiv64_round_up(d->reply_at + d->sent * d->bit_cycles, NANOSECONDS_PER_SECOND, mcu->hz));
}

static void driver_pin(Driver *d, int level)
{
    GD32State *mcu = pin_mcu(d->board, d->tx_pin);
    uint64_t now = gd32_cycles(mcu);
    int64_t quiet = 12 * NANOSECONDS_PER_SECOND / 9000;     /* twelve bit times at the slowest rate used */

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
    if (d->rx_pin != d->tx_pin && d->nedge >= 2) {
        /* the answer is waited for only 64 bit times: twelve of this request's own, then */
        quiet = muldiv64(12 * (d->edge_at[1] - d->edge_at[0]), NANOSECONDS_PER_SECOND, mcu->hz);
    }
    timer_mod(d->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + quiet);
}

/* a motor driven against the end of its travel: its driver's DIAG pin says "stalled" for a while */
static void driver_stall(Driver *d)
{
    pin_set(d->board, d->diag_pin, 1);
    timer_mod(d->stall_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
}

static void driver_stall_end(void *opaque)
{
    Driver *d = opaque;

    pin_set(d->board, d->diag_pin, 0);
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
    pin_set(s, s->d->touch_signal, s->touch_mode ? !s->touch_down || s->touch_hit : s->touch_hit);
}

static void touch_pulse_end(void *opaque)
{
    BoardState *s = opaque;

    if (!s->touch_mode) {
        s->touch_hit = false;
        touch_update(s);
    }
}

static void touch_check(BoardState *s)
{
    bool pushed = coordinate(s, AXIS_Z) <= TOUCH_Z;

    if (!s->touch_down || s->d->touch_signal == NOPIN) {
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
    double height = coordinate(s, AXIS_Z), share = 1;
    int32_t v = GAUGE_REST;

    s->gauge_noise = s->gauge_noise * 1103515245 + 12345;
    v += (int)(s->gauge_noise >> 16 & 63) - 32;
    if (d->ngauge > 1) {
        /* a stiff plate on supports at the corners of a rectangle: each carries by the lever rule */
        const typeof(d->gauge[0]) *me = &d->gauge[g->index];
        double x = coordinate(s, AXIS_X), y = coordinate(s, AXIS_Y), far_x = me->x, far_y = me->y;
        int i;

        for (i = 0; i < d->ngauge; i++) {
            if (d->gauge[i].x != me->x) {
                far_x = d->gauge[i].x;
            }
            if (d->gauge[i].y != me->y) {
                far_y = d->gauge[i].y;
            }
        }
        share = (far_x == me->x ? 1 : MAX(0, MIN(1, (far_x - x) / (far_x - me->x)))) *
                (far_y == me->y ? 1 : MAX(0, MIN(1, (far_y - y) / (far_y - me->y))));
    }
    if (height < 0) {
        v += -height * d->gauge_per_mm * share;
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
    g->value = v & 0xffffff;
    g->bit = 0;
    pin_set(s, d->gauge[g->index].data_pin, 0);
}

static void gauge_clock(Gauge *g, int level)
{
    BoardState *s = g->board;
    int data = s->d->gauge[g->index].data_pin;

    if (level <= 0) {
        return;
    }
    if (timer_pending(g->timer)) {
        return;                                 /* nothing ready: the line stays high */
    }
    g->bit++;
    if (g->bit <= 24) {
        pin_set(s, data, g->value >> (24 - g->bit) & 1);
    } else {
        pin_set(s, data, 1);
        timer_mod(g->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / GAUGE_HZ);
    }
}

/* ---- fans ---- */

/*
 * A fan's speed signal is a square wave, two pulses a turn, for as long as the fan runs.  It
 * is driven with pulses of its own (the speed setting), so "runs" is: was driven within the
 * last tenth of a second.
 */
static void fan_tick(void *opaque)
{
    BoardState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    for (i = 0; i < 2; i++) {
        if (s->d->fan[i].tach == NOPIN) {
            continue;
        }
        if (s->fan_high[i] || now - s->fan_on_at[i] < 100 * SCALE_MS) {
            s->fan_tach[i] = !s->fan_tach[i];
            pin_set(s, s->d->fan[i].tach, s->fan_tach[i]);
        }
    }
    timer_mod(s->fan_timer, now + NANOSECONDS_PER_SECOND * 60 / (FAN_RPM * 4));
}

/* ---- accelerometer ---- */

static void accel_slow(Accel *a, bool slow, const char *why);

static int accel_period(Accel *a)
{
    int rate = a->reg[0x2c] & 15;

    return NANOSECONDS_PER_SECOND / 3200 << (15 - MAX(rate, 6));
}

static void accel_sample(void *opaque)
{
    Accel *a = opaque;
    BoardState *s = a->board;
    double dt = accel_period(a) / 1e9, acc[3] = { 0, 0, 9806.65 };
    int16_t *e;
    int i;

    for (i = 0; i < 2; i++) {
        double w = 2 * M_PI * accel_hz[i];

        acc[i] = w * w * (coordinate(s, i) - a->x[i]) - 2 * ACCEL_DAMPING * w * a->v[i];
        a->v[i] += acc[i] * dt;
        a->x[i] += a->v[i] * dt;
    }
    if (a->count == ACCEL_FIFO) {               /* full: the oldest is lost */
        a->head = (a->head + 1) % ACCEL_FIFO;
        a->count--;
        if (++a->unread * dt > 1) {
            accel_slow(a, false, "nobody reads");
        }
    }
    e = a->fifo[(a->head + a->count++) % ACCEL_FIFO];
    for (i = 0; i < 3; i++) {
        int m = s->d->accel.map[i];
        double v = acc[abs(m) - 1] / ACCEL_LSB * (m < 0 ? -1 : 1);

        a->noise = a->noise * 1103515245 + 12345;
        e[i] = lrint(MAX(-4095, MIN(4095, v))) + (int)(a->noise >> 16 & 3) - 1;
    }
    timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + accel_period(a));
}

/*
 * While the accelerometer measures, Klipper on the pad has more to compute than the emulated
 * pad manages in time: shaking the head at up to 133 Hz, every step computed in Python, and
 * 3200 measurements a second coming in (it ends in "Move queue overflow").  So for as long
 * as it measures, time passes slower for all the printer's emulators: NOCRY_ACCEL_SLOW,
 * a factor, 2 unless given; 1 leaves time alone.
 */
static int accel_slow_pct(void)
{
    const char *slow = getenv("NOCRY_ACCEL_SLOW");

    return slow && atof(slow) >= 1 ? atof(slow) * 100 + 0.5 : 200;
}

/*
 * Slow only while somebody measures: from the first measurement taken to the chip being
 * told to stop - or reset, or left alone for a second with its queue running over (Klipper
 * shut down in the middle of it).  Every change is reported (the chip's emulator's stderr).
 */
static void accel_slow(Accel *a, bool slow, const char *why)
{
    if (slow != a->slow) {
        a->slow = slow;
        cpu_clock_set_slow(slow ? accel_slow_pct() : 0);
        fprintf(stderr, "accelerometer: time %s at %.3f s (%s)\n", slow ? "slowed" : "at full speed again",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, why);
    }
}

static uint8_t accel_reg_read(Accel *a, int addr)
{
    switch (addr) {
    case 0x00:
        return 0xe5;
    case 0x32:                                  /* reading a measurement takes it from the queue */
        if (a->count) {
            a->unread = 0;
            accel_slow(a, true, "measuring");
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
    BoardState *s = a->board;
    bool was = a->reg[0x2d] & 8;

    a->reg[addr] = value;
    if (addr == 0x2d && (value & 8) && !was) {  /* measure: from rest, where the belts hold the head */
        a->unread = 0;
        a->x[0] = coordinate(s, AXIS_X);
        a->x[1] = coordinate(s, AXIS_Y);
        a->v[0] = a->v[1] = 0;
        a->head = a->count = 0;
        timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + accel_period(a));
    } else if (addr == 0x2d && !(value & 8)) {
        timer_del(a->timer);
        accel_slow(a, false, "stopped");
    }
}

/* SPI, clock high at rest: the chip puts its bit out on the falling edge, takes one in on the rising */
static bool accel_pin(Accel *a, int pin, int level)
{
    BoardState *s = a->board;
    const BoardDesc *d = s->d;

    if (!a->timer) {
        return false;
    }
    if (pin == d->accel.mosi) {
        a->mosi = level > 0;
    } else if (pin == d->accel.cs) {
        a->selected = level == 0;
        a->nbit = a->nbyte = 0;
        a->out = 0;
    } else if (pin == d->accel.clk) {
        bool clk = level != 0;

        if (clk == a->clk || !a->selected) {
            a->clk = clk;
            return true;
        }
        a->clk = clk;
        if (!clk) {
            pin_set(s, d->accel.miso, a->out >> 7);
            a->out <<= 1;
            return true;
        }
        a->in = a->in << 1 | a->mosi;
        if (++a->nbit < 8) {
            return true;
        }
        a->nbit = 0;
        if (a->nbyte++ == 0) {
            a->addr = a->in & 0x3f;
            a->read = a->in & 0x80;
            a->multi = a->in & 0x40;
        } else {
            if (!a->read) {
                accel_reg_write(a, a->addr, a->in);
            }
            if (a->multi) {
                a->addr = (a->addr + 1) & 0x3f;
            }
        }
        a->out = a->read ? accel_reg_read(a, a->addr) : 0;
    } else {
        return false;
    }
    return true;
}

/* ---- the trace between two boards ---- */

/* the other end is another emulator's: look what it drives the trace to, often */
#define WIRE_NS     (20 * SCALE_US)

static void wire_poll(void *opaque)
{
    BoardState *s = opaque;
    const BoardDesc *d = s->d;
    int far = pin_here(s, d->wire[0]) ? 1 : 0;
    int32_t level = s->w->wire[far];

    if (level != s->wire_seen) {
        s->wire_seen = level;
        pin_set(s, d->wire[!far], level);
    }
    timer_mod(s->wire_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WIRE_NS);
}

/* ---- motion ---- */

static void axis_stop_update(BoardState *s, int axis)
{
    Axis *a = &s->axis[axis];

    pin_set(s, a->stop_pin, coordinate(s, axis) <= a->stop_at ? 0 : 1);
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
    s->w->pos[axis] += up ? 1 : -1;
    if (d->sensorless && axis <= AXIS_Y) {
        double x = coordinate(s, AXIS_X), y = coordinate(s, AXIS_Y);

        if (x < d->travel[0][0] || x > d->travel[0][1] || y < d->travel[1][0] || y > d->travel[1][1]) {
            s->w->pos[axis] -= up ? 1 : -1;     /* against the frame: the motor does not turn */
            driver_stall(&s->driver[a->driver]);
            return;
        }
    }
    axis_stop_update(s, axis);
    if (axis == AXIS_Z) {
        touch_check(s);
    }
}

static void board_pin_out(void *opaque, int chip_pin, int level)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    const BoardDesc *d = s->d;
    int pin = l->index << 8 | chip_pin, i;

    for (i = 0; i < NAXIS; i++) {
        if (pin == s->axis[i].step_pin && level >= 0) {
            axis_step(s, i, level);
            return;
        }
    }
    for (i = 0; i < d->ndriver; i++) {
        if (pin == s->driver[i].tx_pin && s->driver[i].timer) {
            driver_pin(&s->driver[i], level);
            return;
        }
    }
    if (pin == d->touch_control) {
        touch_control(s, level);
        return;
    }
    for (i = 0; i < d->ngauge; i++) {
        if (pin == d->gauge[i].clock_pin && s->gauge[i].timer) {
            gauge_clock(&s->gauge[i], level);
            return;
        }
    }
    if (accel_pin(&s->accel, pin, level)) {
        return;
    }
    if (pin == s->hotend.pin || pin == s->bed.pin) {
        Heater *h = pin == s->hotend.pin ? &s->hotend : &s->bed;

        heater_advance(s, h);
        h->on = level > 0;
        return;
    }
    for (i = 0; i < 4; i++) {
        if (pin == d->fan[i / 2].drive[i % 2]) {
            s->fan_high[i / 2] = level > 0;
            if (level > 0) {
                s->fan_on_at[i / 2] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            return;
        }
    }
    for (i = 0; i < 2; i++) {
        if (pin == d->wire[i]) {                /* what one chip puts on the trace the other reads */
            s->w->wire[i] = level;
            pin_set(s, d->wire[!i], level);
            return;
        }
    }
    qemu_log_mask(LOG_TRACE, "%s: P%c%d %s\n", d->mcu_name[l->index], 'A' + chip_pin / 16, chip_pin % 16,
                  level < 0 ? "released" : level ? "high" : "low");
}

static void board_init(BoardState *s)
{
    const BoardDesc *d = s->d;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    s->room = 24;
    memcpy(s->axis, d->axis, sizeof(s->axis));
    if (s->chip <= 0) {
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
        s->w->temp[0] = s->w->temp[1] = s->room;
        s->w->wire[0] = s->w->wire[1] = -1;
    }
    for (i = 0; i < NAXIS; i++) {
        axis_stop_update(s, i);
    }
    s->hotend = d->hotend;
    s->bed = d->bed;
    s->hotend.temp = s->bed.temp = s->room;
    s->hotend.since = s->bed.since = now;
    for (i = 0; i < d->ndriver; i++) {
        Driver *dr = &s->driver[i];

        dr->board = s;
        dr->tx_pin = d->driver[i].tx_pin;
        dr->rx_pin = d->driver[i].rx_pin;
        dr->diag_pin = d->driver[i].diag_pin;
        dr->version = d->driver[i].version;
        if (!pin_here(s, dr->tx_pin)) {
            continue;
        }
        dr->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, driver_timer, dr);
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
    }
    s->fan_on_at[0] = s->fan_on_at[1] = -NANOSECONDS_PER_SECOND;
    for (i = 0; i < 2; i++) {
        pin_set(s, d->fan[i].tach, 0);
    }
    s->fan_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fan_tick, s);
    timer_mod(s->fan_timer, now + SCALE_MS);
    s->touch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, touch_pulse_end, s);
    touch_update(s);
    if (pin_here(s, d->accel.cs)) {
        s->accel.board = s;
        s->accel.clk = true;
        s->accel.reg[0x2c] = 0x0a;
        s->accel.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, accel_sample, &s->accel);
    }
    for (i = 0; i < d->ngauge; i++) {
        Gauge *g = &s->gauge[i];

        g->board = s;
        g->index = i;
        if (!pin_here(s, d->gauge[i].clock_pin)) {
            continue;
        }
        g->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gauge_ready, g);
        pin_set(s, d->gauge[i].data_pin, 1);
        timer_mod(g->timer, now + NANOSECONDS_PER_SECOND / GAUGE_HZ + i * SCALE_MS);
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
    timer_mod(s->motion_timer, now + MOTION_NS);
}

/*
 * With the instruction count as the clock, the chips take turns: between two timer events
 * each runs for a third of the time and stands still for the rest.  A chip that bit-bangs
 * a stepper driver's serial line makes an edge every 25 us; kept waiting for half of that,
 * the edge is read as belonging to the neighbouring bit and the message is lost (seen as
 * "Unable to write tmc uart ... register GCONF").  This timer does nothing but end the
 * turns often enough: no chip waits longer than about 3 us.
 */
#define TURN_NS     (2 * SCALE_US)

static void board_turn(void *opaque)
{
    BoardState *s = opaque;

    timer_mod(s->turn, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TURN_NS);
}

static void board_reset(void *opaque)
{
    BoardState *s = opaque;
    int i;

    for (i = 0; i < s->d->nmcu; i++) {
        if (s->chip < 0 || i == s->chip) {
            gd32_reset(&s->mcu[i]);
        }
    }
    if (s->accel.timer) {
        timer_del(s->accel.timer);
        s->accel.reg[0x2d] = 0;
        accel_slow(&s->accel, false, "reset");
    }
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
    g_string_append_printf(o, "\"adc_mcu\": %d, \"adc_channel\": %d, \"watts\": %g, \"k_per_watt\": %g, \"joule_per_k\": %g}, ",
                           h->adc_mcu, h->adc_channel, h->watts, h->k_per_watt, h->joule_per_k);
}

/* the description in use, in the form desc=FILE takes */
static char *boards_get_description(Object *obj, Error **errp)
{
    const BoardDesc *d = BOARDS_MACHINE(obj)->d;
    GString *o = g_string_new("{");
    int i;

    if (!d) {
        return g_string_free(o, false);
    }
    g_string_append_printf(o, "\"name\": \"%s\", \"mcus\": [", d->desc);
    for (i = 0; i < d->nmcu; i++) {
        g_string_append_printf(o, "%s{\"name\": \"%s\", \"family\": \"%s\"}", i ? ", " : "", d->mcu_name[i],
                               d->family[i] == GD32_E230 ? "gd32e230" : "gd32f303");
    }
    g_string_append_printf(o, "], \"corexy\": %s, \"sensorless\": %s, \"travel\": [[%g, %g], [%g, %g]], \"start\": [%g, %g, %g], \"axes\": [",
                           d->corexy ? "true" : "false", d->sensorless ? "true" : "false", d->travel[0][0], d->travel[0][1],
                           d->travel[1][0], d->travel[1][1], d->start[0], d->start[1], d->start[2]);
    for (i = 0; i < NAXIS; i++) {
        const Axis *a = &d->axis[i];

        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "step", a->step_pin);
        desc_put_pin(o, "dir", a->dir_pin);
        desc_put_pin(o, "stop", a->stop_pin);
        g_string_append_printf(o, "\"dir_low_is_up\": %s, \"steps_per_mm\": %.6g, \"driver\": %d, \"stop_at\": %g}",
                               a->dir_low_is_up ? "true" : "false", a->steps_per_mm, a->driver, a->stop_at);
    }
    g_string_append(o, "], \"drivers\": [");
    for (i = 0; i < d->ndriver; i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "tx", d->driver[i].tx_pin);
        desc_put_pin(o, "rx", d->driver[i].rx_pin);
        desc_put_pin(o, "diag", d->driver[i].diag_pin);
        g_string_append_printf(o, "\"version\": %d}", d->driver[i].version);
    }
    g_string_append(o, "], ");
    desc_put_heater(o, "hotend", &d->hotend);
    desc_put_heater(o, "bed", &d->bed);
    if (d->chamber_mcu >= 0) {
        g_string_append_printf(o, "\"chamber\": {\"mcu\": %d, \"channel\": %d}, ", d->chamber_mcu, d->chamber_channel);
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
        g_string_append_printf(o, "\"x\": %g, \"y\": %g}", d->gauge[i].x, d->gauge[i].y);
    }
    g_string_append(o, "], \"held_low\": {");
    for (i = 0; i < 4; i++) {
        desc_put_pin(o, (const char *[]){ "0", "1", "2", "3" }[i], d->held_low[i]);
    }
    g_string_append(o, "\"\": 0}, \"fans\": [");
    for (i = 0; i < 2; i++) {
        g_string_append_printf(o, "%s{", i ? ", " : "");
        desc_put_pin(o, "drive0", d->fan[i].drive[0]);
        desc_put_pin(o, "drive1", d->fan[i].drive[1]);
        desc_put_pin(o, "tach", d->fan[i].tach);
        g_string_append(o, "\"\": 0}");
    }
    g_string_append(o, "], \"wire\": {");
    desc_put_pin(o, "0", d->wire[0]);
    desc_put_pin(o, "1", d->wire[1]);
    g_string_append(o, "\"\": 0}, \"accel\": {");
    desc_put_pin(o, "cs", d->accel.cs);
    desc_put_pin(o, "clk", d->accel.clk);
    desc_put_pin(o, "mosi", d->accel.mosi);
    desc_put_pin(o, "miso", d->accel.miso);
    g_string_append_printf(o, "\"map\": [%d, %d, %d]}}", d->accel.map[0], d->accel.map[1], d->accel.map[2]);
    return g_string_free(o, false);
}

static int desc_pin(const QDict *o, const char *key)
{
    const char *v = o ? qdict_get_try_str(o, key) : NULL;
    int mcu, n;
    char port;

    if (!v) {
        return NOPIN;
    }
    if (sscanf(v, "%d:P%c%d", &mcu, &port, &n) != 3 || mcu < 0 || mcu >= NMCU || port < 'A' || port > 'G' || n < 0 || n > 15) {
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
                d->mcu_name[d->nmcu] = g_strdup(qdict_get_try_str(sub, "name") ?: "mcu");
                d->family[d->nmcu++] = g_strcmp0(qdict_get_try_str(sub, "family"), "gd32e230") ? GD32_F303 : GD32_E230;
            }
        }
    }
    if (!d->nmcu) {
        error_report("desc: %s names no chip (\"mcus\")", path);
        exit(1);
    }
    d->corexy = qdict_get_try_bool(o, "corexy", false);
    d->sensorless = qdict_get_try_bool(o, "sensorless", false);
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
    for (i = 0; i < NAXIS; i++) {
        d->axis[i] = (Axis){ NOPIN, NOPIN, false, 80, -1, NOPIN, 0 };
    }
    l = qdict_get_qlist(o, "axes");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < NAXIS) {
                d->axis[i++] = (Axis){ desc_pin(sub, "step"), desc_pin(sub, "dir"), qdict_get_try_bool(sub, "dir_low_is_up", false),
                                       desc_num(sub, "steps_per_mm", 80), desc_num(sub, "driver", -1), desc_pin(sub, "stop"),
                                       desc_num(sub, "stop_at", 0) };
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
                d->driver[d->ndriver++].version = desc_num(sub, "version", 0x21);
            }
        }
    }
    desc_heater(qdict_get_qdict(o, "hotend"), &d->hotend, &ke_desc.hotend);
    desc_heater(qdict_get_qdict(o, "bed"), &d->bed, &ke_desc.bed);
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
                d->gauge[d->ngauge].clock_pin = desc_pin(sub, "clock");
                d->gauge[d->ngauge].data_pin = desc_pin(sub, "data");
                d->gauge[d->ngauge].x = desc_num(sub, "x", 0);
                d->gauge[d->ngauge++].y = desc_num(sub, "y", 0);
            }
        }
    }
    sub = qdict_get_qdict(o, "held_low");
    for (i = 0; i < 4; i++) {
        d->held_low[i] = desc_pin(sub, (const char *[]){ "0", "1", "2", "3" }[i]);
    }
    for (i = 0; i < 2; i++) {
        d->fan[i].drive[0] = d->fan[i].drive[1] = d->fan[i].tach = NOPIN;
    }
    l = qdict_get_qlist(o, "fans");
    i = 0;
    if (l) {
        QLIST_FOREACH_ENTRY(l, e) {
            sub = qobject_to(QDict, qlist_entry_obj(e));
            if (sub && i < 2) {
                d->fan[i].drive[0] = desc_pin(sub, "drive0");
                d->fan[i].drive[1] = desc_pin(sub, "drive1");
                d->fan[i++].tach = desc_pin(sub, "tach");
            }
        }
    }
    sub = qdict_get_qdict(o, "wire");
    d->wire[0] = desc_pin(sub, "0");
    d->wire[1] = desc_pin(sub, "1");
    sub = qdict_get_qdict(o, "accel");
    d->accel.cs = desc_pin(sub, "cs");
    d->accel.clk = desc_pin(sub, "clk");
    d->accel.mosi = desc_pin(sub, "mosi");
    d->accel.miso = desc_pin(sub, "miso");
    for (i = 0; i < 3; i++) {
        d->accel.map[i] = desc_item(sub ? qdict_get_qlist(sub, "map") : NULL, i, i + 1);
    }
    return d;
}

static void boards_init(MachineState *machine)
{
    BoardState *s = BOARDS_MACHINE(machine);
    const BoardDesc *d = BOARDS_MACHINE_GET_CLASS(machine)->desc;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    int nserial = 0;

    if (d->from_file) {
        d = desc_load(s->desc_path);
    }
    s->d = d;
    if (s->chip >= d->nmcu) {
        error_report("chip: this printer has chips 0 to %d", d->nmcu - 1);
        exit(1);
    }
    s->w = &s->own_world;
    if (s->world_path) {
        int fd = open(s->world_path, O_RDWR | O_CREAT, 0600);

        if (fd < 0 || ftruncate(fd, sizeof(World)) < 0 ||
            (s->w = mmap(NULL, sizeof(World), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
            error_report("world: cannot share %s", s->world_path);
            exit(1);
        }
        close(fd);
    }
    if (machine->kernel_filename && !s->fw[MAX(s->chip, 0)]) {
        s->fw[MAX(s->chip, 0)] = g_strdup(machine->kernel_filename);
    }
    for (i = 0; i < d->nmcu; i++) {
        if (s->chip >= 0 && i != s->chip) {
            continue;
        }
        s->link[i] = (McuLink){ s, i };
        s->mcu[i].board = &s->link[i];
        s->mcu[i].pin_out = board_pin_out;
        s->mcu[i].adc_read = board_adc_read;
        gd32_init(&s->mcu[i], OBJECT(machine), d->mcu_name[i], d->family[i], serial_hd(nserial++));
        if (s->fw[i]) {
            gd32_load_app(&s->mcu[i], s->fw[i]);
        }
        armv7m_load_kernel(s->mcu[i].armv7m.cpu, NULL, 0, 0);
    }
    board_init(s);
    qemu_register_reset(board_reset, s);
    if (nserial > 1) {
        s->turn = timer_new_ns(QEMU_CLOCK_VIRTUAL, board_turn, s);
        timer_mod(s->turn, now + TURN_NS);
    }
    if (s->chip >= 0 && d->wire[0] != NOPIN && (pin_here(s, d->wire[0]) || pin_here(s, d->wire[1]))) {
        s->wire_seen = -1;
        s->wire_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wire_poll, s);
        timer_mod(s->wire_timer, now + WIRE_NS);
    }
    if (serial_hd(nserial)) {
        qemu_chr_fe_init(&s->motion, serial_hd(nserial), &error_fatal);
        s->motion_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, motion_report, s);
        timer_mod(s->motion_timer, now + MOTION_NS);
    }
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
    if (pin_here(s, s->axis[AXIS_X].stop_pin)) {
        g_string_append_printf(out, " x_stop=%d y_stop=%d", !pin_get(s, s->axis[AXIS_X].stop_pin),
                               !pin_get(s, s->axis[AXIS_Y].stop_pin));
    }
    for (i = 0; i < d->ndriver; i++) {
        if (pin_here(s, s->driver[i].diag_pin)) {
            g_string_append_printf(out, " stall%d=%d", i, pin_get(s, s->driver[i].diag_pin));
        }
    }
    if (d->touch_signal != NOPIN) {
        g_string_append_printf(out, " touch=%s%s", s->touch_down ? "down" : "up", s->touch_hit ? ",hit" : "");
    }
    for (i = 0; i < d->ngauge; i++) {
        g_string_append_printf(out, " gauge%s=%d", d->ngauge > 1 ? (const char *[]){ "0", "1", "2", "3" }[i] : "",
                               (int)(s->gauge[i].value ^ 0x800000) - 0x800000);
    }
    return g_string_free(out, false);
}

#define FW_PROPERTY(name, index)                                                \
    static char *boards_get_##name(Object *obj, Error **errp)                   \
    {                                                                           \
        return g_strdup(BOARDS_MACHINE(obj)->fw[index]);                        \
    }                                                                           \
    static void boards_set_##name(Object *obj, const char *value, Error **errp) \
    {                                                                           \
        g_free(BOARDS_MACHINE(obj)->fw[index]);                                 \
        BOARDS_MACHINE(obj)->fw[index] = g_strdup(value);                       \
    }
FW_PROPERTY(mcu, 0)
FW_PROPERTY(nozzle, 1)
FW_PROPERTY(bed, 2)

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

static void boards_instance_init(Object *obj)
{
    BOARDS_MACHINE(obj)->chip = -1;
}

static void boards_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };
    MachineClass *mc = MACHINE_CLASS(oc);
    const BoardDesc *d = data;

    if (!d) {
        return;                                 /* the abstract parent */
    }
    BOARDS_MACHINE_CLASS(oc)->desc = d;
    mc->desc = d->desc;
    mc->init = boards_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->default_cpus = mc->min_cpus = 1;
    mc->max_cpus = d->nmcu;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "state", boards_get_state, NULL);
    object_class_property_set_description(oc, "state", "Positions, temperatures and switches of the simulated printer");
    object_class_property_add_str(oc, "description", boards_get_description, NULL);
    object_class_property_set_description(oc, "description", "The printer's description in use, in the form desc=FILE takes");
    if (d->from_file) {
        object_class_property_add_str(oc, "desc", boards_get_desc, boards_set_desc);
        object_class_property_set_description(oc, "desc", "The file that describes the printer (tools/printer-desc.py)");
    }
    object_class_property_add_str(oc, "mcu-fw", boards_get_mcu, boards_set_mcu);
    object_class_property_set_description(oc, "mcu-fw", "Firmware of the mainboard's chip (mcu0_*.bin); -kernel does the same");
    if (d->nmcu > 1) {
        object_class_property_add(oc, "chip", "int", boards_get_chip, boards_set_chip, NULL, NULL);
        object_class_property_set_description(oc, "chip", "Run only this chip of the printer (0: mainboard, 1: tool head, "
                                              "2: bed) and share the printer with the emulators of the others (world)");
        object_class_property_add_str(oc, "world", boards_get_world, boards_set_world);
        object_class_property_set_description(oc, "world", "A file through which the emulators of one printer's chips "
                                              "share where its axes are and how warm it is");
        object_class_property_add_str(oc, "nozzle-fw", boards_get_nozzle, boards_set_nozzle);
        object_class_property_set_description(oc, "nozzle-fw", "Firmware of the tool head's chip (noz0_*.bin)");
        object_class_property_add_str(oc, "bed-fw", boards_get_bed, boards_set_bed);
        object_class_property_set_description(oc, "bed-fw", "Firmware of the bed's chip (bed0_*.bin)");
    }
}

static const TypeInfo boards_types[] = {
    {
        .name = TYPE_BOARDS_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(BoardState),
        .instance_init = boards_instance_init,
        .class_size = sizeof(BoardsClass),
    }, {
        .name = MACHINE_TYPE_NAME("ke-mainboard"),
        .parent = TYPE_BOARDS_MACHINE,
        .class_init = boards_class_init,
        .class_data = &ke_desc,
        .interfaces = arm_machine_interfaces,
    }, {
        .name = MACHINE_TYPE_NAME("k1-boards"),
        .parent = TYPE_BOARDS_MACHINE,
        .class_init = boards_class_init,
        .class_data = &k1_desc,
        .interfaces = arm_machine_interfaces,
    }, {
        .name = MACHINE_TYPE_NAME("printer-boards"),
        .parent = TYPE_BOARDS_MACHINE,
        .class_init = boards_class_init,
        .class_data = &file_desc,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(boards_types)
