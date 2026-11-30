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
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "system/cpu-timers.h"
#include "qapi/visitor.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qjson.h"
#include "qemu/sockets.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "gd32f303.h"
#include "gd32h737.h"
#include <math.h>

#define TYPE_BOARDS_MACHINE MACHINE_TYPE_NAME("printer-boards")
OBJECT_DECLARE_SIMPLE_TYPE(BoardState, BOARDS_MACHINE)

#define NMCU            3
#define NDRIVER         4
#define NFAN            3           /* the hot end's, the model's, and (the Hi) a second on the model fan's drive */
#define NGAUGE          4
#define NLED            2
#define NACCEL          2           /* the Hi: one on the tool head, one on the bed */
#define LED_MAX         64          /* lights in a strip, at most */
#define NHOTEND_MORE    3           /* hot ends besides the first (the K3 has four, one in the head and three in a rack) */
#define NI2C            2
#define NLEVEL          16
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
} Axis;

typedef struct Heater {
    int pin;
    int adc_mcu, adc_channel;       /* where its thermistor is read */
    double watts, k_per_watt, joule_per_k;      /* power, thermal resistance to the room, heat capacity */
    double temp;
    bool on;
    int64_t since;                  /* virtual time of 'temp' */
} Heater;

typedef struct AccelDesc {          /* an accelerometer on four pins of a chip, or cs NOPIN */
    int cs, clk, mosi, miso;
    bool lis2dw;                    /* an LIS2DW12 (the Hi's); else an ADXL345 (the K1's) */
    int map[3];                     /* which of the printer's axes the chip's x, y, z measure: 1..3, minus: reversed */
    /*
     * What shakes it: the printer's travel in X, in Y.  On the tool head of a printer whose
     * head goes both ways (the K1) both; where the bed is what travels in Y (the Hi), the
     * one on the tool head feels X only and the one screwed under the bed Y only.
     */
    bool feels[2];
} AccelDesc;

typedef struct BoardDesc {
    const char *desc;
    int nmcu;
    const char *mcu_name[NMCU];
    const char *behind[NMCU];           /* RS-485 boards on the chip's second serial port, as t113_rs485.c describes them; or NULL */
    GD32Family family[NMCU];
    /*
     * CoreXY: the X and Y entries are the two belt motors, A = x + y and B = x - y.
     * Sensorless: no end switches; a motor that is driven against the end of its travel
     * stalls and its driver says so on its DIAG pin.
     */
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
    Heater hotend_more[NHOTEND_MORE];   /* further hot ends, each with a heater and a thermistor of its own */
    int nhotend_more;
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
    struct {
        int drive[2];               /* the pins that switch it on (either), NOPIN: none */
        bool drive_low;             /* it runs while its pin is low (the Hi's model fan: "!PA11") */
        int tach;                   /* its speed signal: two pulses a turn */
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
    double cutter_end;              /* with the lever at the low end: where X meets the frame at the high end */
    /* the silicone strip the nozzle is wiped on, fixed to the frame at the nozzle's height: the
       nozzle sensor feels it, most on the strip's middle line (wiper_y), nothing wiper_reach away */
    double wiper_x[2], wiper_y, wiper_reach, wiper_counts;
    double bed_size[2];             /* the bed's size, mm */
    struct {                        /* thermistors that only feel the room, or mcu -1 */
        int mcu, channel;
    } extra_adc[4];
    struct {                        /* a probe that is a switch: closed with the nozzle at z and lower; or pin NOPIN */
        int pin;
        bool invert;                /* low when closed */
        double z;
    } probe;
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
    /* a CS1237's: */
    bool ready;                     /* a conversion waits to be read */
    int64_t last_clock;
    int from_chip;                  /* what the chip drives the data line to while it is its output */
    uint8_t command, shift, config; /* the register access under way; the configuration register */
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
    uint8_t reg[0x40];
    int16_t fifo[ACCEL_FIFO][3], cur[3];
    int head, count;
    double x[2], v[2];              /* where the mass is and how fast, mm and mm/s */
    unsigned noise;
    bool slow;                      /* time is slowed for it */
    int unread;                     /* measurements lost in a row because nobody takes them */
    /* an LIS2DW's: */
    bool on;                        /* it measures into its queue */
    bool lost, fresh;               /* the queue ran over; a measurement nobody has fetched */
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
    /* what the light strips were last told: three or four bytes a light, as sent */
    int32_t led_bytes[NLED];
    uint8_t led[NLED][LED_MAX * 4];
    int32_t lag_us[NMCU];           /* how far each chip's emulator is behind the time it should keep */
    uint32_t lag_seq[NMCU];         /* counts its reports of that: a chip that stops counting is gone */
    int32_t lag_pct;                /* the factor by which time is slowed for the one furthest behind */
    int32_t notify_port[NMCU];      /* where each chip's emulator listens for "look", if they tell each other by UDP */
    double temp_more[NHOTEND_MORE]; /* the further hot ends; in heat_on, therm_open and heater_dead they are bits 2 and up */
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

    Accel accel[NACCEL];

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

static void board_notify(BoardState *s, int pin);
static void probe_update(BoardState *s);
static bool i2c_pin(I2cDev *d, int pin, int level);

static void board_slow(BoardState *s, int reason, bool on, const char *why);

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
static double nozzle_height(BoardState *s)
{
    World *w = s->w;
    double z = coordinate(s, AXIS_Z);

    if (w->bed_tilt[0] || w->bed_tilt[1] || w->bed_bow) {
        double u = coordinate(s, AXIS_X) / (s->d->bed_size[0] / 2) - 1, v = coordinate(s, AXIS_Y) / (s->d->bed_size[1] / 2) - 1;

        z -= w->bed_tilt[0] * u + w->bed_tilt[1] * v + w->bed_bow * (1 - (u * u + v * v) / 2);
    }
    return z;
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
    h->temp = settle + (h->temp - settle) * exp(-dt / (h->k_per_watt * h->joule_per_k));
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
    int i;

    for (i = 0; i < 2 + s->d->nhotend_more; i++) {
        Heater *h = heater_at(s, i);

        if (h->adc_mcu == l->index && h->adc_channel == channel) {
            if (s->w->therm_open >> i & 1) {
                return 4095;                    /* unplugged: only the pull-up is left */
            }
            heater_advance(s, h);
            return thermistor_adc(h->temp);
        }
    }
    for (i = 0; i < 4; i++) {
        if (s->d->extra_adc[i].mcu == l->index && s->d->extra_adc[i].channel == channel) {
            heater_advance(s, &s->bed);
            return thermistor_adc(s->room + (s->bed.temp - s->room) * 0.1);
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
    }
    g->value = v & 0xffffff;
    g->bit = 0;
    pin_set(s, d->gauge[g->index].data_pin, 0);
}

/*
 * A CS1237 (the Hi's nozzle sensor, read by the tool head's chip for Creality's prtouch_v3;
 * ~/nocry-work/src/hi-prtouch-v3.md has what the firmware does with it, pulse by pulse).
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

    for (i = 0; i < NFAN; i++) {
        if (s->d->fan[i].tach == NOPIN) {
            continue;
        }
        if (!pin_here(s, s->d->fan[i].tach)) {
            continue;
        }
        if ((s->fan_high[i] || now - s->fan_on_at[i] < 100 * SCALE_MS) && !(s->w->fan_blocked >> i & 1)) {
            s->fan_tach[i] = !s->fan_tach[i];
            pin_set(s, s->d->fan[i].tach, s->fan_tach[i]);
            qatomic_or(&s->w->fan_run, 1 << i);
        } else {
            qatomic_and(&s->w->fan_run, ~(1 << i));
        }
    }
    timer_mod(s->fan_timer, now + NANOSECONDS_PER_SECOND * 60 / (FAN_RPM * 4));
}

/* ---- accelerometers ---- */

static void accel_slow(Accel *a, bool slow, const char *why);

/* nanoseconds from one measurement to the next; 0: it does not measure by itself */
static int accel_period(Accel *a)
{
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
    bool lis = a->d->lis2dw;
    double lsb = lis ? LIS_LSB_2G * (1 << (a->reg[LIS_CTRL6] >> 4 & 3)) : ACCEL_LSB;
    int top = lis ? 8191 : 4095, i;

    for (i = 0; i < 3; i++) {
        int m = a->d->map[i], n;

        a->noise = a->noise * 1103515245 + 12345;
        n = lrint(acc[abs(m) - 1] / lsb * (m < 0 ? -1 : 1)) + (int)(a->noise >> 16 & 3) - 1;
        n = MAX(-top, MIN(top, n));
        e[i] = lis ? n * 4 : n;                 /* the LIS2DW's 14 bits are the top ones of 16 */
    }
}

/* measuring starts: from rest, where the belts hold the head and the bed */
static void accel_start(Accel *a)
{
    BoardState *s = a->board;

    a->unread = 0;
    a->x[0] = coordinate(s, AXIS_X);
    a->x[1] = coordinate(s, AXIS_Y);
    a->v[0] = a->v[1] = 0;
    a->head = a->count = 0;
    a->lost = false;
    timer_mod(a->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + accel_period(a));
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
        acc[i] = w * w * (coordinate(s, i) - a->x[i]) - 2 * ACCEL_DAMPING * w * a->v[i];
        a->v[i] += acc[i] * dt;
        a->x[i] += a->v[i] * dt;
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
 * NOCRY_BUSY_SLOW is the factor for the first, NOCRY_PROBE_SLOW for the second; 1, and
 * neither given, leaves time alone.  Both were needed (2 and 3) until the SoC's emulator got
 * its indexed TLB lookup; they stay for slower computers.  With both at once the larger counts.  Every
 * change is reported on the emulator's stderr.
 */
static int slow_factor_pct(const char *name, int otherwise)
{
    const char *env = getenv(name);

    return env && atof(env) >= 1 ? atof(env) * 100 + 0.5 : otherwise;
}

/* the largest of the factors anything asks for is the one in force, for all of the printer's emulators */
static int board_slow_apply(BoardState *s)
{
    int32_t now = qatomic_read(&s->w->slow);
    int pct = MAX(now & SLOW_ACCEL_ANY ? slow_factor_pct("NOCRY_BUSY_SLOW", 100) : 0,
                  now & SLOW_PROBE ? slow_factor_pct("NOCRY_PROBE_SLOW", 100) : 0);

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
 * Keeping the chips' emulators together.  Each keeps to the host's time by itself, and on a
 * busy host one falls behind - the tool head's first, it computes all the time - and then
 * runs to catch up.  Klipper, which reckons each chip's clock from the SoC's, sees that
 * chip's clock bend, and a print ends in "Internal error in MCU 'nozzle_mcu' stepcompress"
 * (a step before the last one).  So every chip's emulator says each millisecond how far
 * behind it is, and the first chip's slows time for all of the printer's emulators, the
 * SoC's too, by as much as the one furthest behind needs: while one is more than 1.5 ms
 * behind, 3 % slower every millisecond, at most NOCRY_LAG_SLOW times (20; 1: never); once
 * all are within half a millisecond, 2 % faster every millisecond.  Klipper sees none of
 * it: all its clocks slow as one.
 *   The factor must be free to go as high as it takes.  With at most 4 and a host busier
 * than that could make up for, a chip was 1.9 s behind when the host had time again - and
 * ran to catch up, which bent its clock just as falling behind does.
 */
#define LAG_TICK_NS     SCALE_MS
#define LAG_FREE_US     1500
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
    if (s->chip == 0) {
        int max_pct = slow_factor_pct("NOCRY_LAG_SLOW", 2000), worst = 0, worst_chip = 0, want, cur = MAX(w->lag_pct, 100);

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
    timer_mod(s->lag_timer, now + LAG_TICK_NS);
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

static uint8_t accel_reg_read(Accel *a, int addr)
{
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
static bool accel_pin(Accel *a, int pin, int level)
{
    BoardState *s = a->board;
    const AccelDesc *d = a->d;
    int top = d && d->lis2dw ? 0x7f : 0x3f;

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
        if (a->nbyte++ == 0) {
            a->addr = a->in & top;
            a->read = a->in & 0x80;
            a->multi = d->lis2dw ? a->reg[LIS_CTRL2] & 4 : a->in & 0x40;
        } else {
            if (!a->read) {
                accel_reg_write(a, a->addr, a->in);
            }
            if (a->multi) {
                a->addr = (a->addr + 1) & top;
            }
        }
        a->out = a->read ? accel_reg_read(a, a->addr) : 0;
    } else {
        return false;
    }
    return true;
}

/* ---- what one emulator of the printer tells another ---- */

/*
 * How the emulators of one printer tell each other: a named pipe of each beside the shared
 * file, or - where there are no such pipes (Windows), or with NOCRY_NOTIFY=port to try that
 * way elsewhere - a UDP port of each on this computer, its number in the shared file.
 */
static bool notify_by_port(void)
{
#ifdef _WIN32
    return true;
#else
    static int by_port = -1;

    if (by_port < 0) {
        by_port = g_strcmp0(getenv("NOCRY_NOTIFY"), "port") == 0;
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
    {
        int i;

        for (i = 0; i < 4; i++) {               /* a switch is held low by the filament in it */
            pin_set(s, d->held_low[i], w->filament_out >> i & 1);
        }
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

/* ---- a probe that is a switch ---- */

static void probe_update(BoardState *s)
{
    if (s->d->probe.pin != NOPIN) {
        pin_set(s, s->d->probe.pin, !!s->w->probe_hit ^ s->d->probe.invert);
    }
}

static void probe_check(BoardState *s)
{
    int hit = nozzle_height(s) <= s->d->probe.z;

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

    pin_set(s, a->stop_pin, (coordinate(s, axis) <= a->stop_at) == a->stop_high);
}

/*
 * The filament cutter's lever stands at the end of X.  The Hi finds it with its closed-loop X
 * motor: the drive says "stalled" on a line of its own (high) when the carriage is held up,
 * and Creality's MOTOR_CHECK_CUT_POS (~/nocry-work/src/hi-cut-pos.md) goes at it from X 250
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
         * at the other end, where the carriage meets the frame: held up at either.
         */
        bool held = d->cutter_below ? x <= d->cutter_at || x >= d->cutter_end : x >= d->cutter_at;

        pin_set(s, d->cutter_pin, held);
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
            if (a->driver >= 0) {               /* (a motor the chip drives itself has no driver to say so) */
                driver_stall(&s->driver[a->driver]);
            }
            return;
        }
    }
    axis_stop_update(s, axis);
    if (axis == AXIS_X) {
        cutter_update(s);
    }
    if (axis == AXIS_Z) {
        zlimit_update(s);
        touch_check(s);
        probe_check(s);
    }
}

static void board_pin_out(void *opaque, int chip_pin, int level)
{
    McuLink *l = opaque;
    BoardState *s = l->board;
    const BoardDesc *d = s->d;
    int pin = l->index << 8 | chip_pin, i, k;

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
        h->on = level > 0;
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
            s->w->wire[i] = level;
            pin_set(s, d->wire[!i], level);
            board_notify(s, d->wire[!i]);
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
        memset(s->w->led_bytes, 0, sizeof(s->w->led_bytes));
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
    s->touch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, touch_pulse_end, s);
    touch_update(s);
    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        a->board = s;
        a->d = &d->accel[i];
        if (!pin_here(s, a->d->cs)) {
            continue;
        }
        a->clk = true;
        a->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, accel_sample, a);
        if (a->d->lis2dw) {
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

static void board_reset(void *opaque)
{
    BoardState *s = opaque;
    int i;

    gd32_reset(&s->mcu[s->chip]);
    for (i = 0; i < NACCEL; i++) {              /* the chip that reads it starts over: nothing is being measured */
        Accel *a = &s->accel[i];

        if (!a->timer) {
            continue;
        }
        if (a->d->lis2dw) {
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
    int i, k;

    if (!d) {
        return g_string_free(o, false);
    }
    g_string_append_printf(o, "\"name\": \"%s\", \"mcus\": [", d->desc);
    for (i = 0; i < d->nmcu; i++) {
        g_string_append_printf(o, "%s{\"name\": \"%s\", \"family\": \"%s\"}", i ? ", " : "", d->mcu_name[i],
                               d->family[i] == GD32_E230 ? "gd32e230" : d->family[i] == GD32_H737 ? "gd32h737" : "gd32f303");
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
        g_string_append_printf(o, "\"dir_low_is_up\": %s, \"steps_per_mm\": %.6g, \"driver\": %d, \"stop_at\": %g, "
                               "\"stop_high\": %s}",
                               a->dir_low_is_up ? "true" : "false", a->steps_per_mm, a->driver, a->stop_at,
                               a->stop_high ? "true" : "false");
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
    for (i = 0; i < NFAN; i++) {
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
    g_string_append(o, "\"\": 0}, \"accels\": [");
    for (i = k = 0; i < NACCEL; i++) {
        const AccelDesc *a = &d->accel[i];

        if (a->cs == NOPIN) {
            continue;
        }
        g_string_append_printf(o, "%s{\"type\": \"%s\", ", k++ ? ", " : "", a->lis2dw ? "lis2dw" : "adxl345");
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
    for (i = 0; i < 3; i++) {
        int m = desc_item(qdict_get_qlist(o, "map"), i, i + 1);

        a->map[i] = abs(m) >= 1 && abs(m) <= 3 ? m : i + 1;
    }
    a->feels[0] = strchr(feels, 'x');
    a->feels[1] = strchr(feels, 'y');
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
                d->family[d->nmcu++] = !g_strcmp0(qdict_get_try_str(sub, "family"), "gd32e230") ? GD32_E230 :
                                       !g_strcmp0(qdict_get_try_str(sub, "family"), "gd32h737") ? GD32_H737 : GD32_F303;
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
                                       desc_num(sub, "stop_at", 0), qdict_get_try_bool(sub, "stop_high", false) };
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
    desc_heater(qdict_get_qdict(o, "hotend"), &d->hotend, &hotend_default);
    desc_heater(qdict_get_qdict(o, "bed"), &d->bed, &bed_default);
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
    sub = qdict_get_qdict(o, "wiper");
    d->wiper_x[0] = desc_num(sub, "x0", 0);
    d->wiper_x[1] = desc_num(sub, "x1", 0);
    d->wiper_y = desc_num(sub, "y", 0);
    d->wiper_reach = desc_num(sub, "reach", 0);
    d->wiper_counts = desc_num(sub, "counts", 0);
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
    sub = qdict_get_qdict(o, "probe");
    d->probe.pin = desc_pin(sub, "pin");
    d->probe.invert = sub && qdict_get_try_bool(sub, "invert", false);
    d->probe.z = desc_num(sub, "z", 2);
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
    return d;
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
    gd32_init(mcu, OBJECT(machine), d->mcu_name[s->chip], d->family[s->chip], serial_hd(0));
    if (d->behind[s->chip]) {
        /* RS-485 boards on this chip's second serial port (the K2's extruder drive) */
        char *bad = NULL;

        if (!gd32_behind(mcu, d->behind[s->chip], &bad)) {
            error_report("desc: chip \"%s\": \"behind\": not understood: %s", d->mcu_name[s->chip], bad ?: "");
            exit(1);
        }
    }
    if (machine->kernel_filename) {
        gd32_load_app(mcu, machine->kernel_filename);
    }
    gd32_line_rate(mcu, s->line_rate);
    if (s->bootloader) {
        /* Creality's firmware files are named by what the boot loader says: board-firmware.bin */
        g_autofree char *base = g_path_get_basename(machine->kernel_filename ?: "");

        gd32_boot_loader(mcu, base);
    }
    armv7m_load_kernel(mcu->armv7m.cpu, NULL, 0, 0);
    board_init(s);
    qemu_register_reset(board_reset, s);
    s->wire_seen = -1;
    s->notify_fd = -1;
    for (i = 0; i < NMCU; i++) {
        s->peer_fd[i] = -1;
    }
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
    return g_string_free(out, false);
}


/*
 * What the person at the printer does to it, while it runs: words "name=value" with spaces
 * between.  filament0=out|in (the first filament switch, 1 the second ...), fan0=blocked|ok,
 * hotend_sensor=open|ok and bed_sensor (the thermistor unplugged), hotend_heater=dead|ok and
 * bed_heater, bed_tilt_x= bed_tilt_y= bed_bow= (mm: the bed higher at the right, at the back,
 * in the middle).  Given to any of the printer's emulators; all of them hear of it.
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
        } else if (!strcmp(words[i], "bed_tilt_x")) {
            w->bed_tilt[0] = g_ascii_strtod(v, NULL);
        } else if (!strcmp(words[i], "bed_tilt_y")) {
            w->bed_tilt[1] = g_ascii_strtod(v, NULL);
        } else if (!strcmp(words[i], "bed_bow")) {
            w->bed_bow = g_ascii_strtod(v, NULL);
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
    g_string_append_printf(o, "\"x\": %.3f, \"y\": %.3f, \"z\": %.3f, \"e\": %.3f, \"hotend\": %.1f, \"bed\": %.1f, "
                           "\"heating\": [%d, %d], \"slow\": %.2f, \"slow_for\": \"%s%s%s\", \"behind_ms\": [",
                           coordinate(s, AXIS_X), coordinate(s, AXIS_Y), coordinate(s, AXIS_Z), coordinate(s, AXIS_E),
                           s->hotend.temp, s->bed.temp, w->heat_on & 1, w->heat_on >> 1 & 1,
                           MAX(cpu_clock_slow_pct, 100) / 100.0, w->slow & SLOW_ACCEL_ANY ? "accelerometer " : "",
                           w->slow & SLOW_PROBE ? "probe " : "", w->lag_pct > 100 ? "busy host" : "");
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
        if (d->held_low[i] != NOPIN) {
            g_string_append_printf(o, "%s%s", n++ ? ", " : "", w->filament_out >> i & 1 ? "false" : "true");
        }
    }
    g_string_append_printf(o, "], \"sensors_open\": [%s, %s], \"heaters_dead\": [%s, %s], "
                           "\"bed_shape\": {\"tilt_x\": %g, \"tilt_y\": %g, \"bow\": %g}",
                           w->therm_open & 1 ? "true" : "false", w->therm_open & 2 ? "true" : "false",
                           w->heater_dead & 1 ? "true" : "false", w->heater_dead & 2 ? "true" : "false",
                           w->bed_tilt[0], w->bed_tilt[1], w->bed_bow);
    if (d->touch_signal != NOPIN) {
        g_string_append_printf(o, ", \"touch\": {\"out\": %s, \"pushed\": %s}", w->touch_down ? "true" : "false",
                               w->touch_hit ? "true" : "false");
    }
    if (d->probe.pin != NOPIN) {
        g_string_append_printf(o, ", \"probe\": %s", w->probe_hit ? "true" : "false");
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
