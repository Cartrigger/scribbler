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
#include <stdarg.h>
#define G_GNUC_PRINTF(a, b) __attribute__((format(printf, a, b)))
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
                        if ((b->dev[i]->addr & ~b->dev[i]->mask) == ((b->shift >> 1) & ~b->dev[i]->mask)) {
                            b->cur = b->dev[i];
                            b->cur->called = b->shift >> 1;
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
        e->at = (e->got ? e->at << 8 : (uint32_t)(e->dev.called & e->dev.mask) << 8) | byte;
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

void unit_eeprom_blocks(UnitEeprom *e)
{
    e->addr_bytes = 1;
    e->dev.mask = (e->size / 256 - 1) & 7;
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

/* ---- a tag reader (MFRC522 / FM175xx) with a MIFARE Classic card ---- */

enum { RC_COMMAND = 0x01, RC_COMIRQ = 0x04, RC_DIVIRQ = 0x05, RC_ERROR = 0x06, RC_STATUS2 = 0x08, RC_FIFODATA = 0x09,
       RC_FIFOLEVEL = 0x0a, RC_CONTROL = 0x0c, RC_BITFRAMING = 0x0d, RC_EXT = 0x0f, RC_CRCH = 0x21, RC_CRCL = 0x22,
       RC_VERSION = 0x37 };
enum { CARD_IDLE, CARD_READY, CARD_ACTIVE, CARD_HALTED };

void unit_card_init(UnitCard *c, const uint8_t uid[4])
{
    int i;

    memset(c, 0, sizeof(*c));
    memcpy(c->uid, uid, 4);
    memcpy(c->block[0], uid, 4);
    c->block[0][4] = uid[0] ^ uid[1] ^ uid[2] ^ uid[3];
    c->block[0][5] = 0x08;                      /* SAK */
    c->block[0][6] = 0x04;                      /* ATQA */
    c->block[0][7] = 0x00;
    for (i = 3; i < 64; i += 4) {               /* the sector trailers: transport keys, transport access bits */
        static const uint8_t trailer[16] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x07, 0x80, 0x69,
                                             0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
        memcpy(c->block[i], trailer, 16);
    }
}

/* ---- Creality's spool tags ----
 * The two keys are Creality's; they are published with the open tools that read and write CFS
 * tags: DnG-Crafts' "K2-RFID" (https://github.com/DnG-Crafts/K2-RFID, Android app
 * Utils.java createKey() and cipherData(), and its ESP32 sketch) and MakaiView's "cfs-programmer"
 * (https://github.com/MakaiView/cfs-programmer, docs/TAG_FORMAT.md, "u_key" and "d_key").
 * Checked here against the CFS box's own program (cfs0 152), which authenticated cards c0f50010..13
 * with 356e9f493f69, 1b95680eb9b2, cc203b529c73, bdac3929b0a4: the test below.
 * The AES is the plain FIPS-197 one, encryption and decryption of a block with a 128-bit key. */
static const uint8_t tag_uid_key[16] = {       /* "q3bu^t1nqfZ(pf$1": the uid -> the sector's key */
    0x71, 0x33, 0x62, 0x75, 0x5e, 0x74, 0x31, 0x6e, 0x71, 0x66, 0x5a, 0x28, 0x70, 0x66, 0x24, 0x31 };
static const uint8_t tag_data_key[16] = {      /* "H@CFkRnz@KAtBJp2": blocks 4..6 */
    0x48, 0x40, 0x43, 0x46, 0x6b, 0x52, 0x6e, 0x7a, 0x40, 0x4b, 0x41, 0x74, 0x42, 0x4a, 0x70, 0x32 };

static uint8_t aes_sbox[256], aes_inv[256];

static uint8_t aes_xt(uint8_t x)
{
    return (uint8_t)(x << 1) ^ (x & 0x80 ? 0x1b : 0);
}

static uint8_t aes_mul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;

    while (b) {
        if (b & 1) {
            p ^= a;
        }
        a = aes_xt(a);
        b >>= 1;
    }
    return p;
}

static void aes_tables(void)
{
    int i;

    if (aes_sbox[0] == 0x63) {
        return;
    }
    for (i = 0; i < 256; i++) {
        uint8_t inv = 0, s;
        int k;

        for (k = 1; i && k < 256; k++) {                    /* the multiplicative inverse in GF(2^8) */
            if (aes_mul(i, k) == 1) {
                inv = k;
                break;
            }
        }
        s = inv ^ (uint8_t)(inv << 1 | inv >> 7) ^ (uint8_t)(inv << 2 | inv >> 6) ^ (uint8_t)(inv << 3 | inv >> 5)
            ^ (uint8_t)(inv << 4 | inv >> 4) ^ 0x63;
        aes_sbox[i] = s;
        aes_inv[s] = i;
    }
}

static void aes_keys(const uint8_t key[16], uint8_t rk[176])
{
    uint8_t rcon = 1;
    int i;

    aes_tables();
    memcpy(rk, key, 16);
    for (i = 16; i < 176; i += 4) {
        uint8_t t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };

        if (i % 16 == 0) {
            uint8_t a = t[0];

            t[0] = aes_sbox[t[1]] ^ rcon;
            t[1] = aes_sbox[t[2]];
            t[2] = aes_sbox[t[3]];
            t[3] = aes_sbox[a];
            rcon = aes_xt(rcon);
        }
        rk[i] = rk[i - 16] ^ t[0];
        rk[i + 1] = rk[i - 15] ^ t[1];
        rk[i + 2] = rk[i - 14] ^ t[2];
        rk[i + 3] = rk[i - 13] ^ t[3];
    }
}

/* one block in place; the state column by column, as the bytes come */
static void aes_block(const uint8_t key[16], uint8_t b[16], bool decrypt)
{
    uint8_t rk[176], t[16];
    int round, i, c;

    aes_keys(key, rk);
    for (i = 0; i < 16; i++) {
        b[i] ^= rk[decrypt ? 160 + i : i];
    }
    for (round = 1; round <= 10; round++) {
        const uint8_t *k = rk + 16 * (decrypt ? 10 - round : round);

        if (!decrypt) {
            for (i = 0; i < 16; i++) {                      /* SubBytes, ShiftRows */
                t[i] = aes_sbox[b[(i + 4 * (i % 4)) % 16]];
            }
            for (c = 0; c < 16 && round < 10; c += 4) {     /* MixColumns */
                uint8_t a0 = t[c], a1 = t[c + 1], a2 = t[c + 2], a3 = t[c + 3], x = a0 ^ a1 ^ a2 ^ a3;

                t[c] ^= x ^ aes_xt(a0 ^ a1);
                t[c + 1] ^= x ^ aes_xt(a1 ^ a2);
                t[c + 2] ^= x ^ aes_xt(a2 ^ a3);
                t[c + 3] ^= x ^ aes_xt(a3 ^ a0);
            }
            for (i = 0; i < 16; i++) {
                b[i] = t[i] ^ k[i];
            }
        } else {
            for (i = 0; i < 16; i++) {                      /* InvShiftRows, InvSubBytes */
                t[(i + 4 * (i % 4)) % 16] = aes_inv[b[i]];
            }
            for (i = 0; i < 16; i++) {
                t[i] ^= k[i];
            }
            for (c = 0; c < 16 && round < 10; c += 4) {     /* InvMixColumns */
                uint8_t a0 = t[c], a1 = t[c + 1], a2 = t[c + 2], a3 = t[c + 3];

                t[c] = aes_mul(a0, 14) ^ aes_mul(a1, 11) ^ aes_mul(a2, 13) ^ aes_mul(a3, 9);
                t[c + 1] = aes_mul(a0, 9) ^ aes_mul(a1, 14) ^ aes_mul(a2, 11) ^ aes_mul(a3, 13);
                t[c + 2] = aes_mul(a0, 13) ^ aes_mul(a1, 9) ^ aes_mul(a2, 14) ^ aes_mul(a3, 11);
                t[c + 3] = aes_mul(a0, 11) ^ aes_mul(a1, 13) ^ aes_mul(a2, 9) ^ aes_mul(a3, 14);
            }
            memcpy(b, t, 16);
        }
    }
}

void creality_tag_key(const uint8_t uid[4], uint8_t key[6])
{
    uint8_t b[16];
    int i;

    for (i = 0; i < 16; i++) {
        b[i] = uid[i % 4];
    }
    aes_block(tag_uid_key, b, false);
    memcpy(key, b, 6);
}

bool creality_tag_encode(const char *text, uint8_t out[48])
{
    size_t n = strlen(text);
    int i;

    if (n < 40 || n > 48) {
        return false;
    }
    memset(out, '0', 48);
    memcpy(out, text, n);
    for (i = 0; i < 48; i += 16) {
        aes_block(tag_data_key, out + i, false);
    }
    return true;
}

void creality_tag_decode(const uint8_t in[48], char text[48])
{
    int i;

    memcpy(text, in, 48);
    for (i = 0; i < 48; i += 16) {
        aes_block(tag_data_key, (uint8_t *)text + i, true);
    }
}

bool unit_card_creality(UnitCard *c, const uint8_t uid[4], const char *text)
{
    uint8_t key[6], b[48];

    unit_card_init(c, uid);
    if (!creality_tag_encode(text, b)) {
        return false;
    }
    memcpy(c->block[4], b, 16);
    memcpy(c->block[5], b + 16, 16);
    memcpy(c->block[6], b + 32, 16);
    creality_tag_key(uid, key);
    memcpy(c->block[7], key, 6);                        /* key A, the access bits as they were, key B */
    memcpy(c->block[7] + 10, key, 6);
    c->keys = true;
    return true;
}

static void rc_note(UnitReader *r, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void rc_note(UnitReader *r, const char *fmt, ...)
{
    char text[160];
    va_list ap;

    if (!r->note) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    r->note(r->opaque, text);
}

static void rc_reset(UnitReader *r)
{
    memset(r->reg, 0, sizeof(r->reg));
    r->reg[RC_COMMAND] = 0x20;                  /* RcvOff: what a program checks after its soft reset */
    r->reg[RC_COMIRQ] = 0x14;
    r->reg[RC_DIVIRQ] = 0x00;
    r->reg[0x11] = 0x3f;                        /* ModeReg */
    r->reg[0x14] = 0x80;                        /* TxControlReg */
    r->reg[0x15] = 0x00;
    r->reg[0x24] = 0x26;                        /* ModWidthReg */
    r->reg[0x26] = 0x48;                        /* RFCfgReg */
    r->reg[RC_VERSION] = 0x92;
    r->nfifo = 0;
    r->state = CARD_IDLE;
    r->active = NULL;
    r->write_block = r->auth_sector = -1;
}

static void rc_fifo_put(UnitReader *r, const uint8_t *p, int n)
{
    while (n-- > 0 && r->nfifo < (int)sizeof(r->fifo)) {
        r->fifo[r->nfifo++] = *p++;
    }
}

static uint16_t crc_a(const uint8_t *p, int n)
{
    uint16_t c = 0x6363;

    while (n--) {
        uint8_t b = *p++ ^ (uint8_t)c;

        b ^= b << 4;
        c = (c >> 8) ^ ((uint16_t)b << 8) ^ ((uint16_t)b << 3) ^ (b >> 4);
    }
    return c;
}

/* what the card says to the frame in the FIFO (`bits` in its last byte); the answer replaces it */
static void rc_transceive(UnitReader *r)
{
    UnitCard *card = r->card ? r->card(r->opaque) : NULL;
    uint8_t f[64], out[18];
    int n = r->nfifo, k = 0, last_bits = 0;

    memcpy(f, r->fifo, n);
    r->nfifo = 0;
    r->frames++;
    if (!card || card != r->active) {
        if (r->active && r->auth_sector >= 0) {
            rc_note(r, "card %02x%02x%02x%02x left the field", r->active->uid[0], r->active->uid[1], r->active->uid[2], r->active->uid[3]);
        }
        r->active = NULL;
        r->auth_sector = -1;
        r->reg[RC_STATUS2] &= ~0x08;
        if (!card) {
            r->state = CARD_IDLE;
        } else if (r->state == CARD_ACTIVE) {
            r->state = CARD_IDLE;               /* another card came in */
        }
    }
    if (card && r->write_block >= 0 && n == 16) {
        memcpy(card->block[r->write_block], f, 16);
        card->dirty = true;
        r->writes++;
        rc_note(r, "write block %d: %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x", r->write_block,
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
        r->write_block = -1;
        out[k++] = 0x0a;
        last_bits = 4;
    } else if (!card || n < 1) {
        /* nobody answers */
    } else if ((n == 1 && (f[0] == 0x26 || f[0] == 0x52)) && (f[0] == 0x52 || r->state != CARD_HALTED)) {
        out[k++] = 0x04;
        out[k++] = 0x00;
        r->state = CARD_READY;
        r->active = NULL;
        r->auth_sector = -1;
        r->reg[RC_STATUS2] &= ~0x08;
    } else if (n == 2 && f[0] == 0x93 && f[1] == 0x20 && r->state == CARD_READY) {
        memcpy(out, card->uid, 4);
        out[4] = card->uid[0] ^ card->uid[1] ^ card->uid[2] ^ card->uid[3];
        k = 5;
    } else if (n >= 7 && f[0] == 0x93 && f[1] == 0x70 && r->state == CARD_READY && !memcmp(f + 2, card->uid, 4)) {
        out[k++] = 0x08;
        r->state = CARD_ACTIVE;
        r->active = card;
    } else if (n == 2 && f[0] == 0x50 && f[1] == 0x00) {
        r->state = CARD_HALTED;
        r->active = NULL;
        r->auth_sector = -1;
    } else if (n == 2 && f[0] == 0x30 && r->active == card && f[1] < 64) {
        if (r->auth_sector == f[1] / 4) {
            memcpy(out, card->block[f[1]], 16);
            k = 16;
            r->reads++;
            rc_note(r, "read block %d", f[1]);
        }
    } else if (n == 2 && f[0] == 0xa0 && r->active == card && f[1] < 64 && r->auth_sector == f[1] / 4) {
        r->write_block = f[1];
        out[k++] = 0x0a;
        last_bits = 4;
    }
    if (k) {
        rc_fifo_put(r, out, k);
        r->reg[RC_CONTROL] = (r->reg[RC_CONTROL] & ~7) | last_bits;
        r->reg[RC_COMIRQ] |= 0x30;              /* received; idle */
        r->answered++;
    } else {
        r->reg[RC_COMIRQ] |= 0x01;              /* the timer ran out */
    }
}

static void rc_authenticate(UnitReader *r)
{
    UnitCard *card = r->card ? r->card(r->opaque) : NULL;
    const uint8_t *f = r->fifo;

    r->auths++;
    if (r->nfifo >= 12 && card && r->active == card && r->state == CARD_ACTIVE && f[1] < 64 && !memcmp(f + 8, card->uid, 4)
        && (!card->keys || !memcmp(f + 2, card->block[f[1] | 3] + (f[0] == 0x61 ? 10 : 0), 6))) {
        r->auth_sector = f[1] / 4;
        r->reg[RC_STATUS2] |= 0x08;
        rc_note(r, "auth key %c block %d key %02x%02x%02x%02x%02x%02x uid %02x%02x%02x%02x", f[0] == 0x61 ? 'B' : 'A', f[1],
                f[2], f[3], f[4], f[5], f[6], f[7], card->uid[0], card->uid[1], card->uid[2], card->uid[3]);
    } else {
        if (r->nfifo >= 12 && card && r->active == card) {
            rc_note(r, "auth key %c block %d key %02x%02x%02x%02x%02x%02x uid %02x%02x%02x%02x: wrong key", f[0] == 0x61 ? 'B' : 'A',
                    f[1], f[2], f[3], f[4], f[5], f[6], f[7], card->uid[0], card->uid[1], card->uid[2], card->uid[3]);
        }
        r->auth_sector = -1;
        r->reg[RC_STATUS2] &= ~0x08;
        r->reg[RC_COMIRQ] |= 0x01;
    }
    r->nfifo = 0;
    r->reg[RC_COMIRQ] |= 0x10;
}

static void rc_write(UnitReader *r, uint8_t a, uint8_t v)
{
    switch (a) {
    case RC_COMMAND:
        r->reg[a] = v & 0x3f;
        switch (v & 15) {
        case 0x0f:
            rc_reset(r);
            break;
        case 0x0e:
            rc_authenticate(r);
            r->reg[a] &= 0xf0;
            break;
        case 0x03: {
            uint16_t c = crc_a(r->fifo, r->nfifo);

            r->reg[RC_CRCL] = c & 0xff;
            r->reg[RC_CRCH] = c >> 8;
            r->reg[RC_DIVIRQ] |= 0x04;
            r->reg[a] &= 0xf0;
            break;
        }
        }
        break;
    case RC_COMIRQ:
    case RC_DIVIRQ:
        if (v & 0x80) {
            r->reg[a] |= v & 0x7f;
        } else {
            r->reg[a] &= ~v;
        }
        break;
    case RC_FIFODATA:
        rc_fifo_put(r, &v, 1);
        break;
    case RC_FIFOLEVEL:
        if (v & 0x80) {
            r->nfifo = 0;
        }
        break;
    case RC_BITFRAMING:
        r->reg[a] = v & 0x7f;
        if ((v & 0x80) && (r->reg[RC_COMMAND] & 15) == 0x0c) {
            rc_transceive(r);
        }
        break;
    case RC_EXT:
        /* the FM175xx's extended registers: 0x40 | n selects n for a write, 0x80 | n for a read; else the value */
        if ((v & 0xc0) == 0x40 || (v & 0xc0) == 0x80) {
            r->ext_at = v;
        } else if ((r->ext_at & 0xc0) == 0x40) {
            r->ext[r->ext_at & 0x3f] = v;
        }
        break;
    default:
        r->reg[a] = v;
        break;
    }
}

static uint8_t rc_read_reg(UnitReader *r, uint8_t a)
{
    switch (a) {
    case RC_FIFODATA:
        if (r->nfifo) {
            uint8_t v = r->fifo[0];

            memmove(r->fifo, r->fifo + 1, --r->nfifo);
            return v;
        }
        return 0;
    case RC_FIFOLEVEL:
        return r->nfifo;
    case RC_EXT:
        return r->ext[r->ext_at & 0x3f];
    }
    return r->reg[a];
}

static bool rc_start(void *opaque, bool read)
{
    UnitReader *r = opaque;

    if (!read) {
        r->ptr = -1;
    }
    return true;
}

static bool rc_byte_in(void *opaque, uint8_t byte)
{
    UnitReader *r = opaque;

    if (r->ptr < 0) {
        r->ptr = r->at = byte & 0x3f;
    } else {
        rc_write(r, r->at, byte);
    }
    return true;
}

static uint8_t rc_byte_out(void *opaque)
{
    UnitReader *r = opaque;

    return rc_read_reg(r, r->at);
}

void unit_reader_init(UnitReader *r, uint8_t addr)
{
    memset(r, 0, sizeof(*r));
    r->dev.addr = addr;
    r->dev.opaque = r;
    r->dev.start = rc_start;
    r->dev.write = rc_byte_in;
    r->dev.read = rc_byte_out;
    rc_reset(r);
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

static void rc_set(uint8_t reg, uint8_t v)
{
    m_start();
    m_write(0x50);
    m_write(reg);
    m_write(v);
    m_stop();
}

static uint8_t rc_get(uint8_t reg)
{
    uint8_t v;

    m_start();
    m_write(0x50);
    m_write(reg);
    m_stop();
    m_start();
    m_write(0x51);
    v = m_read(false);
    m_stop();
    return v;
}

/* as the CFS box's program does it: Idle, flush, the frame into the FIFO, Transceive, StartSend; the answer's length */
static int rc_frame(const uint8_t *f, int n, int last_bits)
{
    int i;

    rc_set(0x01, 0x00);
    rc_set(0x0a, 0x80);
    for (i = 0; i < n; i++) {
        rc_set(0x09, f[i]);
    }
    rc_set(0x01, 0x0c);
    rc_set(0x0d, 0x80 | last_bits);
    return rc_get(0x0a);
}

static UnitCard test_card;
static bool card_in;
static char last_note[160];

static UnitCard *test_card_now(void *o)
{
    return card_in ? &test_card : NULL;
}

static void test_note(void *o, const char *what)
{
    snprintf(last_note, sizeof(last_note), "%s", what);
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
    {
        static uint8_t big[2048];
        UnitEeprom e16;
        UnitI2c keep = bus;

        memset(&bus, 0, sizeof(bus));
        unit_eeprom_init(&e16, 0x50, big, sizeof(big));
        unit_eeprom_blocks(&e16);
        unit_i2c_add(&bus, &e16.dev);
        m_start();
        expect("24c16: block 7 (0x57) answers", m_write(0xae) && m_write(0xf0) && m_write(0x5a));
        m_stop();
        m_start();
        m_write(0xae);
        m_write(0xf0);
        m_start();
        m_write(0xa1);
        d[0] = m_read(false);
        m_stop();
        expect("24c16: 0x7f0 written and read back", big[0x7f0] == 0x5a && d[0] == 0x5a);
        bus = keep;
    }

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

    /* the tag reader at 0x28 with a card */
    {
        static const uint8_t uid[4] = { 0xde, 0xad, 0xbe, 0xef };
        UnitReader rd;
        uint8_t f[16];

        memset(&bus, 0, sizeof(bus));
        unit_reader_init(&rd, 0x28);
        unit_i2c_add(&bus, &rd.dev);
        unit_card_init(&test_card, uid);
        memcpy(test_card.block[4], "0123456789abcdef", 16);
        rd.card = test_card_now;
        rd.note = test_note;
        rc_set(0x01, 0x0f);
        expect("reader: soft reset leaves Command 0x20", rc_get(0x01) == 0x20);
        f[0] = 0x52;
        expect("reader: no card, no ATQA", rc_frame(f, 1, 7) == 0);
        card_in = true;
        expect("reader: WUPA -> ATQA 04 00", rc_frame(f, 1, 7) == 2 && rc_get(0x09) == 0x04 && rc_get(0x09) == 0x00);
        f[0] = 0x93;
        f[1] = 0x20;
        expect("reader: anticollision -> uid, BCC", rc_frame(f, 2, 0) == 5 && rc_get(0x09) == 0xde && rc_get(0x09) == 0xad
               && rc_get(0x09) == 0xbe && rc_get(0x09) == 0xef && rc_get(0x09) == (0xde ^ 0xad ^ 0xbe ^ 0xef));
        f[1] = 0x70;
        memcpy(f + 2, uid, 4);
        f[6] = 0xde ^ 0xad ^ 0xbe ^ 0xef;
        expect("reader: select -> SAK 08", rc_frame(f, 7, 0) == 1 && rc_get(0x09) == 0x08);
        f[0] = 0x30;
        f[1] = 4;
        expect("reader: no read before authentication", rc_frame(f, 2, 0) == 0);
        {
            static const uint8_t auth[12] = { 0x60, 4, 1, 2, 3, 4, 5, 6, 0xde, 0xad, 0xbe, 0xef };
            int i;

            rc_set(0x01, 0x00);
            rc_set(0x0a, 0x80);
            for (i = 0; i < 12; i++) {
                rc_set(0x09, auth[i]);
            }
            rc_set(0x01, 0x0e);
            rc_set(0x0d, 0x80);
            expect("reader: authenticated (Crypto1On), the key noted", (rc_get(0x08) & 0x08) && strstr(last_note, "key 010203040506"));
        }
        f[0] = 0x30;
        f[1] = 4;
        expect("reader: read block 4", rc_frame(f, 2, 0) == 16 && rc_get(0x09) == '0' && rc_get(0x09) == '1');
        f[0] = 0xa0;
        expect("reader: write: 4-bit ACK", rc_frame(f, 2, 0) == 1 && rc_get(0x09) == 0x0a && (rc_get(0x0c) & 7) == 4);
        memset(f, 0x55, 16);
        expect("reader: written", rc_frame(f, 16, 0) == 1 && test_card.block[4][15] == 0x55 && test_card.dirty);
        card_in = false;
        f[0] = 0x52;
        expect("reader: the card gone", rc_frame(f, 1, 7) == 0 && !(rc_get(0x08) & 0x08));

        /* Creality's tags: AES (FIPS-197 C.1), the keys the box's program used for four cards, a record
         * (its ciphertext from another AES, Python's "cryptography"), and a keyed card in the reader */
        {
            static const uint8_t uids[4][4] = { { 0xc0, 0xf5, 0x00, 0x10 }, { 0xc0, 0xf5, 0x00, 0x11 },
                                                { 0xc0, 0xf5, 0x00, 0x12 }, { 0xc0, 0xf5, 0x00, 0x13 } };
            static const uint8_t keys[4][6] = { { 0x35, 0x6e, 0x9f, 0x49, 0x3f, 0x69 }, { 0x1b, 0x95, 0x68, 0x0e, 0xb9, 0xb2 },
                                                { 0xcc, 0x20, 0x3b, 0x52, 0x9c, 0x73 }, { 0xbd, 0xac, 0x39, 0x29, 0xb0, 0xa4 } };
            static const uint8_t fips_key[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
            static const uint8_t fips_ct[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                                 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
            static const uint8_t rec_ct[16] = { 0x57, 0xf2, 0x5b, 0x78, 0x07, 0x6d, 0x4c, 0x17,      /* block 4 */
                                                0x97, 0xb1, 0xbe, 0x35, 0xca, 0x26, 0x95, 0x40 };
            static const uint8_t rec_ct6[16] = { 0xfa, 0xc8, 0xf0, 0x75, 0x09, 0x29, 0x2d, 0xf9,     /* block 6 */
                                                 0x43, 0xd4, 0xcd, 0xf6, 0x4c, 0xba, 0x06, 0xa1 };
            static const char rec[] = "AB1240276A21010010E539350330000001000000";
            uint8_t b[48], k[6];
            char text[48];
            bool ok = true;
            int i;

            for (i = 0; i < 16; i++) {
                b[i] = i * 0x11;
            }
            aes_block(fips_key, b, false);
            expect("aes: FIPS-197 C.1 encrypts", !memcmp(b, fips_ct, 16));
            aes_block(fips_key, b, true);
            expect("aes: ... and decrypts", b[0] == 0x00 && b[5] == 0x55 && b[15] == 0xff);
            for (i = 0; i < 4; i++) {
                creality_tag_key(uids[i], k);
                ok = ok && !memcmp(k, keys[i], 6);
            }
            expect("tag: the keys of cards c0f50010..13 as the box's program used them", ok);
            expect("tag: a record of 39 or 49 characters refused", !creality_tag_encode("AB124", b)
                   && !creality_tag_encode("AB1240276A21010010E539350330000001000000000000000", b));
            expect("tag: the record encrypted", creality_tag_encode(rec, b) && !memcmp(b, rec_ct, 16) && !memcmp(b + 32, rec_ct6, 16));
            creality_tag_decode(b, text);
            expect("tag: ... and back, '0' after its 40 characters", !memcmp(text, rec, 40) && !memcmp(text + 40, "00000000", 8));

            expect("tag: the card", unit_card_creality(&test_card, uid, rec) && test_card.keys
                   && !memcmp(test_card.block[5], b + 16, 16) && test_card.block[7][6] == 0xff && test_card.block[7][9] == 0x69);
            creality_tag_key(uid, k);
            expect("tag: keys A and B in the trailer", !memcmp(test_card.block[7], k, 6) && !memcmp(test_card.block[7] + 10, k, 6));
            card_in = true;
            f[0] = 0x52;
            rc_frame(f, 1, 7);
            f[0] = 0x93;
            f[1] = 0x70;
            memcpy(f + 2, uid, 4);
            f[6] = 0xde ^ 0xad ^ 0xbe ^ 0xef;
            expect("tag: selected", rc_frame(f, 7, 0) == 1);
            for (int pass = 0; pass < 2; pass++) {
                uint8_t auth[12] = { 0x60, 4, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xde, 0xad, 0xbe, 0xef };

                if (pass) {
                    memcpy(auth + 2, k, 6);
                }
                rc_set(0x01, 0x00);
                rc_set(0x0a, 0x80);
                for (i = 0; i < 12; i++) {
                    rc_set(0x09, auth[i]);
                }
                rc_set(0x01, 0x0e);
                rc_set(0x0d, 0x80);
                if (!pass) {
                    expect("tag: the transport key refused", !(rc_get(0x08) & 0x08) && strstr(last_note, "wrong key"));
                } else {
                    expect("tag: the uid's key taken", (rc_get(0x08) & 0x08) && !strstr(last_note, "wrong key"));
                }
            }
            f[0] = 0x30;
            f[1] = 6;
            expect("tag: block 6 read as written", rc_frame(f, 2, 0) == 16 && rc_get(0x09) == 0xfa && rc_get(0x09) == 0xc8);
            card_in = false;
        }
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
