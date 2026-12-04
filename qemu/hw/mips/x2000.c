/*
 * Creality boards with the Ingenic X2000E: Nebula Pad and K1 mainboards.
 *
 * The machine starts the way the chip does: its boot ROM (played here, the ROM itself is not
 * needed) reads the first-stage loader from the eMMC into the chip's boot memory and jumps to
 * it.  "-bios FILE" takes the loader from a file instead, like a start over USB.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/datadir.h"
#include "hw/core/cpu.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/clock.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/loader.h"
#include "hw/char/serial-mm.h"
#include "hw/sd/sd.h"
#include "hw/i2c/designware_i2c.h"
#include "hw/net/npcm_gmac.h"
#include "hw/usb/hcd-dwc2.h"
#include "hw/usb/usb.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "x2000.h"
#include "../misc/scribbler_bcm43430.h"

const X2000Layout x2000_layout = {
    .gpio = X2000_GPIO, .gpio_port = 0x100,
    .tcu = X2000_TCU, .efuse = 0x13540000,
    .nuart = 10, .ni2c = 6, .nmsc = 3, .irq_i2c0 = X2000_IRQ_I2C0,
    .uart_hz = 150000000,
    .ram_max = 256 * MiB,
};

#define SPL_EMMC_OFFSET 0x4400      /* where the boot ROM looks for the loader on the eMMC */
#define SPL_MAX         0x6000      /* 24 KiB: what the boot memory holds besides the ROM's own data */
#define SPL_LOAD        (X2000_BOOTRAM + 0x1000)
#define SPL_ENTRY       0xb2401800u /* behind the loader's 2 KiB header */
#define SPL_STACK       0xb2401000u

/* Plays the boot ROM.  False: nothing to start, the chip waits in USB boot mode. */
static bool x2000_load_spl(X2000State *s)
{
    MachineState *ms = MACHINE(s);
    g_autofree uint8_t *spl = g_malloc0(SPL_MAX);
    const uint32_t empty = 0;

    if (s->cpm[0xcc >> 2] == 0x42575302) {      /* software asked for USB boot mode */
        return false;
    }
    if (ms->firmware) {
        g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, ms->firmware);
        gsize len;
        g_autofree char *data = NULL;

        if (!path || !g_file_get_contents(path, &data, &len, NULL)) {
            error_report("cannot read the loader '%s'", ms->firmware);
            exit(1);
        }
        memcpy(spl, data, MIN(len, SPL_MAX));
    } else if (!s->emmc || blk_pread(s->emmc, SPL_EMMC_OFFSET, SPL_MAX, spl, 0) < 0) {
        return false;
    }
    if (!memcmp(spl + 0x800, &empty, 4) || !memcmp(spl + 0x800, "\xff\xff\xff\xff", 4)) {
        return false;
    }
    address_space_write(&address_space_memory, SPL_LOAD, MEMTXATTRS_UNSPECIFIED, spl, SPL_MAX);
    return true;
}

static void x2000_reset(void *opaque)
{
    X2000State *s = opaque;
    X2000MachineClass *xc = X2000_MACHINE_GET_CLASS(s);
    int n;

    x2000_soc_reset(s);
    for (n = 0; n < X2000_NCPU; n++) {
        CPUState *cs = CPU(s->cpu[n]);

        cpu_reset(cs);
        cs->halted = n > 0;                     /* the second core waits for the core control unit */
    }
    if (xc->boot) {
        s->usb_boot = !xc->boot(s);
        if (s->usb_boot) {
            CPU(s->cpu[0])->halted = 1;
            s->in_reset[0] = true;
        }
        return;
    }
    s->usb_boot = !x2000_load_spl(s);
    if (s->usb_boot) {
        warn_report("no boot loader to start: the board is in USB boot mode (not emulated yet)");
        CPU(s->cpu[0])->halted = 1;
        s->in_reset[0] = true;
    } else {
        cpu_set_pc(CPU(s->cpu[0]), (int32_t)SPL_ENTRY);
        s->cpu[0]->env.active_tc.gpr[29] = (int32_t)SPL_STACK;
    }
}

/*
 * The UARTs' IER, as the chip's bus would order the cores' writes.
 *
 * Ingenic's serial driver in the stock 4.4 kernels sends from its interrupt handler
 * (serial_ingenic_irq) without the port's lock, and keeps a copy of IER in memory.  Its
 * stop_tx, from the handler on one core, clears the transmit interrupt in the copy and then
 * writes the copy to IER; the serial core's start_tx, under the port's lock on the other
 * core, reads the copy and, if the bit is off, sets it there and in IER.  On the chip the
 * handler's two stores follow each other at once and its IER write is on the bus before the
 * other core can even see the new copy.  Here the IER write is a call into QEMU (behind its
 * big lock) that can come microseconds later, and the other core's whole start_tx fits in
 * between: its "on" reached IER first, the handler's older "off" last.  The copy then said
 * on, IER said off, start_tx never wrote IER again, and the UART sent only 32 bytes for each
 * interrupt it received - for good (seen on the K1's shell UART within minutes of steady
 * output, at host load 6-20; the driver's IRQ handler takes no lock in the K1 and KE
 * kernels, the Allwinner and mainline ones do).
 *
 * So the write that clears THRI and was made before another core's write that set it - the
 * other core's write came after this core's last access to the UART, which the handler
 * makes just before (LSR, THR) - is taken in the order it was made: before the other's, so
 * THRI stays on.  Nothing else of the write changes.  A driver with a lock never gives such
 * a pair.  For this one, an IER with THRI on while its copy says off costs one interrupt
 * that finds nothing to send (QEMU's THR interrupt is not raised again until THRE rises).
 * It is tied to this driver's pattern; SCRIBBLER_X2000_UART_AS_WRITTEN=1 in the emulator's
 * environment takes every write as it comes.  The repairs are counted on stderr (the
 * board's .err file), at most once in 10 s.
 */
typedef struct X2000Uart {
    MemoryRegion io;
    MemoryRegion *regs;                     /* the 16550's (serial-mm) */
    SerialState *serial;
    hwaddr base;
    uint64_t seq;                           /* accesses by the cores, counted */
    uint64_t last[X2000_NCPU];              /* each core's last access */
    uint64_t thri_seq;                      /* the last write that set THRI, */
    int thri_by;                            /* and by which core */
    uint64_t repairs;
    int64_t said;
    bool on;
} X2000Uart;

static void x2000_uart_access(X2000Uart *u, hwaddr addr, uint64_t *val, unsigned size, bool write)
{
    MemOp op = size_memop(size) | MO_LE;
    int c = current_cpu ? current_cpu->cpu_index : -1;

    if (u->on && c >= 0 && c < X2000_NCPU) {
        u->seq++;
        if (write && addr == 4 && !(u->serial->lcr & 0x80)) {
            uint8_t ier = u->serial->ier, v = *val;

            if (!(v & 2) && (ier & 2) && (v & 0xd) == (ier & 0xd) &&
                u->thri_by >= 0 && u->thri_by != c && u->thri_seq > u->last[c]) {
                int64_t now = get_clock_realtime();

                u->repairs++;
                if (now - u->said >= 10 * NANOSECONDS_PER_SECOND) {    /* told at most every 10 s */
                    fprintf(stderr, "x2000 uart %#" HWADDR_PRIx ": %" PRIu64 " IER writes clearing THRI taken before another"
                            " core's that set it (last: core %d's %#x before core %d's %#x)\n",
                            u->base, u->repairs, c, v, u->thri_by, ier);
                    u->said = now;
                }
                *val = v | 2;
            }
            if (*val & 2) {
                u->thri_by = c;
                u->thri_seq = u->seq;
            }
        }
        u->last[c] = u->seq;
    }
    if (write) {
        memory_region_dispatch_write(u->regs, addr, *val, op, MEMTXATTRS_UNSPECIFIED);
    } else {
        memory_region_dispatch_read(u->regs, addr, val, op, MEMTXATTRS_UNSPECIFIED);
    }
}

static uint64_t x2000_uart_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = 0;

    x2000_uart_access(opaque, addr, &val, size, false);
    return val;
}

static void x2000_uart_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    x2000_uart_access(opaque, addr, &val, size, true);
}

static const MemoryRegionOps x2000_uart_ops = {
    .read = x2000_uart_read,
    .write = x2000_uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.max_access_size = 4,
    .impl.max_access_size = 4,
};

/* puts the UART's registers behind the front that orders IER (same place, same size) */
static void x2000_uart_ordered(MemoryRegion *sysmem, SerialMM *uart, hwaddr base)
{
    X2000Uart *u = g_new0(X2000Uart, 1);

    u->regs = sysbus_mmio_get_region(SYS_BUS_DEVICE(uart), 0);
    u->serial = &uart->serial;
    u->base = base;
    u->thri_by = -1;
    u->on = !scribbler_getenv("X2000_UART_AS_WRITTEN");
    u->said = INT64_MIN / 2;
    memory_region_del_subregion(sysmem, u->regs);
    memory_region_init_io(&u->io, OBJECT(uart), &x2000_uart_ops, u, "x2000.uart", memory_region_size(u->regs));
    u->io.disable_reentrancy_guard = true;  /* a front: the 16550's own region keeps the guard */
    memory_region_add_subregion(sysmem, base, &u->io);
}

void x2000_init(MachineState *ms)
{
    X2000State *s = X2000_MACHINE(ms);
    X2000MachineClass *xc = X2000_MACHINE_GET_CLASS(ms);
    MemoryRegion *sysmem = get_system_memory();
    DriveInfo *dinfo = drive_get(IF_SD, 0, 0);
    uint64_t low = MIN(ms->ram_size, 256 * MiB);
    int n, hd = 1;

    s->soc = xc->soc;
    if (ms->ram_size > s->soc->ram_max) {
        error_report("the chip takes at most %" PRIu64 " MiB of memory", s->soc->ram_max / MiB);
        exit(1);
    }
    s->cpuclk = clock_new(OBJECT(ms), "cpu-refclk");
    clock_set_hz(s->cpuclk, 1200000000);
    for (n = 0; n < X2000_NCPU; n++) {
        s->cpu[n] = mips_cpu_create_with_clock(ms->cpu_type, s->cpuclk, false);
        cpu_mips_irq_init_cpu(s->cpu[n]);
        cpu_mips_clock_init(s->cpu[n]);
    }

    /* the first 256 MiB at 0; on the X2600 the rest at 0x30000000 (its Linux: mem=256M@0x30000000) */
    if (ms->ram_size > low) {
        memory_region_init_alias(&s->ram_low, OBJECT(ms), "x2000.ram-low", ms->ram, 0, low);
        memory_region_add_subregion(sysmem, 0, &s->ram_low);
        memory_region_init_alias(&s->ram_high, OBJECT(ms), "x2000.ram-high", ms->ram, low, ms->ram_size - low);
        memory_region_add_subregion(sysmem, s->soc->ram_high, &s->ram_high);
    } else {
        memory_region_add_subregion(sysmem, 0, ms->ram);
    }
    memory_region_init_ram(&s->bootram, NULL, "x2000.bootram", 64 * KiB, &error_fatal);
    memory_region_add_subregion(sysmem, X2000_BOOTRAM, &s->bootram);
    memory_region_init_rom(&s->bootrom, NULL, "x2000.bootrom", 64 * KiB, &error_fatal);
    memory_region_add_subregion(sysmem, X2000_BOOTROM, &s->bootrom);

    x2000_soc_init(s, sysmem);

    /*
     * The board's console is the first serial port of the emulator, the other UARTs follow.
     * The X2000E's clock is 150 MHz: the divisor the kernel sets for 230400 baud must come out
     * as that, or QEMU paces the port as if it were hundreds of times slower (the X2600's
     * driver works from the 24 MHz crystal: x2600.c).
     */
    for (n = 0; n < s->soc->nuart; n++) {
        Chardev *chr = serial_hd(n == xc->console_uart ? 0 : hd++);
        SerialMM *uart = serial_mm_init(sysmem, X2000_UART + n * 0x1000, 2, s->irq[X2000_IRQ_UART0 - n],
                                        s->soc->uart_hz / 16, chr, DEVICE_LITTLE_ENDIAN);

        /* every UART but the console and the shell is a chip's line (or nothing): nothing sent is lost */
        serial_mm_set_lossless(uart, n != xc->console_uart && chr && strcmp(chr->label, "shell") != 0);
        if (fifo8_num_free(&uart->serial.xmit_fifo) < 64) {
            /*
             * The X2000E's transmit FIFO is 64 bytes, and Ingenic's driver writes 32 at a time
             * whenever it is half empty; QEMU's 16 lost the rest of each 32 while a terminal's
             * reader was a little slow (seen: 208 of 3000 lines of `seq` read at 3 KB/s).
             */
            fifo8_destroy(&uart->serial.xmit_fifo);
            fifo8_create(&uart->serial.xmit_fifo, 64);
        }
        x2000_uart_ordered(sysmem, uart, X2000_UART + n * 0x1000);
    }

    /* MSC0: the eMMC.  MSC1: Wi-Fi (Creality's boards).  MSC2 has nothing connected. */
    for (n = 0; n < s->soc->nmsc; n++) {
        static const hwaddr base[3] = { X2000_MSC0, X2000_MSC1, X2000_MSC2 };
        static const int irq[3] = { X2000_IRQ_MSC0, X2000_IRQ_MSC1, X2000_IRQ_MSC2 };
        DeviceState *dev = qdev_new(TYPE_X2000_MSC);

        qdev_prop_set_uint8(dev, "sd-spec-version", 3);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base[n]);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[irq[n]]);
        s->msc[n] = SYSBUS_SDHCI(dev);
    }
    if (dinfo) {
        DeviceState *card = qdev_new(TYPE_EMMC);

        s->emmc = blk_by_legacy_dinfo(dinfo);
        qdev_prop_set_drive_err(card, "drive", s->emmc, &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(DEVICE(s->msc[0]), "sd-bus"), &error_fatal);
    }

    /* six I2C controllers (Synopsys DesignWare); the X2600 has four */
    for (n = 0; n < s->soc->ni2c; n++) {
        DeviceState *dev = qdev_new(TYPE_DESIGNWARE_I2C);

        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_I2C + n * 0x1000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[s->soc->irq_i2c0 - n]);
        s->i2c[n] = I2C_BUS(qdev_get_child_bus(dev, "i2c-bus"));
    }
    if (xc->ns2009) {
        x2000_ns2009_init(s, s->i2c[4]);
        x2000_bl24c16_init(s, s->i2c[2]);       /* the printer's configuration memory, through the cable */
    }
    if (xc->gt9xx) {
        x2000_gt9xx_init(s, s->i2c[4], 0 * 32 + 3, 480, 800);  /* PA03, a 480 x 800 panel */
        x2000_bl24c16_init(s, s->i2c[2]);       /* the K1 has the configuration memory on its own board */
    }

    /*
     * Ethernet: the SoC's MAC is a Synopsys GMAC, and Creality's firmware loads the driver for it
     * on every board; where no PHY answers (a board without the socket) the driver gives up.
     * With the socket the network goes to it, and the Wi-Fi chip is left without one - unless
     * there is a second network for the chip (-nic ...,model=npcm-gmac and -nic ...,model=x2000-wifi,
     * or two -nic without a model: the first is the socket's), as on a K1 Max with both.
     */
    if (s->ethernet) {
        DeviceState *dev = qdev_new(TYPE_NPCM_GMAC);

        qemu_configure_nic_device(dev, true, NULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_GMAC0);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[X2000_IRQ_GMAC0]);
        x2000_eth_init(s, NPCM_GMAC(dev));      /* its PHY, a Realtek RTL8201F */
    }

    /*
     * USB: the SoC's one controller, a Synopsys DWC2 in OTG form (0x13500000, interrupt 1);
     * QEMU's model is a host-only core, and the kernel takes it as a host (its "otg" in the
     * device tree gives way to what the core says it can).  Only where asked for (QEMU's own usb=on,
     * or the CFS-C kit: cfs=FILE) - the older firmware lines were never run with a controller
     * there.  The kit's USB-to-CAN adapter is plugged into its one port (x2000_cfsc.c).
     * The X2600 has a second DWC2, host only (0x13540000, interrupt 2; the Creator 5's Wi-Fi
     * dongle is on it, not modelled); its boards' kernels always had both, so both are there.
     */
    /* (or the K1 CFS kit's CH340 cable, cfs-usb=ch341, with the boxes on the RS-485 line behind it: x2000_ch341.c) */
    bool ch341 = s->cfs_usb && !strcmp(s->cfs_usb, "ch341");

    if (machine_usb(ms) || s->cfs || ch341 || s->soc->usb_host) {
        DeviceState *dev = qdev_new(TYPE_DWC2_USB);

        object_property_add_const_link(OBJECT(dev), "dma-mr", OBJECT(sysmem));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_OTG);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[X2000_IRQ_OTG]);
        /*
         * The board's hub in front of the port, always there (Creality's udev rules name the
         * devices 1-1.N): a high-speed one by default (scribbler-usb2-hub), as the board has;
         * usb-hub=usb1: QEMU's full-speed usb-hub instead, for a slow set-up; none: nothing
         * (QEMU then puts its usb-hub in front by itself once a second device comes).  Given
         * port 1, so that QEMU does not chain a hub of its own in front of it.
         */
        if (!s->usb_hub || strcmp(s->usb_hub, "none")) {
            bool usb1 = s->usb_hub && !strcmp(s->usb_hub, "usb1");
            USBDevice *hub = USB_DEVICE(qdev_new(usb1 ? "usb-hub" : "scribbler-usb2-hub"));

            if (s->usb_hub && !usb1 && strcmp(s->usb_hub, "usb2")) {
                error_report("usb-hub=%s: usb2, usb1 or none", s->usb_hub);
                exit(1);
            }
            qdev_prop_set_string(DEVICE(hub), "port", "1");
            qdev_prop_set_uint32(DEVICE(hub), "ports", s->usb_hub_ports ? s->usb_hub_ports : 7);
            object_property_add_child(OBJECT(ms), "board-hub", OBJECT(hub));
            usb_realize_and_unref(hub, &DWC2_USB(dev)->bus, &error_fatal);
        }
        if (ch341) {
            x2000_ch341_plug(OBJECT(ms), &DWC2_USB(dev)->bus, s->cfs, s->cfs_link, s->cfs_store, s->rs485_unit);
        } else if (s->cfs) {
            USBDevice *ad = USB_DEVICE(qdev_new("x2000-cfsc-adapter"));

            qdev_prop_set_string(DEVICE(ad), "cfs", s->cfs);
            qdev_prop_set_string(DEVICE(ad), "cfs-link", s->cfs_link ? s->cfs_link : "");
            qdev_prop_set_string(DEVICE(ad), "cfs-store", s->cfs_store ? s->cfs_store : "");
            object_property_add_child(OBJECT(ms), "cfsc", OBJECT(ad));
            usb_realize_and_unref(ad, &DWC2_USB(dev)->bus, &error_fatal);
        }
    }
    if (s->soc->usb_host) {
        DeviceState *dev = qdev_new(TYPE_DWC2_USB);

        object_property_add_const_link(OBJECT(dev), "dma-mr", OBJECT(sysmem));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, s->soc->usb_host);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[s->soc->irq_usb_host]);
    }

    /* MSC1: the Wi-Fi chip (Creality's boards) */
    if (xc->sdio_wifi) {
        scribbler_bcm43430_init(qdev_get_child_bus(DEVICE(s->msc[1]), "sd-bus"),
                                &s->gpio_in[X2000_MACHINE_GET_CLASS(s)->wifi_wake_gpio], TYPE_X2000_WIFI, false);
    }

    qemu_register_reset(x2000_reset, s);
}

static void x2000_get_rotate(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &X2000_MACHINE(obj)->rotate, errp);
}

static void x2000_set_rotate(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    uint32_t deg;

    if (!visit_type_uint32(v, name, &deg, errp)) {
        return;
    }
    if (deg % 90 || deg > 270) {
        error_setg(errp, "rotate: 0, 90, 180 or 270");
        return;
    }
    X2000_MACHINE(obj)->rotate = deg;       /* the display takes it up at its next refresh */
}

static bool x2000_get_eth_phy_wedge(Object *obj, Error **errp)
{
    return X2000_MACHINE(obj)->eth_phy_wedge;
}

static void x2000_set_eth_phy_wedge(Object *obj, bool value, Error **errp)
{
    X2000_MACHINE(obj)->eth_phy_wedge = value;
}

static bool x2000_get_ethernet(Object *obj, Error **errp)
{
    return X2000_MACHINE(obj)->ethernet;
}

static void x2000_set_ethernet(Object *obj, bool value, Error **errp)
{
    X2000_MACHINE(obj)->ethernet = value;
}

/*
 * Which of the board's networks are in use, as JSON: {"ethernet": true|false, "wifi": true|false}.
 * Ethernet: link and the MAC's receiver on; Wi-Fi: joined and past the key agreement.  The launcher
 * puts the printer's port forwards on the network in use, where it has both (network=both).
 */
static char *x2000_get_net_links(Object *obj, Error **errp)
{
    return g_strdup_printf("{\"ethernet\": %s, \"wifi\": %s}", x2000_eth_up(X2000_MACHINE(obj)) ? "true" : "false",
                           scribbler_bcm43430_up() ? "true" : "false");
}

#define X2000_STR_PROP(name, field) \
    static char *x2000_get_##field(Object *obj, Error **errp) \
    { \
        return g_strdup(X2000_MACHINE(obj)->field ? X2000_MACHINE(obj)->field : ""); \
    } \
    static void x2000_set_##field(Object *obj, const char *value, Error **errp) \
    { \
        g_free(X2000_MACHINE(obj)->field); \
        X2000_MACHINE(obj)->field = *value ? g_strdup(value) : NULL; \
    }
X2000_STR_PROP("cfs", cfs)
X2000_STR_PROP("cfs-link", cfs_link)
X2000_STR_PROP("cfs-store", cfs_store)
X2000_STR_PROP("cfs-usb", cfs_usb)
X2000_STR_PROP("usb-hub", usb_hub)
X2000_STR_PROP("rs485-unit", rs485_unit)
X2000_STR_PROP("eth-trace", eth_trace)
X2000_STR_PROP("eth-trace-pins", eth_trace_pins)
X2000_STR_PROP("eth-phy-reset", eth_phy_reset)
X2000_STR_PROP("eth-phy-power", eth_phy_power)

static void x2000_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_str(oc, "cfs", x2000_get_cfs, x2000_set_cfs);
    object_class_property_set_description(oc, "cfs",
        "The CFS-C kit plugged in: its USB-to-CAN adapter, box and cutter module; FILE describes the box");
    object_class_property_add_str(oc, "cfs-link", x2000_get_cfs_link, x2000_set_cfs_link);
    object_class_property_set_description(oc, "cfs-link", "File shared with the controller chips' emulators (filament, extruder)");
    object_class_property_add_str(oc, "cfs-store", x2000_get_cfs_store, x2000_set_cfs_store);
    object_class_property_set_description(oc, "cfs-store", "File that keeps how the box was left");
    object_class_property_add_str(oc, "cfs-usb", x2000_get_cfs_usb, x2000_set_cfs_usb);
    object_class_property_set_description(oc, "cfs-usb",
        "ch341: the K1 CFS kit's CH340 USB cable with an RS-485 line of filament boxes (cfs=FILE describes them) instead of the CFS-C kit");
    object_class_property_add_str(oc, "usb-hub", x2000_get_usb_hub, x2000_set_usb_hub);
    object_class_property_set_description(oc, "usb-hub",
        "The hub in front of the USB port: usb2 (a high-speed hub, as on the board; the default), usb1 (QEMU's full-speed hub), none");
    object_class_property_add_uint32_ptr(oc, "usb-hub-ports", (uint32_t *)offsetof(X2000State, usb_hub_ports),
                                         OBJ_PROP_FLAG_READWRITE);
    object_class_property_set_description(oc, "usb-hub-ports", "The ports of that hub (default 7)");
    object_class_property_add_str(oc, "rs485-unit", x2000_get_rs485_unit, x2000_set_rs485_unit);
    object_class_property_set_description(oc, "rs485-unit", "With cfs-usb=ch341: character devices (ID:ID...) that are the line to units in emulators of their own");

    object_class_property_add_bool(oc, "ethernet", x2000_get_ethernet, x2000_set_ethernet);
    object_class_property_set_description(oc, "ethernet",
        "The board has an Ethernet socket (K1 Max): the network is on it instead of on the Wi-Fi chip "
        "(a second -nic, or one with model=x2000-wifi, is the Wi-Fi chip's)");
    object_class_property_add_str(oc, "eth-trace", x2000_get_eth_trace, x2000_set_eth_trace);
    object_class_property_set_description(oc, "eth-trace",
        "With ethernet=on: a file to record, with the virtual time, pin function and level changes, clock gates, "
        "MDIO and the PHY's resets and link (also $SCRIBBLER_ETH_TRACE; likewise SCRIBBLER_ETH_TRACE_PINS, SCRIBBLER_ETH_PHY_POWER)");
    object_class_property_add_str(oc, "eth-trace-pins", x2000_get_eth_trace_pins, x2000_set_eth_trace_pins);
    object_class_property_set_description(oc, "eth-trace-pins",
        "The pins whose changes the trace records: all (default), ports (PC) or pins (PB28), comma-separated");
    object_class_property_add_str(oc, "eth-phy-reset", x2000_get_eth_phy_reset, x2000_set_eth_phy_reset);
    object_class_property_set_description(oc, "eth-phy-reset", "The pin wired to the PHY's reset, active low (default PC05)");
    object_class_property_add_str(oc, "eth-phy-power", x2000_get_eth_phy_power, x2000_set_eth_phy_power);
    object_class_property_set_description(oc, "eth-phy-power",
        "A what-if for tests: the PHY's supply follows this output pin (high: on); no board is known to be wired so");
    object_class_property_add_bool(oc, "eth-phy-wedge", x2000_get_eth_phy_wedge, x2000_set_eth_phy_wedge);
    object_class_property_set_description(oc, "eth-phy-wedge",
        "A what-if for tests, with eth-phy-power: a supply that comes back while the PHY's reset line is high leaves "
        "its MDIO reading 0 until the reset line is pulsed (the K1 Max's Ethernet on the CFS-C firmware)");

    object_class_property_add_str(oc, "net-links", x2000_get_net_links, NULL);
    object_class_property_set_description(oc, "net-links",
        "Read only: which networks are in use, as JSON (ethernet: link and receiver on; wifi: joined)");

    object_class_property_add(oc, "rotate", "uint32", x2000_get_rotate, x2000_set_rotate, NULL, NULL);
    object_class_property_set_description(oc, "rotate",
        "Show the picture turned clockwise by 0, 90, 180 or 270 degrees (for a panel mounted on its side)");

    mc->init = x2000_init;
    X2000_MACHINE_CLASS(oc)->soc = &x2000_layout;
    mc->block_default_type = IF_SD;
    mc->default_ram_size = 256 * MiB;
    mc->default_ram_id = "x2000.ram";
    mc->default_cpus = mc->min_cpus = mc->max_cpus = X2000_NCPU;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("XBurst2");
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
}

static void nebula_class_init(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = "Creality Nebula Pad (Ingenic X2000E)";
    X2000_MACHINE_CLASS(oc)->console_uart = 4;
    X2000_MACHINE_CLASS(oc)->ns2009 = true;
    X2000_MACHINE_CLASS(oc)->wifi_wake_gpio = 4 * 32 + 2;      /* PE2 (130 in the device tree) */
    X2000_MACHINE_CLASS(oc)->buzzer_gpio = 2 * 32 + 3;         /* PC03: what /usr/bin/beep switches */
    X2000_MACHINE_CLASS(oc)->sdio_wifi = true;
}

static void k1_class_init(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = "Creality K1 mainboard (Ingenic X2000E)";
    X2000_MACHINE_CLASS(oc)->console_uart = 2;
    X2000_MACHINE_CLASS(oc)->gt9xx = true;
    X2000_MACHINE_CLASS(oc)->rotate = 270;      /* a 480 x 800 panel on its side */
    X2000_MACHINE_CLASS(oc)->wifi_wake_gpio = 3 * 32 + 5;      /* PD5 (101 in the K1's device tree) */
    X2000_MACHINE_CLASS(oc)->sdio_wifi = true;
}

static void x2000_instance_init(Object *obj)
{
    X2000_MACHINE(obj)->rotate = X2000_MACHINE_GET_CLASS(obj)->rotate;
}

static const TypeInfo x2000_types[] = {
    {
        .name = TYPE_X2000_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(X2000State),
        .instance_init = x2000_instance_init,
        .class_size = sizeof(X2000MachineClass),
        .class_init = x2000_machine_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("nebula"),
        .parent = TYPE_X2000_MACHINE,
        .class_init = nebula_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("k1"),
        .parent = TYPE_X2000_MACHINE,
        .class_init = k1_class_init,
    },
};

DEFINE_TYPES(x2000_types)
