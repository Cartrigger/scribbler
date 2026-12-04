/*
 * Artery AT32F403A and AT32F415 (Cortex-M4), as far as Snapmaker's Klipper firmware for the U1
 * uses them: the F403A is the printer's main controller (240 MHz, 1 MiB of flash, 96 KiB of
 * memory; Klipper's line is UART5 on PB8/PB9, its USB port a USB-to-CAN bridge that also says
 * which firmware the chip has), an F415 sits in each of the four tool heads (144 MHz, 256 KiB,
 * 32 KiB; its only line is its USB port, a CDC-ACM device).
 *
 * Both are built on the GD32F303 model's "whole chip" (gd32f303.c), whose register map is the
 * STM32F1's - and so is Artery's for GPIO, EXINT, ADC, the USARTs, the timers' basics and the
 * F403A's USB device controller (stm32_usbfs.c).  Snapmaker's firmware is Klipper's STM32F1
 * port (it calls itself "stm32f103xe" and "stm32f105xc") with Artery's own library for the
 * clocks, the timers of the coil probe and the power-loss watch, and the flash.  What is here
 * is what differs or is missing there:
 *
 * - CRM, the clock and reset unit (0x40021000): laid out as the F1's RCC up to 0x2c - enable
 *   and stable bits, the system clock's choice and its status - with further registers above
 *   (MISC1 0x30, MISC2/3 0x50, 0x54) that are kept.  The PLL is not reckoned from its factors:
 *   once the firmware has switched to it the clock is the chip's nominal one, which is what
 *   both builds set (8 MHz crystal / 2 x 60 = 240 MHz; x 36 = 144 MHz), APB1 and APB2 at half.
 * - UART5 (0x40005000, interrupt 53) on the F403A: the F303 model's USART1 in its place.
 * - SPI1 to SPI4: a master that has the answer as the byte is written (Klipper's spi.c waits
 *   for "received").  What is on a bus is the board's business (spi_bus_byte).
 * - CAN2 (0x40006800) on the F403A, the bridge's bus: the F303 model's bxCAN there.
 * - The flash controller (0x40022000): F1-style, with a second set of registers at +0x40 for
 *   the flash above 512 KiB (an F403A keeps its power-loss record at 0x080ff000) and sectors of
 *   2 KiB (F403A) or 1 KiB (F415: the record at 0x0801f800).
 * - The coil of the nozzle's probe (F415): see "the coil" below.
 * - The F415's USB port, an "OTG FS" controller in device mode: see "USB OTG" below.
 *
 * Register layouts: Artery's firmware library as Snapmaker publishes it with their Klipper
 * source (github.com/Snapmaker/u1-klipper, lib/at32f403a and lib/at32f415), and that source's
 * src/stm32 (usbotg.c, spi.c, inductance_coil.c, power_loss_check.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "system/cpu-timers.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "gd32f303.h"
#include "usb_chip_link.h"

#define TMR2_PAGE   0x00000
#define TMR5_PAGE   0x00c00
#define SPI2_PAGE   0x03800
#define SPI3_PAGE   0x03c00
#define SPI4_PAGE   0x04000
#define USART2_PAGE 0x04400
#define USART3_PAGE 0x04800
#define UART4_PAGE  0x04c00
#define UART5_PAGE  0x05000
#define CAN2_PAGE   0x06800
#define IOMUX_PAGE  0x10000
#define SPI1_PAGE   0x13000
#define USART1_PAGE 0x13800
#define ACC_PAGE    0x15800
#define CRM_PAGE    0x21000
#define FLASH_PAGE  0x22000

#define UART5_IRQ   53
#define TMR5_IRQ    50
#define CAN2_IRQ    68          /* sent, FIFO 0, FIFO 1, errors: 68 to 71 */
#define OTG_IRQ     67
#define OTG_BASE    0x50000000
#define OTG_SIZE    0x40000

typedef struct At32 At32;

/* ---- USB OTG: registers ---- */
#define GOTGCTL     0x000
#define GAHBCFG     0x008
#define GUSBCFG     0x00c
#define GRSTCTL     0x010
#define GINTSTS     0x014
#define GINTMSK     0x018
#define GRXSTSR     0x01c
#define GRXSTSP     0x020
#define GRXFSIZ     0x024
#define GCCFG       0x038
#define DCFG        0x800
#define DCTL        0x804
#define DSTS        0x808
#define DIEPMSK     0x810
#define DOEPMSK     0x814
#define DAINT       0x818
#define DAINTMSK    0x81c
#define DIEP        0x900       /* + 0x20 an endpoint: CTL 0, INT 8, TSIZ 0x10, TXFSTS 0x18 */
#define DOEP        0xb00
#define FIFO        0x1000      /* + 0x1000 an endpoint */

#define GINT_RXFLVL (1u << 4)
#define GINT_USBRST (1u << 12)
#define GINT_ENUMDNE (1u << 13)
#define GINT_IEPINT (1u << 18)
#define GINT_OEPINT (1u << 19)
#define EPCTL_USBAEP (1u << 15)
#define EPCTL_NAKSTS (1u << 17)
#define EPCTL_STALL (1u << 21)
#define EPCTL_CNAK  (1u << 26)
#define EPCTL_SNAK  (1u << 27)
#define EPCTL_EPDIS (1u << 30)
#define EPCTL_EPENA (1u << 31)
#define EPINT_XFRC  (1u << 0)
#define EPINT_STUP  (1u << 3)
#define GCCFG_PWRDWN (1u << 16)
#define DCTL_SDIS   (1u << 1)

#define OTG_NEP     4
#define RXQ_MAX     16

typedef struct OtgRx {
    uint32_t status;                /* what GRXSTSR reads: endpoint, byte count, data PID, packet status */
    uint8_t data[UCL_MAX_PACKET];
} OtgRx;

typedef struct Otg {
    GD32State *chip;
    CharFrontend chr;               /* the cable (usb_chip_link.h) */
    MemoryRegion io;
    qemu_irq irq;
    bool told_alive;                /* what the other end was last told of the port */
    UclParser parser;
    /* from here on: emptied when the chip is reset (otg_reset()) */
    uint32_t gahbcfg, gusbcfg, gintsts, gintmsk, grxfsiz, gccfg, gotgctl, txfsiz[OTG_NEP];
    uint32_t dcfg, dctl, diepmsk, doepmsk, daintmsk;
    uint32_t diepctl[OTG_NEP], diepint[OTG_NEP], dieptsiz[OTG_NEP];
    uint32_t doepctl[OTG_NEP], doepint[OTG_NEP], doeptsiz[OTG_NEP];
    /* an IN packet being written into an endpoint's FIFO, and whether it is all there */
    uint8_t tx[OTG_NEP][UCL_MAX_PACKET];
    unsigned tx_len[OTG_NEP], tx_got[OTG_NEP];
    bool tx_ready[OTG_NEP];
    /* the receive FIFO: status words with their data, oldest first; the one last popped is read out word by word */
    OtgRx rxq[RXQ_MAX];
    unsigned rx_head, rx_count;
    OtgRx rx_cur;
    unsigned rx_at;
    /* the cable */
    bool alive;
    uint8_t gen;
    uint16_t seen[16];
    bool again[16];
    uint8_t told[16][UCL_MAX_BODY];
    uint8_t told_len[16];
    unsigned dropped;
} Otg;

/* ---- the coil ---- */
typedef struct At32Tmr {
    uint32_t reg[0x50 / 4];
} At32Tmr;

struct At32 {
    GD32State *chip;
    uint32_t crm[0x100 / 4];        /* the registers above the F1's */
    uint32_t iomux[0x40 / 4];
    uint32_t acc[0x20 / 4];
    struct {
        uint32_t ctrl1, ctrl2;
        uint8_t rx;
        bool full;
    } spi[5];
    unsigned flash_sector;
    /* F415: TMR2 counts the coil's oscillator, TMR5 times it */
    At32Tmr t2, t5;
    int64_t t2_t0, t5_t0;           /* when each count was 0, in the machine's time */
    QEMUTimer *coil_timer;
    qemu_irq t5_irq;
    double coil_hz;                 /* the oscillator's frequency as last asked for */
    double coil_hz_was;             /* ... and at the measurement before, */
    int coil_same;                  /* and how many measurements in a row it has been that */
    Otg *otg;
};

/* ---- clocks ---- */

uint32_t at32_sys_hz(GD32State *s)
{
    if ((s->rcu[0x04 / 4] & 3) == 2) {
        return s->at32 == AT32_F403A ? 240000000 : 144000000;
    }
    return 8000000;                             /* the internal oscillator (48 MHz / 6) */
}

/* ---- SPI ---- */

static uint32_t spi_read(At32 *a, int bus, unsigned reg)
{
    switch (reg) {
    case 0x00: return a->spi[bus].ctrl1;
    case 0x04: return a->spi[bus].ctrl2;
    case 0x08: return 2 | a->spi[bus].full;     /* the sending register is always free, the bus never busy */
    case 0x0c:
        a->spi[bus].full = false;
        return a->spi[bus].rx;
    }
    return 0;
}

static void spi_write(At32 *a, int bus, unsigned reg, uint32_t val)
{
    GD32State *s = a->chip;

    switch (reg) {
    case 0x00: a->spi[bus].ctrl1 = val; break;
    case 0x04: a->spi[bus].ctrl2 = val; break;
    case 0x0c:
        if (a->spi[bus].ctrl1 & (1 << 6)) {
            a->spi[bus].rx = s->spi_bus_byte ? s->spi_bus_byte(s->board, bus, val) : 0xff;
            a->spi[bus].full = true;
        }
        break;
    }
}

static int spi_bus_of(GD32State *s, unsigned page)
{
    switch (page) {
    case SPI1_PAGE: return 1;
    case SPI2_PAGE: return 2;
    case SPI3_PAGE: return s->at32 == AT32_F403A ? 3 : 0;
    case SPI4_PAGE: return s->at32 == AT32_F403A ? 4 : 0;
    }
    return 0;
}

/* ---- the flash controller ---- */

#define FL_OBF      (1 << 0)
#define FL_PRGMERR  (1 << 2)
#define FL_EPPERR   (1 << 4)
#define FL_ODF      (1 << 5)
#define FL_FPRGM    (1 << 0)
#define FL_SECERS   (1 << 1)
#define FL_ERSTR    (1 << 6)
#define FL_OPLK     (1 << 7)

static uint32_t flash_reg_read(GD32State *s, unsigned reg)
{
    switch (reg) {
    case 0x00: return s->fmc[0];
    case 0x0c: case 0x4c: return s->fmc_stat;
    case 0x10: case 0x50: return s->fmc_ctl | (s->fmc_locked ? FL_OPLK : 0);
    case 0x14: case 0x54: return s->fmc_addr;
    case 0x1c: return 0x03fffffc;               /* user system data: nothing protected */
    case 0x20: return 0xffffffff;               /* erase and program protection: none */
    }
    return 0;
}

static void flash_reg_write(GD32State *s, unsigned reg, uint32_t val)
{
    At32 *a = s->at;

    switch (reg) {
    case 0x00:
        s->fmc[0] = val;
        break;
    case 0x04: case 0x44:                       /* two keys, one after the other, open it */
        if (val == 0x45670123) {
            s->fmc_key = 1;
        } else {
            if (s->fmc_key == 1 && val == 0xcdef89ab) {
                s->fmc_locked = false;
            }
            s->fmc_key = 0;
        }
        break;
    case 0x0c: case 0x4c:
        s->fmc_stat &= ~(val & (FL_PRGMERR | FL_EPPERR | FL_ODF));
        break;
    case 0x10: case 0x50:
        if (s->fmc_locked) {
            break;
        }
        s->fmc_ctl = val & 0x3f;
        if ((val & FL_ERSTR) && (val & FL_SECERS)) {
            hwaddr at = (s->fmc_addr - 0x08000000) & ~(hwaddr)(a->flash_sector - 1);

            if (s->fmc_addr >= 0x08000000 && at < s->flash_size) {
                memset(gd32_flash(s) + at, 0xff, a->flash_sector);
                memory_region_flush_rom_device(&s->flash, at, a->flash_sector);
                s->flash_writes++;
                s->fmc_stat |= FL_ODF;
            } else {
                s->fmc_stat |= FL_EPPERR;
            }
        }
        if (val & FL_OPLK) {
            s->fmc_locked = true;
        }
        break;
    case 0x14: case 0x54:
        s->fmc_addr = val;
        break;
    }
}

/*
 * ---- the coil (F415) ----
 * Each nozzle has a coil around it that is part of an oscillator (1.2 to 1.65 MHz; the bed's
 * steel pulls its frequency).  The oscillator's output is on PA0, which TMR2 counts as its clock
 * ("external clock mode A", sub-mode 7 in STCTRL), and TMR5 - at the chip's clock, 32 bits wide -
 * measures it, in one of two ways [u1-klipper src/stm32/inductance_coil.c]:
 *
 * - a fixed number of pulses (the stock configuration: freq_cal_mode 1, 200 pulses): TMR2's
 *   period is that number, and each time it runs over it resets TMR5 (sub-mode 4, "reset") and
 *   TMR5's channel 1 captures what the count had come to - the chip clock's ticks that the
 *   pulses took - with an interrupt (C1, bit 1).  With no pulses TMR5 runs to its own period
 *   (2 s) and says so (overflow, bit 0);
 * - a fixed time: TMR5's period is that time (1 ms), its overflow interrupt reads TMR2's count
 *   and sets it back to 0.
 *
 * Here neither timer is run pulse by pulse: one event at the moment of each capture or
 * overflow, with the count worked out from the frequency the board gives for the pin
 * (count_hz; none: the oscillator is silent).  At 1.4 MHz and 200 pulses that is 7000
 * interrupts a second, as on the chip.
 */
#define TMR_CTRL1   (0x00 / 4)
#define TMR_STCTRL  (0x08 / 4)
#define TMR_IDEN    (0x0c / 4)
#define TMR_ISTS    (0x10 / 4)
#define TMR_SWEVT   (0x14 / 4)
#define TMR_CVAL    (0x24 / 4)
#define TMR_DIV     (0x28 / 4)
#define TMR_PR      (0x2c / 4)
#define TMR_C1DT    (0x34 / 4)
#define COIL_PIN    GD32_PIN('A', 0)
#define COIL_SAME_MIN   64          /* measurements of one frequency before any is left out: more than the firmware's moving sum holds */

static bool coil_counts(At32 *a)
{
    return (a->t2.reg[TMR_CTRL1] & 1) && (a->t2.reg[TMR_STCTRL] & 7) == 7;
}

static double coil_hz_now(At32 *a)
{
    GD32State *s = a->chip;

    return s->count_hz ? s->count_hz(s->board, COIL_PIN) : 0;
}

static int64_t t5_tick_ns(At32 *a, uint64_t ticks)
{
    return muldiv64_round_up(ticks * ((a->t5.reg[TMR_DIV] & 0xffff) + 1), NANOSECONDS_PER_SECOND, gd32_tim_clk(a->chip));
}

static uint64_t t5_ticks(At32 *a, int64_t ns)
{
    return muldiv64(MAX(ns, 0), gd32_tim_clk(a->chip), NANOSECONDS_PER_SECOND) / ((a->t5.reg[TMR_DIV] & 0xffff) + 1);
}

/* TMR5 is reset by TMR2's running over, and captures its count then */
static bool coil_by_pulses(At32 *a)
{
    return coil_counts(a) && (a->t5.reg[TMR_STCTRL] & 7) == 4;
}

static void coil_arm(At32 *a)
{
    int64_t at;

    qemu_set_irq(a->t5_irq, (a->t5.reg[TMR_ISTS] & a->t5.reg[TMR_IDEN] & 0x1f) != 0);
    if (!(a->t5.reg[TMR_CTRL1] & 1)) {
        timer_del(a->coil_timer);
        return;
    }
    at = a->t5_t0 + MAX(t5_tick_ns(a, (uint64_t)a->t5.reg[TMR_PR] + 1), 1000);     /* its own period's end */
    if (coil_by_pulses(a)) {
        a->coil_hz = coil_hz_now(a);
        if (a->coil_hz > 0) {
            int64_t one = (int64_t)(((double)a->t2.reg[TMR_PR] + 1) / a->coil_hz * NANOSECONDS_PER_SECOND);
            int64_t over = a->t2_t0 + one;

            /*
             * The frequency has long been the same and the board says it stays so for a while: the
             * measurements until then would all give the count the firmware already has in every
             * place of its moving sum, so only the last of them is delivered (it measures one
             * period's pulses, as each would have).  The firmware's sums, its trigger and what it
             * reports are unchanged; it is only called COIL_SAME_MIN times less often.
             */
            if (a->coil_same >= COIL_SAME_MIN && a->chip->count_steady && one > 0) {
                int64_t steady = a->chip->count_steady(a->chip->board, COIL_PIN);

                if (steady > 2 * one) {
                    over = a->t2_t0 + steady / one * one;
                }
            }
            at = MIN(at, over);
        }
    }
    timer_mod(a->coil_timer, at);
}

static void coil_expired(void *opaque)
{
    At32 *a = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (coil_by_pulses(a) && a->coil_hz > 0 &&
        now >= a->t2_t0 + (int64_t)(((double)a->t2.reg[TMR_PR] + 1) / a->coil_hz * NANOSECONDS_PER_SECOND)) {
        /* the pulses are counted: what TMR5 had come to, to the tick (not to the nanosecond the event came at) */
        double ticks = ((double)a->t2.reg[TMR_PR] + 1) / a->coil_hz * gd32_tim_clk(a->chip) / ((a->t5.reg[TMR_DIV] & 0xffff) + 1);

        a->t5.reg[TMR_C1DT] = (uint32_t)(ticks + 0.5);
        a->t5.reg[TMR_ISTS] |= 1 << 1;
        a->coil_same = a->coil_hz == a->coil_hz_was ? MIN(a->coil_same + 1, COIL_SAME_MIN) : 0;
        a->coil_hz_was = a->coil_hz;
        a->t2_t0 = a->t5_t0 = now;
    } else if (now >= a->t5_t0 + t5_tick_ns(a, (uint64_t)a->t5.reg[TMR_PR] + 1)) {
        a->t5.reg[TMR_ISTS] |= 1 << 0;
        a->t5_t0 = now;
        if (coil_by_pulses(a)) {
            a->t2_t0 = now;
        }
    }
    coil_arm(a);
}

static uint32_t coil_tmr_read(At32 *a, bool five, unsigned reg)
{
    At32Tmr *t = five ? &a->t5 : &a->t2;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (reg >= sizeof(t->reg)) {
        return 0;
    }
    if (reg / 4 == TMR_CVAL && (t->reg[TMR_CTRL1] & 1)) {
        if (five) {
            return t5_ticks(a, now - a->t5_t0) % ((uint64_t)t->reg[TMR_PR] + 1);
        }
        if (coil_counts(a)) {
            return (uint64_t)((now - a->t2_t0) * coil_hz_now(a) / NANOSECONDS_PER_SECOND) % ((uint64_t)t->reg[TMR_PR] + 1);
        }
    }
    return t->reg[reg / 4];
}

static void coil_tmr_write(At32 *a, bool five, unsigned reg, uint32_t val)
{
    At32Tmr *t = five ? &a->t5 : &a->t2;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (reg >= sizeof(t->reg)) {
        return;
    }
    switch (reg / 4) {
    case TMR_CTRL1:
        if ((val & 1) && !(t->reg[TMR_CTRL1] & 1)) {
            *(five ? &a->t5_t0 : &a->t2_t0) = now;
        }
        t->reg[TMR_CTRL1] = val;
        break;
    case TMR_ISTS:
        t->reg[TMR_ISTS] &= val;                /* a flag is cleared by writing 0 to it */
        break;
    case TMR_SWEVT:
        if (val & 1) {                          /* an overflow by hand: the count starts anew */
            *(five ? &a->t5_t0 : &a->t2_t0) = now;
        }
        break;
    case TMR_CVAL:
        t->reg[TMR_CVAL] = val;
        *(five ? &a->t5_t0 : &a->t2_t0) = now;  /* (only ever set to 0 by this firmware) */
        break;
    default:
        t->reg[reg / 4] = val;
        break;
    }
    coil_arm(a);
}

/*
 * ---- USB OTG (F415) ----
 * Synopsys' "OTG FS" controller (0x50000000) in device mode, as Klipper's src/stm32/usbotg.c
 * drives it.  Unlike the F1's controller it has no packet memory the firmware sees; packets go
 * through FIFOs:
 *
 * - Receiving: one FIFO for all endpoints.  Each thing that comes is a status word (GRXSTSR
 *   0x1c reads the oldest, GRXSTSP 0x20 takes it: bits 3:0 the endpoint, 14:4 the byte count,
 *   20:17 what it is - 2 an OUT packet, 3 "that OUT transfer is complete", 6 a SETUP packet,
 *   4 "the SETUP stage is complete") followed, for 2 and 6, by the packet's bytes, read as
 *   words from the FIFO's address (0x1000).  GINTSTS bit 4 (RXFLVL) while anything waits.
 *   An OUT endpoint takes a packet while enabled (DOEPCTL bit 31) and not answering NAK (bit
 *   17; set and cleared through bits 27 and 26); Klipper asks for one packet at a time, after
 *   which the endpoint is no longer enabled.  A SETUP packet is always taken, and leaves both
 *   directions of endpoint 0 answering NAK.
 * - Sending: the firmware writes the packet's length to DIEPTSIZ, enables the endpoint and
 *   writes the bytes as words to the endpoint's FIFO (0x1000 + 0x1000 * n).  When the host has
 *   taken the packet the endpoint is no longer enabled and "transfer complete" (DIEPINT bit 0)
 *   is set; DAINT has a bit for each endpoint with an unmasked DIEPINT bit, GINTSTS bit 18
 *   (IEPINT) while DAINT and DAINTMSK meet.
 * - Interrupt 67 while GINTSTS and GINTMSK meet and GAHBCFG bit 0 allows.
 * - The port is on the bus once the firmware has switched the transceiver on (GCCFG bit 16)
 *   and not asked for a soft disconnect (DCTL bit 1).
 *
 * The other end of the cable is another program (usb_chip_link.h), exactly as for the F1's
 * controller: this side says beforehand what each endpoint would answer.
 * Not modelled: host mode, the bus's reset and enumeration interrupts beyond their flags (the
 * firmware does not use them), isochronous endpoints, suspend, DMA, the transmit FIFOs' sizes.
 */

static void otg_cable_send(Otg *u, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    qemu_chr_fe_write_all(&u->chr, msg, ucl_make(msg, type, ep, body, len));
}

static bool otg_out_takes(Otg *u, unsigned ea)
{
    return (u->doepctl[ea] & EPCTL_EPENA) && !(u->doepctl[ea] & EPCTL_NAKSTS) && u->rx_count + 2 <= RXQ_MAX;
}

static bool otg_in_offers(Otg *u, unsigned ea)
{
    return (u->diepctl[ea] & EPCTL_EPENA) && !(u->diepctl[ea] & EPCTL_NAKSTS) && u->tx_ready[ea];
}

static void otg_tell(Otg *u)
{
    unsigned ea;

    if (!u->alive) {
        return;
    }
    for (ea = 0; ea < OTG_NEP; ea++) {
        uint8_t body[UCL_MAX_BODY] = { u->gen, u->seen[ea], u->seen[ea] >> 8, UCL_NAK, UCL_NAK };
        unsigned len = 5;
        /* endpoint 0 stalls both ways (a request the firmware does not know), until the next SETUP */
        bool stall0 = ea == 0 && ((u->diepctl[0] | u->doepctl[0]) & EPCTL_STALL);

        if (stall0 || (u->doepctl[ea] & EPCTL_STALL)) {
            body[3] = UCL_STALL;
        } else if (otg_out_takes(u, ea)) {
            body[3] = UCL_VALID;
        }
        if (stall0 || (u->diepctl[ea] & EPCTL_STALL)) {
            body[4] = UCL_STALL;
        } else if (otg_in_offers(u, ea)) {
            body[4] = UCL_VALID;
            memcpy(body + 5, u->tx[ea], u->tx_len[ea]);
            len += u->tx_len[ea];
        }
        if (!u->again[ea] && len == u->told_len[ea] && !memcmp(body, u->told[ea], len)) {
            continue;
        }
        u->again[ea] = false;
        memcpy(u->told[ea], body, len);
        u->told_len[ea] = len;
        otg_cable_send(u, 'E', ea, body, len);
    }
}

static uint32_t otg_daint(Otg *u)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < OTG_NEP; i++) {
        v |= ((u->diepint[i] & u->diepmsk) != 0) << i;
        v |= ((u->doepint[i] & u->doepmsk) != 0) << (16 + i);
    }
    return v;
}

static uint32_t otg_gintsts(Otg *u)
{
    uint32_t daint = otg_daint(u) & u->daintmsk;

    return (u->gintsts & ~(GINT_RXFLVL | GINT_IEPINT | GINT_OEPINT)) | (u->rx_count ? GINT_RXFLVL : 0) |
           (daint & 0xffff ? GINT_IEPINT : 0) | (daint >> 16 ? GINT_OEPINT : 0);
}

static void otg_irq(Otg *u)
{
    qemu_set_irq(u->irq, (u->gahbcfg & 1) && (otg_gintsts(u) & u->gintmsk));
}

static void otg_rx_push(Otg *u, unsigned ea, unsigned what, const uint8_t *data, unsigned len)
{
    OtgRx *r;

    if (u->rx_count >= RXQ_MAX) {
        u->dropped++;
        return;
    }
    r = &u->rxq[(u->rx_head + u->rx_count++) % RXQ_MAX];
    r->status = ea | len << 4 | what << 17;
    if (len) {
        memcpy(r->data, data, len);
    }
}

static void otg_alive(Otg *u, bool anew)
{
    if (anew) {
        u->told_alive = false;
    }
    if (u->alive != u->told_alive || anew) {
        u->told_alive = u->alive;
        otg_cable_send(u, u->alive ? 'A' : 'D', 0, NULL, 0);
    }
}

static void otg_bus_reset(Otg *u, uint8_t gen)
{
    memset(u->seen, 0, sizeof(u->seen));
    memset(u->told_len, 0, sizeof(u->told_len));
    memset(u->again, 0, sizeof(u->again));
    u->gen = gen;
    u->dcfg &= ~(0x7fu << 4);                   /* the address is 0 again */
    u->gintsts |= GINT_USBRST | GINT_ENUMDNE;
}

static void otg_cable_message(Otg *u, char type, unsigned ea, const uint8_t *body, unsigned len)
{
    GD32State *s = u->chip;

    if (!u->alive || ea >= OTG_NEP) {
        return;
    }
    switch (type) {
    case 'R':
        otg_bus_reset(u, len ? body[0] : 0);
        break;
    case 'S':
        u->seen[ea]++;
        u->again[ea] = true;
        if (len == 8) {
            otg_rx_push(u, ea, 6, body, 8);
            otg_rx_push(u, ea, 4, NULL, 0);
            /* both directions wait for the firmware; a stall of the request before is over */
            u->doepctl[ea] = (u->doepctl[ea] & ~EPCTL_STALL) | EPCTL_NAKSTS;
            u->diepctl[ea] = (u->diepctl[ea] & ~EPCTL_STALL) | EPCTL_NAKSTS;
            u->doepint[ea] |= EPINT_STUP;
        }
        break;
    case 'O':
        u->seen[ea]++;
        u->again[ea] = true;
        if (!otg_out_takes(u, ea)) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "at32 usb: an OUT packet for endpoint %u, which takes none now\n", ea);
            break;
        }
        len = MIN(len, UCL_MAX_PACKET);
        otg_rx_push(u, ea, 2, body, len);
        otg_rx_push(u, ea, 3, NULL, 0);
        u->doepctl[ea] &= ~EPCTL_EPENA;         /* the one packet asked for has come */
        u->doepint[ea] |= EPINT_XFRC;
        if (ea && s->line_bytes) {
            s->line_bytes(s->board, true, body, len);
        }
        break;
    case 'I':
        u->seen[ea]++;
        u->again[ea] = true;
        if (!otg_in_offers(u, ea)) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "at32 usb: an IN packet of endpoint %u was taken, which offers none now\n", ea);
            break;
        }
        if (ea && s->line_bytes) {
            s->line_bytes(s->board, false, u->tx[ea], u->tx_len[ea]);
        }
        u->diepctl[ea] &= ~EPCTL_EPENA;
        u->tx_ready[ea] = false;
        u->dieptsiz[ea] = 0;
        u->diepint[ea] |= EPINT_XFRC;
        break;
    default:
        return;
    }
    otg_irq(u);
    otg_tell(u);
}

static int otg_cable_can_receive(void *opaque)
{
    return 4096;
}

static void otg_cable_receive(void *opaque, const uint8_t *buf, int size)
{
    Otg *u = opaque;
    unsigned body;

    while (ucl_parse(&u->parser, &buf, &size, &body)) {
        otg_cable_message(u, u->parser.buf[0], u->parser.buf[1], u->parser.buf + UCL_HEADER, body);
    }
}

static void otg_cable_event(void *opaque, QEMUChrEvent event)
{
    Otg *u = opaque;

    if (event == CHR_EVENT_OPENED) {
        u->parser.len = u->parser.skip = 0;
        otg_alive(u, true);
    }
}

/* an endpoint's control register is written: the bits that are commands, the rest kept */
static uint32_t otg_epctl(uint32_t was, uint32_t val, bool *enabled)
{
    uint32_t v = (was & (EPCTL_EPENA | EPCTL_NAKSTS)) | (val & ~(EPCTL_EPENA | EPCTL_EPDIS | EPCTL_SNAK | EPCTL_CNAK | EPCTL_NAKSTS | 3u << 28));

    *enabled = false;
    if (val & EPCTL_SNAK) {
        v |= EPCTL_NAKSTS;
    }
    if (val & EPCTL_CNAK) {
        v &= ~EPCTL_NAKSTS;
    }
    if ((val & EPCTL_EPENA) && !(was & EPCTL_EPENA)) {
        v |= EPCTL_EPENA;
        *enabled = true;
    }
    if (val & EPCTL_EPDIS) {
        v &= ~EPCTL_EPENA;                      /* disabled at once */
    }
    return v;
}

static uint64_t otg_read(void *opaque, hwaddr addr, unsigned size)
{
    Otg *u = opaque;
    unsigned n;
    uint32_t v;

    if (addr >= FIFO) {
        /* the bytes of the packet whose status word was taken last, a word at a time */
        v = 0;
        if (u->rx_at < UCL_MAX_PACKET) {
            memcpy(&v, u->rx_cur.data + u->rx_at, MIN(4, UCL_MAX_PACKET - u->rx_at));
            u->rx_at += 4;
        }
        return le32_to_cpu(v);
    }
    switch (addr) {
    case GOTGCTL: return u->gotgctl | 0x000d0000;       /* a B device with a valid session */
    case GAHBCFG: return u->gahbcfg;
    case GUSBCFG: return u->gusbcfg;
    case GRSTCTL: return 0x80000000;                    /* idle; a flush or reset asked for is done */
    case GINTSTS: return otg_gintsts(u);
    case GINTMSK: return u->gintmsk;
    case GRXSTSR: return u->rx_count ? u->rxq[u->rx_head].status : 0;
    case GRXSTSP:
        if (!u->rx_count) {
            return 0;
        }
        u->rx_cur = u->rxq[u->rx_head];
        u->rx_at = 0;
        u->rx_head = (u->rx_head + 1) % RXQ_MAX;
        u->rx_count--;
        otg_irq(u);
        otg_tell(u);                                    /* room again */
        return u->rx_cur.status;
    case GRXFSIZ: return u->grxfsiz;
    case 0x028: return u->txfsiz[0];
    case 0x02c: return 0x00080200;                      /* room in the non-periodic queue */
    case GCCFG: return u->gccfg;
    case 0x104 ... 0x10c: return u->txfsiz[(addr - 0x100) / 4];
    case DCFG: return u->dcfg;
    case DCTL: return u->dctl;
    case DSTS: return 1 << 1;                           /* enumerated at full speed */
    case DIEPMSK: return u->diepmsk;
    case DOEPMSK: return u->doepmsk;
    case DAINT: return otg_daint(u);
    case DAINTMSK: return u->daintmsk;
    }
    if (addr >= DIEP && addr < DIEP + 0x20 * OTG_NEP) {
        n = (addr - DIEP) / 0x20;
        switch (addr & 0x1f) {
        case 0x00: return u->diepctl[n];
        case 0x08: return u->diepint[n] | 1 << 7;       /* the FIFO is empty */
        case 0x10: return u->dieptsiz[n];
        case 0x18: return 0x10;                         /* room in its FIFO, words */
        }
        return 0;
    }
    if (addr >= DOEP && addr < DOEP + 0x20 * OTG_NEP) {
        n = (addr - DOEP) / 0x20;
        switch (addr & 0x1f) {
        case 0x00: return u->doepctl[n];
        case 0x08: return u->doepint[n];
        case 0x10: return u->doeptsiz[n];
        }
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "at32 usb: read  %03x\n", (unsigned)addr);
    return 0;
}

static void otg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Otg *u = opaque;
    unsigned n;
    bool enabled, was = u->alive;

    if (addr >= FIFO) {
        n = (addr - FIFO) / 0x1000;
        if (n < OTG_NEP && (u->diepctl[n] & EPCTL_EPENA) && !u->tx_ready[n]) {
            uint32_t w = cpu_to_le32(val);

            if (u->tx_got[n] < UCL_MAX_PACKET) {
                memcpy(u->tx[n] + u->tx_got[n], &w, MIN(4, UCL_MAX_PACKET - u->tx_got[n]));
            }
            u->tx_got[n] += 4;
            if (u->tx_got[n] >= u->tx_len[n]) {
                u->tx_ready[n] = true;
                otg_tell(u);
            }
        }
        return;
    }
    switch (addr) {
    case GOTGCTL: u->gotgctl = val; break;
    case GAHBCFG: u->gahbcfg = val; break;
    case GUSBCFG: u->gusbcfg = val; break;
    case GRSTCTL:
        if (val & (1 << 5)) {                           /* a transmit FIFO is emptied: what was in it is not sent */
            unsigned f = val >> 6 & 0x1f;

            for (n = 0; n < OTG_NEP; n++) {
                if ((f == 0x10 || f == n) && !(u->diepctl[n] & EPCTL_EPENA)) {
                    u->tx_ready[n] = false;
                    u->tx_got[n] = 0;
                }
            }
        }
        break;
    case GINTSTS: u->gintsts &= ~(val & 0xf030fc0a); break;     /* written 1, a flag is cleared */
    case GINTMSK: u->gintmsk = val; break;
    case GRXFSIZ: u->grxfsiz = val; break;
    case 0x028: u->txfsiz[0] = val; break;
    case GCCFG: u->gccfg = val; break;
    case 0x104 ... 0x10c: u->txfsiz[(addr - 0x100) / 4] = val; break;
    case DCFG: u->dcfg = val; break;
    case DCTL: u->dctl = val & ~0xcu; break;
    case DIEPMSK: u->diepmsk = val; break;
    case DOEPMSK: u->doepmsk = val; break;
    case DAINTMSK: u->daintmsk = val; break;
    default:
        if (addr >= DIEP && addr < DIEP + 0x20 * OTG_NEP) {
            n = (addr - DIEP) / 0x20;
            switch (addr & 0x1f) {
            case 0x00:
                u->diepctl[n] = otg_epctl(u->diepctl[n], val, &enabled);
                if (enabled) {
                    /* a packet of DIEPTSIZ's length follows through the FIFO (none: it is there already) */
                    u->tx_len[n] = MIN(u->dieptsiz[n] & 0x7f, UCL_MAX_PACKET);
                    u->tx_got[n] = 0;
                    u->tx_ready[n] = u->tx_len[n] == 0;
                }
                if (!(u->diepctl[n] & EPCTL_EPENA)) {
                    u->tx_ready[n] = false;
                }
                break;
            case 0x08: u->diepint[n] &= ~val; break;
            case 0x10: u->dieptsiz[n] = val; break;
            }
        } else if (addr >= DOEP && addr < DOEP + 0x20 * OTG_NEP) {
            n = (addr - DOEP) / 0x20;
            switch (addr & 0x1f) {
            case 0x00: u->doepctl[n] = otg_epctl(u->doepctl[n], val, &enabled); break;
            case 0x08: u->doepint[n] &= ~val; break;
            case 0x10: u->doeptsiz[n] = val; break;
            }
        } else {
            qemu_log_mask(LOG_UNIMP, "at32 usb: write %03x = %08x\n", (unsigned)addr, (unsigned)val);
        }
        break;
    }
    u->alive = (u->gccfg & GCCFG_PWRDWN) && !(u->dctl & DCTL_SDIS);
    if (was != u->alive) {
        otg_alive(u, false);
    }
    otg_irq(u);
    otg_tell(u);
}

static const MemoryRegionOps otg_ops = {
    .read = otg_read, .write = otg_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

static void otg_reset(Otg *u)
{
    memset(&u->gahbcfg, 0, sizeof(*u) - offsetof(Otg, gahbcfg));
    u->dctl = DCTL_SDIS;
    u->doepctl[0] = 0x8000;
    u->diepctl[0] = 0x8000;
    if (u->irq) {
        otg_irq(u);
        otg_alive(u, false);
    }
}

/* ---- the chip ---- */

bool at32_periph_read(GD32State *s, unsigned page, unsigned reg, uint32_t *v)
{
    At32 *a = s->at;
    int bus = spi_bus_of(s, page);

    if (bus) {
        *v = spi_read(a, bus, reg);
        return true;
    }
    switch (page) {
    case UART5_PAGE:
        *v = s->at32 == AT32_F403A ? gd32_usart_f303_read(s, reg) : 0xc0;
        return true;
    case USART1_PAGE: case USART2_PAGE: case USART3_PAGE: case UART4_PAGE:
        *v = reg == 0 ? 0xc0 : 0;               /* nothing on these lines: a byte is "sent" at once, none comes */
        return true;
    case CAN2_PAGE:
        if (s->at32 != AT32_F403A) {
            return false;
        }
        *v = bxcan_read(&s->can0, reg, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return true;
    case IOMUX_PAGE:
        if (reg < 0x20) {
            return false;                       /* the F1's own (the pins' interrupt lines are there) */
        }
        *v = reg < 0x40 ? a->iomux[reg / 4] : 0;
        return true;
    case ACC_PAGE:
        *v = reg < 0x20 ? a->acc[reg / 4] : 0;
        return true;
    case CRM_PAGE:
        if (reg < 0x40 && reg != 0x24) {
            return false;                       /* as the F1's RCC */
        }
        *v = reg < 0x100 ? a->crm[reg / 4] : 0;
        if (reg == 0x24) {
            *v |= (*v & 1) << 1;                /* the low-speed oscillator is stable when enabled */
        }
        return true;
    case FLASH_PAGE:
        *v = flash_reg_read(s, reg);
        return true;
    case TMR2_PAGE: case TMR5_PAGE:
        if (s->at32 != AT32_F415) {
            return false;
        }
        *v = coil_tmr_read(a, page == TMR5_PAGE, reg);
        return true;
    }
    return false;
}

bool at32_periph_write(GD32State *s, unsigned page, unsigned reg, uint32_t val)
{
    At32 *a = s->at;
    int bus = spi_bus_of(s, page);

    if (bus) {
        spi_write(a, bus, reg, val);
        return true;
    }
    switch (page) {
    case UART5_PAGE:
        if (s->at32 == AT32_F403A) {
            gd32_usart_f303_write(s, reg, val);
        }
        return true;
    case USART1_PAGE: case USART2_PAGE: case USART3_PAGE: case UART4_PAGE:
        return true;
    case CAN2_PAGE:
        if (s->at32 != AT32_F403A) {
            return false;
        }
        bxcan_write(&s->can0, reg, val, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return true;
    case IOMUX_PAGE:
        if (reg < 0x20) {
            return false;
        }
        if (reg < 0x40) {
            a->iomux[reg / 4] = val;
        }
        return true;
    case ACC_PAGE:
        if (reg < 0x20) {
            a->acc[reg / 4] = val;
        }
        return true;
    case CRM_PAGE:
        if (reg < 0x40 && reg != 0x24) {
            return false;
        }
        if (reg < 0x100) {
            a->crm[reg / 4] = val;
        }
        return true;
    case FLASH_PAGE:
        flash_reg_write(s, reg, val);
        return true;
    case TMR2_PAGE: case TMR5_PAGE:
        if (s->at32 != AT32_F415) {
            return false;
        }
        coil_tmr_write(a, page == TMR5_PAGE, reg, val);
        return true;
    }
    return false;
}

void at32_reset(GD32State *s)
{
    At32 *a = s->at;

    memset(a->crm, 0, sizeof(a->crm));
    memset(a->iomux, 0, sizeof(a->iomux));
    memset(a->acc, 0, sizeof(a->acc));
    memset(a->spi, 0, sizeof(a->spi));
    memset(&a->t2, 0, sizeof(a->t2));
    memset(&a->t5, 0, sizeof(a->t5));
    a->t2.reg[TMR_PR] = a->t5.reg[TMR_PR] = 0xffff;
    if (a->coil_timer) {
        coil_arm(a);
    }
    if (a->otg) {
        otg_reset(a->otg);
    }
}

void at32_connect(GD32State *s, Object *owner, const char *name, DeviceState *armv7m)
{
    At32 *a = s->at;
    int i;

    if (s->at32 == AT32_F403A) {
        for (i = 0; i < 4; i++) {
            s->can_irq[i] = qdev_get_gpio_in(armv7m, CAN2_IRQ + i);     /* the bridge's bus is CAN2 */
        }
    } else {
        g_autofree char *n_otg = g_strdup_printf("%s.usb-otg", name);

        a->coil_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, coil_expired, a);
        a->t5_irq = qdev_get_gpio_in(armv7m, TMR5_IRQ);
        memory_region_init_io(&a->otg->io, owner, &otg_ops, a->otg, n_otg, OTG_SIZE);
        memory_region_add_subregion(&s->mem, OTG_BASE, &a->otg->io);
        a->otg->irq = qdev_get_gpio_in(armv7m, OTG_IRQ);
    }
}

static At32 *at32_new(GD32State *s, int kind)
{
    At32 *a = g_new0(At32, 1);

    s->at32 = kind;
    s->at = a;
    a->chip = s;
    return a;
}

void at32f403a(GD32State *s, int index, Chardev *usb)
{
    At32 *a;

    /* an F1's USB device controller, and a chip that sleeps between its timers (stm32_usbfs.c) */
    stm32f103(s, index, usb);
    a = at32_new(s, AT32_F403A);
    s->flash_size = 1 * MiB;
    s->sram_size = 96 * KiB;
    s->us_irqn = UART5_IRQ;
    a->flash_sector = 2048;
}

void at32f415(GD32State *s, int index, Chardev *usb)
{
    /* the chip's own number, which Klipper gives as its USB serial number: made up, one for each chip of a printer */
    uint8_t uid[12] = { 's', 'c', 'r', 'i', 'b', 'b', 'l', 'e', 'r', 0, 0, index };
    At32 *a = at32_new(s, AT32_F415);
    Otg *u = g_new0(Otg, 1);

    gd32_whole(s, uid, 256 * KiB);
    s->sram_size = 32 * KiB;
    icount_idle_catch_up = true;                /* Klipper sleeps between its timers: see stm32f103() */
    a->flash_sector = 1024;
    a->otg = u;
    u->chip = s;
    qemu_chr_fe_init(&u->chr, usb, &error_abort);
    qemu_chr_fe_set_handlers(&u->chr, otg_cable_can_receive, otg_cable_receive, otg_cable_event, NULL, u, NULL, true);
}
