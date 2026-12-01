/*
 * The K1 family's CFS-C kit at the X2000E board: the USB-to-CAN adapter on the SoC's USB
 * controller, with the kit's CAN bus and devices behind it (cfsc_kit.c) - all in this
 * emulator, nothing of the host's USB or CAN.
 *
 * The adapter (cfs-c.md 3.2: its descriptors read from cfs_usb_can_app.bin): a candleLight,
 * USB 1d50:606f, one vendor interface with a bulk IN pipe 0x81 and a bulk OUT pipe 0x02 - what
 * Linux's gs_usb binds to.  Its requests: HOST_FORMAT, DEVICE_CONFIG (one channel), BT_CONST
 * (candleLight's usual 48 MHz and limits: the adapter's own were not read), BITTIMING (kept,
 * not used: the bus runs at 1 Mbit/s), MODE (start / reset), BERR, TIMESTAMP, IDENTIFY.  A
 * CAN frame is one 20-byte transfer either way: echo_id, can_id, dlc, channel, flags,
 * reserved, 8 data bytes.  Each frame from the host is put on the bus a frame's time after the
 * one before it and sent back on the IN pipe with its echo_id when it is out (that is how the
 * driver counts it sent and frees its slot); frames from the devices come with echo_id
 * ffffffff.  An IN transfer with nothing to give is NAKed (the controller tries again).  The
 * DFU interface of the real adapter is left out (the printer does not use it).
 *
 * Machine options (x2000.c): cfs=FILE the box's description (creality_cfs.c's lines; its
 * version must begin "cfsc"; "module MM" where the cutter module's barrier is), cfs-link=FILE
 * what is shared with the simulated machine (CfsLink: the filament at the printer's switch,
 * where the extruder is), cfs-store=FILE how the box was left.  QOM /machine/cfsc:
 * cfs-control (words: cfs1a=out ... as creality_cfs.c's cfs_control(), cfs_cutter=off|on),
 * cfs-status.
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
#include "qom/object.h"
#include "system/cpu-timers.h"
#include "cfsc_kit.h"
#include "x2000.h"

#define TYPE_X2000_CFSC "x2000-cfsc-adapter"
OBJECT_DECLARE_SIMPLE_TYPE(CfscAdapter, X2000_CFSC)

#define GS_FRAME        20
#define IN_MAX          128
#define BUS_MAX         256

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL, STR_IFACE };

static const USBDescStrings cfsc_strings = {
    [STR_MANUFACTURER] = "bytewerk",
    [STR_PRODUCT] = "candleLight USB to CAN adapter",
    [STR_SERIAL] = "4B3143465343000000000001",  /* made up: "K1CFSC" then 1 */
    [STR_IFACE] = "gs_usb interface",
};

static const USBDescIface cfsc_iface = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 2,
    .bInterfaceClass = 0xff,
    .bInterfaceSubClass = 0xff,
    .bInterfaceProtocol = 0xff,
    .iInterface = STR_IFACE,
    .eps = (USBDescEndpoint[]) {
        { .bEndpointAddress = USB_DIR_IN | 0x01, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 32 },
        { .bEndpointAddress = USB_DIR_OUT | 0x02, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 32 },
    },
};

static const USBDescDevice cfsc_device = {
    .bcdUSB = 0x0200,
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .bmAttributes = USB_CFG_ATT_ONE,
            .bMaxPower = 75,                    /* 150 mA */
            .nif = 1,
            .ifs = &cfsc_iface,
        },
    },
};

static const USBDesc cfsc_desc = {
    .id = {
        .idVendor = 0x1d50,
        .idProduct = 0x606f,
        .bcdDevice = 0x0000,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &cfsc_device,
    .str = cfsc_strings,
};

typedef struct BusItem {
    int64_t due;
    uint8_t frame[GS_FRAME];        /* as it goes to the host */
    bool to_kit;                    /* a frame of the host's: the devices get it then (else: one of theirs) */
    KitCan can;
} BusItem;

struct CfscAdapter {
    USBDevice dev;
    char *cfs_file, *link_file, *store_file;
    Cfs *cfs;
    CfsKit *kit;
    CfsLink *link;
    bool started;
    uint8_t in[IN_MAX][GS_FRAME];
    int in_head, in_n;
    BusItem bus[BUS_MAX];
    int nbus;
    int64_t bus_free_at;            /* when the bus is next free */
    QEMUTimer *timer;
    char stored[4096];
    uint32_t frames_out, frames_in, dropped;
};

static void cfsc_wake_in(CfscAdapter *s)
{
    usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, 1), 0);
}

static void cfsc_to_host(CfscAdapter *s, const uint8_t *frame)
{
    if (s->in_n >= IN_MAX) {
        s->dropped++;
        return;
    }
    memcpy(s->in[(s->in_head + s->in_n) % IN_MAX], frame, GS_FRAME);
    s->in_n++;
}

static void cfsc_queue(CfscAdapter *s, const BusItem *it)
{
    int i;

    if (s->nbus >= BUS_MAX) {
        s->dropped++;
        return;
    }
    for (i = s->nbus; i > 0 && s->bus[i - 1].due > it->due; i--) {
        s->bus[i] = s->bus[i - 1];
    }
    s->bus[i] = *it;
    s->nbus++;
}

/* what the devices say goes on the bus after what is on it already */
static void cfsc_from_kit(CfscAdapter *s, const KitOut *out, int n, int64_t now)
{
    int i;

    for (i = 0; i < n; i++) {
        BusItem it = { 0 };
        int64_t at = now + out[i].delay_ns;

        if (at < s->bus_free_at) {
            at = s->bus_free_at;
        }
        s->bus_free_at = at;
        it.due = at;
        stl_le_p(it.frame, 0xffffffff);
        stl_le_p(it.frame + 4, out[i].f.id);
        it.frame[8] = out[i].f.len;
        memcpy(it.frame + 12, out[i].f.data, out[i].f.len);
        cfsc_queue(s, &it);
    }
}

static void cfsc_link_before(CfscAdapter *s)
{
    if (s->link && s->cfs && qatomic_read(&s->link->machine_seq)) {
        cfs_machine(s->cfs, s->link->e_mm, qatomic_read(&s->link->cuts));
    }
}

static void cfsc_link_after(CfscAdapter *s)
{
    if (s->link && s->cfs) {
        qatomic_set(&s->link->at_toolhead, cfs_at_toolhead(s->cfs));
        qatomic_set(&s->link->box_seq, s->link->box_seq + 1);
    }
    if (s->store_file && s->cfs) {
        char text[sizeof(s->stored)];

        if (cfs_save(s->cfs, text, sizeof(text)) && strcmp(text, s->stored)) {
            FILE *f = fopen(s->store_file, "w");

            if (f) {
                fputs(text, f);
                fclose(f);
            }
            strcpy(s->stored, text);
        }
    }
}

static void cfsc_rearm(CfscAdapter *s, int64_t now)
{
    int64_t at = now + kit_wake(s->kit);

    if (s->nbus && s->bus[0].due < at) {
        at = s->bus[0].due;
    }
    timer_mod(s->timer, at);
}

static void cfsc_timer(void *opaque)
{
    CfscAdapter *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    KitOut out[KIT_OUT_MAX];
    bool woke = false;
    int n;

    cfsc_link_before(s);
    while (s->nbus && s->bus[0].due <= now) {
        BusItem it = s->bus[0];

        memmove(s->bus, s->bus + 1, --s->nbus * sizeof(s->bus[0]));
        if (it.to_kit) {
            n = kit_frame(s->kit, it.due, &it.can, out);
            cfsc_from_kit(s, out, n, it.due);
        }
        if (s->started) {
            cfsc_to_host(s, it.frame);  /* the echo of the host's frame, or a device's frame */
            woke = true;
            s->frames_in += !it.to_kit;
        }
    }
    n = kit_step(s->kit, now, out);
    cfsc_from_kit(s, out, n, now);
    cfsc_link_after(s);
    cfsc_rearm(s, now);
    if (woke) {
        cfsc_wake_in(s);
    }
}

static void cfsc_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    CfscAdapter *s = X2000_CFSC(dev);

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case VendorInterfaceOutRequest | 0:         /* HOST_FORMAT */
    case VendorInterfaceOutRequest | 1:         /* BITTIMING */
    case VendorInterfaceOutRequest | 3:         /* BERR */
    case VendorInterfaceOutRequest | 7:         /* IDENTIFY */
        return;
    case VendorInterfaceOutRequest | 2:         /* MODE: 1 start, 0 reset */
        s->started = length >= 4 && ldl_le_p(data) == 1;
        if (!s->started) {
            s->in_n = 0;
        }
        return;
    case VendorInterfaceRequest | 5:            /* DEVICE_CONFIG: one channel; versions (chosen) */
        memset(data, 0, 12);
        stl_le_p(data + 4, 2);
        stl_le_p(data + 8, 1);
        p->actual_length = MIN(length, 12);
        return;
    case VendorInterfaceRequest | 4: {          /* BT_CONST: candleLight's */
        static const uint32_t bt[10] = { 0, 48000000, 1, 16, 1, 8, 4, 1, 1024, 1 };
        int i;

        for (i = 0; i < 10; i++) {
            stl_le_p(data + 4 * i, bt[i]);
        }
        p->actual_length = MIN(length, 40);
        return;
    }
    case VendorInterfaceRequest | 6:            /* TIMESTAMP */
        stl_le_p(data, (uint32_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000));
        p->actual_length = MIN(length, 4);
        return;
    }
    p->status = USB_RET_STALL;
}

static void cfsc_handle_data(USBDevice *dev, USBPacket *p)
{
    CfscAdapter *s = X2000_CFSC(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (p->pid == USB_TOKEN_OUT && p->ep->nr == 2) {
        uint8_t f[GS_FRAME] = { 0 };
        BusItem it = { 0 };
        uint32_t id;

        usb_packet_copy(p, f, MIN(p->iov.size, GS_FRAME));
        id = ldl_le_p(f + 4);
        if (!s->started || (id & 0xe0000000)) {
            return;                             /* not running; extended, remote and error frames: none on this bus */
        }
        it.can.id = id & 0x7ff;
        it.can.len = MIN(f[8], 8);
        memcpy(it.can.data, f + 12, it.can.len);
        it.to_kit = true;
        memcpy(it.frame, f, GS_FRAME);
        if (s->bus_free_at < now) {
            s->bus_free_at = now;
        }
        s->bus_free_at += kit_frame_ns(it.can.len);
        it.due = s->bus_free_at;
        cfsc_queue(s, &it);
        s->frames_out++;
        cfsc_rearm(s, now);
        return;
    }
    if (p->pid == USB_TOKEN_IN && p->ep->nr == 1) {
        if (!s->in_n) {
            p->status = USB_RET_NAK;
            return;
        }
        usb_packet_copy(p, s->in[s->in_head], MIN(p->iov.size, GS_FRAME));
        s->in_head = (s->in_head + 1) % IN_MAX;
        s->in_n--;
        return;
    }
    p->status = USB_RET_STALL;
}

static void cfsc_handle_reset(USBDevice *dev)
{
    CfscAdapter *s = X2000_CFSC(dev);

    s->started = false;
    s->in_n = 0;
}

static void cfsc_set_control(Object *obj, const char *value, Error **errp)
{
    CfscAdapter *s = X2000_CFSC(obj);
    g_auto(GStrv) words = g_strsplit_set(value, " \t", -1);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    for (i = 0; words[i]; i++) {
        if (!*words[i] || kit_control(s->kit, words[i]) || (s->cfs && cfs_control(s->cfs, now, words[i]))) {
            continue;
        }
        error_setg(errp, "cfs-control: \"%s\" is not something that can be done to the kit", words[i]);
        return;
    }
    cfsc_rearm(s, now);
}

static char *cfsc_get_status(Object *obj, Error **errp)
{
    CfscAdapter *s = X2000_CFSC(obj);
    g_autofree char *boxes = g_malloc0(4096), *module = g_malloc0(512);

    if (s->cfs) {
        cfs_status(s->cfs, boxes, 4096);
    }
    kit_status(s->kit, module, 512);
    return g_strdup_printf("{\"boxes\": %s, \"module\": %s, \"adapter\": {\"started\": %s, \"to_bus\": %u, \"from_bus\": %u, \"dropped\": %u}}",
                           *boxes ? boxes : "null", module, s->started ? "true" : "false", s->frames_out, s->frames_in, s->dropped);
}

static void cfsc_realize(USBDevice *dev, Error **errp)
{
    CfscAdapter *s = X2000_CFSC(dev);

    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    dev->speed = USB_SPEED_FULL;
    if (s->cfs_file && *s->cfs_file) {
        FILE *f = fopen(s->cfs_file, "r");
        char line[256];
        int number = 0;

        if (!f) {
            error_setg(errp, "cfs: cannot read %s", s->cfs_file);
            return;
        }
        s->cfs = cfs_new();
        while (fgets(line, sizeof(line), f)) {
            number++;
            if (!cfs_describe(s->cfs, line)) {
                error_setg(errp, "cfs: %s, line %d: not understood: %s", s->cfs_file, number, g_strchomp(line));
                fclose(f);
                return;
            }
        }
        fclose(f);
        if (!cfs_boxes(s->cfs)) {
            cfs_free(s->cfs);
            s->cfs = NULL;
        }
    }
    if (s->cfs && s->store_file && *s->store_file) {
        FILE *f = fopen(s->store_file, "r");
        char line[256];

        while (f && fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "state ", 6) || !strncmp(line, "left ", 5)) {
                cfs_describe(s->cfs, line);
            }
        }
        if (f) {
            fclose(f);
        }
        cfs_save(s->cfs, s->stored, sizeof(s->stored));
    }
    if (s->link_file && *s->link_file) {
        s->link = cpu_clock_share_file(s->link_file, sizeof(CfsLink));
        if (!s->link) {
            error_setg(errp, "cfs-link: cannot share %s", s->link_file);
            return;
        }
    }
    s->kit = kit_new(s->cfs);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cfsc_timer, s);
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_MS);
}

static void cfsc_unrealize(USBDevice *dev)
{
    CfscAdapter *s = X2000_CFSC(dev);

    timer_free(s->timer);
    kit_free(s->kit);
    if (s->cfs) {
        cfs_free(s->cfs);
    }
}

static const Property cfsc_properties[] = {
    DEFINE_PROP_STRING("cfs", CfscAdapter, cfs_file),
    DEFINE_PROP_STRING("cfs-link", CfscAdapter, link_file),
    DEFINE_PROP_STRING("cfs-store", CfscAdapter, store_file),
};

static void cfsc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = cfsc_realize;
    uc->unrealize = cfsc_unrealize;
    uc->product_desc = "candleLight USB to CAN adapter (CFS-C kit)";
    uc->usb_desc = &cfsc_desc;
    uc->handle_reset = cfsc_handle_reset;
    uc->handle_control = cfsc_handle_control;
    uc->handle_data = cfsc_handle_data;
    dc->desc = "The CFS-C kit's USB-to-CAN adapter, with the kit's CAN bus, box and cutter module behind it";
    device_class_set_props(dc, cfsc_properties);
    object_class_property_add_str(oc, "cfs-control", NULL, cfsc_set_control);
    object_class_property_add_str(oc, "cfs-status", cfsc_get_status, NULL);
}

static const TypeInfo cfsc_type_info = {
    .name = TYPE_X2000_CFSC,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(CfscAdapter),
    .class_init = cfsc_class_init,
};

static void cfsc_register_types(void)
{
    type_register_static(&cfsc_type_info);
}

type_init(cfsc_register_types)
