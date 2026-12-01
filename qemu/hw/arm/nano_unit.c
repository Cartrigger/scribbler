/*
 * Creality's CFS nano filament unit (the K3's "Filament Feed System") as its own chip sees it:
 * a GD32F303 that runs the unit's real program behind a boot loader, and the unit's board on
 * the chip's pins - two stepper drivers, the selector cam with its home sensor, four
 * filaments with their inlet sensors, buffers and odometer wheels, four lights.
 *
 * This is the second way nocry-vm has of putting such a unit on a printer's RS-485 line; the
 * first, creality_nano.c, is a model that answers the bus as the program would.  Here nothing
 * knows the bus: what the unit says is what its program says.  What is NOT real is the world
 * the program runs in: everything below about mechanics and sensor levels is chosen where the
 * program does not fix it (the comments say which), and the boot loader is ours
 * (firmware/nano-boot), not Creality's - theirs is in no firmware package.
 *
 * usage: qemu-system-arm -M cfs-nano-unit,desc=FILE,flash=FILE[,loader=FILE][,program=FILE][,link=FILE][,store=FILE]
 *                        -icount shift=3,sleep=on,align=on -serial <the RS-485 line> [-serial <the program's console>]
 * (the console: the program's log and its shell, which it keeps in RAM for a debug probe - console_look())
 *
 * flash: the chip's 256 KiB as a file, kept from run to run: boot loader, program, and the
 *   pages the program writes its settings to.  Made when it is not there.
 * loader: our boot loader's image; put at the start of the flash at every start.
 * program: the unit's program (cfs4_300_G31-cfs4_326_000.bin of the printer's own firmware
 *   package), put at 0x08004000 when the flash file is made.  Without it the flash has the
 *   loader only, and the printer's power-on tool writes the program.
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
 * link: the file shared with the simulated machine (creality_cfs.h, CfsLink), as the model
 *   uses it.  Without it the machine is a stand-in: the property "couple" says where the
 *   extruder is, which hot end is in the head and so on.
 * store: where the filaments' ends are written when they have come to rest.
 *
 * Properties while it runs (QMP qom-set / qom-get at /machine): control (the model's words:
 * nano_a=out, =in, =empty, =jam, =clog, =ok; nano=off, =on), status (JSON), couple.
 *
 * The board, from the program (cfs4_326_000 and cfs4_231_000, read statically;
 * ~/nocry-work/src/cfs-nano-firmware.md has the addresses):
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
 * of, and a channel it does not have runs free; a buffer has UNIT_BUFFER mm of travel and its
 * sensor reads 1.0 V empty to 2.6 V full; an inlet reads 1.0 V with filament and 2.6 V without;
 * the way from the unit to a hot end as creality_nano.c has it (path, gears, cutter, nozzle).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "system/cpu-timers.h"
#include "system/address-spaces.h"
#include "hw/core/cpu.h"
#include "chardev/char-fe.h"
#include "gd32f303.h"
#include "creality_cfs.h"
#include <math.h>

#define TYPE_UNIT_MACHINE MACHINE_TYPE_NAME("cfs-nano-unit")
OBJECT_DECLARE_SIMPLE_TYPE(UnitState, UNIT_MACHINE)

#define UNIT_FLASH      (256 * KiB)
#define UNIT_PROGRAM    0x4000          /* where the program begins in the flash */
#define UNIT_LOADER_MAX 0x3800
#define UNIT_NAME_AT    0x100           /* the board's name in our loader's image */

#define CAM_TURN        24576           /* steps */
#define CAM_FLAG        816             /* steps from the flag's edge to the program's zero, and as many beyond (chosen) */
#define CAM_GRIP        683             /* steps (10 degrees) either side of a channel's place where the gear has its filament (chosen) */
#define CAM_START       6827            /* where the cam stands when the unit is first switched on: 100 degrees (chosen) */
#define FEED_STEPS_MM   (12288 / 27.96)
#define WHEEL_MM_EDGE   2.33            /* mm of filament from one edge of an odometer's signal to the next */
#define UNIT_BUFFER     30.0            /* mm of travel of a channel's buffer (chosen) */
#define UNIT_GEARS      12.0            /* as creality_nano.c: from the head's switch to the extruder's gears */
#define UNIT_CUTTER     5.0
#define UNIT_NOZZLE     60.0
#define UNIT_WHEEL      30.0            /* from the inlet to the feed gear and the wheel */
#define UNIT_TICK_NS    (2 * SCALE_MS)

#define PIN_CAM_EN      GD32_PIN('B', 0)
#define PIN_CAM_DIR     GD32_PIN('B', 1)
#define PIN_CAM_STEP    GD32_PIN('B', 2)
#define PIN_FEED_EN     GD32_PIN('B', 5)
#define PIN_FEED_DIR    GD32_PIN('A', 10)
#define PIN_FEED_STEP   GD32_PIN('C', 8)
#define PIN_HOME        GD32_PIN('C', 7)
#define PIN_HOME_ON     GD32_PIN('A', 1)
#define PIN_WHEEL       GD32_PIN('B', 12)   /* CH1; CH2 to CH4 on the next pins */

typedef struct Filament {
    bool present;               /* at the inlet */
    bool jam, clog;
    double tip;                 /* mm from the unit to its front end */
    double tail;                /* its far end, when the spool has run out; -1: on a spool */
    double slack;               /* how far the buffer is pushed in, 0 (empty) to UNIT_BUFFER */
    double wheel;               /* mm that have passed the wheel, back counted off */
} Filament;

struct UnitState {
    MachineState parent_obj;
    GD32State chip;
    char *desc_path, *flash_path, *loader_path, *program_path, *link_path, *store_path;
    uint8_t uid[12];
    char version[26];
    bool buffers;               /* board 300 */
    bool reversed;
    double path;
    Filament f[4];              /* by inlet: A to D, which is hot end 0 to 3 */

    int level[3 * 16];          /* the chip's pins as it drives them; -1: not */
    int64_t cam;                /* steps from the program's zero */
    int home_level;
    uint64_t cam_steps, feed_steps;
    int wheel_level[4];
    uint32_t lights[4];         /* by the program's channel, as sent: 0xRRGGBB */
    unsigned light_frames;
    unsigned noise;

    CfsLink *link, own_link;
    double e_seen;
    uint32_t cuts_seen;
    bool machine_seen;
    bool off;                   /* the cable is out */
    bool fresh;                 /* a unit that never ran (nothing kept of it): its filaments are put in once its program runs */
    bool put_in[4];
    int64_t running_since;
    unsigned sent_before;

    /* the program's log and shell: see console_look() */
    CharFrontend console;
    bool has_console;
    uint32_t rtt;               /* where the program's block for it is in the chip's RAM; 0: not found yet */
    int64_t rtt_looked;
    uint8_t typed[64];          /* typed at the console, not yet taken by the program */
    int ntyped;

    QEMUTimer *tick;
    bool flash_dirty;
    int64_t flash_at;
    char stored[256];
    int64_t moved_at;
};

/* ---- which is which ---- */

static int slot_of(UnitState *s, int channel)
{
    return s->reversed ? 3 - channel : channel;
}

/* the program's channel whose filament the feed gear has; -1: none */
static int cam_channel(UnitState *s)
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

static double gears(UnitState *s)
{
    return s->path + UNIT_GEARS;
}

static bool at_switch(UnitState *s, const Filament *f)
{
    return f->tip >= s->path - 1e-9 && f->tail < s->path;
}

/* ---- what the chip reads ---- */

static void home_update(UnitState *s)
{
    int64_t at = ((s->cam % CAM_TURN) + CAM_TURN) % CAM_TURN;
    int level = !(at < CAM_FLAG || at >= CAM_TURN - CAM_FLAG);      /* low: the flag is in the sensor */

    if (level != s->home_level) {
        s->home_level = level;
        gd32_set_pin(&s->chip, PIN_HOME, level);
    }
}

static void wheel_update(UnitState *s, int slot)
{
    int channel = slot_of(s, slot);
    int level = (int64_t)floor(s->f[slot].wheel / WHEEL_MM_EDGE) & 1;

    if (level != s->wheel_level[channel]) {
        s->wheel_level[channel] = level;
        gd32_set_pin(&s->chip, PIN_WHEEL + channel, level);
    }
}

static unsigned volts(UnitState *s, double v)
{
    int raw = v / 3.3 * 4095;

    s->noise = s->noise * 1103515245 + 12345;
    raw += (int)(s->noise >> 16 & 7) - 3;       /* a few counts of noise */
    return CLAMP(raw, 0, 4095);
}

static unsigned unit_adc_read(void *opaque, int adc)
{
    static const int inlet[4] = { 14, 15, 6, 7 };
    UnitState *s = opaque;
    int ch;

    for (ch = 0; ch < 4; ch++) {
        Filament *f = &s->f[slot_of(s, ch)];

        if (adc == inlet[ch]) {
            return volts(s, f->present ? 1.0 : 2.6);
        }
        if (adc == 10 + ch) {
            return s->buffers ? volts(s, 1.0 + 1.6 * f->slack / UNIT_BUFFER) : 0;
        }
    }
    return 0;
}

/* ---- the filaments ---- */

/* `mm` of this filament pass the wheel (back: negative) */
static void passed(UnitState *s, int slot, double mm)
{
    Filament *f = &s->f[slot];

    if (!mm) {
        return;
    }
    if (f->tail < UNIT_WHEEL) {                 /* (the end of one that ran out has not passed the wheel yet) */
        f->wheel += mm;
        wheel_update(s, slot);
    }
    if (f->tail >= 0) {
        f->tail = MAX(f->tail + mm, 0);
    }
    s->moved_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* the hot end of this filament is in the head and the extruder's gears have it */
static bool in_gears(UnitState *s, int slot)
{
    CfsLink *l = s->link;

    return qatomic_read(&l->gripped) && qatomic_read(&l->in_head) == slot && s->f[slot].tip >= gears(s) - 0.01 && s->f[slot].tail < gears(s);
}

/* the feed gear turns by `mm` of filament with this channel's in it */
static void feed(UnitState *s, int slot, double mm)
{
    Filament *f = &s->f[slot];
    double room = s->buffers ? UNIT_BUFFER : 0, d;

    if (f->jam || f->clog || !(f->present || (f->tail >= 0 && f->tail < UNIT_WHEEL)) || f->tip < 0) {
        return;                                 /* stuck, or nothing there: the gear turns, the wheel does not */
    }
    if (mm > 0) {
        /* forward: the front end runs on until something stops it - the hot end's gears -, then the buffer takes what comes */
        d = in_gears(s, slot) ? 0 : MIN(mm, MAX(gears(s) - f->tip, 0));
        f->tip += d;
        passed(s, slot, d);
        mm -= d;
        d = MIN(mm, MAX(room - f->slack, 0));
        f->slack += d;
        passed(s, slot, d);
    } else {
        /* back: first what the buffer holds, then the filament itself, unless the extruder's gears hold it */
        d = MIN(-mm, f->slack);
        f->slack -= d;
        passed(s, slot, -d);
        mm += d;
        if (!(in_gears(s, slot) && f->tip > gears(s) + 0.01)) {
            d = MIN(-mm, MAX(f->tip, 0));
            f->tip -= d;
            passed(s, slot, -d);
        }
    }
}

/* the extruder turns by `mm` with this filament in its gears */
static void extrude(UnitState *s, int slot, double mm)
{
    Filament *f = &s->f[slot];
    bool held = cam_channel(s) >= 0 && slot_of(s, cam_channel(s)) == slot;     /* the unit's gear has it too */
    double room = s->buffers ? UNIT_BUFFER : 0, d;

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
            passed(s, slot, mm - d);            /* the rest is pulled through the unit (through a gear that holds it, too: chosen) */
        }
        f->tip = MIN(f->tip + mm, gears(s) + UNIT_NOZZLE);
    } else {
        d = held || f->jam ? MIN(-mm, MAX(room - f->slack, 0)) : 0;
        f->slack += d;
        if (f->jam) {
            mm = -d;
        } else {
            passed(s, slot, mm + d);
        }
        f->tip += mm;
        if (f->tip < gears(s) - 1) {
            f->tip = gears(s) - 1;              /* out of the gears: they turn on without it */
        }
    }
}

/* ---- the chip's pins ---- */

static void unit_pin_out(void *opaque, int pin, int level)
{
    UnitState *s = opaque;
    int was;

    if (pin < 0 || pin >= ARRAY_SIZE(s->level)) {
        return;
    }
    was = s->level[pin];
    s->level[pin] = level;
    if (level != 1 || was == 1) {
        return;
    }
    /* a rising edge: a step, if that motor's driver is on */
    if (pin == PIN_CAM_STEP && s->level[PIN_CAM_EN] == 0) {
        s->cam += s->level[PIN_CAM_DIR] == 1 ? 1 : -1;
        s->cam_steps++;
        home_update(s);
    } else if (pin == PIN_FEED_STEP && s->level[PIN_FEED_EN] == 0) {
        int ch = cam_channel(s);

        s->feed_steps++;
        if (ch >= 0) {
            feed(s, slot_of(s, ch), (s->level[PIN_FEED_DIR] == 1 ? 1 : -1) / FEED_STEPS_MM);
        }
    }
}

/* what DMA0's channel 1 has sent to TIMER1: the lights' bits as pulse widths, 24 a light, green first */
static void unit_dma_frame(void *opaque, int channel, const uint16_t *data, int n)
{
    UnitState *s = opaque;
    int i, k;

    if (channel != 1) {
        return;
    }
    for (i = 0; i < 4 && (i + 1) * 24 <= n; i++) {
        uint32_t grb = 0;

        for (k = 0; k < 24; k++) {
            grb = grb << 1 | (data[i * 24 + k] > 75);
        }
        s->lights[i] = (grb >> 8 & 0xff) << 16 | (grb >> 16 & 0xff) << 8 | (grb & 0xff);
    }
    s->light_frames++;
}

/*
 * The program's console.  Its log lines and its shell do not go through a UART: it uses
 * SEGGER's RTT, a pair of ring buffers in RAM that a debug probe reads and writes while the
 * chip runs - a block that begins "SEGGER RTT", then the numbers of buffers, then for each
 * buffer its name, place, size, write and read offsets and flags (the program's set-up at
 * 0x0800dab8: one buffer of 0x800 bytes up, one of 0x40 down).  Here the emulator is the
 * probe: it finds the block in the chip's RAM, takes what the program has written and gives
 * it what was typed.
 */
#define RAM_BASE    0x20000000u
#define RAM_SIZE    0x10000u

static uint8_t *ram(UnitState *s)
{
    return memory_region_get_ram_ptr(&s->chip.sram);
}

static bool rtt_ok(UnitState *s, uint32_t at)
{
    return at >= RAM_BASE && at + 0x78 <= RAM_BASE + RAM_SIZE && !memcmp(ram(s) + (at - RAM_BASE), "SEGGER RTT", 11);
}

static void console_look(UnitState *s, int64_t now)
{
    uint8_t *r = ram(s), *up, *down;
    uint32_t buf, size, wr, rd;

    if (!s->has_console) {
        return;
    }
    if (!rtt_ok(s, s->rtt)) {
        uint32_t at;

        s->rtt = 0;
        if (now - s->rtt_looked < 20 * SCALE_MS) {
            return;
        }
        s->rtt_looked = now;
        for (at = 0; at + 0x78 <= RAM_SIZE && !s->rtt; at += 4) {
            if (rtt_ok(s, RAM_BASE + at)) {
                s->rtt = RAM_BASE + at;
            }
        }
        if (!s->rtt) {
            return;
        }
    }
    up = r + (s->rtt - RAM_BASE) + 0x18;
    buf = ldl_le_p(up + 4);
    size = ldl_le_p(up + 8);
    wr = ldl_le_p(up + 12);
    rd = ldl_le_p(up + 16);
    if (buf >= RAM_BASE && size && buf + size <= RAM_BASE + RAM_SIZE && wr < size && rd < size) {
        while (rd != wr) {
            uint32_t n = wr > rd ? wr - rd : size - rd;

            qemu_chr_fe_write_all(&s->console, r + (buf - RAM_BASE) + rd, n);
            rd = (rd + n) % size;
        }
        stl_le_p(up + 16, rd);
    }
    down = r + (s->rtt - RAM_BASE) + 0x60;
    buf = ldl_le_p(down + 4);
    size = ldl_le_p(down + 8);
    wr = ldl_le_p(down + 12);
    rd = ldl_le_p(down + 16);
    if (s->ntyped && buf >= RAM_BASE && size && buf + size <= RAM_BASE + RAM_SIZE && wr < size && rd < size) {
        int n = 0;

        while (n < s->ntyped && (wr + 1) % size != rd) {
            r[(buf - RAM_BASE) + wr] = s->typed[n++];
            wr = (wr + 1) % size;
        }
        stl_le_p(down + 12, wr);
        memmove(s->typed, s->typed + n, s->ntyped - n);
        s->ntyped -= n;
        qemu_chr_fe_accept_input(&s->console);
    }
}

static int console_can_receive(void *opaque)
{
    UnitState *s = opaque;

    return sizeof(s->typed) - s->ntyped;
}

static void console_receive(void *opaque, const uint8_t *buf, int size)
{
    UnitState *s = opaque;

    memcpy(s->typed + s->ntyped, buf, size);
    s->ntyped += size;
}

static void unit_flash_changed(void *opaque)
{
    UnitState *s = opaque;

    s->flash_dirty = true;
    s->flash_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void flash_save(UnitState *s)
{
    if (s->flash_path && !g_file_set_contents(s->flash_path, (const char *)gd32_flash(&s->chip), UNIT_FLASH, NULL)) {
        warn_report("flash: cannot write %s", s->flash_path);
    }
    s->flash_dirty = false;
}

/* ---- time ---- */

static bool motors_on(UnitState *s)
{
    return s->level[PIN_CAM_EN] == 0 || s->level[PIN_FEED_EN] == 0;
}

static void unit_save(UnitState *s, char *out, int max)
{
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

static void unit_tick(void *opaque)
{
    UnitState *s = opaque;
    CfsLink *l = s->link;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i, loaded = 0;

    if (qatomic_read(&l->machine_seq)) {
        double e = l->e_mm;
        uint32_t cuts = qatomic_read(&l->cuts);
        int head = qatomic_read(&l->in_head);

        if (!s->machine_seen) {
            s->machine_seen = true;
            s->e_seen = e;
            s->cuts_seen = cuts;
        }
        if (cuts != s->cuts_seen) {
            /* the cutter cuts the filament of the hot end in the head: the rest stays in the hot end */
            if (qatomic_read(&l->gripped) && head >= 0 && head < 4 && s->f[head].tip > gears(s) + UNIT_CUTTER) {
                s->f[head].tip = gears(s) + UNIT_CUTTER;
            }
            s->cuts_seen = cuts;
        }
        if (e != s->e_seen) {
            if (head >= 0 && head < 4 && in_gears(s, head)) {
                extrude(s, head, e - s->e_seen);
            }
            s->e_seen = e;
        }
    }
    for (i = 0; i < 4; i++) {
        loaded |= at_switch(s, &s->f[i]) << i;
    }
    qatomic_set(&l->loaded, loaded);
    qatomic_set(&l->at_toolhead, 0);
    qatomic_set(&l->box_seq, l->box_seq + 1);

    if (s->fresh) {
        /*
         * The program says nothing about filaments that are at its inlets when it starts: a
         * printer knows them from before.  At the very first start a person puts them in, 5 s
         * after the program has first said something on the line - else the printer would never
         * hear of them.
         */
        bool running = address_space_ldl_le(CPU(s->chip.armv7m.cpu)->as, 0xe000ed08, MEMTXATTRS_UNSPECIFIED, NULL) == 0x08000000 + UNIT_PROGRAM;

        /* ... has answered the printer (put in before the printer listens, it would hear "pre-loaded" without the "put in" before it) */
        if (!running) {
            s->sent_before = s->chip.us_sent;   /* (what the boot loader said) */
        }
        s->running_since = !running || s->chip.us_sent == s->sent_before ? 0 : s->running_since ? s->running_since : now;
        if (s->running_since && now - s->running_since > 5 * NANOSECONDS_PER_SECOND) {
            for (i = 0; i < 4; i++) {
                s->f[i].present = s->put_in[i];
            }
            s->fresh = false;
            s->stored[0] = 0;                   /* written down: it has run */
        }
    }
    console_look(s, now);
    if (s->flash_dirty && now - s->flash_at > 200 * SCALE_MS) {
        flash_save(s);
    }
    if (s->store_path && !s->fresh && !motors_on(s) && now - s->moved_at > 500 * SCALE_MS) {
        char text[sizeof(s->stored)];

        unit_save(s, text, sizeof(text));
        if (strcmp(text, s->stored)) {
            g_file_set_contents(s->store_path, text, -1, NULL);
            strcpy(s->stored, text);
        }
    }
    timer_mod(s->tick, now + UNIT_TICK_NS);
}

static void unit_reset(void *opaque)
{
    UnitState *s = opaque;
    int i;

    gd32_reset(&s->chip);
    for (i = 0; i < ARRAY_SIZE(s->level); i++) {
        s->level[i] = -1;                       /* every pin an input again: the drivers are off by their own resistors */
    }
}

/* ---- the description ---- */

static bool unit_describe(UnitState *s, const char *line)
{
    char word[16], a[64], b[64];
    double v, w;
    unsigned x;
    int i, got;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!strcmp(word, "unit") && sscanf(line, "%*s %63s %63s", a, b) == 2) {
        if (strlen(a) != 24 || strlen(b) != 25) {
            return false;
        }
        for (i = 0; i < 12; i++) {
            if (sscanf(a + 2 * i, "%2x", &x) != 1) {
                return false;
            }
            s->uid[i] = x;
        }
        strcpy(s->version, b);
        s->buffers = strncmp(b, "cfs4_200", 8) != 0;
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
        if (v >= 0 && v <= gears(s) + UNIT_NOZZLE) {
            f->tip = v;
            f->tail = got == 3 && w >= 0 && w <= v ? w : -1;
            if (f->tail >= 0) {
                f->present = false;
            }
        }
        return true;
    }
    /* lines for the model only, or for other boards of the same file */
    return !strcmp(word, "heads") || !strcmp(word, "boot") || !strcmp(word, "tag") || !strcmp(word, "tagused");
}

static void unit_read(UnitState *s, const char *path, bool must, bool only_at)
{
    FILE *f = path ? fopen(path, "r") : NULL;
    char line[256];
    int number = 0;

    if (!f) {
        if (must) {
            error_report("desc: cannot read %s", path ?: "(none given)");
            exit(1);
        }
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        number++;
        if (only_at ? !strncmp(line, "at ", 3) && !unit_describe(s, line) : !unit_describe(s, line)) {
            error_report("%s, line %d: not understood: %s", path, number, g_strchomp(line));
            exit(1);
        }
    }
    fclose(f);
}

/* ---- the machine ---- */

static void unit_load(UnitState *s, const char *what, const char *path, size_t at, size_t max)
{
    g_autofree char *data = NULL;
    gsize len;

    if (!g_file_get_contents(path, &data, &len, NULL) || len < 8 || len > max) {
        error_report("%s: cannot load %s", what, path);
        exit(1);
    }
    memcpy(gd32_flash(&s->chip) + at, data, len);
}

static void unit_init(MachineState *machine)
{
    UnitState *s = UNIT_MACHINE(machine);
    g_autofree char *old = NULL;
    gsize len = 0;
    int i;

    s->path = 700;
    s->reversed = true;
    s->fresh = true;
    for (i = 0; i < 4; i++) {
        s->f[i].tip = 0;
        s->f[i].tail = -1;
        s->f[i].slack = UNIT_BUFFER / 2;
    }
    unit_read(s, s->desc_path, true, false);
    if (!s->version[0]) {
        error_report("desc: %s has no \"unit\" line", s->desc_path);
        exit(1);
    }
    for (i = 0; i < 4 && !s->buffers; i++) {
        s->f[i].slack = 0;
    }
    unit_read(s, s->store_path, false, true);
    unit_save(s, s->stored, sizeof(s->stored));
    for (i = 0; i < 4 && s->fresh; i++) {
        s->put_in[i] = s->f[i].present;
        s->f[i].present = false;
    }

    s->chip.board = s;
    s->chip.pin_out = unit_pin_out;
    s->chip.adc_read = unit_adc_read;
    s->chip.dma_frame = unit_dma_frame;
    s->chip.flash_changed = unit_flash_changed;
    gd32_whole(&s->chip, s->uid, UNIT_FLASH);
    gd32_init(&s->chip, OBJECT(machine), "unit", GD32_F303, serial_hd(0));
    if (serial_hd(1)) {
        qemu_chr_fe_init(&s->console, serial_hd(1), &error_fatal);
        qemu_chr_fe_set_handlers(&s->console, console_can_receive, console_receive, NULL, NULL, s, NULL, true);
        s->has_console = true;
    }

    /* the flash: as it was left, or made now */
    memset(gd32_flash(&s->chip), 0xff, UNIT_FLASH);
    if (s->flash_path && g_file_get_contents(s->flash_path, &old, &len, NULL) && len == UNIT_FLASH) {
        memcpy(gd32_flash(&s->chip), old, len);
    } else if (s->program_path) {
        unit_load(s, "program", s->program_path, UNIT_PROGRAM, UNIT_FLASH - UNIT_PROGRAM - 5 * 0x800);
    }
    if (s->loader_path) {
        memset(gd32_flash(&s->chip), 0xff, UNIT_LOADER_MAX);
        unit_load(s, "loader", s->loader_path, 0, UNIT_LOADER_MAX);
        memcpy(gd32_flash(&s->chip) + UNIT_NAME_AT, s->version, 12);    /* the board this unit is */
    }
    flash_save(s);

    s->link = &s->own_link;
    s->own_link.in_head = -1;
    if (s->link_path) {
        s->link = cpu_clock_share_file(s->link_path, sizeof(CfsLink));
        if (!s->link) {
            error_report("link: cannot share %s", s->link_path);
            exit(1);
        }
    }
    s->cam = CAM_START;
    s->home_level = -1;
    home_update(s);
    for (i = 0; i < 4; i++) {
        s->wheel_level[i] = -1;
        wheel_update(s, i);
    }
    for (i = 0; i < ARRAY_SIZE(s->level); i++) {
        s->level[i] = -1;
    }
    /*
     * The boot loader sleeps between interrupts (and so may a program): under -icount a sleeping
     * chip's time must not fall behind for the sleeps' rounding (the loader ran 4 % slow without).
     */
    icount_idle_catch_up = true;
    armv7m_load_kernel(s->chip.armv7m.cpu, NULL, 0, 0);
    qemu_register_reset(unit_reset, s);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, unit_tick, s);
    timer_mod(s->tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + UNIT_TICK_NS);
}

/* what a person does to the unit: the model's words */
static void unit_set_control(Object *obj, const char *value, Error **errp)
{
    UnitState *s = UNIT_MACHINE(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    int i;

    for (i = 0; words[i]; i++) {
        char letter, what[32];
        Filament *f;

        if (!*words[i]) {
            continue;
        }
        if (sscanf(words[i], "nano=%31s", what) == 1 && (!strcmp(what, "off") || !strcmp(what, "on"))) {
            s->off = !strcmp(what, "off");
            gd32_usart_cut(&s->chip, s->off);
            continue;
        }
        if (sscanf(words[i], "nano_%c=%31s", &letter, what) != 2 || (letter & ~0x20) < 'A' || (letter & ~0x20) > 'D') {
            error_setg(errp, "control: \"%s\" is not something that can be done to a feed unit", words[i]);
            return;
        }
        f = &s->f[(letter & ~0x20) - 'A'];
        if (!strcmp(what, "out")) {
            f->tip = 0;                         /* pulled out of the unit by hand, all of it */
            f->tail = -1;
            f->present = f->jam = f->clog = false;
            f->slack = s->buffers ? UNIT_BUFFER / 2 : 0;
        } else if (!strcmp(what, "in")) {
            if (!f->present) {
                f->tip = 0;
                f->tail = -1;
                f->jam = f->clog = false;
                f->present = true;
            }
        } else if (!strcmp(what, "empty")) {
            if (f->present) {
                f->present = false;             /* the spool's end has passed the inlet; what is ahead of it stays */
                f->tail = f->tip > 0 ? 0 : -1;
            }
        } else if (!strcmp(what, "jam")) {
            f->jam = true;
        } else if (!strcmp(what, "clog")) {
            f->clog = true;
        } else if (!strcmp(what, "ok")) {
            f->jam = f->clog = false;
        } else {
            error_setg(errp, "control: \"%s\" is not something that can be done to a feed unit", words[i]);
            return;
        }
    }
}

/* the machine's stand-in, where no machine shares a file: "e=12.5 in_head=0 gripped=1 cuts=3" */
static void unit_set_couple(Object *obj, const char *value, Error **errp)
{
    UnitState *s = UNIT_MACHINE(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    CfsLink *l = s->link;
    int i;

    for (i = 0; words[i]; i++) {
        double v;

        if (sscanf(words[i], "e=%lf", &v) == 1) {
            l->e_mm = v;
        } else if (sscanf(words[i], "in_head=%lf", &v) == 1) {
            qatomic_set(&l->in_head, (int)v);
        } else if (sscanf(words[i], "gripped=%lf", &v) == 1) {
            qatomic_set(&l->gripped, v != 0);
        } else if (sscanf(words[i], "cuts=%lf", &v) == 1) {
            qatomic_set(&l->cuts, (uint32_t)v);
        } else if (*words[i]) {
            error_setg(errp, "couple: e=MM in_head=N gripped=0|1 cuts=N, not \"%s\"", words[i]);
            return;
        }
    }
    qatomic_set(&l->machine_seq, l->machine_seq + 1);
}

static char *unit_get_status(Object *obj, Error **errp)
{
    UnitState *s = UNIT_MACHINE(obj);
    GString *o = g_string_new(NULL);
    CfsLink *l = s->link;
    /* the program has pointed the chip at its own vector table (the loader leaves it at the flash's start) */
    bool running = address_space_ldl_le(CPU(s->chip.armv7m.cpu)->as, 0xe000ed08, MEMTXATTRS_UNSPECIFIED, NULL) == 0x08000000 + UNIT_PROGRAM;
    int64_t at = ((s->cam % CAM_TURN) + CAM_TURN) % CAM_TURN;
    int i, ch = cam_channel(s);

    g_string_append_printf(o, "{\"time\": %.6f, ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    g_string_append_printf(o, "\"kind\": \"firmware\", \"connected\": %s, \"heads\": 4, \"state\": \"%s\", \"cam\": %d, \"cam_degrees\": %.1f, "
                           "\"cam_home\": %s, \"in_head\": %d, \"gripped\": %s, \"loaded\": %d, \"path\": %g, \"board\": \"%.12s\", "
                           "\"cam_motor\": %s, \"feed_motor\": %s, \"cam_steps\": %" PRIu64 ", \"feed_steps\": %" PRIu64 ", \"flash_writes\": %u, "
                           "\"light_frames\": %u, \"lights\": [",
                           s->off ? "false" : "true", s->off ? "off" : running ? "running" : "boot loader", ch < 0 ? -1 : slot_of(s, ch),
                           at * 360.0 / CAM_TURN, s->home_level ? "false" : "true", qatomic_read(&l->in_head),
                           qatomic_read(&l->gripped) ? "true" : "false", qatomic_read(&l->loaded), s->path, s->version,
                           s->level[PIN_CAM_EN] == 0 ? "true" : "false", s->level[PIN_FEED_EN] == 0 ? "true" : "false",
                           s->cam_steps, s->feed_steps, s->chip.flash_writes, s->light_frames);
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
    g_string_append(o, "]}");
    return g_string_free(o, false);
}

#define UNIT_PATH_PROPERTY(name, field) \
    static char *unit_get_##name(Object *obj, Error **errp) \
    { \
        return g_strdup(UNIT_MACHINE(obj)->field); \
    } \
    static void unit_set_##name(Object *obj, const char *value, Error **errp) \
    { \
        g_free(UNIT_MACHINE(obj)->field); \
        UNIT_MACHINE(obj)->field = g_strdup(value); \
    }

UNIT_PATH_PROPERTY(desc, desc_path)
UNIT_PATH_PROPERTY(flash, flash_path)
UNIT_PATH_PROPERTY(loader, loader_path)
UNIT_PATH_PROPERTY(program, program_path)
UNIT_PATH_PROPERTY(link, link_path)
UNIT_PATH_PROPERTY(store, store_path)

static void unit_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Creality's CFS nano filament unit: its chip with its own program, and its board on the chip's pins";
    mc->init = unit_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->default_cpus = mc->min_cpus = mc->max_cpus = 1;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "desc", unit_get_desc, unit_set_desc);
    object_class_property_set_description(oc, "desc", "The file that describes the unit (the lines of creality_nano.c)");
    object_class_property_add_str(oc, "flash", unit_get_flash, unit_set_flash);
    object_class_property_set_description(oc, "flash", "The chip's flash as a file, kept from run to run");
    object_class_property_add_str(oc, "loader", unit_get_loader, unit_set_loader);
    object_class_property_set_description(oc, "loader", "The boot loader's image, put at the start of the flash");
    object_class_property_add_str(oc, "program", unit_get_program, unit_set_program);
    object_class_property_set_description(oc, "program", "The unit's program, put into a flash that is made new");
    object_class_property_add_str(oc, "link", unit_get_link, unit_set_link);
    object_class_property_set_description(oc, "link", "The file shared with the simulated machine (CfsLink)");
    object_class_property_add_str(oc, "store", unit_get_store, unit_set_store);
    object_class_property_set_description(oc, "store", "A file that keeps where the filaments end");
    object_class_property_add_str(oc, "control", NULL, unit_set_control);
    object_class_property_set_description(oc, "control", "What a person does to the unit: nano_a=out, =in, =empty, =jam, =clog, =ok; nano=off, =on");
    object_class_property_add_str(oc, "couple", NULL, unit_set_couple);
    object_class_property_set_description(oc, "couple", "The machine's stand-in: e=MM in_head=N gripped=0|1 cuts=N");
    object_class_property_add_str(oc, "status", unit_get_status, NULL);
    object_class_property_set_description(oc, "status", "The unit at this moment, as JSON");
}

static const TypeInfo unit_types[] = {
    {
        .name = TYPE_UNIT_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(UnitState),
        .class_init = unit_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(unit_types)
