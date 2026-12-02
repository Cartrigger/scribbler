/*
 * A CH340 USB-to-serial adapter on the X2000E board's USB (the K1 Series CFS Upgrade Kit's
 * cable: USB to RS-485, into the printer's own USB port), with the RS-485 line of t113_rs485.c
 * behind it - the same line and far ends as the Hi's and the K2's: filament boxes as a model
 * (creality_cfs.c) or in emulators of their own running the box's program (unit_frame.c).
 * Nothing of the host's USB.
 *
 * The adapter as Linux's ch341 driver (built into the K1's 4.4.94 kernel) and udev see it: USB
 * 1a86:7523 (QinHeng CH340), one vendor interface with a bulk IN pipe 0x82, a bulk OUT pipe 0x02
 * and an interrupt IN pipe 0x81 (modem lines: nothing changes on them here, so it is always
 * NAKed); product string "USB Serial" and no manufacturer or serial-number string, as a CH340
 * has none - so udev's 60-serial.rules make /dev/serial/by-id/usb-1a86_USB_Serial-if00-port0,
 * the name AFC's CFS unit and Creality's kit use.  (No serial number: none can be made up
 * without changing that name.)  Vendor requests: 5f version (0x30, chosen), a1 init, 9a write
 * register (1312 / 0f2c: the baud rate's factor and divisor - kept, and bytes are moved only
 * when it is the line's 230400), 95 read register (two bytes: line status "nothing"), a4 modem
 * control (taken).  Bytes from the printer go onto the line at the set rate (one byte time each,
 * 10 bits); what the line says comes back on the IN pipe as it comes, up to 32 bytes a packet.
 *
 * Machine side (x2000.c, cfs-usb=ch341): x2000_ch341_plug() makes the line ("rs485": its
 * properties cfs-control / cfs-status are the boxes', as on the T113 boards), gives it the
 * boxes' description, the file shared with the simulated machine and the store, and the far
 * ends (rs485-unit=ID[:ID...]), and plugs the adapter into the controller's one port.
 * QOM /machine/ch341: ch341-status; ch341-control "cable=off" (pulled out) / "cable=on".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "qom/object.h"
#include "system/cpu-timers.h"
#include "x2000.h"

#define TYPE_X2000_CH341 "x2000-ch341"
OBJECT_DECLARE_SIMPLE_TYPE(Ch341, X2000_CH341)

#define CH341_PACKET    32
#define CH341_BUF       1024
#define CH341_LINE_BAUD 230400
#define CH341_CLOCK     1532620800u     /* the driver's CH341_BAUDBASE_FACTOR */

enum { STR_PRODUCT = 1 };

static const USBDescStrings ch341_strings = {
    [STR_PRODUCT] = "USB Serial",
};

static const USBDescIface ch341_iface = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 3,
    .bInterfaceClass = 0xff,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0x02,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 0x02, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = CH341_PACKET },
        { .bEndpointAddress = USB_DIR_OUT | 0x02, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = CH341_PACKET },
        { .bEndpointAddress = USB_DIR_IN | 0x01, .bmAttributes = USB_ENDPOINT_XFER_INT, .wMaxPacketSize = 8, .bInterval = 1 },
    },
};

static const USBDescDevice ch341_device = {
    .bcdUSB = 0x0110,
    .bDeviceClass = 0xff,
    .bMaxPacketSize0 = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .bmAttributes = USB_CFG_ATT_ONE,
            .bMaxPower = 49,                    /* 98 mA */
            .nif = 1,
            .ifs = &ch341_iface,
        },
    },
};

static const USBDesc ch341_desc = {
    .id = {
        .idVendor = 0x1a86,
        .idProduct = 0x7523,
        .bcdDevice = 0x0254,
        .iProduct = STR_PRODUCT,
    },
    .full = &ch341_device,
    .str = ch341_strings,
};

struct Ch341 {
    USBDevice dev;
    CharFrontend line;
    uint16_t reg_1312, reg_0f2c;    /* the baud rate as the driver set it */
    uint32_t baud;
    bool cable_off;
    uint8_t tx[CH341_BUF];          /* from the printer, going out onto the line */
    int tx_head, tx_n;
    int64_t tx_next;                /* when the next byte is out */
    uint8_t rx[CH341_BUF];          /* from the line, for the IN pipe */
    int rx_head, rx_n;
    QEMUTimer *timer;
    uint64_t to_line, from_line, dropped;
};

static uint32_t ch341_baud(const Ch341 *s)
{
    uint32_t factor = 0x10000 - ((s->reg_1312 & 0xff00) | (s->reg_0f2c & 0xff));
    int divisor = s->reg_1312 & 3;

    return factor ? CH341_CLOCK / (factor << (3 * (3 - divisor))) : 0;
}

static bool ch341_on_line(const Ch341 *s)
{
    /* the line's bytes are 230400 baud: at another rate both ends read rubbish (within 2 %) */
    return !s->cable_off && s->baud >= CH341_LINE_BAUD * 98 / 100 && s->baud <= CH341_LINE_BAUD * 102 / 100;
}

static int64_t ch341_byte_ns(const Ch341 *s)
{
    return 10 * NANOSECONDS_PER_SECOND / (s->baud ? s->baud : CH341_LINE_BAUD);
}

/* bytes whose time has come go onto the line */
static void ch341_timer(void *opaque)
{
    Ch341 *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool freed = false;

    if (s->tx_next < now - ch341_byte_ns(s)) {
        s->tx_next = now - ch341_byte_ns(s);
    }
    while (s->tx_n && s->tx_next + ch341_byte_ns(s) <= now) {
        uint8_t b = s->tx[s->tx_head];

        s->tx_head = (s->tx_head + 1) % CH341_BUF;
        s->tx_n--;
        s->tx_next += ch341_byte_ns(s);
        freed = true;
        if (ch341_on_line(s)) {
            qemu_chr_fe_write(&s->line, &b, 1);
            s->to_line++;
        } else {
            s->dropped++;
        }
    }
    if (s->tx_n) {
        timer_mod(s->timer, s->tx_next + ch341_byte_ns(s));
    }
    if (freed) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_OUT, 2), 0);
    }
}

static int ch341_can_receive(void *opaque)
{
    Ch341 *s = opaque;

    return CH341_BUF - s->rx_n;
}

static void ch341_receive(void *opaque, const uint8_t *buf, int size)
{
    Ch341 *s = opaque;
    int i;

    for (i = 0; i < size; i++) {
        if (!ch341_on_line(s) || s->rx_n >= CH341_BUF) {
            s->dropped++;
            continue;
        }
        s->rx[(s->rx_head + s->rx_n) % CH341_BUF] = buf[i];
        s->rx_n++;
        s->from_line++;
    }
    if (s->rx_n) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, 2), 0);
    }
}

static void ch341_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    Ch341 *s = X2000_CH341(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case VendorDeviceRequest | 0x5f:            /* version */
        data[0] = 0x30;
        data[1] = 0x00;
        p->actual_length = MIN(length, 2);
        return;
    case VendorDeviceRequest | 0x95:            /* read registers: two bytes; 0706, the modem lines: none active (they read inverted) */
        data[0] = 0xff;
        data[1] = 0xee;
        p->actual_length = MIN(length, 2);
        return;
    case VendorDeviceOutRequest | 0x9a:         /* write registers */
        if (value == 0x1312) {
            s->reg_1312 = index;
        } else if (value == 0x0f2c) {
            s->reg_0f2c = index;
        }
        s->baud = ch341_baud(s);
        return;
    case VendorDeviceOutRequest | 0xa1:         /* init */
    case VendorDeviceOutRequest | 0xa4:         /* modem control */
        return;
    }
    p->status = USB_RET_STALL;
}

static void ch341_handle_data(USBDevice *dev, USBPacket *p)
{
    Ch341 *s = X2000_CH341(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (p->pid == USB_TOKEN_OUT && p->ep->nr == 2) {
        uint8_t buf[CH341_BUF];
        int n = MIN(p->iov.size, sizeof(buf)), i;

        if (CH341_BUF - s->tx_n < n) {
            p->status = USB_RET_NAK;            /* the chip's buffer is full: the host tries again */
            return;
        }
        usb_packet_copy(p, buf, n);
        for (i = 0; i < n; i++) {
            s->tx[(s->tx_head + s->tx_n) % CH341_BUF] = buf[i];
            s->tx_n++;
        }
        if (!timer_pending(s->timer)) {
            if (s->tx_next < now) {
                s->tx_next = now;
            }
            timer_mod(s->timer, s->tx_next + ch341_byte_ns(s));
        }
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep->nr == 2) {
        uint8_t buf[CH341_PACKET];
        int n = MIN(MIN(s->rx_n, (int)p->iov.size), CH341_PACKET), i;

        if (!n) {
            p->status = USB_RET_NAK;
            return;
        }
        for (i = 0; i < n; i++) {
            buf[i] = s->rx[s->rx_head];
            s->rx_head = (s->rx_head + 1) % CH341_BUF;
            s->rx_n--;
        }
        usb_packet_copy(p, buf, n);
        qemu_chr_fe_accept_input(&s->line);
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep->nr == 1) {
        p->status = USB_RET_NAK;                /* the modem lines do not change */
        return;
    }
    p->status = USB_RET_STALL;
}

static void ch341_handle_reset(USBDevice *dev)
{
    Ch341 *s = X2000_CH341(dev);

    s->tx_n = s->rx_n = 0;
    s->reg_1312 = s->reg_0f2c = 0;
    s->baud = 0;
}

static void ch341_set_control(Object *obj, const char *value, Error **errp)
{
    Ch341 *s = X2000_CH341(obj);

    if (!strcmp(value, "cable=off")) {
        s->cable_off = true;
    } else if (!strcmp(value, "cable=on")) {
        s->cable_off = false;
    } else {
        error_setg(errp, "ch341-control: cable=off or cable=on");
    }
}

static char *ch341_get_status(Object *obj, Error **errp)
{
    Ch341 *s = X2000_CH341(obj);

    return g_strdup_printf("{\"cable\": %s, \"baud\": %u, \"to_line\": %" PRIu64 ", \"from_line\": %" PRIu64 ", \"dropped\": %" PRIu64 "}",
                           s->cable_off ? "false" : "true", s->baud, s->to_line, s->from_line, s->dropped);
}

static void ch341_realize(USBDevice *dev, Error **errp)
{
    Ch341 *s = X2000_CH341(dev);

    usb_desc_init(dev);
    dev->speed = USB_SPEED_FULL;
    if (!qemu_chr_fe_backend_connected(&s->line)) {
        error_setg(errp, "ch341: no line (chardev)");
        return;
    }
    qemu_chr_fe_set_handlers(&s->line, ch341_can_receive, ch341_receive, NULL, NULL, s, NULL, true);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ch341_timer, s);
}

static void ch341_unrealize(USBDevice *dev)
{
    Ch341 *s = X2000_CH341(dev);

    timer_free(s->timer);
}

static const Property ch341_properties[] = {
    DEFINE_PROP_CHR("chardev", Ch341, line),
};

static void ch341_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = ch341_realize;
    uc->unrealize = ch341_unrealize;
    uc->product_desc = "CH340 USB serial (K1 CFS kit cable)";
    uc->usb_desc = &ch341_desc;
    uc->handle_reset = ch341_handle_reset;
    uc->handle_control = ch341_handle_control;
    uc->handle_data = ch341_handle_data;
    dc->desc = "A CH340 USB-to-serial adapter with an RS-485 line behind it (the K1 CFS kit's cable)";
    device_class_set_props(dc, ch341_properties);
    object_class_property_add_str(oc, "ch341-control", NULL, ch341_set_control);
    object_class_property_add_str(oc, "ch341-status", ch341_get_status, NULL);
}

static const TypeInfo ch341_type_info = {
    .name = TYPE_X2000_CH341,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(Ch341),
    .class_init = ch341_class_init,
};

static void ch341_register_types(void)
{
    type_register_static(&ch341_type_info);
}

type_init(ch341_register_types)

/* ---- the machine's side ---- */

Chardev *t113_rs485_new(const char *boards_file, bool hi_boards, const char *store);
void t113_rs485_cfs(Chardev *chr, const char *boxes_file, const char *link_file, const char *store_file);
void t113_rs485_far(Chardev *chr, Chardev *unit);

void x2000_ch341_plug(Object *machine, struct USBBus *bus, const char *cfs, const char *link, const char *store, const char *units)
{
    Chardev *line = t113_rs485_new(NULL, false, NULL);
    USBDevice *ad;

    t113_rs485_cfs(line, cfs, link, store);
    if (units && *units) {
        g_auto(GStrv) ids = g_strsplit(units, ":", -1);
        int k;

        for (k = 0; ids[k]; k++) {
            Chardev *unit = qemu_chr_find(ids[k]);

            if (!unit) {
                error_report("rs485-unit: no character device \"%s\"", ids[k]);
                exit(1);
            }
            t113_rs485_far(line, unit);
        }
    }
    ad = USB_DEVICE(qdev_new(TYPE_X2000_CH341));
    qdev_prop_set_chr(DEVICE(ad), "chardev", line);
    object_property_add_child(machine, "ch341", OBJECT(ad));
    usb_realize_and_unref(ad, bus, &error_fatal);
}
