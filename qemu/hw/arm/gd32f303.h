/*
 * GigaDevice GD32F303 (Cortex-M4, 120 MHz), as far as Creality's Klipper firmware for the
 * Ender-3 V3 KE mainboard uses it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_GD32F303_H
#define HW_ARM_GD32F303_H

#include "hw/arm/armv7m.h"
#include "chardev/char-fe.h"
#include "bxcan.h"

#define GD32_HZ         120000000
#define GD32_NPORT      7           /* ports A to G: an F303's and an E230's */
#define GD32_PORTS      11          /* ports A to K: an H737's (it has no port I) */
#define GD32_PIN(port, n)   (((port) - 'A') * 16 + (n))     /* as Klipper numbers them */

typedef struct GD32State GD32State;
typedef struct GD32H7 GD32H7;

/*
 * the families Creality's boards use: F303 (Cortex-M4, 120 MHz), E230 (Cortex-M23, 72 MHz) and
 * H737 (Cortex-M7, 600 MHz; what only it has is in gd32h737.c); and Nations' N32G455 and
 * N32G430 (Cortex-M4F, 144 and 128 MHz; FlashForge's Creator 5: n32g4xx.c)
 */
typedef enum { GD32_F303, GD32_E230, GD32_H737, GD32_N32G455, GD32_N32G430 } GD32Family;

typedef struct GD32Timer {
    struct GD32State *chip;
    int n;
    uint32_t reg[0x50 / 4];
    int64_t t0;                     /* when the count was 0, in the machine's time */
    QEMUTimer *timer;
    qemu_irq irq;
} GD32Timer;

typedef struct GD32Port {
    uint64_t ctl;                   /* four mode bits a pin (F303) */
    uint32_t mode, pud, omode;      /* E230: two mode bits and two pull bits a pin, open-drain pins */
    bool e230;
    uint32_t octl;
    uint16_t ext_drive, ext_level;  /* what the board drives */
    uint16_t pulled, idle;          /* pins with a pull resistor on the board, and which way it pulls */
    uint16_t out_drive, out_level;  /* what the chip drives, as last told to the board */
} GD32Port;

struct GD32State {
    GD32Family family;
    uint32_t hz;                    /* CPU clock */
    ARMv7MState armv7m;
    MemoryRegion mem;               /* this chip's address space: a board can carry several chips */
    MemoryRegion flash, flash_alias, sram;
    MemoryRegion io_periph, io_gpio, io_systick, io_dwt;
    Clock *sysclk;

    /* the board */
    void *board;
    void (*pin_out)(void *board, int pin, int level);   /* level -1: the chip stopped driving it */
    /* 0..4095; an H737 has three converters: channel is 32 * the converter's number + its input */
    unsigned (*adc_read)(void *board, int channel);
    /*
     * An H737 drives motors itself (gd32h737.c): its motor "motor" (0 to 2; the one whose step
     * "pin" is PJ0, PJ4, PJ8) had `volts` across its two coils for `seconds` (driven false: the
     * bridges are off); the board says what the two current-sense inputs read now, in volts.
     */
    void (*motor_sense)(void *board, int motor, bool driven, const double volts[2], double seconds, double sense[2]);
    /* an H737 times a signal's edges on a timer's capture input (gd32h737.c): its frequency on that pin, Hz; 0: none */
    double (*capture_hz)(void *board, int pin);
    /* what crosses the chip's line to the printer's system, either way (printer_boards.c reads Klipper's deadlines in it) */
    void (*line_bytes)(void *board, bool to_chip, const uint8_t *buf, int size);

    /* SysTick and the cycle counter, from one count of CPU cycles */
    uint32_t st_ctrl, st_load;
    bool st_armed;
    int64_t st_val_wait_ns;             /* each read of SysTick's count a busy wait's step of so many ns (0: not; a unit's chip) */
    bool st_skip;                       /* a busy wait on SysTick: the time skipped to its end (the E230; systick_read()) */
    uint64_t st_zero_at;            /* cycle at which the count reaches zero */
    int64_t cyc_offset;
    uint32_t dwt_ctrl;
    QEMUTimer *st_timer;
    qemu_irq st_irq;

    uint32_t rcu[0x40 / 4], pmu[2], fmc[0x10 / 4], afio[0x20 / 4], fwdgt[4];
    /* F303: interrupts from pin edges (EXTI; gd32f303.c) */
    uint32_t exti[0x18 / 4];
    uint16_t exti_level;            /* the level of each line's pin when last looked at */
    qemu_irq exti_irq[7];           /* lines 0, 1, 2, 3, 4, 5 to 9, 10 to 15 */
    GD32Port port[GD32_PORTS];
    int nport;                      /* how many of them this chip has */
    uint32_t adc[0x100 / 4];

    /* USART1 */
    CharFrontend chr;
    uint8_t us_tx[65536];           /* sent by the chip, not yet taken by whoever listens */
    uint32_t us_tx_len;
    unsigned us_sent;               /* bytes the chip has sent since its reset (a whole chip: gd32_whole()) */
    QEMUBH *us_tx_bh;
    unsigned us_tx_watch;
    uint32_t us_stat, us_ctl[3], us_baud;
    uint32_t us_fcs;                /* H737: the FIFO's control and status register */
    uint32_t us_clk;                /* the clock the baud rate is divided from, Hz; 0: not worked out */
    uint8_t us_rx;
    qemu_irq us_irq;
    bool us_paced;                  /* bytes come in at the line's speed (gd32_line_rate()) */
    int64_t us_rx_free_at;          /* when the byte now coming in is in, in the machine's time */
    QEMUTimer *us_rx_timer;

    /* USART2: on some tool head boards the line to a board behind the chip (gd32_behind()) */
    struct Rs485Line *u2_line;
    uint32_t u2_ctl[3], u2_baud;
    uint8_t u2_rx[1024];            /* what the board behind has said, not yet read */
    int u2_len, u2_at;
    int64_t u2_due;                 /* when the next of those bytes has come in, in the machine's time */

    /* Creality's boot loader, played on the serial line (see gd32f303.c) */
    bool boot_have;                 /* the chip has one (gd32_boot_loader()) */
    bool boot;                      /* it has the line now, the firmware has not */
    bool boot_frame;                /* in the firmware's time: inside one of Klipper's messages */
    int boot_cmd;                   /* a command's first byte, waiting for its complement; -1 none */
    unsigned boot_left;             /* bytes still to come of Klipper's message */
    bool boot_first;                /* ... the next byte is its second, the sequence number */
    char boot_version[25];
    char boot_hw[13];               /* the loader's own half of the version ("mcu0_120_G32"); "": boot_version as given */
    char *boot_flash_path;          /* where a program written through the loader is kept (NULL: not kept) */
    uint8_t *boot_prog;             /* a program coming in through the loader (01 fe) */
    uint32_t boot_prog_len, boot_prog_got;
    unsigned boot_lenbytes;         /* of the 4 length bytes and their check sum, how many have come */
    uint8_t boot_lenbuf[5];
    unsigned boot_chunk_got;        /* bytes of the chunk now coming in, its check sum included */
    bool boot_receiving;            /* a program is coming in: its length (boot_lenbytes < 5), then its chunks */
    bool boot_new;                  /* a program was written: 02 fd restarts the chip into it */
    bool boot_partial;              /* a program began to come and did not all come: no program to start */
    QEMUTimer *boot_reset_timer;

    /* E230: TIMER2, the 16-bit counter Klipper keeps time with */
    uint32_t t2_ctl0, t2_inten, t2_intf, t2_psc, t2_car;
    uint16_t t2_cnt;                /* the count at t2_since */
    uint64_t t2_since;              /* in CPU cycles */
    uint32_t t2_ch0cv;              /* channel 0's compare value (Kalico's next interrupt) */
    uint64_t t2_up_at, t2_cc_at;    /* in ticks: when the count reaches the reload value, CH0CV */
    QEMUTimer *t2_timer;
    qemu_irq t2_irq;

    struct GD32H7 *h7;              /* H737: the rest of the chip (gd32h737.c) */

    /* an F303 that runs a whole program of its own (gd32_whole(); gd32f303.c says what that adds) */
    bool whole;
    uint32_t flash_size;
    uint8_t uid[12];
    MemoryRegion sysmem;
    uint64_t cyc_base;              /* CPU cycles counted up to cyc_t0; since then at `hz` */
    int64_t cyc_t0;
    void (*flash_changed)(void *board);                 /* the firmware has erased or written flash */
    void (*dma_frame)(void *board, int channel, const uint16_t *data, int n);   /* what a DMA0 channel has sent, at its end */
    bool fmc_locked;
    int fmc_key;
    uint32_t fmc_stat, fmc_ctl, fmc_addr;
    unsigned flash_writes;
    GD32Timer tim[6];               /* TIMER1 to TIMER6 */
    GD32Timer tim0;                 /* TIMER0, the advanced timer: PWM only (the CFS box's hub motor) */
    struct GD32Dma {
        uint32_t ctl, cnt, paddr, maddr;
        unsigned done;
    } dma_ch[7];
    uint32_t dma_intf;
    qemu_irq dma_irq[7];
    uint16_t dma_buf[256];
    uint32_t adc12[2][0x100 / 4];   /* ADC1, ADC2: as ADC0; the board reads their inputs as 32 + n, 64 + n */
    uint32_t uart_stub[3][0x100 / 4];   /* USART0, UART3, UART4: kept, nothing on their lines */
    BxCan can0;                     /* CAN0 (bxcan.c); its bus is the board's (can_sent, gd32_can_receive()) */
    QEMUTimer *can_timer;
    qemu_irq can_irq[4];
    void (*can_sent)(void *board, const BxCanFrame *f);
    bool us_cut;                    /* USART1's cable is out: nothing comes, nothing goes */
    uint32_t us_ctl3, us_rt, us_stat1;      /* USART1's receiver timeout */
    QEMUTimer *us_rt_timer;
    uint8_t rxq[4096];              /* USART1: what has come and waits its turn (usart_feed()) */
    unsigned rxq_head, rxq_len;
    /* USART1: what has come from the other end before this emulator's time had reached the moment it came (usart_hold_run()) */
    uint8_t hq[8192];
    int64_t hq_at[8192];            /* ... each byte's moment, in the machine's time */
    unsigned hq_head, hq_len;
    bool hq_off, hq_busy;
    QEMUTimer *hq_timer;
    uint64_t hq_held;               /* bytes that had to wait, and the longest wait, ns (for the state line) */
    int64_t hq_longest;

    /* an STM32F103 (stm32f103(); stm32_usbfs.c): such a whole chip with ST's USB device controller and SPI2 */
    bool stm32;
    struct Stm32Usb *usb;
    uint8_t (*spi_byte)(void *board, uint8_t out);      /* SPI2 sent a byte: what came back on the bus */

    /* an Artery AT32F403A or AT32F415 (at32f403a(), at32f415(); at32.c): such a whole chip with Artery's own parts */
    int at32;                       /* 0: not one; else AT32_F403A, AT32_F415 */
    struct At32 *at;
    uint32_t sram_size;             /* 0: an F303's 64 KiB */
    int us_irqn;                    /* 0: USART1's own interrupt; else the one of the UART that stands in its place */
    /* a byte sent on SPI bus `bus` (1..4, the chip's numbering): what came back */
    uint8_t (*spi_bus_byte)(void *board, int bus, uint8_t out);
    /* the coil of a nozzle's probe on the pin a timer counts (at32.c, "the coil"): its frequency now, Hz; 0: none */
    double (*count_hz)(void *board, int pin);
    /* an H737 on the FlashForge Creator 5's mainboard, not Creality's K3's (gd32h737_creator5()) */
    bool h7_creator5;
    struct N32 *n32;                /* N32G455, N32G430: the rest of the chip (n32g4xx.c) */
    /* a byte the chip sent on a second serial port (an N32G455's USART2 or USART3: its stepper driver; n32g4xx.c) */
    void (*uart_out)(void *board, int uart, uint8_t byte);
    /* ... and for how long from now it cannot change, ns (0: it may at any moment; no such function: likewise) */
    int64_t (*count_steady)(void *board, int pin);
    /* a chip without a program (gd32_sim()): where the bytes of its line go instead of to a firmware */
    void (*sim_rx)(void *board, const uint8_t *buf, int size);
};

/*
 * Before gd32_init(): this F303 is a whole chip - clock by its RCU, flash that can be written,
 * its number and flash size readable, timers, DMA0, CAN0 (bxcan.c).
 */
void gd32_whole(GD32State *s, const uint8_t uid[12], uint32_t flash_size);
void gd32_usart_cut(GD32State *s, bool cut);
/* a whole chip: a frame from another node on CAN0's bus; false when its filters or state do not take it */
bool gd32_can_receive(GD32State *s, const BxCanFrame *f);
uint8_t *gd32_flash(GD32State *s);  /* the flash's contents, from 0x08000000 */

void gd32_init(GD32State *s, Object *owner, const char *name, GD32Family family, Chardev *usart);
/* Klipper firmware as Creality ships it: the application, started the way their boot loader does */
void gd32_load_app(GD32State *s, const char *file);
/*
 * A whole firmware image into the flash: Intel HEX (each record says where it goes) or, any
 * other file, raw at RAW_AT; the lowest address written (the image's vector table)
 */
uint32_t gd32_load_image(GD32State *s, const char *file, uint32_t raw_at);
void gd32_reset(GD32State *s);
/* the chip has Creality's boot loader, which gives VERSION as the board's and the firmware's (25 characters) */
void gd32_boot_loader(GD32State *s, const char *version);
/*
 * ... and it takes a new program (01 fe): kept in FLASH_PATH, started on 02 fd; it says HW
 * ("mcu0_120_G32") as its own half of the version and the program's own (at 0x200) as the other
 */
void gd32_boot_loader_writable(GD32State *s, const char *hw, const char *flash_path);
/* what hangs on the chip's USART2: the boards of this description (t113_rs485.h); false if it cannot be read */
bool gd32_behind(GD32State *s, const char *description, char **bad);
/* bytes come in no faster than the line's baud rate carries them (see usart_rx_timer()) */
void gd32_line_rate(GD32State *s, bool on);
uint64_t gd32_cycles(GD32State *s);                     /* CPU cycles since power-on */
int64_t gd32_cycles_time(GD32State *s, uint64_t cyc);   /* when that count is (or was) `cyc`, in the machine's time */
void gd32_set_pin(GD32State *s, int pin, int level);    /* the board drives a pin; -1: lets go */
void gd32_capture(GD32State *s, int pin);                /* ... and the edge it just made there, for a timer that captures on that pin */
void gd32_set_idle(GD32State *s, int pin, int level);
int gd32_get_pin(GD32State *s, int pin);                /* the level on a pin */
int gd32_pin_pull(GD32State *s, int pin);               /* the chip's own pull resistor there: 1 up, 0 down, -1 none */

/*
 * An STM32F103 (stm32_usbfs.c).  Before gd32_init(), in place of gd32_whole(): chip number
 * `index` of its printer (its unique number is made from it), its USB port on `usb`.
 * The family given to gd32_init() is GD32_F303, whose registers the two chips share.
 */
typedef struct Stm32Usb Stm32Usb;
void stm32f103(GD32State *s, int index, Chardev *usb);
void stm32_load(GD32State *s, const char *file);        /* the firmware: the chip's flash from its start */
void stm32_connect(GD32State *s, DeviceState *armv7m);
void stm32_reset(GD32State *s);
bool stm32_periph_read(GD32State *s, unsigned page, unsigned reg, uint32_t *v);
bool stm32_periph_write(GD32State *s, unsigned page, unsigned reg, uint32_t val);

/*
 * Artery's AT32F403A and AT32F415 (at32.c).  Before gd32_init(), in place of gd32_whole(): chip
 * number `index` of its printer, its USB port on `usb` (NULL: nothing plugged in).  The family
 * given to gd32_init() is GD32_F303.  An F403A's line to the printer is its UART5, on the
 * character device given to gd32_init(); an F415's is its USB port alone.
 */
enum { AT32_F403A = 403, AT32_F415 = 415 };
void at32f403a(GD32State *s, int index, Chardev *usb);
void at32f415(GD32State *s, int index, Chardev *usb);
void at32_connect(GD32State *s, Object *owner, const char *name, DeviceState *armv7m);
void at32_reset(GD32State *s);
uint32_t at32_sys_hz(GD32State *s);
bool at32_periph_read(GD32State *s, unsigned page, unsigned reg, uint32_t *v);
bool at32_periph_write(GD32State *s, unsigned page, unsigned reg, uint32_t val);
/* the F303's USART1 and timers, for a chip that has them at other addresses (and the N32s: n32g4xx.c) */
uint32_t gd32_usart_f303_read(GD32State *s, unsigned reg);
void gd32_usart_f303_write(GD32State *s, unsigned reg, uint32_t val);
uint32_t gd32_tim_clk(GD32State *s);

/* a chip without a program: a model of its firmware has its line and its pins (gd32f303.c, "a chip without a program") */
void gd32_sim(GD32State *s, void (*rx)(void *board, const uint8_t *buf, int size));
void gd32_sim_send(GD32State *s, const uint8_t *buf, int len);
void gd32_sim_pin(GD32State *s, int pin, int level, bool pull);

/* register layouts the H737 shares with the E230, for gd32h737.c, and the N32s with either (n32g4xx.c) */
uint32_t gd32_gpio_e230_read(GD32State *s, int n, unsigned reg);
void gd32_gpio_e230_write(GD32State *s, int n, unsigned reg, uint32_t val);
uint32_t gd32_usart_e230_read(GD32State *s, unsigned reg);
void gd32_usart_e230_write(GD32State *s, unsigned reg, uint32_t val);
uint32_t gd32_gpio_f303_read(GD32State *s, int n, unsigned reg);
void gd32_gpio_f303_write(GD32State *s, int n, unsigned reg, uint32_t val);

#endif
