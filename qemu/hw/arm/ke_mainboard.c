/*
 * Creality's mainboard of the Ender-3 V3 KE (CR4NS200320C13): a GD32F303RET6 that runs
 * Klipper's microcontroller firmware, talking to the Nebula Pad over USART1 (PA2/PA3).
 *
 * usage: qemu-system-arm -M ke-mainboard -kernel <firmware .bin> -serial <the pad's UART1>
 * The firmware is the one in the printer's image, /usr/share/klipper/fw/F005/mcu0_*.bin.
 *
 * That file is the application only, linked at 0x08003000.  The first 12 KiB of the chip's
 * flash hold Creality's boot loader, which is not in the printer's image; what it does when
 * no update is waiting - take the application's stack pointer and entry and start it - is
 * done here by putting those two words where the chip looks for them after reset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/arm/boot.h"
#include "hw/core/loader.h"
#include "hw/arm/machines-qom.h"
#include "system/reset.h"
#include "system/system.h"
#include "gd32f303.h"

#define KE_FLASH        0x08000000
#define KE_APP          0x08003000

#define TYPE_KE_MACHINE MACHINE_TYPE_NAME("ke-mainboard")
OBJECT_DECLARE_SIMPLE_TYPE(KeState, KE_MACHINE)

struct KeState {
    MachineState parent_obj;
    GD32State mcu;
};

static void ke_pin_out(void *opaque, int pin, int level)
{
    qemu_log_mask(LOG_TRACE, "ke: P%c%d %s\n", 'A' + pin / 16, pin % 16,
                  level < 0 ? "released" : level ? "high" : "low");
}

static unsigned ke_adc_read(void *opaque, int channel)
{
    return 2048;
}

static void ke_reset(void *opaque)
{
    gd32_reset(&KE_MACHINE(opaque)->mcu);
}

static void ke_init(MachineState *machine)
{
    KeState *s = KE_MACHINE(machine);

    s->mcu.board = s;
    s->mcu.pin_out = ke_pin_out;
    s->mcu.adc_read = ke_adc_read;
    gd32_init(&s->mcu, OBJECT(machine), serial_hd(0));
    qemu_register_reset(ke_reset, s);
    if (machine->kernel_filename) {
        uint8_t start[8];
        int fd = open(machine->kernel_filename, O_RDONLY | O_BINARY);

        if (fd < 0 || read(fd, start, 8) != 8 ||
            load_image_targphys(machine->kernel_filename, KE_APP, 512 * KiB - (KE_APP - KE_FLASH), &error_fatal) < 0) {
            error_report("ke-mainboard: cannot load the firmware %s", machine->kernel_filename);
            exit(1);
        }
        close(fd);
        rom_add_blob_fixed("ke.start", start, 8, KE_FLASH);
    }
    armv7m_load_kernel(s->mcu.armv7m.cpu, NULL, 0, 0);
}

static void ke_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = { ARM_CPU_TYPE_NAME("cortex-m4"), NULL };

    mc->desc = "Creality Ender-3 V3 KE mainboard (GD32F303)";
    mc->init = ke_init;
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->no_floppy = mc->no_cdrom = mc->no_parallel = 1;
}

static const TypeInfo ke_types[] = {
    {
        .name = TYPE_KE_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(KeState),
        .class_init = ke_class_init,
        .interfaces = arm_machine_interfaces,
    },
};

DEFINE_TYPES(ke_types)
