/*
 * sovol-sv08: the Linux side of the Sovol SV08's main board H616_JC_6Z_V1.2 - BigTreeTech's CB1
 * design around the Allwinner H616 (four Cortex-A53).  Study: ~/nocry-work/src/sv08-board.md,
 * bring-up notes: sv08-bringup.md.
 *
 * What is modelled, at the H616's addresses (device tree: sun50i-h616-sovol-emmc):
 *   4 x Cortex-A53 with EL3 and EL2.  Two ways to start:
 *   - without -kernel, the board's own firmware from after the SPL (there is no boot ROM
 *     and no memory controller for the SPL to train): at every reset the machine does what
 *     boot ROM and SPL would have done (h616_boot) - the SPL's 40 KiB from 8 KiB of the eMMC
 *     to 0x20000 with the boot ROM's "started from eMMC" note (2) at 0x20028; out of the FIT
 *     at 0xC000 TF-A BL31 and U-Boot to their load addresses (0x40000000, 0x4a000000) with
 *     U-Boot's device tree directly behind U-Boot; the first processor started at TF-A's
 *     entry.  TF-A's PSCI starts the other processors through the reset register at
 *     0x09010000;
 *   - a direct kernel boot (-kernel/-initrd/-dtb), PSCI answered by QEMU
 *   RAM at 0x40000000 (1 GiB)
 *   GIC-400 0x03021000, the generic timer
 *   UART0..5 0x05000000 + n * 0x400 (16550; UART0 = the first -serial, the console)
 *   MMC0 0x04020000 (the SD slot, empty), MMC1 0x04021000 (SDIO: the RTL8189FS Wi-Fi chip,
 *   t113_rtl8189fs.c, -nic "sv08-wifi"), MMC2 0x04022000 (the eMMC: -drive if=sd) - all the
 *   "sun50i-a100" kind of the Allwinner SD host
 *   R_TWI 0x07081400 with the AXP1530 power chip at 0x36; TWI3 0x05002c00 with nothing on it
 *   (the AC200 of the Ethernet is not modelled: its driver gives up)
 *   SID 0x03006000 (the read-out the driver uses), THS 0x05070400 (the processor's
 *   temperature: Klipper's temperature_host reads thermal_zone0)
 *   four USB hosts: EHCI + OHCI pairs at 0x05101000, 0x05200000, 0x05310000, 0x05311000
 *   the Ethernet controller's management bus answers "no PHY" (the AC200 is absent), so
 *   eth0 exists and cannot be brought up
 *   everything else between 0x01000000 and 0x0a000000 - clocks (CCU, R_CCU), pins (PIO,
 *   R_PIO), RTC, watchdog, USB PHY, display, sound, Ethernet - as registers that read back
 *   what was written, with the PLL lock bits following the enable bits.  "-d unimp" lists
 *   every access to them.
 *
 * GPL-2.0-or-later, as QEMU.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/system.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/char/serial-mm.h"
#include "hw/i2c/allwinner-i2c.h"
#include "hw/i2c/i2c.h"
#include "hw/intc/arm_gic.h"
#include "hw/sd/allwinner-sdhost.h"
#include "hw/sd/sd.h"
#include "hw/usb/hcd-ehci.h"
#include "hw/usb/hcd-ohci.h"
#include "target/arm/cpu.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "target/arm/gtimer.h"
#include <libfdt.h>
#include "target/arm/arm-powerctl.h"

#define H616_NCPU       4
#define H616_NSPI       192
#define H616_RAM        0x40000000u
#define H616_IO         0x01000000u
#define H616_IO_SIZE    0x09000000u     /* up to 0x0a000000: the processor configuration block is at 0x09010000 */
#define H616_CCU        0x03001000u
#define H616_SID        0x03006000u
#define H616_GIC_DIST   0x03021000u
#define H616_GIC_CPU    0x03022000u
#define H616_GIC_HYP    0x03024000u
#define H616_GIC_VCPU   0x03026000u
#define H616_MMC0       0x04020000u
#define H616_MMC1       0x04021000u
#define H616_MMC2       0x04022000u
#define H616_UART0      0x05000000u
#define H616_TWI3       0x05002c00u
#define H616_EMAC0      0x05020000u
#define H616_EMAC1      0x05030000u
#define H616_THS        0x05070400u
#define H616_R_TWI      0x07081400u
#define H616_CPUCFG     0x09010000u
/* shared interrupts, as the device tree counts them */
#define H616_IRQ_UART0  0
#define H616_IRQ_TWI3   9
#define H616_IRQ_MMC0   35
#define H616_IRQ_MMC1   36
#define H616_IRQ_MMC2   37
#define H616_IRQ_R_TWI  105

#define H616_TIMER_HZ   23809523        /* see where the processors are made */

static const struct { hwaddr base; int ehci_irq, ohci_irq; } h616_usb[] = {
    { 0x05101000, 26, 27 }, { 0x05200000, 28, 29 }, { 0x05310000, 30, 31 }, { 0x05311000, 32, 33 },
};

void rtl8189fs_init(BusState *sdbus, qemu_irq sdio_irq, const char *nic_alias);     /* t113_rtl8189fs.c */

typedef struct H616State {
    MachineState parent;
    ARMCPU *cpu[H616_NCPU];
    DeviceState *gic;
    MemoryRegion io, low, above;
    uint32_t *soft;
    BlockBackend *emmc;
    bool firmware;                  /* started by the board's own firmware (no -kernel) */
    uint32_t sid[64];
    uint32_t sid_key;
    int32_t temperature;            /* of the processor, in thousandths of a degree */
    bool wifi;
} H616State;

#define TYPE_H616_MACHINE MACHINE_TYPE_NAME("sovol-sv08")
OBJECT_DECLARE_SIMPLE_TYPE(H616State, H616_MACHINE)

static struct arm_boot_info h616_binfo;

/*
 * The power chip, an X-Powers AXP1530 on R_TWI at 0x36: five regulators (dcdc1..3, aldo1,
 * dldo1) whose registers the kernel's driver reads and writes; dldo1 is the eMMC's supply.
 * Registers are kept as written.  Nothing is switched: the board is always powered.
 */
#define TYPE_H616_AXP1530 "h616-axp1530"
OBJECT_DECLARE_SIMPLE_TYPE(H616Axp, H616_AXP1530)

struct H616Axp {
    I2CSlave parent;
    uint8_t reg[256];
    uint8_t at;
    bool first;
};

static int h616_axp_event(I2CSlave *i2c, enum i2c_event event)
{
    H616Axp *a = H616_AXP1530(i2c);

    if (event == I2C_START_SEND) {
        a->first = true;
    }
    return 0;
}

static int h616_axp_send(I2CSlave *i2c, uint8_t data)
{
    H616Axp *a = H616_AXP1530(i2c);

    if (a->first) {
        a->at = data;
        a->first = false;
    } else {
        a->reg[a->at++] = data;
    }
    return 0;
}

static uint8_t h616_axp_recv(I2CSlave *i2c)
{
    H616Axp *a = H616_AXP1530(i2c);

    return a->reg[a->at++];
}

static void h616_axp_reset(DeviceState *dev)
{
    H616Axp *a = H616_AXP1530(dev);

    memset(a->reg, 0, sizeof(a->reg));
    a->reg[0x10] = 0x1f;        /* all five outputs on */
    a->reg[0x13] = 40;          /* dcdc1 0.90 V (0.5 V + 10 mV steps) */
    a->reg[0x14] = 40;          /* dcdc2 0.90 V: the processor */
    a->reg[0x15] = 78;          /* dcdc3 1.36 V: the memory */
    a->reg[0x16] = 13;          /* aldo1 1.8 V (0.5 V + 100 mV steps) */
    a->reg[0x17] = 28;          /* dldo1 3.3 V */
}

static void h616_axp_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    k->event = h616_axp_event;
    k->send = h616_axp_send;
    k->recv = h616_axp_recv;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), h616_axp_reset);
}

/*
 * Everything that has no model of its own.  Three blocks are answered here rather than left
 * as plain memory:
 *   the CCU: a PLL that is switched on (bit 31) reads as locked (bit 28);
 *   the SID: the driver asks for a word (PRCTL 0x40: offset in bits 16-24, key 0xAC in bits
 *   8-15, bit 1 = read), waits for bit 1 to clear and takes the word from RDKEY (0x60);
 *   the words are also readable in place from 0x200;
 *   the THS: the measurement of each of the four sensors (0xc0..0xcc) is the count the
 *   kernel turns into the machine's "temperature".
 */
static uint32_t h616_ths_count(H616State *s)
{
    /*
     * The CB1 kernel's sun8i_thermal: millidegrees = offset - count * 81, the offset found by
     * trial (a count made for 42.000 with mainline's 263655 read as 50.039, one for 80.000 as
     * 88.028).
     */
    return (271690 - s->temperature) * 10 / 810;
}

static uint64_t h616_soft_read(void *opaque, hwaddr addr, unsigned size)
{
    H616State *s = opaque;
    uint32_t v = s->soft[addr >> 2];
    hwaddr a = (addr & ~3) + H616_IO;

    if (a >= H616_CCU && a < H616_CCU + 0x100 && (v & (1u << 31))) {
        v |= 1u << 28;
    } else if (a == 0x03000024) {
        v = (v & 0xffff) | 0x18230000;  /* the chip's number, as TF-A and the kernel ask the system control block */
    } else if (a == H616_SID + 0x60) {
        v = s->sid_key;
    } else if (a >= H616_SID + 0x200 && a < H616_SID + 0x200 + sizeof(s->sid)) {
        v = s->sid[(a - H616_SID - 0x200) >> 2];
    } else if (a >= H616_THS + 0xc0 && a < H616_THS + 0xd0) {
        v = h616_ths_count(s);
    } else if (a == H616_EMAC0 + 0x4c || a == H616_EMAC1 + 0x4c) {
        v = 0xffff;                     /* no PHY answers on the Ethernet's management bus */
    }
    qemu_log_mask(LOG_UNIMP, "h616: read  %08" HWADDR_PRIx " = %08x\n", a, v);
    return v >> ((addr & 3) * 8);
}

static void h616_soft_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    H616State *s = opaque;
    hwaddr a = addr + H616_IO;

    qemu_log_mask(LOG_UNIMP, "h616: write %08" HWADDR_PRIx " = %08" PRIx64 "\n", a, value);
    if (size != 4) {
        return;
    }
    if (a == H616_SID + 0x40 && (value & 2)) {
        unsigned word = ((value >> 16) & 0x1ff) >> 2;

        s->sid_key = word < ARRAY_SIZE(s->sid) ? s->sid[word] : 0;
        value &= ~2u;                   /* read at once */
    }
    if (a == H616_CPUCFG) {
        /*
         * The processors' reset lines, one bit each (1: running).  TF-A's PSCI starts a
         * processor by raising its bit; it begins at the address in the block's start
         * address registers (0x40 + 8 * n, written by TF-A when it starts itself), in the
         * secure world's highest mode.  Lowering the bit stops it.
         */
        uint32_t old = s->soft[addr >> 2];
        int n;

        for (n = 1; n < H616_NCPU && s->cpu[n]; n++) {
            if (!(old & (1u << n)) && (value & (1u << n))) {
                uint64_t entry = s->soft[(addr + 0x40 + n * 8) >> 2] | (uint64_t)s->soft[(addr + 0x44 + n * 8) >> 2] << 32;

                arm_set_cpu_on(arm_cpu_mp_affinity(s->cpu[n]), entry, 0, 3, true);
            } else if ((old & (1u << n)) && !(value & (1u << n))) {
                arm_set_cpu_off(arm_cpu_mp_affinity(s->cpu[n]));
            }
        }
    }
    if (a == H616_EMAC0 + 0x48 || a == H616_EMAC1 + 0x48 || a == H616_EMAC0 + 0x04 || a == H616_EMAC1 + 0x04) {
        /*
         * The Ethernet controllers (vendor driver sunxi-gmac): a management-bus transfer
         * (0x48 bit 0 = busy) and a software reset (0x04 bit 0) are over at once.  The
         * driver waits for the first without a time limit, with the network lock held.
         */
        value &= ~1u;
    }
    s->soft[addr >> 2] = value;
}

static const MemoryRegionOps h616_soft_ops = {
    .read = h616_soft_read,
    .write = h616_soft_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * Above the memory, up to 4 GiB: reads as nothing, writes are lost.  U-Boot finds the
 * memory's size by writing and reading at each power of two from its start (the SPL in the
 * image does not leave the size where U-Boot looks: "sunxi SPL version mismatch").
 */
static uint64_t h616_above_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void h616_above_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
}

static const MemoryRegionOps h616_above_ops = {
    .read = h616_above_read,
    .write = h616_above_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

/*
 * What the boot ROM and the SPL do on the board, as far as the next stages can tell (see the
 * top of the file).  From the eMMC as it is now: a printer that wrote itself a new U-Boot
 * starts with that.
 */
#define H616_SPL_AT     0x2000
#define H616_SPL_SIZE   0xa000
#define H616_SPL_RAM    0x20000
#define H616_FIT_AT     0xc000
#define H616_FIT_MAX    (4 * MiB)

static bool h616_fit_image(const void *fit, const char *name, const void **data, int *len, uint64_t *load, uint64_t *entry)
{
    g_autofree char *path = g_strdup_printf("/images/%s", name);
    int node = fdt_path_offset(fit, path), n;
    const fdt32_t *v;

    if (node < 0 || !(*data = fdt_getprop(fit, node, "data", len))) {
        return false;
    }
    if (load && (v = fdt_getprop(fit, node, "load", &n)) && n >= 4) {
        *load = n >= 8 ? (uint64_t)fdt32_to_cpu(v[0]) << 32 | fdt32_to_cpu(v[1]) : fdt32_to_cpu(v[0]);
    }
    if (entry && (v = fdt_getprop(fit, node, "entry", &n)) && n >= 4) {
        *entry = n >= 8 ? (uint64_t)fdt32_to_cpu(v[0]) << 32 | fdt32_to_cpu(v[1]) : fdt32_to_cpu(v[0]);
    }
    return true;
}

static void h616_boot(H616State *s)
{
    g_autofree uint8_t *spl = g_malloc0(H616_SPL_SIZE), *fit = NULL;
    uint8_t head[40];
    const void *atf, *uboot, *dtb;
    int atf_len, uboot_len, dtb_len = 0;
    uint64_t atf_at = 0x40000000, atf_entry = 0x40000000, uboot_at = 0x4a000000;
    uint32_t size;

    if (!s->emmc || blk_pread(s->emmc, H616_SPL_AT, H616_SPL_SIZE, spl, 0) < 0 || memcmp(spl + 4, "eGON.BT0", 8) ||
        blk_pread(s->emmc, H616_FIT_AT, sizeof(head), head, 0) < 0 || fdt_check_header(head)) {
        error_report("sovol-sv08: the eMMC image (-drive if=sd) has no SPL at 8 KiB and boot image at 48 KiB "
                     "to start from; without one, start a kernel directly with -kernel");
        exit(1);
    }
    size = fdt_totalsize(head);
    fit = g_malloc(MIN(size, H616_FIT_MAX));
    if (size > H616_FIT_MAX || blk_pread(s->emmc, H616_FIT_AT, size, fit, 0) < 0 ||
        !h616_fit_image(fit, "atf", &atf, &atf_len, &atf_at, &atf_entry) ||
        !h616_fit_image(fit, "uboot", &uboot, &uboot_len, &uboot_at, NULL)) {
        error_report("sovol-sv08: the eMMC image's boot image at 48 KiB has no \"atf\" and \"uboot\"");
        exit(1);
    }
    spl[0x28] = 2;              /* the boot ROM's note: started from the eMMC */
    address_space_write(&address_space_memory, H616_SPL_RAM, MEMTXATTRS_UNSPECIFIED, spl, H616_SPL_SIZE);
    address_space_write(&address_space_memory, atf_at, MEMTXATTRS_UNSPECIFIED, atf, atf_len);
    address_space_write(&address_space_memory, uboot_at, MEMTXATTRS_UNSPECIFIED, uboot, uboot_len);
    if (h616_fit_image(fit, "fdt-1", &dtb, &dtb_len, NULL, NULL)) {
        address_space_write(&address_space_memory, ROUND_UP(uboot_at + uboot_len, 8), MEMTXATTRS_UNSPECIFIED, dtb, dtb_len);
    }
    cpu_set_pc(CPU(s->cpu[0]), atf_entry);
}

static void h616_reset(void *opaque)
{
    H616State *s = opaque;

    memset(s->soft, 0, H616_IO_SIZE);
    s->sid_key = 0;
    if (s->firmware) {
        h616_boot(s);
    }
}

static DeviceState *h616_mmc(H616State *s, hwaddr base, int spi, const char *type)
{
    DeviceState *mmc = qdev_new(type);

    object_property_set_link(OBJECT(mmc), "dma-memory", OBJECT(get_system_memory()), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mmc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mmc), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(mmc), 0, qdev_get_gpio_in(s->gic, spi));
    return mmc;
}

static void h616_init(MachineState *machine)
{
    H616State *s = H616_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DriveInfo *dinfo = drive_get(IF_SD, 0, 0);
    SysBusDevice *gicbus;
    DeviceState *mmc, *twi;
    int i, ncpu = machine->smp.cpus;

    memory_region_add_subregion(sysmem, H616_RAM, machine->ram);

    /*
     * The first megabyte: the boot ROM's place and the small memories (SRAM A1 at 0x20000,
     * where the boot ROM puts the SPL and notes where it started from, and where U-Boot
     * keeps its first stack).  Plain memory; there is no boot ROM.
     */
    memory_region_init_ram(&s->low, NULL, "h616.low", 1 * MiB, &error_fatal);
    memory_region_add_subregion(sysmem, 0, &s->low);

    if (H616_RAM + machine->ram_size < 4 * GiB) {
        memory_region_init_io(&s->above, OBJECT(machine), &h616_above_ops, s, "h616.above-ram",
                              4 * GiB - H616_RAM - machine->ram_size);
        memory_region_add_subregion(sysmem, H616_RAM + machine->ram_size, &s->above);
    }

    s->soft = g_malloc0(H616_IO_SIZE);
    memory_region_init_io(&s->io, OBJECT(machine), &h616_soft_ops, s, "h616.soft-registers", H616_IO_SIZE);
    memory_region_add_subregion_overlap(sysmem, H616_IO, &s->io, -1000);
    /* the chip's identity: the first word says H616 (as sunxi-info and U-Boot read it); the rest made up */
    s->sid[0] = 0x32c05000;
    s->sid[1] = 0x5356304e;
    s->sid[2] = 0x4f435259;
    s->sid[3] = 0x00000008;

    for (i = 0; i < ncpu; i++) {
        Object *cpu = object_new(machine->cpu_type);

        s->cpu[i] = ARM_CPU(cpu);
        object_property_set_int(cpu, "mp-affinity", i, &error_fatal);
        /*
         * The processors' timer counts the board's 24 MHz crystal.  TF-A says so to Linux
         * (CNTFRQ), whatever the emulated counter does: left at QEMU's 62.5 MHz, Linux's time
         * ran 2.6 times too fast (seen as Klipper reckoning the 72 MHz controller chips at
         * 27.6 MHz, and its 25 ms patience while homing on two chips at once being 10 ms).
         * QEMU's counter ticks in whole nanoseconds: 42 of them (23.81 MHz) is the nearest to
         * the crystal's 41.67, so Linux's time passes 0.8 % slow; with 41 it was 1.6 % fast.
         */
        object_property_set_int(cpu, "cntfrq", H616_TIMER_HZ, &error_fatal);
        if (i && !machine->kernel_filename) {
            /* started by the board's own firmware, not by QEMU's PSCI */
            object_property_set_bool(cpu, "start-powered-off", true, &error_fatal);
        }
        qdev_realize_and_unref(DEVICE(cpu), NULL, &error_fatal);
    }

    s->gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(s->gic, "num-irq", H616_NSPI + GIC_INTERNAL);
    qdev_prop_set_uint32(s->gic, "revision", 2);
    qdev_prop_set_uint32(s->gic, "num-cpu", ncpu);
    qdev_prop_set_bit(s->gic, "has-virtualization-extensions", true);
    /*
     * Two worlds, as on the chip: TF-A hands every interrupt to the normal world and Linux
     * then sees only that half.  Started with -kernel there is no TF-A to do so: QEMU's
     * loader tells the controller to begin with the interrupts in the normal world's hands.
     */
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    gicbus = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, H616_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, H616_GIC_CPU);
    sysbus_mmio_map(gicbus, 2, H616_GIC_HYP);
    sysbus_mmio_map(gicbus, 3, H616_GIC_VCPU);
    for (i = 0; i < ncpu; i++) {
        DeviceState *cpu = DEVICE(s->cpu[i]);
        int ppi = H616_NSPI + i * GIC_INTERNAL + GIC_NR_SGIS;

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

    for (i = 0; i < 6; i++) {
        if (serial_hd(i)) {
            serial_mm_init(sysmem, H616_UART0 + i * 0x400, 2, qdev_get_gpio_in(s->gic, H616_IRQ_UART0 + i),
                           115200, serial_hd(i), DEVICE_LITTLE_ENDIAN);
        }
    }

    /* the SD slot: no card */
    h616_mmc(s, H616_MMC0, H616_IRQ_MMC0, TYPE_AW_SDHOST_SUN50I_A100);
    /* the Wi-Fi chip, an SDIO card; wifi=off leaves the controller empty */
    mmc = h616_mmc(s, H616_MMC1, H616_IRQ_MMC1, TYPE_AW_SDHOST_SUN50I_A100);
    if (s->wifi) {
        rtl8189fs_init(qdev_get_child_bus(mmc, "sd-bus"), qdev_get_gpio_in_named(mmc, "sdio-irq", 0), "sv08-wifi");
    }
    /* the eMMC module: "-drive if=sd,file=IMAGE,format=raw" */
    mmc = h616_mmc(s, H616_MMC2, H616_IRQ_MMC2, TYPE_AW_SDHOST_SUN50I_A100_EMMC);
    if (dinfo) {
        DeviceState *card = qdev_new(TYPE_EMMC);

        s->emmc = blk_by_legacy_dinfo(dinfo);
        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(dinfo), &error_fatal);
        qdev_realize_and_unref(card, qdev_get_child_bus(mmc, "sd-bus"), &error_fatal);
    }

    twi = sysbus_create_simple(TYPE_AW_I2C_SUN6I, H616_R_TWI, qdev_get_gpio_in(s->gic, H616_IRQ_R_TWI));
    i2c_slave_create_simple(I2C_BUS(qdev_get_child_bus(twi, "i2c")), TYPE_H616_AXP1530, 0x36);
    sysbus_create_simple(TYPE_AW_I2C_SUN6I, H616_TWI3, qdev_get_gpio_in(s->gic, H616_IRQ_TWI3));

    /*
     * USB: four ports, each a high-speed and a full-speed controller side by side.  USB0 is
     * the board's device port in the device tree (its host pair exists all the same); USB1..3
     * are hosts: the two controller chips and the sockets.  Made in falling order, so that a
     * "-device usb-..." without a bus of its own lands on the first controllers made last.
     */
    for (i = ARRAY_SIZE(h616_usb) - 1; i >= 0; i--) {
        sysbus_create_simple(TYPE_AW_H3_EHCI, h616_usb[i].base, qdev_get_gpio_in(s->gic, h616_usb[i].ehci_irq));
        {
            /*
             * The full-speed side works on its lists whenever there is something on them, not
             * once a frame (our "prompt" of hcd-ohci.c): the two controller chips are here.
             */
            DeviceState *ohci = qdev_new(TYPE_SYSBUS_OHCI);

            qdev_prop_set_bit(ohci, "prompt", true);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(ohci), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(ohci), 0, h616_usb[i].base + 0x400);
            sysbus_connect_irq(SYS_BUS_DEVICE(ohci), 0, qdev_get_gpio_in(s->gic, h616_usb[i].ohci_irq));
        }
    }

    h616_binfo.loader_start = H616_RAM;
    h616_binfo.ram_size = machine->ram_size;
    h616_binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    h616_binfo.board_id = -1;
    arm_load_kernel(s->cpu[0], machine, &h616_binfo);
    /* after the processors' own reset, which the line above arranges */
    s->firmware = !machine->kernel_filename;
    qemu_register_reset(h616_reset, s);
}

static bool h616_get_wifi(Object *obj, Error **errp)
{
    return H616_MACHINE(obj)->wifi;
}

static void h616_set_wifi(Object *obj, bool value, Error **errp)
{
    H616_MACHINE(obj)->wifi = value;
}

static void h616_get_temperature(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_int32(v, name, &H616_MACHINE(obj)->temperature, errp);
}

static void h616_set_temperature(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    visit_type_int32(v, name, &H616_MACHINE(obj)->temperature, errp);
}

static void h616_instance_init(Object *obj)
{
    H616State *s = H616_MACHINE(obj);

    s->wifi = true;
    s->temperature = 42000;
}

static void h616_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-a53"), NULL };

    mc->desc = "Sovol SV08 main board, the Linux side (Allwinner H616, BigTreeTech CB1 design)";
    mc->init = h616_init;
    mc->max_cpus = H616_NCPU;
    mc->default_cpus = H616_NCPU;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "h616.ram";
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
    object_class_property_add_bool(oc, "wifi", h616_get_wifi, h616_set_wifi);
    object_class_property_set_description(oc, "wifi", "The RTL8189FS Wi-Fi chip on the SDIO controller (on); "
                                          "its network is the -nic \"sv08-wifi\"");
    object_class_property_add(oc, "temperature", "int32", h616_get_temperature, h616_set_temperature, NULL, NULL);
    object_class_property_set_description(oc, "temperature", "The processor's temperature in thousandths of a degree (42000)");
}

static const TypeInfo h616_types[] = {
    {
        .name = TYPE_H616_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(H616State),
        .instance_init = h616_instance_init,
        .class_init = h616_machine_class_init,
        .interfaces = aarch64_machine_interfaces,
    }, {
        .name = TYPE_H616_AXP1530,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(H616Axp),
        .class_init = h616_axp_class_init,
    },
};

DEFINE_TYPES(h616_types)
