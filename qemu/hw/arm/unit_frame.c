/*
 * Creality's filament units as their own chips see them: a GD32F303 that runs the unit's real
 * program behind a boot loader of ours, and the unit's board on the chip's pins.  This file is
 * the frame every kind of unit shares; a UnitBoard (unit_frame.h) is one kind's board -
 * nano_board.c the CFS nano's.
 *
 * scribbler has a second way of putting such a unit on a printer's bus: a model that answers the
 * bus as the program would (creality_nano.c, creality_cfs.c).  Here nothing knows the bus: what
 * the unit says is what its program says.  What is NOT real is the world the program runs in
 * (each board file says what it chose) and the boot loader (firmware/unit-boot: ours; Creality's
 * is in no firmware package).
 *
 * usage: qemu-system-arm -M creality-unit,board=NAME,desc=FILE,flash=FILE[,loader=FILE][,program=FILE][,link=FILE][,store=FILE][,index=N]
 *                        -icount shift=3,sleep=on,align=on -serial <the unit's bus> [-serial <the program's console>]
 *        -M cfs-nano-unit,...  is the same with board=nano (the name printers were first made with)
 *
 * flash: the chip's flash as a file, kept from run to run: boot loader, program, and the pages the
 *   program writes its settings to.  Made when it is not there.
 * loader: our boot loader's image (firmware/unit-boot, the variant for this board); put at the start
 *   of the flash at every start, with the block at 0x100 filled in from the description: the board's
 *   name (12 characters) - what the loader says the hardware is.
 * program: the unit's program from the printer's own firmware package, put at the board's program
 *   address when the flash file is made.  Without it the flash has the loader only, and the
 *   printer's power-on tool writes the program.
 * desc: the unit: "unit NUMBER VERSION" (the chip's 12-byte number, 24 hex digits, and the 25
 *   characters the loader says), "selfstart SECONDS" (the loader starts the program by itself so
 *   long after power-on when no tool speaks to it, as a real box does; without: 30 s after the
 *   last frame for it), then the board's own lines (its file says which).
 * link: the file shared with the simulated machine (creality_cfs.h, CfsLink).  Without it the
 *   machine is a stand-in: the property "couple" says where the extruder is and so on.
 * store: where the board writes how it was left, when nothing moves.
 * box: which of the printer's filament boxes it is (from 0): its filament in the head's switch is said as 1 + 4 * box + slot.
 * index: which of the printer's units this is (0..7): how far behind its chip runs is said in the
 *   shared clock file (ScribblerClock.unit_pct[index]), and slows the printer's time as the chips' lag does.
 * The bus: -serial 0.  For a unit on RS-485 the bytes of the chip's USART1; for one on CAN, CAN
 *   frames as 16-byte records (bxcan.h).  -serial 1: the program's log and shell (SEGGER RTT).
 *
 * Properties while it runs (QMP qom-set / qom-get at /machine): control (the model's words, by
 * the board), status (JSON), couple.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "system/cpu-timers.h"
#include "system/address-spaces.h"
#include "hw/core/cpu.h"
#include "exec/cputlb.h"
#include "chardev/char-fe.h"
#include "unit_frame.h"

#define TYPE_UNIT_MACHINE MACHINE_TYPE_NAME("creality-unit")
#define TYPE_NANO_UNIT_MACHINE MACHINE_TYPE_NAME("cfs-nano-unit")
#define UNIT_MACHINE(obj) OBJECT_CHECK(UnitFrame, (obj), TYPE_UNIT_MACHINE)

typedef struct UnitClass {
    MachineClass parent_class;
    const char *default_board;
} UnitClass;
#define UNIT_MACHINE_CLASS(klass) OBJECT_CLASS_CHECK(UnitClass, (klass), TYPE_UNIT_MACHINE)
#define UNIT_MACHINE_GET_CLASS(obj) OBJECT_GET_CLASS(UnitClass, (obj), TYPE_UNIT_MACHINE)

#define UNIT_NAME_AT    0x100           /* the loader's block: the board's name */
#define UNIT_SELF_AT    0x10d           /* ... and the seconds after which it starts the program by itself (0: its own 30) */
#define FLASH_AT        0x08000000u

static const UnitBoard *const unit_boards[] = { &unit_board_nano, &unit_board_nano_can, &unit_board_lite, &unit_board_mini, &unit_board_cfs };

/* ---- for the boards ---- */

bool unit_running(UnitFrame *u)
{
    return address_space_ldl_le(CPU(u->chip.armv7m.cpu)->as, 0xe000ed08, MEMTXATTRS_UNSPECIFIED, NULL) == FLASH_AT + u->board->program;
}

void unit_set_pin(UnitFrame *u, int pin, int level)
{
    gd32_set_pin(&u->chip, pin, level);
}

unsigned unit_volts(UnitFrame *u, double v)
{
    int raw = v / 3.3 * 4095;

    u->noise = u->noise * 1103515245 + 12345;
    raw += (int)(u->noise >> 16 & 7) - 3;       /* a few counts of noise: the programs' debouncing sees real data */
    return CLAMP(raw, 0, 4095);
}

uint8_t *unit_ram(UnitFrame *u)
{
    return memory_region_get_ram_ptr(&u->chip.sram);
}

/* ---- the chip's side ---- */

static void frame_pin_out(void *opaque, int pin, int level)
{
    UnitFrame *u = opaque;
    int was;

    if (pin < 0 || pin >= UNIT_PINS) {
        return;
    }
    was = u->level[pin];
    u->level[pin] = level;
    if (u->pin_log && was != level) {
        /* SCRIBBLER_UNIT_PINS=1: every change of what the chip drives, to find a board's pins at run time */
        fprintf(stderr, "pin P%c%d %d at %.6f\n", 'A' + pin / 16, pin % 16, level, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    }
    if (u->board->pin_out && was != level) {
        u->board->pin_out(u, pin, level, was);
    }
}

static unsigned frame_adc_read(void *opaque, int channel)
{
    UnitFrame *u = opaque;

    return u->board->adc_read ? u->board->adc_read(u, channel) : 0;
}

static void frame_dma_frame(void *opaque, int channel, const uint16_t *data, int n)
{
    UnitFrame *u = opaque;

    if (u->board->dma_frame) {
        u->board->dma_frame(u, channel, data, n);
    }
}

/*
 * The program's console.  Its log lines and its shell do not go through a UART: the programs
 * use SEGGER's RTT, a pair of ring buffers in RAM that a debug probe reads and writes while the
 * chip runs - a block that begins "SEGGER RTT", then the numbers of buffers, then for each
 * buffer its name, place, size, write and read offsets and flags.  Here the emulator is the
 * probe: it finds the block in the chip's RAM by its signature (the programs build the text at
 * run time, each at a place of its own), takes what the program has written to its first
 * buffer up and gives the first buffer down what was typed.
 */
#define RAM_BASE    0x20000000u
#define RAM_SIZE    0x10000u

static bool rtt_ok(UnitFrame *u, uint32_t at)
{
    return at >= RAM_BASE && at + 0x78 <= RAM_BASE + RAM_SIZE && !memcmp(unit_ram(u) + (at - RAM_BASE), "SEGGER RTT", 11);
}

static void console_look(UnitFrame *u, int64_t now)
{
    uint8_t *r = unit_ram(u), *up, *down;
    uint32_t buf, size, wr, rd, nup;

    if (!u->has_console) {
        return;
    }
    if (!rtt_ok(u, u->rtt)) {
        uint32_t at;

        u->rtt = 0;
        if (now - u->rtt_looked < 20 * SCALE_MS) {
            return;
        }
        u->rtt_looked = now;
        for (at = 0; at + 0x78 <= RAM_SIZE && !u->rtt; at += 4) {
            if (rtt_ok(u, RAM_BASE + at)) {
                u->rtt = RAM_BASE + at;
            }
        }
        if (!u->rtt) {
            return;
        }
    }
    nup = ldl_le_p(r + (u->rtt - RAM_BASE) + 0x10);
    up = r + (u->rtt - RAM_BASE) + 0x18;
    buf = ldl_le_p(up + 4);
    size = ldl_le_p(up + 8);
    wr = ldl_le_p(up + 12);
    rd = ldl_le_p(up + 16);
    if (buf >= RAM_BASE && size && buf + size <= RAM_BASE + RAM_SIZE && wr < size && rd < size) {
        while (rd != wr) {
            uint32_t n = wr > rd ? wr - rd : size - rd;

            qemu_chr_fe_write_all(&u->console, r + (buf - RAM_BASE) + rd, n);
            rd = (rd + n) % size;
        }
        stl_le_p(up + 16, rd);
    }
    /* the first buffer down comes after all the buffers up (24 bytes each) */
    if (nup < 1 || nup > 8) {
        return;
    }
    down = r + (u->rtt - RAM_BASE) + 0x18 + 24 * nup;
    if (down + 24 > r + RAM_SIZE) {
        return;
    }
    buf = ldl_le_p(down + 4);
    size = ldl_le_p(down + 8);
    wr = ldl_le_p(down + 12);
    rd = ldl_le_p(down + 16);
    if (u->ntyped && buf >= RAM_BASE && size && buf + size <= RAM_BASE + RAM_SIZE && wr < size && rd < size) {
        int n = 0;

        while (n < u->ntyped && (wr + 1) % size != rd) {
            r[(buf - RAM_BASE) + wr] = u->typed[n++];
            wr = (wr + 1) % size;
        }
        stl_le_p(down + 12, wr);
        memmove(u->typed, u->typed + n, u->ntyped - n);
        u->ntyped -= n;
        qemu_chr_fe_accept_input(&u->console);
    }
}

static int console_can_receive(void *opaque)
{
    UnitFrame *u = opaque;

    return sizeof(u->typed) - u->ntyped;
}

static void console_receive(void *opaque, const uint8_t *buf, int size)
{
    UnitFrame *u = opaque;

    memcpy(u->typed + u->ntyped, buf, size);
    u->ntyped += size;
}

static void frame_flash_changed(void *opaque)
{
    UnitFrame *u = opaque;

    u->flash_dirty = true;
    u->flash_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void flash_save(UnitFrame *u)
{
    if (u->flash_path && !g_file_set_contents(u->flash_path, (const char *)gd32_flash(&u->chip), u->board->flash_size, NULL)) {
        warn_report("flash: cannot write %s", u->flash_path);
    }
    u->flash_dirty = false;
}

/* ---- a unit on CAN: CAN0's bus is the socket to the printer's, a frame a record ---- */

static void frame_can_sent(void *opaque, const BxCanFrame *f)
{
    UnitFrame *u = opaque;
    uint8_t rec[BXCAN_RECORD];

    if (u->off) {
        return;                                 /* the cable is out */
    }
    bxcan_pack(f, rec);
    qemu_chr_fe_write_all(&u->bus, rec, sizeof(rec));
}

static int bus_can_receive(void *opaque)
{
    UnitFrame *u = opaque;

    return sizeof(u->bus_in) - u->bus_have;
}

static void bus_receive(void *opaque, const uint8_t *buf, int size)
{
    UnitFrame *u = opaque;

    while (size > 0) {
        int n = MIN(size, (int)sizeof(u->bus_in) - u->bus_have);

        memcpy(u->bus_in + u->bus_have, buf, n);
        u->bus_have += n;
        buf += n;
        size -= n;
        if (u->bus_have == sizeof(u->bus_in)) {
            BxCanFrame f;

            bxcan_unpack(u->bus_in, &f);
            u->bus_have = 0;
            if (!u->off) {
                gd32_can_receive(&u->chip, &f);     /* (a frame its filters do not take: as on a bus, nobody minds) */
            }
        }
    }
}

/* ---- time ---- */

static void frame_tick(void *opaque)
{
    UnitFrame *u = opaque;
    const UnitBoard *b = u->board;
    CfsLink *l = u->link;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (qatomic_read(&l->machine_seq)) {
        double e = l->e_mm;
        uint32_t cuts = qatomic_read(&l->cuts);

        if (!u->machine_seen) {
            u->machine_seen = true;
            u->e_seen = e;
            u->cuts_seen = cuts;
        }
        if (b->machine && (cuts != u->cuts_seen || e != u->e_seen)) {
            b->machine(u, e - u->e_seen, cuts != u->cuts_seen, qatomic_read(&l->in_head), qatomic_read(&l->gripped));
        }
        u->cuts_seen = cuts;
        u->e_seen = e;
    }
    if (b->tick) {
        b->tick(u, now);
    }
    if (b->loaded) {
        qatomic_set(&l->loaded, b->loaded(u));
    }
    {
        /*
         * "A filament of mine is in the tool head's switch": 1 + 4 * box + slot.  Several units
         * share the field (the i7's lite and mini): each sets it when it has the filament there
         * and clears it only when it was its own - else they would take turns, and the printer
         * saw its switch flicker (it sent the mini's stage 2 again and again: key1101).
         */
        int mine = b->at_toolhead ? b->at_toolhead(u) : 0, said = qatomic_read(&l->at_toolhead);

        if (mine) {
            qatomic_set(&l->at_toolhead, mine + 4 * (int)u->box);
        } else if (said > 4 * (int)u->box && said <= 4 * (int)u->box + 4) {
            qatomic_set(&l->at_toolhead, 0);
        }
    }
    qatomic_set(&l->box_seq, l->box_seq + 1);

    console_look(u, now);
    if (u->flash_dirty && now - u->flash_at > 200 * SCALE_MS) {
        flash_save(u);
    }
    if (u->store_path && b->save && !u->store_held && (!b->resting || b->resting(u)) && now - u->moved_at > 500 * SCALE_MS) {
        char text[sizeof(u->stored)];

        b->save(u, text, sizeof(text));
        if (strcmp(text, u->stored)) {
            g_file_set_contents(u->store_path, text, -1, NULL);
            strcpy(u->stored, text);
        }
    }
    timer_mod(u->tick, now + UNIT_TICK_NS);
}

/*
 * How far behind the host's time the chip runs, measured each millisecond; and the factor it
 * asks the printer's time to be slowed by, as the printer's chips (printer_boards.c lag_tick())
 * and the i8's controller core (t113_c906.c) do: more than 1.5 ms behind, 3 % slower every
 * millisecond, at most SCRIBBLER_LAG_SLOW times; within half a millisecond, 2 % faster.  Said in
 * the shared clock file (ScribblerClock.unit_pct[index]) and, each 10 s while it ran behind, on
 * standard error.  A unit's program keeps time with the printer (its answers' deadlines, the
 * motors' steps under the printer's moves), so it must not fall behind unseen.
 */
#define LAG_TICK_NS     SCALE_MS
#define LAG_REPORT_NS   (10 * NANOSECONDS_PER_SECOND)
#define LAG_FREE_US     1500
#define LAG_CLOSE_US    500

static void frame_lag_tick(void *opaque)
{
    UnitFrame *u = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t lag = MAX((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT) - now) / 1000, 0);
    int cur = MAX(u->lag_pct, 100);
    int want = lag > LAG_FREE_US ? MIN(u->lag_max_pct, cur + cur * 3 / 100 + 1) :
               lag < LAG_CLOSE_US ? MAX(100, cur - cur * 2 / 100 - 1) : cur;

    u->lag_us = lag;
    u->lag_max_us = MAX(u->lag_max_us, lag);
    u->lag_sum_us += lag;
    u->lag_ticks++;
    u->lag_behind_ticks += lag > LAG_FREE_US;
    if (want != cur) {
        if (cur <= 100) {
            u->lag_slow_since = now;
            u->lag_peak_pct = u->lag_peak_us = 0;
        }
        u->lag_peak_pct = MAX(u->lag_peak_pct, want);
        u->lag_peak_us = MAX(u->lag_peak_us, lag);
        u->lag_pct = want > 100 ? want : 0;
        if (u->index < SCRIBBLER_CLOCK_UNITS) {
            qatomic_set(&cpu_clock_shared()->unit_pct[u->index], u->lag_pct);
        }
        if (want <= 100) {
            fprintf(stderr, "unit %u behind at %.3f s: up to %.1f ms; time passed at down to 1/%.3g for %.2f s\n", u->index,
                    now / 1e9, u->lag_peak_us / 1e3, u->lag_peak_pct / 100.0, (now - u->lag_slow_since) / 1e9);
        }
    } else if (want > 100) {
        u->lag_peak_us = MAX(u->lag_peak_us, lag);
    }
    if (now >= u->lag_report_at) {
        if (u->lag_max_us > LAG_FREE_US) {
            fprintf(stderr, "unit %u lag %.1f-%.1f s: mean %.2f ms, at most %.2f ms behind; over 1.5 ms in %.1f %% of the time\n", u->index,
                    u->lag_since / 1e9, now / 1e9, u->lag_sum_us / 1e3 / MAX(u->lag_ticks, 1), u->lag_max_us / 1e3,
                    100.0 * u->lag_behind_ticks / MAX(u->lag_ticks, 1));
        }
        u->lag_since = now;
        u->lag_report_at = now + LAG_REPORT_NS;
        u->lag_max_us = u->lag_sum_us = u->lag_ticks = u->lag_behind_ticks = 0;
    }
    timer_mod(u->lag_timer, now + LAG_TICK_NS);
}

static void frame_reset(void *opaque)
{
    UnitFrame *u = opaque;
    int i;

    gd32_reset(&u->chip);
    for (i = 0; i < UNIT_PINS; i++) {
        u->level[i] = -1;                       /* every pin an input again: the drivers are off by their own resistors */
    }
    if (u->board->reset) {
        u->board->reset(u);
    }
}

/* ---- the description ---- */

static bool frame_describe(UnitFrame *u, const char *line, bool store)
{
    char word[16], a[64], b[64];
    unsigned x;
    int i;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!store && !strcmp(word, "unit") && sscanf(line, "%*s %63s %63s", a, b) == 2) {
        if (strlen(a) != 24 || strlen(b) != 25) {
            return false;
        }
        for (i = 0; i < 12; i++) {
            if (sscanf(a + 2 * i, "%2x", &x) != 1) {
                return false;
            }
            u->uid[i] = x;
        }
        strcpy(u->version, b);
        u->has_unit_line = true;
    }
    if (!store && !strcmp(word, "selfstart")) {
        /* the loader starts the program by itself so many seconds after power-on when nobody speaks to it (a real box's manner) */
        if (sscanf(line, "%*s %u", &x) != 1 || x > 250) {
            return false;
        }
        u->self_start = x;
        return true;
    }
    /* the board sees every line, the "unit" line too (its version says which board it is) */
    return u->board->describe ? u->board->describe(u, line, store) || (!store && !strcmp(word, "unit")) : !strcmp(word, "unit");
}

static void frame_read(UnitFrame *u, const char *path, bool must, bool store)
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
        if (!frame_describe(u, line, store)) {
            error_report("%s, line %d: not understood: %s", path, number, g_strchomp(line));
            exit(1);
        }
    }
    fclose(f);
}

/* ---- the machine ---- */

static void frame_load(UnitFrame *u, const char *what, const char *path, size_t at, size_t max)
{
    g_autofree char *data = NULL;
    gsize len;

    if (!g_file_get_contents(path, &data, &len, NULL) || len < 8 || len > max) {
        error_report("%s: cannot load %s", what, path);
        exit(1);
    }
    memcpy(gd32_flash(&u->chip) + at, data, len);
}

static void frame_init(MachineState *machine)
{
    UnitFrame *u = UNIT_MACHINE(machine);
    const char *want = u->board_name ?: UNIT_MACHINE_GET_CLASS(machine)->default_board;
    const UnitBoard *b = NULL;
    g_autofree char *old = NULL;
    gsize len = 0;
    int i;

    for (i = 0; i < ARRAY_SIZE(unit_boards) && want; i++) {
        if (!strcmp(unit_boards[i]->name, want)) {
            b = unit_boards[i];
        }
    }
    if (!b) {
        g_autoptr(GString) names = g_string_new(NULL);

        for (i = 0; i < ARRAY_SIZE(unit_boards); i++) {
            g_string_append_printf(names, "%s%s", i ? ", " : "", unit_boards[i]->name);
        }
        error_report("board: %s is not a unit known here (%s)", want ?: "(none given)", names->str);
        exit(1);
    }
    /*
     * The units' programs read their peripherals in tight loops (RT-Thread's microsecond delays
     * read SysTick's count; the units bit-bang their I2C buses): QEMU's way with a device read in
     * the middle of a block - the block run again up to it - cost the CFS lite's emulator a
     * whole host core (perf: cpu_restore_state_from_tb, the MMIO path).  As the H737 and E230
     * chips do: done in place (SCRIBBLER_IO_IN_PLACE=0: QEMU's way).
     */
    tcg_io_in_place = g_strcmp0(scribbler_getenv("IO_IN_PLACE"), "0") != 0;
    /* ... and a read of SysTick's count is a step of a busy wait: 1 us (SCRIBBLER_UNIT_VAL_WAIT=ns; 0: none) */
    u->chip.st_val_wait_ns = scribbler_getenv("UNIT_VAL_WAIT") ? atoi(scribbler_getenv("UNIT_VAL_WAIT")) : 1000;
    u->board = b;
    u->b = g_malloc0(MAX(b->state_size, 1));
    u->pin_log = g_strcmp0(scribbler_getenv("UNIT_PINS"), "1") == 0;
    for (i = 0; i < UNIT_PINS; i++) {
        u->level[i] = -1;
    }
    if (b->init) {
        b->init(u);
    }
    frame_read(u, u->desc_path, true, false);
    if (!u->has_unit_line) {
        error_report("desc: %s has no \"unit\" line", u->desc_path);
        exit(1);
    }
    frame_read(u, u->store_path, false, true);
    if (b->save) {
        b->save(u, u->stored, sizeof(u->stored));
    }

    u->chip.board = u;
    u->chip.pin_out = frame_pin_out;
    u->chip.adc_read = frame_adc_read;
    u->chip.dma_frame = frame_dma_frame;
    u->chip.flash_changed = frame_flash_changed;
    gd32_whole(&u->chip, u->uid, b->flash_size);
    if (b->link == UNIT_LINK_CAN0) {
        gd32_init(&u->chip, OBJECT(machine), "unit", GD32_F303, NULL);
        u->chip.can_sent = frame_can_sent;
        if (serial_hd(0)) {
            qemu_chr_fe_init(&u->bus, serial_hd(0), &error_fatal);
            qemu_chr_fe_set_handlers(&u->bus, bus_can_receive, bus_receive, NULL, NULL, u, NULL, true);
        }
    } else {
        gd32_init(&u->chip, OBJECT(machine), "unit", GD32_F303, serial_hd(0));
    }
    if (serial_hd(1)) {
        qemu_chr_fe_init(&u->console, serial_hd(1), &error_fatal);
        qemu_chr_fe_set_handlers(&u->console, console_can_receive, console_receive, NULL, NULL, u, NULL, true);
        u->has_console = true;
    }

    /* the flash: as it was left, or made now */
    memset(gd32_flash(&u->chip), 0xff, b->flash_size);
    if (u->flash_path && g_file_get_contents(u->flash_path, &old, &len, NULL) && len == b->flash_size) {
        memcpy(gd32_flash(&u->chip), old, len);
    } else if (u->program_path) {
        frame_load(u, "program", u->program_path, b->program, b->flash_size - b->program - b->data_pages);
    }
    if (u->loader_path) {
        memset(gd32_flash(&u->chip), 0xff, b->loader_max);
        frame_load(u, "loader", u->loader_path, 0, b->loader_max);
        memcpy(gd32_flash(&u->chip) + UNIT_NAME_AT, u->version, 12);    /* the board this unit is */
        gd32_flash(&u->chip)[UNIT_SELF_AT] = u->self_start;
    }
    flash_save(u);

    u->link = &u->own_link;
    u->own_link.in_head = -1;
    if (u->link_path) {
        u->link = cpu_clock_share_file(u->link_path, sizeof(CfsLink));
        if (!u->link) {
            error_report("link: cannot share %s", u->link_path);
            exit(1);
        }
    }
    if (b->start) {
        b->start(u);
    }
    /*
     * The boot loader sleeps between interrupts (and so may a program): under -icount a sleeping
     * chip's time must not fall behind for the sleeps' rounding (the loader ran 4 % slow without).
     */
    icount_idle_catch_up = true;
    armv7m_load_kernel(u->chip.armv7m.cpu, NULL, 0, 0);
    qemu_register_reset(frame_reset, u);
    u->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, frame_tick, u);
    timer_mod(u->tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + UNIT_TICK_NS);

    u->lag_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, frame_lag_tick, u);
    u->lag_report_at = LAG_REPORT_NS;
    {
        const char *lim = scribbler_getenv("LAG_SLOW");

        u->lag_max_pct = lim && atof(lim) >= 1 ? atof(lim) * 100 + 0.5 : 2000;
    }
    timer_mod(u->lag_timer, LAG_TICK_NS);
}

/* what a person does to the unit: the model's words ("nano_a=out nano=off"), each to the board */
static void frame_set_control(Object *obj, const char *value, Error **errp)
{
    UnitFrame *u = UNIT_MACHINE(obj);
    const char *prefix = u->board->control_prefix ?: "";
    size_t plen = strlen(prefix);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    int i;

    for (i = 0; words[i]; i++) {
        const char *w = words[i], *what;
        int slot = -1;

        if (!*w) {
            continue;
        }
        if (plen && !strncmp(w, prefix, plen) && w[plen] == '=') {
            what = w + plen + 1;
            if (!strcmp(what, "off") || !strcmp(what, "on")) {
                u->off = !strcmp(what, "off");
                gd32_usart_cut(&u->chip, u->off);
                continue;
            }
        } else if (plen && !strncmp(w, prefix, plen) && w[plen] == '_' && w[plen + 1] && w[plen + 2] == '=') {
            slot = (w[plen + 1] & ~0x20) - 'A';     /* nano_a=out */
            what = w + plen + 3;
        } else if (plen && !strncmp(w, prefix, plen) && w[plen] && w[plen] != '_' && w[plen + 1] == '=') {
            slot = (w[plen] & ~0x20) - 'A';         /* cfs1a=out */
            what = w + plen + 2;
        } else {
            what = NULL;
        }
        if (!what || slot < -1 || slot > 7 || !u->board->control || !u->board->control(u, slot, what, errp)) {
            if (errp && !*errp) {
                error_setg(errp, "control: \"%s\" is not something that can be done to a %s", w, u->board->title);
            }
            return;
        }
    }
}

/* the machine's stand-in, where no machine shares a file: "e=12.5 in_head=0 gripped=1 cuts=3" */
static void frame_set_couple(Object *obj, const char *value, Error **errp)
{
    UnitFrame *u = UNIT_MACHINE(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    CfsLink *l = u->link;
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

static char *frame_get_status(Object *obj, Error **errp)
{
    UnitFrame *u = UNIT_MACHINE(obj);
    GString *o = g_string_new(NULL);

    g_string_append_printf(o, "{\"time\": %.6f, \"kind\": \"firmware\", \"unit\": \"%s\", \"connected\": %s, \"state\": \"%s\", "
                           "\"board\": \"%.12s\", \"version\": \"%s\", \"flash_writes\": %u, \"lag_ms\": %.2f, \"slow\": %.2f",
                           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, u->board->name, u->off ? "false" : "true",
                           u->off ? "off" : unit_running(u) ? "running" : "boot loader", u->version, u->version,
                           u->chip.flash_writes, u->lag_us / 1e3, MAX(u->lag_pct, 100) / 100.0);
    if (u->board->status) {
        u->board->status(u, o);
    }
    g_string_append(o, "}");
    return g_string_free(o, false);
}

#define UNIT_PATH_PROPERTY(name, field) \
    static char *frame_get_##name(Object *obj, Error **errp) \
    { \
        return g_strdup(UNIT_MACHINE(obj)->field); \
    } \
    static void frame_set_##name(Object *obj, const char *value, Error **errp) \
    { \
        g_free(UNIT_MACHINE(obj)->field); \
        UNIT_MACHINE(obj)->field = g_strdup(value); \
    }

UNIT_PATH_PROPERTY(board, board_name)
UNIT_PATH_PROPERTY(desc, desc_path)
UNIT_PATH_PROPERTY(flash, flash_path)
UNIT_PATH_PROPERTY(loader, loader_path)
UNIT_PATH_PROPERTY(program, program_path)
UNIT_PATH_PROPERTY(link, link_path)
UNIT_PATH_PROPERTY(store, store_path)

static void frame_get_box(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &UNIT_MACHINE(obj)->box, errp);
}

static void frame_set_box(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t n;

    if (visit_type_uint32(v, name, &n, errp)) {
        UNIT_MACHINE(obj)->box = n;
    }
}

static void frame_get_index(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &UNIT_MACHINE(obj)->index, errp);
}

static void frame_set_index(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t n;

    if (visit_type_uint32(v, name, &n, errp)) {
        if (n >= SCRIBBLER_CLOCK_UNITS) {
            error_setg(errp, "index: 0 to %d", SCRIBBLER_CLOCK_UNITS - 1);
            return;
        }
        UNIT_MACHINE(obj)->index = n;
    }
}

static void frame_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "A filament unit of Creality's: its chip with its own program, and its board on the chip's pins (board=NAME)";
    mc->init = frame_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->default_cpus = mc->min_cpus = mc->max_cpus = 1;
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "board", frame_get_board, frame_set_board);
    object_class_property_set_description(oc, "board", "Which unit's board: nano (on RS-485), nano-can (the CAN builds, cfs4_015), lite, mini, cfs (the first CFS box, cfs0)");
    object_class_property_add_str(oc, "desc", frame_get_desc, frame_set_desc);
    object_class_property_set_description(oc, "desc", "The file that describes the unit (the lines of the unit's model)");
    object_class_property_add_str(oc, "flash", frame_get_flash, frame_set_flash);
    object_class_property_set_description(oc, "flash", "The chip's flash as a file, kept from run to run");
    object_class_property_add_str(oc, "loader", frame_get_loader, frame_set_loader);
    object_class_property_set_description(oc, "loader", "The boot loader's image, put at the start of the flash");
    object_class_property_add_str(oc, "program", frame_get_program, frame_set_program);
    object_class_property_set_description(oc, "program", "The unit's program, put into a flash that is made new");
    object_class_property_add_str(oc, "link", frame_get_link, frame_set_link);
    object_class_property_set_description(oc, "link", "The file shared with the simulated machine (CfsLink)");
    object_class_property_add_str(oc, "store", frame_get_store, frame_set_store);
    object_class_property_set_description(oc, "store", "A file that keeps how the unit was left");
    object_class_property_add(oc, "index", "uint32", frame_get_index, frame_set_index, NULL, NULL);
    object_class_property_set_description(oc, "index", "Which of the printer's units this is, 0 to 7 (its lag in the shared clock file)");
    object_class_property_add(oc, "box", "uint32", frame_get_box, frame_set_box, NULL, NULL);
    object_class_property_set_description(oc, "box", "Which of the printer's filament boxes this is, from 0 (CfsLink.at_toolhead says 1 + 4 * box + slot)");
    object_class_property_add_str(oc, "control", NULL, frame_set_control);
    object_class_property_set_description(oc, "control", "What a person does to the unit (the board's words: nano_a=out, ...; nano=off, =on)");
    object_class_property_add_str(oc, "couple", NULL, frame_set_couple);
    object_class_property_set_description(oc, "couple", "The machine's stand-in: e=MM in_head=N gripped=0|1 cuts=N");
    object_class_property_add_str(oc, "status", frame_get_status, NULL);
    object_class_property_set_description(oc, "status", "The unit at this moment, as JSON");
}

static void nano_unit_class_init(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = "Creality's CFS nano filament unit: its chip with its own program, and its board on the chip's pins "
                              "(creality-unit with board=nano)";
    UNIT_MACHINE_CLASS(oc)->default_board = "nano";
}

static const TypeInfo frame_types[] = {
    {
        .name = TYPE_UNIT_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(UnitFrame),
        .class_size = sizeof(UnitClass),
        .class_init = frame_class_init,
        .interfaces = arm_machine_interfaces,
    }, {
        .name = TYPE_NANO_UNIT_MACHINE,
        .parent = TYPE_UNIT_MACHINE,
        .class_init = nano_unit_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(frame_types)
