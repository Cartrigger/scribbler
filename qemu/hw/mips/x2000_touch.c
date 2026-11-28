/*
 * The Nebula Pad's touch chip: NS2009 (resistive panel, 12-bit readings) at address 0x48 of I2C4,
 * with its "pen down" line on PC15 (low while the panel is pressed).
 *
 * The mouse in the emulator's window is the finger: left button = pressed.  A resistive panel
 * gives raw readings that the firmware turns into pixels with a calibration; the readings are
 * made here from the pixel under the mouse by running the firmware's own factory calibration
 * (Creality's /etc/pointercal) backwards, so the pointer lands where the mouse is.
 *
 * Commands as in the kernel's ns2009 driver: 0xc0 X, 0xd0 Y, 0xe0 pressure; each answered with
 * two bytes, the 12 bits left-aligned.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "ui/console.h"
#include "ui/input.h"
#include "x2000.h"

#define TYPE_X2000_NS2009 "x2000-ns2009"
OBJECT_DECLARE_SIMPLE_TYPE(NS2009State, X2000_NS2009)

#define NS2009_GPIO_PEN     (2 * 32 + 15)   /* PC15 */
#define NS2009_PRESSURE     2200            /* what a finger gives */

struct NS2009State {
    I2CSlave parent_obj;
    X2000State *m;
    uint8_t cmd;
    unsigned byte;
    int ax, ay;                     /* mouse position, 0..INPUT_EVENT_ABS_MAX */
    bool down;
};

/* /etc/pointercal of the firmware: pixel = (a * X + b * Y + c) / s for x, (d * X + e * Y + f) / s for y */
static const double cal[7] = { 8398, -55, -965528, -153, 4911, -1284688, 65536 };

static unsigned ns2009_reading(NS2009State *s)
{
    double px = s->ax * 480.0 / (INPUT_EVENT_ABS_MAX + 1), py = s->ay * 272.0 / (INPUT_EVENT_ABS_MAX + 1);
    double u = px * cal[6] - cal[2], v = py * cal[6] - cal[5];
    double det = cal[0] * cal[4] - cal[1] * cal[3];
    double val;

    switch (s->cmd & 0xf0) {
    case 0xc0: val = (cal[4] * u - cal[1] * v) / det; break;
    case 0xd0: val = (cal[0] * v - cal[3] * u) / det; break;
    case 0xe0: return s->down ? NS2009_PRESSURE : 0;
    default: return 0;
    }
    return s->down ? CLAMP((int)(val + 0.5), 0, 4095) : 0;
}

static int ns2009_event(I2CSlave *i2c, enum i2c_event event)
{
    X2000_NS2009(i2c)->byte = 0;
    return 0;
}

static int ns2009_send(I2CSlave *i2c, uint8_t data)
{
    X2000_NS2009(i2c)->cmd = data;
    return 0;
}

static uint8_t ns2009_recv(I2CSlave *i2c)
{
    NS2009State *s = X2000_NS2009(i2c);
    unsigned v = ns2009_reading(s) << 4;

    return s->byte++ ? v & 0xff : v >> 8;
}

static void ns2009_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    NS2009State *s = X2000_NS2009(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        if (evt->abs.axis == INPUT_AXIS_X) {
            s->ax = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            s->ay = evt->abs.value;
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN && evt->btn.button == INPUT_BUTTON_LEFT) {
        s->down = evt->btn.down;
    }
}

static void ns2009_input_sync(DeviceState *dev)
{
    NS2009State *s = X2000_NS2009(dev);

    qemu_set_irq(s->m->gpio_in[NS2009_GPIO_PEN], !s->down);
}

static const QemuInputHandler ns2009_input = {
    .name = "Nebula Pad touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = ns2009_input_event,
    .sync = ns2009_input_sync,
};

static void ns2009_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = ns2009_event;
    k->send = ns2009_send;
    k->recv = ns2009_recv;
}

static const TypeInfo ns2009_types[] = {
    {
        .name = TYPE_X2000_NS2009,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(NS2009State),
        .class_init = ns2009_class_init,
    },
};

DEFINE_TYPES(ns2009_types)

void x2000_ns2009_init(X2000State *m, I2CBus *bus)
{
    NS2009State *s = X2000_NS2009(i2c_slave_create_simple(bus, TYPE_X2000_NS2009, 0x48));

    s->m = m;
    qemu_input_handler_activate(qemu_input_handler_register(DEVICE(s), &ns2009_input));
    qemu_set_irq(m->gpio_in[NS2009_GPIO_PEN], 1);
}
