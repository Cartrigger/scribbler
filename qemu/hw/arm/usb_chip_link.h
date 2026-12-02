/*
 * The USB cable between a printer's board and one of its controller chips, when the two are
 * emulated by two programs: what crosses a socket instead of the wires.
 *
 * On the board's side a USB device (usb_chip_link.c, "scribbler-usb-chip") sits in a port of the
 * host controller; it has no descriptors or behaviour of its own.  On the chip's side is the
 * chip's USB device controller (stm32_usbfs.c).  The board's emulator must answer each token
 * of its guest at once - it cannot wait for another program - so the chip tells it beforehand
 * what each endpoint would answer ("state"), and the board's side answers from that: it takes
 * a packet the chip has offered, hands over one the chip has room for, and says NAK otherwise.
 * Every packet that does cross is told to the chip ("event"), whose controller then does what
 * the real one does at the end of a transaction (flags, toggles, an interrupt).
 *
 * Messages, both ways: type, endpoint number, length of what follows (two bytes, low first),
 * that many bytes.
 *
 *   board -> chip (events)
 *   'R'  the bus was reset; 1 byte: the generation, a number that every state must carry from now
 *   'S'  a SETUP packet for the endpoint; 8 bytes
 *   'O'  an OUT packet for it; its data (the chip had said it would take one)
 *   'I'  the IN packet the chip had offered was taken
 *
 *   chip -> board
 *   'A'  the chip's USB port is alive (the controller is out of reset): the device is plugged in
 *   'D'  it is not (the chip was reset, the controller is held in reset): unplugged
 *   'E'  the state of an endpoint: generation, how many events for this endpoint the chip has
 *        seen since the reset (2 bytes; a state that has not seen them all is out of date and
 *        ignored), what an OUT would get, what an IN would get (UCL_NAK, _VALID, _STALL), and
 *        for a valid IN the packet's data
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_USB_CHIP_LINK_H
#define HW_ARM_USB_CHIP_LINK_H

#define UCL_MAX_PACKET  64          /* full speed: no packet is longer */
#define UCL_HEADER      4
#define UCL_MAX_BODY    (5 + UCL_MAX_PACKET)

enum { UCL_NAK = 0, UCL_VALID = 1, UCL_STALL = 2 };

/* the receiving end of the socket: bytes in, whole messages out */
typedef struct UclParser {
    uint8_t buf[UCL_HEADER + UCL_MAX_BODY];
    unsigned len;
    unsigned skip;                  /* of a message too long to be one of ours */
} UclParser;

/* takes bytes; true when buf holds a whole message (type buf[0], endpoint buf[1], body from buf[4], *body bytes) */
static inline bool ucl_parse(UclParser *p, const uint8_t **data, int *size, unsigned *body)
{
    while (*size > 0) {
        if (p->skip) {
            unsigned n = MIN(p->skip, (unsigned)*size);

            p->skip -= n;
            *data += n;
            *size -= n;
            continue;
        }
        p->buf[p->len++] = *(*data)++;
        (*size)--;
        if (p->len >= UCL_HEADER) {
            unsigned want = p->buf[2] | p->buf[3] << 8;

            if (want > UCL_MAX_BODY) {
                p->skip = want;
                p->len = 0;
            } else if (p->len == UCL_HEADER + want) {
                p->len = 0;
                *body = want;
                return true;
            }
        }
    }
    return false;
}

static inline unsigned ucl_make(uint8_t *out, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    out[0] = type;
    out[1] = ep;
    out[2] = len;
    out[3] = len >> 8;
    if (len) {
        memcpy(out + UCL_HEADER, body, len);
    }
    return UCL_HEADER + len;
}

#endif
