/*
 * Raspberry Pi RP2040 (two Cortex-M0+, 264 KiB SRAM, external QSPI flash), as far as Klipper's
 * firmware for it uses it - the program of the BTT Eddy USB (SimpleAF's fw/K1/btteddy.uf2,
 * BTT's documented build of mainline Klipper).  Written from the RP2040 datasheet and Klipper's
 * src/rp2040 (main.c, timer.c, watchdog.c, gpio.c, adc.c, i2c.c, usbserial.c, bootrom.c,
 * chipid.c); ~/scribbler-work/src/rp2040-design.md says what was decided and why.
 *
 * ---- the boot ROM: our own (0x00000000, 16 KiB) ----
 * Not Raspberry Pi's mask ROM.  It has the real ROM's header and what Klipper uses of it:
 *   0x00 stack 0x20042000, 0x04 reset, 0x08 NMI, 0x0c HardFault; 0x10 'M' 'u' 1 2 (version B2);
 *   0x14 the function table, 0x16 the data table (empty), 0x18 rom_table_lookup(table, code) -
 *   16-bit pointers, as the real ROM's.  The function table: 'IF' connect_internal_flash,
 *   'EX' flash_exit_xip, 'FC' flash_flush_cache, 'UB' reset_usb_boot.  Nothing else (no
 *   floating point, memory, flash erase/program functions; Klipper calls none).
 *   Each of them, and the reset, writes a service register of the model's (0x4000 below):
 *   the reset asks BOOT - boot2 (the flash's first 256 bytes) is checked as the real ROM does
 *   (CRC-32/MPEG-2 of 252 bytes against the last four), copied to 0x20041f00 and run with LR 0,
 *   so that it vectors into the program at 0x10000100; IF/EX/FC put the SSI and the flash's
 *   chip select in the state the real ones leave; UB (and a boot2 that fails its check) is
 *   BOOTSEL, which is not modelled: the USB port goes away and the processor waits (said once).
 *   The source (assembled once with arm-none-eabi-as, the bytes below):
 *     reset: ldr r3,=0x4000; movs r0,#1; str r0,[r3]; ldr r0,[r3,#4]; cmp r0,#0; beq bootsel
 *            movs r1,#0; mov lr,r1; bx r0
 *     bootsel: movs r0,#0; movs r1,#0; b f_ub
 *     hang: wfi; b hang
 *     fault: ldr r3,=0x4000; mov r0,sp; str r0,[r3,#8]; movs r0,#6; str r0,[r3]; b hang
 *     lookup: ldrh r2,[r0]; cmp r2,#0; beq 1f; cmp r2,r1; beq 2f; adds r0,#4; b lookup
 *        1: movs r0,#0; bx lr      2: ldrh r0,[r0,#2]; bx lr
 *     f_if: movs r2,#2; b svc   f_ex: movs r2,#3; b svc   f_fc: movs r2,#4; b svc
 *     f_ub: ldr r3,=0x4000; str r0,[r3,#8]; str r1,[r3,#12]; movs r2,#5; str r2,[r3]; b hang
 *     svc: ldr r3,=0x4000; str r2,[r3]; bx lr
 *     func_table: 'IF',f_if+1, 'EX',f_ex+1, 'FC',f_fc+1, 'UB',f_ub+1, 0,0   data_table: 0,0
 *
 * ---- the flash (XIP, 0x10000000; aliases 0x11, 0x12, 0x13000000) ----
 * 2 MiB, read as memory whatever the SSI is set to (boot2's GENERIC_03H or W25Q080 settings
 * alike).  The SSI (0x18000000) keeps its registers; while the flash's chip select is forced low
 * through IO_QSPI (SS OUTOVER = low), each byte written to DR0 goes to a SPI NOR flash and its
 * answer comes into the receive FIFO - Klipper reads the flash's unique id so (command 0x4b,
 * four dummy bytes, eight of id).  Commands: 0x4b, 0x9f (JEDEC: Winbond W25Q16, ef 40 15), 0x05
 * and 0x35 (status: 0), 0x03 / 0x0b (read), 0xab, 0x66 / 0x99 (taken); anything else reads 0xff.
 * No erase or program: Klipper does not write its flash.
 *
 * ---- the peripherals (0x40000000, 16 KiB each; +0x1000 XOR, +0x2000 SET, +0x3000 CLEAR) ----
 *   SYSINFO     CHIP_ID 0x20002927 (B2: Klipper then skips its USB errata work-around)
 *   CLOCKS      CTRL/DIV kept; SELECTED = 1 << the glitchless source (clk_ref, clk_sys), else 1
 *   RESETS      RESET kept, RESET_DONE = what is out of reset; a block put into reset is reset
 *   PSM, VREG, SYSCFG, BUSCTRL, TBMAN, ROSC, PADS_QSPI: registers kept
 *   IO_BANK0    each gpio's CTRL (FUNCSEL: 5 SIO, 3 I2C ...); STATUS from the pin
 *   PADS_BANK0  each pad's pull-up/pull-down (to the board's pin model), input enable
 *   IO_QSPI     the flash's chip select (SS's OUTOVER)
 *   XOSC        STABLE once enabled; PLL_SYS / PLL_USB: LOCK once powered
 *   TIMER       the 64-bit count, one tick a watchdog tick (clk_ref / TICK's CYCLES: Klipper's
 *               12 MHz), ALARM0-3 (a match of the low 32 bits) and their interrupts 0-3
 *   WATCHDOG    TICK, LOAD/CTRL: the count goes down two a tick (erratum RP2040-E1); at zero, or
 *               on TRIGGER, the chip is reset (REASON); SCRATCH0-7 kept over that
 *   ADC         one conversion (START_ONCE) of 2 us: inputs 0-3 (gpio26-29) from the board,
 *               4 the chip's temperature sensor (0.706 V at 27 C, -1.721 mV/C)
 *   I2C0, I2C1  DesignWare masters as Klipper drives them: DATA_CMD into the 16-deep transmit
 *               FIFO (CMD, STOP, RESTART), each byte on the bus at the SCL rate from
 *               FS_SCL_HCNT/LCNT, the address phase and its NACK (TX_ABRT, 7B_ADDR_NOACK: the
 *               FIFO flushed until CLR_TX_ABRT), the receive FIFO; the devices on the gpios the
 *               bus is switched to (FUNCSEL 3)
 *   UART, SPI, PWM, RTC: registers kept, nothing on their pins (not in this firmware's use)
 * ---- USBCTRL (0x50100000 DPRAM, 0x50110000 registers): rp2040_usb.c ----
 * ---- SIO (0xd0000000) ----
 *   CPUID 0; GPIO_OUT/OE and their SET/CLR/XOR, GPIO_IN (from the board's pin model),
 *   GPIO_HI_IN (the QSPI pins: CS high, nobody holds BOOTSEL); the divider (signed and unsigned,
 *   at once); spinlocks; FIFO (empty, never full: no second core); interpolators kept.
 * Not made: the second core (Klipper uses one; our ROM never starts it), DMA, PIO.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/arm/armv7m.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "system/runstate.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "rp2040.h"

#define ROM_SIZE        (16 * KiB)
#define SVC_BASE        0x00004000
#define FLASH_BASE_RP   0x10000000
#define FLASH_SIZE_RP   (2 * MiB)
#define XIP_CTRL_BASE   0x14000000
#define XIP_SRAM_BASE   0x15000000
#define SSI_BASE        0x18000000
#define SRAM_BASE_RP    0x20000000
#define SRAM_SIZE_RP    (264 * KiB)
#define APB_BASE        0x40000000
#define APB_SIZE        0x70000
#define AHB_BASE        0x50000000
#define DPRAM_BASE      0x50100000
#define USBREG_BASE     0x50110000
#define SIO_BASE        0xd0000000
#define BOOT2_RAM       0x20041f00

enum {                                  /* the APB blocks, by address / 16 KiB */
    B_SYSINFO, B_SYSCFG, B_CLOCKS, B_RESETS, B_PSM, B_IO_BANK0, B_IO_QSPI, B_PADS_BANK0,
    B_PADS_QSPI, B_XOSC, B_PLL_SYS, B_PLL_USB, B_BUSCTRL, B_UART0, B_UART1, B_SPI0, B_SPI1,
    B_I2C0, B_I2C1, B_ADC, B_PWM, B_TIMER, B_WATCHDOG, B_RTC, B_ROSC, B_VREG, B_27, B_TBMAN,
    NBLOCK
};

enum {                                  /* RESETS' bits */
    RS_ADC = 0, RS_I2C0 = 3, RS_I2C1 = 4, RS_IO_BANK0 = 5, RS_PADS_BANK0 = 8, RS_TIMER = 21,
    RS_USBCTRL = 24, RS_ALL = 0x01ffffff,
};

enum { IRQ_TIMER0 = 0, IRQ_USBCTRL = 5, IRQ_I2C0 = 23, IRQ_I2C1 = 24, IRQ_ADC = 22 };

static const uint8_t rom_code[] = {
    0x00, 0x20, 0x04, 0x20, 0x1d, 0x00, 0x00, 0x00, 0x35, 0x00, 0x00, 0x00,
    0x39, 0x00, 0x00, 0x00, 0x4d, 0x75, 0x01, 0x02, 0x7c, 0x00, 0x90, 0x00,
    0x45, 0x00, 0x00, 0x00, 0x16, 0x4b, 0x01, 0x20, 0x18, 0x60, 0x58, 0x68,
    0x00, 0x28, 0x02, 0xd0, 0x00, 0x21, 0x8e, 0x46, 0x00, 0x47, 0x00, 0x20,
    0x00, 0x21, 0x18, 0xe0, 0x30, 0xbf, 0xfd, 0xe7, 0x0f, 0x4b, 0x68, 0x46,
    0x98, 0x60, 0x06, 0x20, 0x18, 0x60, 0xf7, 0xe7, 0x02, 0x88, 0x00, 0x2a,
    0x03, 0xd0, 0x8a, 0x42, 0x03, 0xd0, 0x04, 0x30, 0xf8, 0xe7, 0x00, 0x20,
    0x70, 0x47, 0x40, 0x88, 0x70, 0x47, 0x02, 0x22, 0x09, 0xe0, 0x03, 0x22,
    0x07, 0xe0, 0x04, 0x22, 0x05, 0xe0, 0x04, 0x4b, 0x98, 0x60, 0xd9, 0x60,
    0x05, 0x22, 0x1a, 0x60, 0xe0, 0xe7, 0x01, 0x4b, 0x1a, 0x60, 0x70, 0x47,
    0x00, 0x40, 0x00, 0x00, 0x49, 0x46, 0x5b, 0x00, 0x45, 0x58, 0x5f, 0x00,
    0x46, 0x43, 0x63, 0x00, 0x55, 0x42, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00,
};

typedef struct Rp2040I2c {
    Rp2040 *r;
    int n;
    uint32_t con, tar, enable, hcnt, lcnt, ss_hcnt, ss_lcnt, rx_tl, tx_tl, intr_mask, sda_hold, spklen;
    uint32_t raw, abrt_source;
    uint16_t tx[16];
    int tx_len;
    uint8_t rx[16];
    int rx_len, rx_at;
    bool active;                        /* a transfer is on the bus (START sent, no STOP yet) */
    bool reading;                       /* ... in this direction */
    Rp2040I2cDev *dev;                  /* ... with this device (NULL: nobody answered) */
    int64_t next_ns;                    /* when the transmit FIFO's head entry is done on the bus */
    qemu_irq irq;
} Rp2040I2c;

struct Rp2040 {
    GD32State *s;
    int index;
    uint8_t tag;
    MemoryRegion rom, svc, flash, flash_alias[3], xip_ctrl, xip_sram, ssi, sram, apb, ahb, dpram, usbreg, sio;
    uint8_t *flash_mem;
    uint32_t kept[NBLOCK][0x1000 / 4];  /* blocks whose registers are only kept */
    /* the service register of our ROM */
    uint32_t svc_result, svc_arg[2];
    bool bootsel, said_fault;
    /* CLOCKS */
    uint32_t clk_ctrl[10], clk_div[10];
    /* RESETS, PSM */
    uint32_t resets, wdsel_resets, psm_wdsel;
    /* IO_BANK0, PADS_BANK0, IO_QSPI */
    uint32_t io_ctrl[RP2040_NGPIO], pads[RP2040_NGPIO + 3], io_irq[0x40];
    uint32_t qspi_ctrl[6];
    /* XOSC, PLLs */
    uint32_t xosc_ctrl, xosc_startup, pll_cs[2], pll_pwr[2], pll_fbdiv[2], pll_prim[2];
    /* SIO */
    uint32_t gpio_out, gpio_oe, hi_out, hi_oe;
    uint32_t div_udividend, div_udivisor, div_sdividend, div_sdivisor, quotient, remainder;
    uint32_t spinlocks;
    uint32_t interp[0x80 / 4];
    /* SSI and the flash behind it */
    uint32_t ssi_reg[0x100 / 4];
    uint8_t ssi_rx[64];
    int ssi_rx_len, ssi_rx_at;
    bool cs_low;
    int nor_n;                          /* bytes of this command so far */
    uint8_t nor_cmd;
    uint32_t nor_addr;
    uint8_t uid[8];
    uint32_t xip_ctrl_reg[8];
    /* TIMER */
    uint64_t tm_count;                  /* the count at tm_t0 */
    int64_t tm_t0;
    double tm_hz;                       /* ticks a second now (0: stopped) */
    uint32_t tm_lw_latch, tm_hr_latch, tm_alarm[4], tm_armed, tm_intr, tm_inte, tm_intf, tm_pause;
    QEMUTimer *tm_timer[4];
    int64_t tm_due[4];                  /* when each armed alarm's match comes, in the machine's time */
    struct Rp2040Alarm { Rp2040 *r; int i; } tm_who[4];
    qemu_irq tm_irq[4];
    /* WATCHDOG */
    uint32_t wd_ctrl, wd_reason, wd_scratch[8], wd_tick;
    uint32_t wd_count;                  /* at wd_t0 */
    int64_t wd_t0;
    QEMUTimer *wd_timer;
    /* ADC */
    uint32_t adc_cs, adc_result, adc_div, adc_fcs, adc_inte;
    int64_t adc_done_at;                /* the conversion started ends then (0: none running) */
    int adc_chan;
    qemu_irq adc_irq;
    /* I2C */
    Rp2040I2c i2c[2];
    Rp2040I2cDev *devs[4];
    int ndev;
    /* the LDC1612 of a BTT Eddy */
    Ldc1612 *ldc;
    Rp2040I2cDev ldc_dev;
    double (*gap_mm)(void *opaque), (*coil_temp)(void *opaque), (*chip_temp)(void *opaque);
    void *ldc_opaque, *temp_opaque;
    /* USB */
    Rp2040Usb *usb;
};

static int64_t now_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* a write through an alias: the bits `mask` take `val` (a CLEAR alias: val 0, mask = the bits) */
static uint32_t merged(uint32_t cur, uint32_t val, uint32_t mask)
{
    return (cur & ~mask) | (val & mask);
}

/* ---------------------------------------------------------------------------------------------
 * pins: gpio n is port[n / 16] bit n % 16 of the GD32State, in the E230's layout
 * (mode 1 = output; pud 1 up, 2 down; octl the level driven)
 */

static int funcsel(Rp2040 *r, int g)
{
    return r->io_ctrl[g] & 0x1f;
}

static void pins_update(Rp2040 *r)
{
    GD32State *s = r->s;
    int g;

    for (g = 0; g < RP2040_NGPIO; g++) {
        GD32Port *p = &s->port[g / 16];
        int n = g % 16;
        uint32_t ctrl = r->io_ctrl[g];
        unsigned oeover = ctrl >> 12 & 3, outover = ctrl >> 8 & 3;
        bool oe = funcsel(r, g) == 5 && (r->gpio_oe >> g & 1), out = r->gpio_out >> g & 1;
        unsigned pud = r->pads[g + 1] & 8 ? (r->pads[g + 1] & 4 ? 0 : 1) : r->pads[g + 1] & 4 ? 2 : 0;

        oe = oeover == 2 ? false : oeover == 3 ? true : oeover == 1 ? !oe : oe;
        out = outover == 2 ? false : outover == 3 ? true : outover == 1 ? !out : out;
        p->mode = (p->mode & ~(3u << 2 * n)) | (oe ? 1u : 0u) << 2 * n;
        p->pud = (p->pud & ~(3u << 2 * n)) | pud << 2 * n;
        p->octl = (p->octl & ~(1u << n)) | (out ? 1u : 0u) << n;
    }
    for (g = 0; g < 2; g++) {
        GD32Port *p = &s->port[g];
        uint16_t drive = 0, level = 0, diff;
        int n;

        for (n = 0; n < 16; n++) {
            if ((p->mode >> 2 * n & 3) == 1) {
                drive |= 1 << n;
                level |= (p->octl >> n & 1) << n;
            }
        }
        diff = (drive ^ p->out_drive) | ((level ^ p->out_level) & drive);
        p->out_drive = drive;
        p->out_level = level;
        for (n = 0; diff && s->pin_out; n++, diff >>= 1) {
            if (diff & 1) {
                s->pin_out(s->board, g * 16 + n, drive >> n & 1 ? level >> n & 1 : -1);
            }
        }
    }
}

/* the level on each gpio: the chip's own drive, else the board's, else a resistor, else low */
static uint32_t pins_in(Rp2040 *r)
{
    uint32_t v = 0;
    int g;

    for (g = 0; g < RP2040_NGPIO; g++) {
        GD32Port *p = &r->s->port[g / 16];
        int n = g % 16;
        bool level;

        if ((p->mode >> 2 * n & 3) == 1) {
            level = p->octl >> n & 1;
        } else if (p->ext_drive >> n & 1) {
            level = p->ext_level >> n & 1;
        } else if (p->pulled >> n & 1) {
            level = p->idle >> n & 1;
        } else {
            level = (p->pud >> 2 * n & 3) == 1;
        }
        v |= (uint32_t)level << g;
    }
    return v;
}

/* ---------------------------------------------------------------------------------------------
 * clocks and time
 */

/* clk_ref's frequency: the crystal (12 MHz) or the ring oscillator (~6.5 MHz) */
static double ref_hz(Rp2040 *r)
{
    unsigned src = r->clk_ctrl[4] & 3;
    double div = (r->clk_div[4] >> 8 & 3) ?: 4;

    return (src == 2 ? 12e6 : 6.5e6) / div;
}

static double tick_hz(Rp2040 *r)
{
    unsigned cycles = r->wd_tick & 0x1ff;

    return (r->wd_tick & (1 << 9)) && cycles ? ref_hz(r) / cycles : 0;
}

static uint64_t timer_count(Rp2040 *r)
{
    int64_t dt = now_ns() - r->tm_t0;

    if (r->tm_hz <= 0 || dt <= 0 || r->tm_pause) {
        return r->tm_count;
    }
    return r->tm_count + (uint64_t)((double)dt * r->tm_hz / 1e9);
}

static void timer_alarms(Rp2040 *r);

/* the tick's rate may have changed (TICK, clk_ref): the count goes on from where it is */
static void timer_rebase(Rp2040 *r)
{
    r->tm_count = timer_count(r);
    r->tm_t0 = now_ns();
    r->tm_hz = tick_hz(r);
    timer_alarms(r);
}

static void timer_irqs(Rp2040 *r)
{
    uint32_t ints = (r->tm_intr | r->tm_intf) & r->tm_inte;
    int i;

    for (i = 0; i < 4; i++) {
        qemu_set_irq(r->tm_irq[i], ints >> i & 1);
    }
}

static void alarm_fire(Rp2040 *r, int i)
{
    r->tm_armed &= ~(1u << i);
    r->tm_intr |= 1u << i;
    timer_del(r->tm_timer[i]);
    timer_irqs(r);
}

/* alarm i's moment: when the low 32 bits next equal it */
static void timer_alarm(Rp2040 *r, int i)
{
    uint64_t now = timer_count(r);
    uint32_t ahead = r->tm_alarm[i] - (uint32_t)now;

    if (!(r->tm_armed >> i & 1)) {
        timer_del(r->tm_timer[i]);
        return;
    }
    if (ahead == 0) {
        alarm_fire(r, i);
        return;
    }
    if (r->tm_hz <= 0 || r->tm_pause) {
        timer_del(r->tm_timer[i]);
        return;
    }
    /* the moment the count reaches now + ahead: (count - tm_count) / hz after tm_t0, rounded up */
    r->tm_due[i] = r->tm_t0 + (int64_t)ceil((double)(now + ahead - r->tm_count) * 1e9 / r->tm_hz);
    timer_mod(r->tm_timer[i], r->tm_due[i]);
}

static void timer_alarms(Rp2040 *r)
{
    int i;

    for (i = 0; i < 4; i++) {
        timer_alarm(r, i);
    }
}

/* the match's moment has come (the machine's time may be a little past it: the match is still this one) */
static void alarm_expired(void *opaque)
{
    struct Rp2040Alarm *a = opaque;
    Rp2040 *r = a->r;

    if (!(r->tm_armed >> a->i & 1)) {
        return;
    }
    if (now_ns() >= r->tm_due[a->i]) {
        alarm_fire(r, a->i);
    } else {
        timer_alarm(r, a->i);
    }
}

static void timer_reset(Rp2040 *r)
{
    int i;

    r->tm_count = 0;
    r->tm_t0 = now_ns();
    r->tm_hz = tick_hz(r);
    r->tm_lw_latch = r->tm_hr_latch = 0;
    memset(r->tm_alarm, 0, sizeof(r->tm_alarm));
    r->tm_armed = r->tm_intr = r->tm_inte = r->tm_intf = r->tm_pause = 0;
    for (i = 0; i < 4; i++) {
        timer_del(r->tm_timer[i]);
    }
    timer_irqs(r);
}

static uint32_t timer_read(Rp2040 *r, unsigned reg)
{
    uint64_t c = timer_count(r);

    switch (reg) {
    case 0x08: return r->tm_hr_latch;                       /* TIMEHR (latched by TIMELR) */
    case 0x0c: r->tm_hr_latch = c >> 32; return c;          /* TIMELR */
    case 0x10 ... 0x1c: return r->tm_alarm[(reg - 0x10) / 4];
    case 0x20: return r->tm_armed;
    case 0x24: return c >> 32;                              /* TIMERAWH */
    case 0x28: return c;                                    /* TIMERAWL */
    case 0x2c: return 7;                                    /* DBGPAUSE */
    case 0x30: return r->tm_pause;
    case 0x34: return r->tm_intr;
    case 0x38: return r->tm_inte;
    case 0x3c: return r->tm_intf;
    case 0x40: return (r->tm_intr | r->tm_intf) & r->tm_inte;
    }
    return 0;
}

static void timer_write(Rp2040 *r, unsigned reg, uint32_t val, uint32_t mask)
{
    switch (reg) {
    case 0x00:                                              /* TIMEHW: with TIMELW written before, the count */
        r->tm_count = (uint64_t)merged(0, val, mask) << 32 | r->tm_lw_latch;
        r->tm_t0 = now_ns();
        timer_alarms(r);
        break;
    case 0x04:
        r->tm_lw_latch = merged(r->tm_lw_latch, val, mask);
        break;
    case 0x10 ... 0x1c:
        {
            int i = (reg - 0x10) / 4;

            r->tm_alarm[i] = merged(r->tm_alarm[i], val, mask);
            r->tm_armed |= 1u << i;
            timer_alarm(r, i);
        }
        break;
    case 0x20:                                              /* ARMED: a 1 disarms */
        r->tm_armed &= ~(val & mask);
        timer_alarms(r);
        break;
    case 0x30:
        r->tm_count = timer_count(r);
        r->tm_t0 = now_ns();
        r->tm_pause = merged(r->tm_pause, val, mask) & 1;
        timer_alarms(r);
        break;
    case 0x34:                                              /* INTR: write 1 to clear */
        r->tm_intr &= ~(val & mask);
        break;
    case 0x38:
        r->tm_inte = merged(r->tm_inte, val, mask) & 15;
        break;
    case 0x3c:
        r->tm_intf = merged(r->tm_intf, val, mask) & 15;
        break;
    }
    timer_irqs(r);
}

/* ---- the watchdog ---- */

static uint32_t wd_now(Rp2040 *r)
{
    double hz = tick_hz(r) * 2;                 /* two a tick: erratum RP2040-E1 */
    int64_t dt = now_ns() - r->wd_t0;
    double gone;

    if (!(r->wd_ctrl & (1u << 30)) || hz <= 0 || dt <= 0) {
        return r->wd_count;
    }
    gone = (double)dt * hz / 1e9;
    return gone >= r->wd_count ? 0 : r->wd_count - (uint32_t)gone;
}

static void wd_arm(Rp2040 *r)
{
    double hz = tick_hz(r) * 2;

    r->wd_t0 = now_ns();
    if (!(r->wd_ctrl & (1u << 30)) || hz <= 0) {
        timer_del(r->wd_timer);
        return;
    }
    timer_mod(r->wd_timer, r->wd_t0 + (int64_t)ceil(r->wd_count * 1e9 / hz));
}

static void wd_fire(Rp2040 *r, bool forced)
{
    r->wd_reason = forced ? 2 : 1;
    qemu_log_mask(LOG_GUEST_ERROR, "rp2040: the watchdog %s: the chip is reset\n", forced ? "was triggered" : "ran out");
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void wd_expired(void *opaque)
{
    Rp2040 *r = opaque;

    if ((r->wd_ctrl & (1u << 30)) && wd_now(r) == 0) {
        wd_fire(r, false);
    }
}

/* ---------------------------------------------------------------------------------------------
 * the flash behind the SSI, while its chip select is low
 */

static uint8_t nor_byte(Rp2040 *r, uint8_t out)
{
    int n = r->nor_n++;

    if (n == 0) {
        r->nor_cmd = out;
        r->nor_addr = 0;
        return 0xff;
    }
    switch (r->nor_cmd) {
    case 0x4b:                                  /* unique id: four dummy bytes, then eight */
        return n >= 5 && n < 13 ? r->uid[n - 5] : 0xff;
    case 0x9f:
        return n == 1 ? 0xef : n == 2 ? 0x40 : n == 3 ? 0x15 : 0xff;
    case 0x05: case 0x35:
        return 0x00;
    case 0x03: case 0x0b:
        if (n <= 3) {
            r->nor_addr = r->nor_addr << 8 | out;
            return 0xff;
        }
        if (r->nor_cmd == 0x0b && n == 4) {
            return 0xff;                        /* the dummy byte */
        }
        return r->flash_mem[r->nor_addr++ % FLASH_SIZE_RP];
    case 0xab:
        return n >= 4 ? 0x14 : 0xff;            /* the old electronic signature */
    }
    return 0xff;
}

static void cs_update(Rp2040 *r)
{
    bool low = (r->qspi_ctrl[1] >> 8 & 3) == 2;

    if (low != r->cs_low) {
        r->cs_low = low;
        r->nor_n = 0;                           /* every command begins with the chip select going low */
    }
}

static uint64_t ssi_read(void *opaque, hwaddr addr, unsigned size)
{
    Rp2040 *r = opaque;

    switch (addr) {
    case 0x20: return 0;                                    /* TXFLR: sent at once */
    case 0x24: return r->ssi_rx_len;                        /* RXFLR */
    case 0x28:                                              /* SR: TFNF, TFE, RFNE */
        return 2 | 4 | (r->ssi_rx_len ? 8 : 0);
    case 0x58: return 0x3430322a;                           /* IDR ("SSI" as the ROM reads it; any value) */
    case 0x5c: return 0x3430312a;                           /* SSI_VERSION_ID 1.01a */
    case 0x60 ... 0x9c:                                     /* DR0..DR35: the receive FIFO */
        if (r->ssi_rx_len) {
            uint8_t b = r->ssi_rx[r->ssi_rx_at];

            r->ssi_rx_at = (r->ssi_rx_at + 1) % sizeof(r->ssi_rx);
            r->ssi_rx_len--;
            return b;
        }
        return 0;
    }
    return addr < 0x100 ? r->ssi_reg[addr / 4] : 0;
}

static void ssi_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040 *r = opaque;

    if (addr >= 0x60 && addr < 0xa0) {
        uint8_t in = 0xff;

        if (!r->ssi_reg[0x08 / 4]) {
            return;                                         /* SSIENR 0: nothing goes */
        }
        if (r->cs_low) {
            in = nor_byte(r, val);
        }
        if (r->ssi_rx_len < (int)sizeof(r->ssi_rx)) {
            r->ssi_rx[(r->ssi_rx_at + r->ssi_rx_len++) % sizeof(r->ssi_rx)] = in;
        }
        return;
    }
    if (addr == 0x08 && !(val & 1)) {
        r->ssi_rx_len = r->ssi_rx_at = 0;                   /* disabled: the FIFOs are emptied */
    }
    if (addr < 0x100) {
        r->ssi_reg[addr / 4] = val;
    }
}

static const MemoryRegionOps ssi_ops = {
    .read = ssi_read,
    .write = ssi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t xip_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    Rp2040 *r = opaque;

    if (addr == 0x08) {
        return 3;                                           /* STAT: FLUSH_READY, FIFO_EMPTY */
    }
    return addr < 0x20 ? r->xip_ctrl_reg[addr / 4] : 0;
}

static void xip_ctrl_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040 *r = opaque;

    if (addr < 0x20 && addr != 0x04) {
        r->xip_ctrl_reg[addr / 4] = val;
    }
}

static const MemoryRegionOps xip_ctrl_ops = {
    .read = xip_ctrl_read,
    .write = xip_ctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---------------------------------------------------------------------------------------------
 * the ROM's service register
 */

/* the CRC the ROM checks boot2 with: CRC-32/MPEG-2 (0x04c11db7, not reflected, from all ones, no final XOR) */
static uint32_t crc32_mpeg2(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffff;
    size_t i;
    int k;

    for (i = 0; i < n; i++) {
        c ^= (uint32_t)p[i] << 24;
        for (k = 0; k < 8; k++) {
            c = c & 0x80000000 ? c << 1 ^ 0x04c11db7 : c << 1;
        }
    }
    return c;
}

static void bootsel(Rp2040 *r)
{
    if (!r->bootsel) {
        warn_report("rp2040: chip %d goes into its USB boot mode (BOOTSEL), which is not modelled: it waits", r->index);
    }
    r->bootsel = true;
    rp2040_usb_off(r->usb);
}

static uint64_t svc_read(void *opaque, hwaddr addr, unsigned size)
{
    Rp2040 *r = opaque;

    return addr == 4 ? r->svc_result : addr == 8 ? r->svc_arg[0] : addr == 12 ? r->svc_arg[1] : 0;
}

static void svc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040 *r = opaque;

    if (addr == 8 || addr == 12) {
        r->svc_arg[addr / 4 - 2] = val;
        return;
    }
    if (addr != 0) {
        return;
    }
    switch (val) {
    case 1:                                     /* BOOT: boot2 checked and copied */
        {
            uint32_t want = ldl_le_p(r->flash_mem + 252);

            r->svc_result = 0;
            if (crc32_mpeg2(r->flash_mem, 252) != want) {
                warn_report("rp2040: chip %d has no valid boot2 at the start of its flash (CRC)", r->index);
                break;
            }
            memcpy((uint8_t *)memory_region_get_ram_ptr(&r->sram) + (BOOT2_RAM - SRAM_BASE_RP), r->flash_mem, 256);
            r->svc_result = BOOT2_RAM | 1;
        }
        break;
    case 2:                                     /* connect_internal_flash: the QSPI pins to the SSI, chip select its own */
        r->qspi_ctrl[1] &= ~(3u << 8);
        cs_update(r);
        break;
    case 3:                                     /* flash_exit_xip: the SSI in plain SPI, 8-bit frames, transmit and receive */
        r->ssi_reg[0x08 / 4] = 0;
        r->ssi_reg[0x14 / 4] = 6;
        r->ssi_reg[0x00 / 4] = 7 << 16;
        r->ssi_reg[0x10 / 4] = 1;
        r->ssi_reg[0x08 / 4] = 1;
        r->ssi_rx_len = r->ssi_rx_at = 0;
        r->qspi_ctrl[1] &= ~(3u << 8);
        cs_update(r);
        break;
    case 4:                                     /* flash_flush_cache: nothing is cached here; the chip select its own again */
        r->qspi_ctrl[1] &= ~(3u << 8);
        cs_update(r);
        break;
    case 5:                                     /* reset_usb_boot */
        bootsel(r);
        break;
    case 6:                                     /* a HardFault before the program had its own handler */
        if (!r->said_fault) {
            uint32_t sp = r->svc_arg[0] - SRAM_BASE_RP;
            const uint8_t *frame = (const uint8_t *)memory_region_get_ram_ptr(&r->sram) + MIN(sp, SRAM_SIZE_RP - 32);

            r->said_fault = true;
            warn_report("rp2040: chip %d stopped in a HardFault at pc %08x (lr %08x)", r->index,
                        ldl_le_p(frame + 24), ldl_le_p(frame + 20));
        }
        break;
    }
}

static const MemoryRegionOps svc_ops = {
    .read = svc_read,
    .write = svc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------------------------------------
 * ADC
 */

static double chip_temp(Rp2040 *r)
{
    return r->chip_temp ? r->chip_temp(r->temp_opaque) : 25.0;
}

static void adc_finish(Rp2040 *r)
{
    unsigned v;

    if (!r->adc_done_at || now_ns() < r->adc_done_at) {
        return;
    }
    r->adc_done_at = 0;
    if (r->adc_chan == 4) {
        double volts = (r->adc_cs & 2) ? 0.706 - 0.001721 * (chip_temp(r) - 27) : 0;

        v = (unsigned)lround(volts / 3.3 * 4096);
    } else {
        v = r->s->adc_read ? r->s->adc_read(r->s->board, r->adc_chan) : 0;
    }
    r->adc_result = MIN(v, 4095u);
    r->adc_cs |= 1 << 8;                        /* READY */
}

static uint32_t adc_read(Rp2040 *r, unsigned reg)
{
    adc_finish(r);
    switch (reg) {
    case 0x00: return r->adc_cs;
    case 0x04: return r->adc_result;
    case 0x08: return r->adc_fcs | 1 << 8;      /* FCS: the FIFO empty */
    case 0x10: return r->adc_div;
    case 0x18: return r->adc_inte;
    }
    return 0;
}

static void adc_write(Rp2040 *r, unsigned reg, uint32_t val, uint32_t mask)
{
    adc_finish(r);
    switch (reg) {
    case 0x00:
        {
            uint32_t v = merged(r->adc_cs, val, mask);

            r->adc_cs = (v & 0x001f730f & ~4u) | (r->adc_cs & (1 << 8));
            if (!(v & 1)) {
                r->adc_cs &= ~(1u << 8);
            }
            if ((v & 1) && (v & 4)) {           /* START_ONCE: 96 cycles of the 48 MHz clk_adc */
                r->adc_cs &= ~(1u << 8);
                r->adc_chan = v >> 12 & 7;
                r->adc_done_at = now_ns() + 2000;
            }
        }
        break;
    case 0x08: r->adc_fcs = merged(r->adc_fcs, val, mask) & 0x0f00000f; break;
    case 0x10: r->adc_div = merged(r->adc_div, val, mask); break;
    case 0x18: r->adc_inte = merged(r->adc_inte, val, mask) & 1; break;
    }
}

static void adc_reset(Rp2040 *r)
{
    r->adc_cs = r->adc_result = r->adc_div = r->adc_fcs = r->adc_inte = 0;
    r->adc_done_at = 0;
}

/* ---------------------------------------------------------------------------------------------
 * I2C (DW_apb_i2c, master)
 */

#define I2C_ABRT_7B_ADDR_NOACK  (1 << 0)
#define I2C_ABRT_TXDATA_NOACK   (1 << 3)
#define I2C_RAW_TX_ABRT         (1 << 6)
#define I2C_RAW_STOP_DET        (1 << 9)
#define I2C_RAW_START_DET       (1 << 10)

static int64_t i2c_byte_ns(Rp2040I2c *c)
{
    bool fast = (c->con >> 1 & 3) >= 2;
    uint32_t period = fast ? c->hcnt + c->lcnt : c->ss_hcnt + c->ss_lcnt;

    if (period < 16) {
        period = 500;                           /* not set up: 400 kHz from 200 MHz */
    }
    return (int64_t)period * 9 * 1000000000ll / RP2040_HZ;
}

/* the device the bus reaches at this address: wired to a pair of gpios switched to this controller */
static Rp2040I2cDev *i2c_find(Rp2040I2c *c, uint8_t address)
{
    Rp2040 *r = c->r;
    int i;

    for (i = 0; i < r->ndev; i++) {
        Rp2040I2cDev *d = r->devs[i];

        if (d->address == address && funcsel(r, d->sda) == 3 && funcsel(r, d->scl) == 3 &&
            (d->sda / 2) % 2 == c->n && (d->scl / 2) % 2 == c->n) {
            return d;
        }
    }
    return NULL;
}

static void i2c_stop(Rp2040I2c *c)
{
    if (c->active) {
        if (c->dev && c->dev->stop) {
            c->dev->stop(c->dev->opaque);
        }
        c->active = false;
        c->dev = NULL;
        c->raw |= I2C_RAW_STOP_DET;
    }
}

static void i2c_abort(Rp2040I2c *c, uint32_t source)
{
    c->abrt_source |= source;
    c->raw |= I2C_RAW_TX_ABRT;
    c->tx_len = 0;
    i2c_stop(c);
}

/* the transmit FIFO's entries whose time on the bus has come by now */
static void i2c_run(Rp2040I2c *c)
{
    int64_t now = now_ns();

    while (c->tx_len && now >= c->next_ns) {
        uint16_t e = c->tx[0];
        bool read = e & 0x100, stop = e & 0x200, restart = e & 0x400;

        memmove(c->tx, c->tx + 1, --c->tx_len * sizeof(c->tx[0]));
        if (!c->active || restart || read != c->reading) {
            /* (RE)START and the address: the address phase took a byte's time before this entry's */
            c->dev = i2c_find(c, c->tar & 0x7f);
            c->active = true;
            c->reading = read;
            c->raw |= I2C_RAW_START_DET;
            if (!c->dev || !c->dev->start(c->dev->opaque, read)) {
                c->dev = NULL;
                i2c_abort(c, I2C_ABRT_7B_ADDR_NOACK);
                return;
            }
        }
        if (read) {
            uint8_t b = c->dev->read(c->dev->opaque);

            if (c->rx_len < 16) {
                c->rx[(c->rx_at + c->rx_len++) % 16] = b;
            } else {
                c->raw |= 1 << 1;                       /* RX_OVER */
            }
        } else if (!c->dev->write(c->dev->opaque, e & 0xff)) {
            i2c_abort(c, I2C_ABRT_TXDATA_NOACK);
            return;
        }
        if (stop) {
            i2c_stop(c);
        }
        if (c->tx_len) {
            c->next_ns += i2c_byte_ns(c);
        }
    }
}

static uint32_t i2c_raw(Rp2040I2c *c)
{
    uint32_t raw = c->raw;

    if (c->rx_len > (int)c->rx_tl) {
        raw |= 1 << 2;                                  /* RX_FULL */
    }
    if (c->tx_len <= (int)c->tx_tl) {
        raw |= 1 << 4;                                  /* TX_EMPTY */
    }
    if (c->active || c->tx_len) {
        raw |= 1 << 8;                                  /* ACTIVITY */
    }
    return raw;
}

static void i2c_irq(Rp2040I2c *c)
{
    qemu_set_irq(c->irq, (i2c_raw(c) & c->intr_mask) != 0);
}

static void i2c_reset(Rp2040I2c *c)
{
    c->con = 0x65;
    c->tar = 0x55;
    c->enable = 0;
    c->hcnt = 0x6;
    c->lcnt = 0xd;
    c->ss_hcnt = 0x28;
    c->ss_lcnt = 0x2f;
    c->rx_tl = c->tx_tl = 0;
    c->intr_mask = 0x8ff;
    c->sda_hold = 1;
    c->spklen = 7;
    c->raw = c->abrt_source = 0;
    c->tx_len = c->rx_len = c->rx_at = 0;
    c->active = false;
    c->dev = NULL;
    i2c_irq(c);
}

static uint32_t i2c_read(Rp2040I2c *c, unsigned reg)
{
    uint32_t v = 0;

    i2c_run(c);
    switch (reg) {
    case 0x00: v = c->con; break;
    case 0x04: v = c->tar; break;
    case 0x10:                                          /* DATA_CMD: the receive FIFO */
        if (c->rx_len) {
            v = c->rx[c->rx_at];
            c->rx_at = (c->rx_at + 1) % 16;
            c->rx_len--;
        } else {
            c->raw |= 1 << 0;                           /* RX_UNDER */
        }
        break;
    case 0x14: v = c->ss_hcnt; break;
    case 0x18: v = c->ss_lcnt; break;
    case 0x1c: v = c->hcnt; break;
    case 0x20: v = c->lcnt; break;
    case 0x2c: v = i2c_raw(c) & c->intr_mask; break;
    case 0x30: v = c->intr_mask; break;
    case 0x34: v = i2c_raw(c); break;
    case 0x38: v = c->rx_tl; break;
    case 0x3c: v = c->tx_tl; break;
    case 0x40:                                          /* CLR_INTR */
        c->raw = 0;
        c->abrt_source = 0;
        break;
    case 0x44: c->raw &= ~(1u << 0); break;
    case 0x48: c->raw &= ~(1u << 1); break;
    case 0x4c: c->raw &= ~(1u << 3); break;
    case 0x50: c->raw &= ~(1u << 5); break;
    case 0x54:                                          /* CLR_TX_ABRT: the FIFO takes entries again */
        c->raw &= ~I2C_RAW_TX_ABRT;
        c->abrt_source = 0;
        break;
    case 0x58: c->raw &= ~(1u << 7); break;
    case 0x5c: break;
    case 0x60: c->raw &= ~I2C_RAW_STOP_DET; break;
    case 0x64: c->raw &= ~I2C_RAW_START_DET; break;
    case 0x68: c->raw &= ~(1u << 11); break;
    case 0x6c: v = c->enable; break;
    case 0x70:                                          /* STATUS */
        v = (c->active || c->tx_len ? 1 : 0) | (c->tx_len < 16 ? 2 : 0) | (c->tx_len == 0 ? 4 : 0) |
            (c->rx_len ? 8 : 0) | (c->rx_len == 16 ? 16 : 0) | (c->active || c->tx_len ? 32 : 0);
        break;
    case 0x74: v = c->tx_len; break;
    case 0x78: v = c->rx_len; break;
    case 0x7c: v = c->sda_hold; break;
    case 0x80: v = c->abrt_source; break;
    case 0x9c: v = c->enable & 1; break;                /* ENABLE_STATUS */
    case 0xa0: v = c->spklen; break;
    case 0xf4: v = 0x00000f0f | 1 << 3 | 15 << 8 | 15 << 16; break;   /* COMP_PARAM_1: 16-deep FIFOs */
    case 0xf8: v = 0x3230312a; break;                   /* COMP_VERSION */
    case 0xfc: v = 0x44570140; break;                   /* COMP_TYPE */
    }
    i2c_irq(c);
    return v;
}

static void i2c_write(Rp2040I2c *c, unsigned reg, uint32_t val, uint32_t mask)
{
    i2c_run(c);
    switch (reg) {
    case 0x00: c->con = merged(c->con, val, mask) & 0x7ff; break;
    case 0x04: c->tar = merged(c->tar, val, mask) & 0xfff; break;
    case 0x10:                                          /* DATA_CMD: into the transmit FIFO */
        if (!(c->enable & 1) || (c->raw & I2C_RAW_TX_ABRT)) {
            break;                                      /* (flushed until CLR_TX_ABRT is read) */
        }
        if (c->tx_len >= 16) {
            c->raw |= 1 << 3;                           /* TX_OVER */
            break;
        }
        if (c->tx_len == 0) {
            /* the bus takes it now: its byte (and the address before it, when a transfer begins) */
            uint16_t e = val & 0x7ff;
            bool addr = !c->active || (e & 0x400) || !!(e & 0x100) != c->reading;

            c->next_ns = now_ns() + i2c_byte_ns(c) * (addr ? 2 : 1);
        }
        c->tx[c->tx_len++] = val & 0x7ff;
        break;
    case 0x14: c->ss_hcnt = merged(c->ss_hcnt, val, mask) & 0xffff; break;
    case 0x18: c->ss_lcnt = merged(c->ss_lcnt, val, mask) & 0xffff; break;
    case 0x1c: c->hcnt = merged(c->hcnt, val, mask) & 0xffff; break;
    case 0x20: c->lcnt = merged(c->lcnt, val, mask) & 0xffff; break;
    case 0x30: c->intr_mask = merged(c->intr_mask, val, mask) & 0x1fff; break;
    case 0x38: c->rx_tl = merged(c->rx_tl, val, mask) & 0xff; break;
    case 0x3c: c->tx_tl = merged(c->tx_tl, val, mask) & 0xff; break;
    case 0x6c:
        c->enable = merged(c->enable, val, mask) & 7;
        if (!(c->enable & 1)) {
            /* disabled: what is on the bus ends with a STOP, the FIFOs are emptied */
            i2c_stop(c);
            c->tx_len = c->rx_len = c->rx_at = 0;
        }
        break;
    case 0x7c: c->sda_hold = merged(c->sda_hold, val, mask); break;
    case 0xa0: c->spklen = merged(c->spklen, val, mask) & 0xff; break;
    }
    i2c_irq(c);
}

/* ---------------------------------------------------------------------------------------------
 * the LDC1612 on a BTT Eddy's I2C
 */

static void ldc_catch_up(Rp2040 *r)
{
    double gap = r->gap_mm ? r->gap_mm(r->ldc_opaque) : 20.0;
    double temp = r->coil_temp ? r->coil_temp(r->ldc_opaque) : 25.0;

    ldc_advance(r->ldc, now_ns() / 1e9, gap, temp);
}

static bool ldc_dev_start(void *opaque, bool read)
{
    Rp2040 *r = opaque;

    ldc_catch_up(r);
    return ldc_i2c_start(r->ldc, r->ldc_dev.address, read, r->ldc_dev.address);
}

static bool ldc_dev_write(void *opaque, uint8_t b)
{
    Rp2040 *r = opaque;

    ldc_catch_up(r);
    ldc_i2c_write(r->ldc, b);
    return true;
}

static uint8_t ldc_dev_read(void *opaque)
{
    Rp2040 *r = opaque;

    ldc_catch_up(r);
    return ldc_i2c_read(r->ldc);
}

void rp2040_ldc1612(Rp2040 *r, Ldc1612 *ldc, double (*gap_mm)(void *opaque), double (*temp_c)(void *opaque), void *opaque)
{
    r->ldc = ldc;
    r->gap_mm = gap_mm;
    r->coil_temp = temp_c;
    r->ldc_opaque = opaque;
    r->ldc_dev = (Rp2040I2cDev){ .address = 0x2a, .sda = 20, .scl = 21, .opaque = r,
                                 .start = ldc_dev_start, .write = ldc_dev_write, .read = ldc_dev_read };
    if (r->ndev < (int)ARRAY_SIZE(r->devs)) {
        r->devs[r->ndev++] = &r->ldc_dev;
    }
}

void rp2040_chip_temp(Rp2040 *r, double (*temp_c)(void *opaque), void *opaque)
{
    r->chip_temp = temp_c;
    r->temp_opaque = opaque;
}

/* ---------------------------------------------------------------------------------------------
 * the APB blocks
 */

static void resets_changed(Rp2040 *r, uint32_t was)
{
    uint32_t into = r->resets & ~was;           /* put into reset now */

    if (into & (1u << RS_TIMER)) {
        timer_reset(r);
    }
    if (into & (1u << RS_ADC)) {
        adc_reset(r);
    }
    if (into & (1u << RS_I2C0)) {
        i2c_reset(&r->i2c[0]);
    }
    if (into & (1u << RS_I2C1)) {
        i2c_reset(&r->i2c[1]);
    }
    if (into & (1u << RS_IO_BANK0)) {
        memset(r->io_ctrl, 0, sizeof(r->io_ctrl));
        for (int g = 0; g < RP2040_NGPIO; g++) {
            r->io_ctrl[g] = 0x1f;               /* FUNCSEL NULL */
        }
        pins_update(r);
    }
    if (into & (1u << RS_PADS_BANK0)) {
        for (int g = 0; g < RP2040_NGPIO; g++) {
            r->pads[g + 1] = 0x56;
        }
        pins_update(r);
    }
    if ((r->resets ^ was) & (1u << RS_USBCTRL)) {
        rp2040_usb_held(r->usb, r->resets >> RS_USBCTRL & 1);
    }
}

static uint32_t apb_reg(Rp2040 *r, int block, unsigned reg)
{
    switch (block) {
    case B_SYSINFO:
        return reg == 0x00 ? 0x20002927 : reg == 0x04 ? 2 : reg == 0x40 ? 0 : 0;
    case B_CLOCKS:
        if (reg < 10 * 12) {
            int n = reg / 12;

            switch (reg % 12) {
            case 0: return r->clk_ctrl[n];
            case 4: return r->clk_div[n];
            case 8: return n == 4 ? 1u << (r->clk_ctrl[4] & 3) : n == 5 ? 1u << (r->clk_ctrl[5] & 1) : 1;
            }
        }
        if (reg == 0x98) {                      /* FC0_STATUS: done */
            return 1 << 4;
        }
        return r->kept[block][reg / 4];
    case B_RESETS:
        return reg == 0x0 ? r->resets : reg == 0x4 ? r->wdsel_resets : reg == 0x8 ? ~r->resets & RS_ALL : 0;
    case B_PSM:
        return reg == 0x8 ? r->psm_wdsel : reg == 0xc ? 0x1ffff : r->kept[block][reg / 4];
    case B_IO_BANK0:
        if (reg < RP2040_NGPIO * 8) {
            int g = reg / 8;

            if (reg % 8 == 4) {
                return r->io_ctrl[g];
            } else {
                uint32_t in = pins_in(r) >> g & 1, oe = r->s->port[g / 16].mode >> 2 * (g % 16) & 3;
                uint32_t out = r->s->port[g / 16].octl >> (g % 16) & 1;

                return out << 8 | out << 9 | (oe == 1) << 12 | (oe == 1) << 13 | in << 17 | in << 19;
            }
        }
        return reg < 0x100 + 0x40 * 4 ? r->io_irq[(reg - 0xf0) / 4 % 0x40] : 0;
    case B_IO_QSPI:
        if (reg < 6 * 8) {
            int i = reg / 8;

            if (reg % 8 == 4) {
                return r->qspi_ctrl[i];
            }
            return i == 1 ? (r->cs_low ? 0 : 1 << 17) | 1 << 19 : 0;   /* SS: high unless forced low */
        }
        return r->kept[block][reg / 4];
    case B_PADS_BANK0:
        return reg <= 0x80 ? r->pads[reg / 4] : 0;
    case B_XOSC:
        switch (reg) {
        case 0x00: return r->xosc_ctrl;
        case 0x04: return (r->xosc_ctrl >> 12 & 0xfff) == 0xfab ? 1u << 31 | 1 << 12 : 0;
        case 0x0c: return r->xosc_startup;
        }
        return r->kept[block][reg / 4];
    case B_PLL_SYS: case B_PLL_USB:
        {
            int n = block - B_PLL_SYS;

            switch (reg) {
            case 0x0: return r->pll_cs[n] | (r->pll_pwr[n] & 0x21 ? 0 : 1u << 31);
            case 0x4: return r->pll_pwr[n];
            case 0x8: return r->pll_fbdiv[n];
            case 0xc: return r->pll_prim[n];
            }
        }
        return 0;
    case B_I2C0: case B_I2C1:
        return i2c_read(&r->i2c[block - B_I2C0], reg);
    case B_ADC:
        return adc_read(r, reg);
    case B_TIMER:
        return timer_read(r, reg);
    case B_WATCHDOG:
        switch (reg) {
        case 0x00: return (r->wd_ctrl & 0x7f000000) | (wd_now(r) & 0xffffff);
        case 0x08: return r->wd_reason;
        case 0x0c ... 0x28: return r->wd_scratch[(reg - 0x0c) / 4];
        case 0x2c: return r->wd_tick | (r->wd_tick & (1 << 9) ? 1 << 10 : 0);
        }
        return 0;
    case B_ROSC:
        if (reg == 0x18) {
            return 1u << 31 | 1 << 12;          /* STATUS: stable, enabled */
        }
        if (reg == 0x1c) {
            return g_random_int() & 1;          /* RANDOMBIT */
        }
        return r->kept[block][reg / 4];
    case B_TBMAN:
        return reg == 0 ? 1 : 0;                /* PLATFORM: ASIC */
    case B_VREG:
        return r->kept[block][reg / 4];
    }
    return r->kept[block][reg / 4];
}

static void apb_set(Rp2040 *r, int block, unsigned reg, uint32_t val, uint32_t mask)
{
    uint32_t cur = apb_reg(r, block, reg), v = merged(cur, val, mask);

    switch (block) {
    case B_SYSINFO: case B_TBMAN:
        return;
    case B_CLOCKS:
        if (reg < 10 * 12) {
            int n = reg / 12;

            if (reg % 12 == 0) {
                r->clk_ctrl[n] = v;
                if (n == 4) {
                    timer_rebase(r);            /* clk_ref drives the ticks */
                    wd_arm(r);
                }
            } else if (reg % 12 == 4) {
                r->clk_div[n] = v;
                if (n == 4) {
                    timer_rebase(r);
                }
            }
            return;
        }
        break;
    case B_RESETS:
        if (reg == 0x0) {
            uint32_t was = r->resets;

            r->resets = v & RS_ALL;
            resets_changed(r, was);
        } else if (reg == 0x4) {
            r->wdsel_resets = v & RS_ALL;
        }
        return;
    case B_PSM:
        if (reg == 0x8) {
            r->psm_wdsel = v & 0x1ffff;
            return;
        }
        break;
    case B_IO_BANK0:
        if (reg < RP2040_NGPIO * 8) {
            if (reg % 8 == 4) {
                r->io_ctrl[reg / 8] = v & 0x3033331f;
                pins_update(r);
            }
            return;
        }
        if (reg >= 0xf0 && reg < 0xf0 + 0x40 * 4) {
            r->io_irq[(reg - 0xf0) / 4] = v;
        }
        return;
    case B_IO_QSPI:
        if (reg < 6 * 8) {
            if (reg % 8 == 4) {
                r->qspi_ctrl[reg / 8] = v & 0x3033331f;
                cs_update(r);
            }
            return;
        }
        break;
    case B_PADS_BANK0:
        if (reg <= 0x80) {
            r->pads[reg / 4] = v & 0xff;
            pins_update(r);
        }
        return;
    case B_XOSC:
        if (reg == 0x00) {
            r->xosc_ctrl = v & 0xffffff;
            return;
        }
        if (reg == 0x0c) {
            r->xosc_startup = v;
            return;
        }
        break;
    case B_PLL_SYS: case B_PLL_USB:
        {
            int n = block - B_PLL_SYS;

            switch (reg) {
            case 0x0: r->pll_cs[n] = v & 0x13f; break;
            case 0x4: r->pll_pwr[n] = v & 0x2d; break;
            case 0x8: r->pll_fbdiv[n] = v & 0xfff; break;
            case 0xc: r->pll_prim[n] = v & 0x77000; break;
            }
        }
        return;
    case B_I2C0: case B_I2C1:
        i2c_write(&r->i2c[block - B_I2C0], reg, val, mask);
        return;
    case B_ADC:
        adc_write(r, reg, val, mask);
        return;
    case B_TIMER:
        timer_write(r, reg, val, mask);
        return;
    case B_WATCHDOG:
        switch (reg) {
        case 0x00:
            r->wd_count = wd_now(r);
            r->wd_ctrl = v & 0x47000000;
            if (v & (1u << 31)) {
                wd_fire(r, true);
            }
            wd_arm(r);
            return;
        case 0x04:                              /* LOAD */
            r->wd_count = v & 0xffffff;
            wd_arm(r);
            return;
        case 0x0c ... 0x28:
            r->wd_scratch[(reg - 0x0c) / 4] = v;
            return;
        case 0x2c:
            r->wd_tick = v & 0x3ff;
            r->wd_count = wd_now(r);
            timer_rebase(r);
            wd_arm(r);
            return;
        }
        return;
    }
    r->kept[block][reg / 4] = v;
}

static uint64_t apb_read(void *opaque, hwaddr addr, unsigned size)
{
    Rp2040 *r = opaque;
    int block = addr >> 14;

    if (block >= NBLOCK) {
        return 0;
    }
    return apb_reg(r, block, addr & 0xffc);
}

static void apb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040 *r = opaque;
    int block = addr >> 14;
    unsigned reg = addr & 0xffc;

    if (block >= NBLOCK) {
        return;
    }
    if (size < 4) {
        val = size == 1 ? val * 0x01010101u : val * 0x00010001u;  /* narrow writes come on every lane */
    }
    switch (addr >> 12 & 3) {
    case 0:
        apb_set(r, block, reg, val, 0xffffffff);
        break;
    case 1:                                     /* XOR */
        apb_set(r, block, reg, apb_reg(r, block, reg) ^ val, val);
        break;
    case 2:                                     /* SET */
        apb_set(r, block, reg, val, val);
        break;
    case 3:                                     /* CLEAR */
        apb_set(r, block, reg, 0, val);
        break;
    }
}

static const MemoryRegionOps apb_ops = {
    .read = apb_read,
    .write = apb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* the AHB-lite blocks not modelled (DMA, PIO, the USB's other parts): kept quiet, said once */
static uint64_t ahb_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "rp2040: read of %08" HWADDR_PRIx " (not modelled)\n", AHB_BASE + addr);
    return 0;
}

static void ahb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "rp2040: write of %08" HWADDR_PRIx " (not modelled)\n", AHB_BASE + addr);
}

static const MemoryRegionOps ahb_ops = {
    .read = ahb_read,
    .write = ahb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* the USB controller's two windows */
static uint64_t dpram_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp2040_usb_dpram_read(((Rp2040 *)opaque)->usb, addr, size);
}

static void dpram_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    rp2040_usb_dpram_write(((Rp2040 *)opaque)->usb, addr, val, size);
}

static const MemoryRegionOps dpram_ops = {
    .read = dpram_read,
    .write = dpram_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t usbreg_read(void *opaque, hwaddr addr, unsigned size)
{
    return rp2040_usb_read(((Rp2040 *)opaque)->usb, addr & 0xffc);
}

static void usbreg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040Usb *u = ((Rp2040 *)opaque)->usb;
    unsigned reg = addr & 0xffc;

    switch (addr >> 12 & 3) {
    case 0: rp2040_usb_write(u, reg, val, 0xffffffff); break;
    case 1: rp2040_usb_write(u, reg, rp2040_usb_read(u, reg) ^ val, val); break;
    case 2: rp2040_usb_write(u, reg, val, val); break;
    case 3: rp2040_usb_write(u, reg, 0, val); break;
    }
}

static const MemoryRegionOps usbreg_ops = {
    .read = usbreg_read,
    .write = usbreg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------------------------------------
 * SIO
 */

static void sio_divide(Rp2040 *r, bool sign)
{
    if (sign) {
        int32_t a = r->div_sdividend, b = r->div_sdivisor;

        if (b == 0) {
            r->quotient = a < 0 ? 1 : 0xffffffff;
            r->remainder = a;
        } else if (a == INT32_MIN && b == -1) {
            r->quotient = INT32_MIN;
            r->remainder = 0;
        } else {
            r->quotient = a / b;
            r->remainder = a % b;
        }
    } else if (r->div_udivisor == 0) {
        r->quotient = 0xffffffff;
        r->remainder = r->div_udividend;
    } else {
        r->quotient = r->div_udividend / r->div_udivisor;
        r->remainder = r->div_udividend % r->div_udivisor;
    }
}

static uint64_t sio_read(void *opaque, hwaddr addr, unsigned size)
{
    Rp2040 *r = opaque;

    switch (addr) {
    case 0x000: return 0;                                   /* CPUID: core 0 */
    case 0x004: return pins_in(r);
    case 0x008: return 1 << 1 | (r->cs_low ? 0 : 0);       /* GPIO_HI_IN: QSPI SS high (BOOTSEL not held) */
    case 0x010: return r->gpio_out;
    case 0x020: return r->gpio_oe;
    case 0x030: return r->hi_out;
    case 0x040: return r->hi_oe;
    case 0x050: return 2;                                   /* FIFO_ST: room, nothing to read */
    case 0x058: return 0;
    case 0x05c: return r->spinlocks;
    case 0x060: return r->div_udividend;
    case 0x064: return r->div_udivisor;
    case 0x068: return r->div_sdividend;
    case 0x06c: return r->div_sdivisor;
    case 0x070: return r->quotient;
    case 0x074: return r->remainder;
    case 0x078: return 1;                                   /* DIV_CSR: ready */
    case 0x080 ... 0x0fc: return r->interp[(addr - 0x80) / 4];
    case 0x100 ... 0x17c:                                   /* SPINLOCKn: a read takes it if free */
        {
            uint32_t bit = 1u << ((addr - 0x100) / 4);

            if (r->spinlocks & bit) {
                return 0;
            }
            r->spinlocks |= bit;
            return bit;
        }
    }
    return 0;
}

static void sio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rp2040 *r = opaque;
    uint32_t pins = (1u << RP2040_NGPIO) - 1;

    switch (addr) {
    case 0x010: r->gpio_out = val & pins; break;
    case 0x014: r->gpio_out |= val & pins; break;
    case 0x018: r->gpio_out &= ~val; break;
    case 0x01c: r->gpio_out ^= val & pins; break;
    case 0x020: r->gpio_oe = val & pins; break;
    case 0x024: r->gpio_oe |= val & pins; break;
    case 0x028: r->gpio_oe &= ~val; break;
    case 0x02c: r->gpio_oe ^= val & pins; break;
    case 0x030: r->hi_out = val & 0x3f; return;
    case 0x034: r->hi_out |= val & 0x3f; return;
    case 0x038: r->hi_out &= ~val; return;
    case 0x03c: r->hi_out ^= val & 0x3f; return;
    case 0x040: r->hi_oe = val & 0x3f; return;
    case 0x044: r->hi_oe |= val & 0x3f; return;
    case 0x048: r->hi_oe &= ~val; return;
    case 0x04c: r->hi_oe ^= val & 0x3f; return;
    case 0x060: r->div_udividend = val; sio_divide(r, false); return;
    case 0x064: r->div_udivisor = val; sio_divide(r, false); return;
    case 0x068: r->div_sdividend = val; sio_divide(r, true); return;
    case 0x06c: r->div_sdivisor = val; sio_divide(r, true); return;
    case 0x070: r->quotient = val; return;
    case 0x074: r->remainder = val; return;
    case 0x080 ... 0x0fc: r->interp[(addr - 0x80) / 4] = val; return;
    case 0x100 ... 0x17c: r->spinlocks &= ~(1u << ((addr - 0x100) / 4)); return;
    default:
        return;
    }
    pins_update(r);
}

static const MemoryRegionOps sio_ops = {
    .read = sio_read,
    .write = sio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---------------------------------------------------------------------------------------------
 * the chip
 */

void rp2040_serial(Rp2040 *r, char out[17])
{
    int i;

    for (i = 0; i < 8; i++) {
        snprintf(out + 2 * i, 3, "%02X", r->uid[i]);
    }
}

void rp2040_reset(Rp2040 *r)
{
    int g;

    r->bootsel = false;
    r->said_fault = false;
    r->svc_result = 0;
    memset(r->kept, 0, sizeof(r->kept));
    for (g = 0; g < 10; g++) {
        r->clk_ctrl[g] = 0;
        r->clk_div[g] = 1 << 8;
    }
    r->resets = RS_ALL;
    r->wdsel_resets = 0;
    r->psm_wdsel = 0;
    for (g = 0; g < RP2040_NGPIO; g++) {
        r->io_ctrl[g] = 0x1f;
        r->pads[g + 1] = 0x56;                  /* input on, 4 mA, pull-down, Schmitt */
    }
    r->pads[0] = 0;
    r->pads[RP2040_NGPIO + 1] = 0xda;
    r->pads[RP2040_NGPIO + 2] = 0x90;
    memset(r->io_irq, 0, sizeof(r->io_irq));
    memset(r->qspi_ctrl, 0, sizeof(r->qspi_ctrl));
    r->cs_low = false;
    r->nor_n = 0;
    r->xosc_ctrl = 0xaa0;
    r->xosc_startup = 0xc4;
    for (g = 0; g < 2; g++) {
        r->pll_cs[g] = 1;
        r->pll_pwr[g] = 0x2d;
        r->pll_fbdiv[g] = 0;
        r->pll_prim[g] = 0x77000;
    }
    r->gpio_out = r->gpio_oe = r->hi_out = r->hi_oe = 0;
    r->div_udividend = r->div_udivisor = r->div_sdividend = r->div_sdivisor = 0;
    r->quotient = r->remainder = 0;
    r->spinlocks = 0;
    memset(r->interp, 0, sizeof(r->interp));
    memset(r->ssi_reg, 0, sizeof(r->ssi_reg));
    r->ssi_rx_len = r->ssi_rx_at = 0;
    memset(r->xip_ctrl_reg, 0, sizeof(r->xip_ctrl_reg));
    r->xip_ctrl_reg[0] = 3;
    r->wd_ctrl = 0x07000000;
    r->wd_count = 0;
    r->wd_tick = 1 << 9;
    timer_del(r->wd_timer);
    timer_reset(r);
    adc_reset(r);
    i2c_reset(&r->i2c[0]);
    i2c_reset(&r->i2c[1]);
    if (r->ldc) {
        ldc_reset(r->ldc);
    }
    pins_update(r);
    rp2040_usb_reset(r->usb);
    rp2040_usb_held(r->usb, true);
}

void rp2040_load(Rp2040 *r, const char *file)
{
    g_autofree char *data = NULL;
    gsize len, off;
    unsigned blocks = 0;

    if (!g_file_get_contents(file, &data, &len, NULL)) {
        error_report("rp2040: cannot read the firmware %s", file);
        exit(1);
    }
    memset(r->flash_mem, 0xff, FLASH_SIZE_RP);
    if (len >= 512 && ldl_le_p(data) == 0x0a324655 && ldl_le_p(data + 4) == 0x9e5d5157) {
        /* UF2: 512-byte blocks, each with its address and up to 476 bytes for it */
        for (off = 0; off + 512 <= len; off += 512) {
            const uint8_t *b = (const uint8_t *)data + off;
            uint32_t flags = ldl_le_p(b + 8), addr = ldl_le_p(b + 12), size = ldl_le_p(b + 16);

            if (ldl_le_p(b) != 0x0a324655 || ldl_le_p(b + 4) != 0x9e5d5157 || ldl_le_p(b + 508) != 0x0ab16f30) {
                error_report("rp2040: %s: block %u is not a UF2 block", file, (unsigned)(off / 512));
                exit(1);
            }
            if (flags & 1) {
                continue;                       /* "not main flash" */
            }
            if (size > 476 || addr < FLASH_BASE_RP || addr + size > FLASH_BASE_RP + FLASH_SIZE_RP) {
                error_report("rp2040: %s: block %u is for %08x, outside the flash", file, (unsigned)(off / 512), addr);
                exit(1);
            }
            memcpy(r->flash_mem + addr - FLASH_BASE_RP, b + 32, size);
            blocks++;
        }
        if (!blocks) {
            error_report("rp2040: %s has no blocks for the flash", file);
            exit(1);
        }
        return;
    }
    if (len > FLASH_SIZE_RP) {
        error_report("rp2040: %s is larger than the flash (%u KiB)", file, (unsigned)(FLASH_SIZE_RP / 1024));
        exit(1);
    }
    memcpy(r->flash_mem, data, len);
}

Rp2040 *rp2040_init(GD32State *s, Object *owner, const char *name, int index, uint8_t tag, Chardev *usb)
{
    Rp2040 *r = g_new0(Rp2040, 1);
    DeviceState *armv7m;
    g_autofree char *n_mem = g_strdup_printf("%s.mem", name), *n_clk = g_strdup_printf("%s.sysclk", name);
    static const uint32_t alias_at[3] = { 0x11000000, 0x12000000, 0x13000000 };
    int i;

    r->s = s;
    r->index = index;
    r->tag = tag;
    /* the flash's unique id: Winbond-like, made from the printer's tag and the chip's number */
    r->uid[0] = 0xe6; r->uid[1] = 0x61; r->uid[2] = 0x41; r->uid[3] = 0x04;
    r->uid[4] = 0x03; r->uid[5] = 0x2b; r->uid[6] = tag; r->uid[7] = index;
    s->family = GD32_E230;                      /* the pins' layout in port[] (rp2040.h); nothing of an E230 runs */
    s->hz = RP2040_HZ;
    s->nport = 2;
    s->port[0].e230 = s->port[1].e230 = true;
    s->sysclk = clock_new(owner, n_clk);
    clock_set_hz(s->sysclk, RP2040_HZ);

    memory_region_init(&s->mem, owner, n_mem, UINT64_MAX);
    memory_region_init_rom(&r->rom, NULL, "rp2040.rom", ROM_SIZE, &error_fatal);
    memcpy(memory_region_get_ram_ptr(&r->rom), rom_code, sizeof(rom_code));
    memory_region_add_subregion(&s->mem, 0, &r->rom);
    memory_region_init_io(&r->svc, owner, &svc_ops, r, "rp2040.rom-service", 0x10);
    memory_region_add_subregion(&s->mem, SVC_BASE, &r->svc);
    memory_region_init_rom(&r->flash, NULL, "rp2040.flash", FLASH_SIZE_RP, &error_fatal);
    r->flash_mem = memory_region_get_ram_ptr(&r->flash);
    memset(r->flash_mem, 0xff, FLASH_SIZE_RP);
    memory_region_add_subregion(&s->mem, FLASH_BASE_RP, &r->flash);
    for (i = 0; i < 3; i++) {
        memory_region_init_alias(&r->flash_alias[i], owner, "rp2040.flash.alias", &r->flash, 0, FLASH_SIZE_RP);
        memory_region_add_subregion(&s->mem, alias_at[i], &r->flash_alias[i]);
    }
    memory_region_init_io(&r->xip_ctrl, owner, &xip_ctrl_ops, r, "rp2040.xip-ctrl", 0x20);
    memory_region_add_subregion(&s->mem, XIP_CTRL_BASE, &r->xip_ctrl);
    memory_region_init_ram(&r->xip_sram, NULL, "rp2040.xip-sram", 16 * KiB, &error_fatal);
    memory_region_add_subregion(&s->mem, XIP_SRAM_BASE, &r->xip_sram);
    memory_region_init_io(&r->ssi, owner, &ssi_ops, r, "rp2040.ssi", 0x100);
    memory_region_add_subregion(&s->mem, SSI_BASE, &r->ssi);
    memory_region_init_ram(&r->sram, NULL, "rp2040.sram", SRAM_SIZE_RP, &error_fatal);
    memory_region_add_subregion(&s->mem, SRAM_BASE_RP, &r->sram);
    memory_region_init_io(&r->apb, owner, &apb_ops, r, "rp2040.apb", APB_SIZE);
    memory_region_add_subregion(&s->mem, APB_BASE, &r->apb);
    memory_region_init_io(&r->ahb, owner, &ahb_ops, r, "rp2040.ahb", 0x400000);
    memory_region_add_subregion_overlap(&s->mem, AHB_BASE, &r->ahb, -1);
    memory_region_init_io(&r->dpram, owner, &dpram_ops, r, "rp2040.usb-dpram", 0x1000);
    memory_region_add_subregion(&s->mem, DPRAM_BASE, &r->dpram);
    memory_region_init_io(&r->usbreg, owner, &usbreg_ops, r, "rp2040.usb", 0x4000);
    memory_region_add_subregion(&s->mem, USBREG_BASE, &r->usbreg);
    memory_region_init_io(&r->sio, owner, &sio_ops, r, "rp2040.sio", 0x180);
    memory_region_add_subregion(&s->mem, SIO_BASE, &r->sio);

    object_initialize_child(owner, name, &s->armv7m, TYPE_ARMV7M);
    armv7m = DEVICE(&s->armv7m);
    qdev_prop_set_uint32(armv7m, "num-irq", 32);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 2);
    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m0"));
    qdev_prop_set_bit(armv7m, "enable-bitband", false);
    qdev_connect_clock_in(armv7m, "cpuclk", s->sysclk);
    object_property_set_link(OBJECT(armv7m), "memory", OBJECT(&s->mem), &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(armv7m), &error_fatal);

    for (i = 0; i < 4; i++) {
        r->tm_who[i] = (struct Rp2040Alarm){ r, i };
        r->tm_timer[i] = timer_new_ns(QEMU_CLOCK_VIRTUAL, alarm_expired, &r->tm_who[i]);
        r->tm_irq[i] = qdev_get_gpio_in(armv7m, IRQ_TIMER0 + i);
    }
    r->wd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wd_expired, r);
    r->adc_irq = qdev_get_gpio_in(armv7m, IRQ_ADC);
    for (i = 0; i < 2; i++) {
        r->i2c[i].r = r;
        r->i2c[i].n = i;
        r->i2c[i].irq = qdev_get_gpio_in(armv7m, IRQ_I2C0 + i);
    }
    r->usb = rp2040_usb_new(s, usb, qdev_get_gpio_in(armv7m, IRQ_USBCTRL));
    rp2040_reset(r);
    return r;
}
