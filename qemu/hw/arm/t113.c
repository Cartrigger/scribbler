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
#include "hw/intc/arm_gic.h"
#include "hw/misc/unimp.h"
#include "hw/sd/allwinner-sdhost.h"
#include "hw/sd/sd.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "hw/timer/allwinner-a10-pit.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "qemu/timer.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/gtimer.h"

#define T113_NCPU       2
#define T113_RAM_BASE   0x40000000u
#define T113_NSPI       224

/* where things are (the chip's manual; the same in the board's device tree) */
#define T113_PIO        0x02000000u
#define T113_CCU        0x02001000u
#define T113_IOMMU      0x02010000u
#define T113_TIMER      0x02050000u
#define T113_UART0      0x02500000u     /* six of them, 0x400 apart */
#define T113_MMC2       0x04022000u     /* the eMMC's controller */
#define T113_DE         0x05000000u     /* display engine: 4 MiB of registers */
#define T113_TCON       0x05460000u     /* its timing controllers */
#define T113_GIC_DIST   0x03021000u
#define T113_GIC_CPU    0x03022000u
#define T113_GIC_HYP    0x03024000u
#define T113_GIC_VCPU   0x03026000u

/* shared interrupts, as the device tree counts them (without the GIC's first 32) */
#define T113_IRQ_UART0  2
#define T113_IRQ_MMC2   42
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

#define TYPE_T113_MACHINE MACHINE_TYPE_NAME("creality-hi")
OBJECT_DECLARE_SIMPLE_TYPE(T113State, T113_MACHINE)

struct T113State {
    MachineState parent_obj;

    ARMCPU *cpu[T113_NCPU];
    DeviceState *gic;
    MemoryRegion ccu, sram, rom;
    uint32_t ccu_regs[0x1000 / 4];
    uint32_t optee_entry, uboot_entry;

    MemoryRegion iommu;
    uint32_t iommu_regs[0x400 / 4];

    /* the screen */
    MemoryRegion de, tcon;
    uint32_t *de_regs;                  /* T113_DE_SIZE / 4 */
    uint32_t tcon_regs[0x12000 / 4];
    QemuConsole *con;
    QEMUTimer *frame;
    qemu_irq lcd_irq;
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
#define T113_DE_SIZE    0x400000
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

static uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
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

    if ((!vi_on && !ui_on) || w > 2048 || h > 2048) {
        return true;    /* nothing shown yet: the picture stays as it was */
    }
    if (surface_width(surface) != w || surface_height(surface) != h) {
        qemu_console_resize(s->con, w, h);
        surface = qemu_console_surface(s->con);
    }
    line = g_malloc(w * 4);
    ly = g_malloc0(w);
    lu = g_malloc0(w);
    lv = g_malloc0(w);
    for (y = 0; y < h; y++) {
        uint32_t *to = (uint32_t *)((uint8_t *)surface_data(surface) + y * surface_stride(surface));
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
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps t113_screen_ops = {
    .gfx_update = t113_screen_update,
};

/*
 * The clock controller: what is written is read back.  A phase-locked loop that is switched
 * on (bit 31) says at once that it has locked (bit 28), which the loaders wait for.
 */
static uint64_t t113_ccu_read(void *opaque, hwaddr addr, unsigned size)
{
    T113State *s = opaque;
    uint32_t v = s->ccu_regs[addr / 4];

    if (addr < 0x100 && (v & BIT(31))) {
        v |= BIT(28);
    }
    return v;
}

static void t113_ccu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    T113State *s = opaque;

    s->ccu_regs[addr / 4] = value;
}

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

static void t113_reset(void *opaque)
{
    T113State *s = opaque;
    int i;

    for (i = 0; i < T113_NCPU; i++) {
        cpu_reset(CPU(s->cpu[i]));
    }
    memset(s->ccu_regs, 0, sizeof(s->ccu_regs));
    memset(s->de_regs, 0, T113_DE_SIZE);
    memset(s->iommu_regs, 0, sizeof(s->iommu_regs));
    memset(s->tcon_regs, 0, sizeof(s->tcon_regs));
    /* what boot0 leaves switched on: the console's UART (OP-TEE finds its console by this) */
    s->ccu_regs[0x90c / 4] = BIT(16) | BIT(0);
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

    for (i = 0; i < 6; i++) {
        serial_mm_init(sysmem, T113_UART0 + i * 0x400, 2, qdev_get_gpio_in(s->gic, T113_IRQ_UART0 + i),
                       115200, serial_hd(i), DEVICE_LITTLE_ENDIAN);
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

    memory_region_init_io(&s->iommu, OBJECT(machine), &t113_iommu_ops, s, "t113.iommu", sizeof(s->iommu_regs));
    memory_region_add_subregion(sysmem, T113_IOMMU, &s->iommu);
    s->de_regs = g_new0(uint32_t, T113_DE_SIZE / 4);
    memory_region_init_io(&s->de, OBJECT(machine), &t113_de_ops, s, "t113.de", T113_DE_SIZE);
    memory_region_add_subregion(sysmem, T113_DE, &s->de);
    memory_region_init_io(&s->tcon, OBJECT(machine), &t113_tcon_ops, s, "t113.tcon", sizeof(s->tcon_regs));
    memory_region_add_subregion(sysmem, T113_TCON, &s->tcon);
    s->lcd_irq = qdev_get_gpio_in(s->gic, T113_IRQ_LCD);
    s->con = qemu_graphic_console_create(NULL, 0, &t113_screen_ops, s);
    qemu_console_resize(s->con, 240, 320);
    s->frame = timer_new_ns(QEMU_CLOCK_VIRTUAL, t113_frame, s);
    timer_mod(s->frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / 60);

    /* everything not made yet: reads as 0, and "-d unimp" tells who asked for what */
    create_unimplemented_device("t113.io", 0x01000000, 0x0f000000);

    if (machine->firmware) {
        t113_load_package(s, machine->firmware);
    }
    qemu_register_reset(t113_reset, s);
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
}

static const TypeInfo t113_machine_types[] = {
    {
        .name = TYPE_T113_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(T113State),
        .class_init = t113_machine_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(t113_machine_types)
