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
    int n;

    x2000_soc_reset(s);
    for (n = 0; n < X2000_NCPU; n++) {
        CPUState *cs = CPU(s->cpu[n]);

        cpu_reset(cs);
        cs->halted = n > 0;                     /* the second core waits for the core control unit */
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

static void x2000_init(MachineState *ms)
{
    X2000State *s = X2000_MACHINE(ms);
    X2000MachineClass *xc = X2000_MACHINE_GET_CLASS(ms);
    MemoryRegion *sysmem = get_system_memory();
    DriveInfo *dinfo = drive_get(IF_SD, 0, 0);
    int n, hd = 1;

    if (ms->ram_size > 256 * MiB) {
        error_report("the X2000E has 256 MiB of memory");
        exit(1);
    }
    s->cpuclk = clock_new(OBJECT(ms), "cpu-refclk");
    clock_set_hz(s->cpuclk, 1200000000);
    for (n = 0; n < X2000_NCPU; n++) {
        s->cpu[n] = mips_cpu_create_with_clock(ms->cpu_type, s->cpuclk, false);
        cpu_mips_irq_init_cpu(s->cpu[n]);
        cpu_mips_clock_init(s->cpu[n]);
    }

    memory_region_add_subregion(sysmem, 0, ms->ram);
    memory_region_init_ram(&s->bootram, NULL, "x2000.bootram", 64 * KiB, &error_fatal);
    memory_region_add_subregion(sysmem, X2000_BOOTRAM, &s->bootram);
    memory_region_init_rom(&s->bootrom, NULL, "x2000.bootrom", 64 * KiB, &error_fatal);
    memory_region_add_subregion(sysmem, X2000_BOOTROM, &s->bootrom);

    x2000_soc_init(s, sysmem);

    /*
     * The board's console is the first serial port of the emulator, the other UARTs follow.
     * Their clock is 150 MHz: the divisor the kernel sets for 230400 baud must come out as
     * that, or QEMU paces the port as if it were hundreds of times slower.
     */
    for (n = 0; n < X2000_NUART; n++) {
        Chardev *chr = serial_hd(n == xc->console_uart ? 0 : hd++);
        SerialMM *uart = serial_mm_init(sysmem, X2000_UART + n * 0x1000, 2, s->irq[X2000_IRQ_UART0 - n], 150000000 / 16,
                                        chr, DEVICE_LITTLE_ENDIAN);

        /* every UART but the console and the shell is a chip's line (or nothing): nothing sent is lost */
        serial_mm_set_lossless(uart, n != xc->console_uart && chr && strcmp(chr->label, "shell") != 0);
    }

    /* MSC0: the eMMC.  MSC1: Wi-Fi.  MSC2 has nothing connected. */
    for (n = 0; n < 3; n++) {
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

    /* six I2C controllers (Synopsys DesignWare) */
    for (n = 0; n < 6; n++) {
        DeviceState *dev = qdev_new(TYPE_DESIGNWARE_I2C);

        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_I2C + n * 0x1000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[X2000_IRQ_I2C0 - n]);
        s->i2c[n] = I2C_BUS(qdev_get_child_bus(dev, "i2c-bus"));
    }
    if (xc->ns2009) {
        x2000_ns2009_init(s, s->i2c[4]);
        x2000_bl24c16_init(s, s->i2c[2]);       /* the printer's configuration memory, through the cable */
    }
    if (xc->gt9xx) {
        x2000_gt9xx_init(s, s->i2c[4]);
        x2000_bl24c16_init(s, s->i2c[2]);       /* the K1 has the configuration memory on its own board */
    }

    /*
     * Ethernet: the SoC's MAC is a Synopsys GMAC, and Creality's firmware loads the driver for it
     * on every board; where no PHY answers (a board without the socket) the driver gives up.
     * With the socket the network goes to it, and the Wi-Fi chip is left without one.
     */
    if (s->ethernet) {
        DeviceState *dev = qdev_new(TYPE_NPCM_GMAC);

        qemu_configure_nic_device(dev, true, NULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_GMAC0);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[X2000_IRQ_GMAC0]);
    }

    /*
     * USB: the SoC's one controller, a Synopsys DWC2 in OTG form (0x13500000, interrupt 1);
     * QEMU's model is a host-only core, and the kernel takes it as a host (its "otg" in the
     * device tree gives way to what the core says it can).  Only where asked for (QEMU's own usb=on,
     * or the CFS-C kit: cfs=FILE) - the older firmware lines were never run with a controller
     * there.  The kit's USB-to-CAN adapter is plugged into its one port (x2000_cfsc.c).
     */
    /* (or the K1 CFS kit's CH340 cable, cfs-usb=ch341, with the boxes on the RS-485 line behind it: x2000_ch341.c) */
    bool ch341 = s->cfs_usb && !strcmp(s->cfs_usb, "ch341");

    if (machine_usb(ms) || s->cfs || ch341) {
        DeviceState *dev = qdev_new(TYPE_DWC2_USB);

        object_property_add_const_link(OBJECT(dev), "dma-mr", OBJECT(sysmem));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, X2000_OTG);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, s->irq[X2000_IRQ_OTG]);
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

    /* MSC1: the Wi-Fi chip */
    x2000_wifi_init(s, qdev_get_child_bus(DEVICE(s->msc[1]), "sd-bus"));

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

static bool x2000_get_ethernet(Object *obj, Error **errp)
{
    return X2000_MACHINE(obj)->ethernet;
}

static void x2000_set_ethernet(Object *obj, bool value, Error **errp)
{
    X2000_MACHINE(obj)->ethernet = value;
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
X2000_STR_PROP("rs485-unit", rs485_unit)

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
    object_class_property_add_str(oc, "rs485-unit", x2000_get_rs485_unit, x2000_set_rs485_unit);
    object_class_property_set_description(oc, "rs485-unit", "With cfs-usb=ch341: character devices (ID:ID...) that are the line to units in emulators of their own");

    object_class_property_add_bool(oc, "ethernet", x2000_get_ethernet, x2000_set_ethernet);
    object_class_property_set_description(oc, "ethernet",
        "The board has an Ethernet socket (K1 Max): the network is on it instead of on the Wi-Fi chip");

    object_class_property_add(oc, "rotate", "uint32", x2000_get_rotate, x2000_set_rotate, NULL, NULL);
    object_class_property_set_description(oc, "rotate",
        "Show the picture turned clockwise by 0, 90, 180 or 270 degrees (for a panel mounted on its side)");

    mc->init = x2000_init;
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
}

static void k1_class_init(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = "Creality K1 mainboard (Ingenic X2000E)";
    X2000_MACHINE_CLASS(oc)->console_uart = 2;
    X2000_MACHINE_CLASS(oc)->gt9xx = true;
    X2000_MACHINE_CLASS(oc)->rotate = 270;      /* a 480 x 800 panel on its side */
    X2000_MACHINE_CLASS(oc)->wifi_wake_gpio = 3 * 32 + 5;      /* PD5 (101 in the K1's device tree) */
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
