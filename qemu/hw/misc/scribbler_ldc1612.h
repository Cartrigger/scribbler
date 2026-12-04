/*
 * TI LDC1612: a two-channel inductance-to-digital converter on I2C, the chip of the BTT Eddy
 * family and of Cartographer (an LC tank on a flat coil over the bed: the nearer the metal,
 * the more its eddy currents take of the coil's inductance and the higher the tank's
 * frequency).  Written from the datasheet (SNOSCZ5); only channel 0 converts here, as the
 * probes use it.  Plain C, nothing of QEMU: the board gives it the coil's distance to the bed
 * and the time, and the I2C bytes.
 *
 * Registers (16 bits, most significant byte first on the bus; the address 0x2a with ADDR low):
 *   0x00 DATA0_MSB  bits 15-12 errors: under-range, over-range, watchdog, amplitude; 11-0 the
 *                   conversion's bits 27-16.  Reading it holds DATA0_LSB until that is read
 *   0x01 DATA0_LSB  bits 15-0
 *   0x08 RCOUNT0    reference periods counted, x16 (0x0080 at reset)
 *   0x10 SETTLECOUNT0, 0x14 CLOCK_DIVIDERS0 (bits 15-12 FIN_DIVIDER, 9-0 FREF_DIVIDER)
 *   0x18 STATUS     bit 6 DRDY (a conversion is ready), 3 UNREADCONV0; reading it clears them
 *                   and lets INTB go high again
 *   0x19 ERROR_CONFIG, 0x1b MUX_CONFIG: kept
 *   0x1a CONFIG     bit 13 SLEEP_MODE_EN (set at reset: no conversions), 9 REF_CLK_SRC
 *                   (1: the CLKIN pin's clock; 0: the 43.4 MHz inside), 7 INTB_DIS
 *   0x1c RESET_DEV  bit 15: back to the reset state
 *   0x1e DRIVE_CURRENT0  bits 15-11 IDRIVE0 as written; 10-6 INIT_IDRIVE0, the current the
 *                   chip found itself (Klipper's LDC_CALIBRATE_DRIVE_CURRENT reads it)
 *   0x7e 0x5449 ("TI"), 0x7f 0x3055: the ids Klipper checks
 * A conversion: DATA = f_sensor / FIN_DIVIDER * 2^28 / f_ref, every (RCOUNT*16 + SETTLECOUNT*16
 * + 4) reference periods (the datasheet's conversion and settling times; switching time left
 * out with one channel).
 *
 * The coil (the settings): f = f_far / sqrt(1 - k0 * exp(-d / d0)) - the tank's inductance less a
 * share k0 * exp(-d/d0) taken by the target at distance d (mm, coil to bed); f_far is the coil
 * far from any metal, k0 the share at contact (the target's conductivity and the coil's size),
 * d0 how fast it falls off (about a sixth of the coil's diameter).  The defaults (3.0 MHz,
 * 0.12, 2.5 mm) put a 15 mm coil 2 mm over a steel sheet at ~3.08 MHz, ~35 kHz a millimetre.
 * Noise: normal, noise_hz standard deviation (20 Hz: ~0.6 um there), from a seeded sequence.
 * Temperature: tc ppm per degree from 25 C (0 by default).
 *
 * Stand-alone test: cc -DLDC1612_TEST -x c -o t scribbler_ldc1612.h -lm && ./t
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_LDC1612_H
#define SCRIBBLER_LDC1612_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

#define LDC_DATA0_MSB       0x00
#define LDC_DATA0_LSB       0x01
#define LDC_RCOUNT0         0x08
#define LDC_SETTLECOUNT0    0x10
#define LDC_CLOCK_DIVIDERS0 0x14
#define LDC_STATUS          0x18
#define LDC_ERROR_CONFIG    0x19
#define LDC_CONFIG          0x1a
#define LDC_MUX_CONFIG      0x1b
#define LDC_RESET_DEV       0x1c
#define LDC_DRIVE_CURRENT0  0x1e
#define LDC_MANUFACTURER_ID 0x7e
#define LDC_DEVICE_ID       0x7f
#define LDC_DRDY            (1 << 6)
#define LDC_UNREADCONV0     (1 << 3)

typedef struct Ldc1612 {
    /* the board's settings */
    double clkin;                   /* Hz on CLKIN (BTT Eddy: 12 MHz) */
    double f_far, k0, d0;           /* the coil and target: see above */
    double noise_hz, tc_ppm;
    uint32_t seed;
    /* the chip */
    uint16_t reg[0x80];
    uint16_t lsb_held;              /* DATA0_LSB as it was when DATA0_MSB was read */
    uint8_t ptr;                    /* the register pointer */
    int nbyte;                      /* bytes of this I2C transfer so far */
    bool reading;
    uint16_t incoming, outgoing;    /* the register being written, being read */
    uint32_t count;                 /* conversions made (the noise's place in its sequence) */
    double next_s;                  /* when the next conversion is done, s; < 0: not converting */
} Ldc1612;

static inline void ldc_reset(Ldc1612 *c)
{
    memset(c->reg, 0, sizeof(c->reg));
    c->reg[LDC_RCOUNT0] = 0x0080;
    c->reg[LDC_CONFIG] = 0x2801;
    c->reg[LDC_MUX_CONFIG] = 0x020f;
    c->reg[LDC_MANUFACTURER_ID] = 0x5449;
    c->reg[LDC_DEVICE_ID] = 0x3055;
    c->lsb_held = 0;
    c->ptr = 0;
    c->nbyte = 0;
    c->next_s = -1;
}

static inline void ldc_init(Ldc1612 *c)
{
    memset(c, 0, sizeof(*c));
    c->clkin = 12e6;
    c->f_far = 3.0e6;
    c->k0 = 0.12;
    c->d0 = 2.5;
    c->noise_hz = 20;
    c->seed = 1;
    ldc_reset(c);
}

/* the tank's frequency with the coil d mm over the bed (at temp C) */
static inline double ldc_freq(const Ldc1612 *c, double d, double temp)
{
    double share = c->k0 * exp(-(d > 0 ? d : 0) / c->d0);

    return c->f_far / sqrt(1 - share) * (1 + c->tc_ppm * 1e-6 * (temp - 25));
}

static inline double ldc_fref(const Ldc1612 *c)
{
    unsigned div = c->reg[LDC_CLOCK_DIVIDERS0] & 0x3ff;

    return (c->reg[LDC_CONFIG] & (1 << 9) ? c->clkin : 43.4e6) / (div ? div : 1);
}

/* seconds a conversion takes */
static inline double ldc_period(const Ldc1612 *c)
{
    return (c->reg[LDC_RCOUNT0] * 16.0 + c->reg[LDC_SETTLECOUNT0] * 16.0 + 4) / ldc_fref(c);
}

static inline bool ldc_converting(const Ldc1612 *c)
{
    return !(c->reg[LDC_CONFIG] & (1 << 13));
}

/* a normal number from the chip's sequence */
static inline double ldc_gauss(uint32_t seed, uint32_t n)
{
    uint64_t x = (uint64_t)seed * 0x9e3779b97f4a7c15ull ^ (uint64_t)n * 0xbf58476d1ce4e5b9ull, y;
    double u, v;

    x ^= x >> 31; x *= 0x94d049bb133111ebull; x ^= x >> 29;
    y = x * 0xd6e8feb86659fd93ull; y ^= y >> 32; y *= 0xd6e8feb86659fd93ull; y ^= y >> 32;
    u = ((x >> 11) + 0.5) / 9007199254740992.0;
    v = ((y >> 11) + 0.5) / 9007199254740992.0;
    return sqrt(-2 * log(u)) * cos(2 * 3.14159265358979323846 * v);
}

/* a conversion done with the coil d mm over the bed: DATA0 and STATUS as the chip sets them */
static inline void ldc_convert(Ldc1612 *c, double d, double temp)
{
    unsigned fin_div = c->reg[LDC_CLOCK_DIVIDERS0] >> 12;
    double f = ldc_freq(c, d, temp) + c->noise_hz * ldc_gauss(c->seed, c->count++);
    double code = f / (fin_div ? fin_div : 1) * 268435456.0 / ldc_fref(c);
    uint32_t data;
    uint16_t err = 0;

    if (code >= 268435455.0) {
        data = 0x0fffffff;
        err = 1 << 12;                          /* over-range */
    } else {
        data = code > 0 ? (uint32_t)(code + 0.5) : 0;
    }
    c->reg[LDC_DATA0_MSB] = err | (data >> 16 & 0x0fff);
    c->reg[LDC_DATA0_LSB] = data & 0xffff;
    c->reg[LDC_STATUS] |= LDC_DRDY | LDC_UNREADCONV0;
}

/* is INTB low (a conversion waits and the pin is not switched off)? */
static inline bool ldc_intb_low(const Ldc1612 *c)
{
    return (c->reg[LDC_STATUS] & LDC_DRDY) && !(c->reg[LDC_CONFIG] & (1 << 7));
}

/* the time has come to `now` s, the coil d mm over the bed: conversions done meanwhile (the last one counts) */
static inline int ldc_advance(Ldc1612 *c, double now, double d, double temp)
{
    int n = 0;

    if (!ldc_converting(c)) {
        c->next_s = -1;
        return 0;
    }
    if (c->next_s < 0) {
        c->next_s = now + ldc_period(c);
        return 0;
    }
    while (now >= c->next_s) {
        c->next_s += ldc_period(c);
        n++;
    }
    if (n) {
        ldc_convert(c, d, temp);
    }
    return n;
}

static inline void ldc_write_reg(Ldc1612 *c, uint8_t r, uint16_t v)
{
    if (r >= 0x80 || r == LDC_DATA0_MSB || r == LDC_DATA0_LSB || r == LDC_STATUS || r >= LDC_MANUFACTURER_ID) {
        return;                                 /* read only */
    }
    if (r == LDC_RESET_DEV) {
        if (v & 0x8000) {
            ldc_reset(c);
        }
        return;
    }
    if (r == LDC_DRIVE_CURRENT0) {
        /* the initial drive current the chip found: about what the coil wants for 1.2-1.8 V */
        v = (v & 0xf800) | 15 << 6;
    }
    if (r == LDC_CONFIG && (c->reg[LDC_CONFIG] & (1 << 13)) && !(v & (1 << 13))) {
        c->next_s = -1;                         /* out of sleep: conversions start from now */
    }
    c->reg[r] = v;
}

static inline uint16_t ldc_read_reg(Ldc1612 *c, uint8_t r)
{
    uint16_t v;

    if (r >= 0x80) {
        return 0;
    }
    if (r == LDC_DATA0_LSB) {
        c->reg[LDC_STATUS] &= ~LDC_UNREADCONV0;
        return c->lsb_held;
    }
    v = c->reg[r];
    if (r == LDC_DATA0_MSB) {
        c->lsb_held = c->reg[LDC_DATA0_LSB];
    } else if (r == LDC_STATUS) {
        c->reg[LDC_STATUS] &= ~(LDC_DRDY | 0xff00);
    }
    return v;
}

/* ---- the bus: a transfer begins (true: the address is ours), bytes go and come, it ends ---- */
static inline bool ldc_i2c_start(Ldc1612 *c, uint8_t address7, bool read, uint8_t own)
{
    if (address7 != own) {
        return false;
    }
    c->reading = read;
    c->nbyte = 0;
    return true;
}

static inline void ldc_i2c_write(Ldc1612 *c, uint8_t b)
{
    if (c->nbyte == 0) {
        c->ptr = b;
    } else if (c->nbyte % 2 == 1) {
        c->incoming = b << 8;
    } else {
        ldc_write_reg(c, c->ptr, c->incoming | b);
        c->ptr++;                               /* (the pointer counts on over several registers) */
    }
    c->nbyte++;
}

static inline uint8_t ldc_i2c_read(Ldc1612 *c)
{
    uint8_t b;

    if (c->nbyte % 2 == 0) {
        c->outgoing = ldc_read_reg(c, c->ptr);
        b = c->outgoing >> 8;
    } else {
        b = c->outgoing & 0xff;
        c->ptr++;
    }
    c->nbyte++;
    return b;
}

#ifdef LDC1612_TEST
#include <stdio.h>
static int failed, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { failed++; printf("FAILED "); } else printf("ok     "); printf(__VA_ARGS__); printf("\n"); } while (0)

static uint16_t rd(Ldc1612 *c, uint8_t r)
{
    uint16_t v;

    ldc_i2c_start(c, 0x2a, false, 0x2a);
    ldc_i2c_write(c, r);
    ldc_i2c_start(c, 0x2a, true, 0x2a);
    v = ldc_i2c_read(c) << 8;
    return v | ldc_i2c_read(c);
}

static void wr(Ldc1612 *c, uint8_t r, uint16_t v)
{
    ldc_i2c_start(c, 0x2a, false, 0x2a);
    ldc_i2c_write(c, r);
    ldc_i2c_write(c, v >> 8);
    ldc_i2c_write(c, v & 0xff);
}

int main(void)
{
    Ldc1612 c;
    double t = 0, f2, f6, prev = 1e12, freq_conv;
    uint32_t data;
    int i, n = 0;
    bool mono = true;

    ldc_init(&c);
    CHECK(rd(&c, LDC_MANUFACTURER_ID) == 0x5449 && rd(&c, LDC_DEVICE_ID) == 0x3055, "ids 5449 / 3055 (Klipper's check)");
    CHECK(!ldc_i2c_start(&c, 0x2b, false, 0x2a), "another address is not answered");
    /* Klipper's ldc1612.py set-up at 12 MHz, 250 samples a second */
    wr(&c, LDC_RCOUNT0, (uint16_t)(12e6 / (16 * 250) + .5));
    wr(&c, LDC_SETTLECOUNT0, (uint16_t)(0.000100 * 12e6 / 16 + .5));
    wr(&c, LDC_CLOCK_DIVIDERS0, (1 << 12) | 1);
    wr(&c, LDC_ERROR_CONFIG, (0x1f << 11) | 1);
    wr(&c, LDC_MUX_CONFIG, 0x0208 | 5);
    wr(&c, LDC_DRIVE_CURRENT0, 15 << 11);
    CHECK(rd(&c, LDC_DRIVE_CURRENT0) == (15 << 11 | 15 << 6), "drive current as written, the initial one found: %04x", rd(&c, LDC_DRIVE_CURRENT0));
    CHECK(ldc_advance(&c, 0.1, 2, 25) == 0 && !(rd(&c, LDC_STATUS) & LDC_DRDY), "asleep after reset: no conversions");
    wr(&c, LDC_CONFIG, 0x001 | (1 << 12) | (1 << 10) | (1 << 9));
    CHECK(fabs(ldc_period(&c) - (3000 * 16.0 + 75 * 16 + 4) / 12e6) < 1e-12, "one conversion %.3f ms (about 250 a second)", ldc_period(&c) * 1e3);
    for (t = 0; t < 1.0; t += 0.0005) {
        n += ldc_advance(&c, t, 2, 25);
    }
    CHECK(n >= 240 && n <= 250, "%d conversions in a second", n);
    CHECK(ldc_intb_low(&c), "INTB low while a conversion waits");
    CHECK(rd(&c, LDC_STATUS) & LDC_DRDY, "STATUS says DRDY");
    CHECK(!ldc_intb_low(&c) && !(rd(&c, LDC_STATUS) & LDC_DRDY), "reading STATUS clears DRDY and INTB");
    data = (uint32_t)(rd(&c, LDC_DATA0_MSB) & 0x0fff) << 16 | rd(&c, LDC_DATA0_LSB);
    freq_conv = 12e6 / 268435456.0;
    CHECK(fabs(data * freq_conv - ldc_freq(&c, 2, 25)) < 200, "DATA0 * 12 MHz / 2^28 = %.0f Hz, the tank's %.0f", data * freq_conv, ldc_freq(&c, 2, 25));
    f2 = ldc_freq(&c, 2, 25);
    f6 = ldc_freq(&c, 6, 25);
    for (i = 0; i <= 100; i++) {
        double f = ldc_freq(&c, i * 0.1, 25);

        mono = mono && f < prev;
        prev = f;
    }
    CHECK(mono, "higher the nearer the bed, all the way from 10 mm to contact");
    CHECK(f2 > 3.05e6 && f2 < 3.12e6 && f2 - f6 > 40e3, "2 mm %.0f Hz, 6 mm %.0f Hz: %.1f kHz/mm at 2 mm", f2, f6, (ldc_freq(&c, 1.95, 25) - ldc_freq(&c, 2.05, 25)) / 0.1 / 1e3);
    {
        double sum = 0, sq = 0;
        int k;

        for (k = 0; k < 2000; k++) {
            ldc_convert(&c, 2, 25);
            data = (uint32_t)(c.reg[0] & 0x0fff) << 16 | c.reg[1];
            sum += data * freq_conv;
            sq += data * freq_conv * data * freq_conv;
        }
        sq = sqrt(sq / 2000 - (sum / 2000) * (sum / 2000));
        CHECK(sq > 15 && sq < 25, "noise %.1f Hz (20 asked)", sq);
    }
    wr(&c, LDC_RESET_DEV, 0x8000);
    CHECK(rd(&c, LDC_CONFIG) == 0x2801 && rd(&c, LDC_RCOUNT0) == 0x80, "RESET_DEV: back to the reset state");
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
#endif
#endif
