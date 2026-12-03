/*
 * A USB-to-serial adapter a user plugs into a printer's USB socket, with an RS-485 line behind
 * it (`scribbler attach ID usb-rs485`): the hardware for trying a filament unit on a printer
 * that was never sold with one.  Nothing of the host's USB.
 *
 * chip= says which of the chips such adapters are built with this one is - its USB identity and
 * its vendor's protocol, as Linux's driver for it speaks them:
 *   ch340    1a86:7523  QinHeng CH340 (driver ch341); no serial number, as the chip has none
 *   ft232r   0403:6001  FTDI FT232R (ftdi_sio): two status bytes before the data of every packet
 *   cp2102   10c4:ea60  Silicon Labs CP2102 (cp210x)
 *   cdc-acm  1a86:55d3  a CDC ACM device (cdc_acm; the identity of QinHeng's CH343, which is one)
 * What each driver does at probe and open is answered; modem lines never change.  The adapter is
 * described at full speed and at high speed, so that it can sit on a high-speed-only host port
 * as it would behind a board's hub; the launcher puts it on the full-speed host where a board has one.
 *
 * Behind it, one of:
 *   - the line of t113_rs485.c, made here and named "<id>-bus" (QOM /chardevs/<id>-bus: its
 *     cfs-control / cfs-status are the person at the boxes): boxes=FILE describes model boxes
 *     (creality_cfs.c's lines), link=FILE is what they share with the simulated machine,
 *     store=FILE keeps how they were left, units=ID[:ID...] names character devices that are the
 *     line to units in emulators of their own (unit_frame.c);
 *   - chardev=ID: any character device (a socket: a developer's own program as the far end).
 * line-baud=N (230400): bytes pass only while the printer has set that rate, within 2 %, as on a
 * real line where another rate reads as rubbish (0: at any rate).  Bytes go out one byte time
 * apart at the rate set.
 * tap=FILE: what passes, as text - the machine's time in seconds, ">" from the printer or "<"
 * to it, the bytes in hex; "#" lines for what happened to the adapter (rate set, cable).
 * Properties while it runs: control "cable=off" / "cable=on" (the line's plug at the adapter),
 * status (JSON: chip, rate, bytes each way, dropped).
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

#define TYPE_SCRIBBLER_USB_SERIAL "scribbler-usb-serial"
OBJECT_DECLARE_SIMPLE_TYPE(UsbAdapter, SCRIBBLER_USB_SERIAL)

Chardev *t113_rs485_new_named(const char *id, const char *boards_file, bool hi_boards, const char *store);
void t113_rs485_cfs(Chardev *chr, const char *boxes_file, const char *link_file, const char *store_file);
void t113_rs485_far(Chardev *chr, Chardev *unit);

#define AD_BUF          2048
#define AD_TAP_RUN      32
#define CH341_CLOCK     1532620800u     /* the driver's CH341_BAUDBASE_FACTOR */

enum { CHIP_CH340, CHIP_FT232R, CHIP_CP2102, CHIP_CDC_ACM, CHIP_N };
enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL };

struct UsbAdapter {
    USBDevice dev;
    char *chip_name;
    int chip;
    CharFrontend line;
    Chardev *own;                   /* the line made here; NULL: chardev= */
    char *boxes, *link, *store, *units, *tap_file;
    uint32_t line_baud;
    uint32_t baud;
    uint16_t ch_1312, ch_0f2c;      /* CH340: the rate's registers */
    uint8_t coding[7];              /* CDC: the line coding as set */
    bool cable_off;
    uint8_t tx[AD_BUF];             /* from the printer, going out onto the line */
    int tx_head, tx_n;
    int64_t tx_next;
    uint8_t rx[AD_BUF];             /* from the line, for the IN pipe */
    int rx_head, rx_n;
    QEMUTimer *timer;
    uint64_t to_line, from_line, dropped;
    FILE *tap;
    QEMUTimer *tap_timer;
    char tap_dir;
    int64_t tap_at;
    uint8_t tap_run[AD_TAP_RUN];
    int tap_n;
};

/* ---- what each chip looks like ---- */

static const struct AdChip {
    const char *name, *driver;
    uint8_t ep_in, ep_out;
    int packet;
} ad_chips[CHIP_N] = {
    [CHIP_CH340]   = { "ch340",   "ch341",    2, 2, 32 },
    [CHIP_FT232R]  = { "ft232r",  "ftdi_sio", 1, 2, 64 },
    [CHIP_CP2102]  = { "cp2102",  "cp210x",   1, 1, 64 },
    [CHIP_CDC_ACM] = { "cdc-acm", "cdc_acm",  1, 1, 64 },
};

#define AD_BULK(addr, size) { .bEndpointAddress = (addr), .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = (size) }
#define AD_INT(addr, size, iv) { .bEndpointAddress = (addr), .bmAttributes = USB_ENDPOINT_XFER_INT, .wMaxPacketSize = (size), .bInterval = (iv) }

static const USBDescIface ch340_iface_full = {
    .bNumEndpoints = 3, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0x01, .bInterfaceProtocol = 0x02,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 2, 32), AD_BULK(USB_DIR_OUT | 2, 32), AD_INT(USB_DIR_IN | 1, 8, 1) },
};
static const USBDescIface ch340_iface_high = {
    .bNumEndpoints = 3, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0x01, .bInterfaceProtocol = 0x02,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 2, 512), AD_BULK(USB_DIR_OUT | 2, 512), AD_INT(USB_DIR_IN | 1, 8, 4) },
};
static const USBDescIface ftdi_iface_full = {
    .bNumEndpoints = 2, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0xff, .bInterfaceProtocol = 0xff, .iInterface = STR_PRODUCT,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 64), AD_BULK(USB_DIR_OUT | 2, 64) },
};
static const USBDescIface ftdi_iface_high = {
    .bNumEndpoints = 2, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0xff, .bInterfaceProtocol = 0xff, .iInterface = STR_PRODUCT,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 512), AD_BULK(USB_DIR_OUT | 2, 512) },
};
static const USBDescIface cp_iface_full = {
    .bNumEndpoints = 2, .bInterfaceClass = 0xff, .iInterface = STR_PRODUCT,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 64), AD_BULK(USB_DIR_OUT | 1, 64) },
};
static const USBDescIface cp_iface_high = {
    .bNumEndpoints = 2, .bInterfaceClass = 0xff, .iInterface = STR_PRODUCT,
    .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 512), AD_BULK(USB_DIR_OUT | 1, 512) },
};

/* CDC ACM: a communication interface with its four functional descriptors, and a data interface */
#define ACM_OTHERS \
    .ndesc = 4, .descs = (USBDescOther[]) { \
        { .data = (uint8_t[]) { 5, 0x24, 0x00, 0x10, 0x01 } },          /* header: CDC 1.10 */ \
        { .data = (uint8_t[]) { 5, 0x24, 0x01, 0x00, 0x01 } },          /* call management: none; data interface 1 */ \
        { .data = (uint8_t[]) { 4, 0x24, 0x02, 0x02 } },                /* ACM: line coding and control lines */ \
        { .data = (uint8_t[]) { 5, 0x24, 0x06, 0x00, 0x01 } },          /* union: 0 controls 1 */ \
    }
static const USBDescIface acm_ifaces_full[] = {
    { .bInterfaceNumber = 0, .bNumEndpoints = 1, .bInterfaceClass = 0x02, .bInterfaceSubClass = 0x02, .bInterfaceProtocol = 0x01,
      ACM_OTHERS, .eps = (USBDescEndpoint[]) { AD_INT(USB_DIR_IN | 2, 16, 1) } },
    { .bInterfaceNumber = 1, .bNumEndpoints = 2, .bInterfaceClass = 0x0a,
      .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 64), AD_BULK(USB_DIR_OUT | 1, 64) } },
};
static const USBDescIface acm_ifaces_high[] = {
    { .bInterfaceNumber = 0, .bNumEndpoints = 1, .bInterfaceClass = 0x02, .bInterfaceSubClass = 0x02, .bInterfaceProtocol = 0x01,
      ACM_OTHERS, .eps = (USBDescEndpoint[]) { AD_INT(USB_DIR_IN | 2, 16, 4) } },
    { .bInterfaceNumber = 1, .bNumEndpoints = 2, .bInterfaceClass = 0x0a,
      .eps = (USBDescEndpoint[]) { AD_BULK(USB_DIR_IN | 1, 512), AD_BULK(USB_DIR_OUT | 1, 512) } },
};

#define AD_DEVICE(usb, class, ep0, n, ifaces, ma) { \
    .bcdUSB = (usb), .bDeviceClass = (class), .bMaxPacketSize0 = (ep0), .bNumConfigurations = 1, \
    .confs = (USBDescConfig[]) { { .bNumInterfaces = (n), .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE, \
                                   .bMaxPower = (ma) / 2, .nif = (n), .ifs = (ifaces) } } }

static const USBDescDevice ad_full[CHIP_N] = {
    [CHIP_CH340]   = AD_DEVICE(0x0110, 0xff, 8, 1, &ch340_iface_full, 98),
    [CHIP_FT232R]  = AD_DEVICE(0x0200, 0, 8, 1, &ftdi_iface_full, 90),
    [CHIP_CP2102]  = AD_DEVICE(0x0110, 0, 64, 1, &cp_iface_full, 100),
    [CHIP_CDC_ACM] = AD_DEVICE(0x0110, 0x02, 8, 2, acm_ifaces_full, 100),
};
static const USBDescDevice ad_high[CHIP_N] = {
    [CHIP_CH340]   = AD_DEVICE(0x0200, 0xff, 64, 1, &ch340_iface_high, 98),
    [CHIP_FT232R]  = AD_DEVICE(0x0200, 0, 64, 1, &ftdi_iface_high, 90),
    [CHIP_CP2102]  = AD_DEVICE(0x0200, 0, 64, 1, &cp_iface_high, 100),
    [CHIP_CDC_ACM] = AD_DEVICE(0x0200, 0x02, 64, 2, acm_ifaces_high, 100),
};

static const USBDescStrings ad_strings[CHIP_N] = {
    [CHIP_CH340]   = { [STR_PRODUCT] = "USB Serial" },
    [CHIP_FT232R]  = { [STR_MANUFACTURER] = "FTDI", [STR_PRODUCT] = "FT232R USB UART", [STR_SERIAL] = "SCRIBBLR" },
    [CHIP_CP2102]  = { [STR_MANUFACTURER] = "Silicon Labs", [STR_PRODUCT] = "CP2102 USB to UART Bridge Controller", [STR_SERIAL] = "0001" },
    [CHIP_CDC_ACM] = { [STR_MANUFACTURER] = "wch.cn", [STR_PRODUCT] = "USB Single Serial", [STR_SERIAL] = "SCRIBBLER01" },
};

static const USBDesc ad_desc[CHIP_N] = {
    [CHIP_CH340]   = { .id = { .idVendor = 0x1a86, .idProduct = 0x7523, .bcdDevice = 0x0254, .iProduct = STR_PRODUCT },
                       .full = &ad_full[CHIP_CH340], .high = &ad_high[CHIP_CH340], .str = ad_strings[CHIP_CH340] },
    [CHIP_FT232R]  = { .id = { .idVendor = 0x0403, .idProduct = 0x6001, .bcdDevice = 0x0600, .iManufacturer = STR_MANUFACTURER,
                               .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL },
                       .full = &ad_full[CHIP_FT232R], .high = &ad_high[CHIP_FT232R], .str = ad_strings[CHIP_FT232R] },
    [CHIP_CP2102]  = { .id = { .idVendor = 0x10c4, .idProduct = 0xea60, .bcdDevice = 0x0100, .iManufacturer = STR_MANUFACTURER,
                               .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL },
                       .full = &ad_full[CHIP_CP2102], .high = &ad_high[CHIP_CP2102], .str = ad_strings[CHIP_CP2102] },
    [CHIP_CDC_ACM] = { .id = { .idVendor = 0x1a86, .idProduct = 0x55d3, .bcdDevice = 0x0443, .iManufacturer = STR_MANUFACTURER,
                               .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL },
                       .full = &ad_full[CHIP_CDC_ACM], .high = &ad_high[CHIP_CDC_ACM], .str = ad_strings[CHIP_CDC_ACM] },
};

/* ---- the tap ---- */

static void ad_tap_flush(UsbAdapter *s)
{
    int i;

    if (!s->tap || !s->tap_n) {
        return;
    }
    fprintf(s->tap, "%.6f %c", s->tap_at / 1e9, s->tap_dir);
    for (i = 0; i < s->tap_n; i++) {
        fprintf(s->tap, " %02x", s->tap_run[i]);
    }
    fputc('\n', s->tap);
    fflush(s->tap);
    s->tap_n = 0;
}

static void ad_tap_timer(void *opaque)
{
    ad_tap_flush(opaque);
}

static void ad_tap_byte(UsbAdapter *s, char dir, uint8_t b)
{
    int64_t now;

    if (!s->tap) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->tap_n && (s->tap_dir != dir || s->tap_n >= AD_TAP_RUN)) {
        ad_tap_flush(s);
    }
    if (!s->tap_n) {
        s->tap_dir = dir;
        s->tap_at = now;
    }
    s->tap_run[s->tap_n++] = b;
    timer_mod(s->tap_timer, now + 2 * SCALE_MS);        /* a pause ends the run */
}

static void G_GNUC_PRINTF(2, 3) ad_tap_note(UsbAdapter *s, const char *fmt, ...)
{
    va_list ap;

    if (!s->tap) {
        return;
    }
    ad_tap_flush(s);
    fprintf(s->tap, "%.6f # ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    va_start(ap, fmt);
    vfprintf(s->tap, fmt, ap);
    va_end(ap);
    fputc('\n', s->tap);
    fflush(s->tap);
}

/* ---- the line ---- */

static bool ad_on_line(const UsbAdapter *s)
{
    if (s->cable_off) {
        return false;
    }
    return !s->line_baud || (s->baud >= (uint64_t)s->line_baud * 98 / 100 && s->baud <= (uint64_t)s->line_baud * 102 / 100);
}

static int64_t ad_byte_ns(const UsbAdapter *s)
{
    uint32_t baud = s->baud ? s->baud : s->line_baud ? s->line_baud : 115200;

    return 10 * NANOSECONDS_PER_SECOND / baud;
}

static void ad_set_baud(UsbAdapter *s, uint32_t baud)
{
    if (baud != s->baud) {
        s->baud = baud;
        ad_tap_note(s, "rate %u%s", baud, ad_on_line(s) ? "" : s->cable_off ? " (cable out)" : " (not the line's: nothing passes)");
    }
}

static void ad_timer(void *opaque)
{
    UsbAdapter *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool freed = false;

    if (s->tx_next < now - ad_byte_ns(s)) {
        s->tx_next = now - ad_byte_ns(s);
    }
    while (s->tx_n && s->tx_next + ad_byte_ns(s) <= now) {
        uint8_t b = s->tx[s->tx_head];

        s->tx_head = (s->tx_head + 1) % AD_BUF;
        s->tx_n--;
        s->tx_next += ad_byte_ns(s);
        freed = true;
        if (ad_on_line(s)) {
            ad_tap_byte(s, '>', b);
            qemu_chr_fe_write(&s->line, &b, 1);
            s->to_line++;
        } else {
            s->dropped++;
        }
    }
    if (s->tx_n) {
        timer_mod(s->timer, s->tx_next + ad_byte_ns(s));
    }
    if (freed) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_OUT, ad_chips[s->chip].ep_out), 0);
    }
}

static int ad_can_receive(void *opaque)
{
    UsbAdapter *s = opaque;

    return AD_BUF - s->rx_n;
}

static void ad_receive(void *opaque, const uint8_t *buf, int size)
{
    UsbAdapter *s = opaque;
    int i;

    for (i = 0; i < size; i++) {
        if (!ad_on_line(s) || s->rx_n >= AD_BUF) {
            s->dropped++;
            continue;
        }
        ad_tap_byte(s, '<', buf[i]);
        s->rx[(s->rx_head + s->rx_n) % AD_BUF] = buf[i];
        s->rx_n++;
        s->from_line++;
    }
    if (s->rx_n) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, ad_chips[s->chip].ep_in), 0);
    }
}

/* ---- each chip's requests ---- */

static uint32_t ch340_baud(const UsbAdapter *s)
{
    uint32_t factor = 0x10000 - ((s->ch_1312 & 0xff00) | (s->ch_0f2c & 0xff));
    int divisor = s->ch_1312 & 3;

    return factor ? CH341_CLOCK / (factor << (3 * (3 - divisor))) : 0;
}

static uint32_t ftdi_baud(int value, int index)
{
    static const int eighths[8] = { 0, 4, 2, 1, 3, 5, 6, 7 };
    int divisor = value & 0x3fff;
    int sub = eighths[((value >> 14) & 3) | ((index & 1) << 2)];

    if (divisor == 0) {
        return 3000000;
    }
    if (divisor == 1 && !sub) {
        return 2000000;
    }
    return (uint32_t)(3000000.0 * 8 / (divisor * 8 + sub) + 0.5);
}

static void ad_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(dev);
    int type = request >> 8, req = request & 0xff;
    bool in = type & 0x80;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    if (s->chip == CHIP_CDC_ACM && (type & 0x60) == 0x20) {
        switch (req) {
        case 0x20:              /* SET_LINE_CODING: the rate, 4 bytes, then stop bits, parity, data bits */
            if (length >= 7) {
                memcpy(s->coding, data, 7);
                ad_set_baud(s, ldl_le_p(data));
            }
            return;
        case 0x21:              /* GET_LINE_CODING */
            memcpy(data, s->coding, MIN(length, 7));
            p->actual_length = MIN(length, 7);
            return;
        case 0x22:              /* SET_CONTROL_LINE_STATE */
        case 0x23:              /* SEND_BREAK */
            return;
        }
        p->status = USB_RET_STALL;
        return;
    }
    if ((type & 0x60) != 0x40) {
        p->status = USB_RET_STALL;
        return;
    }
    /* a vendor request.  What is not known by name: taken, or answered with zeros - the drivers ask more than matters here */
    if (in) {
        memset(data, 0, length);
        p->actual_length = length;
    }
    switch (s->chip) {
    case CHIP_CH340:
        if (in && req == 0x5f) {                /* version */
            data[0] = 0x30;
            p->actual_length = MIN(length, 2);
        } else if (in && req == 0x95) {         /* read registers: the modem lines, none active (they read inverted) */
            data[0] = 0xff;
            data[1] = 0xee;
            p->actual_length = MIN(length, 2);
        } else if (!in && req == 0x9a) {        /* write registers: 1312 and 0f2c make the rate */
            if (value == 0x1312) {
                s->ch_1312 = index;
            } else if (value == 0x0f2c) {
                s->ch_0f2c = index;
            } else {
                return;
            }
            ad_set_baud(s, ch340_baud(s));
        }
        return;
    case CHIP_FT232R:
        if (!in && req == 3) {                  /* set the rate's divisor */
            ad_set_baud(s, ftdi_baud(value, index));
        } else if (in && req == 5) {            /* modem status: nothing, transmitter empty */
            data[0] = 0x01;
            data[1] = 0x60;
            p->actual_length = MIN(length, 2);
        } else if (in && req == 0x0a) {         /* latency timer, ms */
            data[0] = 16;
            p->actual_length = MIN(length, 1);
        } else if (in && req == 0x90) {         /* EEPROM word: blank */
            data[0] = data[1] = 0xff;
            p->actual_length = MIN(length, 2);
        }
        return;
    case CHIP_CP2102:
        if (!in && req == 0x1e && length >= 4) {        /* SET_BAUDRATE */
            ad_set_baud(s, ldl_le_p(data));
        } else if (!in && req == 0x01 && value) {       /* SET_BAUDDIV (old drivers) */
            ad_set_baud(s, 3686400 / value);
        } else if (in && req == 0x1d) {                 /* GET_BAUDRATE */
            stl_le_p(data, s->baud);
            p->actual_length = MIN(length, 4);
        } else if (in && req == 0x04) {                 /* GET_LINE_CTL: 8 data bits, no parity, one stop bit */
            data[1] = 0x08;
            p->actual_length = MIN(length, 2);
        } else if (in && req == 0xff) {                 /* vendor specific: the part number - a CP2102 */
            data[0] = 0x02;
            p->actual_length = MIN(length, 1);
        }
        return;
    }
}

static void ad_handle_data(USBDevice *dev, USBPacket *p)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(dev);
    const struct AdChip *c = &ad_chips[s->chip];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (p->pid == USB_TOKEN_OUT && p->ep->nr == c->ep_out) {
        uint8_t buf[512];
        int n = MIN(p->iov.size, sizeof(buf)), i;

        if (AD_BUF - s->tx_n < n) {
            p->status = USB_RET_NAK;            /* the chip's buffer is full: the host tries again */
            return;
        }
        usb_packet_copy(p, buf, n);
        for (i = 0; i < n; i++) {
            s->tx[(s->tx_head + s->tx_n) % AD_BUF] = buf[i];
            s->tx_n++;
        }
        if (!timer_pending(s->timer)) {
            if (s->tx_next < now) {
                s->tx_next = now;
            }
            timer_mod(s->timer, s->tx_next + ad_byte_ns(s));
        }
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep->nr == c->ep_in) {
        uint8_t buf[64];
        int head = s->chip == CHIP_FT232R ? 2 : 0;      /* FTDI: modem and line status before the data */
        int room = MIN((int)p->iov.size, c->packet) - head;
        int n = MIN(s->rx_n, room), i;

        if (n <= 0) {
            p->status = USB_RET_NAK;
            return;
        }
        buf[0] = 0x01;
        buf[1] = 0x60;
        for (i = 0; i < n; i++) {
            buf[head + i] = s->rx[s->rx_head];
            s->rx_head = (s->rx_head + 1) % AD_BUF;
            s->rx_n--;
        }
        usb_packet_copy(p, buf, head + n);
        qemu_chr_fe_accept_input(&s->line);
        return;
    }
    if (p->pid == USB_TOKEN_IN) {
        p->status = USB_RET_NAK;                /* the interrupt pipe: the modem lines do not change */
        return;
    }
    p->status = USB_RET_STALL;
}

static void ad_handle_reset(USBDevice *dev)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(dev);

    s->tx_n = s->rx_n = 0;
    s->ch_1312 = s->ch_0f2c = 0;
    s->baud = 0;
    memset(s->coding, 0, sizeof(s->coding));
    stl_le_p(s->coding, 9600);
    s->coding[6] = 8;
}

static void ad_set_control(Object *obj, const char *value, Error **errp)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(obj);

    if (!strcmp(value, "cable=off")) {
        s->cable_off = true;
    } else if (!strcmp(value, "cable=on")) {
        s->cable_off = false;
    } else {
        error_setg(errp, "control: cable=off or cable=on");
        return;
    }
    ad_tap_note(s, "%s", value);
}

static char *ad_get_status(Object *obj, Error **errp)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(obj);

    return g_strdup_printf("{\"chip\": \"%s\", \"driver\": \"%s\", \"cable\": %s, \"baud\": %u, \"line_baud\": %u, \"passing\": %s, "
                           "\"to_line\": %" PRIu64 ", \"from_line\": %" PRIu64 ", \"dropped\": %" PRIu64 ", \"address\": %d}",
                           ad_chips[s->chip].name, ad_chips[s->chip].driver, s->cable_off ? "false" : "true", s->baud, s->line_baud,
                           ad_on_line(s) ? "true" : "false", s->to_line, s->from_line, s->dropped, s->dev.addr);
}

static bool ad_readable(const char *what, const char *file, Error **errp)
{
    if (file && *file && access(file, R_OK)) {
        error_setg(errp, "%s: cannot read %s", what, file);
        return false;
    }
    return true;
}

static void ad_realize(USBDevice *dev, Error **errp)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(dev);
    const char *id = DEVICE(dev)->id;
    int i;

    s->chip = -1;
    for (i = 0; i < CHIP_N; i++) {
        if (!g_strcmp0(s->chip_name ? s->chip_name : "ch340", ad_chips[i].name)) {
            s->chip = i;
        }
    }
    if (s->chip < 0) {
        error_setg(errp, "chip: ch340, ft232r, cp2102 or cdc-acm");
        return;
    }
    if (!qemu_chr_fe_backend_connected(&s->line)) {
        g_autofree char *name = NULL;

        if (!id) {
            error_setg(errp, "an adapter that makes its own line wants an id");
            return;
        }
        if (!ad_readable("boxes", s->boxes, errp)) {
            return;
        }
        name = g_strdup_printf("%s-bus", id);
        if (qemu_chr_find(name)) {
            error_setg(errp, "there is a character device \"%s\" already", name);
            return;
        }
        if (s->units && *s->units) {
            g_auto(GStrv) ids = g_strsplit(s->units, ":", -1);

            for (i = 0; ids[i]; i++) {
                if (!qemu_chr_find(ids[i])) {
                    error_setg(errp, "units: no character device \"%s\"", ids[i]);
                    return;
                }
            }
        }
        s->own = t113_rs485_new_named(name, NULL, false, NULL);
        t113_rs485_cfs(s->own, s->boxes, s->link, s->store);
        if (s->units && *s->units) {
            g_auto(GStrv) ids = g_strsplit(s->units, ":", -1);

            for (i = 0; ids[i]; i++) {
                t113_rs485_far(s->own, qemu_chr_find(ids[i]));
            }
        }
        if (!qemu_chr_fe_init(&s->line, s->own, errp)) {
            object_unparent(OBJECT(s->own));
            s->own = NULL;
            return;
        }
    }
    dev->usb_desc = &ad_desc[s->chip];
    usb_desc_init(dev);
    if (s->tap_file && *s->tap_file) {
        s->tap = fopen(s->tap_file, "a");
        if (!s->tap) {
            warn_report("tap: cannot write %s", s->tap_file);
        }
    }
    s->tap_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ad_tap_timer, s);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ad_timer, s);
    qemu_chr_fe_set_handlers(&s->line, ad_can_receive, ad_receive, NULL, NULL, s, NULL, true);
    ad_handle_reset(dev);
    ad_tap_note(s, "plugged in: %s (%04x:%04x, Linux's %s), the line at %u baud", ad_chips[s->chip].name,
                ad_desc[s->chip].id.idVendor, ad_desc[s->chip].id.idProduct, ad_chips[s->chip].driver, s->line_baud);
}

static void ad_unrealize(USBDevice *dev)
{
    UsbAdapter *s = SCRIBBLER_USB_SERIAL(dev);

    ad_tap_note(s, "pulled out");
    timer_free(s->timer);
    timer_free(s->tap_timer);
    if (s->tap) {
        fclose(s->tap);
        s->tap = NULL;
    }
    qemu_chr_fe_deinit(&s->line, false);
    if (s->own) {
        object_unparent(OBJECT(s->own));
        s->own = NULL;
    }
}

static const Property ad_properties[] = {
    DEFINE_PROP_STRING("chip", UsbAdapter, chip_name),
    DEFINE_PROP_CHR("chardev", UsbAdapter, line),
    DEFINE_PROP_STRING("boxes", UsbAdapter, boxes),
    DEFINE_PROP_STRING("link", UsbAdapter, link),
    DEFINE_PROP_STRING("store", UsbAdapter, store),
    DEFINE_PROP_STRING("units", UsbAdapter, units),
    DEFINE_PROP_STRING("tap", UsbAdapter, tap_file),
    DEFINE_PROP_UINT32("line-baud", UsbAdapter, line_baud, 230400),
};

static void ad_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = ad_realize;
    uc->unrealize = ad_unrealize;
    uc->product_desc = "USB serial adapter with an RS-485 line";
    uc->handle_reset = ad_handle_reset;
    uc->handle_control = ad_handle_control;
    uc->handle_data = ad_handle_data;
    dc->desc = "A USB-to-serial adapter (CH340, FT232R, CP2102 or CDC ACM) with an RS-485 line of filament units behind it";
    dc->hotpluggable = true;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    device_class_set_props(dc, ad_properties);
    object_class_property_add_str(oc, "control", NULL, ad_set_control);
    object_class_property_add_str(oc, "status", ad_get_status, NULL);
}

static const TypeInfo ad_type_info = {
    .name = TYPE_SCRIBBLER_USB_SERIAL,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(UsbAdapter),
    .class_init = ad_class_init,
};

static void ad_register_types(void)
{
    type_register_static(&ad_type_info);
}

type_init(ad_register_types)
