/*
 * GigaDevice GD32H737 (Cortex-M7, 600 MHz), as far as Creality's Klipper firmware for the K3's
 * mainboard (mcu0_110_G41-...) uses it.  Here is what only this family has; the ports, the
 * USART, SysTick and the cycle counter are gd32f303.c's.
 *
 * Memory, as the firmware uses it: its start-up code runs from flash (the application at
 * 0x08003000, behind Creality's boot loader, which is not in the printer's image -
 * gd32_load_app() starts the application the way a boot loader does), copies everything else
 * to the fast RAM at address 0 (ITCM) and runs there; data and stack are in the RAM at
 * 0x24000000, the stack's top at 0x240b0000.
 *   Sizes: the firmware demands the option bytes' size codes 8 for both fast RAMs (below).
 * 64 KiB each is inferred: the code copied to 0 is 0xd984 bytes, and 0xb0000 of RAM at
 * 0x24000000 is what is left of 320 + 512 KiB when two times 64 are taken away.  The RAM at
 * 0x20000000 (DTCM) is referred to nowhere in the firmware.
 *
 * Clocks: the firmware turns on the crystal oscillator and PLL0 and waits for each to say it
 * is stable, then switches to the PLL and waits for that to show: every oscillator is stable
 * as soon as it is enabled, the clock chosen is the clock in use.  The processor runs at
 * 600 MHz, the timers count at 300 MHz, USART2's baud rate is divided from 150 MHz (what the
 * firmware's own arithmetic makes of the registers it wrote: it sets the divider 651 for
 * 230400).
 *
 * Option bytes: at start the firmware reads OBSTAT0_EFT and OBSTAT1_EFT and, unless the fast
 * RAMs' size codes are 8 and 8 and three bits (22-24: their error correction) are set,
 * programs them so and resets the chip - for ever if they do not stick.  They read as it
 * wants them; programming them works too.
 *
 * Converters: three.  Klipper's analogue inputs (thermistors) are single conversions started
 * by software, done at once: ADC2 gives 12 bits, ADC0 and ADC1 14, which the firmware shifts
 * down to 12.  The motor control's conversions (the K3's three axis motors are driven by this
 * chip itself, their coil currents measured 20000 times a second each) come at the times of
 * TIMER4's compare events - see "the motor control's samples" below.
 *
 * Everything the firmware writes and nothing here acts on reads back as written (the timers'
 * registers, SYSCFG, TRIGSEL, DMAMUX).  What it would touch outside the parts listed in
 * h7_pages[] is reported with -d unimp.
 *
 * Register layouts: GigaDevice's GD32H7xx firmware library as far as known, and the firmware
 * itself (addresses in brackets are of its code as it runs, at 0; ~/scribbler-work/src/
 * k3-controller.md has the study).  What is inferred from the firmware's use alone says so.
 *
 * The FlashForge Creator 5's mainboard (GD32H737VGT6; GD32State.h7_creator5) has the same chip
 * and the same kind of motor control, wired otherwise.  Its firmware - FlashForge's
 * mainBoardGD.hex and Kalico's build of it for OpenCreator (src/stm32/gd32h7*.c,
 * c5_mainboardgd.c there) - is linked at the start of the flash (no boot loader in front of it:
 * the chip's own ROM loader is entered from the printer's system with BOOT0), talks to the
 * printer on USART0 (PA9/PA10, interrupt 37) instead of USART2, waits for the 32 kHz oscillator
 * of the watchdog, and keeps a 32-bit time stamp of its motor control in TIMER22 (100 MHz).
 * Its motors and their samples: below.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "exec/cputlb.h"
#include "gd32h737.h"
#include <math.h>

#define FLASH_BASE      0x08000000
#define FLASH_SIZE      (1024 * KiB)        /* the "G" of GD32H737xG */
#define ITCM_SIZE       (64 * KiB)
#define DTCM_BASE       0x20000000
#define DTCM_SIZE       (64 * KiB)
#define AXI_BASE        0x24000000
#define AXI_SIZE        0x000b0000

#define APB_BASE        0x40000000          /* APB1, APB2, AHB1: timers, USART2, converters, TRIGSEL, DMA */
#define APB_SIZE        0x00030000
#define FMC_BASE        0x52002000
#define AHB4_BASE       0x58000000          /* SYSCFG, the ports, RCU */
#define AHB4_SIZE       0x00028000

#define USART2          0x04800
#define USART0          0x11000             /* the Creator 5's */
#define ADC0            0x12400
#define TRIGSEL         0x18400
#define DMA0            0x20000
#define DMAMUX          0x20800
#define SYSCFG          0x00400
#define GPIOA           0x20000             /* a port every 0x400: A to K, J the tenth */
#define RCU             0x24400

#define ADC0_1_IRQ      18
#define DMA0_CH1_IRQ    12
#define DMA0_CH0_IRQ    11
#define DMA1_CH0_IRQ    56

/* the timers the firmware's library knows; those marked count 32 bits */
enum { T0, T1, T2, T3, T4, T5, T6, T7, T14, T15, T16, T22, T23, T30, T31, T40, T41, T42, T43, T44, T50, T51, NTIMER };
static const struct {
    uint32_t page;
    bool wide;
} h7_timer_at[NTIMER] = {
    [T0] = { 0x10000 }, [T1] = { 0x00000, true }, [T2] = { 0x00400 }, [T3] = { 0x00800 }, [T4] = { 0x00c00, true },
    [T5] = { 0x01000 }, [T6] = { 0x01400 }, [T7] = { 0x10400 }, [T14] = { 0x14000 }, [T15] = { 0x14400 },
    [T16] = { 0x14800 }, [T22] = { 0x0e000, true }, [T23] = { 0x0e400, true }, [T30] = { 0x0e800 }, [T31] = { 0x0ec00 },
    [T40] = { 0x1d000 }, [T41] = { 0x1d400 }, [T42] = { 0x1d800 }, [T43] = { 0x1dc00 }, [T44] = { 0x1f000 },
    [T50] = { 0x0f000, true }, [T51] = { 0x0f400, true },
};

#define TIMER_CTL0      (0x00 / 4)
#define TIMER_SWEVG     (0x14 / 4)
#define TIMER_CNT       (0x24 / 4)
#define TIMER_PSC       (0x28 / 4)
#define TIMER_CAR       (0x2c / 4)
#define TIMER_CH0CV     (0x34 / 4)

typedef struct H7Timer {
    uint32_t reg[0x100 / 4];
    uint64_t since;                 /* when reg[TIMER_CNT] was the count, in ticks of the timers' clock */
} H7Timer;

#define ADC_STAT        (0x00 / 4)
#define ADC_CTL0        (0x04 / 4)
#define ADC_CTL1        (0x08 / 4)
#define ADC_RSQ8        (0x44 / 4)      /* the first input of the "routine" sequence, bits 4-0 */
#define ADC_IDATA0      (0x54 / 4)
#define ADC_RDATA       (0x64 / 4)
#define ADC_STRC        (1 << 4)        /* a routine conversion was started */
#define ADC_EOIC        (1 << 2)        /* the "inserted" group is converted */
#define ADC_EOC         (1 << 1)        /* a routine conversion is done */
#define ADC_EOICIE      (1 << 7)        /* CTL0: an interrupt for EOIC */
#define ADC_EOCIE       (1 << 5)

#define DMA_INTF0       (0x00 / 4)
#define DMA_INTC0       (0x08 / 4)
#define DMA_CH1CTL      (0x28 / 4)
#define DMA_CH1M0ADDR   (0x34 / 4)
#define DMA_CH1_FLAGS   (1 << 6 | 1 << 8 | 1 << 9 | 1 << 10 | 1 << 11)
#define DMA_CH1_FTF     (1 << 11)       /* channel 1: the transfer is complete */
#define DMA_CH0CTL      (0x10 / 4)
#define DMA_CH0CNT      (0x14 / 4)
#define DMA_CH0M0ADDR   (0x1c / 4)
#define DMA_CH0_FTF     (1 << 5)

#define FMC_OBKEY       (0x08 / 4)
#define FMC_STAT        (0x10 / 4)
#define FMC_OBCTL       (0x18 / 4)
#define FMC_OBSTAT0_EFT (0x1c / 4)
#define FMC_OBSTAT0_MDF (0x20 / 4)
#define FMC_OBSTAT1_EFT (0x50 / 4)
#define FMC_OBSTAT1_MDF (0x54 / 4)

#define MPU_REGIONS     16

enum { PAGE_NONE, PAGE_TIMER, PAGE_USART, PAGE_ADC, PAGE_KEEP_TRIGSEL, PAGE_DMA, PAGE_KEEP_DMAMUX };

struct GD32H7 {
    GD32State *chip;
    MemoryRegion itcm, itcm_alias, dtcm, axi, io_apb, io_fmc, io_ahb4, io_mpu, io_demcr;
    uint32_t mpu_ctrl, mpu_rnr, mpu_rbar[MPU_REGIONS], mpu_rasr[MPU_REGIONS], demcr;
    AddressSpace as;
    uint8_t page_kind[APB_SIZE / 0x400], page_index[APB_SIZE / 0x400];

    uint32_t rcu[0x400 / 4], syscfg[0x400 / 4], fmc[0x100 / 4];
    uint32_t trigsel[0x400 / 4], dmamux[0x400 / 4];
    uint32_t gpio_keep[GD32_PORTS][3];  /* speed and the two alternate function registers: kept, nothing more */
    int fmc_keys;
    H7Timer timer[NTIMER];
    uint32_t adc[3][0x400 / 4];
    uint32_t dma[2][0x100 / 4];
    qemu_irq adc01_irq, dma0_ch0_irq, dma0_ch1_irq, dma1_ch0_irq;

    /* the edges of a signal on TIMER1's capture input, counted by DMA1: see h7_capture_start() */
    QEMUTimer *capture_timer;
    double capture_period;          /* of the signal, in the timer's ticks */
    uint32_t capture_from;          /* the timer's count at the first edge */

    /* the motor control's samples */
    QEMUTimer *sample_timer;
    uint64_t sample_from;           /* the CPU cycle TIMER2 was started at */
    uint64_t sample_at[4];          /* the CPU cycle of each event's next turn */
    const struct H7Sample *sample;  /* the board's routes (k3_samples, c5_samples), and how many */
    int nsample;
    const int *motor_timer;         /* each motor's timer (k3_motor_timer, c5_motor_timer) */
    uint64_t samples;               /* how many there were (for whoever measures) */
    bool sample_exact;              /* each at its own moment, not the three of a period together */
};

/* ---- timers ---- */

/* the timers count the 300 MHz of their bus */
static uint64_t h7_ticks(GD32H7 *h)
{
    return gd32_cycles(h->chip) / 2;
}

static uint32_t h7_timer_count(GD32H7 *h, int n)
{
    H7Timer *t = &h->timer[n];
    uint64_t v = t->reg[TIMER_CNT], top = (uint64_t)t->reg[TIMER_CAR] + 1;

    if (t->reg[TIMER_CTL0] & 1) {
        v += (h7_ticks(h) - t->since) / ((uint64_t)(t->reg[TIMER_PSC] & 0xffff) + 1);
    }
    /* counted up and round; the motor timers count up and down, and nothing reads their counts */
    return v % top;
}

static void h7_timer_sync(GD32H7 *h, int n)
{
    h->timer[n].reg[TIMER_CNT] = h7_timer_count(h, n);
    h->timer[n].since = h7_ticks(h);
}

static void h7_timer_reset(GD32H7 *h, int n)
{
    memset(h->timer[n].reg, 0, sizeof(h->timer[n].reg));
    h->timer[n].reg[TIMER_CAR] = h7_timer_at[n].wide ? 0xffffffff : 0xffff;
}

static void h7_sample_arm(GD32H7 *h);

static uint32_t h7_timer_read(GD32H7 *h, int n, unsigned reg)
{
    switch (reg / 4) {
    case TIMER_CNT:
        return h7_timer_count(h, n);
    case TIMER_SWEVG:
        return 0;
    }
    return reg < 0x100 ? h->timer[n].reg[reg / 4] : 0;
}

static void h7_timer_write(GD32H7 *h, int n, unsigned reg, uint32_t val)
{
    H7Timer *t = &h->timer[n];
    bool ran = t->reg[TIMER_CTL0] & 1;

    if (reg >= 0x100) {
        return;
    }
    h7_timer_sync(h, n);
    if (reg / 4 == TIMER_SWEVG) {
        if (val & 1) {              /* "update": the count starts over */
            t->reg[TIMER_CNT] = 0;
        }
        return;
    }
    t->reg[reg / 4] = val;
    if (n == T2 && reg / 4 == TIMER_CTL0 && !ran && (val & 1)) {
        h->sample_from = gd32_cycles(h->chip);
    }
    if (n == T2 || n == T4) {
        h7_sample_arm(h);
    }
}

/* ---- converters ---- */

static void h7_adc_irq(GD32H7 *h)
{
    bool on = false;
    int u;

    for (u = 0; u < 2; u++) {       /* ADC0 and ADC1 share the line; ADC2's is not used */
        uint32_t stat = h->adc[u][ADC_STAT], ctl0 = h->adc[u][ADC_CTL0];

        on |= ((stat & ADC_EOIC) && (ctl0 & ADC_EOICIE)) || ((stat & ADC_EOC) && (ctl0 & ADC_EOCIE));
    }
    qemu_set_irq(h->adc01_irq, on);
}

static uint32_t h7_adc_read(GD32H7 *h, int u, unsigned reg)
{
    uint32_t v = h->adc[u][reg / 4];

    if (reg / 4 == ADC_RDATA && (h->adc[u][ADC_STAT] & ADC_EOC)) {
        h->adc[u][ADC_STAT] &= ~ADC_EOC;        /* reading the result takes "done" away */
        h7_adc_irq(h);
    }
    return v;
}

static void h7_adc_write(GD32H7 *h, int u, unsigned reg, uint32_t val)
{
    GD32State *s = h->chip;

    switch (reg / 4) {
    case ADC_STAT:
        h->adc[u][ADC_STAT] &= val;             /* a flag is cleared by writing 0 to it */
        h7_adc_irq(h);
        return;
    case ADC_CTL1:
        if (val & (1u << 30)) {
            /*
             * Software starts a conversion of the routine sequence's first input [0x3508,
             * 0x35c2]: done at once.  The board gives 12 bits; ADC0 and ADC1 convert to 14,
             * which the firmware shifts down by two [0x357a], ADC2 to 12.
             */
            unsigned ch = h->adc[u][ADC_RSQ8] & 0x1f;
            unsigned v = s->adc_read ? MIN(s->adc_read(s->board, GD32H737_ADC(u, ch)), 4095) : 0;

            h->adc[u][ADC_RDATA] = u == 2 ? v : v << 2;
            h->adc[u][ADC_STAT] |= ADC_STRC | ADC_EOC;
        }
        /* the start bit and both calibration bits (3, 2: the firmware waits for each to read 0 [0x2f08]) clear themselves */
        val &= ~(1u << 30 | 1 << 3 | 1 << 2);
        break;
    case ADC_RDATA: case ADC_IDATA0 ... ADC_IDATA0 + 3:
        return;                                 /* results: not written */
    }
    h->adc[u][reg / 4] = val;
    h7_adc_irq(h);
}

/* ---- DMA ---- */

static void h7_dma_irq(GD32H7 *h)
{
    qemu_set_irq(h->dma0_ch0_irq, (h->dma[0][DMA_INTF0] & DMA_CH0_FTF) && (h->dma[0][DMA_CH0CTL] & (1 << 4)));
    qemu_set_irq(h->dma0_ch1_irq, (h->dma[0][DMA_INTF0] & DMA_CH1_FTF) && (h->dma[0][DMA_CH1CTL] & (1 << 4)));
    qemu_set_irq(h->dma1_ch0_irq, (h->dma[1][DMA_INTF0] & DMA_CH0_FTF) && (h->dma[1][DMA_CH0CTL] & (1 << 4)));
}

/*
 * ---- a frequency on TIMER1's capture input ----
 * The K3 measures an oscillator's frequency (the eddy-current sensor that finds its nozzles:
 * the oscillator's coil is under the nozzle) with TIMER1 and DMA1's channel 0 [0x7614, 0x6538,
 * 0x1d4c, 0x990e in the mainboard's firmware]: TIMER1 counts freely to 0xffff at its 300 MHz
 * and latches the count at every edge of the signal on PA15 (channel 0), each latch is carried
 * by the DMA channel into a buffer, and when 103 are there the channel's interrupt (56) comes.
 * The firmware starts such a burst every measuring period - the channel's count to 103, the
 * channel on, the timer on - takes the 100 periods between the third and the last latch
 * (20000 to 30000 ticks or it does not believe them: 1.0 to 1.5 MHz) and stops the channel.
 * Here: the board says what frequency is on the pin (GD32State.capture_hz; nothing: no edges,
 * no interrupt); the latches are written all at once when the last of them is due.  The
 * signal's edges themselves, a million a second, are not made.
 */
static void h7_capture_start(GD32H7 *h)
{
    GD32State *s = h->chip;
    uint32_t *dma = h->dma[1];
    double hz = s->capture_hz ? s->capture_hz(s->board, GD32_PIN('A', 15)) : 0;

    timer_del(h->capture_timer);
    if (!(dma[DMA_CH0CTL] & 1) || !(dma[DMA_CH0CNT] & 0xffff) || hz <= 0) {
        return;
    }
    h->capture_period = s->hz / 2 / hz;
    h->capture_from = h7_timer_count(h, T1);
    timer_mod(h->capture_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)((dma[DMA_CH0CNT] & 0xffff) * 1e9 / hz));
}

static void h7_capture_done(void *opaque)
{
    GD32H7 *h = opaque;
    uint32_t *dma = h->dma[1];
    unsigned n = dma[DMA_CH0CNT] & 0xffff, wide = dma[DMA_CH0CTL] >> 13 & 3, i;

    if (!(dma[DMA_CH0CTL] & 1) || !n) {
        return;
    }
    for (i = 0; i < n; i++) {
        /* (the buffer's items: as wide as the channel's "memory width" says, 16 bits as the firmware sets it) */
        uint32_t v = (uint32_t)(h->capture_from + (i + 1) * h->capture_period) & 0xffff;

        if (wide == 2) {
            v = cpu_to_le32(v);
            address_space_write(&h->as, dma[DMA_CH0M0ADDR] + 4 * i, MEMTXATTRS_UNSPECIFIED, &v, 4);
        } else {
            uint16_t v16 = cpu_to_le16(v);

            address_space_write(&h->as, dma[DMA_CH0M0ADDR] + 2 * i, MEMTXATTRS_UNSPECIFIED, &v16, 2);
        }
    }
    dma[DMA_CH0CNT] = 0;
    dma[DMA_INTF0] |= DMA_CH0_FTF;
    h7_dma_irq(h);
}

static uint32_t h7_dma_read(GD32H7 *h, int u, unsigned reg)
{
    if (reg >= 0x100 || reg == 0x08 || reg == 0x0c) {
        return 0;                               /* the registers that clear flags read 0 */
    }
    return h->dma[u][reg / 4];
}

static void h7_dma_write(GD32H7 *h, int u, unsigned reg, uint32_t val)
{
    if (reg >= 0x100) {
        return;
    }
    switch (reg) {
    case 0x00: case 0x04:
        return;                                 /* flags: not written */
    case 0x08: case 0x0c:
        h->dma[u][(reg - 0x08) / 4] &= ~val;
        break;
    default:
        {
            bool was = h->dma[u][DMA_CH0CTL] & 1;

            h->dma[u][reg / 4] = val;
            if (u == 1 && reg == 0x10 && !was && (val & 1)) {
                h7_capture_start(h);
            }
        }
        break;
    }
    h7_dma_irq(h);
}

/*
 * ---- the motor control's samples ----
 * The K3's X, Y and Z motors have no driver chips: this chip switches their coils from three
 * timers' outputs and measures two coil currents a motor, each motor 20000 times a second,
 * and each such pair of measurements runs one step of the firmware's current control, in an
 * interrupt.  The firmware sets it up when Klipper configures the motors ("config_mclib"
 * [0x7ad8, 0x7bec-0x8654]):
 *   TIMER2 is the master of it all (period 15000 ticks, 50 us); its three compare outputs
 *   restart the motors' timers a quarter period apart; it is started last [0x863e].
 *   TIMER4 has the same period and three compare values: 1120, 7500 + 1120, 11250 + 1120.
 *   TRIGSEL routes its compare events to the converters [0x8038-0x8064]:
 *     TIMER4 channel 0 -> ADC1's inserted group: Z's currents (the firmware's motor "C")
 *     TIMER4 channel 2 -> ADC0's inserted group: the motor "B" (Klipper's stepper_x)
 *     TIMER4 channel 3 -> ADC1's routine group, two inputs, carried by DMA0's channel 1 into
 *                         two words of memory: the motor "A" (Klipper's stepper_y)
 *   An inserted group done raises the converters' interrupt (18), the DMA transfer done the
 *   DMA channel's (12).
 * So, from the moment TIMER2 is started: three events every period of TIMER4, at its three
 * compare values, each handing the firmware a pair of currents.  (That TIMER4 counts in step
 * with TIMER2 from TIMER2's start is taken from how the firmware sets the two up - TIMER4 is
 * made a slave like the motors' timers, and never started by itself; its trigger's route was
 * not read out of SYSCFG.  The routes are those the firmware sets, fixed here: TRIGSEL's
 * registers are kept and not interpreted.)
 *
 * Together, not one by one: an emulator's timer event costs about 10 us of the host's time
 * whatever it does (measured: 60000 of them a second, with nothing done in them, took 0.6 of a
 * host processor beside the 0.43 the idle firmware takes), and with the firmware's work in
 * the three interrupts on top the chip's clock fell to 0.61 of real time with all three
 * motors on.  So the three samples of a period are handed over at one moment, that of the
 * period's last (TIMER4's channel 3): one event in 50 us, and the converters' interrupt
 * serves two motors in one go, as the firmware's handler is written to [0x17d0].  A motor's
 * control step then runs up to 37.5 us after its currents were taken instead of at once; the
 * firmware has no way of telling (it reads no timer against the samples), but the angle it
 * interpolates between two steps is that much further on.  SCRIBBLER_H737_SAMPLES=exact in the
 * environment gives each sample its own moment, for a host that can afford it.
 *
 * The currents: the board's (GD32State.motor_sense: the simulated motor's two coils), asked
 * at every sample with the voltages the firmware had on the coils since the sample before -
 * h7_coil_volts() reads them out of the motor's timer.  A board that has no motor there: the
 * middle of the converter's range, 8192 of 14 bits, which is "no current" to the firmware (it
 * measures its zero level from the first 2000 samples of each motor [0xe08]).
 *
 * The Creator 5 (FlashForge's mainBoardGD and Kalico's c5_mainboardgd.c, which says it does
 * what FlashForge's does): TIMER2 and TIMER4 with the same period, TIMER2's compare values
 * 1000, 4750, 8500, 12250 restarting the motors' timers (TIMER7, TIMER3, TIMER1, TIMER0),
 * TIMER4's 1120, 4870, 8620, 12370 the converters (Kalico's setup_timer_routing()):
 *   TIMER4 channel 0 -> ADC1's routine group, by DMA0's channel 1: Z (its step "pin" PJ8)
 *   TIMER4 channel 1 -> ADC1's inserted group: nothing the firmware uses (it clears the flag)
 *   TIMER4 channel 2 -> ADC0's routine group, by DMA0's channel 0: the motor of PJ0 (TIMER7)
 *   TIMER4 channel 3 -> ADC0's inserted group: the motor of PJ4 (TIMER3)
 * DMA0's channel 0 has interrupt 11.  Klipper's [stepper_x] steps PJ4 and [stepper_y] PJ0
 * there (a CoreXY's belts); the motors are numbered by their step "pins" as on the K3.
 */
typedef struct H7Sample {
    int channel;                    /* TIMER4's compare channel that triggers it */
    int adc;                        /* the converter */
    bool inserted;                  /* its inserted group; else its routine group, carried by DMA0's channel `dma` */
    int dma;
    int motor;                      /* whose currents (-1: none - "no current", 8192) */
} H7Sample;

static const H7Sample k3_samples[] = {
    { 0, 1, true, -1, 2 }, { 2, 0, true, -1, 1 }, { 3, 1, false, 1, 0 },
};
static const H7Sample c5_samples[] = {
    { 0, 1, false, 1, 2 }, { 1, 1, true, -1, -1 }, { 2, 0, false, 0, 0 }, { 3, 0, true, -1, 1 },
};
/* the motors (their step "pins" PJ0, PJ4, PJ8): each one's timer */
static const int k3_motor_timer[3] = { T0, T7, T3 };
static const int c5_motor_timer[3] = { T7, T3, T1 };

static uint64_t h7_sample_period(GD32H7 *h);

#define TIMER_CHCTL2    (0x20 / 4)
#define TIMER_CH0COMV   (0x64 / 4)      /* CH0COMV_ADD ..: a channel's second compare value ("composite PWM") */
#define MOTOR_BUS_VOLTS 24.0            /* what the bridges switch; a constant in the firmware too [0xbf8: 1/24] */

/*
 * The voltage across a motor's two coils, as the firmware set it [0xb0c, 0xb74, 0xbdc].  A coil
 * hangs between two half-bridges, each a timer channel (the first coil on channels 0 and 1,
 * the second on 2 and 3); the timer counts up and down to P = CAR.  The firmware writes one
 * channel of a pair as the "main" one - CV = (1 - s0) * P (3 at least), COMV_ADD = P + 1 - and
 * the other as the "small" one: CV = 0, COMV_ADD = P + 1 for nothing, or CV = 1, COMV_ADD =
 * s1 * P (that is how it keeps a pulse of 4 % of the period at least, to measure the current
 * in: main 4 %, small 4 % less what is wanted).  So a channel is high for the share
 *     COMV_ADD > P:  1 - CV / P, and nothing when CV is 0          (the main one, or "nothing")
 *     else:          COMV_ADD / P                                   (the small one)
 * of the period, and the coil sees 24 V times (the pair's second channel's share less the
 * first's): positive when the main channel is the second [the sign byte the firmware keeps for
 * the current's sign says the same, 0xe9c].  This is read off the firmware's own arithmetic;
 * the wave form itself (GigaDevice's "composite PWM mode") was not checked against the chip's
 * manual.  Check point, measured on this model: holding at 1.4 A, the first coil's channel 0
 * and the second's channel 3 have CV = 7134 of 7500: 1.17 V = 1.4 A * 1.18 ohm * cos 45.
 * Channels switched off (CHCTL2: the enable "pin" does that): the coil is not driven.
 */
static bool h7_coil_volts(GD32H7 *h, int motor, double volts[2])
{
    const uint32_t *r = h->timer[h->motor_timer[motor]].reg;
    double p = r[TIMER_CAR], share[4];
    int ch;

    volts[0] = volts[1] = 0;
    if (p < 1 || (r[TIMER_CHCTL2] & 0x1111) != 0x1111) {
        return false;
    }
    for (ch = 0; ch < 4; ch++) {
        uint32_t cv = r[TIMER_CH0CV + ch], add = r[TIMER_CH0COMV + ch];

        share[ch] = add > p ? (cv ? 1 - cv / p : 0) : add / p;
        share[ch] = MAX(0, MIN(1, share[ch]));
    }
    volts[0] = MOTOR_BUS_VOLTS * (share[1] - share[0]);
    volts[1] = MOTOR_BUS_VOLTS * (share[3] - share[2]);
    return true;
}

static void h7_motor_currents(GD32H7 *h, int motor, uint32_t v[2])
{
    GD32State *s = h->chip;
    double volts[2], sense[2];
    int i;

    v[0] = v[1] = 8192;
    if (!s->motor_sense || motor < 0) {
        return;
    }
    s->motor_sense(s->board, motor, h7_coil_volts(h, motor, volts), volts, h7_sample_period(h) / (double)s->hz, sense);
    for (i = 0; i < 2; i++) {
        /* 14 bits of 3.3 V */
        v[i] = MAX(0, MIN(16383, lrint(sense[i] / 3.3 * 16384)));
    }
}

static uint64_t h7_sample_period(GD32H7 *h)
{
    H7Timer *t = &h->timer[T4];

    return ((uint64_t)t->reg[TIMER_CAR] + 1) * ((t->reg[TIMER_PSC] & 0xffff) + 1) * 2;      /* in CPU cycles */
}

static bool h7_sampling(GD32H7 *h)
{
    /* TIMER2 runs, and TIMER4 has been given a period (at reset it has the longest there is) */
    return (h->timer[T2].reg[TIMER_CTL0] & 1) && h->timer[T4].reg[TIMER_CAR] != 0xffffffff;
}

static void h7_sample_arm(GD32H7 *h)
{
    H7Timer *t = &h->timer[T4];
    uint64_t now = gd32_cycles(h->chip), period = h7_sample_period(h), next = UINT64_MAX;
    int i;

    if (!h7_sampling(h)) {
        timer_del(h->sample_timer);
        return;
    }
    for (i = 0; i < h->nsample; i++) {
        uint64_t at = h->sample_from + (uint64_t)t->reg[TIMER_CH0CV + h->sample[i].channel] * ((t->reg[TIMER_PSC] & 0xffff) + 1) * 2;

        if (at <= now) {
            at += ((now - at) / period + 1) * period;
        }
        h->sample_at[i] = at;
        next = MIN(next, at);
    }
    if (!h->sample_exact) {
        /* all at the time of the last of them in a period */
        uint64_t last = 0;

        for (i = 0; i < h->nsample; i++) {
            last = MAX(last, h->sample_at[i]);
        }
        for (i = 0; i < h->nsample; i++) {
            /* (each within a period before the last: the compare values are below the period) */
            h->sample_at[i] = last;
        }
        next = last;
    }
    timer_mod(h->sample_timer, muldiv64_round_up(next, NANOSECONDS_PER_SECOND, h->chip->hz));
}

static void h7_sample(GD32H7 *h, int event)
{
    const H7Sample *e = &h->sample[event];
    uint32_t v[2], *adc = h->adc[e->adc], *dma = h->dma[0];
    unsigned ctl = (0x10 + 0x18 * e->dma) / 4, m0 = (0x1c + 0x18 * e->dma) / 4;

    h7_motor_currents(h, e->motor, v);
    if (e->inserted) {
        /* the converter is on and its inserted group waits for a trigger's edge (CTL1 bits 21-20) */
        if (!(adc[ADC_CTL1] & 1) || !(adc[ADC_CTL1] & (3 << 20))) {
            return;
        }
        adc[ADC_IDATA0] = v[0];
        adc[ADC_IDATA0 + 1] = v[1];
        adc[ADC_STAT] |= ADC_EOIC | 1 << 3;
        h7_adc_irq(h);
    } else {
        /* likewise the routine group (CTL1 bits 29-28), with DMA (bit 8), and the channel enabled */
        if (!(adc[ADC_CTL1] & 1) || !(adc[ADC_CTL1] & (3 << 28)) || !(adc[ADC_CTL1] & (1 << 8)) || !(dma[ctl] & 1)) {
            return;
        }
        v[0] = cpu_to_le32(v[0]);
        v[1] = cpu_to_le32(v[1]);
        address_space_write(&h->as, dma[m0], MEMTXATTRS_UNSPECIFIED, v, sizeof(uint32_t) * 2);
        /* the channel's "complete" and "half complete" (channel 0: bits 5, 4; channel 1: 11, 10) */
        dma[DMA_INTF0] |= (DMA_CH0_FTF | DMA_CH0_FTF >> 1) << (6 * e->dma);
        h7_dma_irq(h);
    }
    h->samples++;
}

static void h7_sample_timer(void *opaque)
{
    GD32H7 *h = opaque;
    uint64_t now = gd32_cycles(h->chip), period = h7_sample_period(h), next = UINT64_MAX;
    int i;

    if (!h7_sampling(h)) {
        return;
    }
    for (i = 0; i < h->nsample; i++) {
        if (h->sample_at[i] <= now) {
            h7_sample(h, i);
            /* one that is late by more than a period is not made up for */
            h->sample_at[i] += ((now - h->sample_at[i]) / period + 1) * period;
        }
        next = MIN(next, h->sample_at[i]);
    }
    timer_mod(h->sample_timer, muldiv64_round_up(next, NANOSECONDS_PER_SECOND, h->chip->hz));
}

/* ---- the peripherals at 0x40000000 ---- */

static uint64_t h7_apb_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32H7 *h = opaque;
    unsigned page = addr / 0x400, reg = addr & 0x3fc, n = h->page_index[page];

    switch (h->page_kind[page]) {
    case PAGE_TIMER:
        return h7_timer_read(h, n, reg);
    case PAGE_USART:
        return gd32_usart_e230_read(h->chip, reg);
    case PAGE_ADC:
        return h7_adc_read(h, n, reg);
    case PAGE_KEEP_TRIGSEL:
        return h->trigsel[reg / 4];
    case PAGE_DMA:
        return h7_dma_read(h, n, reg);
    case PAGE_KEEP_DMAMUX:
        return h->dmamux[reg / 4];
    }
    qemu_log_mask(LOG_UNIMP, "gd32h737: read  %08x\n", (unsigned)(APB_BASE + addr));
    return 0;
}

static void h7_apb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32H7 *h = opaque;
    unsigned page = addr / 0x400, reg = addr & 0x3fc, n = h->page_index[page];

    switch (h->page_kind[page]) {
    case PAGE_TIMER:
        h7_timer_write(h, n, reg, val);
        return;
    case PAGE_USART:
        gd32_usart_e230_write(h->chip, reg, val);
        return;
    case PAGE_ADC:
        h7_adc_write(h, n, reg, val);
        return;
    case PAGE_KEEP_TRIGSEL:
        h->trigsel[reg / 4] = val;
        return;
    case PAGE_DMA:
        h7_dma_write(h, n, reg, val);
        return;
    case PAGE_KEEP_DMAMUX:
        h->dmamux[reg / 4] = val;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "gd32h737: write %08x = %08x\n", (unsigned)(APB_BASE + addr), (unsigned)val);
}

static const MemoryRegionOps h7_apb_ops = {
    .read = h7_apb_read, .write = h7_apb_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

/* ---- flash control: the option bytes ---- */

static uint64_t h7_fmc_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32H7 *h = opaque;

    if (addr >= 0x100) {
        qemu_log_mask(LOG_UNIMP, "gd32h737: read  %08x\n", (unsigned)(FMC_BASE + addr));
        return 0;
    }
    return h->fmc[addr / 4];
}

static void h7_fmc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32H7 *h = opaque;

    switch (addr / 4) {
    case FMC_OBKEY:
        /* the two keys in a row take the option bytes' lock off (OBCTL bit 0) [0x08003446] */
        if (val == 0x08192a3b) {
            h->fmc_keys = 1;
        } else {
            if (val == 0x4c5d6e7f && h->fmc_keys == 1) {
                h->fmc[FMC_OBCTL] &= ~1;
            }
            h->fmc_keys = 0;
        }
        return;
    case FMC_OBCTL:
        if ((val & 2) && !(h->fmc[FMC_OBCTL] & 1)) {
            /* "start": what was written to the registers "to be modified" is in effect */
            h->fmc[FMC_OBSTAT0_EFT] = h->fmc[FMC_OBSTAT0_MDF];
            h->fmc[FMC_OBSTAT1_EFT] = h->fmc[FMC_OBSTAT1_MDF];
        }
        h->fmc[FMC_OBCTL] = (h->fmc[FMC_OBCTL] & 1) | (val & 1);       /* the lock can be put on, not taken off, here */
        return;
    case FMC_OBSTAT0_MDF: case FMC_OBSTAT1_MDF:
        if (!(h->fmc[FMC_OBCTL] & 1)) {
            h->fmc[addr / 4] = val;
        }
        return;
    case FMC_STAT:
        return;                                 /* never busy, no errors */
    }
    qemu_log_mask(LOG_UNIMP, "gd32h737: write %08x = %08x\n", (unsigned)(FMC_BASE + addr), (unsigned)val);
}

static const MemoryRegionOps h7_fmc_ops = {
    .read = h7_fmc_read, .write = h7_fmc_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

/* ---- SYSCFG, the ports, RCU ---- */

static void h7_usart_reset(GD32State *s)
{
    uint32_t stat = s->us_stat;

    /* through the registers' own code, so that the interrupt line follows */
    gd32_usart_e230_write(s, 0x00, 0);
    gd32_usart_e230_write(s, 0x04, 0);
    gd32_usart_e230_write(s, 0x08, 0);
    gd32_usart_e230_write(s, 0x0c, 0);
    gd32_usart_e230_write(s, 0xd0, 0);
    s->us_stat = stat;
}

/* a peripheral's reset bit set in RCU: it is as after power-on (bits as the firmware uses them [0x3000 with 0x9xx, 0x8xx]) */
static void h7_rcu_resets(GD32H7 *h, unsigned reg, uint32_t bits)
{
    static const int8_t apb1[32] = { [0] = T1 + 1, [1] = T2 + 1, [2] = T3 + 1, [3] = T4 + 1, [4] = T5 + 1, [5] = T6 + 1, [6] = T22 + 1 };
    static const int8_t apb2[32] = { [0] = T0 + 1, [1] = T7 + 1 };
    int i;

    for (i = 0; i < 32; i++) {
        int t = reg == 0x20 ? apb1[i] : apb2[i];

        if (!(bits >> i & 1)) {
            continue;
        }
        if (t) {
            h7_timer_reset(h, t - 1);
            h7_sample_arm(h);
        } else if (reg == 0x24 && i >= 8 && i <= 10) {
            memset(h->adc[i - 8], 0, sizeof(h->adc[0]));
            h7_adc_irq(h);
        } else if (reg == 0x20 && i == 18) {
            h7_usart_reset(h->chip);
        }
    }
}

static uint64_t h7_ahb4_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32H7 *h = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;
    uint32_t v;

    switch (page) {
    case SYSCFG:
        return h->syscfg[reg / 4];
    case GPIOA ... GPIOA + 0x400 * (GD32_PORTS - 1):
        if (reg == 0x08 || reg == 0x20 || reg == 0x24) {
            return h->gpio_keep[(page - GPIOA) / 0x400][reg == 0x08 ? 0 : (reg - 0x1c) / 4];
        }
        return gd32_gpio_e230_read(h->chip, (page - GPIOA) / 0x400, reg);
    case RCU:
        v = h->rcu[reg / 4];
        if (reg == 0x74) {
            v |= (v & 1) << 1;                  /* RSTSCK: the watchdog's 32 kHz oscillator is stable when on (the Creator 5's firmware waits) */
        }
        if (reg == 0x00) {
            /*
             * CTL: each oscillator and PLL (enable bits 0, 16, 24, 26, 28, 30) is stable (the
             * bit above it) when enabled; the firmware waits for 31, 17 and 25 [0x080032f6,
             * 0x08003538, 0x080035cc]
             */
            v = (v & ~0xaa020002) | ((v & 0x55010001) << 1);
        } else if (reg == 0x08) {
            v = (v & ~0xc) | ((v & 3) << 2);    /* CFG0: the system clock is the one chosen [0x080035e6] */
        }
        return v;
    }
    qemu_log_mask(LOG_UNIMP, "gd32h737: read  %08x\n", (unsigned)(AHB4_BASE + addr));
    return 0;
}

static void h7_ahb4_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32H7 *h = opaque;
    unsigned page = addr & ~0x3ff, reg = addr & 0x3fc;

    switch (page) {
    case SYSCFG:
        h->syscfg[reg / 4] = val;
        return;
    case GPIOA ... GPIOA + 0x400 * (GD32_PORTS - 1):
        if (reg == 0x08 || reg == 0x20 || reg == 0x24) {
            h->gpio_keep[(page - GPIOA) / 0x400][reg == 0x08 ? 0 : (reg - 0x1c) / 4] = val;
            return;
        }
        gd32_gpio_e230_write(h->chip, (page - GPIOA) / 0x400, reg, val);
        return;
    case RCU:
        if (reg == 0x20 || reg == 0x24) {
            h7_rcu_resets(h, reg, val & ~h->rcu[reg / 4]);
        }
        h->rcu[reg / 4] = val;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "gd32h737: write %08x = %08x\n", (unsigned)(AHB4_BASE + addr), (unsigned)val);
}

static const MemoryRegionOps h7_ahb4_ops = {
    .read = h7_ahb4_read, .write = h7_ahb4_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

/*
 * ---- the processor's memory protection unit, and DEMCR ----
 * The firmware sets up two regions and switches the unit on [0x08003606-0x08003656]: region 0,
 * all 4 GiB without access but for its first three eighths and its last (so: 0x60000000 to
 * 0xdfffffff closed), and region 1, 512 bytes at 0x24000000 with full access; privileged code
 * - all of it is - has the processor's default map everywhere else.
 *   Here the unit's registers are kept and read back, and nothing is enforced: QEMU's unit is
 * left out (gd32_init() gives the processor no regions).  Enforced, it changed nothing this
 * firmware can see - nothing is mapped in the closed range, the rest is open to it either way
 * - but QEMU cannot cache addresses in a page that a region covers only part of, and the
 * 512-byte region sits on the first kilobyte of the firmware's variables: with QEMU's unit the
 * idle firmware took a whole host processor and the chip's clock still ran at 0.64 of its
 * speed; without, 0.47 of a processor and the clock on time (measured, this model, K3
 * firmware mcu0_121_000).
 *   DEMCR (0xe000edfc) is the debug register through which Klipper switches the cycle counter
 * on (bit 24); QEMU's Cortex-M has none.  Kept; the counter runs regardless (gd32f303.c).
 */
static uint64_t h7_mpu_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32H7 *h = opaque;

    switch (addr) {
    case 0x00: return MPU_REGIONS << 8;         /* TYPE */
    case 0x04: return h->mpu_ctrl;
    case 0x08: return h->mpu_rnr;
    case 0x0c: case 0x14: case 0x1c: case 0x24: return h->mpu_rbar[h->mpu_rnr] | h->mpu_rnr;
    case 0x10: case 0x18: case 0x20: case 0x28: return h->mpu_rasr[h->mpu_rnr];
    }
    return 0;
}

static void h7_mpu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32H7 *h = opaque;

    switch (addr) {
    case 0x04:
        h->mpu_ctrl = val & 7;
        break;
    case 0x08:
        h->mpu_rnr = val % MPU_REGIONS;
        break;
    case 0x0c: case 0x14: case 0x1c: case 0x24:
        if (val & 0x10) {                       /* "valid": the region's number comes with the address */
            h->mpu_rnr = val & 0xf;
        }
        h->mpu_rbar[h->mpu_rnr] = val & ~0x1f;
        break;
    case 0x10: case 0x18: case 0x20: case 0x28:
        h->mpu_rasr[h->mpu_rnr] = val & 0x173fff3f;
        break;
    }
}

static const MemoryRegionOps h7_mpu_ops = {
    .read = h7_mpu_read, .write = h7_mpu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

static uint64_t h7_demcr_read(void *opaque, hwaddr addr, unsigned size)
{
    GD32H7 *h = opaque;

    return h->demcr;
}

static void h7_demcr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GD32H7 *h = opaque;

    h->demcr = val & 0x010f07f1;
}

static const MemoryRegionOps h7_demcr_ops = {
    .read = h7_demcr_read, .write = h7_demcr_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4, .valid.max_access_size = 4,
};

void gd32h737_reset(GD32State *s)
{
    GD32H7 *h = s->h7;
    uint32_t ob0 = h->fmc[FMC_OBSTAT0_EFT], ob1 = h->fmc[FMC_OBSTAT1_EFT];
    int i;

    memset(h->rcu, 0, sizeof(h->rcu));
    memset(h->syscfg, 0, sizeof(h->syscfg));
    memset(h->trigsel, 0, sizeof(h->trigsel));
    memset(h->dmamux, 0, sizeof(h->dmamux));
    memset(h->gpio_keep, 0, sizeof(h->gpio_keep));
    memset(h->adc, 0, sizeof(h->adc));
    memset(h->dma, 0, sizeof(h->dma));
    for (i = 0; i < NTIMER; i++) {
        h7_timer_reset(h, i);
    }
    timer_del(h->sample_timer);
    timer_del(h->capture_timer);
    h7_adc_irq(h);
    h7_dma_irq(h);
    h->mpu_ctrl = h->mpu_rnr = h->demcr = 0;
    memset(h->mpu_rbar, 0, sizeof(h->mpu_rbar));
    memset(h->mpu_rasr, 0, sizeof(h->mpu_rasr));
    /* the option bytes outlast a reset; their lock is on again */
    memset(h->fmc, 0, sizeof(h->fmc));
    h->fmc[FMC_OBSTAT0_EFT] = h->fmc[FMC_OBSTAT0_MDF] = ob0;
    h->fmc[FMC_OBSTAT1_EFT] = h->fmc[FMC_OBSTAT1_MDF] = ob1;
    h->fmc[FMC_OBCTL] = 1;
    h->fmc_keys = 0;
}

void gd32h737_map(GD32State *s, Object *owner, const char *name)
{
    GD32H7 *h = g_new0(GD32H7, 1);
    g_autofree char *n_flash = g_strdup_printf("%s.flash", name), *n_itcm = g_strdup_printf("%s.itcm", name);
    g_autofree char *n_dtcm = g_strdup_printf("%s.dtcm", name), *n_axi = g_strdup_printf("%s.axi-sram", name);
    g_autofree char *n_apb = g_strdup_printf("%s.apb", name), *n_fmc = g_strdup_printf("%s.fmc", name);
    g_autofree char *n_ahb4 = g_strdup_printf("%s.ahb4", name), *n_as = g_strdup_printf("%s.memory", name);
    int i;

    s->h7 = h;
    h->chip = s;
    memory_region_init_rom(&s->flash, NULL, n_flash, FLASH_SIZE, &error_fatal);
    memory_region_add_subregion(&s->mem, FLASH_BASE, &s->flash);
    memory_region_init_ram(&h->itcm, NULL, n_itcm, ITCM_SIZE, &error_fatal);
    memory_region_add_subregion(&s->mem, 0, &h->itcm);
    /* ITCM's alias: the firmware copies its code to ITCM at 0 and runs it there, but the
     * chip also answers at 0x1FF00000 (the Creator 5's Kalico build writes data through
     * the alias: without this it takes a bus fault, c5_mainboardgd_fault.c reports it) */
    memory_region_init_alias(&h->itcm_alias, NULL, "h737.itcm-alias", &h->itcm, 0, ITCM_SIZE);
    memory_region_add_subregion(&s->mem, 0x1ff00000, &h->itcm_alias);
    /* Factory temperature-sensor calibration, where the chip keeps it (0x1FF0F7C0/.C2:
     * the ADC at 25 C and at -40 C, 12-bit at 3.3 V - the values a GD32H737 leaves the
     * factory with; Kalico's temperature_mcu reads them for its slope, and both the
     * same is a division by zero there).  Into the ITCM behind the alias directly:
     * the address space is not made yet here */
    uint16_t cal[] = { 1650, 1100 };   /* 0x672, 0x44C */
    void *itcm_ptr = memory_region_get_ram_ptr(&h->itcm);

    memcpy((char *)itcm_ptr + 0xf7c0, &cal[0], sizeof(cal[0]));
    memcpy((char *)itcm_ptr + 0xf7c2, &cal[1], sizeof(cal[1]));
    memory_region_init_ram(&h->dtcm, NULL, n_dtcm, DTCM_SIZE, &error_fatal);
    memory_region_add_subregion(&s->mem, DTCM_BASE, &h->dtcm);
    memory_region_init_ram(&h->axi, NULL, n_axi, AXI_SIZE, &error_fatal);
    memory_region_add_subregion(&s->mem, AXI_BASE, &h->axi);

    for (i = 0; i < NTIMER; i++) {
        h->page_kind[h7_timer_at[i].page / 0x400] = PAGE_TIMER;
        h->page_index[h7_timer_at[i].page / 0x400] = i;
    }
    /* the USART to the printer: the K3's USART2, the Creator 5's USART0 */
    h->page_kind[(s->h7_creator5 ? USART0 : USART2) / 0x400] = PAGE_USART;
    h->sample = s->h7_creator5 ? c5_samples : k3_samples;
    h->nsample = s->h7_creator5 ? ARRAY_SIZE(c5_samples) : ARRAY_SIZE(k3_samples);
    h->motor_timer = s->h7_creator5 ? c5_motor_timer : k3_motor_timer;
    for (i = 0; i < 3; i++) {
        h->page_kind[ADC0 / 0x400 + i] = PAGE_ADC;
        h->page_index[ADC0 / 0x400 + i] = i;
    }
    h->page_kind[TRIGSEL / 0x400] = PAGE_KEEP_TRIGSEL;
    for (i = 0; i < 2; i++) {
        h->page_kind[DMA0 / 0x400 + i] = PAGE_DMA;
        h->page_index[DMA0 / 0x400 + i] = i;
    }
    h->page_kind[DMAMUX / 0x400] = PAGE_KEEP_DMAMUX;
    memory_region_init_io(&h->io_apb, owner, &h7_apb_ops, h, n_apb, APB_SIZE);
    memory_region_add_subregion(&s->mem, APB_BASE, &h->io_apb);
    memory_region_init_io(&h->io_fmc, owner, &h7_fmc_ops, h, n_fmc, 0x400);
    memory_region_add_subregion(&s->mem, FMC_BASE, &h->io_fmc);
    memory_region_init_io(&h->io_ahb4, owner, &h7_ahb4_ops, h, n_ahb4, AHB4_SIZE);
    memory_region_add_subregion(&s->mem, AHB4_BASE, &h->io_ahb4);
    address_space_init(&h->as, &s->mem, n_as);

    /*
     * The option bytes as the firmware wants to find them [0x0800339c-0x0800346c]: the fast
     * RAMs' sizes (codes 8 and 8), their error correction on (bits 22, 23, 24).  The other
     * bits of the two registers are not known and read 0; the firmware looks at none.
     */
    h->fmc[FMC_OBSTAT0_EFT] = 0x01c00000;
    h->fmc[FMC_OBSTAT1_EFT] = 0x00000088;
    h->sample_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, h7_sample_timer, h);
    h->capture_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, h7_capture_done, h);
    h->sample_exact = !g_strcmp0(scribbler_getenv("H737_SAMPLES"), "exact");
    /*
     * The motor control touches 41 registers every 50 us.  QEMU's way of giving an instruction
     * that reaches a device the exact time - end the block of translated code there and run
     * the instruction again alone - cost most of the emulator's time with that (measured:
     * three motors holding, the chip's clock at 0.92 of real time on 1.13 host processors;
     * with the accesses done in place 1.00 on 0.6).  SCRIBBLER_IO_IN_PLACE=0 for QEMU's way.
     */
    tcg_io_in_place = g_strcmp0(scribbler_getenv("IO_IN_PLACE"), "0") != 0;
}

void gd32h737_connect(GD32State *s)
{
    DeviceState *armv7m = DEVICE(&s->armv7m);
    GD32H7 *h = s->h7;

    /* over the processor's own registers, as gd32f303.c's SysTick */
    memory_region_init_io(&h->io_mpu, OBJECT(armv7m), &h7_mpu_ops, h, "gd32h737.mpu", 0x2c);
    memory_region_add_subregion_overlap(&s->armv7m.container, 0xe000ed90, &h->io_mpu, 10);
    memory_region_init_io(&h->io_demcr, OBJECT(armv7m), &h7_demcr_ops, h, "gd32h737.demcr", 4);
    memory_region_add_subregion_overlap(&s->armv7m.container, 0xe000edfc, &h->io_demcr, 10);

    s->h7->adc01_irq = qdev_get_gpio_in(armv7m, ADC0_1_IRQ);
    s->h7->dma0_ch0_irq = qdev_get_gpio_in(armv7m, DMA0_CH0_IRQ);
    s->h7->dma0_ch1_irq = qdev_get_gpio_in(armv7m, DMA0_CH1_IRQ);
    s->h7->dma1_ch0_irq = qdev_get_gpio_in(armv7m, DMA1_CH0_IRQ);
}
