/*
 * "scribbler-usb-chip": the USB port of a controller chip that another program emulates, as a
 * device in a port of this machine's USB host controller.  It is the board's end of the
 * cable that usb_chip_link.h describes; it has no descriptors and no behaviour of its own:
 * the guest sees what the chip's firmware answers (on the Sovol SV08: Klipper's CDC-ACM
 * device, 1d50:614e, with the chip's number as its serial number).
 *
 *   -chardev socket,id=c,path=...,reconnect-ms=500 -device scribbler-usb-chip,chardev=c,bus=usb-bus.N,port=P
 *
 * - The device is plugged in while the chip says its port is alive ('A'), and pulled out when
 *   it says it is not ('D': the chip was reset) or the socket closes (its emulator is gone).
 * - A bus reset is passed on ('R') with a new generation number; states of before it are ignored.
 * - Bulk and interrupt endpoints: an IN token is answered with the packet the chip has on
 *   offer (then told: 'I'), an OUT packet is taken if the chip has said it has room (then
 *   sent: 'O'), anything else is NAK - and so is everything for an endpoint from the moment
 *   one of its packets has crossed until the chip has said what comes next.  The host
 *   controller asks again in its next frame, or at once if it is one that listens to
 *   usb_wakeup() (our "prompt" OHCI): the chip's word is passed on to it.
 * - Control transfers: QEMU's USB core hands a device the whole request at once.  It is played
 *   to the chip packet by packet - SETUP ('S'), the data stage in packets of the endpoint's
 *   size, the status stage - and the request is completed when the chip has been through it.
 *   The endpoint's packet size is read from the device descriptor as it passes (byte 7), which
 *   is the first thing a host asks for.  SET_ADDRESS is also taken note of here: QEMU's host
 *   controllers find a device by the address its model holds.
 *   A chip that does not go through with a request within a second (of the machine's time)
 *   has stalled it.
 * - An xHCI hands over whole transfers, not packets, and takes no NAK for one that it had
 *   queued behind another: there an OUT transfer that cannot go at once (the chip has no room
 *   yet, or it is longer than a packet) is held, sent on packet by packet as the chip has
 *   room, and then completed.
 * - On an xHCI host the address is the controller's business ("address device"): it sends
 *   SET_ADDRESS itself and wants it done on the spot.  So there that one request is answered at
 *   once and played to the chip afterwards with no packet of the core's behind it; a request
 *   that comes before the chip is through with it waits its turn.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/usb/usb.h"
#include "chardev/char-fe.h"
#include "usb_chip_link.h"

#define TYPE_USB_CHIP_LINK "scribbler-usb-chip"
OBJECT_DECLARE_SIMPLE_TYPE(UsbChipLink, USB_CHIP_LINK)

#define CTL_TIMEOUT_NS  NANOSECONDS_PER_SECOND

enum { CTL_IDLE, CTL_DATA_IN, CTL_DATA_OUT, CTL_STATUS_IN, CTL_STATUS_OUT, CTL_END };

typedef struct UsbChipEp {
    bool known;                     /* the chip has said what this endpoint answers after all that was sent to it */
    uint8_t rx, tx;
    uint8_t len, data[UCL_MAX_PACKET];
    uint16_t sent;                  /* events sent since the bus reset */
} UsbChipEp;

struct UsbChipLink {
    USBDevice dev;
    CharFrontend chr;
    bool alive;                     /* the chip's word */
    uint8_t gen;
    UsbChipEp ep[16];
    UclParser parser;

    /* the control transfer being played to the chip */
    USBPacket *ctl_p;
    int ctl_phase, ctl_result;
    uint8_t ctl_setup[8];
    uint8_t *ctl_data;              /* the core's buffer */
    unsigned ctl_len, ctl_at;
    unsigned mps0;                  /* endpoint 0's packet size */
    bool ctl_own;                   /* the transfer being played has no packet of the core's (an xHCI's SET_ADDRESS) */
    USBPacket *ctl_next;            /* a request that came while that one was being played: it is next */
    uint8_t ctl_next_setup[8];
    uint8_t *ctl_next_data;
    unsigned ctl_next_len;
    bool xhci;                      /* the host controller is an xHCI */
    /* an OUT transfer held, being sent on packet by packet (out_step()) */
    USBPacket *out_p;
    unsigned out_ep, out_len, out_at;
    bool out_sent;                  /* at least one packet of it has gone (one of no bytes is a packet too) */
    uint8_t out_buf[4096];
    QEMUTimer *ctl_timer;
    unsigned stalled, timed_out;    /* counted, for "info qtree"-less debugging through the log */
};

static void link_send(UsbChipLink *s, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    if (type != 'R') {
        s->ep[ep].sent++;
        s->ep[ep].known = false;
    }
    qemu_chr_fe_write_all(&s->chr, msg, ucl_make(msg, type, ep, body, len));
}

/* ---- control transfers ---- */

static void ctl_start(UsbChipLink *s, USBPacket *p, const uint8_t *setup, uint8_t *data, unsigned length);

static void ctl_finish(UsbChipLink *s, int status)
{
    USBPacket *p = s->ctl_p;

    timer_del(s->ctl_timer);
    s->ctl_phase = CTL_IDLE;
    s->ctl_p = NULL;
    if (s->ctl_own) {
        /* our own (an xHCI's SET_ADDRESS, answered long ago): the request that waited behind it goes now */
        s->ctl_own = false;
        if (s->ctl_next) {
            p = s->ctl_next;
            s->ctl_next = NULL;
            ctl_start(s, p, s->ctl_next_setup, s->ctl_next_data, s->ctl_next_len);
        }
        return;
    }
    if (!p) {
        return;
    }
    if (status == USB_RET_SUCCESS && s->ctl_setup[0] == 0 && s->ctl_setup[1] == USB_REQ_SET_ADDRESS) {
        s->dev.addr = s->ctl_setup[2];
    }
    p->status = status;
    p->actual_length = status == USB_RET_SUCCESS && (s->ctl_setup[0] & USB_DIR_IN) ? s->ctl_at : 0;
    usb_generic_async_ctrl_complete(&s->dev, p);
}

/* as far as the chip's last word lets it go */
static void ctl_step(UsbChipLink *s)
{
    UsbChipEp *e = &s->ep[0];

    while (s->ctl_phase != CTL_IDLE && s->ctl_phase != CTL_END && e->known) {
        unsigned n;

        switch (s->ctl_phase) {
        case CTL_DATA_IN:
            if (e->tx == UCL_STALL) {
                s->ctl_result = USB_RET_STALL;
                s->ctl_phase = CTL_END;
                break;
            }
            if (e->tx != UCL_VALID) {
                return;
            }
            n = MIN(e->len, s->ctl_len - s->ctl_at);
            memcpy(s->ctl_data + s->ctl_at, e->data, n);
            if (s->ctl_at == 0 && n >= 8 && s->ctl_setup[0] == 0x80 && s->ctl_setup[1] == USB_REQ_GET_DESCRIPTOR &&
                s->ctl_setup[3] == USB_DT_DEVICE && e->data[7] >= 8 && e->data[7] <= UCL_MAX_PACKET) {
                s->mps0 = e->data[7];
            }
            s->ctl_at += n;
            if (e->len < s->mps0 || s->ctl_at >= s->ctl_len) {
                s->ctl_phase = CTL_STATUS_OUT;
            }
            link_send(s, 'I', 0, NULL, 0);
            break;
        case CTL_DATA_OUT:
            if (e->rx == UCL_STALL) {
                s->ctl_result = USB_RET_STALL;
                s->ctl_phase = CTL_END;
                break;
            }
            if (e->rx != UCL_VALID) {
                return;
            }
            n = MIN(s->mps0, s->ctl_len - s->ctl_at);
            link_send(s, 'O', 0, s->ctl_data + s->ctl_at, n);
            s->ctl_at += n;
            if (s->ctl_at >= s->ctl_len) {
                s->ctl_phase = CTL_STATUS_IN;
            }
            break;
        case CTL_STATUS_IN:
            if (e->tx == UCL_STALL) {
                s->ctl_result = USB_RET_STALL;
                s->ctl_phase = CTL_END;
                break;
            }
            if (e->tx != UCL_VALID) {
                return;
            }
            link_send(s, 'I', 0, NULL, 0);
            s->ctl_result = USB_RET_SUCCESS;
            s->ctl_phase = CTL_END;
            break;
        case CTL_STATUS_OUT:
            if (e->rx == UCL_STALL) {
                s->ctl_result = USB_RET_STALL;
                s->ctl_phase = CTL_END;
                break;
            }
            if (e->rx != UCL_VALID) {
                return;
            }
            link_send(s, 'O', 0, NULL, 0);
            s->ctl_result = USB_RET_SUCCESS;
            s->ctl_phase = CTL_END;
            break;
        }
    }
    if (s->ctl_phase == CTL_END) {
        if (s->ctl_result == USB_RET_STALL) {
            s->stalled++;
        }
        ctl_finish(s, s->ctl_result);
    }
}

static void ctl_timeout(void *opaque)
{
    UsbChipLink *s = opaque;

    if (s->ctl_p || s->ctl_own) {
        s->timed_out++;
        ctl_finish(s, USB_RET_STALL);
    }
}

static void ctl_start(UsbChipLink *s, USBPacket *p, const uint8_t *setup, uint8_t *data, unsigned length)
{
    memcpy(s->ctl_setup, setup, 8);
    s->ctl_p = p;
    s->ctl_data = data;
    s->ctl_len = length;
    s->ctl_at = 0;
    s->ctl_phase = !length ? CTL_STATUS_IN : s->ctl_setup[0] & USB_DIR_IN ? CTL_DATA_IN : CTL_DATA_OUT;
    link_send(s, 'S', 0, s->ctl_setup, 8);
    timer_mod(s->ctl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CTL_TIMEOUT_NS);
}

static void link_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);

    if (!s->alive || s->ctl_p || s->ctl_next) {
        p->status = USB_RET_STALL;
        return;
    }
    if (s->ctl_own) {
        /* the chip is still at our own request: this one after it */
        s->ctl_next = p;
        memcpy(s->ctl_next_setup, dev->setup_buf, 8);
        s->ctl_next_data = data;
        s->ctl_next_len = length;
        p->status = USB_RET_ASYNC;
        return;
    }
    if (s->xhci && request == (DeviceOutRequest | USB_REQ_SET_ADDRESS)) {
        /* an xHCI's "address device": done as far as the controller goes, the chip is told in its own time */
        s->dev.addr = value;
        s->ctl_own = true;
        ctl_start(s, NULL, dev->setup_buf, NULL, 0);
        return;
    }
    p->status = USB_RET_ASYNC;
    ctl_start(s, p, dev->setup_buf, data, length);
}

static void link_cancel_packet(USBDevice *dev, USBPacket *p)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);

    if (s->ctl_next == p) {
        s->ctl_next = NULL;
    }
    if (s->out_p == p) {
        s->out_p = NULL;
    }
    if (s->ctl_p == p) {
        timer_del(s->ctl_timer);
        s->ctl_p = NULL;
        s->ctl_phase = CTL_IDLE;
    }
}

/* ---- the other endpoints ---- */

/* the transfer held: its next packet if the chip takes one now; after the last, the transfer is done */
static void out_step(UsbChipLink *s)
{
    UsbChipEp *e = &s->ep[s->out_ep];
    USBPacket *p = s->out_p;

    if (!p || !e->known) {
        return;
    }
    if (e->rx == UCL_STALL) {
        s->out_p = NULL;
        p->status = USB_RET_STALL;
        usb_packet_complete(&s->dev, p);
        return;
    }
    if (s->out_at < s->out_len || !s->out_sent) {
        unsigned n = MIN(UCL_MAX_PACKET, s->out_len - s->out_at);

        if (e->rx != UCL_VALID) {
            return;
        }
        link_send(s, 'O', s->out_ep, s->out_buf + s->out_at, n);
        s->out_at += n;
        s->out_sent = true;
    }
    if (s->out_at >= s->out_len) {
        s->out_p = NULL;
        p->status = USB_RET_SUCCESS;
        p->actual_length = s->out_len;
        usb_packet_complete(&s->dev, p);
    }
}

static void link_handle_data(USBDevice *dev, USBPacket *p)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);
    UsbChipEp *e = &s->ep[p->ep->nr & 15];

    if (s->alive && s->xhci && p->pid == USB_TOKEN_OUT && !s->out_p && p->iov.size <= sizeof(s->out_buf) &&
        (!e->known || e->rx == UCL_NAK || p->iov.size > UCL_MAX_PACKET)) {
        /* an xHCI's transfer that cannot go whole now: held, sent as the chip takes it (out_step()) */
        s->out_len = p->iov.size;
        s->out_at = 0;
        s->out_sent = false;
        s->out_ep = p->ep->nr & 15;
        usb_packet_copy(p, s->out_buf, s->out_len);
        p->actual_length = 0;
        s->out_p = p;
        p->status = USB_RET_ASYNC;
        if (e->known && e->rx == UCL_VALID) {
            link_send(s, 'O', s->out_ep, s->out_buf, UCL_MAX_PACKET);   /* (longer than a packet: its first) */
            s->out_at = UCL_MAX_PACKET;
            s->out_sent = true;
        }
        return;
    }
    if (!s->alive || !e->known) {
        p->status = USB_RET_NAK;
        return;
    }
    switch (p->pid) {
    case USB_TOKEN_IN:
        if (e->tx == UCL_STALL) {
            p->status = USB_RET_STALL;
        } else if (e->tx != UCL_VALID) {
            p->status = USB_RET_NAK;
        } else if (e->len > p->iov.size) {
            p->status = USB_RET_BABBLE;
        } else {
            usb_packet_copy(p, e->data, e->len);
            link_send(s, 'I', p->ep->nr, NULL, 0);
        }
        break;
    case USB_TOKEN_OUT:
        if (e->rx == UCL_STALL) {
            p->status = USB_RET_STALL;
        } else if (e->rx != UCL_VALID) {
            p->status = USB_RET_NAK;
        } else if (p->iov.size > UCL_MAX_PACKET) {
            p->status = USB_RET_BABBLE;         /* this host controller sends packets, not transfers: not seen */
        } else {
            uint8_t buf[UCL_MAX_PACKET];
            unsigned n = p->iov.size;

            usb_packet_copy(p, buf, n);
            link_send(s, 'O', p->ep->nr, buf, n);
        }
        break;
    default:
        p->status = USB_RET_STALL;
        break;
    }
}

/* ---- the cable ---- */

static void link_forget(UsbChipLink *s)
{
    memset(s->ep, 0, sizeof(s->ep));
    s->mps0 = 8;
    if (s->ctl_p || s->ctl_own) {
        /* the request in flight is over; said to the host controller from the main loop, not from in here */
        s->ctl_phase = CTL_END;
        timer_mod(s->ctl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void link_handle_reset(USBDevice *dev)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);

    link_forget(s);
    s->dev.addr = 0;
    s->gen++;
    link_send(s, 'R', 0, &s->gen, 1);
}

static void link_plug(UsbChipLink *s, bool in)
{
    if (s->dev.attached) {
        usb_device_detach(&s->dev);             /* (also when it says "alive" again: it has started over) */
    }
    s->alive = in;
    link_forget(s);
    if (in) {
        usb_device_attach(&s->dev, &error_abort);
    }
}

static void link_message(UsbChipLink *s, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    UsbChipEp *e = &s->ep[ep & 15];

    switch (type) {
    case 'A':
        link_plug(s, true);
        break;
    case 'D':
        link_plug(s, false);
        break;
    case 'E':
        if (len < 5 || body[0] != s->gen || (body[1] | body[2] << 8) != e->sent) {
            break;                              /* of before something it has not seen yet */
        }
        e->rx = body[3];
        e->tx = body[4];
        e->len = len - 5;
        memcpy(e->data, body + 5, e->len);
        e->known = true;
        if ((ep & 15) == 0) {
            ctl_step(s);
        } else if (s->out_p && s->out_ep == (ep & 15)) {
            out_step(s);
        } else if (s->dev.attached) {
            /* something the guest may be waiting for: its controller need not wait for its next frame to ask again */
            if (e->tx != UCL_NAK) {
                usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, ep & 15), 0);
            }
            if (e->rx != UCL_NAK) {
                usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_OUT, ep & 15), 0);
            }
        }
        break;
    }
}

static int link_can_receive(void *opaque)
{
    return 4096;
}

static void link_receive(void *opaque, const uint8_t *buf, int size)
{
    UsbChipLink *s = opaque;
    unsigned body;

    while (ucl_parse(&s->parser, &buf, &size, &body)) {
        link_message(s, s->parser.buf[0], s->parser.buf[1], s->parser.buf + UCL_HEADER, body);
    }
}

static void link_event(void *opaque, QEMUChrEvent event)
{
    UsbChipLink *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        s->parser.len = s->parser.skip = 0;
        link_plug(s, false);
    }
}

static void link_realize(USBDevice *dev, Error **errp)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "scribbler-usb-chip: give the cable to the chip's emulator, chardev=ID");
        return;
    }
    dev->auto_attach = 0;                       /* plugged in when the chip says it is there */
    dev->speed = USB_SPEED_FULL;
    dev->speedmask = USB_SPEED_MASK_FULL;
    s->mps0 = 8;
    s->xhci = object_dynamic_cast(OBJECT(usb_bus_from_device(dev)->qbus.parent), "sysbus-xhci") ||
              object_dynamic_cast(OBJECT(usb_bus_from_device(dev)->qbus.parent), "pci-xhci");
    s->ctl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ctl_timeout, s);
    qemu_chr_fe_set_handlers(&s->chr, link_can_receive, link_receive, link_event, NULL, s, NULL, true);
}

static void link_unrealize(USBDevice *dev)
{
    UsbChipLink *s = USB_CHIP_LINK(dev);

    timer_free(s->ctl_timer);
}

static const Property link_properties[] = {
    DEFINE_PROP_CHR("chardev", UsbChipLink, chr),
};

static void link_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->product_desc = "a controller chip's USB port";
    uc->realize = link_realize;
    uc->unrealize = link_unrealize;
    uc->handle_reset = link_handle_reset;
    uc->handle_control = link_handle_control;
    uc->handle_data = link_handle_data;
    uc->cancel_packet = link_cancel_packet;
    device_class_set_props(dc, link_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo link_info = {
    .name = TYPE_USB_CHIP_LINK,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(UsbChipLink),
    .class_init = link_class_init,
};

static void link_register(void)
{
    type_register_static(&link_info);
}

type_init(link_register)
