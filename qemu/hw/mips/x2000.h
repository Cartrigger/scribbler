/*
 * Ingenic X2000E system-on-chip, as found on Creality's Nebula Pad and K1 mainboards, and the
 * parts of it its successor, the X2600 (FlashForge Creator 5), shares (x2600.c, x2600.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MIPS_X2000_H
#define HW_MIPS_X2000_H

#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/sd/sdhci.h"
#include "hw/i2c/i2c.h"
#include "target/mips/cpu.h"

#define X2000_NCPU      2
#define X2000_NIRQ      64
#define X2000_NGPIO     5           /* ports A to E */
#define X2000_NUART     10          /* the most of either chip (the X2600 has 8) */
#define X2000_EXT_HZ    24000000    /* the crystal */

/* interrupt numbers (dt-bindings/interrupt-controller/x2000-irq.h) */
#define X2000_IRQ_GPIO0 17          /* port n: 17 - n */
#define X2000_IRQ_MSC1  36
#define X2000_IRQ_MSC0  37
#define X2000_IRQ_UART0 47          /* UART n: 47 - n */
#define X2000_IRQ_MSC2  48
#define X2000_IRQ_I2C0  61          /* I2C n: 61 - n */
#define X2000_IRQ_GMAC0 55
#define X2000_IRQ_OTG   1

/* physical addresses */
#define X2000_CPM       0x10000000
#define X2000_INTC      0x10001000
#define X2000_TCU       0x10002000
#define X2000_GPIO      0x10010000
#define X2000_UART      0x10030000
#define X2000_I2C       0x10050000
#define X2000_GMAC0     0x134b0000
#define X2000_OTG       0x13500000
#define X2000_OST       0x12000000
#define X2000_CORE_OST  0x12100000
#define X2000_CCU       0x12200000
#define X2000_CORE_INTC 0x12300000
#define X2000_BOOTRAM   0x12400000
#define X2000_DDR_PHY   0x13010000
#define X2000_MSC0      0x13450000
#define X2000_MSC1      0x13460000
#define X2000_MSC2      0x13490000
#define X2000_DDRC      0x134f0000
#define X2000_BOOTROM   0x1fc00000

#define TYPE_X2000_MACHINE MACHINE_TYPE_NAME("x2000e")
OBJECT_DECLARE_TYPE(X2000State, X2000MachineClass, X2000_MACHINE)

/*
 * Where the two chips differ in the parts they share (x2000_soc.c, x2000.c): a few blocks sit
 * elsewhere, there are more or fewer of some, and the X2600 has twice the memory, its second
 * half high up in the physical map.  Everything else - interrupt controller, core control
 * unit, timers, UARTs, MSC, I2C, display - is at the same place and works the same way.
 */
typedef struct X2000Layout {
    hwaddr gpio;                    /* port A's registers */
    hwaddr gpio_port;               /* from one port's registers to the next */
    bool gpio_port_shadow;          /* each port has shadow registers of its own (X2600), not the common port Z */
    hwaddr tcu;                     /* timer unit; the watchdog's registers at its start */
    hwaddr efuse;
    int nuart, ni2c, nmsc;
    int irq_i2c0;                   /* I2C n's interrupt: irq_i2c0 - n */
    uint32_t uart_hz;               /* the UARTs' clock as the kernel's divisors take it */
    hwaddr usb_host;                /* a second DWC2, host only (X2600), and its interrupt; 0: none */
    int irq_usb_host;
    uint64_t ram_max;               /* the first 256 MiB at 0, the rest at ram_high */
    hwaddr ram_high;
} X2000Layout;

extern const X2000Layout x2000_layout;

struct X2000MachineClass {
    MachineClass parent_class;
    int console_uart;               /* the UART the board's serial console is on */
    bool ns2009;                    /* resistive touch panel (Nebula Pad) */
    bool gt9xx;                     /* capacitive touch panel (K1) */
    uint32_t rotate;                /* how the screen is mounted: the window's turn unless told otherwise */
    int wifi_wake_gpio;             /* the Wi-Fi chip's interrupt line to the SoC (WL_HOST_WAKE): GPIO number */
    int buzzer_gpio;                /* a buzzer that sounds while this pin is high: GPIO number; 0: none */
    bool sdio_wifi;                 /* the Wi-Fi chip on MSC1 (Creality's boards) */
    const X2000Layout *soc;         /* X2000E (default) or X2600 */
    bool (*boot)(X2000State *s);    /* starts core 0 at reset; default: the boot ROM's way, from the SPL */
};

typedef struct X2000Gpio {
    uint32_t in;                    /* levels driven from outside */
    uint32_t intr, mask, pat1, pat0, flag;
    uint32_t other[0x200 / 4];      /* pulls, drive strength... (the X2600's go up to 0x1a0) */
    uint32_t shadow[4];             /* X2600: the port's own shadow of intr, mask, pat1, pat0, */
    uint32_t shadow_set[4];         /* ... and which of their bits were written since the last load */
    uint32_t level;                 /* last computed pin levels */
} X2000Gpio;

typedef struct X2000CoreOst {
    X2000State *s;
    int cpu;
    uint32_t ccr, er, fr, mr, dfr;
    uint64_t cnt;                   /* count at 'since' */
    int64_t since;                  /* virtual-clock time of 'cnt' */
    QEMUTimer *timer;
} X2000CoreOst;

struct X2000State {
    MachineState parent_obj;

    const X2000Layout *soc;         /* the chip's layout (the class's) */
    MIPSCPU *cpu[X2000_NCPU];
    Clock *cpuclk;
    MemoryRegion bootram, bootrom, ram_low, ram_high;
    MemoryRegion io_other, io_cpm, io_tcu, io_rtc, io_gpio, io_ost, io_core_ost, io_ccu,
                 io_intc, io_core_intc, io_ddr_phy, io_ddrc;
    GHashTable *other;              /* registers of devices not modelled: read back what was written */
    I2CBus *i2c[6];
    SDHCIState *msc[3];
    bool msc_acmd23[3];             /* "auto CMD23" chosen in the transfer mode register */
    BlockBackend *emmc;
    uint32_t erase_start, erase_end;    /* sectors named by the eMMC erase commands */
    qemu_irq irq[X2000_NIRQ];       /* interrupt inputs, for the devices */
    qemu_irq gpio_in[X2000_NGPIO * 32];
    qemu_irq gpio_out[X2000_NGPIO * 32];

    /* CPM: clocks, power, reset */
    uint32_t cpm[0x1000 / 4];
    uint32_t reset_status;          /* what the next reset writes to the reset status register */
    bool usb_boot;                  /* the boot ROM waits for a computer on USB */

    /* TCU: only the watchdog */
    uint32_t tcu[0x1000 / 4];
    QEMUTimer *wdt_timer;
    int64_t wdt_since;
    uint64_t tcu_cnt;               /* its 64-bit counter of crystal ticks */
    int64_t tcu_since;
    uint32_t rtc[0x100 / 4];

    /* interrupt controller: raw lines, one mask per core */
    uint32_t irq_raw[2];
    uint32_t irq_mask[X2000_NCPU][2];

    /* core control unit */
    uint32_t ccu[0x1000 / 4];
    uint32_t mailbox[X2000_NCPU];
    bool in_reset[X2000_NCPU];

    /* system timer and the per-core timers */
    uint32_t ost_ccr, ost_er, ost_latch;
    uint64_t ost_cnt;
    int64_t ost_since;
    X2000CoreOst core_ost[X2000_NCPU];

    X2000Gpio gpio[X2000_NGPIO];
    uint32_t gpio_shadow[4];        /* port Z: intr, mask, pat1, pat0 */
    uint32_t gpio_shadow_set[4];    /* ... and which of their bits were written since the last load */

    uint32_t ddr[3][0x1000 / 4];    /* memory PHY (two pages), memory controller */

    struct X2000Dpu *dpu;           /* display controller */
    struct X2000Vpu *vpu;           /* video unit (JPEG decoder) */
    uint32_t rotate;                /* the window shows the picture turned clockwise by 0, 90, 180 or 270 degrees */
    bool ethernet;                  /* the board has its Ethernet socket and PHY fitted (K1 Max) */
    char *cfs, *cfs_link, *cfs_store;  /* the CFS-C kit's USB-to-CAN adapter on it, with box and cutter module (x2000_cfsc.c) */
    char *cfs_usb;                  /* "ch341": instead, the K1 CFS kit's CH340 cable with an RS-485 line (x2000_ch341.c) */
    char *usb_hub;                  /* the hub in front of the USB port: "usb2" (default), "usb1" (QEMU's usb-hub), "none" */
    uint32_t usb_hub_ports;         /* its ports (default 7) */
    char *rs485_unit;               /* ... and the units at its far end in emulators of their own (ID:ID...) */
    struct X2000Eth *eth;           /* the Ethernet PHY and its trace (x2000_eth.c), with ethernet=on */
    char *eth_trace;                /* file the trace goes to (none: no trace) */
    char *eth_trace_pins;           /* pins whose changes it records: "all", ports "PC", pins "PB28", comma-separated */
    char *eth_phy_reset, *eth_phy_power;   /* the PHY's reset pin (default PC05); a pin its supply follows (what-if) */
    bool eth_phy_wedge;             /* what-if: a PHY re-powered with its reset line high stops answering MDIO */
};

struct USBBus;
void x2000_ch341_plug(Object *machine, struct USBBus *bus, const char *cfs, const char *link, const char *store, const char *units);

#define TYPE_X2000_MSC "x2000-msc"
#define TYPE_X2000_WIFI "x2000-wifi"         /* the Wi-Fi chip's -nic model (../misc/scribbler_bcm43430.c) */

/* x2000.c: the machine's common set-up, for the X2600 boards' own (x2600.c) to build on */
void x2000_init(MachineState *ms);

/* x2000_soc.c */
void x2000_soc_init(X2000State *s, MemoryRegion *sysmem);
void x2000_soc_reset(X2000State *s);
void x2000_update_irq(X2000State *s);

/* x2000_eeprom.c */
void x2000_bl24c16_init(X2000State *s, I2CBus *bus);

/* x2000_touch.c */
void x2000_ns2009_init(X2000State *s, I2CBus *bus);
void x2000_gt9xx_init(X2000State *s, I2CBus *bus, int int_gpio, unsigned width, unsigned height);


/* x2000_eth.c */
struct NPCMGMACState;
int x2000_pin_number(const char *name);
void x2000_eth_init(X2000State *s, struct NPCMGMACState *gmac);
void x2000_eth_gpio(X2000State *s, int port);
void x2000_eth_cpm(X2000State *s, hwaddr reg, uint32_t old, uint32_t val);
bool x2000_eth_up(X2000State *s);

/* x2000_dpu.c */
void x2000_dpu_init(X2000State *s, MemoryRegion *sysmem);
void x2000_dpu_reset(X2000State *s);

/* x2000_vpu.c */
void x2000_vpu_init(X2000State *s, MemoryRegion *sysmem);
void x2000_vpu_reset(X2000State *s);

#endif
