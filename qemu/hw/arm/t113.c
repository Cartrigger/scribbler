/*
 * Creality boards with the Allwinner T113-i (two Cortex-A7): the Creality Hi's mainboard.
 *
 * The chip's first-stage loader (boot0) is not part of Creality's firmware updates, so the
 * machine plays it: "-bios FILE" is the update's boot package ("uboot": Allwinner's TOC1 with
 * U-Boot, OP-TEE and the device tree).  Each part goes where its header says, and the first
 * processor starts in OP-TEE, in the secure world, with U-Boot as where to go on from there
 * - what boot0 does once it has set the memory up.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "hw/char/serial-mm.h"
#include "hw/i2c/i2c.h"
#include "hw/i2c/allwinner-i2c.h"
#include "hw/nvram/eeprom_at24c.h"
#include "qapi/visitor.h"
#include "ui/input.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/unimp.h"
#include "hw/sd/allwinner-sdhost.h"
#include "hw/sd/sd.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "hw/timer/allwinner-a10-pit.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/device_tree.h"
#include <libfdt.h>
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "qemu/timer.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"
#include "target/arm/arm-powerctl.h"
#include "hw/misc/nocry_jpeg.h"

#define T113_NCPU       2
#define T113_RAM_BASE   0x40000000u
#define T113_NSPI       224

/* where things are (the chip's manual; the same in the board's device tree) */
#define T113_PIO        0x02000000u
#define T113_CCU        0x02001000u
#define T113_RTC        0x07090000u
#define T113_IOMMU      0x02010000u
#define T113_TIMER      0x02050000u
#define T113_TWI1       0x02502400u     /* the I2C bus with the mainboard's small memory chip */
#define T113_TWI3       0x02502c00u     /* the I2C bus the touch chip is on */
#define T113_UART0      0x02500000u     /* six of them, 0x400 apart */
#define T113_MMC1       0x04021000u     /* the Wi-Fi chip's (SDIO) */
#define T113_VE         0x01c0e000u     /* the video engine */
#define T113_VE_SPI     66
#define T113_MMC2       0x04022000u     /* the eMMC's controller */
#define T113_DE         0x05000000u     /* display engine: 4 MiB of registers */
#define T113_TCON       0x05460000u     /* its timing controllers */
#define T113_R_CPUCFG   0x07000400u     /* where each processor is to start (0x1c4, 0x1c8) */
#define T113_CPUCFG     0x09010000u     /* the processors' reset lines */
#define T113_EHCI1      0x04200000u     /* the USB socket: high speed, and at 0x400 the slower kind */
#define T113_GIC_DIST   0x03021000u
#define T113_GIC_CPU    0x03022000u
#define T113_GIC_HYP    0x03024000u
#define T113_GIC_VCPU   0x03026000u

/* shared interrupts, as the device tree counts them (without the GIC's first 32) */
#define T113_IRQ_UART0  2
#define T113_IRQ_TWI1   10
#define T113_IRQ_TWI3   12
#define T113_IRQ_EHCI1  33
#define T113_IRQ_OHCI1  34
#define T113_IRQ_MMC1   41
#define T113_IRQ_MMC2   42
#define T113_IRQ_PB     69              /* the pins of port B; each further port two on */
#define T113_IRQ_TIMER0 59
#define T113_IRQ_LCD     90
#define T113_IRQ_TIMER1 60

/* each processor's own */
#define T113_PPI_MAINT  9
#define T113_PPI_HYP    10
#define T113_PPI_VIRT   11
#define T113_PPI_SEC    13
#define T113_PPI_PHYS   14

#define T113_STORAGE_EMMC 2

/* where boot0 leaves the kernel's device tree for U-Boot (found by trying: U-Boot looks nowhere else) */
#define T113_DTB_ADDR   0x43200000u

#define PIO_PORTS        7               /* A (not there on this chip) to G */
#define T113_DE_SIZE     0x400000

#define TYPE_T113_MACHINE MACHINE_TYPE_NAME("creality-hi")
OBJECT_DECLARE_SIMPLE_TYPE(T113State, T113_MACHINE)

struct T113State {
    MachineState parent_obj;

    ARMCPU *cpu[T113_NCPU];
    DeviceState *gic;
    MemoryRegion ccu, sram, rom, rtc;
    uint32_t ccu_regs[0x1000 / 4];
    uint32_t rtc_regs[0x400 / 4];
    int64_t rtc_offset;                 /* the RTC's seconds less those of the machine's clock */
    uint32_t optee_entry, uboot_entry;

    MemoryRegion iommu, cpucfg, r_cpucfg;
    uint32_t cpucfg_regs[0x100 / 4], r_cpucfg_regs[0x400 / 4];
    uint32_t iommu_regs[0x400 / 4];
    bool debug_uart;                    /* the unused second UART switched on in the device tree */
    uint32_t rotate;                    /* the window shows the picture turned clockwise by 0, 90, 180 or 270 degrees */
    char *rs485_store;                  /* a file for what the motor drives are told to keep (t113_rs485.c) */

    /* the pins */
    MemoryRegion pio;
    uint32_t pio_regs[0x400 / 4];
    uint32_t pin_level[PIO_PORTS];      /* what is put on each pin from outside */
    qemu_irq pio_irq[PIO_PORTS];
    qemu_irq *pin_in;                   /* PIO_PORTS * 32: to put a level on a pin */

    /* the screen */
    MemoryRegion de, tcon;
    uint32_t de_regs[T113_DE_SIZE / 4];
    uint32_t tcon_regs[0x12000 / 4];
    QemuConsole *con;
    QEMUTimer *frame;
    qemu_irq lcd_irq;

    /* the video engine */
    MemoryRegion ve;
    uint32_t ve_regs[0x1000 / 4];
    uint8_t ve_quant[2][64];            /* [1] for brightness, [0] for colour */
    uint32_t ve_ram[512], ve_ram_at;    /* the Huffman tables, as the program lays them out */
    qemu_irq ve_irq;
};

/*
 * The screen.  The display engine composes its layers and the timing controller sends the
 * picture to the panel; here the picture is made of the two layers Creality's programs use,
 * as the kernel's driver sets them up: a video layer (the start-up animation) and over it
 * the drawn one, as transparent as its pixels say.  Neither is scaled or moved; all other
 * registers keep what is written.
 * The timing controller reports the start of each picture (60 a second), which the driver
 * waits for when it changes anything.
 */
/*
 * A layer's registers, in words: 0 attributes (bit 0: shown; bits 1-2: how transparent, 0 by
 * each pixel's own value, 1 by bits 24-31 here; bits 8-12: pixel format), 1 size (height - 1
 * << 16 | width - 1), 3.. bytes a line, then where in memory - for the video layer three of
 * each (brightness and two colours), for the other one.
 */
#define DE_VI           0x102000        /* mixer 0, channel 0: video */
#define DE_UI           0x103000        /* mixer 0, channel 1: the drawn picture, over the video */
#define TCON_LCD        0x1000          /* the panel's controller within T113_TCON */
#define TCON_GCTL       (TCON_LCD + 0x00)   /* bit 31: on */
#define TCON_GINT0      (TCON_LCD + 0x04)   /* bit 31: tell about each picture; bit 15: one began */

static uint64_t t113_de_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    return s->de_regs[addr / 4];
}

static void t113_de_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    s->de_regs[addr / 4] = value;
}

static void t113_lcd_irq(T113State *s)
{
    uint32_t v = s->tcon_regs[TCON_GINT0 / 4];

    qemu_set_irq(s->lcd_irq, (v & BIT(31)) && (v & BIT(15)));
}

static uint64_t t113_tcon_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    return s->tcon_regs[addr / 4];
}

static void t113_tcon_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    s->tcon_regs[addr / 4] = value;
    if (addr == TCON_GINT0) {
        t113_lcd_irq(s);
    }
}

static const MemoryRegionOps t113_de_ops = {
    .read = t113_de_read,
    .write = t113_de_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps t113_tcon_ops = {
    .read = t113_tcon_read,
    .write = t113_tcon_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void t113_frame(void *opaque)
{
    T113State *s = opaque;

    if (s->tcon_regs[TCON_GCTL / 4] & BIT(31)) {
        s->tcon_regs[TCON_GINT0 / 4] |= BIT(15);
        t113_lcd_irq(s);
    }
    timer_mod(s->frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / 60);
}

/*
 * Starting the second processor.  The firmware (OP-TEE, asked by the kernel) writes where it
 * is to begin into the "soft entry" register of its number and lets go of its reset line: a
 * bit for each processor in the first register here.  On the chip the processor then runs
 * the boot ROM, which jumps to that address, still in the secure world; here it starts there.
 */
static uint64_t t113_cpucfg_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    return s->cpucfg_regs[addr / 4];
}

static void t113_cpucfg_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;
    uint32_t was = s->cpucfg_regs[addr / 4];
    int i;

    s->cpucfg_regs[addr / 4] = value;
    for (i = 1; addr == 0 && i < T113_NCPU; i++) {
        if ((value & ~was) & BIT(i)) {
            arm_set_cpu_on(arm_cpu_mp_affinity(s->cpu[i]), s->r_cpucfg_regs[(0x1c4 + i * 4) / 4], 0, 3, false);
        } else if ((was & ~value) & BIT(i)) {
            arm_set_cpu_off(arm_cpu_mp_affinity(s->cpu[i]));
        }
    }
}

static uint64_t t113_r_cpucfg_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    return s->r_cpucfg_regs[addr / 4];
}

static void t113_r_cpucfg_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    s->r_cpucfg_regs[addr / 4] = value;
}

static const MemoryRegionOps t113_cpucfg_ops = {
    .read = t113_cpucfg_read,
    .write = t113_cpucfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps t113_r_cpucfg_ops = {
    .read = t113_r_cpucfg_read,
    .write = t113_r_cpucfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * The pins.  Each port has 0x30 bytes of registers: what each pin is for (four bits a pin;
 * 0 input, 1 output, 14 interrupt), then at 0x10 the levels.  From 0x200 each port has 0x20
 * bytes for its interrupts: when a pin asks (four bits a pin: 0 rising, 1 falling, 2 while
 * high, 3 while low, 4 any change), at 0x10 which pins may, at 0x14 which have.  Read back,
 * the levels are what the chip drives on its outputs and what is put on the others from
 * outside; nothing outside pulls a pin up, so an unconnected input reads 0.
 */
static bool t113_pin_is_output(T113State *s, int port, int pin)
{
    return ((s->pio_regs[(port * 0x30 + (pin / 8) * 4) / 4] >> (pin % 8 * 4)) & 0xf) == 1;
}

static uint32_t t113_pio_levels(T113State *s, int port)
{
    uint32_t v = 0;
    int pin;

    for (pin = 0; pin < 32; pin++) {
        uint32_t from = t113_pin_is_output(s, port, pin) ? s->pio_regs[(port * 0x30 + 0x10) / 4] : s->pin_level[port];

        v |= from & BIT(pin);
    }
    return v;
}

static void t113_pio_irqs(T113State *s, int port)
{
    uint32_t *e = &s->pio_regs[(0x200 + port * 0x20) / 4];
    int pin;

    for (pin = 0; pin < 32; pin++) {        /* a pin that asks while high or low goes on asking */
        int how = (e[pin / 8] >> (pin % 8 * 4)) & 0xf;
        bool level = s->pin_level[port] & BIT(pin);

        if ((how == 2 && level) || (how == 3 && !level)) {
            e[5] |= BIT(pin);
        }
    }
    qemu_set_irq(s->pio_irq[port], (e[5] & e[4]) != 0);
}

static void t113_pin_set(void *opaque, int n, int level)
{
    T113State *s = opaque;
    int port = n / 32, pin = n % 32;
    uint32_t *e = &s->pio_regs[(0x200 + port * 0x20) / 4];
    int how = (e[pin / 8] >> (pin % 8 * 4)) & 0xf;
    bool was = s->pin_level[port] & BIT(pin);

    s->pin_level[port] = deposit32(s->pin_level[port], pin, 1, !!level);
    if (was != !!level && (how == 4 || (how == 0 && level) || (how == 1 && !level))) {
        e[5] |= BIT(pin);
    }
    t113_pio_irqs(s, port);
}

static uint64_t t113_pio_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    if (addr < PIO_PORTS * 0x30 && addr % 0x30 == 0x10) {
        return t113_pio_levels(s, addr / 0x30);
    }
    return s->pio_regs[addr / 4];
}

static void t113_pio_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    if (addr >= 0x200 && addr < 0x200 + PIO_PORTS * 0x20) {
        int port = (addr - 0x200) / 0x20;

        if ((addr - 0x200) % 0x20 == 0x14) {        /* writing 1 says "seen" */
            s->pio_regs[addr / 4] &= ~value;
        } else {
            s->pio_regs[addr / 4] = value;
        }
        t113_pio_irqs(s, port);
        return;
    }
    s->pio_regs[addr / 4] = value;
}

static const MemoryRegionOps t113_pio_ops = {
    .read = t113_pio_read,
    .write = t113_pio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * The touch chip: a Goodix GT9xx at address 0x14 of I2C bus 3, its interrupt line on PE15
 * (the device tree's ctp node; its "480 x 800" there is not what the chip is set to).  It is
 * the chip of the K1's screen and works as written down there (hw/mips/x2000_touch.c):
 * registers with 16-bit addresses, 0x8047.. the configuration, 0x8140 the name, 0x814e the
 * status (bit 7 "there is data", low bits the number of fingers), from 0x814f eight bytes a
 * finger.  The driver reads the status when the line pulses and writes 0 to it; while a
 * finger is down the chip reports about a hundred times a second, and once more when it lifts.
 */
void t113_wifi_init(BusState *sdbus, qemu_irq sdio_irq);
Chardev *t113_rs485_new(const char *store);

#define T113_UART_RS485 5               /* ttyS5: the line to the motor drives and the RFID board */

#define TYPE_T113_GT9XX "t113-gt9xx"
OBJECT_DECLARE_SIMPLE_TYPE(T113TouchState, T113_GT9XX)

#define GT9XX_PIN       (4 * 32 + 15)   /* PE15 */
#define GT9XX_BASE      0x8040
#define GT9XX_W         240             /* the panel's own dots: Creality's screen program takes the */
#define GT9XX_H         320             /* chip's numbers as places on the picture, unscaled */

struct T113TouchState {
    I2CSlave parent_obj;
    T113State *m;
    uint16_t reg;
    unsigned byte;
    uint8_t mem[0x200];             /* registers 0x8040.. */
    int ax, ay;                     /* the pointer in the window, 0..INPUT_EVENT_ABS_MAX */
    bool down, was_down;
    unsigned posted, taken;         /* reports put into the status / read by the driver */
    QEMUTimer *report, *pulse;
};

static uint8_t *gt9xx_at(T113TouchState *s, uint16_t reg)
{
    static uint8_t nothing;

    nothing = 0;
    return reg >= GT9XX_BASE && reg < GT9XX_BASE + sizeof(s->mem) ? &s->mem[reg - GT9XX_BASE] : &nothing;
}

static void gt9xx_pulse_end(void *opaque)
{
    T113TouchState *s = opaque;

    qemu_set_irq(s->m->pin_in[GT9XX_PIN], 0);
}

static void gt9xx_pulse(T113TouchState *s)
{
    /* both edges, whichever the driver was told to take */
    qemu_set_irq(s->m->pin_in[GT9XX_PIN], 1);
    timer_mod(s->pulse, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
}

static void gt9xx_report(void *opaque)
{
    T113TouchState *s = opaque;
    double wx = s->ax / (INPUT_EVENT_ABS_MAX + 1.0), wy = s->ay / (INPUT_EVENT_ABS_MAX + 1.0);
    unsigned turn = s->m->rotate / 90;
    /* from the place in the window, turned as it is, to the place on the panel */
    /* in the numbers the chip was set to (0x8048: the largest x, then y), as the chip does */
    int w = lduw_le_p(gt9xx_at(s, 0x8048)) ?: GT9XX_W, h = lduw_le_p(gt9xx_at(s, 0x804a)) ?: GT9XX_H;
    int px = w * (turn == 0 ? wx : turn == 1 ? wy : turn == 2 ? 1 - wx : 1 - wy);
    int py = h * (turn == 0 ? wy : turn == 1 ? 1 - wx : turn == 2 ? 1 - wy : wx);
    uint8_t *p = gt9xx_at(s, 0x814f);

    if (!s->down && !s->was_down) {
        return;
    }
    p[0] = 0;
    stw_le_p(p + 1, CLAMP(px, 0, w - 1));
    stw_le_p(p + 3, CLAMP(py, 0, h - 1));
    stw_le_p(p + 5, 0x20);
    *gt9xx_at(s, 0x814e) = 0x80 | (s->down ? 1 : 0);
    s->posted++;
    s->was_down = s->down;
    gt9xx_pulse(s);
    if (s->down) {
        timer_mod(s->report, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
    }
}

static int gt9xx_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        T113_GT9XX(i2c)->byte = 0;
    }
    return 0;
}

static int gt9xx_send(I2CSlave *i2c, uint8_t data)
{
    T113TouchState *s = T113_GT9XX(i2c);

    if (s->byte == 0) {
        s->reg = data << 8;
    } else if (s->byte == 1) {
        s->reg |= data;
    } else if (s->reg == 0x814e && !data && s->taken != s->posted) {
        /* a newer report came between the driver's reading and this clearing: it must stay */
        s->reg++;
        gt9xx_pulse(s);
    } else {
        *gt9xx_at(s, s->reg++) = data;
    }
    s->byte++;
    return 0;
}

static uint8_t gt9xx_recv(I2CSlave *i2c)
{
    T113TouchState *s = T113_GT9XX(i2c);

    if (s->reg == 0x814e) {
        s->taken = s->posted;
    }
    /*
     * 0x41e4 reads 0 here, not the 0xbe the driver takes for "the chip's own program runs":
     * it says "Firmware error, no config sent!" and leaves the chip as it is.  With 0xbe it
     * sends its own configuration, 480 x 800, and every touch lands in the wrong place of
     * Creality's 240 x 320 picture (tried) - so the printer's chip very likely answers as
     * this one does.  To be looked at on a real printer: dmesg | grep -i -e gt9 -e firmware
     */
    return *gt9xx_at(s, s->reg++);
}

static void gt9xx_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    T113TouchState *s = T113_GT9XX(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        if (evt->abs.axis == INPUT_AXIS_X) {
            s->ax = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            s->ay = evt->abs.value;
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN && evt->btn.button == INPUT_BUTTON_LEFT) {
        s->down = evt->btn.down;
    }
}

static void gt9xx_input_sync(DeviceState *dev)
{
    T113TouchState *s = T113_GT9XX(dev);

    if (s->down != s->was_down && !timer_pending(s->report)) {
        timer_mod(s->report, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static const QemuInputHandler gt9xx_input = {
    .name = "Creality Hi touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = gt9xx_input_event,
    .sync = gt9xx_input_sync,
};

static void gt9xx_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = gt9xx_event;
    k->send = gt9xx_send;
    k->recv = gt9xx_recv;
}

static void t113_touch_init(T113State *m, I2CBus *bus)
{
    T113TouchState *s = T113_GT9XX(i2c_slave_create_simple(bus, TYPE_T113_GT9XX, 0x14));
    uint8_t *cfg = gt9xx_at(s, 0x8047), sum = 0;
    int i;

    s->m = m;
    s->report = timer_new_ns(QEMU_CLOCK_VIRTUAL, gt9xx_report, s);
    s->pulse = timer_new_ns(QEMU_CLOCK_VIRTUAL, gt9xx_pulse_end, s);
    cfg[0] = 0x41;                              /* configuration version */
    stw_le_p(cfg + 1, GT9XX_W);
    stw_le_p(cfg + 3, GT9XX_H);
    cfg[5] = 2;                                 /* fingers */
    cfg[6] = 0x34;                              /* data on the rising edge */
    for (i = 0; i < 0x80ff - 0x8047; i++) {
        sum += cfg[i];
    }
    cfg[0x80ff - 0x8047] = -sum;
    cfg[0x8100 - 0x8047] = 1;
    memcpy(gt9xx_at(s, 0x8140), "911", 4);
    stw_le_p(gt9xx_at(s, 0x8144), 0x1060);      /* firmware version */
    stw_le_p(gt9xx_at(s, 0x8146), GT9XX_W);
    stw_le_p(gt9xx_at(s, 0x8148), GT9XX_H);
    qemu_input_handler_activate(qemu_input_handler_register(DEVICE(s), &gt9xx_input));
}

/*
 * The IOMMU.  Devices that read memory by themselves (the display engine among them) are
 * given addresses of their own by the kernel, which this unit turns into the memory's: a
 * table of 4096 entries, one for each MiB (there when its two low bits are 01), each leading
 * to a table of 256 for its pages (there when bit 1 is set).  The kernel hands out these
 * addresses from 0 up.  The registers keep what is written; the
 * three "do it now" ones are done at once.
 */
#define IOMMU_ENABLE    0x20
#define IOMMU_TTB       0x50            /* where the first table is */

static uint64_t t113_iommu_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;

    return s->iommu_regs[addr / 4];
}

static void t113_iommu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    if (addr == 0x80 || addr == 0x98 || addr == 0xa8) {     /* flush, forget an address: done */
        value = 0;
    }
    s->iommu_regs[addr / 4] = value;
}

static const MemoryRegionOps t113_iommu_ops = {
    .read = t113_iommu_read,
    .write = t113_iommu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* a device's address to the memory's; 0 where the tables have nothing */
static uint32_t t113_iommu_translate(T113State *s, uint32_t addr)
{
    uint32_t entry;

    if (!(s->iommu_regs[IOMMU_ENABLE / 4] & 1)) {
        return addr;
    }
    entry = ldl_le_phys(&address_space_memory, (s->iommu_regs[IOMMU_TTB / 4] & ~0x3fffu) + (addr >> 20) * 4);
    if ((entry & 3) != 1) {
        return 0;
    }
    entry = ldl_le_phys(&address_space_memory, (entry & ~0x3ffu) + ((addr >> 12) & 0xff) * 4);
    if (!(entry & 2)) {                 /* a page's entry is there by bit 1 */
        return 0;
    }
    return (entry & ~0xfffu) | (addr & 0xfff);
}

/* one line of a layer's memory, which may lie across two pages; false if it is not there */
static bool t113_line(T113State *s, uint32_t addr, uint8_t *to, int bytes)
{
    while (bytes > 0) {
        int n = MIN(bytes, 0x1000 - (addr & 0xfff));
        uint32_t at = t113_iommu_translate(s, addr);

        if (!at || address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, to, n) != MEMTX_OK) {
            return false;
        }
        addr += n; to += n; bytes -= n;
    }
    return true;
}

/*
 * The video engine, as far as Creality's start-up pictures need it: decoding a JPEG.
 * (/sbin/boot-play, through Allwinner's libraries; what they ask of the hardware, access by
 * access, is in ~/nocry-work/src/hi-ve-jpeg.md.  Without it the program asked ninety times
 * for the engine's version and then showed an undecoded - green - picture.)
 *
 * The program reads the file's headers itself and gives the engine:
 *   0x180       the two quantisation tables, an entry a write: bit 14 brightness's, bits 8-13
 *               which entry (in the file's order), bits 0-7 the value
 *   0x1e0, 1e4  the Huffman tables: where to write, then 512 words - four tables (DC and AC
 *               for brightness, DC and AC for colour), for each 16 first codes (0xffff: no
 *               code of that length) and 16 first places in its list of values; the lists
 *               from byte 0x400, 0x100 apart
 *   0x1b8       the picture's size in units, less one: down << 16 | across
 *   0x11b       (a byte) bits 3-5: how colour is sampled (0: half both ways)
 *   0x1c0       the restart interval
 *   0x128..130  where the compressed data is, from which bit, how many bits
 *   0x1cc, 1d0  where brightness goes and where colour: two planes one after the other
 *               (0xc4 bytes apart), rows 0xc8's low and high halves apart
 *   0x118       (a byte) 0x0e: decode
 * and then waits for the interrupt (0x11c bit 0: done; cleared by writing it; 0x114 bits 2-6
 * enable it, and the kernel's handler clears those).  All addresses are the IOMMU's.
 * The engine's version, 0xe0 and 0xe4, is what the library's own list has for this chip.
 */
#define VE_ENGINE       0x000
#define VE_STATUS_TOP   0x004
#define VE_VERSION      0x0e0
#define VE_CTRL         0x114
#define VE_TRIGGER      0x118
#define VE_STATUS       0x11c

static void t113_ve_irq(T113State *s)
{
    qemu_set_irq(s->ve_irq, (s->ve_regs[VE_CTRL / 4] & 0x7c) && (s->ve_regs[VE_STATUS / 4] & 0xf));
}

static void t113_ve_store(T113State *s, uint32_t addr, const uint8_t *from, int bytes)
{
    while (bytes > 0) {
        int n = MIN(bytes, 0x1000 - (addr & 0xfff));
        uint32_t at = t113_iommu_translate(s, addr);

        if (at) {
            address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, from, n);
        }
        addr += n; from += n; bytes -= n;
    }
}

static void t113_ve_huffman(T113State *s, int slot, NocryJpegHuff *h)
{
    const uint8_t *ram = (const uint8_t *)s->ve_ram;    /* little-endian words, as the guest wrote them */
    const uint8_t *t = ram + slot * 0x40;
    uint8_t counts[16];
    int len;

    for (len = 0; len < 16; len++) {
        int code = t[2 * len] | t[2 * len + 1] << 8, at = t[0x20 + len];
        int next = len < 15 ? t[0x20 + len + 1] : 256;

        counts[len] = code == 0xffff ? 0 : MIN(MAX(next - at, 0), 255);
    }
    nocry_jpeg_huffman(h, counts, ram + 0x400 + slot * 0x100);
}

static void t113_ve_decode(T113State *s)
{
    static const uint8_t factors[6][2] = { { 2, 2 }, { 4, 1 }, { 2, 1 }, { 1, 1 }, { 1, 2 }, { 1, 1 } };
    const uint32_t *r = s->ve_regs;
    int format = r[VE_TRIGGER / 4] >> 27 & 7, i, y;
    uint32_t from = (r[0x128 / 4] & 0x0ffffff0) | (r[0x128 / 4] & 0xf) << 28;
    uint32_t bytes = (r[0x130 / 4] + 7) / 8, stride = r[0xc8 / 4] & 0xffff, cstride = r[0xc8 / 4] >> 16;
    NocryJpeg j = { .restart = r[0x1c0 / 4] & 0xffff };
    g_autofree uint8_t *data = NULL;

    if (format > 5 || format == 1 || bytes > 16 * MiB) {
        return;                                 /* a sampling this does not decode: no picture, no "done" */
    }
    j.ncomp = format == 5 ? 1 : 3;
    j.width = ((r[0x1b8 / 4] & 0xffff) + 1) * 8 * factors[format][0];
    j.height = ((r[0x1b8 / 4] >> 16) + 1) * 8 * factors[format][1];
    for (i = 0; i < j.ncomp; i++) {
        j.comp[i].h = i ? 1 : factors[format][0];
        j.comp[i].v = i ? 1 : factors[format][1];
        j.comp[i].qt = j.comp[i].dc = j.comp[i].ac = i ? 1 : 0;
    }
    for (i = 0; i < 64; i++) {
        j.qt[0][i] = s->ve_quant[1][i];
        j.qt[1][i] = s->ve_quant[0][i];
    }
    t113_ve_huffman(s, 0, &j.dc[0]);
    t113_ve_huffman(s, 1, &j.ac[0]);
    t113_ve_huffman(s, 2, &j.dc[1]);
    t113_ve_huffman(s, 3, &j.ac[1]);
    data = g_malloc0(bytes + 1);
    if (!t113_line(s, from + r[0x12c / 4] / 8, data, bytes) || nocry_jpeg_scan(&j, data, bytes) < 0) {
        nocry_jpeg_free(&j);
        return;
    }
    for (y = 0; y < j.comp[0].rows; y++) {
        t113_ve_store(s, r[0x1cc / 4] + y * (stride ? stride : j.comp[0].stride),
                      j.comp[0].plane + y * j.comp[0].stride, j.comp[0].stride);
    }
    for (i = 1; i < j.ncomp; i++) {
        /* the plane at the address is the red-difference one (Cr, "V"), then the blue: what the library asks for as YV12 */
        const NocryJpegComp *c = &j.comp[3 - i];

        for (y = 0; y < c->rows; y++) {
            t113_ve_store(s, r[0x1d0 / 4] + (i - 1) * r[0xc4 / 4] + y * (cstride ? cstride : c->stride),
                          c->plane + y * c->stride, c->stride);
        }
    }
    nocry_jpeg_free(&j);
    s->ve_regs[VE_STATUS / 4] |= 1;
}

static uint64_t t113_ve_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;
    uint32_t v = s->ve_regs[addr / 4];

    switch (addr & ~3) {
    case VE_STATUS_TOP:
        v |= 0x200;                             /* idle */
        break;
    case VE_VERSION:
        v = 0x00013010;
        break;
    case VE_VERSION + 4:
        v = 0x00010210;
        break;
    case 0x0f0:
        v = 0;
        break;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void t113_ve_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;
    uint32_t *reg = &s->ve_regs[addr / 4], v = deposit64(*reg, (addr & 3) * 8, size * 8, value);

    switch (addr & ~3) {
    case VE_STATUS:
        *reg &= ~(v & 0xf);                     /* written to clear */
        t113_ve_irq(s);
        return;
    case 0x180:
        s->ve_quant[v >> 14 & 1][v >> 8 & 63] = v;
        break;
    case 0x1e0:
        s->ve_ram_at = v;
        break;
    case 0x1e4:
        s->ve_ram[s->ve_ram_at++ % 512] = cpu_to_le32(v);
        break;
    }
    *reg = v;
    if (addr == VE_TRIGGER && (value & 0xff) == 0x0e && !(s->ve_regs[VE_ENGINE / 4] & 0xf)) {
        t113_ve_decode(s);
    }
    t113_ve_irq(s);
}

static const MemoryRegionOps t113_ve_ops = {
    .read = t113_ve_read,
    .write = t113_ve_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static bool t113_row_black(DisplaySurface *surface, int y, int width)
{
    const uint32_t *p = (const uint32_t *)((uint8_t *)surface_data(surface) + y * surface_stride(surface));
    int x;

    for (x = 0; x < width; x++) {
        if (p[x] & 0xffffff) {
            return false;
        }
    }
    return true;
}

static bool t113_screen_update(void *opaque)
{
    T113State *s = opaque;
    const uint32_t *vi = &s->de_regs[DE_VI / 4], *ui = &s->de_regs[DE_UI / 4];
    bool vi_on = vi[0] & 1, ui_on = ui[0] & 1;
    uint32_t size = ui_on ? ui[1] : vi[1];
    int w = (size & 0x1fff) + 1, h = ((size >> 16) & 0x1fff) + 1, x, y;
    int vfmt = (vi[0] >> 8) & 0x1f, ufmt = (ui[0] >> 8) & 0x1f, ualpha = (ui[0] >> 1) & 3;
    int ubytes = ufmt >= 10 ? 2 : ufmt >= 8 ? 3 : 4;
    DisplaySurface *surface = qemu_console_surface(s->con);
    g_autofree uint8_t *line = NULL, *ly = NULL, *lu = NULL, *lv = NULL;
    g_autofree uint32_t *pic = NULL;
    unsigned turn = s->rotate / 90 % 4;
    int sw, sh, first = -1, last = -1;

    if ((!vi_on && !ui_on) || w > 2048 || h > 2048) {
        return true;    /* nothing shown yet: the picture stays as it was */
    }
    sw = turn & 1 ? h : w;
    sh = turn & 1 ? w : h;
    if (surface_width(surface) != sw || surface_height(surface) != sh) {
        qemu_console_resize(s->con, sw, sh);
        surface = qemu_console_surface(s->con);
        first = 0;
        last = sh - 1;
    }
    pic = g_new(uint32_t, w * h);
    line = g_malloc(w * 4);
    ly = g_malloc0(w);
    lu = g_malloc0(w);
    lv = g_malloc0(w);
    for (y = 0; y < h; y++) {
        uint32_t *to = pic + y * w;
        /* underneath: the video layer (three planes, colour at half the resolution), else black */
        bool video = vi_on && vfmt >= 8 && vfmt <= 10 && ((vi[1] & 0x1fff) + 1 == w) &&
                     t113_line(s, vi[6] + y * vi[3], ly, w);
        bool top = ui_on && t113_line(s, ui[4] + y * ui[3], line, w * ubytes);

        if (video) {
            if (vfmt == 10) {
                video = t113_line(s, vi[7] + (y / 2) * vi[4], lu, w / 2) && t113_line(s, vi[8] + (y / 2) * vi[5], lv, w / 2);
            } else {
                video = t113_line(s, vi[7] + (y / 2) * vi[4], lu, w);     /* the two colours in turn */
            }
        }
        for (x = 0; x < w; x++) {
            int r = 0, g = 0, b = 0;

            if (video) {
                int c = ly[x] - 16, d, e;

                if (vfmt == 10) {
                    d = lu[x / 2] - 128; e = lv[x / 2] - 128;
                } else {
                    d = lu[(x & ~1) + (vfmt == 9)] - 128; e = lu[(x & ~1) + (vfmt != 9)] - 128;
                }
                r = clamp8((298 * c + 409 * e + 128) >> 8);
                g = clamp8((298 * c - 100 * d - 208 * e + 128) >> 8);
                b = clamp8((298 * c + 516 * d + 128) >> 8);
            }
            if (top) {
                const uint8_t *p = line + x * ubytes;
                int tr, tg, tb, a = 255;

                if (ubytes == 2) {              /* 10: RGB565, the others of this size alike enough */
                    uint16_t v = lduw_le_p(p);

                    tr = (v >> 11) << 3; tg = ((v >> 5) & 0x3f) << 2; tb = (v & 0x1f) << 3;
                } else if (ufmt == 1 || ufmt == 5 || ufmt == 9) {       /* ABGR, XBGR, BGR: red first */
                    tr = p[0]; tg = p[1]; tb = p[2]; a = ufmt == 1 ? p[3] : 255;
                } else if (ufmt == 2 || ufmt == 6) {                    /* RGBA, RGBX */
                    tr = p[3]; tg = p[2]; tb = p[1]; a = ufmt == 2 ? p[0] : 255;
                } else if (ufmt == 3 || ufmt == 7) {                    /* BGRA, BGRX */
                    tr = p[1]; tg = p[2]; tb = p[3]; a = ufmt == 3 ? p[0] : 255;
                } else {                                                /* ARGB, XRGB, RGB: blue first */
                    tr = p[2]; tg = p[1]; tb = p[0]; a = ufmt == 0 ? p[3] : 255;
                }
                if (ualpha == 1) {              /* one transparency for the whole layer */
                    a = ui[0] >> 24;
                }
                r = (tr * a + r * (255 - a)) / 255;
                g = (tg * a + g * (255 - a)) / 255;
                b = (tb * a + b * (255 - a)) / 255;
            }
            to[x] = rgb_to_pixel32(r, g, b);
        }
    }
    /* to the window, turned as the machine's "rotate" says */
    for (y = 0; y < sh; y++) {
        uint32_t *to = (uint32_t *)((uint8_t *)surface_data(surface) + y * surface_stride(surface));

        for (x = 0; x < sw; x++) {
            int px = turn == 0 ? x : turn == 1 ? y : turn == 2 ? w - 1 - x : w - 1 - y;
            int py = turn == 0 ? y : turn == 1 ? h - 1 - x : turn == 2 ? h - 1 - y : x;

            if (to[x] != pic[py * w + px]) {
                to[x] = pic[py * w + px];
                first = first < 0 ? y : first;
                last = MAX(last, y);
            }
        }
    }
    /*
     * Only the rows that changed, and nothing when nothing did: the window's side draws
     * (and scales) what it is told of under the lock that the processors need for every
     * interrupt and clock read - a whole picture thirty times a second took half of the
     * emulator's time and slowed the printer's kernel to a half.
     */
    if (first >= 0) {
        /*
         * A desktop that scales windows by a fraction leaves a faint line at the edge of a
         * part redrawn alone (seen: through the row of buttons, where the graph over them
         * had changed).  In black nothing can show: the part told of is widened to end in
         * black rows, or at the picture's edges.
         */
        while (first > 0 && !(t113_row_black(surface, first, sw) && t113_row_black(surface, first - 1, sw))) {
            first--;
        }
        while (last < sh - 1 && !(t113_row_black(surface, last, sw) && t113_row_black(surface, last + 1, sw))) {
            last++;
        }
        qemu_console_update(s->con, 0, first, sw, last - first + 1);
    }
    return true;
}

static const GraphicHwOps t113_screen_ops = {
    .gfx_update = t113_screen_update,
};

/*
 * The clock controller: what is written is read back.  A phase-locked loop that is switched
 * on (bit 31) says at once that it has locked (bit 28), which the loaders wait for.  So does
 * one whose lock detection is on (bit 29) while it is off: the kernel sets the video decoder's
 * loop to a new rate that way (boot-play: 0x58 <- 0x28001801) and warns after 70 ms without
 * the lock bit.  Whether the chip says "locked" then is a guess: to be looked at on a real
 * printer (dmesg | grep -c ccu_nkmp_set_rate).
 */
static uint64_t t113_ccu_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;
    uint32_t v = s->ccu_regs[addr / 4];

    if (addr < 0x100 && (v & (BIT(31) | BIT(29)))) {
        v |= BIT(28);
    }
    return v;
}

static void t113_ccu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    s->ccu_regs[addr / 4] = value;
}

/*
 * The real-time clock (and the registers kept through a reset, and its clock gates): what is
 * written is read back - the driver tries that before anything else and gives the clock up
 * otherwise - and the two registers of the time count on: days (0x10) and hours, minutes,
 * seconds (0x14).  It starts at this computer's time.  The driver counts the days from 1 on
 * 2020-01-01 (its own value for an unset alarm says so).
 */
#define RTC_DAY_ONE     18261           /* 2019-12-31 in days from 1970 */
static int64_t t113_rtc_seconds(T113State *s)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND + s->rtc_offset;
}

static uint64_t t113_rtc_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;
    int64_t t = t113_rtc_seconds(s);

    switch (addr) {
    case 0x00:
        return s->rtc_regs[0] & ~(BIT(7) | BIT(8));     /* a time just written has been taken */
    case 0x04:
        return s->rtc_regs[1] | 1;      /* it counts by the 32768 Hz crystal, not the chip's own oscillator */
    case 0x10:
        return MAX(t / 86400 - RTC_DAY_ONE, 1);
    case 0x14:
        return ((t % 86400 / 3600) << 16) | ((t % 3600 / 60) << 8) | (t % 60);
    default:
        return s->rtc_regs[addr / 4];
    }
}

static void t113_rtc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;
    int64_t t = t113_rtc_seconds(s), want = t;

    s->rtc_regs[addr / 4] = value;
    if (addr == 0x10) {
        want = ((int64_t)(value & 0xffff) + RTC_DAY_ONE) * 86400 + t % 86400;
    } else if (addr == 0x14) {
        want = t / 86400 * 86400 + ((value >> 16) & 0x1f) * 3600 + ((value >> 8) & 0x3f) * 60 + (value & 0x3f);
    }
    s->rtc_offset += want - t;
}

static const MemoryRegionOps t113_rtc_ops = {
    .read = t113_rtc_read,
    .write = t113_rtc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps t113_ccu_ops = {
    .read = t113_ccu_read,
    .write = t113_ccu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * The boot package: a table of named parts.  Each of U-Boot and OP-TEE begins with a jump,
 * its name, and further on the address it is to run at.
 */
static void t113_load_package(T113State *s, const char *name)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree uint8_t *b = NULL;
    gsize len;
    uint32_t n, i;

    if (!g_file_get_contents(path ?: name, (char **)&b, &len, NULL) || len < 0x400 ||
        memcmp(b, "sunxi-package", 13) != 0) {
        error_report("%s is not an Allwinner boot package (the \"uboot\" of a firmware update)", name);
        exit(1);
    }
    n = ldl_le_p(b + 0x20);
    for (i = 0; i < n && 0x40 + (i + 1) * 0x170 <= len; i++) {
        const uint8_t *item = b + 0x40 + i * 0x170;
        uint32_t off = ldl_le_p(item + 64), size = ldl_le_p(item + 68), run;

        if ((uint64_t)off + size > len || size < 0x30) {
            continue;
        }
        if (!strcmp((const char *)item, "dtb")) {
            if (s->debug_uart) {
                /*
                 * For development: the printer's second UART, which nothing on it uses and
                 * its device tree leaves switched off, switched on - a line of our own into
                 * the running system (tools/hi-image.py --shell puts a shell on it).
                 */
                int node = fdt_path_offset(b + off, "/soc@3000000/uart@2500400");
                int plen = 0;

                if (node < 0 || !fdt_getprop(b + off, node, "status", &plen) || plen < 5 ||
                    fdt_setprop_inplace(b + off, node, "status", "okay\0\0\0\0\0\0\0\0\0\0\0", plen) < 0) {
                    error_report("debug-uart: no second UART in this device tree");
                    exit(1);
                }
                /* it takes no pins: those its node names belong to parts the printer does use */
                fdt_nop_property(b + off, node, "pinctrl-names");
                fdt_nop_property(b + off, node, "pinctrl-0");
                fdt_nop_property(b + off, node, "pinctrl-1");
            }
            rom_add_blob_fixed("t113.dtb", b + off, size, T113_DTB_ADDR);
            continue;
        }
        run = ldl_le_p(b + off + 0x2c);
        if (!strcmp((const char *)item, "u-boot")) {
            s->uboot_entry = run;
            if (size >= 0x600) {
                /* what boot0 writes into U-Boot's header about the start it made */
                uint8_t *head = b + off;

                stl_le_p(head + 0xe4, T113_STORAGE_EMMC);       /* started from the eMMC */
                head[0x4e8] = 1;                                /* a secure OS is there */
                stl_le_p(head + 0x4f8, s->parent_obj.ram_size / MiB);   /* memory found */
            }
        } else if (!strcmp((const char *)item, "optee")) {
            s->optee_entry = run;
        } else {
            continue;
        }
        rom_add_blob_fixed((const char *)item, b + off, size, run);
    }
    if (!s->uboot_entry || !s->optee_entry) {
        error_report("%s: no U-Boot or no OP-TEE in the boot package", name);
        exit(1);
    }
}

/* what a saved state keeps of the parts made in this file, so that a started printer can be taken up again */
static const VMStateDescription vmstate_t113 = {
    .name = "creality-t113",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(ccu_regs, T113State, 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(rtc_regs, T113State, 0x400 / 4),
        VMSTATE_INT64(rtc_offset, T113State),
        VMSTATE_UINT32_ARRAY(iommu_regs, T113State, 0x400 / 4),
        VMSTATE_UINT32_ARRAY(pio_regs, T113State, 0x400 / 4),
        VMSTATE_UINT32_ARRAY(cpucfg_regs, T113State, 0x100 / 4),
        VMSTATE_UINT32_ARRAY(r_cpucfg_regs, T113State, 0x400 / 4),
        VMSTATE_UINT32_ARRAY(pin_level, T113State, PIO_PORTS),
        VMSTATE_UINT32_ARRAY(tcon_regs, T113State, 0x12000 / 4),
        VMSTATE_UINT32_ARRAY(de_regs, T113State, T113_DE_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void t113_reset(void *opaque)
{
    T113State *s = opaque;
    int i;

    for (i = 0; i < T113_NCPU; i++) {
        cpu_reset(CPU(s->cpu[i]));
    }
    memset(s->ccu_regs, 0, sizeof(s->ccu_regs));
    memset(s->de_regs, 0, sizeof(s->de_regs));
    memset(s->ve_regs, 0, sizeof(s->ve_regs));
    memset(s->iommu_regs, 0, sizeof(s->iommu_regs));
    memset(s->pio_regs, 0, sizeof(s->pio_regs));
    memset(s->cpucfg_regs, 0, sizeof(s->cpucfg_regs));
    memset(s->r_cpucfg_regs, 0, sizeof(s->r_cpucfg_regs));
    memset(s->tcon_regs, 0, sizeof(s->tcon_regs));
    /* what boot0 leaves switched on: the console's UART (OP-TEE finds its console by this) */
    s->ccu_regs[0x90c / 4] = BIT(16) | BIT(0);
    /* the chip's own value: the bus clock beside the (absent) RISC-V core's divided by 2; as
       zero the kernel warns of a divider that cannot be */
    s->ccu_regs[0xd00 / 4] = 0x100;
    memset(s->rtc_regs, 0, sizeof(s->rtc_regs));
    s->rtc_offset = qemu_clock_get_ns(QEMU_CLOCK_HOST) / NANOSECONDS_PER_SECOND -
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
    if (s->optee_entry) {
        /* as boot0 hands over: OP-TEE in the secure world, U-Boot to follow, the device tree */
        CPUARMState *env = &s->cpu[0]->env;

        env->regs[0] = 0;
        env->regs[1] = 0;
        env->regs[2] = T113_DTB_ADDR;
        env->regs[14] = s->uboot_entry;
        env->regs[15] = s->optee_entry;
        env->thumb = false;
    }
}

static void t113_init(MachineState *machine)
{
    T113State *s = T113_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *gicbus;
    DeviceState *timer;
    int i;

    for (i = 0; i < T113_NCPU; i++) {
        Object *cpu = object_new(machine->cpu_type);

        object_property_set_bool(cpu, "has_el3", true, &error_fatal);
        /* the processors' own timers count the 24 MHz crystal, as the device tree says */
        object_property_set_int(cpu, "cntfrq", 24 * 1000 * 1000, &error_fatal);
        object_property_set_bool(cpu, "start-powered-off", i > 0, &error_fatal);
        object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_fatal);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        s->cpu[i] = ARM_CPU(cpu);
    }
    memory_region_add_subregion(sysmem, T113_RAM_BASE, machine->ram);
    /*
     * Where the chip's boot ROM is.  Its contents are not needed (the machine does its work),
     * but address 0 can be read on the chip, and U-Boot does read it (a strlen() of nothing).
     */
    memory_region_init_rom(&s->rom, NULL, "t113.brom", 0x10000, &error_fatal);
    memory_region_add_subregion(sysmem, 0, &s->rom);
    /* the chip's own small memory, where boot0 runs; OP-TEE clears it */
    memory_region_init_ram(&s->sram, NULL, "t113.sram", 0x8000, &error_fatal);
    memory_region_add_subregion(sysmem, 0x00020000, &s->sram);

    s->gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(s->gic, "num-irq", T113_NSPI + GIC_INTERNAL);
    qdev_prop_set_uint32(s->gic, "revision", 2);
    qdev_prop_set_uint32(s->gic, "num-cpu", T113_NCPU);
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    qdev_prop_set_bit(s->gic, "has-virtualization-extensions", true);
    gicbus = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, T113_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, T113_GIC_CPU);
    sysbus_mmio_map(gicbus, 2, T113_GIC_HYP);
    sysbus_mmio_map(gicbus, 3, T113_GIC_VCPU);
    for (i = 0; i < T113_NCPU; i++) {
        DeviceState *cpu = DEVICE(s->cpu[i]);
        int ppi = T113_NSPI + i * GIC_INTERNAL + GIC_NR_SGIS;

        qdev_connect_gpio_out(cpu, GTIMER_PHYS, qdev_get_gpio_in(s->gic, ppi + T113_PPI_PHYS));
        qdev_connect_gpio_out(cpu, GTIMER_VIRT, qdev_get_gpio_in(s->gic, ppi + T113_PPI_VIRT));
        qdev_connect_gpio_out(cpu, GTIMER_HYP, qdev_get_gpio_in(s->gic, ppi + T113_PPI_HYP));
        qdev_connect_gpio_out(cpu, GTIMER_SEC, qdev_get_gpio_in(s->gic, ppi + T113_PPI_SEC));
        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + T113_NCPU, qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
        sysbus_connect_irq(gicbus, i + 2 * T113_NCPU, qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
        sysbus_connect_irq(gicbus, i + 3 * T113_NCPU, qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));
        sysbus_connect_irq(gicbus, i + 4 * T113_NCPU, qdev_get_gpio_in(s->gic, ppi + T113_PPI_MAINT));
    }

    timer = qdev_new(TYPE_AW_A10_PIT);
    qdev_prop_set_uint32(timer, "clk0-freq", 32768);
    qdev_prop_set_uint32(timer, "clk1-freq", 24 * 1000 * 1000);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, T113_TIMER);
    sysbus_connect_irq(SYS_BUS_DEVICE(timer), 0, qdev_get_gpio_in(s->gic, T113_IRQ_TIMER0));
    sysbus_connect_irq(SYS_BUS_DEVICE(timer), 1, qdev_get_gpio_in(s->gic, T113_IRQ_TIMER1));

    memory_region_init_io(&s->ccu, OBJECT(machine), &t113_ccu_ops, s, "t113.ccu", 0x1000);
    memory_region_add_subregion(sysmem, T113_CCU, &s->ccu);
    memory_region_init_io(&s->rtc, OBJECT(machine), &t113_rtc_ops, s, "t113.rtc", 0x400);
    memory_region_add_subregion(sysmem, T113_RTC, &s->rtc);

    for (i = 0; i < 6; i++) {
        Chardev *chr = serial_hd(i);

        if (!chr && i == T113_UART_RS485) {
            /* nothing given for the RS-485 line (a -serial there takes its place): the boards on it */
            chr = t113_rs485_new(s->rs485_store);
        }
        serial_mm_init(sysmem, T113_UART0 + i * 0x400, 2, qdev_get_gpio_in(s->gic, T113_IRQ_UART0 + i),
                       115200, chr, DEVICE_LITTLE_ENDIAN);
    }

    /* the eMMC: "-drive if=sd,file=IMAGE,format=raw" */
    {
        DeviceState *mmc = qdev_new(TYPE_AW_SDHOST_SUN50I_A64_EMMC);
        DriveInfo *dinfo = drive_get(IF_SD, 0, 0);

        object_property_set_link(OBJECT(mmc), "dma-memory", OBJECT(sysmem), &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(mmc), 0, T113_MMC2);
        sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(s->gic, T113_IRQ_MMC2));
        if (dinfo) {
            DeviceState *card = qdev_new(TYPE_EMMC);

            qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(dinfo), &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(mmc, "sd-bus"), &error_fatal);
        }
    }

    {
        /* the Wi-Fi chip, an SDIO card on the second controller (t113_wifi.c) */
        DeviceState *mmc = qdev_new(TYPE_AW_SDHOST_SUN50I_A64);

        object_property_set_link(OBJECT(mmc), "dma-memory", OBJECT(sysmem), &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(mmc), 0, T113_MMC1);
        sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(s->gic, T113_IRQ_MMC1));
        t113_wifi_init(qdev_get_child_bus(mmc, "sd-bus"), qdev_get_gpio_in_named(mmc, "sdio-irq", 0));
    }

    memory_region_init_io(&s->cpucfg, OBJECT(machine), &t113_cpucfg_ops, s, "t113.cpucfg", sizeof(s->cpucfg_regs));
    memory_region_add_subregion(sysmem, T113_CPUCFG, &s->cpucfg);
    memory_region_init_io(&s->r_cpucfg, OBJECT(machine), &t113_r_cpucfg_ops, s, "t113.r-cpucfg", sizeof(s->r_cpucfg_regs));
    memory_region_add_subregion(sysmem, T113_R_CPUCFG, &s->r_cpucfg);
    memory_region_init_io(&s->pio, OBJECT(machine), &t113_pio_ops, s, "t113.pio", sizeof(s->pio_regs));
    memory_region_add_subregion(sysmem, T113_PIO, &s->pio);
    s->pin_in = qemu_allocate_irqs(t113_pin_set, s, PIO_PORTS * 32);
    for (i = 1; i < PIO_PORTS; i++) {
        s->pio_irq[i] = qdev_get_gpio_in(s->gic, T113_IRQ_PB + (i - 1) * 2);
    }
    {
        DeviceState *twi = qdev_new(TYPE_AW_I2C_SUN6I);

        sysbus_realize_and_unref(SYS_BUS_DEVICE(twi), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(twi), 0, T113_TWI3);
        sysbus_connect_irq(SYS_BUS_DEVICE(twi), 0, qdev_get_gpio_in(s->gic, T113_IRQ_TWI3));
        t113_touch_init(s, I2C_BUS(qdev_get_child_bus(twi, "i2c")));
    }
    {
        /*
         * The mainboard's memory chip, a BL24C16F: 2048 bytes, which such a chip offers as
         * eight chips of 256 at the addresses 0x50 to 0x57.  Klipper keeps notes in it
         * (its [bl24c16f]) and shuts down when it cannot write them.
         */
        DeviceState *twi = qdev_new(TYPE_AW_I2C_SUN6I);
        I2CBus *bus;

        sysbus_realize_and_unref(SYS_BUS_DEVICE(twi), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(twi), 0, T113_TWI1);
        sysbus_connect_irq(SYS_BUS_DEVICE(twi), 0, qdev_get_gpio_in(s->gic, T113_IRQ_TWI1));
        bus = I2C_BUS(qdev_get_child_bus(twi, "i2c"));
        for (i = 0; i < 8; i++) {
            at24c_eeprom_init(bus, 0x50 + i, 256);
        }
    }
    memory_region_init_io(&s->iommu, OBJECT(machine), &t113_iommu_ops, s, "t113.iommu", sizeof(s->iommu_regs));
    memory_region_add_subregion(sysmem, T113_IOMMU, &s->iommu);
    memory_region_init_io(&s->ve, OBJECT(machine), &t113_ve_ops, s, "t113.ve", sizeof(s->ve_regs));
    memory_region_add_subregion(sysmem, T113_VE, &s->ve);
    s->ve_irq = qdev_get_gpio_in(s->gic, T113_VE_SPI);
    memory_region_init_io(&s->de, OBJECT(machine), &t113_de_ops, s, "t113.de", T113_DE_SIZE);
    memory_region_add_subregion(sysmem, T113_DE, &s->de);
    memory_region_init_io(&s->tcon, OBJECT(machine), &t113_tcon_ops, s, "t113.tcon", sizeof(s->tcon_regs));
    memory_region_add_subregion(sysmem, T113_TCON, &s->tcon);
    s->lcd_irq = qdev_get_gpio_in(s->gic, T113_IRQ_LCD);
    s->con = qemu_graphic_console_create(NULL, 0, &t113_screen_ops, s);
    qemu_console_resize(s->con, s->rotate / 90 % 2 ? 320 : 240, s->rotate / 90 % 2 ? 240 : 320);
    s->frame = timer_new_ns(QEMU_CLOCK_VIRTUAL, t113_frame, s);
    timer_mod(s->frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / 60);

    /*
     * The printer's USB socket (for a flash drive, a camera): two standard host controllers
     * side by side, as on Allwinner's other chips.  The kernel also has drivers for USB
     * network adapters, so a "-device usb-net" plugged in here is a network for the printer,
     * which has none otherwise but its Wi-Fi.
     */
    sysbus_create_simple(TYPE_AW_H3_EHCI, T113_EHCI1, qdev_get_gpio_in(s->gic, T113_IRQ_EHCI1));
    sysbus_create_simple(TYPE_SYSBUS_OHCI, T113_EHCI1 + 0x400, qdev_get_gpio_in(s->gic, T113_IRQ_OHCI1));

    /* everything not made yet: reads as 0, and "-d unimp" tells who asked for what */
    create_unimplemented_device("t113.io", 0x01000000, 0x0f000000);

    if (machine->firmware) {
        t113_load_package(s, machine->firmware);
    }
    qemu_register_reset(t113_reset, s);
    vmstate_register(NULL, 0, &vmstate_t113, s);
}

static void t113_get_rotate(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &T113_MACHINE(obj)->rotate, errp);
}

static void t113_set_rotate(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value % 90 || value >= 360) {
        error_setg(errp, "rotate: 0, 90, 180 or 270");
        return;
    }
    T113_MACHINE(obj)->rotate = value;
}

static bool t113_get_debug_uart(Object *obj, Error **errp)
{
    return T113_MACHINE(obj)->debug_uart;
}

static void t113_set_debug_uart(Object *obj, bool value, Error **errp)
{
    T113_MACHINE(obj)->debug_uart = value;
}

static char *t113_get_rs485_store(Object *obj, Error **errp)
{
    return g_strdup(T113_MACHINE(obj)->rs485_store);
}

static void t113_set_rs485_store(Object *obj, const char *value, Error **errp)
{
    g_free(T113_MACHINE(obj)->rs485_store);
    T113_MACHINE(obj)->rs485_store = g_strdup(value);
}

static void t113_instance_init(Object *obj)
{
    T113_MACHINE(obj)->rotate = 270;    /* the panel is mounted on its side */
}

static void t113_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-a7"), NULL };

    mc->desc = "Creality Hi mainboard (Allwinner T113-i)";
    mc->init = t113_init;
    mc->min_cpus = mc->max_cpus = mc->default_cpus = T113_NCPU;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a7");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "t113.ram";
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add(oc, "rotate", "uint32", t113_get_rotate, t113_set_rotate, NULL, NULL);
    object_class_property_add_bool(oc, "debug-uart", t113_get_debug_uart, t113_set_debug_uart);
    object_class_property_set_description(oc, "debug-uart", "For development: switch the printer's unused second UART on "
                                          "(the second -serial), for a shell of one's own on it");
    object_class_property_add_str(oc, "rs485-store", t113_get_rs485_store, t113_set_rs485_store);
    object_class_property_set_description(oc, "rs485-store", "A file for what the motor drives on the RS-485 line are "
                                          "told to keep: read at the start, written when the printer says \"save\" "
                                          "(without it they forget when the emulator ends)");
    object_class_property_set_description(oc, "rotate", "The window shows the picture turned clockwise by this many "
                                          "degrees: 0, 90, 180 or 270 (270: upright, as the screen sits in the printer)");
}

static const TypeInfo t113_machine_types[] = {
    {
        .name = TYPE_T113_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(T113State),
        .instance_init = t113_instance_init,
        .class_init = t113_machine_class_init,
        .interfaces = arm_machine_interfaces,
    },
    {
        .name = TYPE_T113_GT9XX,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(T113TouchState),
        .class_init = gt9xx_class_init,
    },
};

DEFINE_TYPES(t113_machine_types)
