/*
 * GigaDevice GD32F303 (Cortex-M4, 120 MHz), as far as Creality's Klipper firmware for the
 * Ender-3 V3 KE mainboard uses it: clock and power control (every clock is ready at once),
 * GPIO ports, ADC0 (a conversion is done at once), USART1, the watchdog (never bites), and
 * the two counters the firmware keeps time with.
 *
 * Time: Klipper reads the debug unit's cycle counter (DWT CYCCNT) as its clock and uses
 * SysTick as a one-shot ("LOAD = n; VAL = 0; LOAD = 0").  Both are made here from one count of
 * CPU cycles, taken from the virtual clock, so they agree to the cycle; this replaces QEMU's
 * SysTick, which does not reload on the write to VAL before LOAD is cleared again.
 *
 * Register layouts: GigaDevice's GD32F30x firmware library, and Creality's Klipper source
 * (src/gd32).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "system/address-spaces.h"
#include "exec/cputlb.h"
#include "exec/tb-flush.h"
#include "system/runstate.h"
#include "hw/core/cpu.h"
#include "system/cpu-timers.h"
#include "gd32f303.h"
#include "gd32h737.h"
#include "n32g4xx.h"
#include "t113_rs485.h"

#define FLASH_BASE      0x08000000
#define FLASH_SIZE      (512 * KiB)
#define GD32_APP_OFFSET 0x3000
#define SRAM_BASE       0x20000000
#define SRAM_SIZE       (64 * KiB)
#define PERIPH_BASE     0x40000000
#define PERIPH_SIZE     0x00030000

#define FWDGT           0x03000
#define USART1          0x04400
#define USART2          0x04800
#define PMU             0x07000
#define AFIO            0x10000
#define EXTI            0x10400
#define GPIOA           0x10800         /* a port every 0x400 */
#define ADC0            0x12400
#define RCU             0x21000
#define FMC             0x22000

#define USART1_IRQ      38

/* ---- time ---- */

uint64_t gd32_cycles(GD32State *s)
{
    if (s->whole) {
        /* the clock's speed is what the firmware has set (rcu_changed()): counted from when it last changed */
        return s->cyc_base + muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->cyc_t0, s->hz, NANOSECONDS_PER_SECOND);
    }
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->hz, NANOSECONDS_PER_SECOND);
}

/* when the count of cycles reaches `cyc`, in the machine's time */
static int64_t cycles_at(GD32State *s, uint64_t cyc)
{
    if (s->whole) {
        return s->cyc_t0 + muldiv64_round_up(cyc > s->cyc_base ? cyc - s->cyc_base : 0, NANOSECONDS_PER_SECOND, s->hz);
    }
    return muldiv64_round_up(cyc, NANOSECONDS_PER_SECOND, s->hz);
}

/* for the board: when a count of gd32_cycles() is reached (a whole chip's clock changes speed: not the count over the speed) */
int64_t gd32_cycles_time(GD32State *s, uint64_t cyc)
{
    return cycles_at(s, cyc);
}

/*
 * Polled (st_skip, the E230): without its interrupt the count running out is only seen in
 * COUNTFLAG, so it is worked out when the firmware reads it (systick_catch_up()), not by a
 * timer - setting a timer takes the processor out of its run of instructions, many thousands
 * of times a second in the bed chip's waits of 1 and 2 us.
 */
static bool systick_polled(GD32State *s)
{
    return s->st_skip && !(s->st_ctrl & 2);
}

static void systick_arm(GD32State *s)
{
    if (s->st_armed && (s->st_ctrl & 1) && !systick_polled(s)) {
        timer_mod(s->st_timer, cycles_at(s, s->st_zero_at));
    } else {
        timer_del(s->st_timer);
    }
}

/* the count has run out (perhaps more than once) by now: COUNTFLAG, the interrupt, the reload */
static void systick_catch_up(GD32State *s)
{
    uint64_t now = gd32_cycles(s);

    while (s->st_armed && (s->st_ctrl & 1) && now >= s->st_zero_at) {
        s->st_ctrl |= 1 << 16;                  /* COUNTFLAG */
        if (s->st_ctrl & 2) {
            qemu_irq_pulse(s->st_irq);
        }
        if (s->st_load) {
            s->st_zero_at += s->st_load + 1;
        } else {
            s->st_armed = false;                /* a reload value of zero stops it */
        }
    }
}

static void systick_expired(void *opaque)
{
    GD32State *s = opaque;

    systick_catch_up(s);
    systick_arm(s);
}

static uint64_t systick_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32State *s = opaque;
    uint64_t now, v;

    if (systick_polled(s)) {
        systick_catch_up(s);
    }
    switch (addr) {
    case 0x0:
        v = s->st_ctrl;
        s->st_ctrl &= ~(1 << 16);
        if (systick_polled(s) && !(v & (1 << 16)) && (v & 1) && s->st_armed) {
            /*
             * Polled, and not run out yet: a busy wait (the bed chip's 1 and 2 us between gauge
             * clock edges, many thousands a second).  The wait's instructions are counted as
             * run now (as many as there are before the next timer), and the loop reads
             * COUNTFLAG set next time round.
             */
            cpu_io_wait_ns(cycles_at(s, s->st_zero_at) - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        return v;
    case 0x4:
        return s->st_load;
    case 0x8:
        if (s->st_val_wait_ns) {
            /*
             * A whole chip that asks for it (a filament unit's): the count read in a loop is a
             * busy wait (RT-Thread's microsecond delays, the units' bit-banged buses) - each read
             * is taken as that many ns of the loop run now (never past the next timer), so a
             * wait costs a few reads instead of thousands.
             */
            cpu_io_wait_ns(s->st_val_wait_ns);
        }
        now = gd32_cycles(s);
        return s->st_armed && (s->st_ctrl & 1) && s->st_zero_at > now ? s->st_zero_at - now : 0;
    }
    return 0;
}

static void systick_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32State *s = opaque;

    if (systick_polled(s)) {
        systick_catch_up(s);
    }
    switch (addr) {
    case 0x0:
        s->st_ctrl = (s->st_ctrl & (1 << 16)) | (val & 7);
        break;
    case 0x4:
        s->st_load = val & 0xffffff;
        return;                                 /* taken up at the next reload */
    case 0x8:                                   /* any write: count to zero, reload at the next cycle */
        s->st_ctrl &= ~(1 << 16);
        s->st_armed = s->st_load != 0;
        s->st_zero_at = gd32_cycles(s) + s->st_load + 1;
        break;
    }
    systick_arm(s);
}

static const MemoryRegionOps systick_ops = {
    .read = systick_read, .write = systick_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static uint64_t dwt_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32State *s = opaque;

    switch (addr) {
    case 0x0: return s->dwt_ctrl | 0x40000000;  /* four comparators, a cycle counter */
    case 0x4: return (uint32_t)(gd32_cycles(s) + s->cyc_offset);
    }
    return 0;
}

static void dwt_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32State *s = opaque;

    switch (addr) {
    case 0x0: s->dwt_ctrl = val & 1; break;     /* the counter runs whether enabled or not */
    case 0x4: s->cyc_offset = (int64_t)(uint32_t)val - (int64_t)gd32_cycles(s); break;
    }
}

static const MemoryRegionOps dwt_ops = {
    .read = dwt_read, .write = dwt_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

/* ---- GPIO ---- */

/* what the chip itself puts on the pins of a port */
static void port_drive(GD32Port *p, uint16_t *drive, uint16_t *level)
{
    int n;

    *drive = *level = 0;
    for (n = 0; n < 16 && p->e230; n++) {
        bool high = p->octl >> n & 1;

        if (((p->mode >> (2 * n)) & 3) != 1 || ((p->omode >> n & 1) && high)) {
            continue;                           /* not an output, or open drain and released */
        }
        *drive |= 1 << n;
        *level |= high << n;
    }
    for (n = 0; n < 16 && !p->e230; n++) {
        unsigned m = (p->ctl >> (4 * n)) & 0xf;
        bool high = p->octl >> n & 1;

        if (!(m & 3) || (m & 8)) {
            continue;                           /* input, or handed to a peripheral */
        }
        if ((m & 4) && high) {
            continue;                           /* open drain, released */
        }
        *drive |= 1 << n;
        *level |= high << n;
    }
}

static uint16_t port_levels(GD32Port *p)
{
    uint16_t v = 0, pulled = 0, drive, level;
    int n;

    for (n = 0; n < 16; n++) {
        if (p->e230) {                          /* the chip's own pull: 1 up, 2 down */
            v |= (((p->pud >> (2 * n)) & 3) == 1) << n;
        } else if (((p->ctl >> (4 * n)) & 0xf) == 8) { /* input with the chip's own pull, up or down by OCTL */
            pulled |= 1 << n;
        }
    }
    v |= p->octl & pulled;
    v = (v & ~p->pulled) | (p->idle & p->pulled);   /* the board's resistor is the stronger one */
    v = (v & ~p->ext_drive) | (p->ext_level & p->ext_drive);
    port_drive(p, &drive, &level);
    return (v & ~drive) | level;
}

static void port_changed(GD32State *s, int n)
{
    GD32Port *p = &s->port[n];
    uint16_t drive, level, diff;
    int i;

    port_drive(p, &drive, &level);
    diff = (drive ^ p->out_drive) | ((level ^ p->out_level) & drive);
    p->out_drive = drive;
    p->out_level = level;
    for (i = 0; diff && s->pin_out; i++, diff >>= 1) {
        if (diff & 1) {
            s->pin_out(s->board, n * 16 + i, drive >> i & 1 ? level >> i & 1 : -1);
        }
    }
}

/*
 * ---- EXTI (F303): an interrupt from a pin's edge ----
 * Sixteen lines; line n is pin n of the port AFIO's EXTISS registers choose for it (four bits
 * a line, 0 = port A).  A rising edge sets the line's pending bit if its bit in RTEN is set, a
 * falling one if FTEN's; pending and enabled (INTEN) is an interrupt: one each for lines 0 to
 * 4 (6 to 10), one for 5 to 9 (23), one for 10 to 15 (40).  Pending is cleared by writing 1.
 * As Creality's firmware for the K3's tool head uses it [0x08007810, 0x08003ea0 there]: both
 * edges of PA15, the wire from the mainboard that says when to record the accelerometer.
 * The lines are looked at whenever a pin can have changed: the board drove one, or the chip's
 * port registers were written.
 */
#define EXTI_INTEN  (0x00 / 4)
#define EXTI_RTEN   (0x08 / 4)
#define EXTI_FTEN   (0x0c / 4)
#define EXTI_SWIEV  (0x10 / 4)
#define EXTI_PD     (0x14 / 4)

static void exti_irqs(GD32State *s)
{
    uint32_t on = s->exti[EXTI_PD] & s->exti[EXTI_INTEN];
    int i;

    for (i = 0; i < 5; i++) {
        qemu_set_irq(s->exti_irq[i], on >> i & 1);
    }
    qemu_set_irq(s->exti_irq[5], (on & 0x03e0) != 0);
    qemu_set_irq(s->exti_irq[6], (on & 0xfc00) != 0);
}

static uint16_t exti_levels(GD32State *s)
{
    uint16_t level = 0;
    int n;

    for (n = 0; n < 16; n++) {
        unsigned port = s->afio[(0x08 + 4 * (n / 4)) / 4] >> (4 * (n % 4)) & 15;

        if (port < GD32_NPORT) {
            level |= (port_levels(&s->port[port]) >> n & 1) << n;
        }
    }
    return level;
}

static void exti_look(GD32State *s)
{
    uint16_t level, rose, fell;

    if (s->family != GD32_F303 || !(s->exti[EXTI_RTEN] | s->exti[EXTI_FTEN])) {
        return;                     /* no such thing, or nobody watches (exti_write() looks afresh when somebody does) */
    }
    level = exti_levels(s);
    rose = level & ~s->exti_level & s->exti[EXTI_RTEN];
    fell = ~level & s->exti_level & s->exti[EXTI_FTEN];
    s->exti_level = level;
    if (rose | fell) {
        s->exti[EXTI_PD] |= rose | fell;
        exti_irqs(s);
    }
}

static void exti_write(GD32State *s, unsigned reg, uint32_t val)
{
    bool watched = s->exti[EXTI_RTEN] | s->exti[EXTI_FTEN];

    switch (reg / 4) {
    case EXTI_PD:
        s->exti[EXTI_PD] &= ~val;
        break;
    case EXTI_SWIEV:
        s->exti[EXTI_PD] |= val & 0xfffff;      /* an interrupt by software */
        break;
    default:
        s->exti[reg / 4] = val & 0xfffff;
        break;
    }
    if (!watched) {
        s->exti_level = exti_levels(s);         /* the levels as they stand are no edges */
    }
    exti_look(s);
    exti_irqs(s);
}

void gd32_set_pin(GD32State *s, int pin, int level)
{
    GD32Port *p = &s->port[pin / 16];
    uint16_t bit = 1 << (pin % 16);

    p->ext_drive = level < 0 ? p->ext_drive & ~bit : p->ext_drive | bit;
    p->ext_level = level > 0 ? p->ext_level | bit : p->ext_level & ~bit;
    exti_look(s);
}

void gd32_set_idle(GD32State *s, int pin, int level)
{
    GD32Port *p = &s->port[pin / 16];
    uint16_t bit = 1 << (pin % 16);

    p->pulled |= bit;
    p->idle = level ? p->idle | bit : p->idle & ~bit;
    exti_look(s);
}

/* the chip's own pull resistor on a pin: 1 up, 0 down, -1 none */
int gd32_pin_pull(GD32State *s, int pin)
{
    GD32Port *p = &s->port[pin / 16];
    int n = pin % 16;

    if (p->e230) {
        unsigned pud = (p->pud >> (2 * n)) & 3;

        return pud == 1 ? 1 : pud == 2 ? 0 : -1;
    }
    return ((p->ctl >> (4 * n)) & 0xf) == 8 ? p->octl >> n & 1 : -1;
}

int gd32_get_pin(GD32State *s, int pin)
{
    return port_levels(&s->port[pin / 16]) >> (pin % 16) & 1;
}

static uint32_t gpio_read(GD32State *s, int n, unsigned reg)
{
    GD32Port *p = &s->port[n];

    switch (reg) {
    case 0x00: return p->ctl;
    case 0x04: return p->ctl >> 32;
    case 0x08: return port_levels(p);
    case 0x0c: return p->octl;
    }
    return 0;
}

static void gpio_write(GD32State *s, int n, unsigned reg, uint32_t val)
{
    GD32Port *p = &s->port[n];

    switch (reg) {
    case 0x00: p->ctl = deposit64(p->ctl, 0, 32, val); break;
    case 0x04: p->ctl = deposit64(p->ctl, 32, 32, val); break;
    case 0x0c: p->octl = val & 0xffff; break;
    case 0x10: p->octl = (p->octl | (val & 0xffff)) & ~(val >> 16); break;
    case 0x14: p->octl &= ~val; break;
    default: return;                            /* lock, speed */
    }
    port_changed(s, n);
    exti_look(s);
}

/* the F303's ports, for a chip of another family with the same layout (the N32G455: n32g4xx.c) */
uint32_t gd32_gpio_f303_read(GD32State *s, int n, unsigned reg)
{
    return gpio_read(s, n, reg);
}

void gd32_gpio_f303_write(GD32State *s, int n, unsigned reg, uint32_t val)
{
    gpio_write(s, n, reg, val);
}

/* the E230's ports: registers as in the STM32F0 */
uint32_t gd32_gpio_e230_read(GD32State *s, int n, unsigned reg)
{
    GD32Port *p = &s->port[n];

    switch (reg) {
    case 0x00: return p->mode;
    case 0x04: return p->omode;
    case 0x0c: return p->pud;
    case 0x10: return port_levels(p);
    case 0x14: return p->octl;
    }
    return 0;
}

void gd32_gpio_e230_write(GD32State *s, int n, unsigned reg, uint32_t val)
{
    GD32Port *p = &s->port[n];

    switch (reg) {
    case 0x00: p->mode = val; break;
    case 0x04: p->omode = val & 0xffff; break;
    case 0x0c:
        {
            uint32_t was = p->pud;
            uint16_t drive, level;
            int i;

            p->pud = val;
            /*
             * An H737's pin that the chip does not drive, and whose pull resistor changed: the
             * board is told again that the pin is let go, so that it can look at the pull
             * (gd32_pin_pull()) - what hangs on a trace shared with another chip sees it (the
             * K3's mainboard lets its end of the trace to the tool head go with the pull-up on).
             */
            port_drive(p, &drive, &level);
            for (i = 0; i < 16 && s->family == GD32_H737 && s->pin_out; i++) {
                if (((was ^ val) >> (2 * i) & 3) && !(drive >> i & 1)) {
                    s->pin_out(s->board, n * 16 + i, -1);
                }
            }
        }
        break;
    case 0x14: p->octl = val & 0xffff; break;
    case 0x18: p->octl = (p->octl | (val & 0xffff)) & ~(val >> 16); break;
    case 0x28: p->octl &= ~val; break;
    case 0x2c: p->octl ^= val & 0xffff; break;
    default: return;                            /* speed, lock, alternate functions */
    }
    port_changed(s, n);
}

/* ---- USART1 ---- */

#define US_RBNE     (1 << 5)
#define US_TC       (1 << 6)
#define US_TBE      (1 << 7)
/*
 * H737, the FIFO's register (+0xd0), as Creality's firmware uses it [its interrupt handler,
 * 0xa54 in the K3's mcu0 firmware as it runs]: it sends while (bits 24 or 25) and (bits 29 or
 * 31) are set, a byte to the data register at a time until bit 7 is set or nothing is left,
 * and then clears bits 29 and 31.  Read as: 24/25 "the sending FIFO is empty / below its
 * threshold", 29/31 the interrupt enables of those two, 7 "the sending FIFO is full" (the
 * names are inferred from that use and from GigaDevice's naming of the receiving side's bits;
 * the header was not at hand).  Here a byte written is sent at once: the FIFO is always empty.
 */
#define US_FCS_TX_FLAGS (1u << 24 | 1u << 25)
/*
 * F303, "receiver timeout" (control register 3 at +0x80, the time at +0x84, status register 1
 * at +0x88): when the line has been still for so many bit times after a byte, a flag is set
 * and, if asked for, an interrupt comes.  The CFS nano's program ends every frame by it (0xe6
 * bit times, a millisecond): its receive routine takes a frame's bytes only until then, and
 * its reader thread looks at them only after [0x0800b594, 0x0800b7b4 in cfs4_326_000].
 * Only a whole chip (gd32_whole()) has it here.
 */
#define US_RTEN     (1 << 0)
#define US_RTIE     (1 << 4)
#define US_RTF      (1 << 11)
#define US_FCS_TX_IE    (1u << 29 | 1u << 31)

static void usart_update(GD32State *s)
{
    bool on = s->us_ctl[0] & (1 << 13);

    /* an H737's USART also asks for more to send through its FIFO's interrupts (us_fcs: 0 on the other chips) */
    qemu_set_irq(s->us_irq, on && ((s->us_ctl[0] & s->us_stat & (US_RBNE | US_TC | US_TBE)) || (s->us_fcs & US_FCS_TX_IE) ||
                                   ((s->us_ctl3 & US_RTEN) && (s->us_ctl3 & US_RTIE) && (s->us_stat1 & US_RTF))));
}

/*
 * Creality's boot loader.  On a printer the chips start in it and stay there until the
 * printer's system has asked each for its version and told it to start its firmware
 * (/etc/init.d/mcu_update with /usr/bin/mcu_util; a newer firmware in the system's image is
 * written to the chip first).  The chips emulated here run the firmware file itself, so the
 * boot loader is played on the serial line only: while it has the line, the firmware hears
 * nothing and what it sends is dropped.
 *
 *   0x75                  "are you there": 0x75
 *   00 ff                 the version: 25 characters "mcu0_110_G32-mcu0_020_000" (board, firmware)
 *                         and a check sum, the complement of their sum
 *   02 fd                 start the firmware: 75 8a, and the line is the firmware's
 *   03 fc, 01 fe, ...     a new firmware (sector size, length, data): not taken, answered 0x21
 *   04 fb                 "pass my line on to the chip behind you" (the tool head's board has
 *                         one on the Hi): declined with 1f e0 - what is behind it is not modelled
 *   05 fa                 back from that: 0x75
 *
 * A printer that is switched on again finds its chips in the boot loader again.  Here the
 * chips' emulators outlive the printer's; so a 0x75 where one of Klipper's messages would
 * begin (its first byte is a length, 5 to 64) is taken for a printer starting up, and the
 * boot loader has the line again.  Without mcu_update nothing changes: the first byte that
 * can only be Klipper's gives the line to the firmware.
 *
 * From /usr/bin/mcu_util (the Hi's firmware 1.1.0.79), usart_send_Process and usart_rec_Process.
 */
static void boot_put(GD32State *s, const uint8_t *data, size_t len)
{
    if (s->us_tx_len + len <= sizeof(s->us_tx)) {
        memcpy(s->us_tx + s->us_tx_len, data, len);
        s->us_tx_len += len;
    }
    qemu_bh_schedule(s->us_tx_bh);
}

static void boot_answer(GD32State *s, uint8_t v)
{
    uint8_t a[2] = { v, ~v };

    boot_put(s, a, 2);
}

/*
 * A new program through the loader (/usr/bin/mcu_util -u, SimpleAF's S13mcu_update and
 * mcu_util.py, which say the same):
 *   03 fc                 the chunks' size in KiB: one byte and its check sum (here 1)
 *   01 fe                 "a program follows": 75 8a
 *   4 bytes, 1 sum        its length, little-endian, and the sum of those 4: 75 8a, or 21 de
 *                         when it cannot be taken
 *   chunks                that many KiB (the last one what is left) and a sum each: 75 8a,
 *                         after the last 20 df; 1f e0 when a sum is wrong (Creality's tool
 *                         sends the chunk again)
 *   02 fd                 start it: 75 8a, and the chip starts again with the new program
 * A sum is the complement of the bytes' sum.  The program is kept in a file of the printer's
 * (boot_flash_path) and starts from it the next time too.  The program's own version (its
 * half of what 00 ff says) is the 12 characters at 0x200 in the program, where Creality's and
 * Kalico's builds have it ("mcu0_021_000"), after the loader's own half ("mcu0_120_G32").
 * Seen nowhere and so not done: the loader's CRC-16 test of the program (the check value at
 * 0x20c is not a CRC-16 of any of the usual kinds over the obvious ranges).
 *
 * A program that began to come and did not all come (the line went quiet for BOOT_IDLE_NS, or
 * 02 fd came first) leaves the chip with none: a real loader has written over the old one by
 * then.  So the chip stays in the loader (boot_partial): 02 fd is answered 21 de, bytes of
 * Klipper's do not start the old program, and 00 ff gives the program's half as "..._000_000",
 * which makes the next mcu_update write it again.  Seen on a K1 Max (SimpleAF's first power
 * cycle): the line from the pad stopped for 43 s within the 14th of 18 chunks, Creality's
 * mcu_util went on to the next chip saying "fw_update success" all the same, and the chip
 * started its old program - Kalico then ran with Creality's firmware in the mainboard chip.
 */
#define BOOT_SECTOR_KIB 1
/* a pause this long in the chip's own time (slowed with the printer, not the host's: a host that
 * stalls the pad's emulator is no pause on the line) ends a program coming in */
#define BOOT_IDLE_NS    (2 * NANOSECONDS_PER_SECOND)

static uint8_t boot_sum(const uint8_t *p, size_t n)
{
    uint8_t sum = 0;

    while (n--) {
        sum += *p++;
    }
    return ~sum;
}

/* the 12 characters of the program's own version at 0x200, if they look like one ("mcu0_021_000") */
static bool boot_prog_version(const uint8_t *prog, uint32_t len, char out[12])
{
    int i;

    if (len < 0x20c) {
        return false;
    }
    for (i = 0; i < 12; i++) {
        uint8_t c = prog[0x200 + i];

        if (i == 4 || i == 8 ? c != '_' : i < 4 ? !g_ascii_isalnum(c) : !g_ascii_isdigit(c)) {
            return false;
        }
        out[i] = c;
    }
    return true;
}

/* what 00 ff says: the loader's half and the program's (the new one's, once it is in) */
static void boot_version_now(GD32State *s, uint8_t out[25])
{
    const uint8_t *flash = memory_region_get_ram_ptr(&s->flash);
    char own[12];
    bool have = s->boot_new ? boot_prog_version(s->boot_prog, s->boot_prog_len, own)
                            : boot_prog_version(flash + GD32_APP_OFFSET, memory_region_size(&s->flash) - GD32_APP_OFFSET, own);

    if (s->boot_partial) {
        /* no whole program: its half says none (the loader's half's first 4 characters, "_000_000") */
        memcpy(own, s->boot_hw[0] ? s->boot_hw : s->boot_version, 4);
        memcpy(own + 4, "_000_000", 8);
        have = true;
    }
    memcpy(out, s->boot_version, 25);
    if (s->boot_hw[0] && have) {
        memset(out, '0', 25);
        memcpy(out, s->boot_hw, 12);
        out[12] = '-';
        memcpy(out + 13, own, 12);
    }
}

/*
 * After 02 fd: the new program into the flash, with every processor stopped (code translated
 * from the old one thrown away), and then the chip starts again - into it.
 */
static void boot_install(CPUState *cpu, run_on_cpu_data data)
{
    GD32State *s = data.host_ptr;
    uint8_t *flash = memory_region_get_ram_ptr(&s->flash);

    if (!s->boot_new) {
        return;
    }
    memset(flash + GD32_APP_OFFSET, 0xff, memory_region_size(&s->flash) - GD32_APP_OFFSET);
    memcpy(flash + GD32_APP_OFFSET, s->boot_prog, s->boot_prog_len);
    memcpy(flash, s->boot_prog, 8);
    tb_flush__exclusive_or_serial();
    s->boot_new = false;
    g_clear_pointer(&s->boot_prog, g_free);
    info_report("boot loader: the new program (%u bytes) starts", s->boot_prog_len);
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void boot_reset_now(void *opaque)
{
    GD32State *s = opaque;

    async_safe_run_on_cpu(CPU(s->armv7m.cpu), boot_install, RUN_ON_CPU_HOST_PTR(s));
}

/*
 * Whether a program is half-written, kept beside the program's file (<file>.partial) so that it
 * outlives the printer being switched off: a chip switched off in the middle of a transfer starts
 * again in its loader with no program, not in the old one.
 */
static void boot_partial_mark(GD32State *s, bool on)
{
    g_autofree char *mark = s->boot_flash_path ? g_strconcat(s->boot_flash_path, ".partial", NULL) : NULL;

    s->boot_partial = on;
    if (mark && on) {
        g_file_set_contents(mark, "", 0, NULL);
    } else if (mark) {
        g_unlink(mark);
    }
}

/* a byte of a program coming in (01 fe): true while one is coming */
static bool boot_receive(GD32State *s, uint8_t b)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    static int64_t last;
    uint32_t chunk;

    if (!s->boot_receiving) {
        return false;
    }
    if (last && now - last > BOOT_IDLE_NS) {
        /* the tool gave up half-way: commands again, and no program to start (boot_partial) */
        warn_report("boot loader: a program stopped coming after %u of %u bytes", s->boot_prog_got, s->boot_prog_len);
        s->boot_receiving = false;
        boot_partial_mark(s, true);
        s->boot_lenbytes = 0;
        last = 0;
        return false;
    }
    last = now;
    if (s->boot_lenbytes < 5) {
        s->boot_lenbuf[s->boot_lenbytes++] = b;
        if (s->boot_lenbytes == 5) {
            uint32_t len = ldl_le_p(s->boot_lenbuf);

            if (boot_sum(s->boot_lenbuf, 4) != s->boot_lenbuf[4] || len < 0x210 ||
                len > memory_region_size(&s->flash) - GD32_APP_OFFSET) {
                boot_answer(s, 0x21);
                s->boot_receiving = false;
                s->boot_lenbytes = 0;
                last = 0;
                return true;
            }
            g_free(s->boot_prog);
            s->boot_prog = g_malloc(len + BOOT_SECTOR_KIB * 1024 + 1);
            s->boot_prog_len = len;
            s->boot_prog_got = s->boot_chunk_got = 0;
            s->boot_new = false;
            boot_partial_mark(s, true);     /* until all of it has come */
            boot_answer(s, 0x75);
        }
        return true;
    }
    chunk = MIN((uint32_t)BOOT_SECTOR_KIB * 1024, s->boot_prog_len - s->boot_prog_got);
    s->boot_prog[s->boot_prog_got + s->boot_chunk_got++] = b;
    if (s->boot_chunk_got < chunk + 1) {
        return true;
    }
    s->boot_chunk_got = 0;
    if (boot_sum(s->boot_prog + s->boot_prog_got, chunk) != s->boot_prog[s->boot_prog_got + chunk]) {
        boot_answer(s, 0x1f);
        return true;
    }
    s->boot_prog_got += chunk;
    if (s->boot_prog_got < s->boot_prog_len) {
        boot_answer(s, 0x75);
        return true;
    }
    /* all of it: kept, and in the chip at its next start (02 fd) */
    s->boot_receiving = false;
    s->boot_lenbytes = 0;
    last = 0;
    if (s->boot_flash_path) {
        g_autoptr(GError) err = NULL;

        if (!g_file_set_contents(s->boot_flash_path, (const char *)s->boot_prog, s->boot_prog_len, &err)) {
            warn_report("boot loader: the new program could not be kept in %s: %s", s->boot_flash_path, err->message);
        }
    }
    s->boot_new = true;
    boot_partial_mark(s, false);
    info_report("boot loader: a new program of %u bytes written", s->boot_prog_len);
    boot_answer(s, 0x20);
    return true;
}

/* a byte for the boot loader; false: it is not for it, and the firmware has the line from now */
static bool boot_byte(GD32State *s, uint8_t b)
{
    uint8_t out[26], sum = 0;
    int i;

    if (boot_receive(s, b)) {
        return true;
    }
    if (s->boot_cmd >= 0) {
        int cmd = s->boot_cmd;

        s->boot_cmd = -1;
        if (b != (uint8_t)~cmd) {
            return true;
        }
        switch (cmd) {
        case 0x00:
            boot_version_now(s, out);
            for (i = 0; i < 25; i++) {
                sum += out[i];
            }
            out[25] = ~sum;
            boot_put(s, out, 26);
            break;
        case 0x01:
            if (!s->boot_flash_path) {
                boot_answer(s, 0x21);   /* a loader that is not to be written to (no file to keep it in) */
                break;
            }
            s->boot_receiving = true;
            s->boot_lenbytes = 0;
            boot_answer(s, 0x75);
            break;
        case 0x03:
            boot_answer(s, s->boot_flash_path ? BOOT_SECTOR_KIB : 0x21);
            break;
        case 0x02:
            if (s->boot_partial) {
                warn_report("boot loader: no whole program to start (one stopped coming half-way): 21 de");
                boot_answer(s, 0x21);
                break;
            }
            boot_answer(s, 0x75);
            s->boot = false;
            s->boot_frame = false;
            if (s->boot_new) {
                /* once the answer is out: the chip starts again, into the new program (boot_install) */
                timer_mod(s->boot_reset_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 50);
            }
            break;
        case 0x04:
            boot_answer(s, 0x1f);       /* two bytes: the tool waits for as many before it looks */
            break;
        case 0x05:
            out[0] = 0x75;
            boot_put(s, out, 1);
            break;
        default:
            boot_answer(s, 0x21);
            break;
        }
        return true;
    }
    if (b == 0x75) {
        boot_put(s, &b, 1);
        return true;
    }
    if (b <= 5) {
        s->boot_cmd = b;
        return true;
    }
    if (s->boot_partial) {
        return true;                /* no program to give the line to */
    }
    s->boot = false;
    s->boot_frame = false;
    return false;
}

void gd32_boot_loader(GD32State *s, const char *version)
{
    size_t n = strlen(version);

    memset(s->boot_version, '0', sizeof(s->boot_version));
    memcpy(s->boot_version, version, MIN(n, sizeof(s->boot_version)));
    s->boot_have = s->boot = true;
    s->boot_cmd = -1;
}

void gd32_boot_loader_writable(GD32State *s, const char *hw, const char *flash_path)
{
    if (hw && *hw) {
        g_strlcpy(s->boot_hw, hw, sizeof(s->boot_hw));
    }
    if (flash_path && *flash_path) {
        s->boot_flash_path = g_strdup(flash_path);
        s->boot_reset_timer = timer_new_ms(QEMU_CLOCK_REALTIME, boot_reset_now, s);
        g_autofree char *mark = g_strconcat(flash_path, ".partial", NULL);

        if (g_file_test(mark, G_FILE_TEST_EXISTS)) {
            /* switched off in the middle of a transfer: no program, the loader stays */
            s->boot_partial = true;
            warn_report("boot loader: a program was half-written when the chip was switched off: no program to start");
        }
    }
}

static void usart_hold_run(GD32State *s);
static void usart_hold_soon(GD32State *s);

/*
 * A whole chip's USART1 takes what comes from the other end at once and keeps it: the bytes
 * reach the firmware one after another, each a byte's time after the one before, in the
 * machine's time.  (Taken from the socket a byte at a time, as below, two bytes of one frame
 * can be a millisecond apart in the machine's time when the emulator is busy - and to the
 * CFS nano's program a millisecond of silence is the end of a frame.)
 */
static void usart_feed(GD32State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t bit = s->us_baud && s->us_clk ? (int64_t)(s->us_baud & 0xffff) * NANOSECONDS_PER_SECOND / s->us_clk : 4340;

    if (!s->rxq_len) {
        return;
    }
    if ((s->us_ctl[0] & (1 << 13 | 1 << 2)) != (1 << 13 | 1 << 2)) {
        s->rxq_len = 0;                     /* nobody listens: lost */
        return;
    }
    if (now < s->us_rx_free_at) {
        timer_mod(s->us_rx_timer, s->us_rx_free_at);
        return;
    }
    if (s->us_stat & US_RBNE) {
        return;                             /* the last one has not been read: usart_read() comes back here */
    }
    s->us_rx = s->rxq[s->rxq_head];
    s->rxq_head = (s->rxq_head + 1) % sizeof(s->rxq);
    s->rxq_len--;
    s->us_stat |= US_RBNE;
    s->us_rx_free_at = now + 10 * bit;
    timer_mod(s->us_rx_timer, s->us_rx_free_at);
    if (s->us_ctl3 & US_RTEN) {
        timer_mod(s->us_rt_timer, s->us_rx_free_at + (s->us_rt & 0xffffff) * bit);
    }
    usart_update(s);
    if (sizeof(s->rxq) - s->rxq_len == 1) {
        usart_hold_run(s);
    }
}

/* how many bytes the USART can take now */
static int usart_can_take(GD32State *s)
{
    if (s->whole) {
        return sizeof(s->rxq) - s->rxq_len;
    }
    if (s->n32 && n32_line_open(s)) {
        return 1;                   /* FlashForge's boot stage has the line (n32g4xx.c) */
    }
    if (s->boot || s->sim_rx) {
        return 1;
    }
    if (s->us_paced && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->us_rx_free_at) {
        return 0;                   /* the next byte is still on its way (usart_rx_timer) */
    }
    return (s->us_ctl[0] & (1 << 13 | 1 << 2)) == (1 << 13 | 1 << 2) && !(s->us_stat & US_RBNE);
}

/*
 * The line's speed (gd32_line_rate()).  Without it a byte the printer's system writes is in
 * the chip at once, whatever was written before it.  Klipper reckons when each of its
 * messages will have gone down the line at the baud rate, and takes the chip's clock from when
 * it thinks a message was sent and when the answer came: with the line busy (a resonance
 * test: half its capacity for seconds) answers came "before the question" - Klipper's
 * statistics showed round trips of -0.1 s - its idea of the chip's clock wandered by tens of
 * milliseconds, and it filled the chip's queue of moves past its end ("Move queue overflow").
 * With it, a byte takes its ten bits' time, and the next one cannot come before.
 * The bit rate is the register's divider of the clock this USART runs on (us_clk): 60 MHz in
 * an F303 clocked as Creality's firmware does it (260: 230400), 150 MHz in an H737 (651); an
 * E230's is not worked out: not paced.
 */
static void usart_rx_timer(void *opaque)
{
    GD32State *s = opaque;

    if (s->whole) {
        usart_feed(s);
        return;
    }
    usart_hold_run(s);
}

void gd32_line_rate(GD32State *s, bool on)
{
    s->us_paced = on && s->us_clk;
}

/* bytes from the other end reach the USART */
static void usart_take(GD32State *s, const uint8_t *buf, int size)
{
    if (s->line_bytes) {
        s->line_bytes(s->board, true, buf, size);
    }
    if (s->n32 && n32_line_byte(s, buf[0])) {
        return;
    }
    if (s->whole) {
        int i;

        for (i = 0; i < size && !s->us_cut && s->rxq_len < sizeof(s->rxq); i++) {    /* (cut: the cable is out) */
            s->rxq[(s->rxq_head + s->rxq_len++) % sizeof(s->rxq)] = buf[i];
        }
        usart_feed(s);
        return;
    }
    if (s->boot_have) {
        if (s->boot && boot_byte(s, buf[0])) {
            return;
        }
        /* the firmware's time: where do Klipper's messages begin? */
        if (s->boot_frame && s->boot_first) {
            /*
             * The byte after a message's length is its sequence number, 0x10 to 0x1f.  Anything
             * else and that was no message's start: stray bytes come down the line before the
             * printer's first "are you there" (seen on the SPARKX i7's UART1: 5e 40 - a "^@"
             * echoed by the port while it was still in its line mode - and the 0x40 taken for a
             * message of 64 bytes hid the 0x75 after it).
             */
            s->boot_first = false;
            if ((buf[0] & 0xf0) != 0x10) {
                s->boot_frame = false;
                s->boot_left = 0;
            }
        }
        if (!s->boot_frame || !s->boot_left) {
            if (buf[0] == 0x75) {
                s->boot = true;
                s->boot_cmd = -1;
                boot_byte(s, buf[0]);
                return;
            }
            s->boot_frame = buf[0] >= 5 && buf[0] <= 64;
            s->boot_left = s->boot_frame ? buf[0] - 1 : 0;
            s->boot_first = s->boot_frame;
        } else {
            s->boot_left--;
        }
    }
    if (s->sim_rx) {
        s->sim_rx(s->board, buf, size);     /* a chip without a program: the bytes are its model's (gd32_sim()) */
        return;
    }
    if (s->us_paced && s->us_baud) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        s->us_rx_free_at = MAX(s->us_rx_free_at, now) + (int64_t)(s->us_baud & 0xffff) * 10 * NANOSECONDS_PER_SECOND / s->us_clk;
        timer_mod(s->us_rx_timer, s->us_rx_free_at);
    }
    s->us_rx = buf[0];
    s->us_stat |= US_RBNE;
    usart_update(s);
}

/*
 * A byte from the other end is not in the chip before the chip's time has reached the moment
 * the byte came.  The printer's board runs by the host's time; a chip's emulator keeps to it
 * too, but falls behind now and then - milliseconds on a busy host, tens of them when the host
 * stops the emulator for a while - and runs to catch up.  Until 2026-12-03 a byte was handed
 * to the chip the moment the host delivered it: to a chip that was behind, a message from its
 * future.  Klipper sends a move for a stepper no sooner than its reckoning of the chip's clock
 * says the chip has a free place in its queue of moves (steppersync.c: there is no spare
 * place, only the time the message takes on the line), so at a full queue - a vibration
 * measurement, any long dense stream of steps - a chip that was behind by more than that
 * margin got the move before the place was free: "Move queue overflow" (seen on the Snapmaker
 * U1's main chip, 1024 places: the chip 26 ms behind at the moment; the K1 family's sweeps
 * before it).  The same early delivery bent Klipper's reckoning of the chip's clock (a
 * get_clock answered with a clock that was behind).
 *   So each byte is kept with the host's (slowed) time of its coming, and reaches the USART
 * when the machine's time is there - at once when the emulator is not behind, which is nearly
 * always.  It costs no time: a chip that is behind is running as fast as it can to that very
 * moment.  SCRIBBLER_LINE_HOLD=0 hands bytes over as they come, as before.
 */
static void usart_hold_run(GD32State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->hq_busy) {
        return;
    }
    s->hq_busy = true;
    while (s->hq_len) {
        uint8_t run[256];
        int n = 0, room;

        if (s->hq_at[s->hq_head] > now) {
            timer_mod(s->hq_timer, s->hq_at[s->hq_head]);
            break;
        }
        room = MIN(usart_can_take(s), (int)sizeof(run));
        if (room <= 0) {
            break;                          /* the USART is not ready: whoever makes it so comes back here */
        }
        while (n < room && s->hq_len && s->hq_at[s->hq_head] <= now) {
            run[n++] = s->hq[s->hq_head];
            s->hq_head = (s->hq_head + 1) % sizeof(s->hq);
            s->hq_len--;
        }
        usart_take(s, run, n);
    }
    s->hq_busy = false;
    if (s->hq_len < sizeof(s->hq)) {
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static void usart_hold_timer(void *opaque)
{
    usart_hold_run(opaque);
}

/*
 * The firmware has read a byte: the next one that waits here comes half a byte's time later,
 * not within the read.  (A handler that reads the byte and then clears the flag - the K1's bed
 * chip - would clear the next byte's flag with it: seen as that chip's line losing a byte in
 * every few, "Lost communication with MCU 'leveling_mcu'".  Taken straight from the socket, as
 * it was before bytes were kept here, the next byte came with the main loop's next turn.)
 */
static void usart_hold_soon(GD32State *s)
{
    if (s->hq_len) {
        int64_t bit = s->us_baud && s->us_clk ? (int64_t)(s->us_baud & 0xffff) * NANOSECONDS_PER_SECOND / s->us_clk : 4340;

        timer_mod(s->hq_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * bit);
    } else {
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static int usart_can_receive(void *opaque)
{
    GD32State *s = opaque;

    return sizeof(s->hq) - s->hq_len;
}

static void usart_receive(void *opaque, const uint8_t *buf, int size)
{
    GD32State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t at = s->hq_off ? now : MAX(now, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT));
    int i;

    if (at > now) {
        s->hq_held += size;
        s->hq_longest = MAX(s->hq_longest, at - now);
    }
    for (i = 0; i < size && s->hq_len < sizeof(s->hq); i++) {
        unsigned to = (s->hq_head + s->hq_len++) % sizeof(s->hq);

        s->hq[to] = buf[i];
        s->hq_at[to] = at;
    }
    usart_hold_run(s);
}

static void usart_rt_expired(void *opaque)
{
    GD32State *s = opaque;

    s->us_stat1 |= US_RTF;
    usart_update(s);
}

static uint32_t usart_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00:
        return s->us_stat;
    case 0x04:
        {
            uint8_t byte = s->us_rx;

            s->us_stat &= ~US_RBNE;
            usart_update(s);
            if (s->whole) {
                /*
                 * The next byte not before half a byte's time from now.  A handler reads a byte and
                 * then clears the flag (the CFS nano's program does); a byte that came in between
                 * would be lost - on a chip that takes a byte's time over it, and here when the
                 * emulator was a little late with the handler.
                 */
                int64_t bit = s->us_baud && s->us_clk ? (int64_t)(s->us_baud & 0xffff) * NANOSECONDS_PER_SECOND / s->us_clk : 4340;

                s->us_rx_free_at = MAX(s->us_rx_free_at, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * bit);
                usart_feed(s);
            } else {
                usart_hold_soon(s);
            }
            return byte;
        }
    case 0x08:
        return s->us_baud;
    case 0x0c: case 0x10: case 0x14:
        return s->us_ctl[(reg - 0x0c) / 4];
    case 0x80:
        return s->us_ctl3;
    case 0x84:
        return s->us_rt;
    case 0x88:
        return s->us_stat1;
    }
    return 0;
}

/*
 * What the chip sends is kept until the other end takes it.  A write that gives up when the
 * socket is full for a moment (each byte is a packet of its own to a Unix socket; a few
 * hundred of them waiting fill it) lost bytes out of the middle of Klipper's messages: the
 * pad retransmitted, fell seconds behind and the firmware shut down with "Stepper too far in
 * past" ten minutes into a print.  Bytes are dropped only when 64 KiB are waiting - nobody
 * is listening then, and the emulator must not wait for that.
 */
static void usart_tx_flush(GD32State *s);

static gboolean usart_tx_ready(void *do_not_use, GIOCondition cond, void *opaque)
{
    GD32State *s = opaque;

    s->us_tx_watch = 0;
    usart_tx_flush(s);
    return G_SOURCE_REMOVE;
}

static void usart_tx_flush(GD32State *s)
{
    while (s->us_tx_len) {
        int n = qemu_chr_fe_write(&s->chr, s->us_tx, s->us_tx_len);

        if (n <= 0) {
            if (!s->us_tx_watch) {
                s->us_tx_watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP, usart_tx_ready, s);
                if (!s->us_tx_watch) {
                    s->us_tx_len = 0;           /* nothing connected that could ever take it */
                }
            }
            return;
        }
        s->us_tx_len -= n;
        memmove(s->us_tx, s->us_tx + n, s->us_tx_len);
    }
}

static void usart_tx_bh(void *opaque)
{
    GD32State *s = opaque;

    if (!s->us_tx_watch) {
        usart_tx_flush(s);
    }
}

static void usart_send(GD32State *s, uint8_t ch)
{
    if (s->boot || s->us_cut) {
        return;                     /* the boot loader has the line; or the cable is out */
    }
    if (s->us_ctl[0] & (1 << 3)) {
        /* sent at once as far as the chip is concerned: the register is free again */
        if (s->us_tx_len < sizeof(s->us_tx)) {
            s->us_tx[s->us_tx_len++] = ch;
        }
        if (s->line_bytes) {
            s->line_bytes(s->board, false, &ch, 1);
        }
        s->us_sent++;
        qemu_bh_schedule(s->us_tx_bh);
    }
}

/*
 * ---- a chip without a program ----
 * A simulated controller chip (klipper_sim.c.inc, through printer_boards.c): nothing runs in
 * the processor; a model of the firmware has the chip's line to the printer's computer and
 * its pins.  The line is USART1's as above - the boot loader played on it, the hold of bytes
 * that came before the machine's time had reached them, the tap for the deadline watch - and
 * what would go to the firmware goes to `rx`, a byte at a time.
 */
void gd32_sim(GD32State *s, void (*rx)(void *board, const uint8_t *buf, int size))
{
    s->sim_rx = rx;
}

/* what the model says to the printer's computer */
void gd32_sim_send(GD32State *s, const uint8_t *buf, int len)
{
    if (s->boot || s->us_cut) {
        return;                     /* the boot loader has the line; or the cable is out */
    }
    if (s->us_tx_len + len <= sizeof(s->us_tx)) {
        memcpy(s->us_tx + s->us_tx_len, buf, len);
        s->us_tx_len += len;
    }
    if (s->line_bytes) {
        s->line_bytes(s->board, false, buf, len);
    }
    s->us_sent += len;
    qemu_bh_schedule(s->us_tx_bh);
}

/* the model drives a pin (level 0 or 1), or makes it an input (level -1; pull: its own resistor up) */
void gd32_sim_pin(GD32State *s, int pin, int level, bool pull)
{
    GD32Port *p;
    int n = pin % 16;

    if (pin < 0 || pin / 16 >= s->nport) {
        return;
    }
    p = &s->port[pin / 16];
    if (p->e230) {
        p->mode = deposit32(p->mode, 2 * n, 2, level >= 0 ? 1 : 0);
        p->omode &= ~(1u << n);
        p->pud = deposit32(p->pud, 2 * n, 2, level < 0 && pull ? 1 : 0);
    } else {
        /* an output, push-pull; or an input: floating (4), or with the chip's pull (8), up by the output latch */
        p->ctl = deposit64(p->ctl, 4 * n, 4, level >= 0 ? 3 : pull ? 8 : 4);
    }
    if (level >= 0 || pull) {
        p->octl = level != 0 ? p->octl | 1u << n : p->octl & ~(1u << n);
    }
    port_changed(s, pin / 16);
    exti_look(s);
}

/*
 * The E230's USART (registers as in the STM32F0).  Its control register 0 is kept in the
 * F303's form - the same bits but for "enabled", which is bit 0 here and bit 13 there.
 */
uint32_t gd32_usart_e230_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00: return (s->us_ctl[0] & ~(1 << 13)) | (s->us_ctl[0] >> 13 & 1);
    case 0x04: case 0x08: return s->us_ctl[reg / 4];
    case 0x0c: return s->us_baud;
    case 0x1c: return s->us_stat;
    case 0xd0: return s->family == GD32_H737 ? s->us_fcs | US_FCS_TX_FLAGS : 0;
    case 0x24:
        s->us_stat &= ~US_RBNE;
        usart_update(s);
        usart_hold_soon(s);
        return s->us_rx;
    }
    return 0;
}

void gd32_usart_e230_write(GD32State *s, unsigned reg, uint32_t val)
{
    switch (reg) {
    case 0x00: s->us_ctl[0] = (val & ~(1 << 13 | 1)) | (val & 1) << 13; break;
    case 0x04: case 0x08: s->us_ctl[reg / 4] = val; break;
    case 0x0c: s->us_baud = val; break;
    case 0x20: s->us_stat &= ~(val & US_TC); break;
    case 0x28: usart_send(s, val); break;
    case 0xd0:
        if (s->family == GD32_H737) {
            s->us_fcs = val & ~(US_FCS_TX_FLAGS | 1 << 7);
        }
        break;
    }
    usart_update(s);
}

/*
 * The E230's TIMER2 as Creality's Klipper uses it (src/gd32/gd32e23x_timer.c): a 16-bit
 * counter at half the CPU clock that the firmware reads as a free-running clock, with the
 * "reload" register as the moment of the next interrupt.  So it is modelled: the count runs
 * round its 16 bits, and reaching the reload value raises the update flag.  (By the data
 * sheet the count would start again at 0 there; the firmware's arithmetic, and printers
 * that keep time, say it does not.)
 */
static uint64_t t2_ticks(GD32State *s)
{
    return gd32_cycles(s) / (s->t2_psc + 1);
}

static uint16_t t2_count(GD32State *s)
{
    return s->t2_ctl0 & 1 ? s->t2_cnt + (t2_ticks(s) - s->t2_since) : s->t2_cnt;
}

/*
 * Kalico's builds for these chips (SimpleAF's, src/gd32/gd32e23x_timer.c of
 * pellcorp/k1-kalico-firmware - for the F303 too) keep time with TIMER2 the data sheet's way:
 * the count runs round 0xffff and channel 0's compare value (CH0CV, 0x34) is the next
 * interrupt's moment (CH0IF, bit 1 of the flags; CH0IE, bit 1 of DMAINTEN).  Both kinds are
 * done: the moment the count reaches the reload value raises the update flag (bit 0), the
 * moment it reaches CH0CV the channel's (bit 1).  Creality's firmware does not use channel 0.
 */
#define TIMER2_PAGE 0x00400         /* an F303's TIMER2 (not a whole chip's: tim[1] there) */

static void t2_update(GD32State *s)
{
    uint16_t now = t2_count(s);
    uint16_t left = (uint16_t)s->t2_car - now, left_cc = (uint16_t)s->t2_ch0cv - now;
    uint64_t ticks = t2_ticks(s), at;

    qemu_set_irq(s->t2_irq, s->t2_intf & s->t2_inten & 3);
    if (!(s->t2_ctl0 & 1)) {
        timer_del(s->t2_timer);
        return;
    }
    s->t2_up_at = ticks + (left ? left : 0x10000);
    s->t2_cc_at = ticks + (left_cc ? left_cc : 0x10000);
    at = (s->t2_inten & 2 ? MIN(s->t2_up_at, s->t2_cc_at) : s->t2_up_at) * (s->t2_psc + 1);
    timer_mod(s->t2_timer, muldiv64_round_up(at, NANOSECONDS_PER_SECOND, s->hz));
}

static void t2_expired(void *opaque)
{
    GD32State *s = opaque;
    uint64_t ticks = t2_ticks(s);

    if (ticks >= s->t2_up_at) {
        s->t2_intf |= 1;
    }
    if ((s->t2_inten & 2) && ticks >= s->t2_cc_at) {
        s->t2_intf |= 2;
    }
    t2_update(s);
}

static void t2_sync(GD32State *s)
{
    s->t2_cnt = t2_count(s);
    s->t2_since = t2_ticks(s);
}

static uint32_t t2_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00: return s->t2_ctl0;
    case 0x0c: return s->t2_inten;
    case 0x10: return s->t2_intf;
    case 0x24: return t2_count(s);
    case 0x28: return s->t2_psc;
    case 0x2c: return s->t2_car;
    case 0x34: return s->t2_ch0cv;
    }
    return 0;
}

static void t2_write(GD32State *s, unsigned reg, uint32_t val)
{
    t2_sync(s);
    switch (reg) {
    case 0x00: s->t2_ctl0 = val; break;
    case 0x0c: s->t2_inten = val; break;
    case 0x10: s->t2_intf &= val; break;        /* a flag is cleared by writing 0 to it */
    case 0x24: s->t2_cnt = val; break;
    case 0x28: s->t2_psc = val & 0xffff; t2_sync(s); break;
    case 0x2c: s->t2_car = val & 0xffff; break;
    case 0x34: s->t2_ch0cv = val & 0xffff; break;
    }
    t2_update(s);
}

static void usart_write(GD32State *s, unsigned reg, uint32_t val)
{
    uint8_t ch = val;

    switch (reg) {
    case 0x00:
        s->us_stat &= val | ~(US_RBNE | US_TC);         /* these two are cleared by writing 0 */
        break;
    case 0x04:
        usart_send(s, ch);
        break;
    case 0x08:
        s->us_baud = val;
        break;
    case 0x0c: case 0x10: case 0x14:
        s->us_ctl[(reg - 0x0c) / 4] = val;
        break;
    case 0x80:
        s->us_ctl3 = s->whole ? val : 0;
        break;
    case 0x84:
        s->us_rt = val;
        break;
    case 0x88:
        s->us_stat1 &= val;                             /* cleared by writing 0 */
        break;
    }
    usart_update(s);
}

/*
 * ---- the rest of an F303, for a chip that runs a whole program of its own (gd32_whole()) ----
 * Creality's Klipper firmware needs none of this; the firmware of their CFS nano filament unit
 * (unit_frame.c and its boards) does, and so does a boot loader in front of it:
 * - a clock that is what the RCU's registers say (8 MHz from the internal oscillator after a
 *   reset, 120 MHz once the firmware has set its PLL up), so that SysTick and the timers count
 *   as the program reckons;
 * - flash that the FMC erases a 2 KiB page of and writes a word into (the program keeps
 *   settings in its last pages; the loader writes a new program);
 * - the chip's own words above the flash: its size and the 12-byte number;
 * - TIMER1 to TIMER6 as counters with an "update" at the end of each period: an interrupt
 *   (the program steps its two motors from TIMER3 and TIMER4, an edge a period), or a request
 *   to DMA0 (TIMER1: the program sends its light chain's bits as compare values, one a period);
 * - DMA0: a channel fed by a timer's updates takes a half-word from memory for each, and at
 *   the end of its count raises "transfer complete" and hands the board the lot;
 * - CAN0: a bxCAN-style controller (bxcan.c) whose bus is the board's - the CAN units' link to
 *   the printer, and the nano's second link (a K3 does not use it).
 * Register layouts: GigaDevice's GD32F30x firmware library, which both programs are built on.
 */

static uint32_t rcu_sys_hz(GD32State *s)
{
    static const uint8_t ahb_shift[8] = { 1, 2, 3, 4, 6, 7, 8, 9 };
    uint32_t cfg0 = s->rcu[0x04 / 4], hz = 8000000;

    if (s->at32) {
        return at32_sys_hz(s);                  /* Artery's PLL is reckoned otherwise (at32.c) */
    }
    if ((cfg0 & 3) == 2) {
        unsigned mf = (cfg0 >> 18 & 15) | (cfg0 >> 27 & 1) << 4 | (cfg0 >> 30 & 1) << 5;
        unsigned factor = mf < 13 ? mf + 2 : mf == 13 ? 15 : mf < 16 ? 16 : mf + 1;

        hz = (cfg0 & (1 << 16) ? 8000000 / ((cfg0 >> 17 & 1) + 1) : 4000000) * factor;
    }
    if (cfg0 & 0x80) {
        hz >>= ahb_shift[cfg0 >> 4 & 7];
    }
    return hz;
}

/* the clock of TIMER1 to TIMER6: APB1's, doubled when APB1 is divided */
static uint32_t tim_clk(GD32State *s)
{
    unsigned div = s->rcu[0x04 / 4] >> 8 & 7;

    return div & 4 ? (s->hz >> (div - 3)) * 2 : s->hz;
}

uint32_t gd32_tim_clk(GD32State *s)
{
    return tim_clk(s);
}

uint32_t gd32_usart_f303_read(GD32State *s, unsigned reg)
{
    return usart_read(s, reg);
}

void gd32_usart_f303_write(GD32State *s, unsigned reg, uint32_t val)
{
    usart_write(s, reg, val);
}

static void rcu_changed(GD32State *s)
{
    uint32_t hz = rcu_sys_hz(s);
    unsigned div = s->rcu[0x04 / 4] >> 8 & 7;

    s->us_clk = div & 4 ? hz >> (div - 3) : hz;         /* USART1 is on APB1 */
    s->can0.clock_hz = s->us_clk;                       /* and CAN0 */

    if (hz != s->hz) {
        s->cyc_base = gd32_cycles(s);
        s->cyc_t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->hz = hz;
        systick_arm(s);
    }
}

/* flash and the FMC */

#define FMC_PAGE    0x800
#define FMC_BUSY    (1 << 0)
#define FMC_PGERR   (1 << 2)
#define FMC_WPERR   (1 << 4)
#define FMC_ENDF    (1 << 5)
#define FMC_PG      (1 << 0)
#define FMC_PER     (1 << 1)
#define FMC_START   (1 << 6)
#define FMC_LK      (1 << 7)

static void flash_touched(GD32State *s, hwaddr at, hwaddr len)
{
    memory_region_flush_rom_device(&s->flash, at, len);     /* code translated from there is no longer what is there */
    s->flash_writes++;
    if (s->flash_changed) {
        s->flash_changed(s->board);
    }
}

static uint64_t flash_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32State *s = opaque;

    return ldn_le_p((uint8_t *)memory_region_get_ram_ptr(&s->flash) + addr, size);
}

static void flash_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32State *s = opaque;
    uint8_t *p = (uint8_t *)memory_region_get_ram_ptr(&s->flash) + addr;
    unsigned i;

    if (s->fmc_locked || !(s->fmc_ctl & FMC_PG) || size < 2) {
        s->fmc_stat |= FMC_WPERR;
        return;
    }
    for (i = 0; i < size; i++) {
        if (p[i] != 0xff) {
            s->fmc_stat |= FMC_PGERR;           /* not erased: nothing is written */
            return;
        }
    }
    stn_le_p(p, size, val);
    s->fmc_stat |= FMC_ENDF;
    flash_touched(s, addr, size);
}

static const MemoryRegionOps flash_ops = {
    .read = flash_read, .write = flash_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1, .valid.max_access_size = 4,
};

static uint32_t fmc_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00: return s->fmc[0];
    case 0x0c: return s->fmc_stat;
    case 0x10: return s->fmc_ctl | (s->fmc_locked ? FMC_LK : 0);
    case 0x14: return s->fmc_addr;
    case 0x50: return FMC_LK;                   /* the second bank, which a chip of 256 KiB has not */
    }
    return 0;
}

static void fmc_write(GD32State *s, unsigned reg, uint32_t val)
{
    switch (reg) {
    case 0x00:
        s->fmc[0] = val;
        break;
    case 0x04:                                  /* two keys, one after the other, open it */
        if (val == 0x45670123) {
            s->fmc_key = 1;
        } else {
            if (s->fmc_key == 1 && val == 0xcdef89ab) {
                s->fmc_locked = false;
            }
            s->fmc_key = 0;
        }
        break;
    case 0x0c:
        s->fmc_stat &= ~(val & (FMC_PGERR | FMC_WPERR | FMC_ENDF));
        break;
    case 0x10:
        if (s->fmc_locked) {
            break;
        }
        s->fmc_ctl = val & 0x3f;
        if ((val & FMC_START) && (val & FMC_PER)) {
            hwaddr at = (s->fmc_addr - FLASH_BASE) & ~(hwaddr)(FMC_PAGE - 1);

            if (s->fmc_addr >= FLASH_BASE && at < s->flash_size) {
                memset((uint8_t *)memory_region_get_ram_ptr(&s->flash) + at, 0xff, FMC_PAGE);
                s->fmc_stat |= FMC_ENDF;
                flash_touched(s, at, FMC_PAGE);
            } else {
                s->fmc_stat |= FMC_WPERR;
            }
        }
        if (val & FMC_LK) {
            s->fmc_locked = true;
        }
        break;
    case 0x14:
        s->fmc_addr = val;
        break;
    }
}

/* DMA0 */

static void dma_irqs(GD32State *s)
{
    int ch;

    for (ch = 0; ch < 7; ch++) {
        qemu_set_irq(s->dma_irq[ch], (s->dma_intf >> (4 * ch) & s->dma_ch[ch].ctl & 0xe) != 0);
    }
}

/* a request to a channel: one item goes from memory to the peripheral */
static void dma_request(GD32State *s, int ch)
{
    struct GD32Dma *c = &s->dma_ch[ch];
    hwaddr at = c->maddr + 2 * c->done - SRAM_BASE;

    if (!(c->ctl & 1) || !c->cnt) {
        return;
    }
    if (c->maddr >= SRAM_BASE && at + 2 <= SRAM_SIZE && c->done < ARRAY_SIZE(s->dma_buf)) {
        s->dma_buf[c->done] = lduw_le_p((uint8_t *)memory_region_get_ram_ptr(&s->sram) + at);
    }
    c->done++;
    if (--c->cnt == 0) {
        s->dma_intf |= 3 << (4 * ch);           /* something happened; the transfer is complete */
        if (s->dma_frame) {
            s->dma_frame(s->board, ch, s->dma_buf, MIN(c->done, ARRAY_SIZE(s->dma_buf)));
        }
        dma_irqs(s);
    }
}

static uint32_t dma_read(GD32State *s, unsigned reg)
{
    int ch = (reg - 8) / 0x14;

    if (reg == 0) {
        return s->dma_intf;
    }
    if (reg < 8 || ch >= 7) {
        return 0;
    }
    switch ((reg - 8) % 0x14) {
    case 0x00: return s->dma_ch[ch].ctl;
    case 0x04: return s->dma_ch[ch].cnt;
    case 0x08: return s->dma_ch[ch].paddr;
    case 0x0c: return s->dma_ch[ch].maddr;
    }
    return 0;
}

static void dma_write(GD32State *s, unsigned reg, uint32_t val)
{
    int ch = (reg - 8) / 0x14;

    if (reg == 4) {
        int i;

        for (i = 0; i < 7; i++) {               /* a channel's first bit clears its four */
            if (val >> (4 * i) & 1) {
                val |= 0xf << (4 * i);
            }
        }
        s->dma_intf &= ~val;
    } else if (reg >= 8 && ch < 7) {
        struct GD32Dma *c = &s->dma_ch[ch];

        switch ((reg - 8) % 0x14) {
        case 0x00:
            if ((val & 1) && !(c->ctl & 1)) {
                c->done = 0;
            }
            c->ctl = val;
            break;
        case 0x04: c->cnt = val & 0xffff; break;
        case 0x08: c->paddr = val; break;
        case 0x0c: c->maddr = val; break;
        }
    }
    dma_irqs(s);
}

/* TIMER1 to TIMER6 */

#define TIM_CTL0    (0x00 / 4)
#define TIM_DMAINTEN (0x0c / 4)
#define TIM_INTF    (0x10 / 4)
#define TIM_SWEVG   (0x14 / 4)
#define TIM_CNT     (0x24 / 4)
#define TIM_PSC     (0x28 / 4)
#define TIM_CAR     (0x2c / 4)

static int64_t tim_tick_ns(GD32Timer *t, uint64_t ticks)
{
    return muldiv64_round_up(ticks * ((t->reg[TIM_PSC] & 0xffff) + 1), NANOSECONDS_PER_SECOND, tim_clk(t->chip));
}

static int64_t tim_period_ns(GD32Timer *t)
{
    return MAX(tim_tick_ns(t, (t->reg[TIM_CAR] & 0xffff) + 1), 500);
}

/*
 * The end of a period is only an event when something waits for it: the update interrupt, the
 * DMA request (TIMER1's lights), or a single pulse that stops the counter.  A timer that only
 * makes PWM (the units' motors and lights, 40 to 50 kHz) is not woken at every period: that was
 * 150 000 events a second in the CFS mini's emulator, a whole host core.  Its count is reckoned
 * from t0 when read, and a polled update flag when the flags are read (tim_read()).
 */
static bool tim_wanted(GD32Timer *t)
{
    return (t->reg[TIM_DMAINTEN] & 1) || (t->n == 0 && (t->reg[TIM_DMAINTEN] & (1 << 8))) || (t->reg[TIM_CTL0] & (1 << 3));
}

static void tim_update(GD32Timer *t)
{
    qemu_set_irq(t->irq, (t->reg[TIM_INTF] & t->reg[TIM_DMAINTEN] & 0x1f) != 0);    /* the update and the four channels (gd32_capture()) */
    if ((t->reg[TIM_CTL0] & 1) && tim_wanted(t)) {
        timer_mod(t->timer, t->t0 + tim_period_ns(t));
    } else {
        timer_del(t->timer);
    }
}

static void tim_expired(void *opaque)
{
    GD32Timer *t = opaque;

    t->t0 += tim_period_ns(t);
    t->reg[TIM_INTF] |= 1;
    if (t->reg[TIM_CTL0] & (1 << 3)) {
        t->reg[TIM_CTL0] &= ~1;                 /* a single pulse: the counter stops */
    }
    if (t->n == 0 && (t->reg[TIM_DMAINTEN] & (1 << 8))) {
        dma_request(t->chip, 1);                /* TIMER1's update asks DMA0's channel 1 */
    }
    tim_update(t);
}

static uint32_t tim_read(GD32Timer *t, unsigned reg)
{
    if (reg / 4 == TIM_INTF && (t->reg[TIM_CTL0] & 1) && !tim_wanted(t)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), period = tim_period_ns(t);

        if (now >= t->t0 + period) {
            t->t0 += (now - t->t0) / period * period;   /* periods have ended unwatched: the flag is up */
            t->reg[TIM_INTF] |= 1;
        }
    }
    if (reg / 4 == TIM_CNT && (t->reg[TIM_CTL0] & 1)) {
        int64_t tick = tim_tick_ns(t, 1);

        return ((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->t0) / MAX(tick, 1)) % ((t->reg[TIM_CAR] & 0xffff) + 1);
    }
    return reg < sizeof(t->reg) ? t->reg[reg / 4] : 0;
}

static void tim_write(GD32Timer *t, unsigned reg, uint32_t val)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (reg >= sizeof(t->reg)) {
        return;
    }
    switch (reg / 4) {
    case TIM_CTL0:
        if ((val & 1) && !(t->reg[TIM_CTL0] & 1)) {
            t->t0 = now - tim_tick_ns(t, t->reg[TIM_CNT]);
        }
        t->reg[TIM_CTL0] = val;
        break;
    case TIM_INTF:
        t->reg[TIM_INTF] &= val;                /* a flag is cleared by writing 0 to it */
        break;
    case TIM_SWEVG:
        if (val & 1) {                          /* an update by hand: the count starts anew */
            t->reg[TIM_CNT] = 0;
            t->t0 = now;
        }
        break;
    case TIM_CNT:
        t->reg[TIM_CNT] = val & 0xffff;
        t->t0 = now - tim_tick_ns(t, val & 0xffff);
        break;
    default:
        t->reg[reg / 4] = val;
        break;
    }
    tim_update(t);
}

/*
 * An edge on a pin that is a timer's capture input (a whole chip's; the board made the edge
 * with gd32_set_pin()).  Only what has been needed: PB6 to PB9, channels 1 to 4 of the timer at
 * 0x40000800 (an F103's TIM4, Artery's TMR4, GigaDevice's TIMER3) in the pins' usual places.  A
 * channel that is switched on takes the count and raises its flag - and its interrupt, if
 * asked for; which edges count is not looked at (the U1's mains watch asks for both).
 */
void gd32_capture(GD32State *s, int pin)
{
    GD32Timer *t = &s->tim[2];
    int ch = pin - GD32_PIN('B', 6);

    if (!s->whole || ch < 0 || ch > 3 || !(t->reg[TIM_CTL0] & 1) || !(t->reg[0x20 / 4] >> (4 * ch) & 1)) {
        return;
    }
    t->reg[0x34 / 4 + ch] = tim_read(t, TIM_CNT * 4);
    t->reg[TIM_INTF] |= 2 << ch;
    tim_update(t);
}

void gd32_usart_cut(GD32State *s, bool cut)
{
    s->us_cut = cut;
}

/* the pages of the peripheral area that only such a chip has; false: not one of them */

#define TIMER1      0x00000         /* TIMER1 to TIMER6, a page each */
#define CAN0        0x06400
#define DMA0        0x20000
#define ADC1        0x12800
#define ADC2        0x13c00
#define TIMER0      0x12c00         /* the advanced timer, as TIMER1..6 (PWM; no interrupt wired: no program here wants one) */
#define USART0      0x13800
#define UART3       0x04c00
#define UART4       0x05000

static void adc_write_n(GD32State *s, uint32_t *adc, int n, unsigned reg, uint32_t val);

static bool whole_read(GD32State *s, unsigned page, unsigned reg, uint32_t *v)
{
    switch (page) {
    case TIMER1 ... TIMER1 + 0x400 * 5:
        *v = tim_read(&s->tim[page / 0x400], reg);
        return true;
    case TIMER0:
        *v = tim_read(&s->tim0, reg);
        return true;
    case DMA0:
        *v = dma_read(s, reg);
        return true;
    case ADC1: case ADC2:
        *v = s->adc12[page == ADC2][reg / 4];
        return true;
    case USART0: case UART3: case UART4:
        /* the units' other UARTs (RS-485 fallbacks, nothing on them here): what is written is kept, a byte "sent" at once, nothing comes */
        *v = reg == 0 ? US_TC | US_TBE : reg < 0x100 ? s->uart_stub[page == USART0 ? 0 : page == UART3 ? 1 : 2][reg / 4] : 0;
        return true;
    case CAN0:
        *v = bxcan_read(&s->can0, reg, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return true;
    }
    return false;
}

static bool whole_write(GD32State *s, unsigned page, unsigned reg, uint32_t val)
{
    switch (page) {
    case TIMER1 ... TIMER1 + 0x400 * 5:
        tim_write(&s->tim[page / 0x400], reg, val);
        return true;
    case TIMER0:
        tim_write(&s->tim0, reg, val);
        return true;
    case DMA0:
        dma_write(s, reg, val);
        return true;
    case ADC1: case ADC2:
        adc_write_n(s, s->adc12[page == ADC2], 1 + (page == ADC2), reg, val);
        return true;
    case USART0: case UART3: case UART4:
        if (reg < 0x100) {
            s->uart_stub[page == USART0 ? 0 : page == UART3 ? 1 : 2][reg / 4] = val;
        }
        return true;
    case CAN0:
        bxcan_write(&s->can0, reg, val, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return true;
    }
    return false;
}

static void whole_reset(GD32State *s)
{
    int i;

    if (!s->tim[0].timer) {
        return;
    }
    s->cyc_base = gd32_cycles(s);
    s->cyc_t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->hz = rcu_sys_hz(s);
    s->us_clk = s->hz;
    s->us_ctl3 = s->us_rt = s->us_stat1 = 0;
    s->us_sent = 0;
    s->rxq_len = 0;
    timer_del(s->us_rt_timer);
    s->fmc_locked = true;
    s->fmc_key = 0;
    s->fmc_stat = s->fmc_ctl = s->fmc_addr = 0;
    for (i = 0; i < 6; i++) {
        memset(s->tim[i].reg, 0, sizeof(s->tim[i].reg));
        tim_update(&s->tim[i]);
    }
    memset(s->tim0.reg, 0, sizeof(s->tim0.reg));
    tim_update(&s->tim0);
    memset(s->dma_ch, 0, sizeof(s->dma_ch));
    memset(s->adc12, 0, sizeof(s->adc12));
    memset(s->uart_stub, 0, sizeof(s->uart_stub));
    s->dma_intf = 0;
    dma_irqs(s);
    s->can0.clock_hz = s->us_clk;
    bxcan_reset(&s->can0);
}

/* CAN0's side of the chip: its bus is the board's, its time the machine's */
static void can_send(void *opaque, const BxCanFrame *f)
{
    GD32State *s = opaque;

    if (s->can_sent) {
        s->can_sent(s->board, f);
    }
}

static void can_irq(void *opaque, int line, bool level)
{
    GD32State *s = opaque;

    qemu_set_irq(s->can_irq[line], level);
}

static void can_wake_at(void *opaque, int64_t ns)
{
    GD32State *s = opaque;

    if (ns < 0) {
        timer_del(s->can_timer);
    } else {
        timer_mod(s->can_timer, ns);
    }
}

static void can_timer_expired(void *opaque)
{
    GD32State *s = opaque;

    bxcan_tick(&s->can0, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

bool gd32_can_receive(GD32State *s, const BxCanFrame *f)
{
    return s->whole && bxcan_receive(&s->can0, f);
}

static void whole_init(GD32State *s, Object *owner, const char *name, DeviceState *armv7m)
{
    static const int tim_irqn[6] = { 28, 29, 30, 50, 54, 55 };
    g_autofree char *n_sys = g_strdup_printf("%s.sysmem", name);
    uint8_t *sys;
    int i;

    for (i = 0; i < 6; i++) {
        s->tim[i].chip = s;
        s->tim[i].n = i;
        s->tim[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tim_expired, &s->tim[i]);
        s->tim[i].irq = qdev_get_gpio_in(armv7m, tim_irqn[i]);
    }
    s->tim0.chip = s;
    s->tim0.n = 100;                            /* (not TIMER1's DMA request: tim_expired()) */
    s->tim0.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tim_expired, &s->tim0);
    for (i = 0; i < 7; i++) {
        s->dma_irq[i] = qdev_get_gpio_in(armv7m, 11 + i);
    }
    for (i = 0; i < 4; i++) {
        s->can_irq[i] = qdev_get_gpio_in(armv7m, 19 + i);      /* CAN0: sent, FIFO 0, FIFO 1, errors and modes */
    }
    s->can0.opaque = s;
    s->can0.send = can_send;
    s->can0.irq = can_irq;
    s->can0.wake_at = can_wake_at;
    s->can_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, can_timer_expired, s);
    /* the chip's own words: how much flash it has (KiB), and its number */
    memory_region_init_rom(&s->sysmem, NULL, n_sys, 0x1000, &error_fatal);
    memory_region_add_subregion(&s->mem, 0x1ffff000, &s->sysmem);
    sys = memory_region_get_ram_ptr(&s->sysmem);
    memset(sys, 0xff, 0x1000);
    stw_le_p(sys + 0x7e0, s->flash_size / KiB);
    stw_le_p(sys + 0x7e2, 48);
    memcpy(sys + 0x7e8, s->uid, 12);
}

void gd32_whole(GD32State *s, const uint8_t uid[12], uint32_t flash_size)
{
    s->whole = true;
    s->flash_size = flash_size;
    memcpy(s->uid, uid, 12);
}

uint8_t *gd32_flash(GD32State *s)
{
    return memory_region_get_ram_ptr(&s->flash);
}

/*
 * ---- USART2 ----
 * The K2's tool head board has the extruder's closed-loop motor drive on it: an RS-485 board
 * like those of X and Y, but on this chip's USART2 instead of the printer's own line.
 * Klipper speaks to it through the chip (the firmware's "transparent_send": the bytes go out
 * here, and what comes back within the time given is sent on as "transparent_response").
 * The firmware does not use the USART's interrupt: it looks at the status register from its
 * timer - "may send" (bit 7) and "a byte has come" (bit 5).  So: what is written goes to the
 * boards behind (gd32_behind(); none: nobody answers), and their answer can be read byte by
 * byte, the first a moment after the question's last, the others a byte's time apart.
 * On a board with nothing there, the registers keep what is written and nothing ever comes.
 */
#define U2_TURN_NS  (200 * SCALE_US)

static int64_t u2_byte_ns(GD32State *s)
{
    /* ten bits a byte; the divider is of the 60 MHz of this half of the chip (230400: 260) */
    return s->u2_baud ? (int64_t)s->u2_baud * 10 * NANOSECONDS_PER_SECOND / 60000000 : 43 * SCALE_US;
}

static bool u2_has_byte(GD32State *s)
{
    return s->u2_at < s->u2_len && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->u2_due;
}

static uint32_t usart2_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00:
        return US_TBE | US_TC | (u2_has_byte(s) ? US_RBNE : 0);
    case 0x04:
        if (u2_has_byte(s)) {
            s->u2_due += u2_byte_ns(s);
            return s->u2_rx[s->u2_at++];
        }
        return 0;
    case 0x08:
        return s->u2_baud;
    case 0x0c: case 0x10: case 0x14:
        return s->u2_ctl[(reg - 0x0c) / 4];
    }
    return 0;
}

static void usart2_write(GD32State *s, unsigned reg, uint32_t val)
{
    switch (reg) {
    case 0x04:
        if (s->u2_line && (s->u2_ctl[0] & (1 << 13 | 1 << 3)) == (1 << 13 | 1 << 3)) {
            int n;

            if (s->u2_at == s->u2_len) {
                s->u2_at = s->u2_len = 0;
            }
            n = t113_rs485_line_byte(s->u2_line, val, s->u2_rx + s->u2_len, sizeof(s->u2_rx) - s->u2_len);
            if (n) {
                if (s->u2_at == s->u2_len) {
                    s->u2_due = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + u2_byte_ns(s) + U2_TURN_NS;
                }
                s->u2_len += n;
            }
        }
        break;
    case 0x08:
        s->u2_baud = val;
        break;
    case 0x0c: case 0x10: case 0x14:
        s->u2_ctl[(reg - 0x0c) / 4] = val;
        break;
    }
}

bool gd32_behind(GD32State *s, const char *description, char **bad)
{
    s->u2_line = t113_rs485_line_new(description, bad);
    return s->u2_line != NULL;
}

/* ---- ADC0 ---- */

#define ADC_STAT    (0x00 / 4)
#define ADC_CTL1    (0x08 / 4)
#define ADC_RSQ2    (0x34 / 4)
#define ADC_RDATA   (0x4c / 4)

/* converter `n` (0 to 2: ADC1 and ADC2 only on a whole chip, their channels given to the board as 32 * n + input) */
static void adc_write_n(GD32State *s, uint32_t *adc, int n, unsigned reg, uint32_t val)
{
    if (reg / 4 == ADC_CTL1) {
        if (val & (1 << 22)) {                  /* start a conversion of the first channel in the sequence */
            unsigned ch = adc[ADC_RSQ2] & 0x1f;

            adc[ADC_RDATA] = s->adc_read ? MIN(s->adc_read(s->board, 32 * n + ch), 4095) : 0;
            adc[ADC_STAT] |= 1 << 4 | 1 << 1;   /* started, done */
        }
        val &= ~(1 << 22 | 1 << 3 | 1 << 2);    /* start and both calibration bits clear themselves */
    }
    adc[reg / 4] = val;
}

static void adc_write(GD32State *s, unsigned reg, uint32_t val)
{
    adc_write_n(s, s->adc, 0, reg, val);
}

/* ---- the peripheral area ---- */

static uint64_t periph_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32State *s = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;
    uint32_t v;

    if (s->at32 && at32_periph_read(s, page, reg, &v)) {
        return v;                               /* what an Artery chip has otherwise, or elsewhere (at32.c) */
    }
    switch (page) {
    case FWDGT:
        return reg < 0x0c ? s->fwdgt[reg / 4] : 0;      /* status: no update pending */
    case USART1:
        return usart_read(s, reg);
    case USART2:
        return usart2_read(s, reg);
    case PMU:
        /* status: the high-drive mode is on and switched to as soon as it is asked for */
        return reg == 0 ? s->pmu[0] : reg == 4 ? (s->pmu[0] & (3 << 16)) : 0;
    case AFIO:
        return reg < 0x20 ? s->afio[reg / 4] : 0;
    case EXTI:
        return reg < 0x18 ? s->exti[reg / 4] : 0;
    case GPIOA ... GPIOA + 0x400 * (GD32_NPORT - 1):
        return gpio_read(s, (page - GPIOA) / 0x400, reg);
    case ADC0:
        return reg < 0x100 ? s->adc[reg / 4] : 0;
    case RCU:
        if (reg >= 0x40) {
            return 0;
        }
        v = s->rcu[reg / 4];
        if (reg == 0x00) {                      /* each oscillator and PLL is stable when enabled */
            v = (v & ~0x2a020002) | ((v & 0x15010001) << 1);
        } else if (reg == 0x04) {               /* the system clock is the one chosen */
            v = (v & ~0xc) | ((v & 3) << 2);
        }
        return v;
    case FMC:
        if (s->whole) {
            return fmc_read(s, reg);
        }
        return reg < 0x10 ? s->fmc[reg / 4] : 0;
    }
    if (s->stm32 && stm32_periph_read(s, page, reg, &v)) {
        return v;
    }
    if (s->whole && whole_read(s, page, reg, &v)) {
        return v;
    }
    if (page == TIMER2_PAGE && s->t2_timer) {
        return t2_read(s, reg);             /* Kalico's clock (t2_update()) */
    }
    qemu_log_mask(LOG_UNIMP, "gd32: read  %08x\n", (unsigned)(PERIPH_BASE + addr));
    return 0;
}

static void periph_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32State *s = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;

    if (s->at32 && at32_periph_write(s, page, reg, val)) {
        return;
    }
    switch (page) {
    case FWDGT:
        if (reg < 0x0c) {
            s->fwdgt[reg / 4] = val;
        }
        return;
    case USART1:
        usart_write(s, reg, val);
        return;
    case USART2:
        usart2_write(s, reg, val);
        return;
    case PMU:
        if (reg == 0) {
            s->pmu[0] = val;
        }
        return;
    case AFIO:
        if (reg < 0x20) {
            s->afio[reg / 4] = val;
            exti_look(s);
        }
        return;
    case EXTI:
        if (reg < 0x18) {
            exti_write(s, reg, val);
        }
        return;
    case GPIOA ... GPIOA + 0x400 * (GD32_NPORT - 1):
        gpio_write(s, (page - GPIOA) / 0x400, reg, val);
        return;
    case ADC0:
        if (reg < 0x100) {
            adc_write(s, reg, val);
        }
        return;
    case RCU:
        if (reg < 0x40) {
            s->rcu[reg / 4] = val;
            if (s->whole) {
                rcu_changed(s);
            }
        }
        return;
    case FMC:
        if (s->whole) {
            fmc_write(s, reg, val);
        } else if (reg < 0x10) {
            s->fmc[reg / 4] = val;
        }
        return;
    }
    if (s->stm32 && stm32_periph_write(s, page, reg, val)) {
        return;
    }
    if (s->whole && whole_write(s, page, reg, val)) {
        return;
    }
    if (page == TIMER2_PAGE && s->t2_timer) {
        t2_write(s, reg, val);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "gd32: write %08x = %08x\n", (unsigned)(PERIPH_BASE + addr), (unsigned)val);
}

static uint64_t e230_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32State *s = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;
    uint32_t v;

    switch (page) {
    case 0x00400: return t2_read(s, reg);
    case 0x03000: return reg < 0x0c ? s->fwdgt[reg / 4] : 0;
    case 0x04400: case 0x13800: return gd32_usart_e230_read(s, reg);
    case 0x21000:
        if (reg >= 0x40) {
            return 0;
        }
        v = s->rcu[reg / 4];
        if (reg == 0x00) {                      /* each oscillator and PLL is stable when enabled */
            v = (v & ~0x2a020002) | ((v & 0x15010001) << 1);
        } else if (reg == 0x04) {               /* the system clock is the one chosen */
            v = (v & ~0xc) | ((v & 3) << 2);
        } else if (reg == 0x24) {               /* the watchdog's oscillator too */
            v |= (v & 1) << 1;
        }
        return v;
    case 0x22000: return reg < 0x10 ? s->fmc[reg / 4] : 0;
    }
    qemu_log_mask(LOG_UNIMP, "gd32e230: read  %08x\n", (unsigned)(PERIPH_BASE + addr));
    return 0;
}

static void e230_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32State *s = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;

    switch (page) {
    case 0x00400: t2_write(s, reg, val); return;
    case 0x03000:
        if (reg < 0x0c) {
            s->fwdgt[reg / 4] = val;
        }
        return;
    case 0x04400: case 0x13800: gd32_usart_e230_write(s, reg, val); return;
    case 0x21000:
        if (reg < 0x40) {
            s->rcu[reg / 4] = val;
        }
        return;
    case 0x22000:
        if (reg < 0x10) {
            s->fmc[reg / 4] = val;
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "gd32e230: write %08x = %08x\n", (unsigned)(PERIPH_BASE + addr), (unsigned)val);
}

static const MemoryRegionOps e230_ops = {
    .read = e230_read, .write = e230_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

static uint64_t e230_gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr / 0x400 < GD32_NPORT ? gd32_gpio_e230_read(opaque, addr / 0x400, addr & 0x3fc) : 0;
}

static void e230_gpio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (addr / 0x400 < GD32_NPORT) {
        gd32_gpio_e230_write(opaque, addr / 0x400, addr & 0x3fc, val);
    }
}

static const MemoryRegionOps e230_gpio_ops = {
    .read = e230_gpio_read, .write = e230_gpio_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

static const MemoryRegionOps periph_ops = {
    .read = periph_read, .write = periph_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

void gd32_reset(GD32State *s)
{
    int n;

    s->st_ctrl = s->st_load = 0;
    s->st_armed = false;
    timer_del(s->st_timer);
    s->dwt_ctrl = 0;
    memset(s->rcu, 0, sizeof(s->rcu));
    s->rcu[0] = 0x83;                           /* the internal 8 MHz oscillator runs */
    memset(s->pmu, 0, sizeof(s->pmu));
    memset(s->fmc, 0, sizeof(s->fmc));
    memset(s->afio, 0, sizeof(s->afio));
    memset(s->exti, 0, sizeof(s->exti));
    s->exti_level = 0;
    if (s->family == GD32_F303 && s->exti_irq[0]) {
        exti_irqs(s);
    }
    memset(s->fwdgt, 0, sizeof(s->fwdgt));
    memset(s->adc, 0, sizeof(s->adc));
    for (n = 0; n < s->nport; n++) {
        s->port[n].ctl = 0x4444444444444444ull; /* every pin a floating input */
        s->port[n].mode = s->port[n].pud = s->port[n].omode = 0;
        s->port[n].e230 = s->family != GD32_F303 && s->family != GD32_N32G455;
        s->port[n].octl = 0;
        port_changed(s, n);
    }
    s->us_stat = US_TC | US_TBE;
    memset(s->us_ctl, 0, sizeof(s->us_ctl));
    s->us_baud = 0;
    s->us_fcs = 0;
    usart_update(s);
    if (s->family == GD32_H737) {
        gd32h737_reset(s);
    }
    if (s->whole) {
        whole_reset(s);
    }
    if (s->stm32) {
        stm32_reset(s);
    }
    if (s->at32) {
        at32_reset(s);
    }
    if (s->n32) {
        n32_reset(s);
    }
    if (s->t2_timer) {
        s->t2_ch0cv = 0;
        s->t2_ctl0 = s->t2_inten = s->t2_intf = s->t2_psc = 0;
        s->t2_car = 0xffff;
        s->t2_cnt = 0;
        t2_update(s);
    }
}

void gd32_load_app(GD32State *s, const char *file)
{
    g_autofree char *data = NULL;
    gsize len;
    uint8_t *flash = memory_region_get_ram_ptr(&s->flash);

    if (!g_file_get_contents(file, &data, &len, NULL) || len < 8 || len > memory_region_size(&s->flash) - GD32_APP_OFFSET) {
        error_report("gd32: cannot load the firmware %s", file);
        exit(1);
    }
    /*
     * The file is the application only, linked at 0x08003000.  The first 12 KiB of the chip's
     * flash hold Creality's boot loader, which is not in the printer's image; what it does
     * when no update is waiting - take the application's stack pointer and entry and start
     * it - is done by putting those two words where the chip looks for them after reset.
     */
    memcpy(flash + GD32_APP_OFFSET, data, len);
    memcpy(flash, data, 8);
}

uint32_t gd32_load_image(GD32State *s, const char *file, uint32_t raw_at)
{
    g_autofree char *data = NULL;
    gsize len;
    uint8_t *flash = memory_region_get_ram_ptr(&s->flash);
    uint64_t size = memory_region_size(&s->flash);
    uint32_t base = 0, lowest = UINT32_MAX;
    char **lines, **l;

    if (!g_file_get_contents(file, &data, &len, NULL)) {
        error_report("gd32: cannot read the firmware %s", file);
        exit(1);
    }
    if (!g_str_has_suffix(file, ".hex")) {
        if (raw_at < FLASH_BASE || raw_at - FLASH_BASE + len > size) {
            error_report("gd32: the firmware %s does not fit at %08x", file, raw_at);
            exit(1);
        }
        memcpy(flash + raw_at - FLASH_BASE, data, len);
        return raw_at;
    }
    /* records ":LLAAAATT data CC": 00 data, 01 the end, 02 and 04 the upper address bits; 03, 05 (where to start) are not used */
    lines = g_strsplit(data, "\n", -1);
    for (l = lines; *l; l++) {
        g_autofree uint8_t *rec = NULL;
        char *t = g_strstrip(*l);
        size_t n = strlen(t) / 2, i;
        uint8_t sum = 0;
        uint32_t at;

        if (t[0] != ':' || n < 5) {
            continue;
        }
        rec = g_malloc(n);
        for (i = 0; i < n; i++) {
            unsigned v;

            if (sscanf(t + 1 + 2 * i, "%2x", &v) != 1) {
                break;
            }
            rec[i] = v;
            sum += v;
        }
        if (i < n || sum != 0 || rec[0] + 5u != n) {
            error_report("gd32: %s: a bad record: %s", file, t);
            exit(1);
        }
        at = base + (rec[1] << 8 | rec[2]);
        switch (rec[3]) {
        case 0x00:
            if (at < FLASH_BASE || at - FLASH_BASE + rec[0] > size) {
                error_report("gd32: %s: %08x is not in the flash", file, at);
                exit(1);
            }
            memcpy(flash + at - FLASH_BASE, rec + 4, rec[0]);
            lowest = MIN(lowest, at);
            break;
        case 0x02:
            base = (rec[4] << 8 | rec[5]) << 4;
            break;
        case 0x04:
            base = (uint32_t)(rec[4] << 8 | rec[5]) << 16;
            break;
        }
    }
    g_strfreev(lines);
    if (lowest == UINT32_MAX) {
        error_report("gd32: %s has no data", file);
        exit(1);
    }
    return lowest;
}

void gd32_init(GD32State *s, Object *owner, const char *name, GD32Family family, Chardev *usart1)
{
    bool e230 = family == GD32_E230, h737 = family == GD32_H737;
    bool n32 = family == GD32_N32G455 || family == GD32_N32G430;
    g_autofree char *n_mem = g_strdup_printf("%s.mem", name), *n_flash = g_strdup_printf("%s.flash", name);
    g_autofree char *n_alias = g_strdup_printf("%s.flash.alias", name), *n_sram = g_strdup_printf("%s.sram", name);
    g_autofree char *n_periph = g_strdup_printf("%s.periph", name), *n_clk = g_strdup_printf("%s.sysclk", name);
    g_autofree char *n_st = g_strdup_printf("%s.systick", name), *n_dwt = g_strdup_printf("%s.dwt", name);
    g_autofree char *n_gpio = g_strdup_printf("%s.gpio", name);
    DeviceState *armv7m;
    /* a whole chip with more flash than an F303's 512 KiB, or more memory than its 64 KiB (an AT32F403A: at32.c) */
    uint64_t flash_size = s->whole ? MAX(FLASH_SIZE, s->flash_size) : FLASH_SIZE;
    uint64_t sram_size = s->sram_size ?: SRAM_SIZE;

    s->family = family;
    s->hz = h737 ? GD32H737_HZ : e230 ? 72000000 : family == GD32_N32G455 ? N32G455_HZ : family == GD32_N32G430 ? N32G430_HZ : GD32_HZ;
    s->nport = h737 ? GD32_PORTS : family == GD32_N32G430 ? 4 : GD32_NPORT;
    /* the USART's clock: an H737's 150 MHz, an N32's USART1 on half the processor's */
    s->us_clk = h737 ? GD32H737_HZ / 4 : e230 ? 0 : n32 ? s->hz / 2 : 60000000;
    s->sysclk = clock_new(owner, n_clk);
    clock_set_hz(s->sysclk, s->hz);

    memory_region_init(&s->mem, owner, n_mem, UINT64_MAX);
    if (h737) {
        gd32h737_map(s, owner, name);
    } else if (n32) {
        n32_map(s, owner, name);
    } else {
        if (s->whole) {
            /* flash that the firmware can erase and write through the FMC: reads are the memory's, writes come to flash_write() */
            memory_region_init_rom_device(&s->flash, NULL, &flash_ops, s, n_flash, flash_size, &error_fatal);
        } else {
            memory_region_init_rom(&s->flash, NULL, n_flash, flash_size, &error_fatal);
        }
        memory_region_init_alias(&s->flash_alias, owner, n_alias, &s->flash, 0, flash_size);
        memory_region_add_subregion(&s->mem, FLASH_BASE, &s->flash);
        memory_region_add_subregion(&s->mem, 0, &s->flash_alias);
        memory_region_init_ram(&s->sram, NULL, n_sram, sram_size, &error_fatal);
        memory_region_add_subregion(&s->mem, SRAM_BASE, &s->sram);
        memory_region_init_io(&s->io_periph, owner, e230 ? &e230_ops : &periph_ops, s, n_periph, PERIPH_SIZE);
        memory_region_add_subregion(&s->mem, PERIPH_BASE, &s->io_periph);
    }
    if (e230) {
        memory_region_init_io(&s->io_gpio, owner, &e230_gpio_ops, s, n_gpio, 0x400 * GD32_NPORT);
        memory_region_add_subregion(&s->mem, 0x48000000, &s->io_gpio);
        /*
         * The K1 family's bed chip: while it samples its four strain gauges, Creality's
         * firmware (bed0_110_G21) does nothing else - it polls each gauge's data line between
         * SysTick waits of 1 and 2 us, a register read every few instructions.  QEMU's way
         * with such reads (gd32h737.c, tcg_io_in_place) cost the emulator four to eight times
         * the chip's time there, and the printer's time was slowed 10 to 20 times while it
         * probed.  SCRIBBLER_IO_IN_PLACE=0 for QEMU's way.
         */
        tcg_io_in_place = g_strcmp0(scribbler_getenv("IO_IN_PLACE"), "0") != 0;
        /* and its waits on SysTick between them skipped (systick_read()); SCRIBBLER_SYSTICK_SKIP=0: waited out */
        s->st_skip = g_strcmp0(scribbler_getenv("SYSTICK_SKIP"), "0") != 0;
    }

    object_initialize_child(owner, name, &s->armv7m, TYPE_ARMV7M);
    armv7m = DEVICE(&s->armv7m);
    qdev_prop_set_uint32(armv7m, "num-irq", h737 ? GD32H737_NIRQ : s->at32 ? 96 : n32 ? N32_NIRQ : 68);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 4);
    qdev_prop_set_string(armv7m, "cpu-type", h737 ? ARM_CPU_TYPE_NAME("cortex-m7") : ARM_CPU_TYPE_NAME("cortex-m4"));
    qdev_prop_set_bit(armv7m, "enable-bitband", !h737);     /* a Cortex-M7 has no bit-band areas */
    if (h737) {
        /* this chip does not start at address 0, where its fast RAM is, but in its flash (its option bytes say where) */
        qdev_prop_set_uint32(armv7m, "init-svtor", FLASH_BASE);
        qdev_prop_set_uint32(armv7m, "init-nsvtor", FLASH_BASE);
        /* its memory protection unit is gd32h737.c's: registers that are kept, nothing enforced - see there */
        qdev_prop_set_uint32(armv7m, "mpu-ns-regions", 0);
    }
    qdev_connect_clock_in(armv7m, "cpuclk", s->sysclk);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(&s->mem), &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(armv7m), &error_fatal);

    /* our SysTick over QEMU's, and the cycle counter where QEMU has nothing */
    s->st_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, systick_expired, s);
    s->st_irq = qdev_get_gpio_in_named(DEVICE(&s->armv7m.nvic), "systick-trigger", 0);
    memory_region_init_io(&s->io_systick, owner, &systick_ops, s, n_st, 0x10);
    memory_region_add_subregion_overlap(&s->armv7m.container, 0xe000e010, &s->io_systick, 10);
    memory_region_init_io(&s->io_dwt, owner, &dwt_ops, s, n_dwt, 0x1000);
    memory_region_add_subregion_overlap(&s->armv7m.container, 0xe0001000, &s->io_dwt, 10);

    /* the E230's firmware uses USART0, the H737's USART2 (the Creator 5's: USART0), an N32's USART1 */
    s->us_irq = qdev_get_gpio_in(armv7m, e230 ? 27 : h737 ? (s->h7_creator5 ? GD32H737_USART0_IRQ : GD32H737_USART2_IRQ) :
                                 family == GD32_N32G455 ? N32G455_USART1_IRQ : family == GD32_N32G430 ? N32G430_USART1_IRQ :
                                 s->us_irqn ?: USART1_IRQ);
    if (h737) {
        gd32h737_connect(s);
    }
    if (n32) {
        n32_connect(s);
    }
    if (family == GD32_F303) {
        static const int exti_irqn[7] = { 6, 7, 8, 9, 10, 23, 40 };
        int i;

        for (i = 0; i < 7; i++) {
            s->exti_irq[i] = qdev_get_gpio_in(armv7m, exti_irqn[i]);
        }
    }
    if (s->whole) {
        whole_init(s, owner, name, armv7m);
    }
    if (s->stm32) {
        stm32_connect(s, armv7m);
    }
    if (s->at32) {
        at32_connect(s, owner, name, armv7m);
    }
    if (e230) {
        s->t2_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, t2_expired, s);
        s->t2_irq = qdev_get_gpio_in(armv7m, 16);
    } else if (!h737 && !n32 && !s->whole && !s->stm32) {
        /* an F303's TIMER2, for Kalico's clock (its interrupt is 29); APB1's timer clock is the CPU's at 120 MHz */
        s->t2_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, t2_expired, s);
        s->t2_irq = qdev_get_gpio_in(armv7m, 29);
    }
    if (!h737 && !s->whole) {
        /*
         * Kalico sleeps between its timers (Creality's firmware never does): without this a
         * sleeping chip's time falls behind the host's by ~8 % (each wake-up's cost), its lag
         * shows, and the printer is slowed for it (lag_tick()).  See stm32f103().
         */
        icount_idle_catch_up = !scribbler_getenv("IDLE_CATCHUP") || atoi(scribbler_getenv("IDLE_CATCHUP")) != 0;
    }
    qemu_chr_fe_init(&s->chr, usart1, &error_abort);
    s->us_tx_bh = qemu_bh_new(usart_tx_bh, s);
    s->us_rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, usart_rx_timer, s);
    s->hq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, usart_hold_timer, s);
    s->hq_off = g_strcmp0(scribbler_getenv("LINE_HOLD"), "0") == 0;
    s->us_rt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, usart_rt_expired, s);
    qemu_chr_fe_set_handlers(&s->chr, usart_can_receive, usart_receive, NULL, NULL, s, NULL, true);
}
