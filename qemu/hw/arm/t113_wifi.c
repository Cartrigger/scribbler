/*
 * The Creality Hi's Wi-Fi chip: an AIC8800DC on the SDIO bus of SDC1.
 *
 * Not a radio.  The chip is modelled at the level its driver talks to it (aic8800_bsp.ko and
 * aic8800_fdrv.ko of the printer's firmware):
 *
 *   SDIO card      CMD5/3/7/52/53, the card registers (CCCR, FBR, CIS); two functions with
 *                  the same few registers each: what waits for the host (in blocks of 512
 *                  bytes), room for what the host sends, and two fixed addresses to read and
 *                  write through.  The chip's boot ROM is spoken to through function 2, its
 *                  firmware through function 1; an answer goes back the way the question came
 *   units          what is read and written there: a 4-byte header (length, type), then a
 *                  message (0x11), a network packet (0x01 from the host, 0x00 to it) or the
 *                  word that a packet went out (0x12)
 *   messages       id, task, length, parameters.  First the driver's "bsp" half: read words
 *                  of the chip's memory (its revision, where its ROM keeps its tables), write
 *                  patches and tables into it, start the firmware (ROM and patch).  Then the
 *                  "fdrv" half: the firmware's own messages - version, MAC address, start,
 *                  add an interface, scan, connect, keys.
 *
 * What the driver loads is stored and never run; this file plays the firmware's part.  (Which
 * of the chip's variants the printer has, its firmware says: the driver looks for its files
 * in /lib/firmware/aic8800dc only.)  The chip
 * is a "full MAC" one: it scans and associates by itself and hands the system network packets.
 * A scan finds the networks of ../misc/scribbler_wifi_ap.c: "scribbler-open", open, and "scribbler"
 * with a password, whose key agreement the printer's wpa_supplicant does with that file's
 * access point, in packets through here.  After joining, packets go to and from the
 * emulator's network backend.
 *
 * Layouts and numbers: the driver's source (github.com/radxa-pkg/aic8800, SDIO, a later
 * release than the printer's 2024_0929; the message numbers used here are from the oldest
 * part of each list).  What the driver does with a wrong answer is mostly not kind - sizes of
 * answers are copied unchecked - so every answer here has exactly the size it expects.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "net/net.h"
#include "hw/core/irq.h"
#include "hw/sd/sd.h"
#include "hw/sd/sdmmc-internal.h"
#include "../misc/scribbler_wifi_ap.h"

#define TYPE_T113_WIFI  "t113-wifi"

#define UNIT_DATA_TX    0x01
#define UNIT_MSG        0x11
#define UNIT_TX_CFM     0x12

/* messages: task << 10 | index.  Tasks: MM 0, DBG 1, SCANU 4, ME 5, SM 6 */
enum {
    MM_RESET_REQ = 0x0000, MM_VERSION_REQ = 0x0004, MM_ADD_IF_REQ = 0x0006, MM_KEY_ADD_REQ = 0x0024,
    MM_CFG_RSSI_REQ = 0x0056, MM_CFG_RSSI_CFM = 0x0086, MM_SET_RF_CALIB_REQ = 0x0069,
    MM_GET_MAC_ADDR_REQ = 0x0073, MM_GET_STA_INFO_REQ = 0x0075, MM_SET_STACK_START_REQ = 0x007b,
    MM_GET_FW_VERSION_REQ = 0x0080,
    DBG_MEM_READ_REQ = 0x0400, DBG_MEM_WRITE_REQ = 0x0402, DBG_MEM_BLOCK_WRITE_REQ = 0x040b,
    DBG_MEM_MASK_WRITE_REQ = 0x0411, DBG_START_APP_REQ = 0x040d,
    SCANU_START_REQ = 0x1000, SCANU_START_CFM = 0x1001, SCANU_RESULT_IND = 0x1004,
    SCANU_START_CFM_ADDTIONAL = 0x1009, SCANU_CANCEL_REQ = 0x100a,
    SM_CONNECT_REQ = 0x1800, SM_CONNECT_IND = 0x1802, SM_DISCONNECT_REQ = 0x1803,
    SM_DISCONNECT_IND = 0x1805, SM_EXTERNAL_AUTH_REQUIRED_RSP = 0x1807,
};

/*
 * What the driver reads of the chip's memory without having written it.  The revision words
 * choose the firmware files (*_8800dc_u02.bin).  The five words at 0x10164.. are where the ROM
 * says its tables are; the driver writes its own there.  The chip's true values are not
 * known - nothing runs here, so any free place does.  The word at the last table + 4 says
 * "calibrated": without it the driver loads and starts a calibration program.
 */
static const struct { uint32_t addr, value; } chip_words[] = {
    { 0x40500000, 0x06030000 },         /* 8800DC with Bluetooth, revision U02 */
    { 0x00000020, 0x00000001 },         /* sub-revision */
    { 0x40500148, 0x00000000 },         /* the crystal is the chip's own */
    { 0x00010164, 0x001a0000 }, { 0x0001016c, 0x001a1000 }, { 0x00010170, 0x001a2000 },
    { 0x00010174, 0x001a3000 }, { 0x00010178, 0x001a4000 },
    { 0x001a4000, 0 }, { 0x001a4004, 0x80000000 }, { 0x001a4008, 0 }, { 0x001a400c, 0 },
};
#define RX_HEADER       60

typedef struct T113Wifi {
    NICState *nic;
    NICConf conf;
    qemu_irq irq;                   /* the card's interrupt line, to the SD controller */
    uint8_t mac[6];
    bool debug;

    /* SDIO */
    uint8_t f0[0x3000];             /* card registers and CIS */
    uint8_t fn[3][0x20];            /* the functions' registers, as written */
    unsigned out;                   /* the function an answer goes out on */
    struct {
        bool active, write;
        unsigned func, addr, len, pos;
        uint8_t buf[256 * 512];
    } xfer;

    GHashTable *ram;                /* the chip's memory, by page: what the driver wrote into it */
    GQueue rxq[3];                  /* GByteArray: what waits for the host on each function, in whole blocks */

    /* the firmware's part */
    uint8_t vif;
    const ScribblerAP *ap;              /* the network joined (or being joined) */
    bool joined;
    ScribblerAPLink link;
    QEMUTimer *eapol_timer;
} T113Wifi;

static T113Wifi *the_wifi;          /* one chip per board; the card object carries no state of its own */

#define DPRINT(w, ...) do { if ((w)->debug) { fprintf(stderr, "wifi: " __VA_ARGS__); } } while (0)

/* ---- to the host ---- */

static void wifi_irq(T113Wifi *w)
{
    /* the card's line: something waits on a function the host has asked to be told of */
    unsigned pending = (!g_queue_is_empty(&w->rxq[1]) ? 2 : 0) | (!g_queue_is_empty(&w->rxq[2]) ? 4 : 0);

    qemu_set_irq(w->irq, (w->f0[0x04] & 1) && (w->f0[0x04] & pending));
}

/* one unit, alone in a read of its own: header, body, zeros up to whole blocks */
static void wifi_queue_unit(T113Wifi *w, const uint8_t *unit, size_t len)
{
    GByteArray *f = g_byte_array_sized_new(ROUND_UP(len + 4, 512));

    g_byte_array_append(f, unit, len);
    g_byte_array_set_size(f, ROUND_UP(len + 4, 512));
    memset(f->data + len, 0, f->len - len);
    g_queue_push_tail(&w->rxq[w->out], f);
    wifi_irq(w);
}

static void wifi_msg(T113Wifi *w, uint16_t id, const void *param, size_t len)
{
    g_autofree uint8_t *u = g_malloc0(16 + len);

    stw_le_p(u, 12 + len);
    u[2] = UNIT_MSG;
    stw_le_p(u + 4, id);
    stw_le_p(u + 10, len);
    stl_le_p(u + 12, 0xaddede2a);
    if (len) {
        memcpy(u + 16, param, len);
    }
    DPRINT(w, "<- msg %04x, %zu bytes\n", id, len);
    wifi_queue_unit(w, u, 16 + len);
}

/* a network packet (Ethernet: to, from, type, payload) as the chip hands it over: an 802.11 frame from the access point */
static void wifi_deliver(T113Wifi *w, const uint8_t *eth, size_t size)
{
    size_t flen = 24 + 8 + (size - 14);
    g_autofree uint8_t *u = g_malloc0(RX_HEADER + flen);
    uint8_t *f = u + RX_HEADER;

    stw_le_p(u, flen);
    u[14] = w->ap ? w->ap->rssi : -50;
    u[48] = 0x40;                   /* "hand it up" */
    u[49] = w->vif;
    u[50] = u[51] = 0xff;
    f[0] = 0x08; f[1] = 0x02;       /* data, from the access point */
    memcpy(f + 4, eth, 6);
    memcpy(f + 10, w->ap->bssid, 6);
    memcpy(f + 16, eth + 6, 6);
    f[24] = f[25] = 0xaa; f[26] = 0x03;
    memcpy(f + 30, eth + 12, 2);
    memcpy(f + 32, eth + 14, size - 14);
    wifi_queue_unit(w, u, RX_HEADER + flen);
}

/* ---- the access point's side ---- */

static void wifi_eapol_out(void *opaque, const uint8_t *eapol, size_t len)
{
    T113Wifi *w = opaque;
    g_autofree uint8_t *eth = g_malloc(14 + len);

    memcpy(eth, w->mac, 6);
    memcpy(eth + 6, w->ap->bssid, 6);
    eth[12] = 0x88; eth[13] = 0x8e;
    memcpy(eth + 14, eapol, len);
    wifi_deliver(w, eth, 14 + len);
}

static void wifi_eapol_start(void *opaque)
{
    T113Wifi *w = opaque;

    if (w->joined && w->ap) {
        scribbler_ap_link_start(&w->link, w->ap, w->mac, wifi_eapol_out, w);
    }
}

static void wifi_leave(T113Wifi *w, uint16_t reason)
{
    uint8_t ind[6] = { 0 };

    if (!w->joined) {
        return;
    }
    w->joined = false;
    w->link.state = 0;
    timer_del(w->eapol_timer);
    stw_le_p(ind, reason);
    ind[2] = w->vif;
    wifi_msg(w, SM_DISCONNECT_IND, ind, sizeof(ind));
}

static void wifi_scan(T113Wifi *w)
{
    int i;

    for (i = 0; i < SCRIBBLER_AP_COUNT; i++) {
        const ScribblerAP *ap = scribbler_ap(i);
        uint8_t r[12 + 256] = { 0 };
        size_t n = scribbler_ap_beacon(ap, r + 12);

        stw_le_p(r, n);
        stw_le_p(r + 2, 0x0080);
        stw_le_p(r + 4, 2407 + 5 * ap->channel);
        r[8] = w->vif;
        r[9] = ap->rssi;
        wifi_msg(w, SCANU_RESULT_IND, r, ROUND_UP(12 + n, 4));
    }
    wifi_msg(w, SCANU_START_CFM, "\0\0\0", 4);
}

static void wifi_connect(T113Wifi *w, const uint8_t *req, size_t len)
{
    g_autofree uint8_t *ind = g_malloc0(852);
    uint8_t status = 0, ies[64];
    const ScribblerAP *ap = NULL;
    uint16_t ie_len;
    size_t n;

    if (len < 64) {
        return;
    }
    ap = scribbler_ap_by_ssid(req + 1, MIN(req[0], 32));
    ie_len = MIN(lduw_le_p(req + 54), MIN(256, len - 64));
    w->vif = req[61];
    wifi_msg(w, SM_CONNECT_REQ + 1, &status, 1);
    ind[9] = w->vif;
    if (!ap || (ap->password && !(ldl_le_p(req + 48) & 8))) {
        /* no such network here; or one with a password, asked for without */
        stw_le_p(ind, 1);
        memcpy(ind + 2, req + 34, 6);
        wifi_msg(w, SM_CONNECT_IND, ind, 852);
        return;
    }
    wifi_leave(w, 3);
    w->ap = ap;
    w->joined = true;
    memcpy(ind + 2, ap->bssid, 6);
    /* station 0, channel context 0 (the driver sends nothing on any other) */
    stw_le_p(ind + 14, ie_len);
    memcpy(ind + 20, req + 64, ie_len);
    n = scribbler_ap_ies(ap, ies);
    /* the answer to the association: without the network's name */
    stw_le_p(ind + 16, n - (2 + ies[1]));
    memcpy(ind + 20 + ie_len, ies + 2 + ies[1], n - (2 + ies[1]));
    stw_le_p(ind + 820, 1);
    stw_le_p(ind + 824, 2407 + 5 * ap->channel);
    stl_le_p(ind + 828, 2407 + 5 * ap->channel);
    wifi_msg(w, SM_CONNECT_IND, ind, 852);
    if (ap->password) {
        /* the access point opens the key agreement, a moment after it has said yes */
        timer_mod(w->eapol_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
    } else {
        scribbler_ap_link_start(&w->link, ap, w->mac, wifi_eapol_out, w);
    }
    qemu_flush_queued_packets(qemu_get_queue(w->nic));
}

/* ---- the chip's memory ---- */

static uint8_t *ram_page(T113Wifi *w, uint32_t addr, bool make)
{
    uint8_t *p = g_hash_table_lookup(w->ram, GUINT_TO_POINTER(addr >> 12));

    if (!p && make) {
        p = g_malloc0(4096);
        g_hash_table_insert(w->ram, GUINT_TO_POINTER(addr >> 12), p);
    }
    return p;
}

static void ram_write(T113Wifi *w, uint32_t addr, const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        ram_page(w, addr + i, true)[(addr + i) & 0xfff] = data[i];
    }
}

static uint32_t ram_read32(T113Wifi *w, uint32_t addr)
{
    uint8_t b[4] = { 0 };
    int i;

    for (i = 0; i < ARRAY_SIZE(chip_words); i++) {
        if (chip_words[i].addr == addr) {
            return chip_words[i].value;
        }
    }
    for (i = 0; i < 4; i++) {
        uint8_t *p = ram_page(w, addr + i, false);

        b[i] = p ? p[(addr + i) & 0xfff] : 0;
    }
    return ldl_le_p(b);
}

/* ---- from the host ---- */

static void wifi_message(T113Wifi *w, uint16_t id, const uint8_t *p, size_t len)
{
    uint8_t a[64] = { 0 };
    uint32_t v;

    DPRINT(w, "-> msg %04x, %zu bytes\n", id, len);
    switch (id) {
    case DBG_MEM_READ_REQ:
        stl_le_p(a, ldl_le_p(p));
        stl_le_p(a + 4, ram_read32(w, ldl_le_p(p)));
        wifi_msg(w, id + 1, a, 8);
        break;
    case DBG_MEM_WRITE_REQ:
        ram_write(w, ldl_le_p(p), p + 4, 4);
        wifi_msg(w, id + 1, p, 8);
        break;
    case DBG_MEM_MASK_WRITE_REQ:
        v = (ram_read32(w, ldl_le_p(p)) & ~ldl_le_p(p + 4)) | (ldl_le_p(p + 8) & ldl_le_p(p + 4));
        stl_le_p(a, v);
        ram_write(w, ldl_le_p(p), a, 4);
        wifi_msg(w, id + 1, p, 8);
        break;
    case DBG_MEM_BLOCK_WRITE_REQ:
        if (len >= 8) {
            ram_write(w, ldl_le_p(p), p + 8, MIN(ldl_le_p(p + 4), len - 8));
        }
        wifi_msg(w, id + 1, a, 4);
        break;
    case DBG_START_APP_REQ:
        wifi_msg(w, id + 1, a, 4);      /* "the firmware runs": it is this file from the start */
        break;
    case MM_SET_STACK_START_REQ:
        wifi_msg(w, id + 1, a, 2);      /* no 5 GHz band */
        break;
    case MM_GET_FW_VERSION_REQ:
        a[0] = snprintf((char *)a + 1, 62, "scribbler AIC8800DC");
        wifi_msg(w, id + 1, a, 64);
        break;
    case MM_SET_RF_CALIB_REQ:
        wifi_msg(w, id + 1, a, 16);
        break;
    case MM_GET_MAC_ADDR_REQ:
        wifi_msg(w, id + 1, w->mac, 6);
        break;
    case MM_VERSION_REQ:
        stl_le_p(a, 0x06040300);
        stl_le_p(a + 16, 0x01000000);   /* a "modem" new enough for the driver's reading of received frames */
        stw_le_p(a + 24, 32);
        a[26] = 4;
        wifi_msg(w, id + 1, a, 28);
        break;
    case MM_ADD_IF_REQ:
        if (len >= 8) {
            memcpy(w->mac, p + 2, 6);   /* the interface's address, wherever the system has it from */
        }
        w->vif = 0;
        wifi_msg(w, id + 1, a, 2);
        break;
    case MM_KEY_ADD_REQ:
        /*
         * Two bytes, status and the key's place: so much room has the printer's driver for it
         * on its stack (rwnx_cfg80211_add_key in its aic8800_fdrv.ko), and it copies whatever
         * comes.  The later driver source has four here, and 32 for the next one, where this
         * one has 12: sizes are taken from the printer's module, not from that source.
         */
        a[1] = len >= 2 && p[1] != 0xff ? 0 : 1 + (p[0] & 3);
        wifi_msg(w, id + 1, a, 2);
        break;
    case MM_GET_STA_INFO_REQ:
        a[8] = w->ap ? w->ap->rssi : -50;
        wifi_msg(w, id + 1, a, 12);
        break;
    case MM_CFG_RSSI_REQ:
        wifi_msg(w, MM_CFG_RSSI_CFM, a, 0);
        break;
    case MM_RESET_REQ:
        wifi_leave(w, 3);
        wifi_msg(w, id + 1, a, 0);
        break;
    case SCANU_START_REQ:
        if (len >= 367) {
            w->vif = p[366];
        }
        wifi_msg(w, SCANU_START_CFM_ADDTIONAL, a, 0);
        wifi_scan(w);
        break;
    case SCANU_CANCEL_REQ:
        wifi_msg(w, id + 1, a, 1);
        break;
    case SM_CONNECT_REQ:
        wifi_connect(w, p, len);
        break;
    case SM_DISCONNECT_REQ:
        wifi_msg(w, id + 1, a, 0);
        wifi_leave(w, len >= 2 ? lduw_le_p(p) : 3);
        break;
    case SM_EXTERNAL_AUTH_REQUIRED_RSP:
        wifi_msg(w, 0x180c, a, 0);
        break;
    default:
        /* the rest wants no more than to hear that it was taken: the answer's number is the next */
        wifi_msg(w, id + 1, a, 0);
        break;
    }
}

/* a packet from the system: 28 bytes of description, then what follows the Ethernet header */
static void wifi_tx(T113Wifi *w, const uint8_t *d, size_t len)
{
    uint16_t plen = lduw_le_p(d), flags = lduw_le_p(d + 26);
    uint32_t hostid = ldl_le_p(d + 4);
    const uint8_t *payload = d + 28;
    g_autofree uint8_t *eth = NULL;

    if (len < 28 || plen > len - 28) {
        return;
    }
    if (hostid & 0x80000000) {
        /* the system wants to hear that this one went out (it does for the key agreement's) */
        uint8_t u[12] = { 8, 0, UNIT_TX_CFM, 0 };

        stl_le_p(u + 4, 9);
        stl_le_p(u + 8, hostid);
        wifi_queue_unit(w, u, 12);
    }
    if ((flags & 8) || !w->joined) {
        return;                         /* a management frame of its own making; or nobody to send to */
    }
    if (d[20] == 0x88 && d[21] == 0x8e) {
        int r = scribbler_ap_eapol(&w->link, payload, plen);

        DPRINT(w, "key agreement: %d\n", r);
        if (r < 0) {
            wifi_leave(w, 15);          /* as an access point does: "the 4-way handshake timed out" */
        } else if (r > 0) {
            qemu_flush_queued_packets(qemu_get_queue(w->nic));
        }
        return;
    }
    if (w->link.state != 3) {
        return;                         /* the access point lets nothing through before the keys are agreed */
    }
    eth = g_malloc(14 + plen);
    memcpy(eth, d + 8, 14);
    memcpy(eth + 14, payload, plen);
    qemu_send_packet(qemu_get_queue(w->nic), eth, 14 + plen);
}

/* what the host wrote to the chip: units one after another, each on a multiple of four */
static void wifi_written(T113Wifi *w, const uint8_t *buf, size_t len)
{
    size_t at = 0;

    while (at + 4 <= len) {
        size_t l = lduw_le_p(buf + at) & 0xfff;
        uint8_t type = buf[at + 2];

        if (!l || at + 4 + l > len + 4) {
            break;
        }
        if (type == UNIT_MSG) {
            /* length = 12 + parameters: a word of nothing, then id, task, sender, length */
            size_t plen = at + 16 <= len ? lduw_le_p(buf + at + 14) : 0;

            if (at + 16 + plen <= len) {
                wifi_message(w, lduw_le_p(buf + at + 8), buf + at + 16, plen);
            }
            break;                      /* one message to a write */
        } else if (type == UNIT_DATA_TX) {
            if (at + 4 + l <= len) {
                wifi_tx(w, buf + at + 4, l);
            }
            at += ROUND_UP(4 + l, 4);
        } else {
            break;
        }
    }
}

/* ---- network backend ---- */

static bool wifi_can_receive(NetClientState *nc)
{
    T113Wifi *w = qemu_get_nic_opaque(nc);

    return w->joined && w->link.state == 3 && g_queue_get_length(&w->rxq[1]) < 48;
}

static ssize_t wifi_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    T113Wifi *w = qemu_get_nic_opaque(nc);

    if (!w->joined || w->link.state != 3 || size < 14 || size > 2000) {
        return size;
    }
    if (!(buf[0] & 1) && memcmp(buf, w->mac, 6)) {
        return size;                    /* for another station */
    }
    wifi_deliver(w, buf, size);
    return size;
}

static NetClientInfo wifi_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = wifi_can_receive,
    .receive = wifi_receive,
};

/* ---- SDIO ---- */

static void wifi_pop(T113Wifi *w, unsigned func)
{
    GByteArray *f = g_queue_pop_head(&w->rxq[func]);

    if (f) {
        g_byte_array_unref(f);
    }
    if (func == 1 && g_queue_get_length(&w->rxq[1]) == 47) {
        qemu_flush_queued_packets(qemu_get_queue(w->nic));
    }
}

static void wifi_drop_all(T113Wifi *w)
{
    unsigned func;

    for (func = 1; func <= 2; func++) {
        while (!g_queue_is_empty(&w->rxq[func])) {
            wifi_pop(w, func);
        }
    }
}

static uint8_t io_read(T113Wifi *w, unsigned func, unsigned a)
{
    GByteArray *f;

    if (func == 0) {
        if (a == 0x03) {                        /* functions ready: those enabled */
            return w->f0[0x02] & 0x06;
        } else if (a == 0x05) {                 /* whose interrupt: of the functions with something waiting */
            return (!g_queue_is_empty(&w->rxq[1]) ? 2 : 0) | (!g_queue_is_empty(&w->rxq[2]) ? 4 : 0);
        }
        return a < sizeof(w->f0) ? w->f0[a] : 0;
    }
    if (func > 2) {
        return 0;
    }
    switch (a) {
    case 0x05:
        return 0x10;                            /* awake */
    case 0x09:
        return 0;                               /* woken, and gone to sleep, at once */
    case 0x0a:
        return 0x40;                            /* room for 64 units from the host */
    case 0x12:                                  /* what waits, in blocks: the next read takes it */
        f = g_queue_peek_head(&w->rxq[func]);
        return f ? MIN(f->len / 512, 63) : 0;
    default:
        return a < sizeof(w->fn[0]) ? w->fn[func][a] : 0;
    }
}

static void io_write(T113Wifi *w, unsigned func, unsigned a, uint8_t v)
{
    if (func == 0) {
        if (a == 0x06) {
            w->xfer.active = false;
            if (v & 8) {                        /* card reset */
                wifi_drop_all(w);
                w->joined = false;
            }
        } else if (a < 0x1000 && a != 0x00 && a != 0x08 && a != 0x09 && a != 0x0a && a != 0x0b) {
            w->f0[a] = v;
        }
    } else if (func <= 2 && a < sizeof(w->fn[0])) {
        w->fn[func][a] = v;
    }
    wifi_irq(w);
}

static void xfer_start(T113Wifi *w, uint32_t arg)
{
    unsigned func = (arg >> 28) & 7, count = arg & 0x1ff, a = (arg >> 9) & 0x1ffff, i;
    unsigned blk = func ? lduw_le_p(w->f0 + func * 0x100 + 0x10) : lduw_le_p(w->f0 + 0x10);

    w->xfer.len = arg & (1 << 27) ? count * (blk ? blk : 512) : (count ? count : 512);
    w->xfer.len = MIN(w->xfer.len, sizeof(w->xfer.buf));
    w->xfer.write = arg >> 31;
    w->xfer.func = func;
    w->xfer.addr = a;
    w->xfer.pos = 0;
    w->xfer.active = true;
    if (w->xfer.write) {
        return;
    }
    memset(w->xfer.buf, 0, w->xfer.len);
    if ((func == 1 || func == 2) && a == 0x08) {
        GByteArray *f = g_queue_peek_head(&w->rxq[func]);

        if (f) {
            memcpy(w->xfer.buf, f->data, MIN(f->len, w->xfer.len));
            wifi_pop(w, func);
        }
        wifi_irq(w);
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            w->xfer.buf[i] = io_read(w, func, arg & (1 << 26) ? a + i : a);
        }
    }
}

static void xfer_written(T113Wifi *w)
{
    unsigned i;

    if ((w->xfer.func == 1 || w->xfer.func == 2) && w->xfer.addr == 0x07) {
        w->out = w->xfer.func;                  /* the answers go back the way the question came */
        wifi_written(w, w->xfer.buf, w->xfer.len);
        w->out = 1;
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            io_write(w, w->xfer.func, w->xfer.addr + i, w->xfer.buf[i]);
        }
    }
}

static size_t wifi_do_command(SDState *sd, SDRequest *req, uint8_t *resp, size_t respsz)
{
    T113Wifi *w = the_wifi;
    unsigned func = (req->arg >> 28) & 7, a = (req->arg >> 9) & 0x1ffff;
    uint32_t r;

    switch (req->cmd) {
    case 5:                                     /* SDIO card, two functions, 3.3 V */
        r = 0x80000000 | 2 << 28 | 0x00ff8000;
        break;
    case 3:
        r = 1 << 16;
        break;
    case 7:
        r = 0x00001e00;
        break;
    case 52:
        if (req->arg >> 31) {
            io_write(w, func, a, req->arg & 0xff);
        }
        r = 0x1000 | (req->arg >> 31 && !(req->arg & (1 << 27)) ? req->arg & 0xff : io_read(w, func, a));
        break;
    case 53:
        xfer_start(w, req->arg);
        r = 0x1000;
        break;
    default:                                    /* not a memory card: no answer to the rest */
        return 0;
    }
    stl_be_p(resp, r);
    return 4;
}

static size_t wifi_write_data(SDState *sd, const void *buf, size_t len)
{
    T113Wifi *w = the_wifi;
    size_t n = MIN(len, w->xfer.len - w->xfer.pos);

    if (!w->xfer.active || !w->xfer.write || !n) {
        return len;
    }
    memcpy(w->xfer.buf + w->xfer.pos, buf, n);
    w->xfer.pos += n;
    if (w->xfer.pos >= w->xfer.len) {
        w->xfer.active = false;
        xfer_written(w);
    }
    return len;
}

static size_t wifi_read_data(SDState *sd, void *buf, size_t len)
{
    T113Wifi *w = the_wifi;
    size_t n = w->xfer.active && !w->xfer.write ? MIN(len, w->xfer.len - w->xfer.pos) : 0;

    memset(buf, 0, len);
    memcpy(buf, w->xfer.buf + w->xfer.pos, n);
    w->xfer.pos += n;
    if (w->xfer.active && w->xfer.pos >= w->xfer.len) {
        w->xfer.active = false;
    }
    return len;
}

static bool wifi_receive_ready(SDState *sd)
{
    return the_wifi->xfer.active && the_wifi->xfer.write;
}

static bool wifi_data_ready(SDState *sd)
{
    return the_wifi->xfer.active && !the_wifi->xfer.write;
}

static uint8_t wifi_dat_lines(SDState *sd) { return 0xf; }
static bool wifi_cmd_line(SDState *sd) { return true; }
static bool wifi_inserted(SDState *sd) { return true; }
static bool wifi_readonly(SDState *sd) { return false; }
static void wifi_set_voltage(SDState *sd, uint16_t mv) { }

static void wifi_reset(DeviceState *dev)
{
    T113Wifi *w = the_wifi;
    /* the maker and the card: AIC, 8800DC; the second function's number is not looked at */
    static const uint8_t manfid[] = { 0x20, 4, 0xa1, 0xc8, 0x8d, 0xc0 };
    static const uint8_t cis0[] = { 0x22, 4, 0x00, 0x00, 0x02, 0x32, 0xff };
    unsigned fn;

    wifi_drop_all(w);
    w->out = 1;
    memset(w->f0, 0, sizeof(w->f0));
    memset(w->fn, 0, sizeof(w->fn));
    memset(&w->xfer, 0, offsetof(typeof(w->xfer), buf));
    g_hash_table_remove_all(w->ram);
    w->joined = false;
    w->link.state = 0;
    w->f0[0x00] = 0x32;                         /* card register layout 2, SDIO 2.0 */
    w->f0[0x08] = 0x02;                         /* can do multi-block transfers */
    w->f0[0x0a] = 0x10;                         /* card information at 0x1000 */
    w->f0[0x13] = 0x01;                         /* high speed possible */
    memcpy(w->f0 + 0x1000, manfid, sizeof(manfid));
    memcpy(w->f0 + 0x1000 + sizeof(manfid), cis0, sizeof(cis0));
    for (fn = 1; fn <= 2; fn++) {
        uint8_t *c = w->f0 + 0x2000 + (fn - 1) * 0x100;

        w->f0[fn * 0x100] = 0x07;               /* a wireless network function */
        w->f0[fn * 0x100 + 0x0a] = 0x20 + (fn - 1);     /* its information at 0x2000, 0x2100 */
        memcpy(c, manfid, sizeof(manfid));
        c += sizeof(manfid);
        c[0] = 0x22; c[1] = 0x2a; c[2] = 1;     /* function description, 42 bytes */
        stw_le_p(c + 2 + 12, 512);              /* largest block */
        c[2 + 0x2a] = 0xff;
    }
    qemu_set_irq(w->irq, 0);
}

static void wifi_realize(DeviceState *dev, Error **errp)
{
}

static void wifi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SDCardClass *sc = (SDCardClass *)klass;

    dc->desc = "AIC8800DC Wi-Fi (SDIO), as two networks: scribbler with a password, and scribbler-open";
    dc->realize = wifi_realize;
    dc->vmsd = NULL;
    device_class_set_legacy_reset(dc, wifi_reset);
    sc->do_command = wifi_do_command;
    sc->write_data = wifi_write_data;
    sc->read_data = wifi_read_data;
    sc->receive_ready = wifi_receive_ready;
    sc->data_ready = wifi_data_ready;
    sc->get_dat_lines = wifi_dat_lines;
    sc->get_cmd_line = wifi_cmd_line;
    sc->get_inserted = wifi_inserted;
    sc->get_readonly = wifi_readonly;
    sc->set_voltage = wifi_set_voltage;
}

static const TypeInfo wifi_types[] = {
    {
        .name = TYPE_T113_WIFI,
        .parent = TYPE_SDMMC_COMMON,
        .class_init = wifi_class_init,
    },
};

DEFINE_TYPES(wifi_types)

void t113_wifi_init(BusState *sdbus, qemu_irq sdio_irq);

void t113_wifi_init(BusState *sdbus, qemu_irq sdio_irq)
{
    T113Wifi *w = g_new0(T113Wifi, 1);
    NICInfo *nd = qemu_find_nic_info(TYPE_T113_WIFI, true, NULL);
    DeviceState *card;

    the_wifi = w;
    w->irq = sdio_irq;
    w->debug = scribbler_getenv("WIFI_DEBUG") != NULL;
    w->ram = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    g_queue_init(&w->rxq[0]);
    g_queue_init(&w->rxq[1]);
    g_queue_init(&w->rxq[2]);
    w->out = 1;
    w->eapol_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_eapol_start, w);
    if (nd) {
        w->conf.macaddr = nd->macaddr;
        w->conf.peers.ncs[0] = nd->netdev;
        nd->instantiated = 1;
    }
    qemu_macaddr_default_if_unset(&w->conf.macaddr);
    memcpy(w->mac, w->conf.macaddr.a, 6);
    card = qdev_new(TYPE_T113_WIFI);
    /* the device's guard: QEMU's network code looks at it for every packet it delivers */
    w->nic = qemu_new_nic(&wifi_net_info, &w->conf, TYPE_T113_WIFI, "wifi",
                          &card->mem_reentrancy_guard, w);
    qemu_format_nic_info_str(qemu_get_queue(w->nic), w->conf.macaddr.a);
    qdev_realize_and_unref(card, sdbus, &error_fatal);
}
