/*
 * A USB 2.0 (high-speed) hub: "scribbler-usb2-hub".
 *
 * QEMU's own usb-hub is a USB 1.1 hub: everything behind it runs at full speed (12 Mb/s),
 * however fast the controller in front.  The boards this stands for have a high-speed hub
 * (the K1 family's and the Nebula Pad's X2000 has one on the board in front of its only USB
 * port: Creality's udev rules name devices 1-1.N).  To the guest this is a real USB 2.0 hub:
 * - device descriptor bcdUSB 0x0200, class 9, protocol 1 (single transaction translator) at
 *   high speed, 0 at full speed; a device qualifier and the other-speed configuration (QEMU's
 *   descriptor code makes both from the two speeds' descriptions);
 * - the hub descriptor of USB 2.0 11.23.2.1: individual port power switching and over-current
 *   reporting, TT think time 8 full-speed bit times, no port indicators;
 * - its ports take low-, full- and high-speed devices; GetPortStatus says high speed (bit 10)
 *   or low speed (bit 9) as the device has it;
 * - the transaction translator's requests (CLEAR_TT_BUFFER, RESET_TT, GET_TT_STATE, STOP_TT)
 *   are taken.  The split transactions themselves - start split, complete split - are the host
 *   controller's to carry out, as on the wire: QEMU passes packets straight to a device by its
 *   address, so the controller (hcd-dwc2's split handling) acts as hub and translator at once;
 *   it does control, bulk and interrupt splits, not isochronous ones.
 * On a full-speed port (behind QEMU's usb-hub) it is a full-speed hub, as real ones are: its
 * ports then take low- and full-speed devices only.
 *
 * What it simplifies: power switching is instant (no bPwrOn2PwrGood wait of its own, the
 * guest waits as told), a reset ends at once, over-current never happens, the TT has no
 * buffers to clear, port indicators and test modes are not there.
 *
 * Stand-alone test of the descriptor and the port state machine:
 *   cc -DSCRIBBLER_USB2_HUB_TEST -o /tmp/u2hub scribbler_usb2_hub.c && /tmp/u2hub
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_USB2_HUB_TEST
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qom/object.h"
#else
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#endif

/* ---- the hub's own logic, plain C (the stand-alone test runs it) ---- */

#define U2_MAX_PORTS        15

#define U2_STAT_CONNECTION  0x0001
#define U2_STAT_ENABLE      0x0002
#define U2_STAT_SUSPEND     0x0004
#define U2_STAT_OVERCURRENT 0x0008
#define U2_STAT_RESET       0x0010
#define U2_STAT_POWER       0x0100
#define U2_STAT_LOW_SPEED   0x0200
#define U2_STAT_HIGH_SPEED  0x0400

/* port features (USB 2.0 table 11-17) */
#define U2_F_CONNECTION     0
#define U2_F_ENABLE         1
#define U2_F_SUSPEND        2
#define U2_F_OVERCURRENT    3
#define U2_F_RESET          4
#define U2_F_POWER          8
#define U2_F_LOWSPEED       9
#define U2_F_C_CONNECTION   16
#define U2_F_C_ENABLE       17
#define U2_F_C_SUSPEND      18
#define U2_F_C_OVERCURRENT  19
#define U2_F_C_RESET        20
#define U2_F_TEST           21
#define U2_F_INDICATOR      22

enum { U2_NONE, U2_LOW, U2_FULL, U2_HIGH };     /* what is plugged into a port */

typedef struct U2Port {
    uint16_t status;
    uint16_t change;
} U2Port;

/* the change bits are the low five status bits' (connection .. reset) */
static void u2_set(U2Port *pt, uint16_t bits)
{
    uint16_t now = bits & ~pt->status;

    pt->status |= bits;
    pt->change |= now & 0x1f;
}

static void u2_clear(U2Port *pt, uint16_t bits)
{
    uint16_t now = bits & pt->status;

    pt->status &= ~bits;
    pt->change |= now & 0x1f;
}

/* the port's view of what is plugged in; true when the guest is to be told */
static bool u2_update(U2Port *pt, int speed)
{
    uint16_t before = pt->change;

    if (!(pt->status & U2_STAT_POWER)) {
        return false;                   /* an unpowered port sees nothing */
    }
    if (speed == U2_NONE) {
        u2_clear(pt, U2_STAT_CONNECTION | U2_STAT_ENABLE | U2_STAT_SUSPEND);
        pt->status &= ~(U2_STAT_LOW_SPEED | U2_STAT_HIGH_SPEED);
    } else {
        u2_set(pt, U2_STAT_CONNECTION);
        pt->status &= ~(U2_STAT_LOW_SPEED | U2_STAT_HIGH_SPEED);
        pt->status |= speed == U2_LOW ? U2_STAT_LOW_SPEED : speed == U2_HIGH ? U2_STAT_HIGH_SPEED : 0;
    }
    return pt->change != before;
}

/* USB 2.0 11.23.2.1; returns its length */
static int u2_hub_descriptor(uint8_t *d, unsigned nports)
{
    unsigned bytes = (nports + 1 + 7) / 8, i, n = 7;

    d[1] = 0x29;
    d[2] = nports;
    d[3] = 0x09;                        /* individual power switching, individual over-current, TT think time 8 */
    d[4] = 0x00;
    d[5] = 0x32;                        /* bPwrOn2PwrGood: 100 ms */
    d[6] = 0x64;                        /* bHubContrCurrent: 100 mA */
    for (i = 0; i < bytes; i++) {
        d[n++] = 0x00;                  /* DeviceRemovable: all removable */
    }
    for (i = 0; i < bytes; i++) {
        d[n++] = 0xff;                  /* PortPwrCtrlMask: 1s, as USB 2.0 asks */
    }
    d[0] = n;
    return n;
}

/*
 * SetPortFeature (set) / ClearPortFeature: 0 done, -1 stall.  *reset: the device on the port
 * is to be reset; *speed is what is plugged in (and stays its speed).
 */
static int u2_port_feature(U2Port *pt, bool set, int feature, int speed, bool *reset)
{
    *reset = false;
    if (set) {
        switch (feature) {
        case U2_F_SUSPEND:
            if (pt->status & U2_STAT_ENABLE) {
                pt->status |= U2_STAT_SUSPEND;
            }
            return 0;
        case U2_F_RESET:
            if (!(pt->status & U2_STAT_POWER)) {
                return 0;
            }
            pt->status &= ~U2_STAT_SUSPEND;
            if (speed != U2_NONE) {
                *reset = true;
                pt->status |= U2_STAT_ENABLE;
            }
            pt->change |= U2_STAT_RESET;        /* C_PORT_RESET: the reset is over (at once) */
            return 0;
        case U2_F_POWER:
            pt->status |= U2_STAT_POWER;
            u2_update(pt, speed);
            return 0;
        case U2_F_TEST:
        case U2_F_INDICATOR:
            return 0;
        }
        return -1;
    }
    switch (feature) {
    case U2_F_ENABLE:
        pt->status &= ~(U2_STAT_ENABLE | U2_STAT_SUSPEND);
        return 0;
    case U2_F_SUSPEND:
        if (pt->status & U2_STAT_SUSPEND) {
            u2_clear(pt, U2_STAT_SUSPEND);      /* resume: C_PORT_SUSPEND once it is done */
        }
        return 0;
    case U2_F_POWER:
        pt->status &= ~(U2_STAT_POWER | U2_STAT_CONNECTION | U2_STAT_ENABLE | U2_STAT_SUSPEND |
                        U2_STAT_LOW_SPEED | U2_STAT_HIGH_SPEED);
        pt->change = 0;
        return 0;
    case U2_F_C_CONNECTION:
        pt->change &= ~U2_STAT_CONNECTION;
        return 0;
    case U2_F_C_ENABLE:
        pt->change &= ~U2_STAT_ENABLE;
        return 0;
    case U2_F_C_SUSPEND:
        pt->change &= ~U2_STAT_SUSPEND;
        return 0;
    case U2_F_C_OVERCURRENT:
        pt->change &= ~U2_STAT_OVERCURRENT;
        return 0;
    case U2_F_C_RESET:
        pt->change &= ~U2_STAT_RESET;
        return 0;
    case U2_F_INDICATOR:
        return 0;
    }
    return -1;
}

/* the status change endpoint: bytes of the bitmap, 0 when nothing changed (NAK) */
static int u2_change_bitmap(const U2Port *ports, unsigned n, uint8_t *buf)
{
    unsigned bytes = (n + 1 + 7) / 8, i;
    uint32_t bits = 0;

    for (i = 0; i < n; i++) {
        if (ports[i].change) {
            bits |= 1u << (i + 1);
        }
    }
    if (!bits) {
        return 0;
    }
    for (i = 0; i < bytes; i++) {
        buf[i] = bits >> (8 * i);
    }
    return bytes;
}

#ifndef SCRIBBLER_USB2_HUB_TEST

/* ---- the QEMU device ---- */

#define ClearHubFeature     (0x2000 | USB_REQ_CLEAR_FEATURE)
#define ClearPortFeature    (0x2300 | USB_REQ_CLEAR_FEATURE)
#define GetHubDescriptor    (0xa000 | USB_REQ_GET_DESCRIPTOR)
#define GetHubStatus        (0xa000 | USB_REQ_GET_STATUS)
#define GetPortStatus       (0xa300 | USB_REQ_GET_STATUS)
#define SetHubFeature       (0x2000 | USB_REQ_SET_FEATURE)
#define SetPortFeature      (0x2300 | USB_REQ_SET_FEATURE)
#define ClearTTBuffer       0x2308
#define ResetTT             0x2309
#define GetTTState          0xa30a
#define StopTT              0x230b

typedef struct U2HubPort {
    USBPort port;
    U2Port st;
} U2HubPort;

struct U2HubState {
    USBDevice dev;
    USBEndpoint *intr;
    uint32_t num_ports;
    U2HubPort ports[U2_MAX_PORTS];
};

#define TYPE_SCRIBBLER_USB2_HUB "scribbler-usb2-hub"
OBJECT_DECLARE_SIMPLE_TYPE(U2HubState, SCRIBBLER_USB2_HUB)

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
    STR_SERIALNUMBER,
};

static const USBDescStrings u2_strings = {
    [STR_MANUFACTURER] = "scribbler",
    [STR_PRODUCT]      = "USB 2.0 Hub",
    [STR_SERIALNUMBER] = "1",
};

static const USBDescIface u2_iface_hs = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HUB,
    .bInterfaceProtocol = 0,            /* single TT */
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 0x01,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = (U2_MAX_PORTS + 1 + 7) / 8,
            .bInterval        = 0x0c,   /* 2^11 microframes: 256 ms */
        },
    }
};

static const USBDescIface u2_iface_fs = {
    .bInterfaceNumber   = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HUB,
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 0x01,
            .bmAttributes     = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize   = (U2_MAX_PORTS + 1 + 7) / 8,
            .bInterval        = 0xff,
        },
    }
};

static const USBDescDevice u2_device_hs = {
    .bcdUSB             = 0x0200,
    .bDeviceClass       = USB_CLASS_HUB,
    .bDeviceProtocol    = 1,            /* single TT */
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER | USB_CFG_ATT_WAKEUP,
            .nif = 1,
            .ifs = &u2_iface_hs,
        },
    },
};

static const USBDescDevice u2_device_fs = {
    .bcdUSB             = 0x0200,
    .bDeviceClass       = USB_CLASS_HUB,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces      = 1,
            .bConfigurationValue = 1,
            .bmAttributes        = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER | USB_CFG_ATT_WAKEUP,
            .nif = 1,
            .ifs = &u2_iface_fs,
        },
    },
};

static const USBDesc u2_desc = {
    .id = {
        .idVendor      = 0x46f4,        /* QEMU's vendor ID, as its own devices */
        .idProduct     = 0x0002,
        .bcdDevice     = 0x0100,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIALNUMBER,
    },
    .full = &u2_device_fs,
    .high = &u2_device_hs,
    .str  = u2_strings,
};

static int u2_speed_of(USBPort *port)
{
    USBDevice *d = port->dev;

    if (!d || !d->attached) {
        return U2_NONE;
    }
    return d->speed == USB_SPEED_LOW ? U2_LOW : d->speed == USB_SPEED_FULL ? U2_FULL : U2_HIGH;
}

static void u2_attach(USBPort *port1)
{
    U2HubState *s = port1->opaque;
    U2HubPort *port = &s->ports[port1->index];

    if (u2_update(&port->st, u2_speed_of(port1))) {
        usb_wakeup(s->intr, 0);
    }
}

static void u2_detach(USBPort *port1)
{
    U2HubState *s = port1->opaque;
    U2HubPort *port = &s->ports[port1->index];

    /* upstream (the controller) lets go of what it had going with the device */
    s->dev.port->ops->child_detach(s->dev.port, port1->dev);
    u2_update(&port->st, U2_NONE);
    usb_wakeup(s->intr, 0);
}

static void u2_child_detach(USBPort *port1, USBDevice *child)
{
    U2HubState *s = port1->opaque;

    s->dev.port->ops->child_detach(s->dev.port, child);
}

static void u2_wakeup(USBPort *port1)
{
    U2HubState *s = port1->opaque;
    U2HubPort *port = &s->ports[port1->index];

    if (port->st.status & U2_STAT_SUSPEND) {
        u2_clear(&port->st, U2_STAT_SUSPEND);
        usb_wakeup(s->intr, 0);
    }
}

static void u2_complete(USBPort *port, USBPacket *packet)
{
    U2HubState *s = port->opaque;

    /* the packet was the controller's: back to it (QEMU's usb-hub does the same) */
    s->dev.port->ops->complete(s->dev.port, packet);
}

static USBDevice *u2_find_device(USBDevice *dev, uint8_t addr)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    int i;

    for (i = 0; i < s->num_ports; i++) {
        USBDevice *d;

        if (!(s->ports[i].st.status & U2_STAT_ENABLE)) {
            continue;
        }
        d = usb_find_device(&s->ports[i].port, addr);
        if (d) {
            return d;
        }
    }
    return NULL;
}

static void u2_handle_reset(USBDevice *dev)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    int i;

    /* a reset hub has its ports switched off; the guest switches them on (SetPortFeature POWER) */
    for (i = 0; i < s->num_ports; i++) {
        s->ports[i].st.status = 0;
        s->ports[i].st.change = 0;
    }
}

static void u2_handle_control(USBDevice *dev, USBPacket *p, int request, int value,
                              int index, int length, uint8_t *data)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    unsigned n = index - 1;
    bool reset;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
        if (value == 0 && index != 0x81) {
            goto fail;
        }
        break;
    case GetHubStatus:
        memset(data, 0, 4);
        p->actual_length = 4;
        break;
    case GetPortStatus:
        if ((index & 0xff) == 0 || n >= s->num_ports) {
            goto fail;
        }
        data[0] = s->ports[n].st.status;
        data[1] = s->ports[n].st.status >> 8;
        data[2] = s->ports[n].st.change;
        data[3] = s->ports[n].st.change >> 8;
        p->actual_length = 4;
        break;
    case SetHubFeature:
    case ClearHubFeature:
        if (value != 0 && value != 1) {     /* C_HUB_LOCAL_POWER, C_HUB_OVER_CURRENT */
            goto fail;
        }
        break;
    case SetPortFeature:
    case ClearPortFeature:
        n = (index & 0xff) - 1;             /* the selector of PORT_TEST / PORT_INDICATOR is in the high byte */
        if (n >= s->num_ports) {
            goto fail;
        }
        if (u2_port_feature(&s->ports[n].st, request == SetPortFeature, value,
                            u2_speed_of(&s->ports[n].port), &reset) < 0) {
            goto fail;
        }
        if (reset) {
            usb_device_reset(s->ports[n].port.dev);
        }
        if (s->ports[n].st.change) {
            usb_wakeup(s->intr, 0);
        }
        break;
    case GetHubDescriptor:
        if ((value >> 8) != 0x29) {
            goto fail;
        }
        p->actual_length = u2_hub_descriptor(data, s->num_ports);
        break;
    case ClearTTBuffer:
    case ResetTT:
    case StopTT:
        break;                              /* the translator keeps no transaction of its own */
    case GetTTState:
        p->actual_length = 0;
        break;
    default:
    fail:
        p->status = USB_RET_STALL;
        break;
    }
}

static void u2_handle_data(USBDevice *dev, USBPacket *p)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    uint8_t buf[4];
    int n;

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }
    {
        U2Port st[U2_MAX_PORTS];
        int i;

        for (i = 0; i < s->num_ports; i++) {
            st[i] = s->ports[i].st;
        }
        n = u2_change_bitmap(st, s->num_ports, buf);
    }
    if (!n) {
        p->status = USB_RET_NAK;
        return;
    }
    if (p->iov.size < n) {
        n = p->iov.size;
    }
    usb_packet_copy(p, buf, n);
}

static void u2_unrealize(USBDevice *dev)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    int i;

    for (i = 0; i < s->num_ports; i++) {
        usb_unregister_port(usb_bus_from_device(dev), &s->ports[i].port);
    }
}

static USBPortOps u2_port_ops = {
    .attach       = u2_attach,
    .detach       = u2_detach,
    .child_detach = u2_child_detach,
    .wakeup       = u2_wakeup,
    .complete     = u2_complete,
};

static void u2_realize(USBDevice *dev, Error **errp)
{
    U2HubState *s = SCRIBBLER_USB2_HUB(dev);
    int speedmask = USB_SPEED_MASK_LOW | USB_SPEED_MASK_FULL;
    int i;

    if (s->num_ports < 1 || s->num_ports > U2_MAX_PORTS) {
        error_setg(errp, "ports (%u) out of range (1..%d)", s->num_ports, U2_MAX_PORTS);
        return;
    }
    if (dev->port->hubcount == 5) {
        error_setg(errp, "usb hub chain too deep");
        return;
    }
    /* behind a full-speed port it is a full-speed hub: its ports cannot give high speed */
    if (dev->port->speedmask & USB_SPEED_MASK_HIGH) {
        speedmask |= USB_SPEED_MASK_HIGH;
    }
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->intr = usb_ep_get(dev, USB_TOKEN_IN, 1);
    for (i = 0; i < s->num_ports; i++) {
        usb_register_port(usb_bus_from_device(dev), &s->ports[i].port, s, i, &u2_port_ops, speedmask);
        usb_port_location(&s->ports[i].port, dev->port, i + 1);
    }
    u2_handle_reset(dev);
}

static const VMStateDescription u2_vmstate_port = {
    .name = "scribbler-usb2-hub-port",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(st.status, U2HubPort),
        VMSTATE_UINT16(st.change, U2HubPort),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription u2_vmstate = {
    .name = "scribbler-usb2-hub",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(dev, U2HubState),
        VMSTATE_STRUCT_ARRAY(ports, U2HubState, U2_MAX_PORTS, 0, u2_vmstate_port, U2HubPort),
        VMSTATE_END_OF_LIST()
    },
};

static const Property u2_properties[] = {
    DEFINE_PROP_UINT32("ports", U2HubState, num_ports, 4),
};

static void u2_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize        = u2_realize;
    uc->product_desc   = "USB 2.0 Hub";
    uc->usb_desc       = &u2_desc;
    uc->find_device    = u2_find_device;
    uc->handle_attach  = usb_desc_attach;   /* the descriptors of the speed it is attached at */
    uc->handle_reset   = u2_handle_reset;
    uc->handle_control = u2_handle_control;
    uc->handle_data    = u2_handle_data;
    uc->unrealize      = u2_unrealize;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    dc->desc = "USB 2.0 high-speed hub with a single transaction translator (ports=1..15, default 4)";
    dc->fw_name = "hub";
    dc->vmsd = &u2_vmstate;
    device_class_set_props(dc, u2_properties);
}

static const TypeInfo u2_info = {
    .name          = TYPE_SCRIBBLER_USB2_HUB,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(U2HubState),
    .class_init    = u2_class_init,
};

static void u2_register_types(void)
{
    type_register_static(&u2_info);
}

type_init(u2_register_types)

#else /* SCRIBBLER_USB2_HUB_TEST */

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    uint8_t d[32], b[4];
    U2Port pt = { 0 }, ports[8];
    bool reset;
    int n;

    /* hub descriptor, 4 and 8 ports */
    n = u2_hub_descriptor(d, 4);
    CHECK(n == 9 && d[0] == 9 && d[1] == 0x29 && d[2] == 4 && d[3] == 0x09 && d[4] == 0);
    CHECK(d[7] == 0x00 && d[8] == 0xff);
    n = u2_hub_descriptor(d, 8);
    CHECK(n == 11 && d[2] == 8 && d[7] == 0 && d[8] == 0 && d[9] == 0xff && d[10] == 0xff);
    n = u2_hub_descriptor(d, 15);
    CHECK(n == 11);

    /* an unpowered port sees nothing; power on: connection with its change */
    CHECK(!u2_update(&pt, U2_HIGH));
    CHECK(pt.status == 0 && pt.change == 0);
    CHECK(u2_port_feature(&pt, true, U2_F_POWER, U2_HIGH, &reset) == 0 && !reset);
    CHECK(pt.status == (U2_STAT_POWER | U2_STAT_CONNECTION | U2_STAT_HIGH_SPEED));
    CHECK(pt.change == U2_STAT_CONNECTION);
    CHECK(u2_port_feature(&pt, false, U2_F_C_CONNECTION, U2_HIGH, &reset) == 0 && pt.change == 0);

    /* reset: the device is reset, the port enabled, C_PORT_RESET */
    CHECK(u2_port_feature(&pt, true, U2_F_RESET, U2_HIGH, &reset) == 0 && reset);
    CHECK(pt.status & U2_STAT_ENABLE);
    CHECK(pt.change == U2_STAT_RESET);
    CHECK(!(pt.status & U2_STAT_RESET));
    CHECK(u2_port_feature(&pt, false, U2_F_C_RESET, U2_HIGH, &reset) == 0 && pt.change == 0);

    /* suspend and resume (C_PORT_SUSPEND when it is over) */
    CHECK(u2_port_feature(&pt, true, U2_F_SUSPEND, U2_HIGH, &reset) == 0 && (pt.status & U2_STAT_SUSPEND));
    CHECK(u2_port_feature(&pt, false, U2_F_SUSPEND, U2_HIGH, &reset) == 0 && !(pt.status & U2_STAT_SUSPEND));
    CHECK(pt.change == U2_STAT_SUSPEND);
    u2_port_feature(&pt, false, U2_F_C_SUSPEND, U2_HIGH, &reset);

    /* unplugged: connection and enable go, with their changes; speed bits go */
    CHECK(u2_update(&pt, U2_NONE));
    CHECK(pt.status == U2_STAT_POWER);
    CHECK(pt.change == (U2_STAT_CONNECTION | U2_STAT_ENABLE));
    pt.change = 0;

    /* full and low speed */
    CHECK(u2_update(&pt, U2_FULL) && !(pt.status & (U2_STAT_LOW_SPEED | U2_STAT_HIGH_SPEED)));
    pt.status &= ~U2_STAT_CONNECTION;
    pt.change = 0;
    CHECK(u2_update(&pt, U2_LOW) && (pt.status & U2_STAT_LOW_SPEED));

    /* reset with nothing in: not enabled, still C_PORT_RESET */
    pt = (U2Port){ .status = U2_STAT_POWER };
    CHECK(u2_port_feature(&pt, true, U2_F_RESET, U2_NONE, &reset) == 0 && !reset && !(pt.status & U2_STAT_ENABLE));
    CHECK(pt.change == U2_STAT_RESET);

    /* power off: everything goes */
    pt = (U2Port){ .status = U2_STAT_POWER | U2_STAT_CONNECTION | U2_STAT_ENABLE | U2_STAT_HIGH_SPEED, .change = 1 };
    CHECK(u2_port_feature(&pt, false, U2_F_POWER, U2_HIGH, &reset) == 0 && pt.status == 0 && pt.change == 0);

    /* unknown features stall */
    CHECK(u2_port_feature(&pt, true, 30, U2_HIGH, &reset) < 0);
    CHECK(u2_port_feature(&pt, false, U2_F_RESET, U2_HIGH, &reset) < 0);

    /* the change bitmap: bit N for port N; NAK (0) when nothing changed */
    memset(ports, 0, sizeof(ports));
    CHECK(u2_change_bitmap(ports, 4, b) == 0);
    ports[2].change = U2_STAT_CONNECTION;
    CHECK(u2_change_bitmap(ports, 4, b) == 1 && b[0] == 0x08);
    ports[7].change = U2_STAT_RESET;
    CHECK(u2_change_bitmap(ports, 8, b) == 2 && b[0] == 0x08 && b[1] == 0x01);

    printf("%s (%d failed)\n", fails ? "FAILED" : "all passed", fails);
    return fails != 0;
}

#endif
