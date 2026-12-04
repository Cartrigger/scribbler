/*
 * Raspberry Pi RP2040, as far as Klipper's firmware for it (the BTT Eddy's) uses it: see rp2040.c.
 *
 * The chip lives in a GD32State, the holder every chip of printer_boards.c has: its armv7m (here
 * one Cortex-M0+), its address space, `hz`, the board's callbacks (pin_out, adc_read, line_bytes)
 * and the pin state in port[] (gpio0-15 = port A, gpio16-29 = port B, in the E230's layout), so
 * that the board's gd32_set_pin() / gd32_get_pin() / gd32_set_idle() / gd32_pin_pull() work on
 * its pins unchanged.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_RP2040_H
#define HW_ARM_RP2040_H

#include "gd32f303.h"
#include "../misc/scribbler_ldc1612.h"

#define RP2040_HZ           200000000   /* clk_sys as Klipper sets it */
#define RP2040_NGPIO        30
#define RP2040_PIN(gpio)    (gpio)      /* the board's pin number: port A for 0-15, B for 16-29 */

typedef struct Rp2040 Rp2040;
typedef struct Rp2040Usb Rp2040Usb;

/* a device on one of the chip's I2C buses */
typedef struct Rp2040I2cDev {
    uint8_t address;                    /* 7 bits */
    int sda, scl;                       /* the gpios it is wired to */
    void *opaque;
    bool (*start)(void *opaque, bool read);     /* addressed: true = ACK */
    bool (*write)(void *opaque, uint8_t b);     /* a byte for it: true = ACK */
    uint8_t (*read)(void *opaque);
    void (*stop)(void *opaque);
} Rp2040I2cDev;

/*
 * Before printer_boards.c's own code touches the chip: makes the chip in `s` (in place of
 * gd32_init()), chip number `index` of its printer and `tag` (the machine's uid=, 0 if none) -
 * its flash's unique id, and so its USB serial number, is made from the two; its USB port on
 * `usb` (usb_chip_link.h; NULL: nothing plugged in).
 */
Rp2040 *rp2040_init(GD32State *s, Object *owner, const char *name, int index, uint8_t tag, Chardev *usb);
/* the firmware: a .uf2 file (its blocks for the flash), else the flash's image from its start */
void rp2040_load(Rp2040 *r, const char *file);
void rp2040_reset(Rp2040 *r);
/* the flash's unique id as Klipper's USB serial number shows it: 16 hex digits */
void rp2040_serial(Rp2040 *r, char out[17]);

/* the BTT Eddy: an LDC1612 on gpio20 (SDA) / gpio21 (SCL), the coil `gap_mm(opaque)` over the bed, at `temp_c(opaque)` */
void rp2040_ldc1612(Rp2040 *r, Ldc1612 *ldc, double (*gap_mm)(void *opaque), double (*temp_c)(void *opaque), void *opaque);
/* the temperature of the chip itself (its sensor on ADC input 4); without it, 25 C */
void rp2040_chip_temp(Rp2040 *r, double (*temp_c)(void *opaque), void *opaque);

/* rp2040_usb.c */
Rp2040Usb *rp2040_usb_new(GD32State *s, Chardev *usb, qemu_irq irq);
void rp2040_usb_reset(Rp2040Usb *u);
void rp2040_usb_held(Rp2040Usb *u, bool held);      /* the controller in reset (RESETS), or let out */
uint64_t rp2040_usb_dpram_read(Rp2040Usb *u, unsigned addr, unsigned size);
void rp2040_usb_dpram_write(Rp2040Usb *u, unsigned addr, uint64_t val, unsigned size);
uint32_t rp2040_usb_read(Rp2040Usb *u, unsigned reg);
void rp2040_usb_write(Rp2040Usb *u, unsigned reg, uint32_t val, uint32_t mask);
void rp2040_usb_off(Rp2040Usb *u);                  /* BOOTSEL: the firmware's port goes away */

#endif
