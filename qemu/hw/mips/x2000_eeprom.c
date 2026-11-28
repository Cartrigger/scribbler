/*
 * The printer's configuration memory on I2C2: a BL24C16F, 2048 bytes behind eight bus
 * addresses (0x50..0x57, each a block of 256 bytes), one address byte, pages of 16 bytes.
 * Creality's Klipper keeps the printer's own values in it ([bl24c16f] in printer.cfg) and
 * stops with "Unable write i2c device" when it does not answer.
 *
 * It starts erased (all 0xff) at every start of the emulator.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "x2000.h"

#define TYPE_X2000_BL24C16 "x2000-bl24c16"
OBJECT_DECLARE_SIMPLE_TYPE(BL24C16State, X2000_BL24C16)

typedef struct BL24C16Mem {
    uint8_t data[2048];
    unsigned ptr;
} BL24C16Mem;

struct BL24C16State {
    I2CSlave parent_obj;
    BL24C16Mem *mem;                /* shared by the eight addresses */
    unsigned block;
    bool addressed;                 /* the address byte of this write has come */
};

static int bl24c16_event(I2CSlave *i2c, enum i2c_event event)
{
    BL24C16State *s = X2000_BL24C16(i2c);

    if (event == I2C_START_SEND) {
        s->addressed = false;
    }
    return 0;
}

static int bl24c16_send(I2CSlave *i2c, uint8_t data)
{
    BL24C16State *s = X2000_BL24C16(i2c);
    BL24C16Mem *m = s->mem;

    if (!s->addressed) {
        m->ptr = s->block << 8 | data;
        s->addressed = true;
    } else {
        m->data[m->ptr] = data;
        m->ptr = (m->ptr & ~15) | ((m->ptr + 1) & 15);  /* a write stays within its page */
    }
    return 0;
}

static uint8_t bl24c16_recv(I2CSlave *i2c)
{
    BL24C16Mem *m = X2000_BL24C16(i2c)->mem;
    uint8_t v = m->data[m->ptr];

    m->ptr = (m->ptr + 1) % sizeof(m->data);
    return v;
}

static void bl24c16_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = bl24c16_event;
    k->send = bl24c16_send;
    k->recv = bl24c16_recv;
}

static const TypeInfo bl24c16_types[] = {
    {
        .name = TYPE_X2000_BL24C16,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(BL24C16State),
        .class_init = bl24c16_class_init,
    },
};

DEFINE_TYPES(bl24c16_types)

void x2000_bl24c16_init(X2000State *m, I2CBus *bus)
{
    BL24C16Mem *mem = g_new0(BL24C16Mem, 1);
    unsigned n;

    memset(mem->data, 0xff, sizeof(mem->data));
    for (n = 0; n < 8; n++) {
        BL24C16State *s = X2000_BL24C16(i2c_slave_create_simple(bus, TYPE_X2000_BL24C16, 0x50 + n));

        s->mem = mem;
        s->block = n;
    }
}
