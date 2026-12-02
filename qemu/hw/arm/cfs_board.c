/*
 * The board of Creality's first CFS box (cfs0: four spools, on the RS-485 line of the Hi and the
 * K2 family) on its chip's pins, for the unit frame (unit_frame.c, board=cfs).  The model of the
 * same box - a box that answers the bus as its program would - is creality_cfs.c; here the box's
 * own program answers, and this file is the world it runs in.
 *
 * desc: the box, in the model's words where they mean the same:
 *   unit NUMBER VERSION          the chip's number and the 25 characters the loader says (cfs0_050_G30-...)
 *   selfstart SECONDS            (the frame's) the loader starts the program by itself so long after power-on
 *   serial TEXT                  the box's serial number (19 characters), put into its EEPROM when that is new
 *   slot LETTER spool|none [card|RECORD] [PERCENT]
 *                                what is at slot A..D's inlet; "card": its spool carries a blank MIFARE
 *                                Classic card; RECORD (the 40 characters of the model's "slot" line): a
 *                                Creality tag with it (unit_bus.c, creality_tag_*); how much is on the spool
 *   path MM                      from the box's hub to the tool head's filament switch (the model's tube)
 *   climate RH CELSIUS           what the humidity sensor reads
 *   at LETTER TIP [TAIL]         (store) where a slot's filament ends
 *   left LETTER MM               (store) what is on a slot's spool
 * control: cfs1a=out, =in, =empty, =jam, =ok (the frame: cfs1=off, =on); the launcher says cfsNa=...
 *
 * The pins, from the program (cfs0_000_152; ~/scribbler-work/src/cfs.md 3.4 and units-firmware-rs485.md
 * 1.2, its decompiled code) - and what of it was SEEN in the emulator is said in units-firmware-build.md:
 *   feed motors   AT8236 bridges on plain pins: slot 0 PD2 / PD3, 1 PD0 / PD1, 2 PD14 / PD15, 3 PD12 /
 *                 PD13; (1, 0) direction 0, (0, 1) direction 1, (1, 1) stop
 *   current sense ADC1 inputs 15, 10, 1, 0: the program takes a motor as blocked when five readings
 *                 differ by less than 0.05 V (a turning brushed motor's current ripples), and tightens
 *                 a spool by keeping the mean between 0.1 V below and 0.2 V above its first one
 *   hub motor     MS3791 brushless driver: TIMER0 CH2 (PE13) at 20 kHz, the pulse (255 - speed) / 255 of
 *                 the period (a low-active input); PE3 direction (1 forward); PE4 brake (0 run); FG tacho
 *                 PE11, 6 pulses a turn, counted for 40 ms: rps = pulses * 1000 / 40 / 6; speed 255 asks
 *                 for 50 rps
 *   odometer      MT6826S on bit-banged SPI: CS PB12, SCK PB13, MISO PB14, MOSI PB15; command nibble 3
 *                 read, 6 write, 12-bit address; the angle (15 bits) in registers 3 and 4; 0.00078864 mm
 *                 a count (25.84 mm a turn of its wheel), counting down as filament goes out
 *   inlets        PD7, PD6, PD5, PD4 (slots 0..3): low = filament
 *   hub entries   light barriers PE10, PE9, PE8, PE7: low = filament
 *   buffer        PD8 low = full, PD9 low = empty
 *   tag readers   FM175xx (MFRC522 register set) at 0x28 on bit-banged I2C: slots 0, 1 SCL PB8 / SDA PB9,
 *                 slots 2, 3 SCL PB10 / SDA PB11 (unit_bus.c UnitReader)
 *   straps        PD10, PD11 low: a board without the secure chip FM15L013
 *   humidity      AHT30 at 0x38 on SCL PC11 / SDA PC12
 *   EEPROM        24C16 (2 KiB, block bits in the device address) at 0x50 on SCL PE5 / SDA PE6: the serial
 *                 number at 0 (19 bytes), motor statistics at 0x80; kept beside the flash file
 *   lights        white PB7, PB4, PB5, PB6; red PC6..PC9
 * Chosen (the program does not fix them):
 *   - a slot: its inlet switch at 0, the feed motor's wheel at DRIVE, the hub's light barrier at HUB, the
 *     hub's own wheels at HUB_GEAR, the odometer at ODO, the buffer at the box's outlet; the tube to the
 *     head's switch `path` mm from the hub, then the extruder's gears, cutter and nozzle as the model's;
 *   - a feed motor moves 50 mm/s of filament; sense 0.35 V turning freely and 1.6 V against a stop, the
 *     ripple 0.12 V; rewinding with the filament's end back at the drive first takes up what is loose
 *     between spool and drive (SLACK mm put in with a spool), then stands: the spool is tight;
 *   - the hub motor turns 60 rps at full duty (50 ms to follow), and its wheels move 4 mm a turn: about
 *     95 mm/s at the speed 120 the program feeds with (the model's 100 mm/s).  SEEN: with 2 mm a turn the
 *     program's search for a spool's card (up to 1250 mm past the hub, 20 s at most) ran out of time;
 *   - the way from the hub to the head: `path`, 1600 mm unless said - longer than that search's 1250 mm
 *     (the program would otherwise push the filament into the head's gears at every spool put in);
 *   - the buffer takes BUFFER mm between "empty" and "full";
 *   - a spool: a 53 mm core, 330 m a full one, 65 mm wide; its card in the reader's field over 50 degrees
 *     of its turn; the two slots of a reader face it from either side.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "unit_frame.h"
#include "unit_bus.h"
#include <math.h>

#define DRIVE       15.0            /* the feed motor's wheel, from the inlet switch */
#define HAND        25.0            /* how far a hand pushes a filament in */
#define SLACK       40.0            /* loose between spool and drive when a spool is put in */
#define HUB         200.0           /* the hub's light barrier */
#define HUB_GEAR    215.0           /* the hub motor's wheels take the filament */
#define ODO         225.0           /* the odometer's wheel */
#define OUTLET      260.0           /* the buffer, at the box's outlet */
#define BUFFER      30.0
#define GEARS       25.0            /* as creality_cfs.c */
#define CUTTER      5.0
#define NOZZLE      60.0
#define HUB_RPS     60.0
#define HUB_MM_TURN 4.0
#define HUB_TAU     0.05
#define ODO_MM      0.00078864
#define FREE_V      0.35
#define STALL_V     1.6
#define RIPPLE_V    0.12
#define CORE_R      53.0
#define SPOOL_W     65.0
#define FULL_MM     330000.0
#define TAG_ARC     25.0            /* degrees either side of the antenna */
#define EEPROM      2048

static const int cfs_motor[4][2] = { { GD32_PIN('D', 2), GD32_PIN('D', 3) }, { GD32_PIN('D', 0), GD32_PIN('D', 1) },
                                     { GD32_PIN('D', 14), GD32_PIN('D', 15) }, { GD32_PIN('D', 12), GD32_PIN('D', 13) } };
static const int cfs_sense[4] = { 15, 10, 1, 0 };
static const int cfs_inlet[4] = { GD32_PIN('D', 7), GD32_PIN('D', 6), GD32_PIN('D', 5), GD32_PIN('D', 4) };
static const int cfs_hub_pe[4] = { GD32_PIN('E', 10), GD32_PIN('E', 9), GD32_PIN('E', 8), GD32_PIN('E', 7) };
static const int cfs_white[4] = { GD32_PIN('B', 7), GD32_PIN('B', 4), GD32_PIN('B', 5), GD32_PIN('B', 6) };
static const int cfs_red[4] = { GD32_PIN('C', 6), GD32_PIN('C', 7), GD32_PIN('C', 8), GD32_PIN('C', 9) };
#define PIN_DIR     GD32_PIN('E', 3)
#define PIN_BRAKE   GD32_PIN('E', 4)
#define PIN_FG      GD32_PIN('E', 11)
#define PIN_FULL    GD32_PIN('D', 8)
#define PIN_EMPTY   GD32_PIN('D', 9)
#define PIN_CS      GD32_PIN('B', 12)
#define PIN_SCK     GD32_PIN('B', 13)
#define PIN_MISO    GD32_PIN('B', 14)
#define PIN_MOSI    GD32_PIN('B', 15)

/* the I2C buses: SCL, SDA */
enum { BUS_READER0, BUS_READER1, BUS_AHT, BUS_EEPROM, NBUS };
static const int cfs_i2c[NBUS][2] = { { GD32_PIN('B', 8), GD32_PIN('B', 9) }, { GD32_PIN('B', 10), GD32_PIN('B', 11) },
                                       { GD32_PIN('C', 11), GD32_PIN('C', 12) }, { GD32_PIN('E', 5), GD32_PIN('E', 6) } };

typedef struct CfsSlotW {
    bool present, jam, carded;
    char record[49];            /* the tag's record ("": a blank card) */
    double tip;                 /* where the filament's front end is, from the inlet switch (0: none in) */
    double tail;                /* where its other end is, once the spool has run out (-1: on the spool) */
    double loose;               /* between spool and drive */
    double left;                /* mm on the spool */
    double angle;               /* the spool's, degrees; its card faces the reader at 0 */
    UnitDcMotor motor;
    UnitCard card;
    double ripple;
} CfsSlotW;

typedef struct CfsW {
    CfsSlotW s[4];
    double path;
    double slack;               /* the buffer: 0 empty .. BUFFER full */
    double hub_rps, hub_turns, fg_turns;
    int fg_level;
    QEMUTimer *fg_timer;
    double odo;                 /* the odometer's wheel, counts */
    UnitI2c i2c[NBUS];
    UnitReader reader[2];
    UnitAht aht;
    UnitEeprom ee;
    uint8_t eeprom[EEPROM];
    char *eeprom_path;
    char serial[20];
    UnitSpi spi;
    uint8_t mt_reg[0x200];
    int mt_n;
    uint16_t mt_addr;
    bool mt_write;
    double rh, celsius;
    int64_t last;
    bool fresh;
    bool put_in[4];
    int64_t running_since;
    unsigned sent_before;
    unsigned notes;
} CfsW;

static CfsW *cfs(UnitFrame *u)
{
    return u->b;
}

static double head(CfsW *w)
{
    return HUB + w->path;               /* the tool head's switch, from the inlets */
}

static double gears(CfsW *w)
{
    return head(w) + GEARS;
}

static bool at_switch(CfsW *w, const CfsSlotW *s)
{
    return s->tip >= head(w) - 1e-9 && s->tail < head(w);
}

/* the slot whose filament is out in the common path (-1: none) */
static int cb_out(CfsW *w)
{
    int i, out = -1;

    for (i = 0; i < 4; i++) {
        if (w->s[i].tip > HUB_GEAR - 1e-9 && (out < 0 || w->s[i].tip > w->s[out].tip)) {
            out = i;
        }
    }
    return out;
}

/* the filament's end is held in the slot's drive (it can be moved by it) */
static bool engaged(const CfsSlotW *s)
{
    return !s->jam && s->tip >= DRIVE && (s->tail < 0 || s->tail < DRIVE);
}

static double spool_r(const CfsSlotW *s)
{
    return sqrt(CORE_R * CORE_R + MAX(s->left, 0) * 2.405 / (M_PI * SPOOL_W * 0.9));
}

/* filament comes off the spool (+) or is wound onto it (-) */
static void spool_turns(CfsSlotW *s, double mm)
{
    if (s->tail >= 0) {
        return;                         /* nothing on the spool any more */
    }
    s->angle = fmod(s->angle + mm / (2 * M_PI * spool_r(s)) * 360.0 + 360.0, 360.0);
    s->left = MAX(s->left - mm, 0);
}

static void passed_odometer(CfsW *w, const CfsSlotW *s, double before, double mm)
{
    if (s->tip >= ODO && (s->tail < 0 || s->tail < ODO)) {
        w->odo -= mm / ODO_MM;          /* (the program's count falls as filament leaves: SEEN, it waits for -20 mm) */
    }
}

/*
 * The filament of slot i moves `mm` (+ toward the head); how much it could.  `rewind`: the slot's own
 * motor pulls it (it then takes up the loose filament once the end is back at the drive).
 */
static double move(UnitFrame *u, int i, double mm, bool by_slot)
{
    CfsW *w = cfs(u);
    CfsSlotW *s = &w->s[i];
    bool held = s->tip >= gears(w) - 0.01;          /* the extruder's gears have it */
    double d, moved = 0, before = s->tip;

    if (s->jam || s->tip <= 0) {
        return 0;
    }
    if (mm > 0) {
        if (!held) {
            d = MIN(mm, MAX(gears(w) - s->tip, 0));
            s->tip += d;
            moved += d;
            mm -= d;
        }
        if (s->tip >= OUTLET) {
            d = MIN(mm, MAX(BUFFER - w->slack, 0));
            w->slack += d;
            moved += d;
        }
        spool_turns(s, moved);
    } else {
        if (s->tip >= OUTLET) {
            d = MIN(-mm, w->slack);
            w->slack -= d;
            moved -= d;
            mm += d;
        }
        if (mm < 0 && !(held && s->tip > gears(w) + 0.01)) {
            d = MIN(-mm, MAX(s->tip - (by_slot ? DRIVE : HUB_GEAR - 5), 0));
            s->tip -= d;
            moved -= d;
            mm += d;
        }
        spool_turns(s, moved);
        if (mm < 0 && by_slot && s->tip <= DRIVE + 1e-9 && s->tail < 0) {
            d = MIN(-mm, s->loose);     /* the spool winds what is loose; then it is tight */
            s->loose -= d;
            spool_turns(s, -d);
            moved -= d;
        }
        if (s->tail >= 0) {
            s->tail = MAX(s->tail + moved, 0);
        }
    }
    if (s->tail >= 0 && mm > 0) {
        s->tail = MIN(s->tail + moved, s->tip);
    }
    passed_odometer(w, s, before, moved);
    if (moved) {
        u->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    return moved;
}

/* the extruder turns by `mm` with this filament in its gears: the buffer gives, then it is dragged through */
static void extrude(UnitFrame *u, int i, double mm)
{
    CfsW *w = cfs(u);
    CfsSlotW *s = &w->s[i];
    double d;

    if (mm > 0) {
        d = MIN(mm, w->slack);
        w->slack -= d;
        if (!s->jam && mm - d > 0) {
            spool_turns(s, mm - d);
            w->odo -= (mm - d) / ODO_MM;
            if (s->tail >= 0) {
                s->tail += mm - d;
            }
        } else if (s->jam) {
            mm = d;
        }
        s->tip = MIN(s->tip + mm, gears(w) + NOZZLE);
    } else if (s->tip > gears(w) + 0.01) {
        d = MIN(-mm, BUFFER - w->slack);
        w->slack += d;
        s->tip = MAX(s->tip + mm, gears(w) - 1);
    }
    u->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* ---- the hub motor ---- */

static double hub_duty(UnitFrame *u)
{
    GD32Timer *t = &u->chip.tim0;
    double car = (t->reg[0x2c / 4] & 0xffff) + 1;

    if (!(t->reg[0] & 1) || !(t->reg[0x20 / 4] >> 8 & 1)) {
        return 0;
    }
    return 1.0 - MIN((t->reg[0x3c / 4] & 0xffff) / car, 1.0);
}

/* the tacho: an edge each twelfth of a turn */
static void fg_edge(void *opaque)
{
    UnitFrame *u = opaque;
    CfsW *w = cfs(u);
    double rps = fabs(w->hub_rps);

    if (rps < 0.05) {
        return;                         /* stands: hub_tick() starts it again */
    }
    w->fg_level ^= 1;
    unit_set_pin(u, PIN_FG, w->fg_level);
    timer_mod(w->fg_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)(1e9 / (12 * rps)));
}

/* ---- the chip's side ---- */

static unsigned cb_adc(UnitFrame *u, int ch)
{
    CfsW *w = cfs(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (ch == 32 + cfs_sense[i]) {
            CfsSlotW *s = &w->s[i];
            double v = s->motor.sense;

            if (fabs(s->motor.speed) > 1.0) {
                /* a turning brushed motor's current ripples with its commutator */
                u->noise = u->noise * 1103515245 + 12345;
                v += ((u->noise >> 16 & 1023) / 1023.0 - 0.5) * RIPPLE_V * MIN(fabs(s->motor.speed) / 20.0, 1.0);
            }
            return unit_volts(u, MAX(v, 0));
        }
    }
    return 0;
}

static void bus_pins(UnitFrame *u, int bus)
{
    CfsW *w = cfs(u);
    int scl = cfs_i2c[bus][0], sda = cfs_i2c[bus][1];
    int out = unit_i2c_pins(&w->i2c[bus], u->level[scl] != 0, u->level[sda] != 0);

    unit_set_pin(u, sda, out ? -1 : 0);
}

static void cb_pin_out(UnitFrame *u, int pin, int level, int was)
{
    CfsW *w = cfs(u);
    int bus;

    for (bus = 0; bus < NBUS; bus++) {
        if (pin == cfs_i2c[bus][0] || pin == cfs_i2c[bus][1]) {
            bus_pins(u, bus);
            return;
        }
    }
    if (pin == PIN_CS || pin == PIN_SCK || pin == PIN_MOSI) {
        int miso = unit_spi_pins(&w->spi, u->level[PIN_CS] != 0, u->level[PIN_SCK] != 0, u->level[PIN_MOSI] > 0);

        unit_set_pin(u, PIN_MISO, miso);
    }
}

/* MT6826S: two command bytes (nibble 3 read / 6 write, 12-bit address), then data, the address counting up */
static uint8_t mt_reg(CfsW *w, uint16_t a)
{
    uint32_t angle = (uint32_t)((int64_t)floor(w->odo) & 0x7fff);

    switch (a) {
    case 0x003:
        return angle >> 7;
    case 0x004:
        return (angle & 0x7f) << 1;
    case 0x005:
        return 0;                       /* status: field fine, no overspeed */
    }
    return w->mt_reg[a % sizeof(w->mt_reg)];
}

static uint8_t mt_next(void *opaque)
{
    CfsW *w = opaque;

    if (w->mt_n < 2 || w->mt_write) {
        return 0;
    }
    return mt_reg(w, w->mt_addr++);
}

static void mt_got(void *opaque, uint8_t b)
{
    CfsW *w = opaque;

    if (w->mt_n == 0) {
        w->mt_write = (b >> 4) == 6;
        w->mt_addr = (b & 15) << 8;
    } else if (w->mt_n == 1) {
        w->mt_addr |= b;
    } else if (w->mt_write) {
        w->mt_reg[w->mt_addr++ % sizeof(w->mt_reg)] = b;
    }
    w->mt_n++;
}

static void mt_select(void *opaque, bool on)
{
    CfsW *w = opaque;

    w->mt_n = 0;
    w->mt_write = false;
}

/* the card a reader sees now: of its two slots' spools, the one whose card faces it */
static UnitCard *reader_card(UnitFrame *u, int r)
{
    CfsW *w = cfs(u);
    UnitCard *best = NULL;
    double off = TAG_ARC;
    int k;

    for (k = 2 * r; k < 2 * r + 2; k++) {
        CfsSlotW *s = &w->s[k];
        double a = fabs(fmod(s->angle + 180.0, 360.0) - 180.0);

        if (s->present && s->carded && s->tail < 0 && a <= off) {
            best = &s->card;
            off = a;
        }
    }
    return best;
}

static UnitCard *reader0_card(void *opaque)
{
    return reader_card(opaque, 0);
}

static UnitCard *reader1_card(void *opaque)
{
    return reader_card(opaque, 1);
}

static void reader_note(void *opaque, const char *what)
{
    UnitFrame *u = opaque;
    CfsW *w = cfs(u);

    w->notes++;
    fprintf(stderr, "box %u tag at %.3f s: %s\n", u->box + 1, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, what);
}

static void cb_tick(UnitFrame *u, int64_t now)
{
    CfsW *w = cfs(u);
    double dt = w->last ? (now - w->last) / 1e9 : 0;
    int i, out = cb_out(w);

    w->last = now;
    if (dt > 0 && dt < 0.1) {
        /* the hub motor: follows its duty, stands braked or against a filament that cannot go on */
        double duty = u->level[PIN_BRAKE] == 1 ? 0 : hub_duty(u);
        double want = duty * HUB_RPS * (u->level[PIN_DIR] == 0 ? -1 : 1);
        double hub_mm, got;

        w->hub_rps += (want - w->hub_rps) * dt / (HUB_TAU + dt);
        if (!duty && fabs(w->hub_rps) < 0.05) {
            w->hub_rps = 0;
        }
        if (out >= 0 && fabs(w->hub_rps) > 0.01) {
            CfsSlotW *s = &w->s[out];
            int a = u->level[cfs_motor[out][0]] == 1, b = u->level[cfs_motor[out][1]] == 1;
            double slot_dir = a && !b ? 1 : b && !a ? -1 : 0;

            hub_mm = w->hub_rps * HUB_MM_TURN * dt;
            if (slot_dir * hub_mm < 0) {
                got = 0;                /* the slot's motor holds against it */
            } else {
                got = move(u, out, hub_mm, false);
            }
            if (fabs(got) < fabs(hub_mm) * 0.5 && s->tip > 0) {
                w->hub_rps *= 0.5;      /* it cannot turn */
            }
        }
        w->hub_turns += w->hub_rps * dt;
        if (fabs(w->hub_rps) >= 0.05 && !timer_pending(w->fg_timer)) {
            timer_mod(w->fg_timer, now + (int64_t)(1e9 / (12 * fabs(w->hub_rps))));
        }

        /* the slots' feed motors */
        for (i = 0; i < 4; i++) {
            CfsSlotW *s = &w->s[i];
            int a = u->level[cfs_motor[i][0]] == 1, b = u->level[cfs_motor[i][1]] == 1;
            double da = a && !b ? 1 : 0, db = b && !a ? 1 : 0;
            double want_mm = s->motor.speed * dt, moved = 0;
            bool blocked;

            if (i == out && fabs(w->hub_rps) > 0.01) {
                /* the hub moves it: this motor turns with it (or against it, standing) */
                blocked = (da - db) * w->hub_rps < 0;
            } else {
                moved = want_mm && engaged(s) ? move(u, i, want_mm, true) : 0;
                blocked = (da || db) && fabs(want_mm) > 1e-6 && fabs(moved) < fabs(want_mm) * 0.5;
                if ((da || db) && !engaged(s) && s->present) {
                    blocked = false;    /* nothing in its wheel: it turns freely */
                }
            }
            unit_dc_motor_step(&s->motor, da, db, blocked, dt);
        }
    }

    /* a box that never ran gets its spools once its program has answered for 5 s (as the lite's) */
    if (w->fresh) {
        bool running = unit_running(u);
        unsigned sent = u->chip.us_sent;

        if (!running) {
            w->sent_before = sent;
        }
        w->running_since = !running || sent == w->sent_before ? 0 : w->running_since ? w->running_since : now;
        if (w->running_since && now - w->running_since > 5 * NANOSECONDS_PER_SECOND) {
            for (i = 0; i < 4; i++) {
                CfsSlotW *s = &w->s[i];

                s->present = w->put_in[i];
                if (s->present) {
                    s->tip = HAND;
                    s->loose = SLACK;
                }
            }
            w->fresh = false;
            u->stored[0] = 0;
        }
    }
    for (i = 0; i < 4; i++) {
        CfsSlotW *s = &w->s[i];
        unit_set_pin(u, cfs_inlet[i], s->tip > 0 && (s->tail < 0 ? s->present : s->tail < 1) ? 0 : 1);
        unit_set_pin(u, cfs_hub_pe[i], s->tip >= HUB && (s->tail < 0 || s->tail < HUB) ? 0 : 1);
    }
    out = cb_out(w);
    if (out < 0 || w->s[out].tip < OUTLET) {
        w->slack = BUFFER / 2;          /* nothing through it: the buffer at rest */
    }
    unit_set_pin(u, PIN_FULL, w->slack >= BUFFER - 2 ? 0 : 1);
    unit_set_pin(u, PIN_EMPTY, w->slack <= 2 ? 0 : 1);
    u->store_held = w->fresh;

    if (w->ee.dirty && w->eeprom_path && now - u->moved_at > 200 * SCALE_MS) {
        w->ee.dirty = false;
        if (!g_file_set_contents(w->eeprom_path, (const char *)w->eeprom, EEPROM, NULL)) {
            warn_report("cfs: cannot write %s", w->eeprom_path);
        }
    }
}

static void cb_machine(UnitFrame *u, double e, bool cut, int in_head, bool gripped)
{
    CfsW *w = cfs(u);
    int out = cb_out(w);

    if (out < 0) {
        return;
    }
    if (cut && w->s[out].tip > gears(w) + CUTTER) {
        w->s[out].tip = gears(w) + CUTTER;
    }
    if (e && w->s[out].tip >= gears(w) - 0.01 && w->s[out].tail < gears(w)) {
        extrude(u, out, e);
    }
}

static int cb_at_toolhead(UnitFrame *u)
{
    CfsW *w = cfs(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (at_switch(w, &w->s[i])) {
            return 1 + i;
        }
    }
    return 0;
}

static bool cb_resting(UnitFrame *u)
{
    CfsW *w = cfs(u);
    int i;

    for (i = 0; i < 4; i++) {
        if (fabs(w->s[i].motor.speed) > 0.01) {
            return false;
        }
    }
    return fabs(w->hub_rps) < 0.01;
}

static void cb_save(UnitFrame *u, char *out, int max)
{
    CfsW *w = cfs(u);
    int i, k = 0;

    out[0] = 0;
    for (i = 0; i < 4 && k < max - 80; i++) {
        CfsSlotW *s = &w->s[i];

        k += s->tail >= 0 ? snprintf(out + k, max - k, "at %c %.0f %.0f\n", 'A' + i, s->tip, s->tail)
                          : snprintf(out + k, max - k, "at %c %.0f\n", 'A' + i, s->tip);
        if (s->present && s->tail < 0) {
            k += snprintf(out + k, max - k, "left %c %.0f\n", 'A' + i, s->left);
        }
    }
}

/* ---- the description ---- */

static void cb_init(UnitFrame *u)
{
    CfsW *w = cfs(u);
    int i;

    w->path = 1600;
    w->rh = 35;
    w->celsius = 25;
    w->fresh = true;
    w->slack = BUFFER / 2;
    strcpy(w->serial, "NOCRYVMCFS000000001");
    memset(w->eeprom, 0xff, sizeof(w->eeprom));
    for (i = 0; i < 4; i++) {
        w->s[i].tail = -1;
        w->s[i].left = FULL_MM;
        w->s[i].angle = fmod(90.0 * i + 135.0, 360.0);     /* the cards away from the readers at first */
        w->s[i].motor = (UnitDcMotor) { .full_speed = 50, .tau = 0.03, .free_v = FREE_V, .stall_v = STALL_V };
    }
}

static bool cb_describe(UnitFrame *u, const char *line, bool store)
{
    CfsW *w = cfs(u);
    char word[16], a[64], b[64], c[2][64];
    double v, x;
    int got;

    if (sscanf(line, "%15s", word) != 1) {
        return true;
    }
    if (store && strcmp(word, "at") && strcmp(word, "left")) {
        return true;
    }
    if (!strcmp(word, "unit")) {
        return true;
    }
    if (!strcmp(word, "serial") && sscanf(line, "%*s %63s", a) == 1) {
        snprintf(w->serial, sizeof(w->serial), "%.19s", a);
        return true;
    }
    if (!strcmp(word, "slot") && (got = sscanf(line, "%*s %15s %63s %63s %63s", a, b, c[0], c[1])) >= 2
        && (a[0] & ~0x20) >= 'A' && (a[0] & ~0x20) <= 'D' && !a[1]) {
        CfsSlotW *s = &w->s[(a[0] & ~0x20) - 'A'];
        int k;

        if (strcmp(b, "spool") && strcmp(b, "none")) {
            return false;
        }
        s->present = !strcmp(b, "spool");
        for (k = 2; k < got; k++) {
            const char *t = c[k - 2];

            if (!strcmp(t, "card")) {
                s->carded = true;
            } else if (strlen(t) >= 40 && strlen(t) <= 48 && strspn(t, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == strlen(t)) {
                s->carded = true;
                strcpy(s->record, t);
            } else if (sscanf(t, "%lf", &v) == 1 && v >= 0 && v <= 100) {
                s->left = FULL_MM * v / 100;
            } else {
                return false;
            }
        }
        return true;
    }
    if (!strcmp(word, "path") && sscanf(line, "%*s %lf", &v) == 1 && v >= 200 && v <= 3000) {
        w->path = v;
        return true;
    }
    if (!strcmp(word, "climate") && sscanf(line, "%*s %lf %lf", &v, &x) == 2) {
        w->rh = v;
        w->celsius = x;
        return true;
    }
    if (!strcmp(word, "at") && (got = sscanf(line, "%*s %15s %lf %lf", a, &v, &x)) >= 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        CfsSlotW *s = &w->s[a[0] - 'A'];

        w->fresh = false;
        if (v >= 0 && v <= gears(w) + NOZZLE) {
            s->tip = v;
            s->tail = got == 3 && x >= 0 && x <= v ? x : -1;
        }
        return true;
    }
    if (!strcmp(word, "left") && sscanf(line, "%*s %15s %lf", a, &v) == 2 && a[0] >= 'A' && a[0] <= 'D' && !a[1]) {
        w->s[a[0] - 'A'].left = CLAMP(v, 0, FULL_MM);
        return true;
    }
    return false;
}

static void cb_start(UnitFrame *u)
{
    CfsW *w = cfs(u);
    g_autofree char *old = NULL;
    gsize len = 0;
    int i, bus;

    for (i = 0; i < 4; i++) {
        CfsSlotW *s = &w->s[i];
        uint8_t uid[4] = { 0xc0 | (u->box & 15), 0xf5, 0x00, (uint8_t)(0x10 + i) };

        w->put_in[i] = w->fresh ? s->present : false;
        if (w->fresh) {
            s->present = false;
        } else if (s->tail < 0) {
            s->present = s->present || s->tip > 0;
        }
        if (s->present && s->tip <= 0) {
            s->tip = HAND;
            s->loose = SLACK;
        }
        if (!s->record[0] || !unit_card_creality(&s->card, uid, s->record)) {
            unit_card_init(&s->card, uid);
        }
    }
    /* the EEPROM, kept beside the flash file; a new one gets the serial number */
    if (u->flash_path) {
        w->eeprom_path = g_str_has_suffix(u->flash_path, ".bin") ?
            g_strdup_printf("%.*s-eeprom.bin", (int)strlen(u->flash_path) - 4, u->flash_path) : g_strdup_printf("%s.eeprom", u->flash_path);
        if (g_file_get_contents(w->eeprom_path, &old, &len, NULL) && len == EEPROM) {
            memcpy(w->eeprom, old, EEPROM);
        }
    }
    if (w->eeprom[0] == 0xff) {
        memcpy(w->eeprom, w->serial, strlen(w->serial));
    }
    unit_eeprom_init(&w->ee, 0x50, w->eeprom, EEPROM);
    unit_eeprom_blocks(&w->ee);
    w->ee.dirty = true;
    unit_aht_init(&w->aht, w->rh, w->celsius);
    for (i = 0; i < 2; i++) {
        unit_reader_init(&w->reader[i], 0x28);
        w->reader[i].card = i ? reader1_card : reader0_card;
        w->reader[i].note = reader_note;
        w->reader[i].opaque = u;
    }
    for (bus = 0; bus < NBUS; bus++) {
        memset(&w->i2c[bus], 0, sizeof(w->i2c[bus]));
        gd32_set_idle(&u->chip, cfs_i2c[bus][0], 1);    /* the buses' pull-ups */
        gd32_set_idle(&u->chip, cfs_i2c[bus][1], 1);
    }
    unit_i2c_add(&w->i2c[BUS_READER0], &w->reader[0].dev);
    unit_i2c_add(&w->i2c[BUS_READER1], &w->reader[1].dev);
    unit_i2c_add(&w->i2c[BUS_AHT], &w->aht.dev);
    unit_i2c_add(&w->i2c[BUS_EEPROM], &w->ee.dev);
    w->spi = (UnitSpi) { .opaque = w, .next = mt_next, .got = mt_got, .select = mt_select, .cs = 1, .sck = 1, .miso = 1 };
    w->fg_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fg_edge, u);
    unit_set_pin(u, GD32_PIN('D', 10), 0);              /* the straps: no secure chip */
    unit_set_pin(u, GD32_PIN('D', 11), 0);
    unit_set_pin(u, PIN_FG, 0);
    unit_set_pin(u, PIN_MISO, 1);
    u->store_held = w->fresh;
}

static void cb_reset(UnitFrame *u)
{
    CfsW *w = cfs(u);
    int i;

    for (i = 0; i < 4; i++) {
        w->s[i].motor.speed = w->s[i].motor.sense = 0;
    }
    w->hub_rps = 0;
    unit_set_pin(u, GD32_PIN('D', 10), 0);
    unit_set_pin(u, GD32_PIN('D', 11), 0);
    unit_set_pin(u, PIN_MISO, 1);
}

static bool cb_control(UnitFrame *u, int slot, const char *what, Error **errp)
{
    CfsW *w = cfs(u);
    CfsSlotW *s;

    if (slot < 0 || slot > 3) {
        return false;
    }
    s = &w->s[slot];
    if (!strcmp(what, "out")) {
        s->tip = 0;
        s->tail = -1;
        s->present = s->jam = false;
    } else if (!strcmp(what, "in")) {
        if (!s->present) {
            s->tip = HAND;
            s->tail = -1;
            s->loose = SLACK;
            s->jam = false;
            s->present = true;
            s->left = FULL_MM;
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

static void cb_status(UnitFrame *u, GString *o)
{
    CfsW *w = cfs(u);
    static const char *const buffers[] = { "between", "full", "empty" };
    int i, buf = w->slack >= BUFFER - 2 ? 1 : w->slack <= 2 ? 2 : 0;

    g_string_append_printf(o, ", \"path\": %g, \"out\": %d, \"at_toolhead\": %d, \"humidity\": %.0f, \"temperature\": %.1f, \"temp\": %.0f, "
                           "\"buffer\": \"%s\", \"buffer_mm\": %.1f, \"hub_rps\": %.1f, \"hub_duty\": %.2f, \"wheel\": %.1f, \"tip\": %.1f, "
                           "\"tags\": {\"frames\": %u, \"answered\": %u, \"auths\": %u, \"reads\": %u, \"writes\": %u}, \"slots\": [",
                           w->path, cb_out(w), cb_at_toolhead(u), w->rh, w->celsius, w->celsius, buffers[buf], w->slack, w->hub_rps,
                           hub_duty(u), w->odo * ODO_MM, cb_out(w) >= 0 ? w->s[cb_out(w)].tip - HUB : 0.0,
                           w->reader[0].frames + w->reader[1].frames, w->reader[0].answered + w->reader[1].answered,
                           w->reader[0].auths + w->reader[1].auths, w->reader[0].reads + w->reader[1].reads,
                           w->reader[0].writes + w->reader[1].writes);
    for (i = 0; i < 4; i++) {
        CfsSlotW *s = &w->s[i];

        g_string_append_printf(o, "%s{\"spool\": %s, \"card\": %s, \"record\": \"%s\", \"tip\": %.1f, \"tail\": %.1f, \"loose\": %.1f, \"left_mm\": %.0f, "
                               "\"angle\": %.0f, \"jam\": %s, \"motor_mm_s\": %.1f, \"sense_v\": %.2f, \"red\": %d, \"white\": %d}", i ? ", " : "",
                               s->present ? "true" : "false", s->carded ? "true" : "false", s->record, s->tip, s->tail, s->loose, s->left, s->angle,
                               s->jam ? "true" : "false", s->motor.speed, s->motor.sense, u->level[cfs_red[i]], u->level[cfs_white[i]]);
    }
    g_string_append_printf(o, "], \"i2c\": [%u, %u, %u, %u]", w->i2c[0].starts, w->i2c[1].starts, w->i2c[2].starts, w->i2c[3].starts);
}

const UnitBoard unit_board_cfs = {
    .name = "cfs",
    .title = "filament box",
    .flash_size = 512 * KiB,
    .program = 0x3000,
    .loader_max = 0x3000,
    .data_pages = 0x800,                /* the program's key/value page at 0x0807f800 */
    .link = UNIT_LINK_USART1,
    .state_size = sizeof(CfsW),
    .control_prefix = "cfs1",
    .init = cb_init,
    .describe = cb_describe,
    .start = cb_start,
    .reset = cb_reset,
    .pin_out = cb_pin_out,
    .adc_read = cb_adc,
    .tick = cb_tick,
    .machine = cb_machine,
    .control = cb_control,
    .resting = cb_resting,
    .save = cb_save,
    .status = cb_status,
    .at_toolhead = cb_at_toolhead,
};
