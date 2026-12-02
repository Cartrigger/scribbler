/*
 * sovol-sv08: the Linux side of the Sovol SV08's main board H616_JC_6Z_V1.2 - BigTreeTech's CB1
 * design around the Allwinner H616 (four Cortex-A53).  Study: ~/scribbler-work/src/sv08-board.md,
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
 *   the watchdogs (0x030090a0, R_WDOG 0x07020400) only as far as a restart goes: switched on
 *   with the shortest time and "reset the system" configured, they reset the board at once
 *   everything else between 0x01000000 and 0x0a000000 - clocks (CCU, R_CCU), pins (PIO,
 *   R_PIO), RTC, watchdog, USB PHY, display, sound, Ethernet - as registers that read back
 *   what was written, with the PLL lock bits following the enable bits.  "-d unimp" lists
 *   every access to them.
 *
 * With touch-screen=on, Sovol's optional 5-inch HDMI touch screen (800 x 480, touch over USB).
 * A framebuffer stands in for the HDMI display engine: the display engine, TCON and the
 * DesignWare HDMI controller are not modelled, so the image's sun4i-drm does not bind (as
 * before).  Instead the machine gives the kernel a "simple-framebuffer" it has a driver for
 * (the image's simplefb module): when the kernel starts (the first entry to EL1) the node is
 * added to the top of the device tree U-Boot handed it, in memory, within the room the tree already has
 * (boot.cmd's "fdt resize 65536").  Nothing on the eMMC is changed.  The picture is 32-bit
 * x8r8g8b8 in memory of its own 16 MiB above the RAM (outside what Linux is told it has, and
 * clear of U-Boot's search for the RAM's size, which looks at powers of two); it is shown
 * turned by 180 degrees, as the panel is mounted (the image's X server draws "Rotate UD" for
 * it).  Touch: a USB HID multi-touch panel on USB2's full-speed controller (h616-usb-touch),
 * reporting in the panel's own coordinates (the image's X turns them with its calibration
 * matrix), fed by the window's pointer.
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
#include "system/runstate.h"
#include "target/arm/gtimer.h"
#include <libfdt.h>
#include "target/arm/arm-powerctl.h"
#include "ui/console.h"
#include "ui/input.h"
#include "hw/usb/usb.h"
#include "hw/usb/hid.h"
#include "hw/usb/desc.h"
#include "hw/display/framebuffer.h"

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
#define H616_WDOG       0x030090a0u
#define H616_R_WDOG     0x07020400u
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
    DeviceState *ohci[4];
    /* the HDMI touch screen (touch-screen=on): see the top of the file */
    bool touch_screen;
    MemoryRegion fb;
    MemoryRegionSection fb_section;
    hwaddr fb_base;
    QemuConsole *con;
    bool fb_invalidate;
    bool fb_given;                  /* the kernel's device tree has the framebuffer */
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
    if ((a == H616_WDOG + 0x18 || a == H616_R_WDOG + 0x18) && (value & 1) && !(value & 0xf0) &&
        (s->soft[(a - 4 - H616_IO) >> 2] & 3) == 1) {
        /*
         * A watchdog set to reset the whole system (its configuration, 0x14 = 1) and switched
         * on with the shortest time (0.5 s): how TF-A's PSCI and Linux's sunxi-wdt restart
         * the board.  The board is reset at once.  Other watchdog times run nowhere.
         */
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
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

/*
 * ---- The HDMI touch screen (touch-screen=on) ----
 *
 * The picture: a framebuffer the kernel is told of in its device tree.
 */
#define H616_FB_W       800
#define H616_FB_H       480
#define H616_FB_STRIDE  (H616_FB_W * 4)
#define H616_FB_SIZE    (2 * MiB)
#define H616_FB_ABOVE   (16 * MiB)      /* where, behind the end of the RAM */

/*
 * The framebuffer's node, into a device tree that has the room: 0, or libfdt's error.  At the
 * top of the tree, not under /chosen: this kernel (5.16) makes devices of /chosen's
 * framebuffers only in simplefb's own start, and simplefb is a module that is loaded for a
 * device that is there - at the top the device is made with the others and its module comes.
 */
static int h616_fb_fdt(H616State *s, void *fdt)
{
    g_autofree char *name = g_strdup_printf("framebuffer@%" HWADDR_PRIx, s->fb_base);
    const fdt32_t *cells;
    int node, ac = 2, sc = 1, n = 0;
    fdt32_t reg[4];

    if (fdt_subnode_offset(fdt, 0, name) >= 0) {
        return 0;                       /* (given before: a reset of the processors alone) */
    }
    if ((cells = fdt_getprop(fdt, 0, "#address-cells", NULL))) {
        ac = fdt32_to_cpu(*cells);
    }
    if ((cells = fdt_getprop(fdt, 0, "#size-cells", NULL))) {
        sc = fdt32_to_cpu(*cells);
    }
    if (ac == 2) {
        reg[n++] = cpu_to_fdt32(s->fb_base >> 32);
    }
    reg[n++] = cpu_to_fdt32(s->fb_base);
    if (sc == 2) {
        reg[n++] = 0;
    }
    reg[n++] = cpu_to_fdt32(H616_FB_STRIDE * H616_FB_H);
    if ((node = fdt_add_subnode(fdt, 0, name)) < 0) {
        return node;
    }
    return fdt_setprop_string(fdt, node, "compatible", "simple-framebuffer") ?:
           fdt_setprop(fdt, node, "reg", reg, n * sizeof(reg[0])) ?:
           fdt_setprop_cell(fdt, node, "width", H616_FB_W) ?:
           fdt_setprop_cell(fdt, node, "height", H616_FB_H) ?:
           fdt_setprop_cell(fdt, node, "stride", H616_FB_STRIDE) ?:
           fdt_setprop_string(fdt, node, "format", "x8r8g8b8") ?:
           fdt_setprop_string(fdt, node, "status", "okay");
}

/*
 * The tree at "at" in memory, if it is the one a kernel was started with (its /chosen has the
 * command line with "root="): given the framebuffer within its own size.
 */
static bool h616_fb_give(H616State *s, hwaddr at)
{
    MachineState *ms = MACHINE(s);
    struct fdt_header head;
    g_autofree uint8_t *fdt = NULL;
    const char *args;
    uint32_t size;
    int err;

    if (at < H616_RAM || at + sizeof(head) > H616_RAM + ms->ram_size ||
        address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, &head, sizeof(head)) != MEMTX_OK ||
        fdt_check_header(&head) || (size = fdt_totalsize(&head)) > 4 * MiB || at + size > H616_RAM + ms->ram_size) {
        return false;
    }
    fdt = g_malloc(size);
    address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, fdt, size);
    if (fdt_check_header(fdt) || !(args = fdt_getprop(fdt, fdt_path_offset(fdt, "/chosen"), "bootargs", NULL)) ||
        !strstr(args, "root=")) {
        return false;
    }
    if ((err = fdt_open_into(fdt, fdt, size)) || (err = h616_fb_fdt(s, fdt))) {
        warn_report("sovol-sv08: the kernel's device tree at 0x%" HWADDR_PRIx " could not be given the touch screen's "
                    "framebuffer: %s", at, fdt_strerror(err));
        return false;
    }
    address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, fdt, size);
    return true;
}

/*
 * The kernel has started: it enters EL1 from U-Boot's EL2 (arm64 head.S, init_kernel_el) long
 * before it reads its device tree, whose address it keeps in x21 until then.  Should that
 * not hold, the memory is searched for the tree.
 */
static void h616_fb_kernel(ARMCPU *cpu, void *opaque)
{
    H616State *s = opaque;
    MachineState *ms = MACHINE(s);
    const uint8_t *ram;
    bool given;
    hwaddr off;

    if (s->fb_given || !cpu->env.aarch64 || extract32(cpu->env.pstate, 2, 2) != 1) {      /* not yet in EL1 */
        return;
    }
    s->fb_given = true;
    given = h616_fb_give(s, cpu->env.xregs[21]);
    for (ram = memory_region_get_ram_ptr(ms->ram), off = 0; !given && off + 64 <= ms->ram_size; off += 8) {
        if (ldl_be_p(ram + off) == FDT_MAGIC) {
            given = h616_fb_give(s, H616_RAM + off);
        }
    }
    if (!given) {
        warn_report("sovol-sv08: no device tree of a started kernel found; the touch screen stays dark");
    }
}

/* the direct kernel boot (-kernel, -dtb): the same nodes into the tree QEMU loads */
static void h616_fb_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    H616State *s = H616_MACHINE(qdev_get_machine());

    if (s->touch_screen && h616_fb_fdt(s, fdt)) {
        warn_report("sovol-sv08: the device tree could not be given the touch screen's framebuffer");
    }
}

/* x8r8g8b8: the panel ignores the top byte, which X leaves as it happens to be (0 here, 0xff there) */
static void h616_fb_draw(void *opaque, uint8_t *d, const uint8_t *src, int width, int deststep)
{
    for (; width > 0; width--, src += 4, d += deststep) {
        *(uint32_t *)d = ldl_le_p(src) | 0xff000000u;
    }
}

/* the picture to the window, turned by 180 degrees (as the panel is mounted); only rows written to */
static bool h616_fb_update(void *opaque)
{
    H616State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int first = 0, last = 0;

    if (surface_width(surface) != H616_FB_W || surface_height(surface) != H616_FB_H) {
        qemu_console_resize(s->con, H616_FB_W, H616_FB_H);
        surface = qemu_console_surface(s->con);
        s->fb_invalidate = true;
    }
    if (!s->fb_section.mr) {
        framebuffer_update_memory_section(&s->fb_section, &s->fb, 0, H616_FB_H, H616_FB_STRIDE);
        s->fb_invalidate = true;
    }
    framebuffer_update_display(surface, &s->fb_section, H616_FB_W, H616_FB_H, H616_FB_STRIDE, -surface_stride(surface), -4,
                               s->fb_invalidate, h616_fb_draw, s, &first, &last);
    s->fb_invalidate = false;
    if (first >= 0) {
        qemu_console_update(s->con, 0, H616_FB_H - 1 - last, H616_FB_W, last - first + 1);
    }
    return true;
}

static void h616_fb_invalidate(void *opaque)
{
    ((H616State *)opaque)->fb_invalidate = true;
}

static const GraphicHwOps h616_fb_ops = {
    .invalidate = h616_fb_invalidate,
    .gfx_update = h616_fb_update,
};

/*
 * The touch: a USB HID multi-touch digitizer (one finger), the kind of panel Linux's
 * hid-multitouch drives (the image has it as a module, loaded by its HID alias).  Coordinates
 * 0..4095 across the panel's 108 x 65 mm, in the panel's own orientation: the window shows
 * the picture turned by 180 degrees, so a finger at (x, y) of the window is at (1 - x, 1 - y)
 * of the panel.  A report when the finger goes down, moves while down, and comes up; none
 * while nothing happens (the host's polls are answered NAK).
 */
#define TYPE_H616_TOUCH "h616-usb-touch"
OBJECT_DECLARE_SIMPLE_TYPE(H616Touch, H616_TOUCH)

#define TOUCH_REPORT    8               /* id 1, tip and in-range, contact id, x, y, contact count */
#define TOUCH_QUEUE     32
#define TOUCH_MAX       4095

struct H616Touch {
    USBDevice dev;
    USBEndpoint *intr;
    int ax, ay;                         /* the window's pointer, 0..INPUT_EVENT_ABS_MAX */
    bool down;                          /* its button */
    uint8_t now[TOUCH_REPORT];          /* the panel's state as last reported */
    uint8_t queue[TOUCH_QUEUE][TOUCH_REPORT];
    unsigned head, count;
};

static const uint8_t touch_report_desc[] = {
    0x05, 0x0d,                 /* Usage Page (Digitizers) */
    0x09, 0x04,                 /* Usage (Touch Screen) */
    0xa1, 0x01,                 /* Collection (Application) */
    0x85, 0x01,                 /*   Report ID (1) */
    0x09, 0x22,                 /*   Usage (Finger) */
    0xa1, 0x02,                 /*   Collection (Logical) */
    0x09, 0x42,                 /*     Usage (Tip Switch) */
    0x09, 0x32,                 /*     Usage (In Range) */
    0x15, 0x00,                 /*     Logical Minimum (0) */
    0x25, 0x01,                 /*     Logical Maximum (1) */
    0x75, 0x01,                 /*     Report Size (1) */
    0x95, 0x02,                 /*     Report Count (2) */
    0x81, 0x02,                 /*     Input (Data, Variable, Absolute) */
    0x95, 0x06,                 /*     Report Count (6) */
    0x81, 0x03,                 /*     Input (Constant): the rest of the byte */
    0x09, 0x51,                 /*     Usage (Contact Identifier) */
    0x25, 0x09,                 /*     Logical Maximum (9) */
    0x75, 0x08,                 /*     Report Size (8) */
    0x95, 0x01,                 /*     Report Count (1) */
    0x81, 0x02,                 /*     Input (Data, Variable, Absolute) */
    0x05, 0x01,                 /*     Usage Page (Generic Desktop) */
    0x26, 0xff, 0x0f,           /*     Logical Maximum (4095) */
    0x75, 0x10,                 /*     Report Size (16) */
    0x55, 0x0e,                 /*     Unit Exponent (-2) */
    0x65, 0x11,                 /*     Unit (centimetre) */
    0x35, 0x00,                 /*     Physical Minimum (0) */
    0x46, 0x38, 0x04,           /*     Physical Maximum (1080: 10.80 cm) */
    0x09, 0x30,                 /*     Usage (X) */
    0x81, 0x02,                 /*     Input (Data, Variable, Absolute) */
    0x46, 0x88, 0x02,           /*     Physical Maximum (648: 6.48 cm) */
    0x09, 0x31,                 /*     Usage (Y) */
    0x81, 0x02,                 /*     Input (Data, Variable, Absolute) */
    0xc0,                       /*   End Collection */
    0x05, 0x0d,                 /*   Usage Page (Digitizers) */
    0x55, 0x00,                 /*   Unit Exponent (0) */
    0x65, 0x00,                 /*   Unit (none) */
    0x45, 0x00,                 /*   Physical Maximum (0) */
    0x25, 0x01,                 /*   Logical Maximum (1) */
    0x75, 0x08,                 /*   Report Size (8) */
    0x95, 0x01,                 /*   Report Count (1) */
    0x09, 0x54,                 /*   Usage (Contact Count) */
    0x81, 0x02,                 /*   Input (Data, Variable, Absolute) */
    0x85, 0x02,                 /*   Report ID (2) */
    0x09, 0x55,                 /*   Usage (Contact Count Maximum) */
    0xb1, 0x02,                 /*   Feature (Data, Variable, Absolute) */
    0xc0,                       /* End Collection */
};

enum { TOUCH_STR_MAKER = 1, TOUCH_STR_PRODUCT, TOUCH_STR_SERIAL, TOUCH_STR_CONFIG };

static const USBDescStrings touch_strings = {
    [TOUCH_STR_MAKER]   = "scribbler",
    [TOUCH_STR_PRODUCT] = "scribbler touch screen 800x480",
    [TOUCH_STR_SERIAL]  = "1",
    [TOUCH_STR_CONFIG]  = "HID touch screen",
};

static const USBDescIface touch_iface = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HID,
    .ndesc              = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                0x09, USB_DT_HID, 0x11, 0x01, 0x00, 0x01, USB_DT_REPORT,
                sizeof(touch_report_desc), 0,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress   = USB_DIR_IN | 0x01,
            .bmAttributes       = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize     = 16,
            .bInterval          = 4,
        },
    },
};

static const USBDescDevice touch_device = {
    .bcdUSB             = 0x0110,
    .bMaxPacketSize0    = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces         = 1,
            .bConfigurationValue    = 1,
            .iConfiguration         = TOUCH_STR_CONFIG,
            .bmAttributes           = USB_CFG_ATT_ONE,
            .bMaxPower              = 50,
            .nif = 1,
            .ifs = &touch_iface,
        },
    },
};

static const USBDesc touch_desc = {
    .id = {
        .idVendor       = 0x0627,       /* QEMU's */
        .idProduct      = 0x0b16,
        .bcdDevice      = 0x0100,
        .iManufacturer  = TOUCH_STR_MAKER,
        .iProduct       = TOUCH_STR_PRODUCT,
        .iSerialNumber  = TOUCH_STR_SERIAL,
    },
    .full = &touch_device,
    .str  = touch_strings,
};

static void touch_state(H616Touch *t, uint8_t *r)
{
    int x = TOUCH_MAX - (int64_t)t->ax * (TOUCH_MAX + 1) / (INPUT_EVENT_ABS_MAX + 1);
    int y = TOUCH_MAX - (int64_t)t->ay * (TOUCH_MAX + 1) / (INPUT_EVENT_ABS_MAX + 1);

    r[0] = 1;
    r[1] = t->down ? 3 : 0;             /* tip switch, in range */
    r[2] = 0;                           /* the one finger */
    stw_le_p(r + 3, MAX(0, MIN(x, TOUCH_MAX)));
    stw_le_p(r + 5, MAX(0, MIN(y, TOUCH_MAX)));
    r[7] = 1;                           /* contacts in this report */
}

static void touch_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    H616Touch *t = H616_TOUCH(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        if (evt->abs.axis == INPUT_AXIS_X) {
            t->ax = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            t->ay = evt->abs.value;
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN && evt->btn.button == INPUT_BUTTON_LEFT) {
        t->down = evt->btn.down;
    }
}

static void touch_input_sync(DeviceState *dev)
{
    H616Touch *t = H616_TOUCH(dev);
    uint8_t r[TOUCH_REPORT];

    touch_state(t, r);
    /* the finger only: no report while it is off the panel, nor when nothing changed */
    if (!memcmp(r, t->now, sizeof(r)) || (!t->down && !(t->now[1] & 1))) {
        return;
    }
    memcpy(t->now, r, sizeof(r));
    if (t->count == TOUCH_QUEUE) {      /* not fetched for long: the oldest goes */
        t->head = (t->head + 1) % TOUCH_QUEUE;
        t->count--;
    }
    memcpy(t->queue[(t->head + t->count++) % TOUCH_QUEUE], r, sizeof(r));
    usb_wakeup(t->intr, 0);
}

static const QemuInputHandler touch_input = {
    .name = "SV08 HDMI touch screen",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = touch_input_event,
    .sync = touch_input_sync,
};

static void touch_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    H616Touch *t = H616_TOUCH(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if ((value >> 8) != USB_DT_REPORT) {
            p->status = USB_RET_STALL;
            break;
        }
        p->actual_length = MIN(length, sizeof(touch_report_desc));
        memcpy(data, touch_report_desc, p->actual_length);
        break;
    case HID_GET_REPORT:
        if (value == 0x0101) {                  /* input report 1: as it is now */
            p->actual_length = MIN(length, TOUCH_REPORT);
            memcpy(data, t->now, p->actual_length);
        } else if (value == 0x0302 && length >= 2) {   /* feature 2: one finger at most */
            data[0] = 2;
            data[1] = 1;
            p->actual_length = 2;
        } else {
            p->status = USB_RET_STALL;
        }
        break;
    case HID_SET_REPORT:
    case HID_SET_IDLE:
    case HID_SET_PROTOCOL:
        break;
    case HID_GET_IDLE:
    case HID_GET_PROTOCOL:
        data[0] = request == HID_GET_PROTOCOL;  /* idle 0 (report on change); the report protocol */
        p->actual_length = 1;
        break;
    default:
        p->status = USB_RET_STALL;
        break;
    }
}

static void touch_handle_data(USBDevice *dev, USBPacket *p)
{
    H616Touch *t = H616_TOUCH(dev);

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
    } else if (!t->count) {
        p->status = USB_RET_NAK;
    } else {
        usb_packet_copy(p, t->queue[t->head], MIN(TOUCH_REPORT, p->iov.size));
        t->head = (t->head + 1) % TOUCH_QUEUE;
        t->count--;
    }
}

static void touch_handle_reset(USBDevice *dev)
{
    H616Touch *t = H616_TOUCH(dev);

    t->head = t->count = 0;
    t->down = false;
    touch_state(t, t->now);
}

static void touch_realize(USBDevice *dev, Error **errp)
{
    H616Touch *t = H616_TOUCH(dev);

    dev->usb_desc = &touch_desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    t->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    touch_state(t, t->now);
    qemu_input_handler_activate(qemu_input_handler_register(DEVICE(dev), &touch_input));
}

static void touch_class_init(ObjectClass *oc, const void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->product_desc = "SV08 HDMI touch screen's touch";
    uc->realize = touch_realize;
    uc->handle_reset = touch_handle_reset;
    uc->handle_control = touch_handle_control;
    uc->handle_data = touch_handle_data;
    uc->handle_attach = usb_desc_attach;
    set_bit(DEVICE_CATEGORY_INPUT, DEVICE_CLASS(oc)->categories);
}

static void h616_touch_screen_init(H616State *s)
{
    MachineState *ms = MACHINE(s);

    s->fb_base = H616_RAM + ms->ram_size + H616_FB_ABOVE;
    memory_region_init_ram(&s->fb, NULL, "h616.framebuffer", H616_FB_SIZE, &error_fatal);
    memory_region_add_subregion_overlap(get_system_memory(), s->fb_base, &s->fb, 1);
    s->con = qemu_graphic_console_create(NULL, 0, &h616_fb_ops, s);
    arm_register_el_change_hook(s->cpu[0], h616_fb_kernel, s);
    h616_binfo.modify_dtb = h616_fb_modify_dtb;
    usb_create_simple(USB_BUS(QLIST_FIRST(&s->ohci[2]->child_bus)), TYPE_H616_TOUCH);
}

static void h616_reset(void *opaque)
{
    H616State *s = opaque;

    memset(s->soft, 0, H616_IO_SIZE);
    s->sid_key = 0;
    if (s->touch_screen) {
        /* dark until the kernel draws: the panel's memory does not outlive a reset here */
        memset(memory_region_get_ram_ptr(&s->fb), 0, H616_FB_SIZE);
        memory_region_set_dirty(&s->fb, 0, H616_FB_SIZE);
        s->fb_given = false;
    }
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
            /* (the console is UART0; every other but the shell is a chip's or a part's line: nothing sent is lost) */
            serial_mm_set_lossless(serial_mm_init(sysmem, H616_UART0 + i * 0x400, 2, qdev_get_gpio_in(s->gic, H616_IRQ_UART0 + i),
                                                  115200, serial_hd(i), DEVICE_LITTLE_ENDIAN),
                                   i != 0 && strcmp(serial_hd(i)->label, "shell") != 0);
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
            s->ohci[i] = ohci;
        }
    }
    if (s->touch_screen) {
        h616_touch_screen_init(s);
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

static bool h616_get_touch_screen(Object *obj, Error **errp)
{
    return H616_MACHINE(obj)->touch_screen;
}

static void h616_set_touch_screen(Object *obj, bool value, Error **errp)
{
    H616_MACHINE(obj)->touch_screen = value;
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
    object_class_property_add_bool(oc, "touch-screen", h616_get_touch_screen, h616_set_touch_screen);
    object_class_property_set_description(oc, "touch-screen", "Sovol's optional 5-inch HDMI touch screen, 800 x 480 (off): "
                                          "a simple-framebuffer given to the kernel in place of the HDMI display engine, "
                                          "the touch a USB HID panel on USB2");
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
    }, {
        .name = TYPE_H616_TOUCH,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(H616Touch),
        .class_init = touch_class_init,
    },
};

DEFINE_TYPES(h616_types)
