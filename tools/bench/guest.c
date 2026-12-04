/*
 * The timing benchmark's guest (`scribbler timing --emulators`): a program of our own for the
 * emulated controller chip (-M printer-boards, a GD32F303), so that the benchmark needs no
 * maker's firmware.  It does what a controller's firmware does when nothing prints, as far as the
 * emulator's timing goes: it sleeps (WFI) between a timer interrupt every half millisecond -
 * SysTick used as a one-shot and armed again in its handler, as Klipper does - and answers on
 * its serial line from the receive interrupt.
 *
 *   to the chip: any byte      from the chip: 9 bytes - that byte, the cycle counter (DWT
 *                              CYCCNT, 120 MHz, so it wraps every 35.8 s), and the
 *                              number of timer interrupts so far; both 32 bits, low byte first
 *
 * Built by build.sh beside this file (zig cc, a Cortex-M3's instructions); linked at 0x08003000,
 * where the emulator puts a chip's application (the first two words: stack and entry).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define REG(a)          (*(volatile unsigned *)(a))
#define USART_STAT      REG(0x40004400)
#define USART_DATA      REG(0x40004404)
#define USART_BAUD      REG(0x40004408)
#define USART_CTL0      REG(0x4000440c)
#define SYST_CTRL       REG(0xe000e010)
#define SYST_LOAD       REG(0xe000e014)
#define SYST_VAL        REG(0xe000e018)
#define NVIC_ISER1      REG(0xe000e104)
#define SCB_VTOR        REG(0xe000ed08)
#define DEMCR           REG(0xe000edfc)
#define DWT_CTRL        REG(0xe0001000)
#define DWT_CYCCNT      REG(0xe0001004)

#define CLOCK_HZ        120000000       /* the emulated chip's, whatever its clock registers say */
#define TICK_CYCLES     (CLOCK_HZ / 2000)
#define USART_IRQ       38

extern unsigned stack_top[];
static volatile unsigned ticks;

void reset(void);

static void tick_arm(void)
{
    SYST_LOAD = TICK_CYCLES;
    SYST_VAL = 0;
    SYST_LOAD = 0;
}

static void systick(void)
{
    ticks++;
    tick_arm();
}

static void send(unsigned char c)
{
    while (!(USART_STAT & 1 << 7)) {
    }
    USART_DATA = c;
}

static void usart(void)
{
    while (USART_STAT & 1 << 5) {
        unsigned char c = USART_DATA;
        unsigned cyc = DWT_CYCCNT, n = ticks, i;

        send(c);
        for (i = 0; i < 4; i++) {
            send(cyc >> 8 * i);
        }
        for (i = 0; i < 4; i++) {
            send(n >> 8 * i);
        }
    }
}

static void other(void)
{
    for (;;) {
    }
}

void reset(void)
{
    SCB_VTOR = 0x08003000;
    DEMCR |= 1 << 24;
    DWT_CTRL |= 1;
    USART_BAUD = CLOCK_HZ / 250000;
    USART_CTL0 = 1 << 13 | 1 << 5 | 1 << 3 | 1 << 2;    /* on, receive interrupt, send, receive */
    NVIC_ISER1 = 1 << (USART_IRQ - 32);
    SYST_CTRL = 7;
    tick_arm();
    for (;;) {
        __asm__ volatile("wfi");
    }
}

__attribute__((section(".vectors"), used))
static void (*const vectors[16 + 60])(void) = {
    (void (*)(void))stack_top, reset, other, other, other, other, other, 0, 0, 0, 0, other, other, 0, other, systick,
    [16 ... 16 + 59] = other,
    [16 + USART_IRQ] = usart,
};
