/*
 * snapmaker-u1: the Linux side of the Snapmaker U1's main board (SPA-0008) - a Rockchip RK3562
 * (four Cortex-A53).  Study and web findings: ~/scribbler-work/src/snapmaker-u1.md.
 *
 * Started with -kernel/-dtb: Snapmaker's own kernel (Rockchip's Linux 6.1) and device tree, as
 * taken out of the update's boot.img, with the root file system on the eMMC image.  There is no
 * boot ROM, DDR blob, BL31, OP-TEE or U-Boot here: PSCI is answered by QEMU, every other call
 * into the secure world (Rockchip's SIP calls, SCMI, OP-TEE) comes back "not supported", and
 * what U-Boot does to the device tree on the board is done to the loaded tree in memory
 * (the memory node and command line by QEMU's loader, the FIQ debugger's serial port here).
 *
 * What is modelled, at the RK3562's addresses (device tree: rk3562-evb2-ddr4-v10, Snapmaker's):
 *   4 x Cortex-A53, GIC-400 0xfe901000, the generic timer (24 MHz)
 *   RAM from 0 (1 GiB: two DDR3 parts on the board, "Size=1024MB" in its loader's log); Linux
 *   is given it from 2 MiB, as on the board
 *   UART0..9 (DesignWare 8250: 0xff210000, 0xff670000 + n * 0x10000); UART0 = the first
 *   -serial, the console (FIQ debugger, ttyFIQ0, 1 500 000 baud); UART6 is the main
 *   controller chip's line (ttyS6)
 *   the eMMC on the DWCMSHC SDHCI host 0xff870000 (-drive if=sd), with the vendor area the
 *   Rockchip driver looks for
 *   CRU (with PMUCRU, 0xff100000), the GRFs (0xff010000..0xff0a0000) and the PMU
 *   (0xff258000): registers written with a mask in the upper half, read back as written;
 *   PLLs start as the loader leaves them and always read "locked"; a power domain's status
 *   and idle acknowledge follow its request
 *   five GPIO banks (the v2 kind: 0xff260000, 0xff620000, 0xff630000, 0xffac0000,
 *   0xffad0000) with interrupts; inputs are set with the property "gpio-in" or over QOM
 *   six I2C controllers (rk3x: 0xff200000, 0xffa00000..0xffa40000); on I2C0 the RK809 power
 *   chip at 0x20 (regulators and clock: registers kept as written)
 *   SARADC 0xff730000: channel 2 is the board's hardware version ladder (property "hwver")
 *   the DesignWare SD host of the Wi-Fi module's SDIO port (0xff890000) with the module on
 *   it, an AMPAK AP6212 (Broadcom BCM43438: ../misc/scribbler_bcm43430.c); its enable line is
 *   GPIO0 A7, its interrupt to the host GPIO0 B0.  The module's Bluetooth side (a UART) is not
 *   modelled.  The machine's "net-links" says whether Wi-Fi has joined a network
 *   timer 0 (0xffa50000): Linux's wake-up timer for idle processors
 *   the chip's one-time memory (OTP 0xff930000): its name and a made-up serial number
 *   USB: the DesignWare USB3 host (xHCI, 0xfe500000) with the board's four-port hub on its
 *   first port (the tool heads' ports), and an EHCI/OHCI pair (0xfed00000, 0xfed40000)
 *   everything else between 0xfe000000 and 4 GiB as registers that read back what was
 *   written; "-d unimp" lists every access to them.
 *
 * GPL-2.0-or-later, as QEMU.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/system.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/char/serial-mm.h"
#include "hw/i2c/i2c.h"
#include "hw/intc/arm_gic.h"
#include "hw/sd/sdhci.h"
#include "hw/sd/sd.h"
#include "hw/usb/hcd-dwc3.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "hw/usb/usb.h"
#include "target/arm/cpu.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "target/arm/gtimer.h"
#include <libfdt.h>
#include "../misc/scribbler_bcm43430.h"

#define RK_NCPU         4
#define RK_NSPI         256
#define RK_IO           0xfe000000u
#define RK_IO_SIZE      0x02000000u     /* up to 4 GiB */
#define RK_GIC_DIST     0xfe901000u
#define RK_GIC_CPU      0xfe902000u
#define RK_GIC_HYP      0xfe904000u
#define RK_GIC_VCPU     0xfe906000u
#define RK_GRF          0xff000000u     /* PMU GRF, system GRF, peripheral GRF, IOC, the PHYs' GRFs */
#define RK_GRF_END      0xff0a0000u
#define RK_CRU          0xff100000u
#define RK_CRU_END      0xff140000u
#define RK_PMU          0xff258000u
#define RK_SARADC       0xff730000u
#define RK_SDHCI        0xff870000u
#define RK_SDMMC1       0xff890000u     /* the Wi-Fi module's SDIO host */
#define RK_OTP          0xff930000u
#define RK_TIMER0       0xffa50000u
#define RK_DWC3         0xfe500000u
#define RK_EHCI         0xfed00000u
#define RK_OHCI         0xfed40000u
#define RK_KERNEL_RAM   0x00200000u     /* what Linux is given starts here: below are the loader's and BL31's places */
#define RK_TIMER_HZ     23809523        /* the board's 24 MHz, in whole nanoseconds a tick (as h616.c) */

/* shared interrupts, as the device tree counts them */
#define RK_IRQ_GPIO0    0               /* + 2 * bank */
#define RK_IRQ_I2C0     12
#define RK_IRQ_UART0    30
#define RK_IRQ_SARADC   40
#define RK_IRQ_TIMER0   45
#define RK_IRQ_SDMMC1   57
#define RK_IRQ_SDHCI    63
#define RK_IRQ_DWC3     149
#define RK_IRQ_EHCI     150
#define RK_IRQ_OHCI     151

static const hwaddr rk_uart[10] = {
    0xff210000, 0xff670000, 0xff680000, 0xff690000, 0xff6a0000, 0xff6b0000, 0xff6c0000, 0xff6d0000, 0xff6e0000,
    0xff6f0000,
};
static const hwaddr rk_gpio[5] = { 0xff260000, 0xff620000, 0xff630000, 0xffac0000, 0xffad0000 };
static const hwaddr rk_i2c[6] = { 0xff200000, 0xffa00000, 0xffa10000, 0xffa20000, 0xffa30000, 0xffa40000 };

/*
 * The PLLs (the "rk3328" kind: CON0 = feedback divider and first post divider, CON1 = reference
 * divider, second post divider, bit 10 "locked", bit 12 integer mode) and the registers that
 * choose between each PLL and the 24 MHz crystal.  As the loader leaves them: Linux reckons
 * every clock from what it reads here.
 */
static const struct { hwaddr con; uint16_t con0, con1; hwaddr mode; int shift; } rk_pll[] = {
    { RK_CRU + 0x000,   84 | 2 << 12, 1 | 1 << 6 | 1 << 12, RK_CRU + 0x600, 0 },        /* APLL 1008 MHz */
    { RK_CRU + 0x060,   99 | 2 << 12, 1 | 1 << 6 | 1 << 12, RK_CRU + 0x600, 2 },        /* GPLL 1188 MHz */
    { RK_CRU + 0x080,   99 | 4 << 12, 1 | 1 << 6 | 1 << 12, RK_CRU + 0x600, 6 },        /* VPLL 594 MHz */
    { RK_CRU + 0x0a0,  250 | 2 << 12, 3 | 1 << 6 | 1 << 12, RK_CRU + 0x600, 8 },        /* HPLL 1000 MHz */
    { RK_CRU + 0x18040, 250 | 2 << 12, 3 | 1 << 6 | 1 << 12, RK_CRU + 0x18380, 0 },     /* CPLL 1000 MHz */
    { RK_CRU + 0x28020, 115 | 3 << 12, 1 | 1 << 6 | 1 << 12, RK_CRU + 0x28380, 0 },     /* DPLL 920 MHz */
};

/* ---- A GPIO bank (Rockchip's second version of the block) ---- */
#define TYPE_RK_GPIO "rk3562-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(RkGpio, RK_GPIO)

struct RkGpio {
    SysBusDevice parent;
    MemoryRegion mmio;
    qemu_irq irq;
    qemu_irq out[32];
    uint32_t dr, ddr, inten, intmask, inttype, polarity, bothedge, debounce, dbclk, dbdiv;
    uint32_t raw;               /* edges seen and not yet acknowledged */
    uint32_t in;                /* the levels on the pins from outside */
    uint32_t in_reset;
};

static uint32_t rk_gpio_ext(RkGpio *g)
{
    return (g->dr & g->ddr) | (g->in & ~g->ddr);
}

static uint32_t rk_gpio_pending(RkGpio *g)
{
    uint32_t level = ~(rk_gpio_ext(g) ^ g->polarity) & ~g->inttype;     /* level kind: at its active level now */

    return (level | (g->raw & g->inttype)) & g->inten;
}

static void rk_gpio_update(RkGpio *g)
{
    qemu_set_irq(g->irq, (rk_gpio_pending(g) & ~g->intmask) != 0);
}

/* the pins went from "before" to what they are: edges of the chosen direction are kept */
static void rk_gpio_edges(RkGpio *g, uint32_t before)
{
    uint32_t now = rk_gpio_ext(g), changed = before ^ now;

    g->raw |= changed & g->inttype & (g->bothedge | ~(now ^ g->polarity));
    rk_gpio_update(g);
}

static void rk_gpio_outputs(RkGpio *g, uint32_t before)
{
    uint32_t now = rk_gpio_ext(g), changed = (before ^ now) & g->ddr;
    int n;

    for (n = 0; changed; n++, changed >>= 1) {
        if (changed & 1) {
            qemu_set_irq(g->out[n], (now >> n) & 1);
        }
    }
}

static void rk_gpio_set_in(void *opaque, int n, int level)
{
    RkGpio *g = opaque;
    uint32_t before = rk_gpio_ext(g);

    g->in = deposit32(g->in, n, 1, level != 0);
    rk_gpio_edges(g, before);
}

static uint64_t rk_gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    RkGpio *g = opaque;
    /* each register in two halves of 16 pins */
    uint32_t *pair[] = { &g->dr, &g->ddr, &g->inten, &g->intmask, &g->inttype, &g->polarity, &g->bothedge,
                         &g->debounce, &g->dbclk };

    if (addr < 0x48) {
        return extract32(*pair[addr >> 3], (addr & 4) ? 16 : 0, 16);
    }
    switch (addr) {
    case 0x48: return g->dbdiv;
    case 0x50: return rk_gpio_pending(g) & ~g->intmask;
    case 0x58: return rk_gpio_pending(g);
    case 0x70: return rk_gpio_ext(g);
    case 0x78: return 0x0101157c;       /* the block's version: 2.1 */
    }
    return 0;
}

static void rk_gpio_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    RkGpio *g = opaque;
    uint32_t *pair[] = { &g->dr, &g->ddr, &g->inten, &g->intmask, &g->inttype, &g->polarity, &g->bothedge,
                         &g->debounce, &g->dbclk };
    uint32_t before = rk_gpio_ext(g), mask = value >> 16, bits = value & mask;

    if (addr < 0x48) {
        /* written with a mask in the upper half */
        uint32_t *r = pair[addr >> 3];
        int shift = (addr & 4) ? 16 : 0;

        *r = (*r & ~(mask << shift)) | (bits << shift);
        if (addr < 0x10) {
            rk_gpio_outputs(g, before);
            rk_gpio_edges(g, before);
        } else {
            rk_gpio_update(g);
        }
    } else if (addr == 0x48) {
        g->dbdiv = value;
    } else if (addr == 0x60 || addr == 0x64) {
        g->raw &= ~(bits << (addr == 0x64 ? 16 : 0));          /* an edge acknowledged */
        rk_gpio_update(g);
    }
}

static const MemoryRegionOps rk_gpio_ops = {
    .read = rk_gpio_read,
    .write = rk_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk_gpio_reset(DeviceState *dev)
{
    RkGpio *g = RK_GPIO(dev);

    g->dr = g->ddr = g->inten = g->intmask = g->inttype = g->polarity = g->bothedge = 0;
    g->debounce = g->dbclk = g->dbdiv = g->raw = 0;
    g->in = g->in_reset;
}

static void rk_gpio_get_in(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &RK_GPIO(obj)->in, errp);
}

/* all 32 pins' levels at once (QOM "in"): how a test or the launcher moves the inputs */
static void rk_gpio_put_in(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    RkGpio *g = RK_GPIO(obj);
    uint32_t value, before = rk_gpio_ext(g);

    if (visit_type_uint32(v, name, &value, errp)) {
        g->in = value;
        rk_gpio_edges(g, before);
    }
}

static void rk_gpio_init(Object *obj)
{
    RkGpio *g = RK_GPIO(obj);

    memory_region_init_io(&g->mmio, obj, &rk_gpio_ops, g, TYPE_RK_GPIO, 0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &g->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &g->irq);
    qdev_init_gpio_in(DEVICE(obj), rk_gpio_set_in, 32);
    qdev_init_gpio_out(DEVICE(obj), g->out, 32);
    object_property_add(obj, "in", "uint32", rk_gpio_get_in, rk_gpio_put_in, NULL, NULL);
}

static const Property rk_gpio_properties[] = {
    DEFINE_PROP_UINT32("in-reset", RkGpio, in_reset, 0),
};

static void rk_gpio_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), rk_gpio_reset);
    device_class_set_props(DEVICE_CLASS(oc), rk_gpio_properties);
}

/* ---- An I2C controller (rk3x), as far as Linux's i2c-rk3x drives it without DMA ---- */
#define TYPE_RK_I2C "rk3562-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(RkI2c, RK_I2C)

#define I2C_CON_EN      (1u << 0)
#define I2C_CON_MODE(c) (((c) >> 1) & 3)
#define I2C_CON_START   (1u << 3)
#define I2C_CON_STOP    (1u << 4)
#define I2C_CON_LASTACK (1u << 5)
#define I2C_MODE_TX     0
#define I2C_MODE_TRX    1       /* send the register's address, start again, receive */
#define I2C_MODE_RX     2
#define I2C_INT_MBTF    (1u << 2)
#define I2C_INT_MBRF    (1u << 3)
#define I2C_INT_START   (1u << 4)
#define I2C_INT_STOP    (1u << 5)
#define I2C_INT_NAKRCV  (1u << 6)

struct RkI2c {
    SysBusDevice parent;
    MemoryRegion mmio;
    I2CBus *bus;
    qemu_irq irq;
    uint32_t con, clkdiv, mrxaddr, mrxraddr, mtxcnt, mrxcnt, ien, ipd, fcnt;
    uint32_t tx[8], rx[8];
    bool address;               /* a start was made: the next bytes begin with the device's address */
    bool busy;                  /* between start and stop on the bus */
};

static void rk_i2c_update(RkI2c *s)
{
    qemu_set_irq(s->irq, (s->ipd & s->ien) != 0);
}

static void rk_i2c_stop(RkI2c *s)
{
    if (s->busy) {
        i2c_end_transfer(s->bus);
        s->busy = false;
    }
}

/* MTXCNT written: that many bytes of the transmit registers go out */
static void rk_i2c_transmit(RkI2c *s)
{
    unsigned n, count = MIN(s->mtxcnt & 0x3f, 32);
    bool nak = false;

    for (n = 0; n < count && !nak; n++) {
        uint8_t byte = s->tx[n / 4] >> (n % 4 * 8);

        if (s->address) {
            s->address = false;
            nak = i2c_start_transfer(s->bus, byte >> 1, byte & 1) != 0;
            s->busy = !nak;
        } else {
            nak = !s->busy || i2c_send(s->bus, byte) != 0;
        }
    }
    s->fcnt = n;
    s->ipd |= I2C_INT_MBTF | (nak ? I2C_INT_NAKRCV : 0);
}

/* MRXCNT written: that many bytes are received into the receive registers */
static void rk_i2c_receive(RkI2c *s)
{
    unsigned n, count = MIN(s->mrxcnt & 0x3f, 32);
    bool nak = false;

    if (s->address) {
        uint8_t addr = (s->mrxaddr >> 1) & 0x7f;

        s->address = false;
        if (I2C_CON_MODE(s->con) == I2C_MODE_TRX) {
            /* the device's register first: up to three bytes, each with a "valid" bit */
            nak = i2c_start_send(s->bus, addr) != 0;
            s->busy = !nak;
            for (n = 0; n < 3 && !nak; n++) {
                if (s->mrxraddr & (1u << (24 + n))) {
                    nak = i2c_send(s->bus, s->mrxraddr >> (n * 8)) != 0;
                }
            }
        }
        if (!nak) {
            nak = i2c_start_recv(s->bus, addr) != 0;
            s->busy = !nak;
        }
    }
    memset(s->rx, 0, sizeof(s->rx));
    for (n = 0; n < count && !nak && s->busy; n++) {
        s->rx[n / 4] |= (uint32_t)i2c_recv(s->bus) << (n % 4 * 8);
    }
    if (!nak && s->busy && (s->con & I2C_CON_LASTACK)) {
        i2c_nack(s->bus);
    }
    s->fcnt = n;
    s->ipd |= nak ? I2C_INT_NAKRCV : I2C_INT_MBRF;
}

static uint64_t rk_i2c_read(void *opaque, hwaddr addr, unsigned size)
{
    RkI2c *s = opaque;

    switch (addr) {
    case 0x00: return s->con;           /* (bits 16-24, the block's version, 0: no automatic stop, no DMA) */
    case 0x04: return s->clkdiv;
    case 0x08: return s->mrxaddr;
    case 0x0c: return s->mrxraddr;
    case 0x10: return s->mtxcnt;
    case 0x14: return s->mrxcnt;
    case 0x18: return s->ien;
    case 0x1c: return s->ipd;
    case 0x20: return s->fcnt;
    }
    if (addr >= 0x100 && addr < 0x120) {
        return s->tx[(addr - 0x100) >> 2];
    }
    if (addr >= 0x200 && addr < 0x220) {
        return s->rx[(addr - 0x200) >> 2];
    }
    return 0;
}

static void rk_i2c_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    RkI2c *s = opaque;

    switch (addr) {
    case 0x00: {
        uint32_t old = s->con;

        s->con = value & 0xffff;
        if (!(s->con & I2C_CON_EN)) {
            break;
        }
        if ((s->con & I2C_CON_START) && !(old & I2C_CON_START)) {
            s->address = true;
            s->ipd |= I2C_INT_START;
        }
        if ((s->con & I2C_CON_STOP) && !(old & I2C_CON_STOP)) {
            rk_i2c_stop(s);
            s->address = false;
            s->ipd |= I2C_INT_STOP;
        }
        break;
    }
    case 0x04: s->clkdiv = value; break;
    case 0x08: s->mrxaddr = value; break;
    case 0x0c: s->mrxraddr = value; break;
    case 0x10:
        s->mtxcnt = value;
        if (s->con & I2C_CON_EN) {
            rk_i2c_transmit(s);
        }
        break;
    case 0x14:
        s->mrxcnt = value;
        if (s->con & I2C_CON_EN) {
            rk_i2c_receive(s);
        }
        break;
    case 0x18: s->ien = value; break;
    case 0x1c: s->ipd &= ~value; break;
    default:
        if (addr >= 0x100 && addr < 0x120) {
            s->tx[(addr - 0x100) >> 2] = value;
        }
        break;
    }
    rk_i2c_update(s);
}

static const MemoryRegionOps rk_i2c_ops = {
    .read = rk_i2c_read,
    .write = rk_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk_i2c_reset(DeviceState *dev)
{
    RkI2c *s = RK_I2C(dev);

    rk_i2c_stop(s);
    s->con = s->clkdiv = s->mrxaddr = s->mrxraddr = s->mtxcnt = s->mrxcnt = s->ien = s->ipd = s->fcnt = 0;
    s->address = false;
    memset(s->tx, 0, sizeof(s->tx));
    memset(s->rx, 0, sizeof(s->rx));
}

static void rk_i2c_init(Object *obj)
{
    RkI2c *s = RK_I2C(obj);

    memory_region_init_io(&s->mmio, obj, &rk_i2c_ops, s, TYPE_RK_I2C, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
}

static void rk_i2c_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), rk_i2c_reset);
}

/*
 * The power chip, a Rockchip RK809 on I2C0 at 0x20: regulators, a 32 kHz clock output, a clock
 * and calendar, the sound codec.  Its identity (0xed, 0xee) is what the kernel's rk808 driver
 * asks first; every other register is kept as written.  Nothing is switched: the board is
 * always powered, and its interrupt line (GPIO0 A3, active low) stays high.
 */
#define TYPE_RK809 "rk3562-rk809"
OBJECT_DECLARE_SIMPLE_TYPE(Rk809, RK809)

struct Rk809 {
    I2CSlave parent;
    uint8_t reg[256];
    uint8_t at;
    bool first;
};

static int rk809_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        RK809(i2c)->first = true;
    }
    return 0;
}

static int rk809_send(I2CSlave *i2c, uint8_t data)
{
    Rk809 *p = RK809(i2c);

    if (p->first) {
        p->at = data;
        p->first = false;
    } else {
        if (p->at != 0xed && p->at != 0xee) {
            p->reg[p->at] = data;
        }
        p->at++;
    }
    return 0;
}

static uint8_t rk809_recv(I2CSlave *i2c)
{
    Rk809 *p = RK809(i2c);

    return p->reg[p->at++];
}

static void rk809_reset(DeviceState *dev)
{
    Rk809 *p = RK809(dev);

    memset(p->reg, 0, sizeof(p->reg));
    p->reg[0xed] = 0x80;        /* the chip's name: 809x */
    p->reg[0xee] = 0x90;
    p->reg[0xb1] = 0x0f;        /* the four switching regulators on */
    p->reg[0xb2] = 0xff;        /* and the linear ones (enable registers 1-3) */
    p->reg[0xb3] = 0xff;
    p->reg[0xb4] = 0xff;
}

static void rk809_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    k->event = rk809_event;
    k->send = rk809_send;
    k->recv = rk809_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), rk809_reset);
}

/*
 * ---- The DesignWare SD/SDIO host (dw-mshc, version 2.70a), as Linux's dw_mmc drives it ----
 *
 * Commands go to the card on the bus at once.  Data moves either through the internal DMA
 * controller's descriptor chain (32-bit descriptors), all of it when the command is written,
 * or - what Linux does with transfers under 16 bytes or of odd sizes, most of an SDIO card's -
 * through the FIFO register by hand: a read's data is fetched from the card when the command
 * is written and waits here ("data over" at once; the status register counts the words left),
 * a write's is gathered word by word ("transmit data request" stays up until all of it has
 * come) and then given to the card.  Without a card every command ends with "no response".
 * The card's interrupt is bit 24 here, as on every Rockchip chip; the Wi-Fi module of this
 * board uses a line of its own instead.
 */
#define TYPE_RK_DWMMC "rk3562-dw-mshc"
OBJECT_DECLARE_SIMPLE_TYPE(RkDwmmc, RK_DWMMC)

#define DWMMC_CTRL_RESETS       0x7u
#define DWMMC_CTRL_INT_ENABLE   (1u << 4)
#define DWMMC_CTRL_USE_IDMAC    (1u << 25)
#define DWMMC_CMD_RESP          (1u << 6)
#define DWMMC_CMD_LONG          (1u << 7)
#define DWMMC_CMD_DATA          (1u << 9)
#define DWMMC_CMD_WRITE         (1u << 10)
#define DWMMC_CMD_AUTO_STOP     (1u << 12)
#define DWMMC_CMD_CLOCK_ONLY    (1u << 21)
#define DWMMC_CMD_START         (1u << 31)
#define DWMMC_INT_CMD_DONE      (1u << 2)
#define DWMMC_INT_DATA_OVER     (1u << 3)
#define DWMMC_INT_RESP_TIMEOUT  (1u << 8)
#define DWMMC_INT_DATA_TIMEOUT  (1u << 9)
#define DWMMC_INT_AUTO_DONE     (1u << 14)
#define DWMMC_INT_TXDR          (1u << 4)
#define DWMMC_INT_RXDR          (1u << 5)
#define DWMMC_INT_SDIO          (1u << 24)
#define DWMMC_FIFO              0x200
#define DWMMC_FIFO_DEPTH        256
#define DWMMC_IDMAC_OWN         (1u << 31)
#define DWMMC_IDMAC_LAST        (1u << 2)
#define DWMMC_IDMAC_CHAINED     (1u << 4)
#define DWMMC_IDMAC_END_OF_RING (1u << 5)
#define DWMMC_IDSTS_TI          (1u << 0)
#define DWMMC_IDSTS_RI          (1u << 1)
#define DWMMC_IDSTS_NIS         (1u << 8)

struct RkDwmmc {
    SysBusDevice parent;
    MemoryRegion mmio;
    SDBus sdbus;
    qemu_irq irq;
    uint32_t reg[0x100 / 4];
    bool sdio_level;
    /* a transfer by hand: a read's data waiting to be taken, or a write's being gathered */
    uint8_t *pio;
    uint32_t pio_len, pio_pos;
    bool pio_write;
};

enum {
    DW_CTRL = 0x00 / 4, DW_BLKSIZ = 0x1c / 4, DW_BYTCNT = 0x20 / 4, DW_INTMASK = 0x24 / 4, DW_CMDARG = 0x28 / 4,
    DW_CMD = 0x2c / 4, DW_RESP0 = 0x30 / 4, DW_MINTSTS = 0x40 / 4, DW_RINTSTS = 0x44 / 4, DW_STATUS = 0x48 / 4,
    DW_CDETECT = 0x50 / 4, DW_TCBCNT = 0x5c / 4, DW_TBBCNT = 0x60 / 4, DW_VERID = 0x6c / 4, DW_HCON = 0x70 / 4,
    DW_BMOD = 0x80 / 4, DW_DBADDR = 0x88 / 4, DW_IDSTS = 0x8c / 4, DW_IDINTEN = 0x90 / 4,
};

static uint32_t rk_dwmmc_raw(RkDwmmc *s)
{
    return s->reg[DW_RINTSTS] | (s->sdio_level ? DWMMC_INT_SDIO : 0) |
           (s->pio && s->pio_write ? DWMMC_INT_TXDR : 0);
}

static void rk_dwmmc_update(RkDwmmc *s)
{
    uint32_t raw = rk_dwmmc_raw(s);

    qemu_set_irq(s->irq, ((raw & s->reg[DW_INTMASK]) && (s->reg[DW_CTRL] & DWMMC_CTRL_INT_ENABLE)) ||
                         (s->reg[DW_IDSTS] & s->reg[DW_IDINTEN] & 0x3ff));
}

static void rk_dwmmc_sdio_irq(void *opaque, int n, int level)
{
    RkDwmmc *s = opaque;

    s->sdio_level = level != 0;
    rk_dwmmc_update(s);
}

/* the data of a command, through the descriptor chain at DBADDR; false if the chain is short */
static bool rk_dwmmc_data(RkDwmmc *s, bool write)
{
    uint32_t left = s->reg[DW_BYTCNT], at = s->reg[DW_DBADDR];
    uint8_t buf[4096];
    int guard;

    for (guard = 0; left && guard < 4096; guard++) {
        uint32_t des[4], size, done;

        if (address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, des, sizeof(des)) != MEMTX_OK) {
            return false;
        }
        if (!(le32_to_cpu(des[0]) & DWMMC_IDMAC_OWN)) {
            return false;
        }
        size = MIN(le32_to_cpu(des[1]) & 0x1fff, left);
        for (done = 0; done < size; ) {
            uint32_t n = MIN(size - done, sizeof(buf));

            if (write) {
                address_space_read(&address_space_memory, le32_to_cpu(des[2]) + done, MEMTXATTRS_UNSPECIFIED, buf, n);
                sdbus_write_data(&s->sdbus, buf, n);
            } else {
                sdbus_read_data(&s->sdbus, buf, n);
                address_space_write(&address_space_memory, le32_to_cpu(des[2]) + done, MEMTXATTRS_UNSPECIFIED, buf, n);
            }
            done += n;
        }
        left -= size;
        des[0] = cpu_to_le32(le32_to_cpu(des[0]) & ~DWMMC_IDMAC_OWN);
        address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, des, 4);
        if (le32_to_cpu(des[0]) & (DWMMC_IDMAC_LAST | DWMMC_IDMAC_END_OF_RING)) {
            break;
        }
        at = (le32_to_cpu(des[0]) & DWMMC_IDMAC_CHAINED) ? le32_to_cpu(des[3]) : at + 16;
    }
    s->reg[DW_TCBCNT] = s->reg[DW_TBBCNT] = s->reg[DW_BYTCNT] - left;
    return left == 0;
}

static void rk_dwmmc_pio_end(RkDwmmc *s)
{
    g_free(s->pio);
    s->pio = NULL;
    s->pio_len = s->pio_pos = 0;
}

/* a word read from the FIFO: the next of the data the card gave */
static uint32_t rk_dwmmc_fifo_read(RkDwmmc *s)
{
    uint8_t word[4] = { 0 };

    if (s->pio && !s->pio_write) {
        uint32_t n = MIN(4, s->pio_len - s->pio_pos);

        memcpy(word, s->pio + s->pio_pos, n);
        s->pio_pos += n;
        if (s->pio_pos >= s->pio_len) {
            rk_dwmmc_pio_end(s);
        }
    }
    return ldl_le_p(word);
}

/* a word written to the FIFO: with the last one the data goes to the card */
static void rk_dwmmc_fifo_write(RkDwmmc *s, uint32_t value)
{
    uint8_t word[4];
    uint32_t n;

    if (!s->pio || !s->pio_write) {
        return;
    }
    stl_le_p(word, value);
    n = MIN(4, s->pio_len - s->pio_pos);
    memcpy(s->pio + s->pio_pos, word, n);
    s->pio_pos += n;
    if (s->pio_pos >= s->pio_len) {
        sdbus_write_data(&s->sdbus, s->pio, s->pio_len);
        s->reg[DW_TCBCNT] = s->reg[DW_TBBCNT] = s->pio_len;
        rk_dwmmc_pio_end(s);
        s->reg[DW_RINTSTS] |= DWMMC_INT_DATA_OVER;
    }
}

static void rk_dwmmc_command(RkDwmmc *s, uint32_t cmd)
{
    SDRequest request = { .cmd = cmd & 0x3f, .arg = s->reg[DW_CMDARG] };
    uint8_t resp[16];
    size_t rlen;

    if (cmd & DWMMC_CMD_CLOCK_ONLY) {
        return;                         /* the clock registers taken over: nothing to tell */
    }
    rlen = sdbus_do_command(&s->sdbus, &request, resp, sizeof(resp));
    if (cmd & DWMMC_CMD_RESP) {
        if (rlen == 4 && !(cmd & DWMMC_CMD_LONG)) {
            s->reg[DW_RESP0] = ldl_be_p(resp);
        } else if (rlen == 16 && (cmd & DWMMC_CMD_LONG)) {
            s->reg[DW_RESP0 + 3] = ldl_be_p(resp);
            s->reg[DW_RESP0 + 2] = ldl_be_p(resp + 4);
            s->reg[DW_RESP0 + 1] = ldl_be_p(resp + 8);
            s->reg[DW_RESP0] = ldl_be_p(resp + 12);
        } else {
            s->reg[DW_RINTSTS] |= DWMMC_INT_RESP_TIMEOUT | DWMMC_INT_CMD_DONE;
            return;
        }
    }
    s->reg[DW_RINTSTS] |= DWMMC_INT_CMD_DONE;
    if (cmd & DWMMC_CMD_DATA) {
        bool use_dma = (s->reg[DW_CTRL] & DWMMC_CTRL_USE_IDMAC) && (s->reg[DW_BMOD] & (1u << 7));

        rk_dwmmc_pio_end(s);
        if (use_dma && rk_dwmmc_data(s, cmd & DWMMC_CMD_WRITE)) {
            s->reg[DW_RINTSTS] |= DWMMC_INT_DATA_OVER;
            s->reg[DW_IDSTS] |= ((cmd & DWMMC_CMD_WRITE) ? DWMMC_IDSTS_TI : DWMMC_IDSTS_RI) | DWMMC_IDSTS_NIS;
        } else if (!use_dma && s->reg[DW_BYTCNT] && s->reg[DW_BYTCNT] <= 512 * 512) {
            /* by hand, through the FIFO */
            s->pio_len = s->reg[DW_BYTCNT];
            s->pio = g_malloc0(s->pio_len);
            s->pio_write = cmd & DWMMC_CMD_WRITE;
            if (!s->pio_write) {
                sdbus_read_data(&s->sdbus, s->pio, s->pio_len);
                s->reg[DW_TCBCNT] = s->reg[DW_TBBCNT] = s->pio_len;
                s->reg[DW_RINTSTS] |= DWMMC_INT_DATA_OVER;
            }
        } else {
            qemu_log_mask(LOG_UNIMP, "rk3562 dw-mshc: data of command %u without a usable descriptor chain\n",
                          request.cmd);
            s->reg[DW_RINTSTS] |= DWMMC_INT_DATA_TIMEOUT | DWMMC_INT_DATA_OVER;
        }
        if (cmd & DWMMC_CMD_AUTO_STOP) {
            SDRequest stop = { .cmd = 12 };

            sdbus_do_command(&s->sdbus, &stop, resp, sizeof(resp));
            s->reg[DW_RINTSTS] |= DWMMC_INT_AUTO_DONE;
        }
    }
}

static uint64_t rk_dwmmc_read(void *opaque, hwaddr addr, unsigned size)
{
    RkDwmmc *s = opaque;

    if (addr >= 0x100) {
        uint32_t v = addr >= DWMMC_FIFO ? rk_dwmmc_fifo_read(s) : 0;

        rk_dwmmc_update(s);
        return v;
    }
    switch (addr >> 2) {
    case DW_MINTSTS:
        return rk_dwmmc_raw(s) & s->reg[DW_INTMASK];
    case DW_RINTSTS:
        return rk_dwmmc_raw(s);
    case DW_STATUS:
        if (s->pio && !s->pio_write) {
            /* words of a read still to take (bits 17-29), at most a FIFO full; the card not busy */
            return MIN(DIV_ROUND_UP(s->pio_len - s->pio_pos, 4), DWMMC_FIFO_DEPTH) << 17;
        }
        return 1u << 2;                 /* FIFO empty, the card not busy */
    case DW_CDETECT:
        return sdbus_get_inserted(&s->sdbus) ? 0 : 1;
    case DW_VERID:
        return 0x5342270a;
    case DW_HCON:
        return 1u << 7;                 /* 32-bit data, the internal DMA controller with 32-bit addresses */
    }
    return s->reg[addr >> 2];
}

static void rk_dwmmc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    RkDwmmc *s = opaque;

    if (addr >= 0x100) {
        if (addr >= DWMMC_FIFO) {
            rk_dwmmc_fifo_write(s, value);
            rk_dwmmc_update(s);
        }
        return;
    }
    switch (addr >> 2) {
    case DW_CTRL:
        s->reg[DW_CTRL] = value & ~DWMMC_CTRL_RESETS;   /* a reset is over at once */
        break;
    case DW_CMD:
        s->reg[DW_CMD] = value & ~DWMMC_CMD_START;
        if (value & DWMMC_CMD_START) {
            rk_dwmmc_command(s, value);
        }
        break;
    case DW_RINTSTS:
        s->reg[DW_RINTSTS] &= ~value;
        break;
    case DW_IDSTS:
        s->reg[DW_IDSTS] &= ~value;
        break;
    case DW_BMOD:
        s->reg[DW_BMOD] = value & ~1u;                  /* the DMA controller's own reset, too */
        break;
    case DW_STATUS: case DW_CDETECT: case DW_VERID: case DW_HCON: case DW_MINTSTS:
        break;
    default:
        s->reg[addr >> 2] = value;
        break;
    }
    rk_dwmmc_update(s);
}

static const MemoryRegionOps rk_dwmmc_ops = {
    .read = rk_dwmmc_read,
    .write = rk_dwmmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void rk_dwmmc_reset(DeviceState *dev)
{
    RkDwmmc *s = RK_DWMMC(dev);

    memset(s->reg, 0, sizeof(s->reg));
    rk_dwmmc_pio_end(s);
}

static void rk_dwmmc_init(Object *obj)
{
    RkDwmmc *s = RK_DWMMC(obj);

    memory_region_init_io(&s->mmio, obj, &rk_dwmmc_ops, s, TYPE_RK_DWMMC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qbus_init(&s->sdbus, sizeof(s->sdbus), TYPE_SD_BUS, DEVICE(obj), "sd-bus");
    qdev_init_gpio_in_named(DEVICE(obj), rk_dwmmc_sdio_irq, "sdio-irq", 1);
}

static void rk_dwmmc_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), rk_dwmmc_reset);
}

/* ---- The machine ---- */
typedef struct RkState {
    MachineState parent;
    ARMCPU *cpu[RK_NCPU];
    DeviceState *gic;
    DeviceState *gpio[5];
    DeviceState *i2c[6];
    MemoryRegion io, sdhci;
    MemoryRegion *sdhci_mr;     /* QEMU's SDHCI host, reached through rk_sdhci_ops */
    SDBus *emmc_bus;
    uint32_t sdhci_arg2, sdhci_trnmod;
    uint32_t *soft;
    BlockBackend *emmc;
    uint32_t adc[8];            /* SARADC channels, 10 bits */
    uint32_t hwver;             /* the board's version, V0..V7: the ladder on channel 2 */
    bool adc_done, adc_irq_en;
    uint8_t otp[0x80];          /* the chip's one-time memory, as the non-secure read-out gives it */
    DeviceState *dwc3, *hub, *sdio;
    qemu_irq wifi_wake;         /* the Wi-Fi module's interrupt line: GPIO0 B0 */
    QEMUTimer *timer0;          /* the chip's timer 0: see rk_timer0_control() */
    bool timer0_irq;
} RkState;

#define TYPE_RK_MACHINE MACHINE_TYPE_NAME("snapmaker-u1")
OBJECT_DECLARE_SIMPLE_TYPE(RkState, RK_MACHINE)

static struct arm_boot_info rk_binfo;

/* registers written with the bits to change named in the upper half */
static bool rk_hiword(hwaddr a)
{
    return (a >= RK_GRF && a < RK_GRF_END) || (a >= RK_CRU && a < RK_CRU_END) || (a >= RK_PMU && a < RK_PMU + 0x1000);
}

static void rk_adc_update(RkState *s)
{
    qemu_set_irq(qdev_get_gpio_in(s->gic, RK_IRQ_SARADC), s->adc_done && s->adc_irq_en);
}

/*
 * Timer 0 (the "rk3288" kind), counting the 24 MHz crystal.  Linux makes it the timer that
 * wakes processors out of the idle state in which, on the board, their own timers stop: with
 * plain registers here every sleep that began on an idle system lasted for ever.  Control
 * (0x10): bit 0 run, bit 1 stop at the count (else begin again), bit 2 interrupt.
 */
static void rk_timer0_arm(RkState *s)
{
    uint64_t count = s->soft[(RK_TIMER0 - RK_IO) >> 2] | (uint64_t)s->soft[(RK_TIMER0 + 4 - RK_IO) >> 2] << 32;

    timer_mod(s->timer0, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + muldiv64(MAX(count, 1), NANOSECONDS_PER_SECOND, 24000000));
}

static void rk_timer0_update(RkState *s)
{
    qemu_set_irq(qdev_get_gpio_in(s->gic, RK_IRQ_TIMER0), s->timer0_irq);
}

static void rk_timer0_expired(void *opaque)
{
    RkState *s = opaque;
    uint32_t control = s->soft[(RK_TIMER0 + 0x10 - RK_IO) >> 2];

    if (!(control & 1)) {
        return;
    }
    if (control & 4) {
        s->timer0_irq = true;
        rk_timer0_update(s);
    }
    if (!(control & 2)) {
        rk_timer0_arm(s);
    }
}

static void rk_timer0_control(RkState *s, uint32_t control)
{
    if (control & 1) {
        rk_timer0_arm(s);
    } else {
        timer_del(s->timer0);
    }
}

/*
 * Everything that has no model of its own (see the top of the file).
 */
static uint64_t rk_soft_read(void *opaque, hwaddr addr, unsigned size)
{
    RkState *s = opaque;
    uint32_t v = s->soft[addr >> 2];
    hwaddr a = (addr & ~3) + RK_IO;
    int n;

    for (n = 0; n < ARRAY_SIZE(rk_pll); n++) {
        if (a == rk_pll[n].con + 4) {
            v |= 1u << 10;              /* locked */
        }
    }
    for (n = 0; n < ARRAY_SIZE(rk_uart); n++) {
        if (a == rk_uart[n] + 0x7c) {
            v = 0x06;                   /* the UART's own status: room in the transmit queue, and it is empty */
        }
    }
    if (a == RK_PMU + 0x230) {
        v = s->soft[(RK_PMU + 0x210 - RK_IO) >> 2] & 0xffff;    /* a power domain is off when told so */
    } else if (a == RK_PMU + 0x120 || a == RK_PMU + 0x128) {
        v = s->soft[(RK_PMU + 0x110 - RK_IO) >> 2] & 0xffff;    /* a bus is idle, and says so, when asked */
    } else if (a == RK_TIMER0 + 0x18) {
        v = s->timer0_irq;
    } else if (a == RK_OTP + 0x304) {
        v = 0x06;                       /* every read-out is over at once */
    } else if (a == RK_OTP + 0x124) {
        /* the 16-bit word at the address last asked for */
        unsigned at = (s->soft[(RK_OTP + 0x104 - RK_IO) >> 2] & 0xffff) * 2;

        v = at + 1 < sizeof(s->otp) ? s->otp[at] | s->otp[at + 1] << 8 : 0;
    } else if (a == RK_SARADC + 0x110) {
        v = s->adc_done;
    } else if (a == RK_SARADC + 0x10c) {
        v = 0;                          /* not converting */
    } else if (a >= RK_SARADC + 0x120 && a < RK_SARADC + 0x140) {
        v = s->adc[(a - RK_SARADC - 0x120) >> 2] & 0x3ff;
    }
    qemu_log_mask(LOG_UNIMP, "rk3562: read  %08" HWADDR_PRIx " = %08x\n", a, v);
    return v >> ((addr & 3) * 8);
}

static void rk_soft_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    RkState *s = opaque;
    hwaddr a = addr + RK_IO;

    qemu_log_mask(LOG_UNIMP, "rk3562: write %08" HWADDR_PRIx " = %08" PRIx64 "\n", a, value);
    if (size != 4) {
        return;
    }
    if (a == RK_CRU + 0x614 && value == 0xfdb9) {
        /* the "first global software reset": how Linux restarts the board without BL31 */
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (a == RK_SARADC) {
        /* a conversion of one channel is started (bit 4) and is over at once */
        uint32_t mask = value >> 16, v = (s->soft[addr >> 2] & ~mask) | (value & mask);

        if (v & (1u << 4)) {
            s->adc_done = true;
            v &= ~(1u << 4);
        }
        s->soft[addr >> 2] = v;
        rk_adc_update(s);
        return;
    }
    if (a == RK_SARADC + 0x104) {
        s->adc_irq_en = ((value >> 16) & value & 1) | (s->adc_irq_en & ~(value >> 16) & 1);
        rk_adc_update(s);
        return;
    }
    if (a == RK_SARADC + 0x110) {
        if (value & 1) {
            s->adc_done = false;
        }
        rk_adc_update(s);
        return;
    }
    if (a == RK_TIMER0 + 0x18) {
        if (value & 1) {
            s->timer0_irq = false;
            rk_timer0_update(s);
        }
        return;
    }
    if (a == RK_TIMER0 + 0x10) {
        s->soft[addr >> 2] = value;
        rk_timer0_control(s, value);
        return;
    }
    if (a == RK_DWC3 + 0xc704) {
        value &= ~(1u << 30);           /* the USB controller's core reset (device side, not modelled) is over at once */
    }
    if (rk_hiword(a)) {
        uint32_t mask = value >> 16;

        value = (s->soft[addr >> 2] & ~mask) | (value & mask);
    }
    s->soft[addr >> 2] = value;
}

static const MemoryRegionOps rk_soft_ops = {
    .read = rk_soft_read,
    .write = rk_soft_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,         /* (the display driver copies its registers eight bytes at a time) */
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * The eMMC's SDHCI host is QEMU's, behind two additions of the DesignWare block:
 *   its pointer to the vendor registers (0xe8): 0x500, where Rockchip's driver then finds the
 *   block's own controls.  Those and the delay lines at 0x800 are plain registers (the card
 *   offers no HS200/HS400, so no delay line is ever asked to lock);
 *   "auto CMD23": Linux gives the block count of a transfer (argument 2, 0x00) for the host
 *   to send to the card by itself before a multi-block command (transfer mode bit 3).  QEMU's
 *   host does not: the card then never left its data state and every other transfer failed
 *   and was tried again.  Here the count is sent as the command register is written.
 */
static uint64_t rk_sdhci_read(void *opaque, hwaddr addr, unsigned size)
{
    RkState *s = opaque;
    uint64_t value = 0;

    if (addr >= 0xe8 && addr < 0xec) {
        return (0x500 >> ((addr - 0xe8) * 8)) & MAKE_64BIT_MASK(0, size * 8);
    }
    memory_region_dispatch_read(s->sdhci_mr, addr, &value, size_memop(size) | MO_LE, MEMTXATTRS_UNSPECIFIED);
    return value;
}

static void rk_sdhci_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    RkState *s = opaque;
    int command = -1;

    if (addr >= 0xe8 && addr < 0xec) {
        return;
    }
    if (addr == 0x00 && size == 4) {
        s->sdhci_arg2 = value;
    } else if (addr == 0x0c && size >= 2) {
        s->sdhci_trnmod = value;
        if (size == 4) {
            command = (value >> 24) & 0x3f;
        }
    } else if (addr == 0x0e && size == 2) {
        command = (value >> 8) & 0x3f;
    }
    if ((command == 18 || command == 25) && (s->sdhci_trnmod & 8)) {
        SDRequest request = { .cmd = 23, .arg = s->sdhci_arg2 };
        uint8_t resp[16];

        sdbus_do_command(s->emmc_bus, &request, resp, sizeof(resp));
    }
    memory_region_dispatch_write(s->sdhci_mr, addr, value, size_memop(size) | MO_LE, MEMTXATTRS_UNSPECIFIED);
}

static const MemoryRegionOps rk_sdhci_ops = {
    .read = rk_sdhci_read,
    .write = rk_sdhci_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * What U-Boot does to the kernel's device tree on the board, beyond the memory and the command
 * line (QEMU's loader): the FIQ debugger - the console, ttyFIQ0 - is told which UART is its.
 */
static void rk_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    int node = fdt_path_offset(fdt, "/fiq-debugger");

    if (node < 0 || fdt_setprop_cell(fdt, node, "rockchip,serial-id", 0)) {
        warn_report("snapmaker-u1: the device tree's /fiq-debugger could not be given its UART: no console");
    }
    /*
     * UART1 (ttyS1): off in the printer's tree, which has only the main chip's UART6 on. Given a
     * -serial it is switched on - the launcher's adb line (nocry-adbd --tty /dev/ttyS1). Its two
     * clocks are the CRU's, as UART6's; its DMA channels go (no PL330 here: the driver would wait
     * for one), so it works by interrupts.
     */
    if (serial_hd(1)) {
        node = fdt_path_offset(fdt, "/serial@ff670000");
        if (node < 0 || fdt_setprop_string(fdt, node, "status", "okay")) {
            warn_report("snapmaker-u1: the device tree's /serial@ff670000 could not be switched on: no ttyS1");
        } else {
            fdt_delprop(fdt, node, "dmas");
            fdt_delprop(fdt, node, "dma-names");
        }
    }
}

static void rk_reset(void *opaque)
{
    RkState *s = opaque;
    int n;

    memset(s->soft, 0, RK_IO_SIZE);
    for (n = 0; n < ARRAY_SIZE(rk_pll); n++) {
        s->soft[(rk_pll[n].con - RK_IO) >> 2] = rk_pll[n].con0;
        s->soft[(rk_pll[n].con + 4 - RK_IO) >> 2] = rk_pll[n].con1;
        s->soft[(rk_pll[n].mode - RK_IO) >> 2] |= 1u << rk_pll[n].shift;        /* the PLL, not the crystal */
    }
    s->adc_done = s->adc_irq_en = false;
    timer_del(s->timer0);
    s->timer0_irq = false;
}

static void rk_init(MachineState *machine)
{
    static const uint16_t ladder[8] = { 0, 134, 287, 414, 559, 704, 844, 1023 };       /* (hwver.sh's table) */
    RkState *s = RK_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DriveInfo *dinfo = drive_get(IF_SD, 0, 0);
    SysBusDevice *gicbus;
    DeviceState *mmc;
    int i, ncpu = machine->smp.cpus;

    if (!machine->kernel_filename) {
        error_report("snapmaker-u1: start it with -kernel and -dtb (the Image and the device tree out of the "
                     "update's boot.img); the board's own loader, BL31 and U-Boot are not run yet");
        exit(1);
    }
    if (machine->ram_size > RK_IO) {
        error_report("snapmaker-u1: at most %u MiB of memory", (unsigned)(RK_IO / MiB));
        exit(1);
    }
    memory_region_add_subregion(sysmem, 0, machine->ram);

    s->soft = g_malloc0(RK_IO_SIZE);
    memory_region_init_io(&s->io, OBJECT(machine), &rk_soft_ops, s, "rk3562.soft-registers", RK_IO_SIZE);
    memory_region_add_subregion_overlap(sysmem, RK_IO, &s->io, -1000);
    s->adc[2] = ladder[MIN(s->hwver, 7)];
    s->timer0 = timer_new_ns(QEMU_CLOCK_VIRTUAL, rk_timer0_expired, s);
    /* the chip's name, "3562", where rockchip-cpuinfo reads it; a made-up serial number */
    s->otp[2] = 0x35;
    s->otp[3] = 0x62;
    memcpy(s->otp + 0x0a, "SCRIBBLER-U1\0\0\0\1", 16);

    for (i = 0; i < ncpu; i++) {
        Object *cpu = object_new(machine->cpu_type);

        s->cpu[i] = ARM_CPU(cpu);
        object_property_set_int(cpu, "mp-affinity", i, &error_fatal);
        object_property_set_int(cpu, "cntfrq", RK_TIMER_HZ, &error_fatal);
        qdev_realize_and_unref(DEVICE(cpu), NULL, &error_fatal);
    }

    s->gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(s->gic, "num-irq", RK_NSPI + GIC_INTERNAL);
    qdev_prop_set_uint32(s->gic, "revision", 2);
    qdev_prop_set_uint32(s->gic, "num-cpu", ncpu);
    qdev_prop_set_bit(s->gic, "has-virtualization-extensions", true);
    /* (two worlds as on the chip; QEMU's loader hands the interrupts to the normal one: see h616.c) */
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    gicbus = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, RK_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, RK_GIC_CPU);
    sysbus_mmio_map(gicbus, 2, RK_GIC_HYP);
    sysbus_mmio_map(gicbus, 3, RK_GIC_VCPU);
    for (i = 0; i < ncpu; i++) {
        DeviceState *cpu = DEVICE(s->cpu[i]);
        int ppi = RK_NSPI + i * GIC_INTERNAL + GIC_NR_SGIS;

        qdev_connect_gpio_out(cpu, GTIMER_PHYS, qdev_get_gpio_in(s->gic, ppi + 14));
        qdev_connect_gpio_out(cpu, GTIMER_VIRT, qdev_get_gpio_in(s->gic, ppi + 11));
        qdev_connect_gpio_out(cpu, GTIMER_HYP, qdev_get_gpio_in(s->gic, ppi + 10));
        qdev_connect_gpio_out(cpu, GTIMER_SEC, qdev_get_gpio_in(s->gic, ppi + 13));
        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + ncpu, qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
        sysbus_connect_irq(gicbus, i + 2 * ncpu, qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
        sysbus_connect_irq(gicbus, i + 3 * ncpu, qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));
        sysbus_connect_irq(gicbus, i + 4 * ncpu, qdev_get_gpio_in(s->gic, ppi + 9));
    }

    for (i = 0; i < ARRAY_SIZE(rk_uart); i++) {
        if (serial_hd(i)) {
            /* (the console is UART0; every other but the shell is a chip's line: nothing sent is lost) */
            serial_mm_set_lossless(serial_mm_init(sysmem, rk_uart[i], 2, qdev_get_gpio_in(s->gic, RK_IRQ_UART0 + i),
                                                  1500000, serial_hd(i), DEVICE_LITTLE_ENDIAN),
                                   i != 0 && strcmp(serial_hd(i)->label, "shell") != 0);
        }
    }

    for (i = 0; i < ARRAY_SIZE(rk_gpio); i++) {
        s->gpio[i] = qdev_new(TYPE_RK_GPIO);
        if (i == 0) {
            qdev_prop_set_uint32(s->gpio[i], "in-reset", 1u << 3);      /* the power chip's interrupt line rests high */
        } else if (i == 3) {
            /* "power-detection" (GPIO3 B5, active low: the 24 V supply is failing): the supply is there */
            qdev_prop_set_uint32(s->gpio[i], "in-reset", 1u << 13);
        }
        object_property_add_child(OBJECT(machine), g_strdup_printf("gpio%d", i), OBJECT(s->gpio[i]));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gpio[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(s->gpio[i]), 0, rk_gpio[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(s->gpio[i]), 0, qdev_get_gpio_in(s->gic, RK_IRQ_GPIO0 + 2 * i));
    }

    for (i = 0; i < ARRAY_SIZE(rk_i2c); i++) {
        s->i2c[i] = sysbus_create_simple(TYPE_RK_I2C, rk_i2c[i], qdev_get_gpio_in(s->gic, RK_IRQ_I2C0 + i));
    }
    i2c_slave_create_simple(I2C_BUS(qdev_get_child_bus(s->i2c[0], "i2c")), TYPE_RK809, 0x20);

    /* the eMMC: "-drive if=sd,file=IMAGE,format=raw" */
    mmc = qdev_new(TYPE_SYSBUS_SDHCI);
    qdev_prop_set_uint8(mmc, "sd-spec-version", 3);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(s->gic, RK_IRQ_SDHCI));
    s->sdhci_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(mmc), 0);
    s->emmc_bus = SD_BUS(qdev_get_child_bus(mmc, "sd-bus"));
    memory_region_init_io(&s->sdhci, OBJECT(machine), &rk_sdhci_ops, s, "rk3562.sdhci", 0x100);
    memory_region_add_subregion(sysmem, RK_SDHCI, &s->sdhci);
    if (dinfo) {
        DeviceState *card = qdev_new(TYPE_EMMC);

        s->emmc = blk_by_legacy_dinfo(dinfo);
        qdev_prop_set_drive_err(card, "drive", s->emmc, &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(mmc, "sd-bus"), &error_fatal);
    }

    /*
     * The Wi-Fi module on its SDIO host.  The device tree's "sdio-pwrseq" drives the module's
     * enable line (GPIO0 A7, low = held in reset), "wireless-wlan" names its interrupt to the
     * host (WIFI,host_wake_irq: GPIO0 B0, high while the chip has something to say).  The
     * module gets the machine's network (-nic); with none, a scan finds no network.
     */
    s->sdio = sysbus_create_simple(TYPE_RK_DWMMC, RK_SDMMC1, qdev_get_gpio_in(s->gic, RK_IRQ_SDMMC1));
    s->wifi_wake = qdev_get_gpio_in(s->gpio[0], 8);
    scribbler_bcm43430_init(qdev_get_child_bus(s->sdio, "sd-bus"), &s->wifi_wake, "bcm43430", true);
    qdev_connect_gpio_out(s->gpio[0], 7, qemu_allocate_irq(scribbler_bcm43430_reg_on, NULL, 0));

    /*
     * USB: the DesignWare USB3 controller as a host (xHCI), whose first port has the board's
     * hub - the four tool heads are on the hub's ports 3, 4, 2, 1 (e0..e3), which is how
     * Klipper's configuration names them ("xhci-hcd.0.auto-usb-0:1.3"); and a high-speed and
     * a full-speed host side by side (the U-disk socket).
     */
    s->dwc3 = qdev_new(TYPE_USB_DWC3);
    qdev_prop_set_uint32(DEVICE(&USB_DWC3(s->dwc3)->sysbus_xhci), "p2", 1);
    qdev_prop_set_uint32(DEVICE(&USB_DWC3(s->dwc3)->sysbus_xhci), "p3", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->dwc3), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->dwc3), 0, RK_DWC3);
    sysbus_connect_irq(SYS_BUS_DEVICE(&USB_DWC3(s->dwc3)->sysbus_xhci), 0, qdev_get_gpio_in(s->gic, RK_IRQ_DWC3));
    s->hub = qdev_new("usb-hub");
    qdev_prop_set_uint32(s->hub, "ports", 4);
    usb_realize_and_unref(USB_DEVICE(s->hub), USB_BUS(QLIST_FIRST(&DEVICE(&USB_DWC3(s->dwc3)->sysbus_xhci)->child_bus)),
                          &error_fatal);
    sysbus_create_simple(TYPE_PLATFORM_EHCI, RK_EHCI, qdev_get_gpio_in(s->gic, RK_IRQ_EHCI));
    sysbus_create_simple(TYPE_SYSBUS_OHCI, RK_OHCI, qdev_get_gpio_in(s->gic, RK_IRQ_OHCI));

    rk_binfo.loader_start = RK_KERNEL_RAM;
    rk_binfo.ram_size = machine->ram_size - RK_KERNEL_RAM;
    rk_binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    rk_binfo.board_id = -1;
    rk_binfo.modify_dtb = rk_modify_dtb;
    arm_load_kernel(s->cpu[0], machine, &rk_binfo);
    qemu_register_reset(rk_reset, s);
}

static void rk_get_hwver(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &RK_MACHINE(obj)->hwver, errp);
}

static void rk_set_hwver(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &RK_MACHINE(obj)->hwver, errp);
}

/* Which of the board's networks are in use, as JSON (as the X2000 boards' property): Wi-Fi is all it has. */
static char *rk_get_net_links(Object *obj, Error **errp)
{
    return g_strdup_printf("{\"wifi\": %s}", scribbler_bcm43430_up() ? "true" : "false");
}

static void rk_instance_init(Object *obj)
{
    RK_MACHINE(obj)->hwver = 1;
}

static void rk_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-a53"), NULL };

    mc->desc = "Snapmaker U1 main board, the Linux side (Rockchip RK3562)";
    mc->init = rk_init;
    mc->max_cpus = RK_NCPU;
    mc->default_cpus = RK_NCPU;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "rk3562.ram";
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add(oc, "hwver", "uint32", rk_get_hwver, rk_set_hwver, NULL, NULL);
    object_class_property_set_description(oc, "hwver", "The board's hardware version, 0..7 (1): the resistor ladder "
                                          "on SARADC channel 2 that the firmware's hwver.sh reads");
    object_class_property_add_str(oc, "net-links", rk_get_net_links, NULL);
    object_class_property_set_description(oc, "net-links", "Read only: which networks are in use, as JSON (wifi: joined)");
}

static const TypeInfo rk_types[] = {
    {
        .name = TYPE_RK_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(RkState),
        .instance_init = rk_instance_init,
        .class_init = rk_machine_class_init,
        .interfaces = aarch64_machine_interfaces,
    }, {
        .name = TYPE_RK_GPIO,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RkGpio),
        .instance_init = rk_gpio_init,
        .class_init = rk_gpio_class_init,
    }, {
        .name = TYPE_RK_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RkI2c),
        .instance_init = rk_i2c_init,
        .class_init = rk_i2c_class_init,
    }, {
        .name = TYPE_RK_DWMMC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RkDwmmc),
        .instance_init = rk_dwmmc_init,
        .class_init = rk_dwmmc_class_init,
    }, {
        .name = TYPE_RK809,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Rk809),
        .class_init = rk809_class_init,
    },
};

DEFINE_TYPES(rk_types)
