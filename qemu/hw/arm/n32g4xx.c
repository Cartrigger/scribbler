/*
 * Nations N32G455 (Cortex-M4F, 144 MHz) and N32G430 (Cortex-M4F, 128 MHz), as far as the
 * Klipper firmware of the FlashForge Creator 5's three smaller boards uses them - FlashForge's
 * own (control 1.3.0: eBoard.hex, heaterBoard.hex, levelBoard.hex) and Kalico's builds of
 * OpenCreator (src/stm32/n32g45x.c, n32g430.c, c5_eboard.c, c5_levelboard.c there):
 *   eBoard       N32G455CCL7   the tool head: extruder driver, accelerometer, tool lock motor
 *   heaterBoard  N32G455REL7   the four tool heaters and thermistors, docks, filament sensors
 *   levelBoard   N32G430F8S7   the bed's probe
 * What they share with GigaDevice's chips - SysTick and the cycle counter Klipper keeps time
 * with, the ports, the USART that carries Klipper - is gd32f303.c's; a chip of this family is
 * made by gd32_init(..., GD32_N32G455 or GD32_N32G430, ...).
 *
 * The N32G455 is an STM32F103 in its register map as far as Klipper goes (Kalico builds it as
 * one, with Nations' own converters, clock tree and DMA channel selection): the ports in the
 * F1's layout (two configuration words a port), USART1 at 0x40013800 (interrupt 37), the
 * converters on the AHB bus at 0x40020800, 0x40020c00, 0x40021800, 0x40021c00.  The N32G430's
 * ports are in the F0's layout (mode, type, speed, pull, ... and a drive register at +0x2c) at
 * 0x40023400; its USART1 is the F1's, interrupt 36.  Register layouts: Nations' N32G45x SDK
 * (firmware/CMSIS/device/n32g45x.h) and Kalico's n32g430.h.
 *
 * Clocks: the firmware turns on the crystal and the PLL and waits for each to say it is stable,
 * then switches to the PLL and waits for that to show (both firmware sets give up and reset the
 * chip after a while): every oscillator is stable as soon as it is enabled, the clock chosen
 * is the one in use.  The processor runs at what both firmware sets set (and declare as
 * CLOCK_FREQ): 144 MHz (12 MHz crystal) and 128 MHz (8 MHz crystal); USART1 is clocked from
 * half of it.
 *
 * Everything the firmware writes and nothing here acts on reads back as written (the flash
 * controller's wait states, the power controller, AFIO, the timers' compare registers, ...);
 * a first access to a register of that kind is reported with -d unimp, once.
 *
 * ---- FlashForge's boot stage ----
 * The first 64 KiB of the N32G455s' flash (16 KiB of the N32G430's) hold FlashForge's boot
 * stage; the application (the .hex file of a firmware package) sits behind it, at 0x08010000
 * and 0x08004000.  The boot stage is not in any package and was never read out of a board, so
 * it is not run: what it does is played here, as the printer's system sees it (from
 * OpenCreator's wake script, startup/scripts/08-mcu-wake.sh, its notes CREATOR5_MCU_WAKE.md,
 * and Kalico's reset commands, c5_n32g45x_reset.c and n32g430_reset.c):
 *   - After power-on and after a reset it keeps the line ("resident") and says "Ready" on it,
 *     at 115200 baud (eBoard 8E1, the others 8N1: a baud rate and parity the emulated line
 *     does not have).  The wake script waits up to 4 s for the word, at any time after the
 *     reset: so it is said again and again, here every half second - inferred, the interval is
 *     not known.
 *   - "A" from the printer: it answers 0x06 and starts the application.  Every other byte is
 *     not taken (FlashForge's IAPCommand flashes through it; that is not modelled).
 *   - The eBoard's and heaterBoard's boot stage does not stay after a reset whose cause left
 *     0x1234 in the backup domain's data register 1 (both firmware sets' "reset" command does
 *     that): it starts the application at once.  The register is not cleared by it here (not
 *     known; both firmware sets write it before every reset anyway).  The levelBoard's stays
 *     after every reset.
 * The application is started as a boot stage starts one that has its vector table elsewhere:
 * the processor as after a reset, with its vector table register on the application's table
 * (the processor's own reset does that here: its reset vector table address is set to the
 * application's).  Peripherals are left as they are, as a jump leaves them.  While resident
 * the processor sleeps in a two-instruction loop put at the start of the flash.
 *
 * desc "boot_stage": false (printer_boards.c) starts the application directly instead, as
 * when the boot stage has just been woken.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/cpu.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "n32g4xx.h"

#define FLASH_BASE      0x08000000
#define SRAM_BASE       0x20000000
#define PERIPH_BASE     0x40000000
#define PERIPH_SIZE     0x00030000

/* the pages of the peripheral area, from PERIPH_BASE */
#define TIM2            0x00000         /* TIM2 to TIM7 (N32G455), a page each */
#define IWDG            0x03000
#define SPI2            0x03800
#define USART2          0x04400
#define USART3          0x04800
#define BKP             0x06c00
#define PWR             0x07000
#define AFIO            0x10000
#define EXTI            0x10400
#define G455_GPIOA      0x10800         /* a port every 0x400, A to G */
#define TIM1            0x12c00
#define SPI1            0x13000
#define TIM8            0x13400
#define USART1          0x13800
#define DMA1            0x20000
#define DMA2            0x20400
#define ADC1            0x20800         /* N32G455: ADC1, ADC2 here, ADC3, ADC4 at 0x21800, 0x21c00 */
#define ADC2            0x20c00
#define RCC             0x21000
#define ADC3            0x21800
#define ADC4            0x21c00
#define FLASH_R         0x22000
#define G430_GPIOA      0x23400         /* A to D */

/* the boot stage's banner, and its interval (see above) */
#define BANNER          "Ready\r\n"
#define BANNER_NS       (500 * SCALE_MS)
#define RESET_FLAG      0x1234          /* in BKP's data register 1: the application again, at once */
#define STUB_PC         0x40            /* the resident boot stage's loop, in the flash */

typedef struct N32Timer {
    struct N32 *n;
    int index;                      /* 0 TIM1, 1 to 6 TIM2 to TIM7, 7 TIM8 */
    uint32_t reg[0x50 / 4];
    int64_t t0;                     /* when the count was 0, in the machine's time */
    QEMUTimer *timer;
    qemu_irq irq;
} N32Timer;

typedef struct N32Dma {
    uint32_t ccr, cndtr, cpar, cmar, chsel;
    uint32_t count;                 /* CNDTR as it was written: a circular channel starts over with it */
} N32Dma;

/* what asks DMA1 for a transfer */
enum { REQ_TIM1_UP, REQ_TIM8_UP, REQ_USART2_TX, REQ_USART2_RX, REQ_USART3_TX, REQ_USART3_RX };

/* USART2 and USART3 (the N32G455's), on which the boards' stepper driver is */
typedef struct N32Uart {
    struct N32 *n;
    int number;                     /* 2, 3 */
    uint32_t sr, cr1, cr2, cr3, brr, gtpr;
    uint8_t rx[64];                 /* what has come and is not read yet */
    unsigned rx_head, rx_len;
    QEMUTimer *idle_timer;          /* the line quiet a while after the last byte: IDLE */
    qemu_irq irq;
} N32Uart;

struct N32 {
    GD32State *chip;
    bool g430;
    MemoryRegion sysmem, io;
    AddressSpace as;
    uint32_t flash_size, sram_size;
    uint32_t keep[PERIPH_SIZE / 4];         /* registers kept as written */
    uint8_t told[PERIPH_SIZE / 4];          /* ... and already reported */
    uint32_t app;                           /* where the application is (its vector table) */
    bool stage, resident;
    QEMUTimer *banner_timer;
    uint32_t bkp_dr1;                       /* the backup domain outlasts a reset */
    N32Timer tim[8];
    N32Dma dma[8];                          /* DMA1's channels 1 to 8 */
    uint32_t dma_isr;
    qemu_irq dma_irq[8];
    N32Uart uart[2];                        /* USART2, USART3 */
    uint32_t adc[4][0x60 / 4];
};

/* ---- the application, the boot stage ---- */

/* where the processor's next reset takes its vector table from (a Cortex-M4 without the security extension: the non-secure one) */
static void n32_vtor(GD32State *s, uint32_t at)
{
    s->armv7m.cpu->init_svtor = s->armv7m.cpu->init_nsvtor = at;
}

/* ... the application, or the resident boot stage */
static void n32_vectors(GD32State *s)
{
    N32 *n = s->n32;
    bool resident = n->stage && (n->g430 || n->bkp_dr1 != RESET_FLAG);

    n32_vtor(s, resident ? FLASH_BASE : n->app);
}

static void n32_banner(void *opaque)
{
    GD32State *s = opaque;
    N32 *n = s->n32;

    if (!n->resident) {
        return;
    }
    qemu_chr_fe_write(&s->chr, (const uint8_t *)BANNER, strlen(BANNER));
    timer_mod(n->banner_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BANNER_NS);
}

static void n32_jump(CPUState *cs, run_on_cpu_data data)
{
    GD32State *s = data.host_ptr;
    N32 *n = s->n32;

    n32_vtor(s, n->app);
    cpu_reset(cs);
    n32_vectors(s);
}

bool n32_line_open(GD32State *s)
{
    return s->n32->resident;
}

bool n32_line_byte(GD32State *s, uint8_t b)
{
    N32 *n = s->n32;
    static const uint8_t ack = 0x06;

    if (!n->resident) {
        return false;
    }
    if (b == 'A') {
        n->resident = false;
        timer_del(n->banner_timer);
        qemu_chr_fe_write(&s->chr, &ack, 1);
        async_run_on_cpu(CPU(s->armv7m.cpu), n32_jump, RUN_ON_CPU_HOST_PTR(s));
    }
    return true;
}

void n32_set_app(GD32State *s, uint32_t app, bool stage)
{
    N32 *n = s->n32;
    uint8_t *flash = memory_region_get_ram_ptr(&s->flash);

    n->app = app;
    n->stage = stage && app > FLASH_BASE;
    if (n->stage) {
        /* the resident boot stage: its stack at the top of the RAM, its code a "wfi; b" loop */
        stl_le_p(flash, SRAM_BASE + n->sram_size);
        stl_le_p(flash + 4, FLASH_BASE + STUB_PC + 1);
        stw_le_p(flash + STUB_PC, 0xbf30);
        stw_le_p(flash + STUB_PC + 2, 0xe7fd);
    }
    n32_vectors(s);
}

/* ---- timers ---- */

#define TIM_CR1     (0x00 / 4)
#define TIM_SMCR    (0x08 / 4)
#define TIM_DIER    (0x0c / 4)
#define TIM_SR      (0x10 / 4)
#define TIM_EGR     (0x14 / 4)
#define TIM_CNT     (0x24 / 4)
#define TIM_PSC     (0x28 / 4)
#define TIM_ARR     (0x2c / 4)
#define TIM_ECE     (1 << 14)       /* SMCR: counts the edges on its ETR pin ("external clock mode 2") */
#define TIM_UDE     (1 << 8)        /* DIER: a DMA request at each update */

/*
 * The edges a timer in external clock mode counts: each firmware set measures a frequency so
 * (the eddy-current probes' oscillators): the eBoard counts them with TIM1 (ETR on PA12), the
 * levelBoard with TIM8 (ETR on PA0, alternate function 8), up to ARR + 1 and an update, whose
 * DMA request copies the count of the other, free-running timer into memory [Kalico's
 * c5_eboard.c, c5_levelboard.c].  The board says what frequency the probe's coil has on the pin
 * (GD32State.count_hz, as for at32.c's coils; 0: no edges, nothing counted); the edges themselves
 * are not made.
 */
static int n32_etr_pin(N32Timer *t)
{
    if (t->n->g430) {
        return t->index == 7 ? GD32_PIN('A', 0) : -1;
    }
    return t->index == 0 ? GD32_PIN('A', 12) : -1;
}

static double n32_tim_hz(N32Timer *t)
{
    GD32State *s = t->n->chip;

    if (t->reg[TIM_SMCR] & TIM_ECE) {
        int pin = n32_etr_pin(t);

        return pin >= 0 && s->count_hz ? s->count_hz(s->board, pin) : 0;
    }
    /* TIM1 and TIM8 at the processor's clock (both firmware sets select it), the others at half */
    return (double)(t->index == 0 || t->index == 7 || t->n->g430 ? s->hz : s->hz / 2) / ((t->reg[TIM_PSC] & 0xffff) + 1);
}

static uint32_t n32_tim_count(N32Timer *t)
{
    double hz = n32_tim_hz(t);
    uint64_t top = (t->reg[TIM_ARR] & 0xffff) + 1;

    if (!(t->reg[TIM_CR1] & 1) || hz <= 0) {
        return t->reg[TIM_CNT];
    }
    return (uint64_t)((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->t0) * hz / 1e9) % top;
}

static void n32_tim_arm(N32Timer *t)
{
    double hz = n32_tim_hz(t);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), period;

    qemu_set_irq(t->irq, t->reg[TIM_SR] & t->reg[TIM_DIER] & 1);
    if (!(t->reg[TIM_CR1] & 1) || !(t->reg[TIM_DIER] & (1 | TIM_UDE)) || hz <= 0) {
        timer_del(t->timer);
        return;
    }
    period = MAX(1000, (int64_t)(((t->reg[TIM_ARR] & 0xffff) + 1) * 1e9 / hz));
    if (t->t0 + period <= now) {
        t->t0 += (now - t->t0) / period * period;
    }
    timer_mod(t->timer, t->t0 + period);
}

static void n32_dma_request(N32 *n, int req);

static int n32_tim_request(N32Timer *t)
{
    return t->index == 0 ? REQ_TIM1_UP : t->index == 7 ? REQ_TIM8_UP : -1;
}

static void n32_tim_expired(void *opaque)
{
    N32Timer *t = opaque;
    double hz = n32_tim_hz(t);

    if (hz > 0) {
        t->t0 += (int64_t)(((t->reg[TIM_ARR] & 0xffff) + 1) * 1e9 / hz);
    }
    t->reg[TIM_SR] |= 1;
    if ((t->reg[TIM_DIER] & TIM_UDE) && n32_tim_request(t) >= 0) {
        n32_dma_request(t->n, n32_tim_request(t));
    }
    n32_tim_arm(t);
}

static uint32_t n32_tim_read(N32Timer *t, unsigned reg)
{
    if (reg / 4 == TIM_CNT) {
        return n32_tim_count(t);
    }
    if (reg / 4 == TIM_EGR) {
        return 0;
    }
    return reg < sizeof(t->reg) ? t->reg[reg / 4] : 0;
}

static void n32_tim_write(N32Timer *t, unsigned reg, uint32_t val)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    double hz;

    if (reg >= sizeof(t->reg)) {
        return;
    }
    t->reg[TIM_CNT] = n32_tim_count(t);
    switch (reg / 4) {
    case TIM_SR:
        t->reg[TIM_SR] &= val;                  /* a flag is cleared by writing 0 to it */
        break;
    case TIM_EGR:
        if (val & 1) {
            t->reg[TIM_CNT] = 0;                /* an update by hand: the count starts anew */
        }
        break;
    case TIM_CNT:
        t->reg[TIM_CNT] = val & 0xffff;
        break;
    default:
        t->reg[reg / 4] = val;
        break;
    }
    hz = n32_tim_hz(t);
    t->t0 = now - (hz > 0 ? (int64_t)(t->reg[TIM_CNT] * 1e9 / hz) : 0);
    n32_tim_arm(t);
}

/* ---- DMA1 ---- */

/*
 * The STM32F1's channels (control, count, peripheral and memory address a channel, from +0x08,
 * 0x14 apart), with Nations' request selection in a fifth word (+0x10 of the channel's) and a
 * register at +0xa8 that switches that selection on [Kalico's c5_eboard.c].  A request moves
 * one item between the two addresses, as wide as the channel says; at the end of the count the
 * channel's "complete" flag (and its global one) is set and, if asked for, its interrupt comes;
 * a circular channel starts again.
 *   Which channel serves which request: on the N32G455 the STM32F1's fixed table (TIM1's update
 * on channel 5, USART3 sending on 2 and receiving on 3, USART2 on 7 and 6) - the selection
 * codes Kalico writes name the same channels (0x18: TIM1's update on channel 5); on the
 * N32G430 the selection code alone (0x32: TIM8's update, Kalico's c5_levelboard.c).  Only
 * these requests are made here.
 */
static void n32_dma_irqs(N32 *n)
{
    int ch;

    for (ch = 0; ch < 8; ch++) {
        qemu_set_irq(n->dma_irq[ch], (n->dma_isr >> (4 * ch) & 0xe) & (n->dma[ch].ccr & 0xe));
    }
}

static void n32_dma_request(N32 *n, int req)
{
    static const unsigned width[4] = { 1, 2, 4, 4 };
    static const int g455_channel[] = { [REQ_TIM1_UP] = 5, [REQ_TIM8_UP] = 0, [REQ_USART2_TX] = 7,
                                        [REQ_USART2_RX] = 6, [REQ_USART3_TX] = 2, [REQ_USART3_RX] = 3 };
    int ch;

    for (ch = 0; ch < 8; ch++) {
        N32Dma *d = &n->dma[ch];
        bool to_periph = d->ccr & (1 << 4);
        unsigned pw = width[d->ccr >> 8 & 3], mw = width[d->ccr >> 10 & 3];
        uint32_t v = 0, done;
        bool mine = n->g430 ? req == REQ_TIM8_UP && (d->chsel & 0x3f) == 0x32 : g455_channel[req] == ch + 1;

        if (!(d->ccr & 1) || !mine || !d->cndtr) {
            continue;
        }
        done = d->count - d->cndtr;
        if (to_periph) {
            address_space_read(&n->as, d->cmar + ((d->ccr & (1 << 7)) ? done * mw : 0), MEMTXATTRS_UNSPECIFIED, &v, mw);
            address_space_write(&n->as, d->cpar + ((d->ccr & (1 << 6)) ? done * pw : 0), MEMTXATTRS_UNSPECIFIED, &v, pw);
        } else {
            address_space_read(&n->as, d->cpar + ((d->ccr & (1 << 6)) ? done * pw : 0), MEMTXATTRS_UNSPECIFIED, &v, pw);
            address_space_write(&n->as, d->cmar + ((d->ccr & (1 << 7)) ? done * mw : 0), MEMTXATTRS_UNSPECIFIED, &v, mw);
        }
        if (--d->cndtr == 0) {
            n->dma_isr |= 0x3 << (4 * ch);     /* complete, and the channel's global flag */
            if (d->ccr & (1 << 5)) {
                d->cndtr = d->count;
            }
        }
    }
    n32_dma_irqs(n);
}

static uint32_t n32_dma_read(N32 *n, unsigned reg)
{
    unsigned ch = (reg - 0x08) / 0x14, r = (reg - 0x08) % 0x14;

    if (reg == 0x00) {
        return n->dma_isr;
    }
    if (reg < 0x08 || ch >= 8) {
        return n->keep[(DMA1 + reg) / 4];
    }
    switch (r) {
    case 0x00: return n->dma[ch].ccr;
    case 0x04: return n->dma[ch].cndtr;
    case 0x08: return n->dma[ch].cpar;
    case 0x0c: return n->dma[ch].cmar;
    default:   return n->dma[ch].chsel;
    }
}

static void n32_uart_kick(N32Uart *u);

static void n32_dma_write(N32 *n, unsigned reg, uint32_t val)
{
    unsigned ch = (reg - 0x08) / 0x14, r = (reg - 0x08) % 0x14;

    if (reg == 0x04) {
        n->dma_isr &= ~val;                     /* flags are cleared by writing 1 */
    } else if (reg < 0x08 || ch >= 8) {
        n->keep[(DMA1 + reg) / 4] = val;
    } else {
        switch (r) {
        case 0x00: n->dma[ch].ccr = val; break;
        case 0x04: n->dma[ch].cndtr = n->dma[ch].count = val & 0xffff; break;
        case 0x08: n->dma[ch].cpar = val; break;
        case 0x0c: n->dma[ch].cmar = val; break;
        default:   n->dma[ch].chsel = val; break;
        }
    }
    n32_dma_irqs(n);
    if (r == 0x00 && !n->g430) {
        n32_uart_kick(&n->uart[0]);             /* a channel switched on: a USART that waits to send by it */
        n32_uart_kick(&n->uart[1]);
    }
}

/*
 * ---- USART2, USART3 ----
 * The STM32F1's (status, data, baud rate, three controls, guard time); the boards' stepper
 * driver (a TMC2209 on one wire) hangs on USART3 of the eBoard, sending on PB10: FlashForge's
 * firmware talks to it at start, a byte at a time, waiting for each to be sent; Kalico's from
 * its DMA channels 2 and 3, a timer's interrupt starting each request and the line going quiet
 * (IDLE) ending each answer [c5_eboard.c].  Here a byte written is sent at once (the
 * transmitter is empty and done again), handed to the board (GD32State.uart_out), and - in
 * half-duplex mode (CR3 bit 3), with the receiver on - comes back on the receiver, as on one
 * wire.  What the board answers comes in through n32_uart_in().  IDLE is set when nothing has
 * come for 100 us after something came; reading the status and then the data clears it.  With
 * DMA asked for (CR3 bits 7, 6), its channel sends everything it has at once and takes each
 * byte as it comes.  Baud rates are not looked at.
 */
#define US_IDLE     (1 << 4)
#define US_RXNE     (1 << 5)
#define US_TC       (1 << 6)
#define US_TXE      (1 << 7)

static void n32_uart_irq(N32Uart *u)
{
    qemu_set_irq(u->irq, (u->cr1 & (1 << 13)) && (u->sr & u->cr1 & (US_IDLE | US_RXNE | US_TC | US_TXE)));
}

static void n32_uart_take(N32Uart *u)
{
    /* the receiver's DMA channel takes what has come (it reads the data register: n32_uart_read()) */
    while (u->rx_len && (u->cr3 & (1 << 6))) {
        unsigned before = u->rx_len;

        n32_dma_request(u->n, u->number == 3 ? REQ_USART3_RX : REQ_USART2_RX);
        if (u->rx_len == before) {
            break;                              /* no channel ready for it */
        }
    }
}

static void n32_uart_got(N32Uart *u, uint8_t b)
{
    if (!(u->cr1 & (1 << 13)) || !(u->cr1 & (1 << 2))) {
        return;                                 /* not receiving */
    }
    if (u->rx_len < sizeof(u->rx)) {
        u->rx[(u->rx_head + u->rx_len++) % sizeof(u->rx)] = b;
    }
    u->sr |= US_RXNE;
    timer_mod(u->idle_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
    n32_uart_take(u);
    n32_uart_irq(u);
}

/* the wire quiet before a request: what the chip had not taken is gone (the Creator 5's
 * firmware re-arms its DMA read for each request [c5_eboard.c]; a reply it missed would
 * otherwise sit in the ring and put every frame after out of step) */
void n32_uart_clear(GD32State *s, int uart)
{
    N32Uart *u;

    if (!s->n32 || s->n32->g430 || (uart != 2 && uart != 3)) {
        return;
    }
    u = &s->n32->uart[uart - 2];
    u->rx_len = 0;
    u->sr &= ~US_RXNE;
}

void n32_uart_in(GD32State *s, int uart, const uint8_t *buf, int len)
{
    N32Uart *u;
    int i;

    if (!s->n32 || s->n32->g430 || (uart != 2 && uart != 3)) {
        return;
    }
    u = &s->n32->uart[uart - 2];
    for (i = 0; i < len; i++) {
        n32_uart_got(u, buf[i]);
    }
}

static void n32_uart_idle(void *opaque)
{
    N32Uart *u = opaque;

    u->sr |= US_IDLE;
    n32_uart_irq(u);
}

static void n32_uart_send(N32Uart *u, uint8_t b)
{
    GD32State *s = u->n->chip;

    if (!(u->cr1 & (1 << 13)) || !(u->cr1 & (1 << 3))) {
        return;
    }
    u->sr |= US_TXE | US_TC;
    if (u->cr3 & (1 << 3)) {
        n32_uart_got(u, b);                     /* one wire: the chip hears itself */
    }
    if (s->uart_out) {
        s->uart_out(s->board, u->number, b);
    }
    n32_uart_irq(u);
}

/* the sender's DMA channel gives everything it has */
static void n32_uart_kick(N32Uart *u)
{
    int req = u->number == 3 ? REQ_USART3_TX : REQ_USART2_TX, ch = u->number == 3 ? 1 : 6, guard;

    for (guard = 0; guard < 256 && (u->cr3 & (1 << 7)) && (u->n->dma[ch].ccr & 1) && u->n->dma[ch].cndtr; guard++) {
        n32_dma_request(u->n, req);
    }
}

static uint32_t n32_uart_read(N32Uart *u, unsigned reg)
{
    switch (reg) {
    case 0x00:
        return u->sr;
    case 0x04:
        {
            uint8_t b = u->rx_len ? u->rx[u->rx_head] : 0;

            if (u->rx_len) {
                u->rx_head = (u->rx_head + 1) % sizeof(u->rx);
                u->rx_len--;
            }
            u->sr &= ~(US_IDLE | (u->rx_len ? 0 : US_RXNE));
            n32_uart_irq(u);
            return b;
        }
    case 0x08: return u->brr;
    case 0x0c: return u->cr1;
    case 0x10: return u->cr2;
    case 0x14: return u->cr3;
    case 0x18: return u->gtpr;
    }
    return 0;
}

static void n32_uart_write(N32Uart *u, unsigned reg, uint32_t val)
{
    switch (reg) {
    case 0x00:
        u->sr &= val | ~(US_RXNE | US_TC);     /* these two are cleared by writing 0 */
        break;
    case 0x04:
        n32_uart_send(u, val);
        break;
    case 0x08: u->brr = val; break;
    case 0x0c: u->cr1 = val; break;
    case 0x10: u->cr2 = val; break;
    case 0x14:
        u->cr3 = val;
        n32_uart_take(u);
        n32_uart_kick(u);
        break;
    case 0x18: u->gtpr = val; break;
    }
    n32_uart_irq(u);
}

static void n32_uart_reset(N32Uart *u)
{
    u->sr = US_TXE | US_TC;
    u->cr1 = u->cr2 = u->cr3 = u->brr = u->gtpr = 0;
    u->rx_head = u->rx_len = 0;
    timer_del(u->idle_timer);
    n32_uart_irq(u);
}

/* ---- the N32G455's converters ---- */

#define ADC_STS     (0x00 / 4)
#define ADC_CTRL2   (0x08 / 4)
#define ADC_RSEQ3   (0x34 / 4)
#define ADC_DAT     (0x4c / 4)
#define ADC_CTRL3   (0x58 / 4)

/*
 * A conversion started by software (CTRL2: on, and bits 20 and 22, "external trigger" by
 * "software start") of the first input of the regular sequence (RSEQ3 bits 4-0) is done at
 * once: its result in DAT, "started" and "done" set in STS [Kalico's n32g45x_adc.c].  The
 * board is asked for converter u's input ch as 32 * u + ch (Kalico numbers the pins so too).
 * The calibration bit (CTRL2 bit 2) clears itself; "ready" (CTRL3 bit 5) is set while the
 * converter is on.
 */
static uint32_t n32_adc_read(N32 *n, int u, unsigned reg)
{
    uint32_t *a = n->adc[u];

    if (reg >= sizeof(n->adc[0])) {
        return 0;
    }
    if (reg / 4 == ADC_CTRL3) {
        return (a[ADC_CTRL3] & ~0x20) | ((a[ADC_CTRL2] & 1) ? 0x20 : 0);
    }
    return a[reg / 4];
}

static void n32_adc_write(N32 *n, int u, unsigned reg, uint32_t val)
{
    GD32State *s = n->chip;
    uint32_t *a = n->adc[u];

    if (reg >= sizeof(n->adc[0]) || reg / 4 == ADC_DAT) {
        return;
    }
    if (reg / 4 == ADC_CTRL2) {
        if ((val & 1) && (val & (1 << 22)) && (val & (1 << 20))) {
            unsigned ch = a[ADC_RSEQ3] & 0x1f;

            a[ADC_DAT] = s->adc_read ? MIN(s->adc_read(s->board, 32 * u + ch), 4095) : 0;
            a[ADC_STS] |= 1 << 4 | 1 << 1;
            qemu_log_mask(LOG_TRACE, "%s: ADC%d input %u: %u\n", n->g430 ? "n32g430" : "n32g455", u + 1, ch, a[ADC_DAT]);
        }
        val &= ~(1 << 22 | 1 << 2);             /* the start and the calibration clear themselves */
    }
    a[reg / 4] = val;
}

/* ---- the peripheral area ---- */

static void n32_told(N32 *n, hwaddr addr, bool write, uint32_t val)
{
    if (!n->told[addr / 4]) {
        n->told[addr / 4] = 1;
        qemu_log_mask(LOG_UNIMP, "%s: %s %08x (kept)%s%08x\n", n->g430 ? "n32g430" : "n32g455", write ? "write" : "read ",
                      (unsigned)(PERIPH_BASE + addr), write ? " = " : "", write ? val : 0);
    }
}

static int n32_gpio_port(N32 *n, unsigned page)
{
    unsigned base = n->g430 ? G430_GPIOA : G455_GPIOA;

    if (page >= base && page < base + 0x400 * n->chip->nport) {
        return (page - base) / 0x400;
    }
    return -1;
}

static int n32_tim_index(N32 *n, unsigned page)
{
    if (page == TIM1) {
        return 0;
    }
    if (page == TIM8) {
        return 7;
    }
    if (!n->g430 && page <= TIM2 + 0x1400) {
        return 1 + page / 0x400;
    }
    return -1;
}

static int n32_adc_index(N32 *n, unsigned page)
{
    if (n->g430) {
        return -1;
    }
    switch (page) {
    case ADC1: return 0;
    case ADC2: return 1;
    case ADC3: return 2;
    case ADC4: return 3;
    }
    return -1;
}

static uint64_t n32_read(void *opaque, hwaddr addr, unsigned size)
{
    N32 *n = opaque;
    GD32State *s = n->chip;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;
    uint32_t v = n->keep[addr / 4];
    int i;

    if ((i = n32_gpio_port(n, page)) >= 0) {
        if (n->g430) {
            /* speed, alternate functions and drive strength: kept (the E230's +0x2c is its toggle register) */
            return reg == 0x08 || reg == 0x20 || reg == 0x24 || reg == 0x2c ? v : gd32_gpio_e230_read(s, i, reg);
        }
        return reg < 0x18 ? gd32_gpio_f303_read(s, i, reg) : v;
    }
    if ((i = n32_tim_index(n, page)) >= 0) {
        return n32_tim_read(&n->tim[i], reg);
    }
    if ((i = n32_adc_index(n, page)) >= 0) {
        return n32_adc_read(n, i, reg);
    }
    switch (page) {
    case USART1:
        return gd32_usart_f303_read(s, reg);
    case USART2: case USART3:
        if (!n->g430) {
            return n32_uart_read(&n->uart[page == USART3], reg);
        }
        break;
    case DMA1:
        return n32_dma_read(n, reg);
    case RCC:
        switch (reg) {
        case 0x00:                              /* each oscillator and the PLL is stable when enabled */
            return (v & ~0x02020002) | ((v & 0x01010001) << 1);
        case 0x04:                              /* the system clock is the one chosen */
            return (v & ~0xc) | ((v & 3) << 2);
        case 0x20: case 0x24:                   /* the 32 kHz crystal (BDCTRL), the 40 kHz oscillator (CTRLSTS) */
            return (v & ~2) | ((v & 1) << 1);
        }
        return v;
    case IWDG:
        return reg == 0x0c ? 0 : v;             /* no update pending */
    case BKP:
        return reg == 0x04 ? n->bkp_dr1 : v;
    }
    n32_told(n, addr, false, 0);
    return v;
}

static void n32_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N32 *n = opaque;
    GD32State *s = n->chip;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;
    int i;

    if ((i = n32_gpio_port(n, page)) >= 0) {
        if (n->g430 ? (reg == 0x08 || reg == 0x20 || reg == 0x24 || reg == 0x2c) : reg >= 0x18) {
            n->keep[addr / 4] = val;
        } else if (n->g430) {
            gd32_gpio_e230_write(s, i, reg, val);
        } else {
            gd32_gpio_f303_write(s, i, reg, val);
        }
        return;
    }
    if ((i = n32_tim_index(n, page)) >= 0) {
        n32_tim_write(&n->tim[i], reg, val);
        return;
    }
    if ((i = n32_adc_index(n, page)) >= 0) {
        n32_adc_write(n, i, reg, val);
        return;
    }
    switch (page) {
    case USART1:
        gd32_usart_f303_write(s, reg, val);
        return;
    case USART2: case USART3:
        if (!n->g430) {
            n32_uart_write(&n->uart[page == USART3], reg, val);
            return;
        }
        break;
    case DMA1:
        n32_dma_write(n, reg, val);
        return;
    case BKP:
        if (reg == 0x04) {
            n->bkp_dr1 = val & 0xffff;
            n32_vectors(s);
            return;
        }
        break;
    case RCC: case IWDG:
        break;
    default:
        n32_told(n, addr, true, val);
        break;
    }
    n->keep[addr / 4] = val;
}

static const MemoryRegionOps n32_ops = {
    .read = n32_read, .write = n32_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

void n32_reset(GD32State *s)
{
    N32 *n = s->n32;
    int i;

    memset(n->keep, 0, sizeof(n->keep));
    n->keep[(RCC + 0x00) / 4] = 0x83;           /* the internal 8 MHz oscillator runs */
    n->keep[(RCC + 0x14) / 4] = 0x14;           /* SRAM and flash interface clocks (AHB enable's reset value) */
    for (i = 0; i < 8; i++) {
        memset(n->tim[i].reg, 0, sizeof(n->tim[i].reg));
        n->tim[i].reg[TIM_ARR] = 0xffff;
        n->tim[i].t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        n32_tim_arm(&n->tim[i]);
    }
    memset(n->dma, 0, sizeof(n->dma));
    n->dma_isr = 0;
    n32_dma_irqs(n);
    memset(n->adc, 0, sizeof(n->adc));
    n32_uart_reset(&n->uart[0]);
    n32_uart_reset(&n->uart[1]);
    /* (the backup domain, bkp_dr1, is not reset: it outlasts everything but a loss of power) */
    n->resident = n->stage && (n->g430 || n->bkp_dr1 != RESET_FLAG);
    timer_del(n->banner_timer);
    if (n->resident) {
        timer_mod(n->banner_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
    }
}

void n32_map(GD32State *s, Object *owner, const char *name)
{
    N32 *n = g_new0(N32, 1);
    bool g430 = s->family == GD32_N32G430;
    g_autofree char *n_flash = g_strdup_printf("%s.flash", name), *n_sram = g_strdup_printf("%s.sram", name);
    g_autofree char *n_sys = g_strdup_printf("%s.sysmem", name), *n_io = g_strdup_printf("%s.periph", name);
    g_autofree char *n_as = g_strdup_printf("%s.memory", name), *n_alias = g_strdup_printf("%s.flash.alias", name);
    uint8_t *sys;
    int i;

    s->n32 = n;
    n->chip = s;
    n->g430 = g430;
    /* N32G455REL7: 512 KiB of flash (the CCL7 has 256; the larger serves both), 144 KiB of RAM; N32G430F8: 64 and 16 */
    n->flash_size = g430 ? 64 * KiB : 512 * KiB;
    n->sram_size = g430 ? 16 * KiB : 144 * KiB;
    memory_region_init_rom(&s->flash, NULL, n_flash, n->flash_size, &error_fatal);
    memset(memory_region_get_ram_ptr(&s->flash), 0xff, n->flash_size);
    memory_region_add_subregion(&s->mem, FLASH_BASE, &s->flash);
    /* the flash is also at 0, where these chips boot from */
    memory_region_init_alias(&s->flash_alias, owner, n_alias, &s->flash, 0, n->flash_size);
    memory_region_add_subregion(&s->mem, 0, &s->flash_alias);
    memory_region_init_ram(&s->sram, NULL, n_sram, n->sram_size, &error_fatal);
    memory_region_add_subregion(&s->mem, SRAM_BASE, &s->sram);
    memory_region_init_io(&n->io, owner, &n32_ops, n, n_io, PERIPH_SIZE);
    memory_region_add_subregion(&s->mem, PERIPH_BASE, &n->io);
    /*
     * The chip's own words: its flash size (KiB) at 0x1ffff7e0 and its unique number, where an
     * STM32F1 has it (0x1ffff7e8: Kalico's chip id reads it there) and where Nations' SDK says
     * (UID 0x1ffff7f0); made from the chip's name, so that each board has its own.
     */
    memory_region_init_rom(&n->sysmem, NULL, n_sys, 0x1000, &error_fatal);
    memory_region_add_subregion(&s->mem, 0x1ffff000, &n->sysmem);
    sys = memory_region_get_ram_ptr(&n->sysmem);
    memset(sys, 0xff, 0x1000);
    stw_le_p(sys + 0x7e0, n->flash_size / KiB);
    for (i = 0; i < 12; i++) {
        sys[0x7e8 + i] = sys[0x7f0 + i] = 0x4e + i * 7 + (name[i % strlen(name)] & 0x1f);
    }
    address_space_init(&n->as, &s->mem, n_as);
    for (i = 0; i < 8; i++) {
        n->tim[i].n = n;
        n->tim[i].index = i;
        n->tim[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n32_tim_expired, &n->tim[i]);
    }
    n->banner_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n32_banner, s);
    for (i = 0; i < 2; i++) {
        n->uart[i].n = n;
        n->uart[i].number = 2 + i;
        n->uart[i].idle_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n32_uart_idle, &n->uart[i]);
    }
}

void n32_connect(GD32State *s)
{
    DeviceState *armv7m = DEVICE(&s->armv7m);
    N32 *n = s->n32;
    /* TIM1's and TIM8's update interrupts, TIM2 to TIM7's (N32G455, as in an STM32F1); the N32G430's are not known */
    static const int tim_irqn[8] = { 25, 28, 29, 30, 50, 54, 55, 44 };
    int i;

    for (i = 0; i < 8 && !n->g430; i++) {
        n->tim[i].irq = qdev_get_gpio_in(armv7m, tim_irqn[i]);
    }
    for (i = 0; i < 8; i++) {
        /* DMA1's channels: 11 to 17 (the N32G455's eighth is not wired here; the N32G430's first is 11 too) */
        n->dma_irq[i] = i < 7 ? qdev_get_gpio_in(armv7m, 11 + i) : NULL;
    }
    if (!n->g430) {
        n->uart[0].irq = qdev_get_gpio_in(armv7m, 38);     /* USART2, USART3 */
        n->uart[1].irq = qdev_get_gpio_in(armv7m, 39);
    }
    n32_vectors(s);
}
