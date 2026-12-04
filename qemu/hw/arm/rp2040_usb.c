/*
 * The RP2040's USB controller in device mode (USBCTRL), as Klipper's src/rp2040/usbserial.c
 * drives it, with the other end of its cable another program (usb_chip_link.h), as for the
 * STM32F103 (stm32_usbfs.c).  From the RP2040 datasheet, section 4.1.
 *
 * ---- DPRAM (0x50100000, 4 KiB; bytes, half-words and words) ----
 *   0x000  the last SETUP packet (8 bytes)
 *   0x008  EPn_IN_CONTROL / EPn_OUT_CONTROL for n = 1..15 (8 bytes each): 31 ENABLE,
 *          30 DOUBLE_BUFFERED, 29 INTERRUPT_PER_BUFF, 27:26 the type, 15:0 the buffer's place
 *   0x080  EPn_IN_BUFFER_CONTROL / EPn_OUT_BUFFER_CONTROL for n = 0..15: two half-words, buffer
 *          0 and buffer 1, each 15 FULL, 14 LAST, 13 DATA PID, 11 STALL, 10 AVAILABLE, 9:0 LEN
 *   0x100  EP0's buffer (IN and OUT share it); the rest: what the endpoints' controls point at
 * The hand-over: the firmware fills a buffer (IN: FULL and its data) and sets AVAILABLE; the
 * controller, at the end of a transaction with it, clears AVAILABLE (IN: and FULL; OUT: sets
 * FULL and LEN to what came), sets the endpoint's bit in BUFF_STATUS (bit 2n IN, 2n+1 OUT) and,
 * double buffered, goes on to the other buffer next time (each endpoint direction starts with
 * buffer 0 after a bus reset).  An endpoint answers NAK when its buffer is not available;
 * STALL when its STALL bit is set (EP0: and armed in EP_STALL_ARM, which a SETUP clears).
 * A SETUP is always taken: into 0x000, SIE_STATUS.SETUP_REC.
 *
 * ---- registers (0x50110000; +0x1000 XOR, +0x2000 SET, +0x3000 CLEAR) ----
 *   0x00 ADDR_ENDP (kept: the cable is the one device's), 0x40 MAIN_CTRL (0 CONTROLLER_EN),
 *   0x4c SIE_CTRL (16 PULLUP_EN), 0x50 SIE_STATUS (19 BUS_RESET, 17 SETUP_REC, 16 CONNECTED,
 *   0 VBUS_DETECTED; writing 1 clears), 0x58 BUFF_STATUS (writing 1 clears), 0x68 EP_STALL_ARM,
 *   0x74 USB_MUXING, 0x78 USB_PWR, 0x8c INTR (12 BUS_RESET, 16 SETUP_REQ, 4 BUFF_STATUS),
 *   0x90 INTE, 0x94 INTF, 0x98 INTS; interrupt 5 while INTS.  The rest kept.
 * The device is plugged in (the cable says 'A') while the controller is out of reset, enabled
 * and pulls D+ up - what Klipper's usbserial_init() ends with.
 *
 * Not modelled: host mode, isochronous endpoints, SOF, suspend/resume, data PID checks (the
 * cable carries no toggles), the errata work-around's PHY override (a B2 chip needs none).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "chardev/char-fe.h"
#include "rp2040.h"
#include "usb_chip_link.h"

#define BC_FULL     0x8000
#define BC_STALL    0x0800
#define BC_AVAIL    0x0400
#define BC_LEN      0x03ff

#define SIE_VBUS        (1u << 0)
#define SIE_CONNECTED   (1u << 16)
#define SIE_SETUP_REC   (1u << 17)
#define SIE_BUS_RESET   (1u << 19)
#define SIE_W1C         0xff0e0c12u         /* the bits a 1 written clears */

#define INT_BUFF_STATUS (1u << 4)
#define INT_VBUS        (1u << 11)
#define INT_BUS_RESET   (1u << 12)
#define INT_SETUP_REQ   (1u << 16)

struct Rp2040Usb {
    GD32State *chip;
    CharFrontend chr;
    bool have_cable;
    qemu_irq irq;
    uint8_t dpram[4096];
    uint32_t addr_endp, main_ctrl, sie_ctrl, sie_status, buff_status, stall_arm, muxing, pwr, inte, intf;
    uint32_t other[0x9c / 4];
    bool held;                              /* the controller in reset (RESETS) */
    bool off;                               /* BOOTSEL: the firmware's port is gone for good */
    bool alive, told_alive;
    uint8_t sel[16][2];                     /* the buffer a double-buffered endpoint uses next: [n][0] IN, [n][1] OUT */
    uint8_t gen;
    uint16_t seen[16];
    bool again[16];
    uint8_t told[16][UCL_MAX_BODY];
    uint8_t told_len[16];
    UclParser parser;
    unsigned dropped;
};

static uint32_t ep_control(Rp2040Usb *u, unsigned ep, bool out)
{
    return ep ? ldl_le_p(u->dpram + 8 * ep + (out ? 4 : 0)) : 0;
}

static unsigned bc_offset(unsigned ep, bool out, int buf)
{
    return 0x80 + 8 * ep + (out ? 4 : 0) + 2 * buf;
}

/* the buffer the next transaction of this endpoint and direction uses */
static int ep_buf(Rp2040Usb *u, unsigned ep, bool out)
{
    if (ep == 0) {
        return 0;                           /* EP0: single buffered (Klipper; SIE_CTRL EP0_DOUBLE_BUF not modelled) */
    }
    return ep_control(u, ep, out) & (1u << 30) ? u->sel[ep][out] : 0;
}

/* where that buffer's data is in DPRAM */
static unsigned ep_data(Rp2040Usb *u, unsigned ep, bool out, int buf)
{
    if (ep == 0) {
        return 0x100;
    }
    return ((ep_control(u, ep, out) & 0xffc0) + 64 * buf) % sizeof(u->dpram);
}

static uint16_t bc(Rp2040Usb *u, unsigned ep, bool out, int buf)
{
    return lduw_le_p(u->dpram + bc_offset(ep, out, buf));
}

static void bc_put(Rp2040Usb *u, unsigned ep, bool out, int buf, uint16_t v)
{
    stw_le_p(u->dpram + bc_offset(ep, out, buf), v);
}

static bool ep_enabled(Rp2040Usb *u, unsigned ep, bool out)
{
    return ep == 0 || (ep_control(u, ep, out) & (1u << 31));
}

/* what a token for this endpoint and direction gets now */
static int ep_answer(Rp2040Usb *u, unsigned ep, bool out)
{
    uint16_t c;

    if (!ep_enabled(u, ep, out)) {
        return UCL_NAK;
    }
    c = bc(u, ep, out, ep_buf(u, ep, out));
    if ((c & BC_STALL) && (ep || (u->stall_arm >> (out ? 1 : 0) & 1))) {
        return UCL_STALL;
    }
    if (out) {
        return (c & (BC_AVAIL | BC_FULL)) == BC_AVAIL ? UCL_VALID : UCL_NAK;
    }
    return (c & (BC_AVAIL | BC_FULL)) == (BC_AVAIL | BC_FULL) ? UCL_VALID : UCL_NAK;
}

/* ---- the cable ---- */

static void cable_send(Rp2040Usb *u, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    if (u->have_cable) {
        qemu_chr_fe_write_all(&u->chr, msg, ucl_make(msg, type, ep, body, len));
    }
}

static void usb_tell(Rp2040Usb *u)
{
    unsigned ep;

    if (!u->alive) {
        return;
    }
    for (ep = 0; ep < 16; ep++) {
        uint8_t body[UCL_MAX_BODY] = { u->gen, u->seen[ep], u->seen[ep] >> 8, UCL_NAK, UCL_NAK };
        unsigned len = 5;

        body[3] = ep_answer(u, ep, true);
        body[4] = ep_answer(u, ep, false);
        if (body[4] == UCL_VALID) {
            int b = ep_buf(u, ep, false);
            unsigned n = MIN(bc(u, ep, false, b) & BC_LEN, UCL_MAX_PACKET), at = ep_data(u, ep, false, b);

            memcpy(body + 5, u->dpram + at, MIN(n, sizeof(u->dpram) - at));
            len += n;
        }
        if (!u->again[ep] && len == u->told_len[ep] && !memcmp(body, u->told[ep], len)) {
            continue;
        }
        u->again[ep] = false;
        memcpy(u->told[ep], body, len);
        u->told_len[ep] = len;
        cable_send(u, 'E', ep, body, len);
    }
}

static uint32_t usb_intr(Rp2040Usb *u)
{
    uint32_t v = 0;

    if (u->buff_status) {
        v |= INT_BUFF_STATUS;
    }
    if (u->sie_status & SIE_BUS_RESET) {
        v |= INT_BUS_RESET;
    }
    if (u->sie_status & SIE_SETUP_REC) {
        v |= INT_SETUP_REQ;
    }
    if (u->sie_status & SIE_VBUS) {
        v |= INT_VBUS;
    }
    return v;
}

static void usb_irq(Rp2040Usb *u)
{
    qemu_set_irq(u->irq, ((usb_intr(u) | u->intf) & u->inte) != 0);
}

/* plugged in or not: told when it changes, and anew to an end that has just come */
static void usb_alive(Rp2040Usb *u, bool anew)
{
    u->alive = !u->held && !u->off && (u->main_ctrl & 1) && (u->sie_ctrl & (1u << 16));
    if (anew) {
        u->told_alive = !u->alive;
    }
    if (u->alive != u->told_alive) {
        u->told_alive = u->alive;
        cable_send(u, u->alive ? 'A' : 'D', 0, NULL, 0);
        if (u->alive) {
            memset(u->told_len, 0, sizeof(u->told_len));
        }
    }
}

static void bus_reset(Rp2040Usb *u, uint8_t gen)
{
    memset(u->sel, 0, sizeof(u->sel));
    memset(u->seen, 0, sizeof(u->seen));
    memset(u->told_len, 0, sizeof(u->told_len));
    memset(u->again, 0, sizeof(u->again));
    u->stall_arm = 0;
    u->gen = gen;
    u->sie_status |= SIE_BUS_RESET | SIE_CONNECTED;
}

/* a transaction with buffer b of an endpoint is over: hand it back, note it, go on to the other */
static void buf_done(Rp2040Usb *u, unsigned ep, bool out, int b, uint16_t c)
{
    bc_put(u, ep, out, b, c);
    u->buff_status |= 1u << (2 * ep + (out ? 1 : 0));
    if (ep && (ep_control(u, ep, out) & (1u << 30))) {
        u->sel[ep][out] ^= 1;
    }
}

static void cable_message(Rp2040Usb *u, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    if (!u->alive || ep > 15) {
        return;
    }
    switch (type) {
    case 'R':
        bus_reset(u, len ? body[0] : 0);
        break;
    case 'S':
        u->seen[ep]++;
        u->again[ep] = true;
        if (len == 8 && ep == 0) {
            memcpy(u->dpram, body, 8);
            u->sie_status |= SIE_SETUP_REC;
            u->stall_arm = 0;
        }
        break;
    case 'O':
        u->seen[ep]++;
        u->again[ep] = true;
        if (ep_answer(u, ep, true) != UCL_VALID) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "rp2040 usb: an OUT packet for endpoint %u, which takes none now\n", ep);
            break;
        }
        {
            int b = ep_buf(u, ep, true);
            uint16_t c = bc(u, ep, true, b);
            unsigned n = MIN(MIN(len, UCL_MAX_PACKET), c & BC_LEN), at = ep_data(u, ep, true, b);

            memcpy(u->dpram + at, body, MIN(n, sizeof(u->dpram) - at));
            buf_done(u, ep, true, b, (c & ~(BC_AVAIL | BC_LEN)) | BC_FULL | n);
            if (ep && u->chip->line_bytes) {
                u->chip->line_bytes(u->chip->board, true, body, n);
            }
        }
        break;
    case 'I':
        u->seen[ep]++;
        u->again[ep] = true;
        if (ep && u->chip->line_bytes && u->told_len[ep] > 5 && u->told[ep][4] == UCL_VALID) {
            u->chip->line_bytes(u->chip->board, false, u->told[ep] + 5, u->told_len[ep] - 5);  /* the packet it had on offer */
        }
        if (ep_answer(u, ep, false) != UCL_VALID) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "rp2040 usb: an IN packet of endpoint %u was taken, which offers none now\n", ep);
            break;
        }
        {
            int b = ep_buf(u, ep, false);

            buf_done(u, ep, false, b, bc(u, ep, false, b) & ~(BC_AVAIL | BC_FULL));
        }
        break;
    default:
        return;
    }
    usb_irq(u);
    usb_tell(u);
}

static int cable_can_receive(void *opaque)
{
    return 4096;
}

static void cable_receive(void *opaque, const uint8_t *buf, int size)
{
    Rp2040Usb *u = opaque;
    unsigned body;

    while (ucl_parse(&u->parser, &buf, &size, &body)) {
        cable_message(u, u->parser.buf[0], u->parser.buf[1], u->parser.buf + UCL_HEADER, body);
    }
}

static void cable_event(void *opaque, QEMUChrEvent event)
{
    Rp2040Usb *u = opaque;

    if (event == CHR_EVENT_OPENED) {
        u->parser.len = u->parser.skip = 0;
        usb_alive(u, true);
    }
}

/* ---- the processor's side ---- */

uint64_t rp2040_usb_dpram_read(Rp2040Usb *u, unsigned addr, unsigned size)
{
    if (addr + size > sizeof(u->dpram)) {
        return 0;
    }
    return size == 1 ? u->dpram[addr] : size == 2 ? lduw_le_p(u->dpram + addr) : ldl_le_p(u->dpram + addr);
}

void rp2040_usb_dpram_write(Rp2040Usb *u, unsigned addr, uint64_t val, unsigned size)
{
    if (addr + size > sizeof(u->dpram)) {
        return;
    }
    if (size == 1) {
        u->dpram[addr] = val;
    } else if (size == 2) {
        stw_le_p(u->dpram + addr, val);
    } else {
        stl_le_p(u->dpram + addr, val);
    }
    if (addr < 0x100) {
        usb_tell(u);                        /* an endpoint's control or buffer control: what it answers may change */
    }
}

uint32_t rp2040_usb_read(Rp2040Usb *u, unsigned reg)
{
    switch (reg) {
    case 0x00: return u->addr_endp;
    case 0x40: return u->main_ctrl;
    case 0x4c: return u->sie_ctrl;
    case 0x50: return u->sie_status | (u->alive ? 2u << 8 : 0);    /* SPEED: full */
    case 0x58: return u->buff_status;
    case 0x5c: return 0;
    case 0x68: return u->stall_arm;
    case 0x74: return u->muxing;
    case 0x78: return u->pwr;
    case 0x8c: return usb_intr(u);
    case 0x90: return u->inte;
    case 0x94: return u->intf;
    case 0x98: return (usb_intr(u) | u->intf) & u->inte;
    }
    return reg < sizeof(u->other) ? u->other[reg / 4] : 0;
}

void rp2040_usb_write(Rp2040Usb *u, unsigned reg, uint32_t val, uint32_t mask)
{
    uint32_t v = (rp2040_usb_read(u, reg) & ~mask) | (val & mask);

    switch (reg) {
    case 0x00: u->addr_endp = v & 0xf007f; break;
    case 0x40: u->main_ctrl = v & 0x80000003; break;
    case 0x4c: u->sie_ctrl = v; break;
    case 0x50: u->sie_status &= ~(val & mask & SIE_W1C); break;
    case 0x58: u->buff_status &= ~(val & mask); break;
    case 0x68: u->stall_arm = v & 3; break;
    case 0x74: u->muxing = v & 0xf; break;
    case 0x78:
        u->pwr = v & 0x3f;
        /* VBUS: the cable carries it; told so when the firmware overrides the detection, as Klipper does */
        if ((u->pwr & 0xc) == 0xc) {
            u->sie_status |= SIE_VBUS;
        }
        break;
    case 0x90: u->inte = v & 0xfffff; break;
    case 0x94: u->intf = v & 0xfffff; break;
    default:
        if (reg < sizeof(u->other)) {
            u->other[reg / 4] = v;
        }
        break;
    }
    usb_alive(u, false);
    usb_irq(u);
    usb_tell(u);
}

void rp2040_usb_reset(Rp2040Usb *u)
{
    memset(u->dpram, 0, sizeof(u->dpram));
    u->addr_endp = u->main_ctrl = u->sie_ctrl = u->sie_status = u->buff_status = 0;
    u->stall_arm = u->muxing = u->pwr = u->inte = u->intf = 0;
    memset(u->other, 0, sizeof(u->other));
    memset(u->sel, 0, sizeof(u->sel));
    u->off = false;
    usb_alive(u, false);
    usb_irq(u);
}

void rp2040_usb_held(Rp2040Usb *u, bool held)
{
    if (held && !u->held) {
        bool off = u->off;

        u->held = true;
        rp2040_usb_reset(u);
        u->off = off;
    }
    u->held = held;
    usb_alive(u, false);
}

void rp2040_usb_off(Rp2040Usb *u)
{
    u->off = true;
    usb_alive(u, false);
}

Rp2040Usb *rp2040_usb_new(GD32State *s, Chardev *usb, qemu_irq irq)
{
    Rp2040Usb *u = g_new0(Rp2040Usb, 1);

    u->chip = s;
    u->irq = irq;
    u->held = true;
    if (usb) {
        qemu_chr_fe_init(&u->chr, usb, &error_fatal);
        qemu_chr_fe_set_handlers(&u->chr, cable_can_receive, cable_receive, cable_event, NULL, u, NULL, true);
        u->have_cable = true;
    }
    return u;
}
