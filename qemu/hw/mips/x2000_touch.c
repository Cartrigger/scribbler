/*
 * The Nebula Pad's touch chip: NS2009 (resistive panel, 12-bit readings) at address 0x48 of I2C4,
 * with its "pen down" line on PC15 (low while the panel is pressed).
 *
 * The mouse in the emulator's window is the finger: left button = pressed.  A resistive panel
 * gives raw readings that the firmware turns into pixels with a calibration; the readings are
 * made here from the pixel under the mouse by running the firmware's own factory calibration
 * (Creality's /etc/pointercal) backwards, so the pointer lands where the mouse is - also when
 * the window shows the picture turned (the machine's "rotate").
 *
 * Commands as in the kernel's ns2009 driver: 0xc0 X, 0xd0 Y, 0xe0 pressure; each answered with
 * two bytes, the 12 bits left-aligned.  The pen line is GPIO 79 in Creality's ns2009_touch.ko
 * (falling edge; the driver then polls the line and the readings until it is high again).
 *
 * A real panel never gives the same reading twice, and the firmware relies on it: the kernel
 * passes on only readings that changed (beyond the driver's "fuzz" of 32 for X, 16 for Y), and
 * the firmware's tslib set-up (/etc/ts.conf, "skip nhead=1 ntail=1") throws away the first and
 * the last sample of every touch.  A finger that is perfectly still would give one sample and
 * so no touch at all.  The readings here therefore wobble from one sample to the next by a
 * little more than the fuzz, which is about a pixel after the kernel's and tslib's smoothing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "ui/console.h"
#include "ui/input.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "x2000.h"

#define TYPE_X2000_NS2009 "x2000-ns2009"
OBJECT_DECLARE_SIMPLE_TYPE(NS2009State, X2000_NS2009)

#define NS2009_GPIO_PEN     (2 * 32 + 15)   /* PC15 */
#define NS2009_PRESSURE     2200            /* what a finger gives */
#define NS2009_WOBBLE_X     24              /* in raw units, each side of the true reading */
#define NS2009_WOBBLE_Y     12

struct NS2009State {
    I2CSlave parent_obj;
    X2000State *m;
    uint8_t cmd;
    unsigned byte;
    unsigned sample;                /* counts the driver's polls; a poll starts with the pressure */
    int ax, ay;                     /* mouse position, 0..INPUT_EVENT_ABS_MAX */
    bool down;
};

/* /etc/pointercal of the firmware: pixel = (a * X + b * Y + c) / s for x, (d * X + e * Y + f) / s for y */
static const double cal[7] = { 8398, -55, -965528, -153, 4911, -1284688, 65536 };

static unsigned ns2009_reading(NS2009State *s)
{
    /* where the mouse is in the window, 0..1, and from that where the finger is on the panel */
    double wx = s->ax / (INPUT_EVENT_ABS_MAX + 1.0), wy = s->ay / (INPUT_EVENT_ABS_MAX + 1.0);
    unsigned turn = s->m->rotate / 90;
    double px = 480.0 * (turn == 0 ? wx : turn == 1 ? wy : turn == 2 ? 1 - wx : 1 - wy);
    double py = 272.0 * (turn == 0 ? wy : turn == 1 ? 1 - wx : turn == 2 ? 1 - wy : wx);
    double u = px * cal[6] - cal[2], v = py * cal[6] - cal[5];
    double det = cal[0] * cal[4] - cal[1] * cal[3];
    double val;
    int side = s->sample & 1 ? 1 : -1;

    switch (s->cmd & 0xf0) {
    case 0xc0: val = (cal[4] * u - cal[1] * v) / det + side * NS2009_WOBBLE_X; break;
    case 0xd0: val = (cal[0] * v - cal[3] * u) / det + side * NS2009_WOBBLE_Y; break;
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
    NS2009State *s = X2000_NS2009(i2c);

    s->cmd = data;
    if ((data & 0xf0) == 0xe0) {
        s->sample++;
    }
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

/*
 * The K1's touch chip: a Goodix GT9xx (capacitive, up to two fingers used) at address 0x14
 * of I2C4, its interrupt line on PA03 (Creality's gt9xx_touch.sh: gtp_irq_gpio=PA03,
 * gtp_reset_gpio=PA00, a 480 x 800 panel).  The Creator 5 has one too, at I2C0 with its line
 * on PC07 (FlashForge's gt9xx_touch.sh), reporting 800 x 480: the frame of the picture as it is
 * seen, the panel's own 480 x 800 turned.  A chip whose frame is wider than high is taken to
 * report in the window's frame, whatever the window's turn (approximate: not yet checked
 * against the Creator 5's interface).
 *
 * Registers have 16-bit addresses, sent high byte first; reads and writes run on from
 * there.  0x8047..0x80ff is the configuration (version, panel size, number of touches, which
 * edge of the interrupt line means "data", ..., checksum), 0x8140 the chip's name, 0x814e
 * the status - bit 7 "there is data", the low bits the number of fingers - and from 0x814f
 * eight bytes for each finger: number, X, Y, size.  The driver reads the status when the
 * line pulses, takes the fingers and writes 0 to the status.  As a real chip does, this
 * reports about a hundred times a second while a finger is down and once more when it lifts.
 */
#define TYPE_X2000_GT9XX "x2000-gt9xx"
OBJECT_DECLARE_SIMPLE_TYPE(GT9xxState, X2000_GT9XX)

#define GT9XX_BASE          0x8040

struct GT9xxState {
    I2CSlave parent_obj;
    X2000State *m;
    int int_gpio;                   /* the interrupt line's pin */
    unsigned w, h;                  /* the chip's frame */
    uint16_t reg;
    unsigned byte;
    uint8_t mem[0x200];             /* registers 0x8040.. */
    int ax, ay;
    bool down, was_down;
    unsigned posted, taken;         /* reports put into the status / read by the driver */
    QEMUTimer *report, *pulse;
};

static uint8_t *gt9xx_at(GT9xxState *s, uint16_t reg)
{
    static uint8_t nothing;

    nothing = 0;
    return reg >= GT9XX_BASE && reg < GT9XX_BASE + sizeof(s->mem) ? &s->mem[reg - GT9XX_BASE] : &nothing;
}

static void gt9xx_pulse_end(void *opaque)
{
    GT9xxState *s = opaque;

    qemu_set_irq(s->m->gpio_in[s->int_gpio], 0);
}

static void gt9xx_report(void *opaque)
{
    GT9xxState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    double wx = s->ax / (INPUT_EVENT_ABS_MAX + 1.0), wy = s->ay / (INPUT_EVENT_ABS_MAX + 1.0);
    unsigned turn = s->w > s->h ? 0 : s->m->rotate / 90;
    int px = s->w * (turn == 0 ? wx : turn == 1 ? wy : turn == 2 ? 1 - wx : 1 - wy);
    int py = s->h * (turn == 0 ? wy : turn == 1 ? 1 - wx : turn == 2 ? 1 - wy : wx);
    uint8_t *p = gt9xx_at(s, 0x814f);

    if (!s->down && !s->was_down) {
        return;
    }
    p[0] = 0;
    stw_le_p(p + 1, CLAMP(px, 0, (int)s->w - 1));
    stw_le_p(p + 3, CLAMP(py, 0, (int)s->h - 1));
    stw_le_p(p + 5, 0x20);
    *gt9xx_at(s, 0x814e) = 0x80 | (s->down ? 1 : 0);
    s->posted++;
    s->was_down = s->down;
    /* a pulse: both edges, whichever the driver was told to take */
    qemu_set_irq(s->m->gpio_in[s->int_gpio], 1);
    timer_mod(s->pulse, now + SCALE_MS);
    if (s->down) {
        timer_mod(s->report, now + 10 * SCALE_MS);
    }
}

static int gt9xx_event(I2CSlave *i2c, enum i2c_event event)
{
    if (event == I2C_START_SEND) {
        X2000_GT9XX(i2c)->byte = 0;
    }
    return 0;
}

static int gt9xx_send(I2CSlave *i2c, uint8_t data)
{
    GT9xxState *s = X2000_GT9XX(i2c);

    if (s->byte == 0) {
        s->reg = data << 8;
    } else if (s->byte == 1) {
        s->reg |= data;
    } else if (s->reg == 0x814e && !data && s->taken != s->posted) {
        /*
         * The driver clears the status after it has taken a report.  A newer one that came
         * between its reading and this must stay, or it is lost - and when it is the one
         * that says "finger lifted", the button stays pressed for good.
         */
        s->reg++;
        qemu_set_irq(s->m->gpio_in[s->int_gpio], 1);
        timer_mod(s->pulse, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
    } else {
        *gt9xx_at(s, s->reg++) = data;
    }
    s->byte++;
    return 0;
}

static uint8_t gt9xx_recv(I2CSlave *i2c)
{
    GT9xxState *s = X2000_GT9XX(i2c);

    if (s->reg == 0x814e) {
        s->taken = s->posted;
    }
    return *gt9xx_at(s, s->reg++);
}

static void gt9xx_input_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    GT9xxState *s = X2000_GT9XX(dev);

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

static void gt9xx_input_sync(DeviceState *dev)
{
    GT9xxState *s = X2000_GT9XX(dev);

    if (s->down != s->was_down && !timer_pending(s->report)) {
        timer_mod(s->report, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static const QemuInputHandler gt9xx_input = {
    .name = "GT9xx touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = gt9xx_input_event,
    .sync = gt9xx_input_sync,
};

static void gt9xx_class_init(ObjectClass *klass, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = gt9xx_event;
    k->send = gt9xx_send;
    k->recv = gt9xx_recv;
}

static const TypeInfo gt9xx_types[] = {
    {
        .name = TYPE_X2000_GT9XX,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(GT9xxState),
        .class_init = gt9xx_class_init,
    },
};

DEFINE_TYPES(gt9xx_types)

void x2000_gt9xx_init(X2000State *m, I2CBus *bus, int int_gpio, unsigned width, unsigned height)
{
    GT9xxState *s = X2000_GT9XX(i2c_slave_create_simple(bus, TYPE_X2000_GT9XX, 0x14));
    uint8_t *cfg = gt9xx_at(s, 0x8047), sum = 0;
    int i;

    s->m = m;
    s->int_gpio = int_gpio;
    s->w = width;
    s->h = height;
    s->report = timer_new_ns(QEMU_CLOCK_VIRTUAL, gt9xx_report, s);
    s->pulse = timer_new_ns(QEMU_CLOCK_VIRTUAL, gt9xx_pulse_end, s);
    cfg[0] = 0x41;                              /* configuration version */
    stw_le_p(cfg + 1, width);
    stw_le_p(cfg + 3, height);
    cfg[5] = 2;                                 /* fingers */
    cfg[6] = 0x34;                              /* data on the rising edge */
    for (i = 0; i < 0x80ff - 0x8047; i++) {
        sum += cfg[i];
    }
    cfg[0x80ff - 0x8047] = -sum;
    cfg[0x8100 - 0x8047] = 1;
    memcpy(gt9xx_at(s, 0x8140), "911", 4);
    stw_le_p(gt9xx_at(s, 0x8144), 0x1060);      /* firmware version */
    stw_le_p(gt9xx_at(s, 0x8146), width);
    stw_le_p(gt9xx_at(s, 0x8148), height);
    qemu_input_handler_activate(qemu_input_handler_register(DEVICE(s), &gt9xx_input));
    /*
     * The line rests low.  Held high from power-on it stops Creality's loader before the
     * kernel (PA03 is evidently looked at there), so the pulses go up, not down.
     */
}
