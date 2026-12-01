/*
 * Small parts on the pins of a filament unit's chip that the unit's program drives by hand
 * (unit_bus.c): an I2C bus with its slaves (EEPROMs, humidity sensors, tag readers), an SPI
 * slave (the odometer's magnetic angle sensor), and the decoding of a WS2812 light chain's bits.
 * Plain C, no QEMU: the boards call them from their pin callbacks; a test of their own:
 *   cc -DUNIT_BUS_TEST -o unitbus unit_bus.c && ./unitbus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_UNIT_BUS_H
#define HW_ARM_UNIT_BUS_H

#include <stdint.h>
#include <stdbool.h>

/* ---- I2C, open drain, the chip the master ---- */

typedef struct UnitI2cDev {
    uint8_t addr;                               /* 7 bits */
    void *opaque;
    bool (*start)(void *opaque, bool read);     /* addressed (again, at a repeated start): true to acknowledge */
    bool (*write)(void *opaque, uint8_t byte);  /* a byte from the master: true to acknowledge */
    uint8_t (*read)(void *opaque);              /* the next byte to the master */
    void (*stop)(void *opaque);
} UnitI2cDev;

#define UNIT_I2C_DEVS   4

typedef struct UnitI2c {
    UnitI2cDev *dev[UNIT_I2C_DEVS];
    int ndev;
    int scl, sda;                               /* the master's levels: 0 low, 1 let go (the bus's pull-up) */
    int state;
    int bits;
    uint8_t shift;
    UnitI2cDev *cur;
    bool reading, acked;
    int out;                                    /* what the slave puts on SDA: 0 low, 1 let go */
    unsigned starts, bytes;                     /* counted, for a board's status */
} UnitI2c;

void unit_i2c_add(UnitI2c *b, UnitI2cDev *d);
/*
 * The master's pins as the chip now drives them (0 low; 1 or -1: high or let go). Returns what
 * the slaves put on SDA: 0 (the board pulls the pin low) or 1 (they let go).
 */
int unit_i2c_pins(UnitI2c *b, int scl, int sda);

/* an I2C EEPROM of the BL24Cxx / 24Cxx kind: a byte address (two for parts above 2 KiB), pages kept in `mem` */
typedef struct UnitEeprom {
    UnitI2cDev dev;
    uint8_t *mem;
    uint32_t size;
    int addr_bytes;
    uint32_t at;
    int got;                                    /* address bytes taken in this write */
    bool dirty;
} UnitEeprom;
void unit_eeprom_init(UnitEeprom *e, uint8_t addr, uint8_t *mem, uint32_t size);

/* an AHT20 / AHT30 humidity and temperature sensor: "ac 33 00" measures, 6 bytes (7 with a CRC) read */
typedef struct UnitAht {
    UnitI2cDev dev;
    double rh, celsius;
    uint8_t out[7];
    int at;
    uint8_t cmd[3];
    int got;
} UnitAht;
void unit_aht_init(UnitAht *a, double rh, double celsius);

/* ---- SPI, the chip the master; modes 0 and 3 (sampled on the rising edge) ---- */

typedef struct UnitSpi {
    void *opaque;
    /* the byte the slave shifts out next (in mode 0 asked once more after the last byte: no side effects) */
    uint8_t (*next)(void *opaque);
    void (*got)(void *opaque, uint8_t byte);    /* a byte from the master */
    void (*select)(void *opaque, bool on);
    int cs, sck;
    bool on, fetch;
    int bits;
    uint8_t in, outb;
    int miso;
} UnitSpi;

/* the master's pins (-1: let go, taken as high); returns the level on MISO */
int unit_spi_pins(UnitSpi *s, int cs, int sck, int mosi);

/*
 * ---- a brushed DC motor behind an H-bridge (AT8236 kind), with a current-sense resistor ----
 * Driven by two PWM inputs: the first's duty turns it one way, the second's the other.  Its
 * speed follows the duty (a time constant of `tau` s); what it moves is the board's business:
 * the board says whether the load lets it turn.  The sense voltage: `free_v` at full duty
 * turning freely, `stall_v` against a stop, in proportion to the duty, with the same lag.
 */
typedef struct UnitDcMotor {
    double full_speed;                          /* mm/s of filament at full duty (the board's gearing) */
    double tau;                                 /* s */
    double free_v, stall_v;                     /* sense voltages at full duty */
    double speed;                               /* now, signed: + the first input's way */
    double sense;                               /* volts, now */
} UnitDcMotor;

/* `dt` seconds pass with these duties (0..1); `blocked`: the load does not let it turn. Returns the mm it moved, signed. */
double unit_dc_motor_step(UnitDcMotor *m, double duty_a, double duty_b, bool blocked, double dt);

/* ---- a WS2812 light chain, from the pulse widths a timer was given (one a bit, green first) ---- */

/* `n` widths; a bit is 1 when its width is above `threshold`.  Lights as 0xRRGGBB; how many there were. */
int ws2812_decode(const uint16_t *width, int n, unsigned threshold, uint32_t *rgb, int max);

#endif
