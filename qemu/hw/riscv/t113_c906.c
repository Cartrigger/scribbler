/*
 * The Allwinner T113's own RISC-V core (a T-Head C906) as Creality's SPARKX i8 uses it on its
 * own board (CR3SUF030C10): Klipper's main controller ("mcu", the dictionary's
 * "sun8iw20p1"), a program Linux hands the core by remoteproc (/lib/firmware/amp_rv0.bin, an
 * ELF that is never changed by Linux: its .text runs at 0x42300000).  Linux and this core
 * share the chip; here the core is an emulator of its own, beside the board's, as the GD32
 * chips are: what the program uses of the chip is made here a second time.
 *
 * usage: qemu-system-riscv64 -M t113-c906[,control=CHARDEV] -kernel amp_rv0.bin
 *        -icount shift=3,sleep=on,align=on -serial ... (the first -serial is UART2)
 *
 * What the program uses (read out of amp_rv0.bin 2.0.0.16, ~/scribbler-work/src/i8-bringup.md B.1):
 * - memory 0x42300000.. (code, data, its heap) and a stack page at 0x432fe000;
 * - T-Head's PLIC at 0x10000000 (sifive_plic's layout; only IRQ 20, UART2, is enabled) and
 *   the CLINT's machine timer at 0x14004000 (time by rdtime, 24 MHz);
 * - UART2 at 0x02500800: a 16550 with registers 4 bytes apart and the DesignWare extras the
 *   program reads - USR (0x7c: it sends while bit 1, "transmit FIFO not full", is set) and
 *   HALT (0xa4: it waits for bit 2 to clear after a divisor change);
 * - the clock controller (0x02001000): it reads PLL_PERI0, PSI/AHB, APB0/1 and its own clock's
 *   mux, and sets the UART's and the ADCs' gates.  Everything reads 0 until written: every
 *   clock is then the 24 MHz crystal, which is the frequency the program reckons with (its
 *   CLOCK_FREQ), and the UART divisor (APB1 + 1843200) / 3686400 comes out as 7;
 * - the pin controller (0x02000000; t113.c's layout: port n's registers at n * 0x30, data at
 *   0x10): written values kept, inputs read 0 - nothing drives this core's pins yet;
 * - the general-purpose ADC (0x02009000; channel 0 = Klipper's ADC0, the bed's thermistor) and
 *   the touch-panel ADC (0x02009c00; ADC2-5): fixed readings for now, ADC0 a bed at about 25 C.
 *   The simulator does not reach this core yet (~/scribbler-work/src/i8-bringup.md, part C).
 * Anything else in 0x02000000-0x03ffffff reads 0 (-d unimp shows it); the program does not use
 * the message box, the vrings or 0x06010000.
 *
 * Run and hold: Linux starts and stops the core by its reset line (the clock controller's
 * 0xf20 bit 0, under the key 0x16aa).  With control=CHARDEV the board's emulator says on that
 * line 'R' (released: the core starts again from its reset, the program loaded anew) or 'H'
 * (held: the core stands still).  Start such an emulator with -S: the core is held until the
 * board releases it.
 *
 * Time: under -icount, with the shared slow-clock file as the GD32 chips (SCRIBBLER_CLOCK_FILE).
 * How far behind the host's time this core falls is measured each millisecond and said on
 * standard error (each 10 s, while it ran behind) and in the property "lag".  And it slows
 * time for all of the printer's emulators as the GD32 chips' lag does (printer_boards.c
 * lag_tick(): more than 1.5 ms behind, 3 % slower every millisecond, at most SCRIBBLER_LAG_SLOW
 * times; within half a millisecond, 2 % faster), through ScribblerClock.core_pct.  The program
 * never waits for an interrupt and toggles mstatus all the time, so it needs most of a host
 * core: on a host busy with other emulators (2026-12-01, load 9-11 on 10 cores with two
 * threads each) it fell 10 s behind within a minute and Klipper stopped with "Rescheduled
 * timer in the past" on it - nothing else saw it.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qemu/fifo8.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/riscv/machines-qom.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/sifive_plic.h"
#include "hw/char/serial-mm.h"
#include "chardev/char-fe.h"
#include "system/system.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "system/cpu-timers.h"
#include "target/riscv/cpu.h"
#include "elf.h"

#define TYPE_T113_C906_MACHINE MACHINE_TYPE_NAME("t113-c906")
OBJECT_DECLARE_SIMPLE_TYPE(C906State, T113_C906_MACHINE)

#define C906_RAM        0x42300000u     /* c906_ddr@42300000 (6 MiB) up to the stack page's end */
#define C906_RAM_SIZE   (16 * MiB)      /* ... 0x43300000: the stack is at 0x432fe000 */
#define C906_PLIC       0x10000000u
#define C906_PLIC_SIZE  0x04000000u
#define C906_CLINT      0x14000000u
#define C906_IO         0x02000000u
#define C906_PIO        0x02000000u
#define C906_CCU        0x02001000u
#define C906_GPADC      0x02009000u
#define C906_TPADC      0x02009c00u
#define C906_UART2      0x02500800u
#define C906_IRQ_UART2  20
#define C906_PLIC_SOURCES 256
#define C906_TIMEBASE   24000000

#define LAG_TICK_NS     SCALE_MS
#define LAG_REPORT_NS   (10 * NANOSECONDS_PER_SECOND)
#define LAG_FREE_US     1500
#define LAG_CLOSE_US    500

struct C906State {
    MachineState parent_obj;

    RISCVHartArrayState cpus;
    DeviceState *plic;
    SerialMM *uart;
    MemoryRegion uart_dw, pio, ccu, gpadc, tpadc;
    uint32_t uart_halt;
    uint32_t pio_regs[0x400 / 4];
    uint32_t ccu_regs[0x1000 / 4];
    uint32_t gpadc_regs[0x400 / 4];
    uint32_t tpadc_regs[0x400 / 4];
    uint16_t adc[6];                    /* the readings of ADC0 to ADC5, 12 bits */

    char *control_id;                   /* the run/hold line from the board's emulator */
    CharFrontend control;
    bool released;

    QEMUTimer *lag_timer;
    int64_t lag_us, lag_max_us, lag_report_at, lag_since;
    int64_t lag_sum_us, lag_ticks, lag_behind_ticks;
    int lag_pct, lag_max_pct, lag_peak_pct;   /* the factor asked for; its ceiling (SCRIBBLER_LAG_SLOW); this episode's highest */
    int64_t lag_slow_since, lag_peak_us;
};

/* ---- UART2's DesignWare registers beside the 16550's (0x20 onwards) */

static uint64_t c906_uart_dw_read(void *opaque, hwaddr addr, unsigned size)
{
    C906State *s = opaque;
    SerialState *u = &s->uart->serial;

    switch (addr + 0x20) {
    case 0x7c:  /* USR: busy 0, transmit FIFO not full, transmit FIFO empty, receive FIFO not empty */
        return (fifo8_is_full(&u->xmit_fifo) ? 0 : 0x02) | (fifo8_is_empty(&u->xmit_fifo) ? 0x04 : 0) |
               (u->lsr & 0x01 ? 0x08 : 0);
    case 0x80:  /* TFL */
        return fifo8_num_used(&u->xmit_fifo);
    case 0x84:  /* RFL */
        return fifo8_num_used(&u->recv_fifo);
    case 0xa4:  /* HALT: a change of the divisor is taken at once */
        return s->uart_halt & ~0x04u;
    default:
        return 0;
    }
}

static void c906_uart_dw_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    C906State *s = opaque;

    if (addr + 0x20 == 0xa4) {
        s->uart_halt = value;
    }
}

static const MemoryRegionOps c906_uart_dw_ops = {
    .read = c906_uart_dw_read,
    .write = c906_uart_dw_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ---- registers that keep what is written: the pins, the clock controller */

static uint64_t c906_keep_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t *regs = opaque;

    return regs[addr / 4] >> (addr % 4 * 8);
}

static void c906_keep_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    uint32_t *regs = opaque;

    if (size == 4) {
        regs[addr / 4] = value;
    } else {
        regs[addr / 4] = deposit32(regs[addr / 4], addr % 4 * 8, size * 8, value);
    }
}

static const MemoryRegionOps c906_keep_ops = {
    .read = c906_keep_read,
    .write = c906_keep_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * ---- the two ADCs.  GPADC: 0x04 control, 0x08 channel enable, 0x38 data-ready status (one
 * bit a channel, written 1 to clear), 0x80 + 4n channel n's data.  The program reads a channel
 * once its bit is set: here every enabled channel's is.  TPADC (ADC2-5 here): 0x14 bit 16 says
 * its FIFO holds a sample, 0x24 is the sample.
 */
static uint64_t c906_gpadc_read(void *opaque, hwaddr addr, unsigned size)
{
    C906State *s = opaque;

    if (addr == 0x38) {
        return s->gpadc_regs[0x08 / 4] & 0xffff;
    }
    if (addr >= 0x80 && addr < 0x88) {
        return s->adc[(addr - 0x80) / 4] & 0xfff;
    }
    return s->gpadc_regs[addr / 4];
}

static void c906_gpadc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    C906State *s = opaque;

    if (addr != 0x38) {
        s->gpadc_regs[addr / 4] = value;
    }
}

static const MemoryRegionOps c906_gpadc_ops = {
    .read = c906_gpadc_read,
    .write = c906_gpadc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t c906_tpadc_read(void *opaque, hwaddr addr, unsigned size)
{
    C906State *s = opaque;
    unsigned ch = s->tpadc_regs[0x04 / 4] & 3;          /* the channel selected in CTRL1 (inferred) */

    switch (addr) {
    case 0x14:
        return s->tpadc_regs[addr / 4] | BIT(16);
    case 0x24:
        return s->adc[2 + ch] & 0xfff;
    default:
        return s->tpadc_regs[addr / 4];
    }
}

static void c906_tpadc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    C906State *s = opaque;

    s->tpadc_regs[addr / 4] = value;
}

static const MemoryRegionOps c906_tpadc_ops = {
    .read = c906_tpadc_read,
    .write = c906_tpadc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* ---- run and hold */

static void c906_hold(C906State *s, bool release)
{
    if (release) {
        /* out of reset: everything as at power-on, the program loaded anew, and on */
        if (runstate_is_running()) {
            vm_stop(RUN_STATE_PAUSED);
        }
        qemu_system_reset(SHUTDOWN_CAUSE_HOST_QMP_SYSTEM_RESET);
        vm_start();
    } else if (runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
    }
    if (release != s->released) {
        fprintf(stderr, "c906: %s at %.3f s\n", release ? "released (started from its reset)" : "held in reset",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    }
    s->released = release;
}

static int c906_control_can_read(void *opaque)
{
    return 16;
}

static void c906_control_read(void *opaque, const uint8_t *buf, int size)
{
    C906State *s = opaque;
    int i;

    for (i = 0; i < size; i++) {
        if (buf[i] == 'R' || buf[i] == 'H') {
            c906_hold(s, buf[i] == 'R');
        }
    }
}

/* ---- how far behind the host's time the core runs (as printer_boards.c measures its chips) */

static void c906_lag_tick(void *opaque)
{
    C906State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t lag = MAX((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT) - now) / 1000, 0);

    s->lag_us = lag;
    s->lag_max_us = MAX(s->lag_max_us, lag);
    s->lag_sum_us += lag;
    s->lag_ticks++;
    s->lag_behind_ticks += lag > LAG_FREE_US;
    {
        /* the factor this core asks for, as the GD32 chips' (printer_boards.c lag_tick()) */
        int cur = MAX(s->lag_pct, 100);
        int want = lag > LAG_FREE_US ? MIN(s->lag_max_pct, cur + cur * 3 / 100 + 1) :
                   lag < LAG_CLOSE_US ? MAX(100, cur - cur * 2 / 100 - 1) : cur;

        if (want != cur) {
            if (cur <= 100) {
                s->lag_slow_since = now;
                s->lag_peak_pct = s->lag_peak_us = 0;
            }
            s->lag_peak_pct = MAX(s->lag_peak_pct, want);
            s->lag_peak_us = MAX(s->lag_peak_us, lag);
            s->lag_pct = want > 100 ? want : 0;
            qatomic_set(&cpu_clock_shared()->core_pct, s->lag_pct);
            if (want <= 100) {
                fprintf(stderr, "c906 behind at %.3f s: up to %.1f ms; time passed at down to 1/%.3g for %.2f s\n",
                        now / 1e9, s->lag_peak_us / 1e3, s->lag_peak_pct / 100.0, (now - s->lag_slow_since) / 1e9);
            }
        } else if (want > 100) {
            s->lag_peak_us = MAX(s->lag_peak_us, lag);
        }
    }
    if (now >= s->lag_report_at) {
        if (s->lag_max_us > 1500) {
            fprintf(stderr, "c906 lag %.1f-%.1f s: mean %.2f ms, at most %.2f ms behind; over 1.5 ms in %.1f %% of the time\n",
                    s->lag_since / 1e9, now / 1e9, s->lag_sum_us / 1e3 / MAX(s->lag_ticks, 1), s->lag_max_us / 1e3,
                    100.0 * s->lag_behind_ticks / MAX(s->lag_ticks, 1));
        }
        s->lag_since = now;
        s->lag_report_at = now + LAG_REPORT_NS;
        s->lag_max_us = s->lag_sum_us = s->lag_ticks = s->lag_behind_ticks = 0;
    }
    timer_mod(s->lag_timer, now + LAG_TICK_NS);
}

static char *c906_get_lag(Object *obj, Error **errp)
{
    C906State *s = T113_C906_MACHINE(obj);

    return g_strdup_printf("{\"now_us\": %" PRId64 ", \"max_us\": %" PRId64 ", \"mean_us\": %" PRId64 ", \"since_s\": %.3f, \"slow\": %.2f}",
                           s->lag_us, s->lag_max_us, s->lag_sum_us / MAX(s->lag_ticks, 1), s->lag_since / 1e9, MAX(s->lag_pct, 100) / 100.0);
}

/* ---- the machine */

static void c906_reset(void *opaque)
{
    C906State *s = opaque;

    memset(s->pio_regs, 0, sizeof(s->pio_regs));
    memset(s->ccu_regs, 0, sizeof(s->ccu_regs));
    memset(s->gpadc_regs, 0, sizeof(s->gpadc_regs));
    memset(s->tpadc_regs, 0, sizeof(s->tpadc_regs));
    s->uart_halt = 0;
}

static void c906_init(MachineState *machine)
{
    C906State *s = T113_C906_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    uint64_t entry = C906_RAM;
    int i;

    if (!machine->kernel_filename) {
        error_report("t113-c906: the core's program is needed (-kernel amp_rv0.bin)");
        exit(1);
    }
    memory_region_add_subregion(sysmem, C906_RAM, machine->ram);
    if (load_elf(machine->kernel_filename, NULL, NULL, NULL, &entry, NULL, NULL, NULL,
                 ELFDATA2LSB, EM_RISCV, 1, 0) < 0) {
        error_report("t113-c906: %s is not the core's program (an ELF for RISC-V)", machine->kernel_filename);
        exit(1);
    }

    object_initialize_child(OBJECT(machine), "cpus", &s->cpus, TYPE_RISCV_HART_ARRAY);
    object_property_set_str(OBJECT(&s->cpus), "cpu-type", machine->cpu_type, &error_abort);
    object_property_set_int(OBJECT(&s->cpus), "num-harts", 1, &error_abort);
    object_property_set_int(OBJECT(&s->cpus), "resetvec", entry, &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(&s->cpus), &error_fatal);

    /* T-Head's PLIC: sifive_plic's layout, 32 priorities, machine and supervisor contexts */
    s->plic = sifive_plic_create(C906_PLIC, (char *)"MS", 1, 0, C906_PLIC_SOURCES, 31,
                                 0x0, 0x1000, 0x2000, 0x80, 0x200000, 0x1000, C906_PLIC_SIZE);
    riscv_aclint_swi_create(C906_CLINT, 0, 1, false);
    riscv_aclint_mtimer_create(C906_CLINT + 0x4000, RISCV_ACLINT_DEFAULT_MTIMER_SIZE, 0, 1,
                               RISCV_ACLINT_DEFAULT_MTIMECMP, RISCV_ACLINT_DEFAULT_MTIME, C906_TIMEBASE, true);

    /* whatever of the chip's peripherals is not made below: reads 0 */
    create_unimplemented_device("t113.io", C906_IO, 0x02000000);

    s->uart = serial_mm_init(sysmem, C906_UART2, 2, qdev_get_gpio_in(s->plic, C906_IRQ_UART2),
                             115200, serial_hd(0), DEVICE_LITTLE_ENDIAN);
    memory_region_init_io(&s->uart_dw, OBJECT(machine), &c906_uart_dw_ops, s, "t113.uart2-dw", 0x400 - 0x20);
    memory_region_add_subregion(sysmem, C906_UART2 + 0x20, &s->uart_dw);

    memory_region_init_io(&s->pio, OBJECT(machine), &c906_keep_ops, s->pio_regs, "t113.pio", sizeof(s->pio_regs));
    memory_region_add_subregion(sysmem, C906_PIO, &s->pio);
    memory_region_init_io(&s->ccu, OBJECT(machine), &c906_keep_ops, s->ccu_regs, "t113.ccu", sizeof(s->ccu_regs));
    memory_region_add_subregion(sysmem, C906_CCU, &s->ccu);
    memory_region_init_io(&s->gpadc, OBJECT(machine), &c906_gpadc_ops, s, "t113.gpadc", sizeof(s->gpadc_regs));
    memory_region_add_subregion(sysmem, C906_GPADC, &s->gpadc);
    memory_region_init_io(&s->tpadc, OBJECT(machine), &c906_tpadc_ops, s, "t113.tpadc", sizeof(s->tpadc_regs));
    memory_region_add_subregion(sysmem, C906_TPADC, &s->tpadc);

    /*
     * Fixed readings until the simulator reaches this core: ADC0 the bed's EPCOS 100K
     * thermistor at 25 C under Klipper's default 4.7 kOhm pull-up (100 / 104.7 of 4095), the
     * others half way.
     */
    s->adc[0] = 3911;
    for (i = 1; i < 6; i++) {
        s->adc[i] = 2048;
    }
    qemu_register_reset(c906_reset, s);

    if (s->control_id && *s->control_id) {
        Chardev *chr = qemu_chr_find(s->control_id);

        if (!chr) {
            error_report("control: no character device \"%s\" (-chardev socket,id=%s,...)", s->control_id, s->control_id);
            exit(1);
        }
        qemu_chr_fe_init(&s->control, chr, &error_fatal);
        qemu_chr_fe_set_handlers(&s->control, c906_control_can_read, c906_control_read, NULL, NULL, s, NULL, true);
    }
    s->released = !s->control_id || !*s->control_id;

    s->lag_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, c906_lag_tick, s);
    s->lag_report_at = LAG_REPORT_NS;
    {
        const char *lim = scribbler_getenv("LAG_SLOW");

        s->lag_max_pct = lim && atof(lim) >= 1 ? atof(lim) * 100 + 0.5 : 2000;
    }
    timer_mod(s->lag_timer, LAG_TICK_NS);
}

static char *c906_get_control(Object *obj, Error **errp)
{
    return g_strdup(T113_C906_MACHINE(obj)->control_id);
}

static void c906_set_control(Object *obj, const char *value, Error **errp)
{
    C906State *s = T113_C906_MACHINE(obj);

    g_free(s->control_id);
    s->control_id = g_strdup(value);
}

static char *c906_get_adc(Object *obj, Error **errp)
{
    C906State *s = T113_C906_MACHINE(obj);

    return g_strdup_printf("%u,%u,%u,%u,%u,%u", s->adc[0], s->adc[1], s->adc[2], s->adc[3], s->adc[4], s->adc[5]);
}

static void c906_set_adc(Object *obj, const char *value, Error **errp)
{
    C906State *s = T113_C906_MACHINE(obj);
    unsigned v[6];

    if (sscanf(value, "%u,%u,%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        error_setg(errp, "adc: six readings of 0 to 4095, ADC0 to ADC5");
        return;
    }
    for (int i = 0; i < 6; i++) {
        s->adc[i] = MIN(v[i], 4095);
    }
}

static void c906_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { TYPE_RISCV_CPU_THEAD_C906, NULL };

    mc->desc = "The Allwinner T113's RISC-V core (T-Head C906) as the SPARKX i8's main controller (-kernel amp_rv0.bin)";
    mc->init = c906_init;
    mc->max_cpus = mc->min_cpus = mc->default_cpus = 1;
    mc->default_cpu_type = TYPE_RISCV_CPU_THEAD_C906;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = C906_RAM_SIZE;
    mc->default_ram_id = "c906.ram";
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_str(oc, "control", c906_get_control, c906_set_control);
    object_class_property_set_description(oc, "control", "The character device (its id) on which the board's emulator "
                                          "says 'R' (the core released from its reset) or 'H' (held); without it the core runs at once");
    object_class_property_add_str(oc, "adc", c906_get_adc, c906_set_adc);
    object_class_property_set_description(oc, "adc", "What ADC0 to ADC5 read: six numbers of 0 to 4095 (read and set while it runs)");
    object_class_property_add_str(oc, "lag", c906_get_lag, NULL);
    object_class_property_set_description(oc, "lag", "How far behind the host's time the core runs, as JSON (read while it runs)");
}

static const TypeInfo c906_machine_typeinfo = {
    .name = TYPE_T113_C906_MACHINE,
    .parent = TYPE_MACHINE,
    .class_init = c906_machine_class_init,
    .instance_size = sizeof(C906State),
    .interfaces = riscv64_machine_interfaces,
};

static void c906_register_types(void)
{
    type_register_static(&c906_machine_typeinfo);
}

type_init(c906_register_types)
