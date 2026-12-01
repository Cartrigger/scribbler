/*
 * STMicroelectronics STM32F103, as far as Klipper's firmware for it goes beyond what the
 * GD32F303 model (gd32f303.c, whose register map is the F103's) already has as a "whole
 * chip": the firmware at the start of flash with no boot loader before it, the USB full-speed
 * device controller - the chip's only link to its printer on the Sovol SV08 - and SPI2.
 *
 * ---- the USB device controller ("USB FS", 0x40005c00; packet memory at 0x40006000) ----
 * Registers [ST's reference manual RM0008, chapter 23; Klipper's src/stm32/usbfs.c is the
 * driver this was made for]:
 *
 *   EPnR  (0x00 + 4n, n = 0..7)  an endpoint: bit 15 CTR_RX and 7 CTR_TX "a transaction has
 *         completed" (cleared by writing 0, a 1 leaves them); 14 DTOG_RX, 13:12 STAT_RX, 6
 *         DTOG_TX, 5:4 STAT_TX (a 1 written toggles the bit, a 0 leaves it; STAT: 0 disabled,
 *         1 STALL, 2 NAK, 3 VALID); 11 SETUP (read only: the transaction was a SETUP); 10:9
 *         the type (0 bulk, 1 control, 2 isochronous, 3 interrupt), 8 its kind, 3:0 the
 *         endpoint's number on the bus (plainly written).
 *   CNTR  (0x40)  bit 15 CTRM and 10 RESETM allow the two interrupts, 1 PDWN, 0 FRES (held in
 *         reset).  ISTR (0x44): 15 CTR (some endpoint has a CTR bit; read only), 10 RESET
 *         (cleared by writing 0), 4 DIR and 3:0 EP_ID: which endpoint and whether its CTR_RX.
 *         FNR (0x48), DADDR (0x4c: the address, bit 7 enables), BTABLE (0x50).
 *   Interrupt 20 (USB_LP) while ISTR and CNTR have a bit in common.
 *
 * Packet memory: 512 bytes, which the processor sees as 256 words of 16 bits, one in every 4
 * bytes of address.  At BTABLE in it, 8 bytes for each endpoint register: the address of its
 * transmit buffer, the count to send, the address of its receive buffer, and a word whose low
 * 10 bits the controller sets to the count received (the bits above say how much room).
 *
 * At the end of a transaction: an IN packet taken by the host sets CTR_TX, toggles DTOG_TX
 * and turns STAT_TX to NAK; an OUT packet is copied in, the count set, CTR_RX set, DTOG_RX
 * toggled, STAT_RX turned to NAK; a SETUP packet does the same with the SETUP bit, and turns
 * both directions to NAK (it is not taken while CTR_RX of an earlier one still stands).
 *
 * A bulk endpoint of kind 1 is "double buffered" and goes one way only.  It has two buffers
 * (0: where the transmit address and count are, 1: where the receive ones are); the
 * direction's DTOG bit says which the controller uses next, the other direction's DTOG bit
 * ("SW_BUF") which the firmware uses, and STAT stays VALID: after a transaction the DTOG bit
 * is toggled, and if it then equals SW_BUF the endpoint answers NAK until the firmware has
 * toggled SW_BUF.  That is how Klipper runs its two bulk endpoints.  The comparison is made
 * at the end of a transaction, not before the first: Klipper starts its IN endpoint with both
 * bits equal and two packets written, and notes that the chip then sends both
 * ("Two packets are always sent when starting in double buffering mode").
 *
 * Not modelled: isochronous endpoints, suspend and resume (SUSP, WKUP, ESOF), start-of-frame
 * interrupts, the bus address (the cable is one device's: every packet is for it).
 *
 * The other end of the cable is another program: usb_chip_link.h says what crosses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "system/cpu-timers.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "gd32f303.h"
#include "usb_chip_link.h"

#define USB_PAGE    0x05c00
#define PMA_PAGE    0x06000
#define SPI2_PAGE   0x03800
#define USB_LP_IRQ  20

#define EP_CTR_RX   0x8000
#define EP_DTOG_RX  0x4000
#define EP_STAT_RX  0x3000
#define EP_SETUP    0x0800
#define EP_TYPE     0x0600
#define EP_KIND     0x0100
#define EP_CTR_TX   0x0080
#define EP_DTOG_TX  0x0040
#define EP_STAT_TX  0x0030
#define EP_EA       0x000f
#define EP_TOGGLED  (EP_DTOG_RX | EP_STAT_RX | EP_DTOG_TX | EP_STAT_TX)
#define EP_PLAIN    (EP_TYPE | EP_KIND | EP_EA)

#define STAT_STALL  1
#define STAT_NAK    2
#define STAT_VALID  3

#define CNTR_FRES   0x0001
#define CNTR_PDWN   0x0002
#define ISTR_RESET  0x0400
#define ISTR_CTR    0x8000

struct Stm32Usb {
    GD32State *chip;
    CharFrontend chr;               /* the cable */
    qemu_irq irq;
    uint16_t epr[8], cntr, istr, daddr, btable;
    uint16_t pma[256];
    bool blocked[8];                /* a double-buffered endpoint whose two DTOG bits met at the end of a transaction */
    bool alive, told_alive;         /* out of reset; and the other end knows */
    uint8_t gen;                    /* the bus reset we are after (usb_chip_link.h) */
    uint16_t seen[16];              /* events taken since, by endpoint number */
    bool again[16];                 /* its state is to be told even if it is what was told last */
    uint8_t told[16][UCL_MAX_BODY]; /* the state last told */
    uint8_t told_len[16];
    bool setup_waits;               /* a SETUP packet that could not be taken yet */
    uint8_t setup_ep, setup[8];
    UclParser parser;
    /* SPI2 */
    uint32_t spi_cr1, spi_cr2;
    uint8_t spi_rx;
    bool spi_full;
    unsigned dropped;               /* packets that came for an endpoint not ready for them: none, if both ends agree */
};

/* ---- packet memory ---- */

static unsigned stat_rx(uint16_t epr) { return epr >> 12 & 3; }
static unsigned stat_tx(uint16_t epr) { return epr >> 4 & 3; }
static bool is_double(uint16_t epr) { return (epr & (EP_TYPE | EP_KIND)) == EP_KIND; }

/* the four words of endpoint register i in the table */
static uint16_t *ep_words(Stm32Usb *u, int i)
{
    return &u->pma[((u->btable & ~7u) / 2 + 4 * i) % (ARRAY_SIZE(u->pma) - 3)];
}

static uint8_t pma_byte(Stm32Usb *u, unsigned at)
{
    return u->pma[(at / 2) % ARRAY_SIZE(u->pma)] >> (8 * (at & 1));
}

static void pma_put(Stm32Usb *u, unsigned at, uint8_t v)
{
    uint16_t *w = &u->pma[(at / 2) % ARRAY_SIZE(u->pma)];

    *w = at & 1 ? (*w & 0x00ff) | v << 8 : (*w & 0xff00) | v;
}

/* ---- what the other end is told ---- */

static void cable_send(Stm32Usb *u, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    qemu_chr_fe_write_all(&u->chr, msg, ucl_make(msg, type, ep, body, len));
}

/* the register that takes OUT and SETUP packets for endpoint number `ea` (-1: none), or sends its IN packets */
static int ep_reg(Stm32Usb *u, unsigned ea, bool tx)
{
    int i;

    for (i = 0; i < 8; i++) {
        if ((u->epr[i] & EP_EA) == ea && (tx ? stat_tx(u->epr[i]) : stat_rx(u->epr[i]))) {
            return i;
        }
    }
    return -1;
}

/* the buffer (0 or 1) a double-buffered endpoint's next packet is in or goes to; a plain one's: tx 0, rx 1 */
static int ep_buffer(uint16_t epr, bool tx)
{
    if (!is_double(epr)) {
        return tx ? 0 : 1;
    }
    return (epr & (tx ? EP_DTOG_TX : EP_DTOG_RX)) != 0;
}

static void usb_tell(Stm32Usb *u)
{
    unsigned ea;

    if (!u->alive) {
        return;
    }
    for (ea = 0; ea < 16; ea++) {
        uint8_t body[UCL_MAX_BODY] = { u->gen, u->seen[ea], u->seen[ea] >> 8, UCL_NAK, UCL_NAK };
        unsigned len = 5, n, k;
        int rx = ep_reg(u, ea, false), tx = ep_reg(u, ea, true);

        if (u->setup_waits && u->setup_ep == ea) {
            continue;               /* its state is that of before the SETUP: of no use to the other end */
        }
        if (rx >= 0) {
            unsigned st = stat_rx(u->epr[rx]);

            body[3] = st == STAT_STALL ? UCL_STALL : st == STAT_VALID && !(is_double(u->epr[rx]) && u->blocked[rx]) ? UCL_VALID : UCL_NAK;
        }
        if (tx >= 0) {
            unsigned st = stat_tx(u->epr[tx]);

            if (st == STAT_STALL) {
                body[4] = UCL_STALL;
            } else if (st == STAT_VALID && !(is_double(u->epr[tx]) && u->blocked[tx])) {
                uint16_t *w = ep_words(u, tx) + 2 * ep_buffer(u->epr[tx], true);

                body[4] = UCL_VALID;
                n = MIN(w[1] & 0x3ff, UCL_MAX_PACKET);
                for (k = 0; k < n; k++) {
                    body[len++] = pma_byte(u, w[0] + k);
                }
            }
        }
        if (!u->again[ea] && len == u->told_len[ea] && !memcmp(body, u->told[ea], len)) {
            continue;
        }
        u->again[ea] = false;
        memcpy(u->told[ea], body, len);
        u->told_len[ea] = len;
        cable_send(u, 'E', ea, body, len);
    }
}

static uint16_t usb_istr(Stm32Usb *u)
{
    uint16_t v = u->istr & ~(ISTR_CTR | 0x1f);
    int i;

    for (i = 0; i < 8; i++) {
        if (u->epr[i] & (EP_CTR_RX | EP_CTR_TX)) {
            return v | ISTR_CTR | (u->epr[i] & EP_CTR_RX ? 0x10 : 0) | i;
        }
    }
    return v;
}

static void usb_irq(Stm32Usb *u)
{
    qemu_set_irq(u->irq, (usb_istr(u) & u->cntr & 0xff00) != 0);
}

/* ---- transactions: what the other end says has crossed the cable ---- */

/* after a double-buffered endpoint's transaction: its DTOG bit has been toggled */
static void double_done(Stm32Usb *u, int i)
{
    u->blocked[i] = !(u->epr[i] & EP_DTOG_RX) == !(u->epr[i] & EP_DTOG_TX);
}

static void packet_in(Stm32Usb *u, int i, const uint8_t *data, unsigned len, bool setup)
{
    uint16_t *w = ep_words(u, i) + 2 * ep_buffer(u->epr[i], false);
    unsigned room = w[1] & 0x8000 ? ((w[1] >> 10 & 31) + 1) * 32 : (w[1] >> 10 & 31) * 2, k;

    len = MIN(len, room);
    for (k = 0; k < len; k++) {
        pma_put(u, w[0] + k, data[k]);
    }
    w[1] = (w[1] & ~0x3ff) | len;
    u->epr[i] = (u->epr[i] & ~EP_SETUP) | EP_CTR_RX | (setup ? EP_SETUP : 0);
    if (is_double(u->epr[i])) {
        u->epr[i] ^= EP_DTOG_RX;
        double_done(u, i);
    } else if (setup) {
        /* both directions wait for the firmware; the data that follows starts with DATA1 */
        u->epr[i] = (u->epr[i] & ~(EP_STAT_RX | EP_STAT_TX)) | STAT_NAK << 12 | STAT_NAK << 4 | EP_DTOG_RX | EP_DTOG_TX;
    } else {
        u->epr[i] = ((u->epr[i] & ~EP_STAT_RX) | STAT_NAK << 12) ^ EP_DTOG_RX;
    }
}

/* a SETUP packet is taken unless the firmware has not looked at the one before; false: not now */
static bool setup_in(Stm32Usb *u, unsigned ea, const uint8_t *data)
{
    int i;

    for (i = 0; i < 8; i++) {
        if ((u->epr[i] & EP_EA) == ea && (u->epr[i] & EP_TYPE) == 0x0200 && stat_rx(u->epr[i]) && !(u->epr[i] & EP_CTR_RX)) {
            packet_in(u, i, data, 8, true);
            return true;
        }
    }
    return false;
}

static void usb_bus_reset(Stm32Usb *u, uint8_t gen)
{
    memset(u->epr, 0, sizeof(u->epr));
    memset(u->blocked, 0, sizeof(u->blocked));
    memset(u->seen, 0, sizeof(u->seen));
    memset(u->told_len, 0, sizeof(u->told_len));
    memset(u->again, 0, sizeof(u->again));
    u->setup_waits = false;
    u->daddr = 0;
    u->gen = gen;
    u->istr |= ISTR_RESET;
}

static void cable_message(Stm32Usb *u, char type, unsigned ea, const uint8_t *body, unsigned len)
{
    int i;

    if (!u->alive || ea > 15) {
        return;
    }
    switch (type) {
    case 'R':
        usb_bus_reset(u, len ? body[0] : 0);
        break;
    case 'S':
        u->seen[ea]++;
        if (len == 8 && !setup_in(u, ea, body)) {
            u->setup_waits = true;      /* the host would send it again: it is given when it can be taken */
            u->setup_ep = ea;
            memcpy(u->setup, body, 8);
        }
        u->again[ea] = true;
        break;
    case 'O':
        u->seen[ea]++;
        u->again[ea] = true;
        i = ep_reg(u, ea, false);
        if (i < 0 || stat_rx(u->epr[i]) != STAT_VALID || (is_double(u->epr[i]) && u->blocked[i])) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "stm32 usb: an OUT packet for endpoint %u, which takes none now\n", ea);
            break;
        }
        packet_in(u, i, body, MIN(len, UCL_MAX_PACKET), false);
        if (u->chip->line_bytes) {
            u->chip->line_bytes(u->chip->board, true, body, MIN(len, UCL_MAX_PACKET));
        }
        break;
    case 'I':
        u->seen[ea]++;
        u->again[ea] = true;
        if (u->chip->line_bytes && u->told_len[ea] > 5 && u->told[ea][4] == UCL_VALID) {
            u->chip->line_bytes(u->chip->board, false, u->told[ea] + 5, u->told_len[ea] - 5);   /* the packet it had on offer */
        }
        i = ep_reg(u, ea, true);
        if (i < 0 || stat_tx(u->epr[i]) != STAT_VALID || (is_double(u->epr[i]) && u->blocked[i])) {
            u->dropped++;
            qemu_log_mask(LOG_GUEST_ERROR, "stm32 usb: an IN packet of endpoint %u was taken, which offers none now\n", ea);
            break;
        }
        u->epr[i] |= EP_CTR_TX;
        u->epr[i] ^= EP_DTOG_TX;
        if (is_double(u->epr[i])) {
            double_done(u, i);
        } else {
            u->epr[i] = (u->epr[i] & ~EP_STAT_TX) | STAT_NAK << 4;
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
    Stm32Usb *u = opaque;
    unsigned body;

    while (ucl_parse(&u->parser, &buf, &size, &body)) {
        cable_message(u, u->parser.buf[0], u->parser.buf[1], u->parser.buf + UCL_HEADER, body);
    }
}

/* the chip's port is alive, or not: told when it changes, and anew to an end that has just come */
static void usb_alive(Stm32Usb *u, bool anew)
{
    if (anew) {
        u->told_alive = false;
    }
    if (u->alive != u->told_alive || anew) {
        u->told_alive = u->alive;
        cable_send(u, u->alive ? 'A' : 'D', 0, NULL, 0);
    }
}

static void cable_event(void *opaque, QEMUChrEvent event)
{
    Stm32Usb *u = opaque;

    if (event == CHR_EVENT_OPENED) {
        u->parser.len = u->parser.skip = 0;
        usb_alive(u, true);
    }
}

/* ---- the registers ---- */

static uint32_t usb_read(Stm32Usb *u, unsigned reg)
{
    switch (reg) {
    case 0x00 ... 0x1c: return u->epr[reg / 4];
    case 0x40: return u->cntr;
    case 0x44: return usb_istr(u);
    case 0x48: return 0;
    case 0x4c: return u->daddr;
    case 0x50: return u->btable;
    }
    return 0;
}

static void usb_write(Stm32Usb *u, unsigned reg, uint32_t val)
{
    switch (reg) {
    case 0x00 ... 0x1c:
        {
            int i = reg / 4;
            uint16_t e = u->epr[i];

            if (u->cntr & CNTR_FRES) {
                break;
            }
            e = (e & ~EP_PLAIN) | (val & EP_PLAIN);
            e ^= val & EP_TOGGLED;
            e &= val | ~(EP_CTR_RX | EP_CTR_TX);
            u->epr[i] = e;
            if (!(e & EP_DTOG_RX) != !(e & EP_DTOG_TX)) {
                u->blocked[i] = false;          /* the firmware has let go of its buffer */
            }
            if (u->setup_waits && setup_in(u, u->setup_ep, u->setup)) {
                u->setup_waits = false;
                u->again[u->setup_ep] = true;
            }
        }
        break;
    case 0x40:
        {
            bool was = u->alive;

            u->cntr = val & 0xff1f;
            u->alive = !(val & (CNTR_FRES | CNTR_PDWN));
            if (val & CNTR_FRES) {
                usb_bus_reset(u, u->gen);       /* held in reset: as after one on the bus */
            }
            if (was != u->alive) {
                usb_alive(u, false);
            }
        }
        break;
    case 0x44:
        u->istr &= val | ~0x7f00u;
        break;
    case 0x4c:
        u->daddr = val & 0xff;
        break;
    case 0x50:
        u->btable = val & 0xfff8;
        break;
    }
    usb_irq(u);
    usb_tell(u);
}

/*
 * ---- SPI2 (0x40003800) ----
 * A master that sends a byte and has the answer at once.  Klipper's driver (src/stm32/spi.c)
 * writes the data register and waits for "received" (status bit 0).  What is on the bus is the
 * board's business (spi_byte); with nothing there the data line idles high.
 */
static uint32_t spi_read(GD32State *s, unsigned reg)
{
    Stm32Usb *u = s->usb;

    switch (reg) {
    case 0x00: return u->spi_cr1;
    case 0x04: return u->spi_cr2;
    case 0x08: return 2 | u->spi_full;          /* the sending register is always free */
    case 0x0c:
        u->spi_full = false;
        return u->spi_rx;
    }
    return 0;
}

static void spi_write(GD32State *s, unsigned reg, uint32_t val)
{
    Stm32Usb *u = s->usb;

    switch (reg) {
    case 0x00: u->spi_cr1 = val; break;
    case 0x04: u->spi_cr2 = val; break;
    case 0x0c:
        if (u->spi_cr1 & (1 << 6)) {
            u->spi_rx = s->spi_byte ? s->spi_byte(s->board, val) : 0xff;
            u->spi_full = true;
        }
        break;
    }
}

/* ---- the chip ---- */

bool stm32_periph_read(GD32State *s, unsigned page, unsigned reg, uint32_t *v)
{
    switch (page) {
    case USB_PAGE: *v = usb_read(s->usb, reg); return true;
    case PMA_PAGE: *v = s->usb->pma[reg / 4]; return true;
    case SPI2_PAGE: *v = spi_read(s, reg); return true;
    }
    return false;
}

bool stm32_periph_write(GD32State *s, unsigned page, unsigned reg, uint32_t val)
{
    switch (page) {
    case USB_PAGE: usb_write(s->usb, reg, val); return true;
    case PMA_PAGE: s->usb->pma[reg / 4] = val; return true;
    case SPI2_PAGE: spi_write(s, reg, val); return true;
    }
    return false;
}

void stm32_reset(GD32State *s)
{
    Stm32Usb *u = s->usb;

    memset(u->epr, 0, sizeof(u->epr));
    memset(u->blocked, 0, sizeof(u->blocked));
    u->cntr = CNTR_FRES | CNTR_PDWN;
    u->istr = u->daddr = u->btable = 0;
    u->setup_waits = false;
    u->alive = false;
    u->spi_cr1 = u->spi_cr2 = 0;
    u->spi_full = false;
    if (u->irq) {
        usb_irq(u);
        usb_alive(u, false);
    }
}

void stm32_connect(GD32State *s, DeviceState *armv7m)
{
    s->usb->irq = qdev_get_gpio_in(armv7m, USB_LP_IRQ);
}

void stm32f103(GD32State *s, int index, Chardev *usb)
{
    /* the chip's own number, which Klipper gives as its USB serial number: made up, one for each chip of a printer */
    uint8_t uid[12] = { 'n', 'o', 'c', 'r', 'y', '-', 'v', 'm', 0, 0, 0, index };
    Stm32Usb *u = g_new0(Stm32Usb, 1);

    gd32_whole(s, uid, 512 * KiB);
    /*
     * Klipper's firmware for this chip sleeps when it has nothing to do (Creality's builds for
     * the GD32 chips never do), and its start code waits in loops on the cycle counter, each
     * turn a register read that costs the emulator ten times what it costs the chip: the
     * chip's time falls a second and more behind the host's at the start (Sovol's boot picture
     * on the LCD), and a sleeping processor would never make it up.
     */
    icount_idle_catch_up = true;
    s->stm32 = true;
    s->usb = u;
    u->chip = s;
    qemu_chr_fe_init(&u->chr, usb, &error_abort);
    qemu_chr_fe_set_handlers(&u->chr, cable_can_receive, cable_receive, cable_event, NULL, u, NULL, true);
}

void stm32_load(GD32State *s, const char *file)
{
    g_autofree char *data = NULL;
    gsize len;

    if (!g_file_get_contents(file, &data, &len, NULL) || len < 8 || len > s->flash_size) {
        error_report("stm32: cannot load the firmware %s", file);
        exit(1);
    }
    /* the file is the chip's flash from its start: Sovol's chips have no boot loader */
    memset(gd32_flash(s), 0xff, s->flash_size);
    memcpy(gd32_flash(s), data, len);
}
