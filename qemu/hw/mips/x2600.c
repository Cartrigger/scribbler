/*
 * FlashForge Creator 5 / Creator 5 Pro mainboard: Ingenic X2600, 512 MiB, eMMC, a 480 x 800
 * panel with a Goodix touch chip, and the printer's four controller boards on UARTs 2, 4, 5
 * and 7 (each a character device of the emulator: -serial, see below).
 *
 * The machine is one of the X2000 family (x2000.c, x2000_soc.c, x2000_msc.c, x2000_dpu.c,
 * x2000_touch.c) with the X2600's layout (x2600.h).
 *
 * Start.  The board's first-stage loader (Ingenic's U-Boot SPL 2013.07, at 0x4400 of the
 * eMMC like the X2000E's) starts Linux itself, with no U-Boot proper between: it reads the
 * "ota" partition (one line of text, "ota:kernel2" or "ota:kernel"), loads the legacy uImage
 * of partition kernel2 or kernel, and passes one of the two command lines it carries - the
 * one whose root= is rootfs2 or rootfs - with its "[mem-start---...---mem-end]" replaced by
 * the memory it found.  This machine does the same work in place of the SPL (whose own memory
 * controller set-up and efuse checks are not modelled): the GPT, the ota partition, the
 * uImage and the command line all come from the eMMC, and the clocks are left as the SPL
 * leaves them (below).  "-kernel FILE" (a uImage) and "-append" replace the eMMC's kernel and
 * command line.
 *
 * Linux is entered as the SPL enters it: a0 = argc, a1 = argv (argv[1..] are joined into the
 * command line by arch/mips/xburst2/core/prom.c), a2 = a3 = 0; the device tree is the one
 * built into the kernel.  The second core waits in reset until Linux releases it through the
 * core control unit, as on the chip.
 *
 * Serial ports: the console (UART0, the printer's debug header) is the emulator's first
 * -serial; UARTs 1..7 follow in order as the second to eighth, so that "-serial" number n is
 * /dev/ttySn for n >= 1: ttyS2 the mainboard's GD32 (460800), ttyS3 the RS-485 line, ttyS4 the
 * heater board (230400), ttyS5 the extruder board (460800), ttyS7 the level board (230400).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "x2600.h"

const X2000Layout x2600_layout = {
    .gpio = X2600_GPIO, .gpio_port = 0x1000, .gpio_port_shadow = true,
    .tcu = X2600_WDT, .efuse = X2600_EFUSE,
    .nuart = 8, .ni2c = 4, .nmsc = 2, .irq_i2c0 = X2600_IRQ_I2C0,
    /*
     * Ingenic's X2600 UART driver (module_drivers/drivers/tty/serial/ingenic_uart.c) takes its
     * divisors from a table made for the 24 MHz crystal, whatever the clock framework says.
     */
    .uart_hz = X2000_EXT_HZ,
    .usb_host = X2600_USB, .irq_usb_host = X2600_IRQ_USB,
    .ram_max = 512 * MiB, .ram_high = X2600_RAM_HIGH,
};

#define UIMAGE_MAGIC    0x27051956
#define ARGV_AT         0x00e00000  /* below the kernel's load address (0x00f00000): the argument strings */
#define CMDLINE_MAX     1024

/* the board's command line if the SPL on the eMMC has none (the one the printer runs with), for root partition N */
#define DEFAULT_CMDLINE \
    "console=ttyS0,115200n8 loglevel=8 [mem] init=/linuxrc root=/dev/mmcblk0p%d rootwait rootfstype=squashfs ro " \
    "lpj=11476992"

typedef struct GptPart {
    int number;                     /* 1.. */
    uint64_t start, len;            /* bytes */
} GptPart;

/* A partition of the eMMC's GPT, by name. */
static bool gpt_find(BlockBackend *blk, const char *name, GptPart *out)
{
    uint8_t h[92], e[128];
    uint64_t lba;
    uint32_t count, size, i;

    if (blk_pread(blk, 512, sizeof(h), h, 0) < 0 || memcmp(h, "EFI PART", 8)) {
        return false;
    }
    lba = ldq_le_p(h + 72);
    count = ldl_le_p(h + 80);
    size = ldl_le_p(h + 84);
    if (size < sizeof(e) || count > 1024) {
        return false;
    }
    for (i = 0; i < count; i++) {
        char label[37] = "";
        int k;

        if (blk_pread(blk, lba * 512 + (uint64_t)i * size, sizeof(e), e, 0) < 0) {
            return false;
        }
        for (k = 0; k < 36 && lduw_le_p(e + 56 + 2 * k); k++) {
            label[k] = lduw_le_p(e + 56 + 2 * k) < 0x80 ? lduw_le_p(e + 56 + 2 * k) : '?';
        }
        label[k] = 0;
        if (ldq_le_p(e + 32) && !strcmp(label, name)) {
            out->number = i + 1;
            out->start = ldq_le_p(e + 32) * 512;
            out->len = (ldq_le_p(e + 40) + 1 - ldq_le_p(e + 32)) * 512;
            return true;
        }
    }
    return false;
}

/*
 * The SPL's command line for the given root partition: the string in its first MiB that holds
 * "[mem-start" and "root=/dev/mmcblk0pN ".
 */
static char *spl_cmdline(BlockBackend *blk, int root)
{
    const size_t len = 1 * MiB;
    g_autofree uint8_t *buf = g_malloc0(len + 1);
    g_autofree char *want = g_strdup_printf("root=/dev/mmcblk0p%d ", root);
    size_t at;

    if (blk_pread(blk, 0, len, buf, 0) < 0) {
        return NULL;
    }
    for (at = 0; at < len; at++) {
        char *str = (char *)buf + at;
        size_t n = strnlen(str, len - at);

        if (n > 16 && n < CMDLINE_MAX && strstr(str, "[mem-start") && strstr(str, want)) {
            return g_strdup(str);
        }
        at += n;
    }
    return NULL;
}

/*
 * The memory part of the command line, as the SPL writes it for the memory it found:
 * "mem=236M@0x0 rmem=16M@0xec00000 rtos_size=4M@0xfc00000 mem=256M@0x30000000" for 512 MiB -
 * the low 256 MiB less 16 MiB reserved memory (rmem_manager.ko's, for the display and video
 * units) and 4 MiB for the rv32 core's program (rtos_size), and the high 256 MiB.
 */
static char *mem_args(X2000State *s)
{
    uint64_t ram = MACHINE(s)->ram_size, low = MIN(ram, 256 * MiB), mib = low / MiB;
    g_autofree char *high = ram > low ? g_strdup_printf(" mem=%" PRIu64 "M@0x%x", (ram - low) / MiB, X2600_RAM_HIGH)
                                      : g_strdup("");

    return g_strdup_printf("mem=%" PRIu64 "M@0x0 rmem=16M@0x%" PRIx64 " rtos_size=4M@0x%" PRIx64 "%s",
                           mib - 20, (mib - 20) * MiB, (mib - 4) * MiB, high);
}

/* puts "[mem-start...mem-end]" (or "[mem]") of the template in place of the memory arguments */
static char *fill_cmdline(X2000State *s, const char *tmpl)
{
    const char *from = strchr(tmpl, '['), *to = from ? strchr(from, ']') : NULL;
    g_autofree char *mem = mem_args(s);
    g_autofree char *head = NULL;
    char *line, *p;

    if (!from || !to) {
        return g_strdup(tmpl);
    }
    head = g_strndup(tmpl, from - tmpl);
    line = g_strdup_printf("%s%s%s", head, mem, to + 1);
    /* the SPL's templates have runs of blanks around the placeholder */
    for (p = line; *p; p++) {
        while (p[0] == ' ' && p[1] == ' ') {
            memmove(p, p + 1, strlen(p));
        }
    }
    return line;
}

/* A legacy uImage (uncompressed, as FlashForge's are) into memory; its entry point, or 0. */
static uint32_t load_uimage_buf(const uint8_t *img, size_t len, const char *what)
{
    uint32_t size, load, ep;

    if (len < 64 || ldl_be_p(img) != UIMAGE_MAGIC) {
        error_report("%s: not a uImage", what);
        return 0;
    }
    size = ldl_be_p(img + 12);
    load = ldl_be_p(img + 16);
    ep = ldl_be_p(img + 20);
    if (img[31] != 0) {
        error_report("%s: compressed uImage (type %u) not supported", what, img[31]);
        return 0;
    }
    if (size > len - 64) {
        error_report("%s: uImage cut short (%u bytes of %u)", what, (unsigned)(len - 64), size);
        return 0;
    }
    address_space_write(&address_space_memory, load & 0x1fffffff, MEMTXATTRS_UNSPECIFIED, img + 64, size);
    return ep;
}

/*
 * The clocks as the SPL leaves them, for the kernel's clock driver (clk-x2600.c) to read:
 * APLL and MPLL 1200 MHz (m = 50, n = 1, od1 = od0 = 1; "on" follows "enable" in the CPM's
 * model), the CPU on APLL, L2 cache at half, AHB0 and AHB2 at 200 MHz and APB at 100 MHz from
 * MPLL.  Approximate: chosen from the driver's rate table, not read on a printer; only the
 * relations matter here (no device in the emulator runs at a clock's pace).
 */
static void x2600_spl_clocks(X2000State *s)
{
    const uint32_t pll = (50u << 20) | (1u << 14) | (1u << 11) | (1u << 8) | 1;

    s->cpm[0x10 >> 2] = pll;                    /* CPAPCR */
    s->cpm[0x14 >> 2] = pll;                    /* CPMPCR */
    s->cpm[0x00 >> 2] = (2u << 30) | (1u << 28) | (2u << 26) | (2u << 24) |     /* CPCCR: sources */
                        (11u << 16) | (5u << 12) | (5u << 8) | (1u << 4) | 0;   /* APB, AHB2, AHB0, L2, CPU dividers - 1 */
}

/*
 * The console UART as the SPL leaves it: 115200 baud, 8N1, FIFOs and unit on.  The kernel's
 * early console (arch/mips/xburst2/soc-x2600/serial.c) prints on the first of UARTs 0..3
 * whose line control register is not 0, and on none if all are.
 */
static void x2600_spl_console(void)
{
    static const struct { hwaddr reg; uint32_t val; } set[] = {
        { 0x0c, 0x83 }, { 0x00, 13 }, { 0x04, 0 }, { 0x0c, 0x03 }, { 0x08, 0x17 },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(set); i++) {
        uint32_t v = cpu_to_le32(set[i].val);

        address_space_write(&address_space_memory, X2000_UART + set[i].reg, MEMTXATTRS_UNSPECIFIED, &v, 4);
    }
}

static bool x2600_boot(X2000State *s)
{
    MachineState *ms = MACHINE(s);
    g_autofree uint8_t *img = NULL;
    g_autofree char *tmpl = NULL, *line = NULL;
    size_t len = 0;
    uint32_t ep, argv[2], at = ARGV_AT;
    CPUMIPSState *env = &s->cpu[0]->env;

    x2600_spl_clocks(s);
    x2600_spl_console();
    if (ms->kernel_filename) {
        gsize n;

        if (!g_file_get_contents(ms->kernel_filename, (gchar **)&img, &n, NULL)) {
            error_report("cannot read the kernel '%s'", ms->kernel_filename);
            exit(1);
        }
        len = n;
        if (!(ep = load_uimage_buf(img, len, ms->kernel_filename))) {
            exit(1);
        }
        tmpl = g_strdup_printf(DEFAULT_CMDLINE, 4);
    } else {
        GptPart ota, kernel, root;
        char sel[16] = "";
        bool second;

        if (!s->emmc) {
            warn_report("no eMMC (-drive if=sd) and no -kernel: nothing to start");
            return false;
        }
        if (!gpt_find(s->emmc, "ota", &ota) || blk_pread(s->emmc, ota.start, sizeof(sel) - 1, sel, 0) < 0) {
            warn_report("the eMMC has no GPT with an 'ota' partition: nothing to start");
            return false;
        }
        second = !strncmp(sel, "ota:kernel2", 11);
        if (!gpt_find(s->emmc, second ? "kernel2" : "kernel", &kernel) ||
            !gpt_find(s->emmc, second ? "rootfs2" : "rootfs", &root)) {
            warn_report("the eMMC lacks the kernel or root partitions the 'ota' partition names");
            return false;
        }
        len = kernel.len;
        img = g_malloc(len);
        if (blk_pread(s->emmc, kernel.start, len, img, 0) < 0 || !(ep = load_uimage_buf(img, len, "eMMC kernel"))) {
            return false;
        }
        tmpl = spl_cmdline(s->emmc, root.number);
        if (!tmpl) {
            tmpl = g_strdup_printf(DEFAULT_CMDLINE, root.number);
        }
    }
    line = ms->kernel_cmdline && *ms->kernel_cmdline ? g_strdup(ms->kernel_cmdline) : fill_cmdline(s, tmpl);
    info_report("creator5: Linux at %#x, command line: %s", ep, line);

    /* argv[0] (empty), argv[1] (the whole line), then the vector */
    argv[0] = cpu_to_le32(0x80000000u | at);
    address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, "", 1);
    at += 4;
    argv[1] = cpu_to_le32(0x80000000u | at);
    address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, line, strlen(line) + 1);
    at = ROUND_UP(at + strlen(line) + 1, 4);
    address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, argv, sizeof(argv));

    env->active_tc.gpr[4] = 2;
    env->active_tc.gpr[5] = (int32_t)(0x80000000u | at);
    env->active_tc.gpr[6] = 0;
    env->active_tc.gpr[7] = 0;
    env->CP0_Status &= ~(1 << CP0St_ERL);      /* the SPL runs with it clear */
    cpu_set_pc(CPU(s->cpu[0]), (int32_t)ep);
    return true;
}

static void x2600_init(MachineState *ms)
{
    X2000State *s = X2000_MACHINE(ms);

    x2000_init(ms);
    /*
     * The touch chip (FlashForge's gt9xx_touch.sh: I2C bus 0, interrupt PC07, reset PC08,
     * 800 x 480).  Its driver is a module FlashForge's start-up loads; the device tree has no
     * node for it.
     */
    x2000_gt9xx_init(s, s->i2c[0], 2 * 32 + 7, 800, 480);
    /*
     * PC06 high.  FlashForge's kernel hands its messages to the consoles only while this pin
     * reads high: console_unlock() looks at it (jzgpio_sta_get(2, 6)) on its first five calls
     * and, low, skips every console for good - no console output at all, the early one
     * included, though the kernel runs on.  Seen in the Creator 5's 5.10.186 #6 (console_unlock
     * at 0x80093f20); the pin is presumably a strap or the debug cable's.  Here it is held high,
     * so the console works as on a bench printer.
     */
    qemu_set_irq(s->gpio_in[2 * 32 + 6], 1);
}

static void creator5_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    X2000MachineClass *xc = X2000_MACHINE_CLASS(oc);

    mc->desc = "FlashForge Creator 5 mainboard (Ingenic X2600)";
    mc->init = x2600_init;
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "x2600.ram";
    xc->soc = &x2600_layout;
    xc->boot = x2600_boot;
    xc->console_uart = 0;
    xc->rotate = 270;                           /* the 480 x 800 panel on its side */
}

static const TypeInfo x2600_types[] = {
    {
        .name = MACHINE_TYPE_NAME("creator5"),
        .parent = TYPE_X2000_MACHINE,
        .class_init = creator5_class_init,
    },
};

DEFINE_TYPES(x2600_types)
