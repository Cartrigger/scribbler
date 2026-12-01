/*
 * Small parts on a filament unit's pins (unit_bus.h): an I2C bus and slaves on it, an SPI slave,
 * a WS2812 chain's bits.  The units' programs drive these buses by hand on GPIO pins
 * (units-firmware-rs485.md 1.2, units-firmware-can.md 1.2), so they are followed here edge by
 * edge: the board hands over the master's pin levels each time one changes and puts back on the
 * data pin what the slave drives.
 *
 * I2C: a start is SDA falling while SCL is high, a stop SDA rising while SCL is high; a bit is
 * taken when SCL rises; the slave changes SDA only while SCL is low (after a falling edge): its
 * acknowledge after each byte it receives, its data bits when it is read.
 * SPI: chip select low; the master's bit taken when SCK rises, the slave's next bit put out when
 * it falls (modes 0 and 3 alike), the first at the select.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef UNIT_BUS_TEST
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#else
#include "qemu/osdep.h"
#endif
#include "unit_bus.h"

enum { I2C_IDLE, I2C_ADDR, I2C_WRITE, I2C_ACK_SLAVE, I2C_READ, I2C_ACK_MASTER };

void unit_i2c_add(UnitI2c *b, UnitI2cDev *d)
{
    if (b->ndev < UNIT_I2C_DEVS) {
        b->dev[b->ndev++] = d;
    }
    b->scl = b->sda = b->out = 1;
}

static void i2c_load(UnitI2c *b)
{
    b->shift = b->cur && b->cur->read ? b->cur->read(b->cur->opaque) : 0xff;
    b->bits = 0;
    b->out = b->shift >> 7 & 1;
    b->state = I2C_READ;
}

int unit_i2c_pins(UnitI2c *b, int scl, int sda)
{
    int was_scl = b->scl, was_sda = b->sda;
    int bus;

    scl = scl != 0;
    sda = sda != 0;
    b->scl = scl;
    b->sda = sda;
    bus = sda && b->out;
    if (was_scl && scl && was_sda != sda) {
        if (!sda) {                             /* a start, or a repeated one */
            b->state = I2C_ADDR;
            b->bits = 0;
            b->shift = 0;
            b->out = 1;
            b->starts++;
        } else {                                /* a stop */
            if (b->cur && b->cur->stop) {
                b->cur->stop(b->cur->opaque);
            }
            b->cur = NULL;
            b->state = I2C_IDLE;
            b->out = 1;
        }
        return b->out;
    }
    if (!was_scl && scl) {                      /* SCL rises: a bit is taken */
        switch (b->state) {
        case I2C_ADDR:
        case I2C_WRITE:
            b->shift = b->shift << 1 | bus;
            b->bits++;
            break;
        case I2C_READ:
            b->bits++;
            break;
        case I2C_ACK_MASTER:
            b->acked = !sda;
            break;
        }
    } else if (was_scl && !scl) {               /* SCL falls: the slave may change SDA */
        switch (b->state) {
        case I2C_ADDR:
        case I2C_WRITE:
            if (b->bits == 8) {
                bool ack = false;
                int i;

                if (b->state == I2C_ADDR) {
                    if (b->cur && b->cur->stop) {
                        b->cur->stop(b->cur->opaque);   /* (a repeated start ends what went before) */
                    }
                    b->cur = NULL;
                    for (i = 0; i < b->ndev; i++) {
                        if (b->dev[i]->addr == b->shift >> 1) {
                            b->cur = b->dev[i];
                        }
                    }
                    b->reading = b->shift & 1;
                    ack = b->cur && (!b->cur->start || b->cur->start(b->cur->opaque, b->reading));
                    if (!ack) {
                        b->cur = NULL;
                    }
                } else {
                    ack = b->cur && b->cur->write && b->cur->write(b->cur->opaque, b->shift);
                    b->bytes++;
                }
                b->out = ack ? 0 : 1;
                b->state = ack ? I2C_ACK_SLAVE : I2C_IDLE;
            }
            break;
        case I2C_ACK_SLAVE:
            if (b->reading) {
                i2c_load(b);
            } else {
                b->state = I2C_WRITE;
                b->bits = 0;
                b->shift = 0;
                b->out = 1;
            }
            break;
        case I2C_READ:
            if (b->bits >= 8) {
                b->out = 1;                     /* let go: the master acknowledges */
                b->state = I2C_ACK_MASTER;
                b->bytes++;
            } else {
                b->out = b->shift >> (7 - b->bits) & 1;
            }
            break;
        case I2C_ACK_MASTER:
            if (b->acked) {
                i2c_load(b);
            } else {
                b->out = 1;
                b->state = I2C_IDLE;
            }
            break;
        }
    }
    return b->out;
}

/* ---- EEPROM ---- */

static bool eeprom_start(void *opaque, bool read)
{
    UnitEeprom *e = opaque;

    if (!read) {
        e->got = 0;
    }
    return true;
}

static bool eeprom_write(void *opaque, uint8_t byte)
{
    UnitEeprom *e = opaque;

    if (e->got < e->addr_bytes) {
        e->at = (e->got ? e->at << 8 : 0) | byte;
        e->got++;
        return true;
    }
    e->mem[e->at % e->size] = byte;
    e->at = (e->at + 1) % e->size;
    e->dirty = true;
    return true;
}

static uint8_t eeprom_read(void *opaque)
{
    UnitEeprom *e = opaque;
    uint8_t v = e->mem[e->at % e->size];

    e->at = (e->at + 1) % e->size;
    return v;
}

void unit_eeprom_init(UnitEeprom *e, uint8_t addr, uint8_t *mem, uint32_t size)
{
    memset(e, 0, sizeof(*e));
    e->dev.addr = addr;
    e->dev.opaque = e;
    e->dev.start = eeprom_start;
    e->dev.write = eeprom_write;
    e->dev.read = eeprom_read;
    e->mem = mem;
    e->size = size;
    e->addr_bytes = size > 2048 ? 2 : 1;
}

/* ---- AHT20 / AHT30 ---- */

static uint8_t aht_crc(const uint8_t *p, int n)
{
    uint8_t c = 0xff;
    int i, k;

    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++) {
            c = c & 0x80 ? (uint8_t)(c << 1) ^ 0x31 : (uint8_t)(c << 1);
        }
    }
    return c;
}

static void aht_measure(UnitAht *a)
{
    uint32_t h = a->rh / 100.0 * (1 << 20), t = (a->celsius + 50) / 200.0 * (1 << 20);

    h = h > 0xfffff ? 0xfffff : h;
    t = t > 0xfffff ? 0xfffff : t;
    a->out[0] = 0x1c;                           /* not busy, calibrated */
    a->out[1] = h >> 12;
    a->out[2] = h >> 4;
    a->out[3] = (h & 15) << 4 | t >> 16;
    a->out[4] = t >> 8;
    a->out[5] = t;
    a->out[6] = aht_crc(a->out, 6);
}

static bool aht_start(void *opaque, bool read)
{
    UnitAht *a = opaque;

    if (read) {
        a->at = 0;
    } else {
        a->got = 0;
    }
    return true;
}

static bool aht_write(void *opaque, uint8_t byte)
{
    UnitAht *a = opaque;

    if (a->got < 3) {
        a->cmd[a->got++] = byte;
    }
    if (a->got == 1 && byte == 0x71) {
        a->out[0] = 0x1c;                       /* the status alone */
    }
    if (a->got == 3 && a->cmd[0] == 0xac) {
        aht_measure(a);                         /* (done at once: the programs wait 80 to 200 ms anyway) */
    }
    return true;
}

static uint8_t aht_read(void *opaque)
{
    UnitAht *a = opaque;

    return a->at < 7 ? a->out[a->at++] : 0xff;
}

void unit_aht_init(UnitAht *a, double rh, double celsius)
{
    memset(a, 0, sizeof(*a));
    a->dev.addr = 0x38;
    a->dev.opaque = a;
    a->dev.start = aht_start;
    a->dev.write = aht_write;
    a->dev.read = aht_read;
    a->rh = rh;
    a->celsius = celsius;
    aht_measure(a);
}

/* ---- SPI ---- */

int unit_spi_pins(UnitSpi *s, int cs, int sck, int mosi)
{
    int was_cs = s->cs, was_sck = s->sck;

    cs = cs != 0;
    sck = sck != 0;
    s->cs = cs;
    s->sck = sck;
    if (was_cs && !cs) {
        s->on = true;
        s->bits = 0;
        s->in = 0;
        s->fetch = false;
        if (s->select) {
            s->select(s->opaque, true);
        }
        s->outb = s->next ? s->next(s->opaque) : 0xff;
        s->miso = s->outb >> 7 & 1;
    } else if (!was_cs && cs) {
        s->on = false;
        if (s->select) {
            s->select(s->opaque, false);
        }
        s->miso = 1;
    } else if (s->on && !was_sck && sck) {
        s->in = s->in << 1 | (mosi != 0);
        if (++s->bits == 8) {
            if (s->got) {
                s->got(s->opaque, s->in);
            }
            s->bits = 0;
            s->in = 0;
            s->fetch = true;                    /* the next byte is asked for when its first bit must go out */
        }
    } else if (s->on && was_sck && !sck) {
        if (s->fetch) {
            s->fetch = false;
            s->outb = s->next ? s->next(s->opaque) : 0xff;
        }
        s->miso = s->outb >> (7 - s->bits) & 1;
    }
    return s->miso;
}

/* ---- DC motor ---- */

double unit_dc_motor_step(UnitDcMotor *m, double duty_a, double duty_b, bool blocked, double dt)
{
    double drive = duty_a > 0 && duty_b > 0 ? 0 : duty_a - duty_b;     /* both on: braked */
    double k = m->tau > 0 ? dt / (m->tau + dt) : 1;
    double want = blocked ? 0 : drive * m->full_speed;
    double amps = (drive < 0 ? -drive : drive) * (blocked ? m->stall_v : m->free_v);

    m->speed += (want - m->speed) * k;
    m->sense += (amps - m->sense) * k;
    if (!drive && m->speed > -0.01 && m->speed < 0.01) {
        m->speed = 0;
    }
    return m->speed * dt;
}

/* ---- WS2812 ---- */

int ws2812_decode(const uint16_t *width, int n, unsigned threshold, uint32_t *rgb, int max)
{
    int i, k;

    for (i = 0; i < max && (i + 1) * 24 <= n; i++) {
        uint32_t grb = 0;

        for (k = 0; k < 24; k++) {
            grb = grb << 1 | (width[i * 24 + k] > threshold);
        }
        rgb[i] = (grb >> 8 & 0xff) << 16 | (grb >> 16 & 0xff) << 8 | (grb & 0xff);
    }
    return i;
}

#ifdef UNIT_BUS_TEST

static int failed;

static void expect(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "ok    " : "FAILED", what);
    failed += !ok;
}

/* the master, by hand on the pins as the units' programs do it */
static UnitI2c bus;
static int sda_master = 1, scl_master = 1;

static int line(void)
{
    return sda_master && bus.out;
}

static void pins(int scl, int sda)
{
    scl_master = scl;
    sda_master = sda;
    unit_i2c_pins(&bus, scl, sda);
}

static void m_start(void)
{
    pins(1, 1);
    pins(1, 0);
    pins(0, 0);
}

static void m_stop(void)
{
    pins(0, 0);
    pins(1, 0);
    pins(1, 1);
}

/* a byte out; true: acknowledged */
static bool m_write(uint8_t v)
{
    int i, ack;

    for (i = 7; i >= 0; i--) {
        pins(0, v >> i & 1);
        pins(1, v >> i & 1);
        pins(0, v >> i & 1);
    }
    pins(0, 1);
    pins(1, 1);
    ack = !line();
    pins(0, 1);
    return ack;
}

static uint8_t m_read(bool ack)
{
    uint8_t v = 0;
    int i;

    pins(0, 1);
    for (i = 0; i < 8; i++) {
        pins(1, 1);
        v = v << 1 | line();
        pins(0, 1);
    }
    pins(0, !ack);
    pins(1, !ack);
    pins(0, !ack);
    pins(0, 1);
    return v;
}

static UnitSpi spi;
static uint8_t spi_got[8], spi_ngot, spi_next;

static uint8_t spi_next_byte(void *o)
{
    return 0xa0 + spi_next++;
}

static void spi_got_byte(void *o, uint8_t b)
{
    spi_got[spi_ngot++ % 8] = b;
}

static uint8_t spi_xfer(int mode, uint8_t out)
{
    uint8_t in = 0;
    int i, miso = spi.miso;

    for (i = 7; i >= 0; i--) {
        if (mode == 3) {
            miso = unit_spi_pins(&spi, 0, 0, out >> i & 1);
        }
        in = in << 1 | miso;
        miso = unit_spi_pins(&spi, 0, 1, out >> i & 1);
        if (mode == 0) {
            miso = unit_spi_pins(&spi, 0, 0, out >> i & 1);
        }
    }
    return in;
}

int main(void)
{
    static uint8_t mem[256];
    UnitEeprom ee;
    UnitAht aht;
    uint8_t d[6];
    uint16_t w[48];
    uint32_t rgb[2];
    int i;

    unit_eeprom_init(&ee, 0x50, mem, sizeof(mem));
    unit_aht_init(&aht, 40.0, 25.0);
    unit_i2c_add(&bus, &ee.dev);
    unit_i2c_add(&bus, &aht.dev);

    /* EEPROM: write 3 bytes at 0x80, read them back with a repeated start */
    m_start();
    expect("eeprom: addressed for writing", m_write(0xa0));
    expect("eeprom: address byte", m_write(0x80));
    expect("eeprom: data", m_write(0x11) && m_write(0x22) && m_write(0x33));
    m_stop();
    expect("eeprom: kept", mem[0x80] == 0x11 && mem[0x82] == 0x33 && ee.dirty);
    m_start();
    m_write(0xa0);
    m_write(0x81);
    m_start();
    expect("eeprom: addressed for reading", m_write(0xa1));
    d[0] = m_read(true);
    d[1] = m_read(false);
    m_stop();
    expect("eeprom: read back", d[0] == 0x22 && d[1] == 0x33);
    m_start();
    expect("nobody at 0x51", !m_write(0xa2));
    m_stop();

    /* AHT: ac 33 00, then six bytes */
    m_start();
    expect("aht: measure", m_write(0x70) && m_write(0xac) && m_write(0x33) && m_write(0x00));
    m_stop();
    m_start();
    m_write(0x71);
    for (i = 0; i < 6; i++) {
        d[i] = m_read(i < 5);
    }
    m_stop();
    {
        uint32_t h = (uint32_t)d[1] << 12 | d[2] << 4 | d[3] >> 4, t = (uint32_t)(d[3] & 15) << 16 | d[4] << 8 | d[5];
        double rh = h * 100.0 / (1 << 20), c = t * 200.0 / (1 << 20) - 50;

        expect("aht: status, 40 %, 25 C", d[0] == 0x1c && rh > 39.9 && rh < 40.1 && c > 24.9 && c < 25.1);
    }

    /* SPI, mode 3 then mode 0 */
    spi.opaque = NULL;
    spi.next = spi_next_byte;
    spi.got = spi_got_byte;
    spi.cs = spi.sck = 1;
    unit_spi_pins(&spi, 1, 1, 1);
    unit_spi_pins(&spi, 0, 1, 1);
    d[0] = spi_xfer(3, 0x30);
    d[1] = spi_xfer(3, 0x7e);
    unit_spi_pins(&spi, 1, 1, 1);
    expect("spi mode 3: both ways", d[0] == 0xa0 && d[1] == 0xa1 && spi_got[0] == 0x30 && spi_got[1] == 0x7e);
    unit_spi_pins(&spi, 1, 0, 1);
    unit_spi_pins(&spi, 0, 0, 1);
    d[0] = spi_xfer(0, 0x5a);
    unit_spi_pins(&spi, 1, 0, 1);
    expect("spi mode 0: both ways", d[0] == 0xa2 && spi_got[2] == 0x5a);

    /* lights: red, then blue (green first in the stream) */
    for (i = 0; i < 48; i++) {
        uint32_t grb = i < 24 ? 0x00ff00 : 0x0000ff;

        w[i] = grb >> (23 - i % 24) & 1 ? 100 : 50;
    }
    expect("ws2812: two lights", ws2812_decode(w, 48, 75, rgb, 2) == 2 && rgb[0] == 0xff0000 && rgb[1] == 0x0000ff);

    {
        UnitDcMotor m = { .full_speed = 50, .tau = 0.02, .free_v = 0.3, .stall_v = 2.0 };
        double mm = 0;

        for (i = 0; i < 1000; i++) {
            mm += unit_dc_motor_step(&m, 0.5, 0, false, 0.001);
        }
        expect("dc motor: half duty, a second: about 25 mm, 0.15 V", mm > 24 && mm < 25.1 && m.sense > 0.14 && m.sense < 0.16);
        for (i = 0; i < 200; i++) {
            unit_dc_motor_step(&m, 0, 1, true, 0.001);
        }
        expect("dc motor: the other way against a stop: still, 2 V", m.speed > -0.1 && m.speed < 0.1 && m.sense > 1.9);
    }
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}
#endif
