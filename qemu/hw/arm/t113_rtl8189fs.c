/*
 * A Realtek RTL8189FS Wi-Fi chip (RTL8189FTV; its driver calls it "8188F") as an SDIO card.
 *
 * Not a radio.  The chip is modelled at the level the printers' own driver talks to it
 * (8189fs.ko v5.15.17 of the K2's, K3's and mBox's firmware): ~/scribbler-work/src/rtl8189fs.md
 * has what was read in that module, and what below is said to be "the study's".
 *
 *   SDIO card      CMD5/3/7/52/53, the card registers (CCCR, FBR, CIS); one function, whose
 *                  17 bits of address are: the SDIO block's own registers (0x00000), three
 *                  ports the system writes frames to (0x08000, 0x0a000, 0x0c000; the low bits
 *                  say how long), one it reads them from (0x0e000), and the chip's registers
 *                  (0x10000 + register)
 *   registers      MAC and baseband 0x000-0xfff are bytes that read as written, but for the
 *                  few the driver waits on (reg_read, reg_written); the radio's registers
 *                  behind 0x840 (write) and 0x824/0x8a0/0x8b8 (read); the efuse behind
 *                  0x30-0x33, with the network adapter's address in it
 *   firmware       stored nowhere and never run.  The driver loads it at every start (its
 *                  window is 0x1000-0x1fff); what a running firmware owes the driver is
 *                  played here: "runs" in 0x80, the report at 0x1a0 after the first start,
 *                  the command boxes always read, the word that a frame went out
 *   frames         to the chip: a 40-byte description, then an 802.11 frame; from it: 24
 *                  bytes, 32 of signal report, the frame, 4 of check sum
 *
 * The chip is a "soft MAC" one: the driver itself asks who is there, authenticates,
 * associates and wraps network packets into 802.11 data frames.  So this file is also the
 * air: on the channel the radio is tuned to, the access points of ../misc/scribbler_wifi_ap.c
 * ("scribbler" with a password, and "scribbler-open", open) send their beacons and answer;
 * after joining, packets go to and from the emulator's network backend.
 *
 * Encryption is the chip's work by default: the driver gives it the keys and expects
 * protected frames back decrypted, with the CCMP header and check sum still around the
 * payload.  But until it has seen one such frame it encrypts what it sends by itself, so
 * both forms come from the system and the first is decrypted here (the access point module
 * holds the keys it agreed).
 *
 * What a real chip answers where the driver does not care is not known (the card registers,
 * most reset values, the efuse's content, the report's bytes): such places say "inferred".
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

#define TYPE_RTL8189FS  "rtl8189fs-sdio"

/* the SDIO block's own registers */
enum {
    L_HIMR = 0x14, L_HISR = 0x18, L_RX_LEN = 0x1c, L_FREE_PAGES = 0x20, L_OQT_FREE = 0x2a,
    L_CPWM = 0x38, L_RPWM = 0x80, L_SUSPEND = 0x86,
};
#define HISR_RX         1               /* a transfer waits at the read port */

/* MAC registers that do more than store */
enum {
    R_APS_FSMCO = 0x04, R_9346CR = 0x0a, R_EFUSE_CTRL = 0x30, R_MCUFWDL = 0x80, R_SYS_CFG = 0xf0,
    R_CR = 0x100, R_C2HEVT = 0x1a0, R_HMETFR = 0x1cc, R_HMEBOX = 0x1d0, R_RQPN = 0x200,
    R_FREE_PAGES = 0x204, R_BCN_VALID = 0x20a, R_TXDMA_STATUS = 0x210, R_RQPN_NPQ = 0x214,
    R_LLT_INIT = 0x224, R_TSF = 0x560, R_CAM_CMD = 0x670, R_CAM_WRITE = 0x674, R_CAM_READ = 0x678,
    R_RF_READ_ADDR = 0x824, R_RF_WRITE = 0x840, R_RF_READ = 0x8a0, R_RF_READ_PI = 0x8b8,
};

#define TX_DESC         40
#define RX_DESC         24
#define RX_PHY_STATUS   32
#define RX_QUEUE_MAX    64

typedef struct Rtl8189fs {
    NICState *nic;
    NICConf conf;
    qemu_irq irq;                   /* the card's interrupt line, to the SD controller */
    int debug;                      /* SCRIBBLER_WIFI_DEBUG: 1 frames and events, 2 every register access as well */

    /* SDIO */
    uint8_t f0[0x3000];             /* card registers and CIS */
    struct {
        bool active, write;
        unsigned func, addr, len, pos;
        bool incr;
        uint8_t buf[64 * 512];
    } xfer;

    /* the chip */
    uint8_t local[0x100];           /* the SDIO block's registers, as written */
    uint8_t mac[0x1000];            /* MAC and baseband registers */
    uint32_t rf[0x100];             /* the radio's */
    uint8_t rf_addr;
    uint32_t cam[0x100];            /* the key memory: 32 entries of 8 words */
    uint8_t efuse[0x100];
    unsigned fw_bytes;              /* of the firmware being loaded */
    uint8_t ccx_done;               /* channel measurements finished: bit 0 CLM, bit 1 NHM */
    uint8_t c2h_seq;
    GQueue rxq;                     /* GByteArray: transfers that wait for the system */

    /* the air */
    uint8_t channel;
    QEMUTimer *beacon_timer, *eapol_timer;
    uint16_t seq;                   /* of the frames the access points send */
    const ScribblerAP *ap;              /* the network joined */
    bool joined;
    uint8_t sta[6];
    ScribblerAPLink link;
} Rtl8189fs;

static Rtl8189fs *the_chip;         /* one chip per board; the card object carries no state of its own */

#define DPRINT(w, ...) do { if ((w)->debug) { fprintf(stderr, "rtl8189fs: " __VA_ARGS__); } } while (0)
#define DPRINT2(w, ...) do { if ((w)->debug > 1) { fprintf(stderr, "rtl8189fs: " __VA_ARGS__); } } while (0)

/* ---- to the system ---- */

static void chip_irq(Rtl8189fs *w)
{
    uint32_t hisr = g_queue_is_empty(&w->rxq) ? 0 : HISR_RX;

    /* the card's line: the function's interrupt, wanted by the system in the card registers */
    qemu_set_irq(w->irq, (w->f0[0x04] & 3) == 3 && (hisr & ldl_le_p(w->local + L_HIMR)));
}

static bool chip_receives(Rtl8189fs *w)
{
    return (w->mac[R_CR] & 0xc0) == 0xc0;       /* the MAC's two directions switched on */
}

static void rx_drop_all(Rtl8189fs *w)
{
    GByteArray *t;

    while ((t = g_queue_pop_head(&w->rxq))) {
        g_byte_array_unref(t);
    }
}

/* one transfer: what one read of the port takes */
static void rx_queue(Rtl8189fs *w, GByteArray *t)
{
    if (g_queue_get_length(&w->rxq) >= RX_QUEUE_MAX) {
        g_byte_array_unref(t);                  /* nobody reads: the chip's buffer is full */
        return;
    }
    g_queue_push_tail(&w->rxq, t);
    chip_irq(w);
}

/*
 * A frame from the air, as the chip hands it on: description, signal report, the frame, four
 * bytes of check sum (the driver has the chip append it - register 0x608 bit 31 - and takes
 * off four bytes).  RATE: 0 for 1 Mbit/s (beacons and their like), 11 for 54 Mbit/s.
 * SECURITY: the cipher the chip decrypted with.
 */
static void rx_frame(Rtl8189fs *w, uint8_t *frame, size_t len, unsigned rate, unsigned security, int rssi)
{
    GByteArray *t = g_byte_array_sized_new(RX_DESC + RX_PHY_STATUS + len + 4);
    uint8_t d[RX_DESC + RX_PHY_STATUS] = { 0 }, *phy = d + RX_DESC;
    uint16_t seq = w->seq++ & 0xfff;

    stw_le_p(frame + 22, seq << 4);
    /*
     * length; signal report of 4 x 8 bytes, present; cipher.  Bit 27 ("not decrypted by the
     * chip") stays 0.  The driver reads no more of the first word than this, and of the
     * others the sequence number and the rate; what else a chip sets there is not known.
     */
    stl_le_p(d, (len + 4) | 4 << 16 | security << 20 | 1 << 26);
    stl_le_p(d + 8, seq);
    stl_le_p(d + 12, rate);
    stl_le_p(d + 20, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    if (rate <= 3) {
        /* the driver's reading of it: level = 2 * (-10 - the low five bits) with the high three = 3 */
        phy[5] = 3 << 5 | (CLAMP(-rssi / 2 - 10, 0, 31));
    } else {
        phy[0] = CLAMP(rssi / 2 + 55, 0, 63);   /* the path's gain */
        phy[4] = (rssi + 110) << 1;             /* the level */
        phy[13] = 0xc0;                         /* a clean signal */
        phy[15] = 0x50;                         /* 40 dB over the noise */
    }
    g_byte_array_append(t, d, sizeof(d));
    g_byte_array_append(t, frame, len);
    g_byte_array_append(t, (const uint8_t *)"\0\0\0\0", 4);
    DPRINT(w, "<- frame %02x%02x, %zu bytes, seq %u\n", frame[1], frame[0], len, seq);
    rx_queue(w, t);
}

/*
 * The firmware's word that a frame went out and was acknowledged, for a frame that asked to
 * hear it: a "C2H" packet, number 3.  The driver reads the first byte after the two of
 * heading only (its two high bits: failed); a real report's other bytes are not known.
 */
static void rx_tx_report(Rtl8189fs *w)
{
    GByteArray *t = g_byte_array_sized_new(RX_DESC + 10);
    uint8_t d[RX_DESC + 10] = { 0 };

    stl_le_p(d, 10);
    stl_le_p(d + 8, 1 << 28);                   /* not a frame: a message of the firmware */
    d[RX_DESC] = 0x03;
    d[RX_DESC + 1] = w->c2h_seq++;
    g_byte_array_append(t, d, sizeof(d));
    DPRINT(w, "<- report: sent\n");
    rx_queue(w, t);
}

/* ---- the air ---- */

static void air_leave(Rtl8189fs *w)
{
    if (w->joined) {
        DPRINT(w, "left %s\n", w->ap->ssid);
    }
    w->joined = false;
    w->link.state = 0;
    timer_del(w->eapol_timer);
}

/* the access point's part of the key agreement goes out as data frames, not encrypted */
static void air_eapol_out(void *opaque, const uint8_t *eapol, size_t len)
{
    Rtl8189fs *w = opaque;
    g_autofree uint8_t *eth = g_malloc(14 + len), *f = g_malloc(14 + len + SCRIBBLER_AP_DATA_ROOM);
    size_t n;

    memcpy(eth, w->sta, 6);
    memcpy(eth + 6, w->ap->bssid, 6);
    eth[12] = 0x88; eth[13] = 0x8e;
    memcpy(eth + 14, eapol, len);
    n = scribbler_ap_data_frame(&w->link, eth, 14 + len, false, false, f);
    rx_frame(w, f, n, 11, 0, w->ap->rssi);
}

static void air_eapol_start(void *opaque)
{
    Rtl8189fs *w = opaque;

    if (w->joined) {
        scribbler_ap_link_start(&w->link, w->ap, w->sta, air_eapol_out, w);
    }
}

static void air_beacons(void *opaque)
{
    Rtl8189fs *w = opaque;
    int i;

    if (!chip_receives(w)) {
        return;                                 /* started again when the MAC is switched on */
    }
    for (i = 0; i < SCRIBBLER_AP_COUNT; i++) {
        const ScribblerAP *ap = scribbler_ap(i);
        uint8_t f[SCRIBBLER_AP_MGMT_MAX];

        /*
         * Everything on the channel is handed on, also another network's beacons while one
         * is joined: which bits of the receive filter (0x608) would keep them back is known
         * from an older driver's source only, and the driver sorts them out itself.
         */
        if (ap->channel == w->channel && g_queue_get_length(&w->rxq) < RX_QUEUE_MAX / 4) {
            rx_frame(w, f, scribbler_ap_beacon(ap, f), 0, 0, ap->rssi);
        }
    }
    timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 102400);
}

static void air_tuned(Rtl8189fs *w, uint8_t channel)
{
    if (channel != w->channel) {
        DPRINT(w, "channel %u\n", channel);
        w->channel = channel;
        /* whoever is there is heard a moment after arriving */
        timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 3000);
    }
}

/* an 802.11 frame the chip was given to send; ENCRYPT: and to encrypt before */
static void air_sent(Rtl8189fs *w, const uint8_t *f, size_t len, bool encrypt)
{
    uint8_t out[SCRIBBLER_AP_MGMT_MAX];
    const ScribblerAP *ap;
    int i;

    if (len < 24) {
        return;
    }
    DPRINT(w, "-> frame %02x%02x, %zu bytes%s\n", f[1], f[0], len, encrypt ? ", for the chip to encrypt" : "");
    switch (f[0] & 0xfc) {
    case 0x40:                                  /* "who is there?": to all, or to one network by name */
        for (i = 0; i < SCRIBBLER_AP_COUNT; i++) {
            const uint8_t *e = f + 24;

            ap = scribbler_ap(i);
            while (e + 2 <= f + len && e[0] != 0) {
                e += 2 + e[1];
            }
            if (ap->channel != w->channel || e + 2 > f + len || e + 2 + e[1] > f + len ||
                (e[1] && (e[1] != strlen(ap->ssid) || memcmp(e + 2, ap->ssid, e[1])))) {
                continue;
            }
            if ((f[4] & 1) || !memcmp(f + 4, ap->bssid, 6)) {
                rx_frame(w, out, scribbler_ap_probe_response(ap, f + 10, out), 0, 0, ap->rssi);
            }
        }
        return;
    case 0xb0:                                  /* authentication: the first frame of an open one is answered "yes" */
        ap = scribbler_ap_by_bssid(f + 4);
        if (ap && ap->channel == w->channel && len >= 30 && lduw_le_p(f + 26) == 1) {
            uint16_t alg = lduw_le_p(f + 24);

            /* 13: "that way of authenticating is not done here" */
            rx_frame(w, out, scribbler_ap_auth_response(ap, f + 10, alg, alg ? 13 : 0, out), 0, 0, ap->rssi);
        }
        return;
    case 0x00:                                  /* association, and association anew */
    case 0x20:
        ap = scribbler_ap_by_bssid(f + 4);
        if (!ap || ap->channel != w->channel) {
            return;
        }
        air_leave(w);
        w->ap = ap;
        w->joined = true;
        memcpy(w->sta, f + 10, 6);
        DPRINT(w, "joined %s\n", ap->ssid);
        rx_frame(w, out, scribbler_ap_assoc_response(ap, f + 10, (f[0] & 0xfc) == 0x20, 0, out), 0, 0, ap->rssi);
        if (ap->password) {
            /* the access point opens the key agreement, a moment after it has said yes */
            timer_mod(w->eapol_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
        } else {
            scribbler_ap_link_start(&w->link, ap, w->sta, air_eapol_out, w);
            qemu_flush_queued_packets(qemu_get_queue(w->nic));
        }
        return;
    case 0xa0:                                  /* the client leaves */
    case 0xc0:
        if (w->joined && !memcmp(f + 4, w->ap->bssid, 6)) {
            air_leave(w);
        }
        return;
    }
    if ((f[0] & 0x0c) == 0x08 && w->joined && !memcmp(f + 10, w->sta, 6)) {
        /*
         * Data.  A protected frame that the chip was not asked to encrypt was encrypted by
         * the driver: what the access point receives, to be decrypted.  One it was asked to
         * encrypt has its payload in clear and no check sum yet: taken as it is.
         */
        g_autofree uint8_t *eth = g_malloc(len);
        size_t n = scribbler_ap_data_to_eth(&w->link, f, len, !encrypt, eth);

        if (!n) {
            if ((f[0] & 0x4c) == 0x08) {
                DPRINT(w, "a data frame that is not understood%s\n", f[1] & 0x40 ? " (protected)" : "");
            }
            return;
        }
        if ((f[1] & 0x40) && !encrypt) {
            DPRINT(w, "encrypted by the driver: decrypted, its check sum is right\n");
        }
        if (eth[12] == 0x88 && eth[13] == 0x8e) {
            int r = scribbler_ap_eapol(&w->link, eth + 14, n - 14);

            DPRINT(w, "key agreement: %d\n", r);
            if (r < 0) {
                /* as an access point does: "the 4-way handshake timed out", and the client is out */
                rx_frame(w, out, scribbler_ap_deauth(w->ap, w->sta, 15, out), 0, 0, w->ap->rssi);
                air_leave(w);
            } else if (r > 0) {
                qemu_flush_queued_packets(qemu_get_queue(w->nic));
            }
            return;
        }
        if (w->link.state != 3 || (w->ap->password && !(f[1] & 0x40))) {
            return;                             /* the access point lets nothing through before the keys are agreed */
        }
        qemu_send_packet(qemu_get_queue(w->nic), eth, n);
    }
}

/* what the system wrote to one of the three ports: descriptions and frames, each on a multiple of 8 */
static void tx_written(Rtl8189fs *w, const uint8_t *buf, size_t len)
{
    size_t at = 0;
    unsigned frames = 1, i;

    for (i = 0; i < frames && at + TX_DESC <= len; i++) {
        const uint8_t *d = buf + at;
        uint32_t d0 = ldl_le_p(d), d1 = ldl_le_p(d + 4), d2 = ldl_le_p(d + 8);
        size_t size = d0 & 0xffff, offset = ((d0 >> 16) & 0xff) + ((d1 >> 24) & 0x1f) * 8;
        unsigned queue = (d1 >> 8) & 0x1f, sec = (d1 >> 22) & 3;

        if (i == 0 && d[31]) {
            frames = d[31];                     /* the first says how many share the transfer */
        }
        if (offset < TX_DESC || at + offset + size > len || !size) {
            DPRINT(w, "-> a transfer of %zu bytes that is not understood at %zu\n", len, at);
            break;
        }
        DPRINT2(w, "-> description: %zu bytes, queue %02x, cipher %u%s\n", size, queue, sec, d2 & (1 << 19) ? ", report" : "");
        if (queue == 0x10 || (size >= 2 && (d[offset] & 0xfc) == 0x80)) {
            /*
             * For the beacon queue: at joining the driver puts there what the firmware is to
             * send by itself later (null frames and the like).  Kept nowhere; the chip says
             * "it is in".  (That the driver writes frames beginning as a beacon straight to
             * the port is read in the module; the queue's number 0x10 only in older source.)
             */
            w->mac[R_BCN_VALID] |= 1;
            DPRINT(w, "-> %zu bytes for the firmware to keep\n", size);
        } else {
            air_sent(w, d + offset, size, sec != 0);
        }
        if (d2 & (1 << 19)) {
            rx_tx_report(w);
        }
        at = ROUND_UP(at + offset + size, 8);
    }
}

/* ---- network backend ---- */

static bool nic_can_receive(NetClientState *nc)
{
    Rtl8189fs *w = qemu_get_nic_opaque(nc);

    /* with no client the access point has nobody to send to: taken and dropped, not kept for later */
    return !w->joined || w->link.state != 3 || g_queue_get_length(&w->rxq) < RX_QUEUE_MAX * 3 / 4;
}

static ssize_t nic_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Rtl8189fs *w = qemu_get_nic_opaque(nc);
    g_autofree uint8_t *f = NULL;
    bool protect;
    size_t n;

    if (!w->joined || w->link.state != 3 || size < 14 || size > 2000) {
        return size;
    }
    if (!(buf[0] & 1) && memcmp(buf, w->sta, 6)) {
        return size;                            /* for another station */
    }
    /*
     * On the network with a password: as the chip hands a frame on that it has decrypted -
     * payload in clear, the CCMP header before it and the check sum after it still there,
     * and "decrypted" in the description.
     */
    protect = w->ap->password != NULL;
    f = g_malloc(size + SCRIBBLER_AP_DATA_ROOM);
    n = scribbler_ap_data_frame(&w->link, buf, size, protect, true, f);
    /* cipher 4: AES, as the driver numbers them (it takes the cipher from its own state; inferred) */
    rx_frame(w, f, n, 11, protect ? 4 : 0, w->ap->rssi);
    return size;
}

static NetClientInfo nic_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = nic_can_receive,
    .receive = nic_receive,
};

/* ---- the chip's registers ---- */

static void fw_started(Rtl8189fs *w)
{
    /* inferred values, the study's B.1.4: every function, 40 MHz, one antenna, 802.11n; the cut as register 0xf0 says */
    static const uint8_t hidden_report[13] = { 0, 0, 0, 0, 0x00, 0x0f, 0x26, 0x08, 0x0f, 0, 0, 0, 0 };

    DPRINT(w, "firmware started (%u bytes loaded)\n", w->fw_bytes);
    w->fw_bytes = 0;
    w->mac[R_MCUFWDL] |= 0xc0;                  /* "initialised", "runs from RAM" */
    if (w->mac[R_C2HEVT] == 0xfd) {
        /* asked for before the start: what the chip is, through registers */
        w->mac[R_C2HEVT] = 0x19;
        memcpy(w->mac + R_C2HEVT + 2, hidden_report, sizeof(hidden_report));
    }
}

static void mac_off(Rtl8189fs *w)
{
    /*
     * The MAC's power is taken away: what it held is gone (inferred - the driver writes
     * everything anew after each power-on and nothing was found that relies on either).
     * The first bytes are the power control's own and stay.
     */
    DPRINT(w, "MAC off\n");
    memset(w->mac + 8, 0, sizeof(w->mac) - 8);
    /*
     * What a register holds after power-on is known for one: the driver looks at 0x63a
     * before writing it and complains unless it finds 0x100a.  (It complains about 0x63c
     * too, whose value it has just written differently itself.)
     */
    stw_le_p(w->mac + 0x63a, 0x100a);
    memset(w->rf, 0, sizeof(w->rf));
    w->ccx_done = 0;
    w->channel = 0;
    timer_del(w->beacon_timer);
    air_leave(w);
    rx_drop_all(w);
}

static uint8_t reg_read(Rtl8189fs *w, unsigned r)
{
    uint8_t v;

    if (r >= sizeof(w->mac)) {
        return 0;                               /* the firmware's window and beyond */
    }
    v = w->mac[r];
    switch (r) {
    case R_APS_FSMCO + 2:
        return v | 0x02;                        /* power is there */
    case R_9346CR:
        return (v & ~0x30) | 0x20;              /* settings come from the efuse, and were loaded */
    case R_SYS_CFG ... R_SYS_CFG + 3:
        /*
         * What the chip is.  The driver looks at bit 23 (0: not a test chip), 19:18 (maker
         * of the silicon) and 15:12 (cut): "SMIC, B cut", as a public boot log of this chip
         * has it.  The other bits of a real one are not known.
         */
        return 0x00041000 >> (r - R_SYS_CFG) * 8;
    case R_HMETFR:
        return v & 0xf0;                        /* the firmware has read every command box */
    case R_RQPN + 3:
        return v & 0x7f;                        /* bit 31 loads the counts and is gone (inferred) */
    case R_FREE_PAGES ... R_FREE_PAGES + 3:
        /* free pages of the queues: all of them, nothing waits here to be sent */
        return reg_read(w, r - R_FREE_PAGES + R_RQPN);
    case R_RQPN_NPQ + 1:
    case R_RQPN_NPQ + 3:
        /* and of the two queues counted here: beside each count, how much of it is free (the driver's own status print reads them so) */
        return w->mac[r - 1];
    case R_TXDMA_STATUS ... R_TXDMA_STATUS + 3:
        return 0;                               /* no transmit error, ever */
    case 0x286:
        return v | (v & 0x04 ? 0x02 : 0);       /* 0x284: bit 18 "empty the receive buffer", bit 17 "done" */
    case 0x41b:
        return v | 0x05;                        /* 0x41a bits 10, 8: the queues are empty */
    case R_TSF ... R_TSF + 7:
        return qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) >> (r - R_TSF) * 8;    /* the chip's clock (inferred) */
    case 0x5f8 ... 0x5fa:
        return 0;                               /* nothing left in any queue */
    case 0x604:
        return v & 0x7f;                        /* the firmware is not asleep */
    case R_CAM_CMD + 3:
        return v & 0x7f;                        /* the key memory is done at once */
    case R_RF_READ ... R_RF_READ + 3:
        return w->rf[w->rf_addr] >> (r - R_RF_READ) * 8;
    case R_RF_READ_PI ... R_RF_READ_PI + 3:
        return w->rf[w->rf_addr] >> (r - R_RF_READ_PI) * 8;
    case 0x8b6:
        /*
         * 0x8b4 bits 16, 17: the two measurements of how busy the channel is are done (see
         * 0x890).  The counts (0x8d0...) stay 0: nobody else is on the air.
         */
        return w->ccx_done;
    case 0x8b4: case 0x8b5: case 0x8b7:         /* the rest of it, a spectrum report: nothing to notch out */
    case 0xe94 ... 0xe97:                       /* the four results of the IQ calibration: with 0 the */
    case 0xe9c ... 0xe9f:                       /* driver keeps its tables' values (the study's C.3) */
    case 0xea4 ... 0xea7:
    case 0xeac ... 0xeaf:
        return 0;
    }
    return v;
}

/* register R was written (already stored); OLD: what it held */
static void reg_written(Rtl8189fs *w, unsigned r, uint8_t old)
{
    uint8_t v = w->mac[r];
    uint32_t d;

    switch (r) {
    case R_APS_FSMCO + 1:
        w->mac[r] &= ~0x03;                     /* "switch the MAC on", "off": done at once */
        if (v & 0x02) {
            mac_off(w);
        }
        break;
    case 0x03:
        if ((v & ~old & 0x04) && (w->mac[R_MCUFWDL] & 0x03) == 0x02) {
            /* the chip's processor let go, the firmware said to be loaded and loading switched off */
            fw_started(w);
        }
        break;
    case R_EFUSE_CTRL + 3:
        if (!(v & 0x80)) {
            /* read one byte of the efuse: address in 0x31 and two bits of 0x32, done at once */
            unsigned a = w->mac[R_EFUSE_CTRL + 1] | (w->mac[R_EFUSE_CTRL + 2] & 3) << 8;

            w->mac[R_EFUSE_CTRL] = a < sizeof(w->efuse) ? w->efuse[a] : 0xff;
            w->mac[r] |= 0x80;
        }
        break;
    case R_CR:
        if (chip_receives(w) && !timer_pending(w->beacon_timer)) {
            timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 3000);
        }
        break;
    case 0x890:
        /*
         * Bits 0, 1 start a measurement of how busy the channel is.  Done at once; "done"
         * stays when the driver takes the bit back, which it does before it looks (seen in
         * its accesses during a scan; without an answer it logs an error for every channel).
         */
        w->ccx_done |= v & ~old & 0x03;
        break;
    case 0x1cf:
        if (v & 0x20) {
            w->mac[0x03] &= ~0x04;              /* the firmware stops itself */
        }
        break;
    case R_HMEBOX + 3: case R_HMEBOX + 7: case R_HMEBOX + 11: case R_HMEBOX + 15:
        /* a command to the firmware: none wants an answer */
        DPRINT(w, "-> command %02x: %02x %02x %02x | %02x %02x %02x %02x\n", w->mac[r - 3], w->mac[r - 2], w->mac[r - 1], v,
               w->mac[r - 3 + 0x20], w->mac[r - 2 + 0x20], w->mac[r - 1 + 0x20], w->mac[r + 0x20]);
        break;
    case R_BCN_VALID:
        /* "what was written for the beacon queue is in": cleared by writing 1 */
        w->mac[r] = (v & 0xfe) | (old & ~v & 1);
        break;
    case R_LLT_INIT + 2:
        w->mac[r] &= ~0x01;                     /* 0x224 bit 16: the buffer's page list is made, at once */
        break;
    case R_CAM_CMD + 3:
        if (v & 0x80) {
            d = ldl_le_p(w->mac + R_CAM_CMD);
            if (d & (1 << 16)) {
                w->cam[d & 0xff] = ldl_le_p(w->mac + R_CAM_WRITE);
                DPRINT2(w, "key memory %02x = %08x\n", d & 0xff, w->cam[d & 0xff]);
            } else {
                stl_le_p(w->mac + R_CAM_READ, w->cam[d & 0xff]);
            }
        }
        break;
    case R_RF_READ_ADDR + 3:
        if (v & 0x80) {
            w->rf_addr = (ldl_le_p(w->mac + R_RF_READ_ADDR) >> 23) & 0xff;
        }
        break;
    case R_RF_WRITE + 3:
        d = ldl_le_p(w->mac + R_RF_WRITE);
        r = (d >> 20) & 0xff;
        w->rf[r] = d & 0xfffff;
        DPRINT2(w, "radio %02x = %05x\n", r, d & 0xfffff);
        if (r == 0x18) {
            w->rf[r] &= ~0x8000;                /* "calibrate the oscillator": done at once */
            if (chip_receives(w)) {
                air_tuned(w, d & 0xff);
            } else {
                w->channel = d & 0xff;
            }
        }
        break;
    }
}

static void reg_write(Rtl8189fs *w, unsigned r, uint8_t v)
{
    uint8_t old;

    if (r >= sizeof(w->mac)) {
        if (r >= 0x1000 && r < 0x2000) {
            w->fw_bytes++;                      /* the firmware's window: taken and not kept */
        }
        return;
    }
    old = w->mac[r];
    w->mac[r] = v;
    reg_written(w, r, old);
}

static uint8_t local_read(Rtl8189fs *w, unsigned a)
{
    GByteArray *t = g_queue_peek_head(&w->rxq);

    switch (a) {
    case L_HISR:
        return t ? HISR_RX : 0;
    case L_HISR + 1 ... L_HISR + 3:
        return 0;
    case L_RX_LEN:
        return t ? t->len : 0;
    case L_RX_LEN + 1:
        return t ? t->len >> 8 : 0;
    /*
     * Free pages of the transmit buffer: all the driver has given each queue (0x200, 0x214),
     * since nothing waits here.  This build of the driver takes more than that for a fault.
     */
    case L_FREE_PAGES:
        return w->mac[R_RQPN];                  /* high queue */
    case L_FREE_PAGES + 2:
        return w->mac[R_RQPN_NPQ];              /* normal */
    case L_FREE_PAGES + 4:
        return w->mac[R_RQPN + 1];              /* low */
    case L_FREE_PAGES + 6:
        return w->mac[R_RQPN + 2];              /* shared */
    case L_FREE_PAGES + 1: case L_FREE_PAGES + 3: case L_FREE_PAGES + 5: case L_FREE_PAGES + 7:
        return 0;
    case L_OQT_FREE:
        return 0x20;                            /* room for frames on their way out (the number: inferred) */
    case L_SUSPEND:
        /* bit 0: the system asks the block to sleep; bit 1: it is awake */
        return (w->local[a] & ~0x02) | (w->local[a] & 0x01 ? 0 : 0x02);
    }
    return a < sizeof(w->local) ? w->local[a] : 0;
}

static void local_write(Rtl8189fs *w, unsigned a, uint8_t v)
{
    if (a >= sizeof(w->local)) {
        return;
    }
    w->local[a] = v;
    if (a == L_RPWM && (v & 0x40)) {
        /* "wake up, and say so": the firmware answers by turning bit 7 of its own word */
        w->local[L_CPWM] ^= 0x80;
        DPRINT(w, "woken from power save (%02x), answer %02x\n", v, w->local[L_CPWM]);
    }
}

static uint8_t f1_read(Rtl8189fs *w, unsigned a)
{
    uint8_t v = a < 0x1000 ? local_read(w, a) : a >= 0x10000 && a < 0x18000 ? reg_read(w, a - 0x10000) : 0;

    DPRINT2(w, "read  %s%03x: %02x\n", a < 0x1000 ? "L:" : "", a < 0x1000 ? a : a - 0x10000, v);
    return v;
}

static void f1_write(Rtl8189fs *w, unsigned a, uint8_t v)
{
    if (a < 0x1000) {
        DPRINT2(w, "write L:%03x = %02x\n", a, v);
        local_write(w, a, v);
    } else if (a >= 0x10000 && a < 0x18000) {
        if (a < 0x11000) {
            DPRINT2(w, "write %03x = %02x\n", a - 0x10000, v);
        }
        reg_write(w, a - 0x10000, v);
    }
}

/* ---- SDIO ---- */

static uint8_t io_read(Rtl8189fs *w, unsigned func, unsigned a)
{
    if (func == 0) {
        if (a == 0x03) {                        /* functions ready: the one, if enabled */
            return w->f0[0x02] & 0x02;
        } else if (a == 0x05) {                 /* whose interrupt */
            return !g_queue_is_empty(&w->rxq) && (ldl_le_p(w->local + L_HIMR) & HISR_RX) ? 2 : 0;
        }
        return a < sizeof(w->f0) ? w->f0[a] : 0;
    }
    return func == 1 ? f1_read(w, a) : 0;
}

static void io_write(Rtl8189fs *w, unsigned func, unsigned a, uint8_t v)
{
    if (func == 0) {
        if (a == 0x06) {
            w->xfer.active = false;
            if (v & 8) {                        /* card reset */
                mac_off(w);
                memset(w->local, 0, sizeof(w->local));
                memset(w->mac, 0, sizeof(w->mac));
            }
        } else if (a < 0x1000 && a != 0x00 && a != 0x08 && a != 0x09 && a != 0x0a && a != 0x0b) {
            w->f0[a] = v;
        }
    } else if (func == 1) {
        f1_write(w, a, v);
    }
    chip_irq(w);
}

static void xfer_start(Rtl8189fs *w, uint32_t arg)
{
    unsigned func = (arg >> 28) & 7, count = arg & 0x1ff, a = (arg >> 9) & 0x1ffff, i;
    unsigned blk = func ? lduw_le_p(w->f0 + func * 0x100 + 0x10) : lduw_le_p(w->f0 + 0x10);

    w->xfer.len = arg & (1 << 27) ? count * (blk ? blk : 512) : (count ? count : 512);
    w->xfer.len = MIN(w->xfer.len, sizeof(w->xfer.buf));
    w->xfer.write = arg >> 31;
    w->xfer.incr = arg & (1 << 26);
    w->xfer.func = func;
    w->xfer.addr = a;
    w->xfer.pos = 0;
    w->xfer.active = true;
    if (w->xfer.write) {
        return;
    }
    memset(w->xfer.buf, 0, w->xfer.len);
    if (func == 1 && (a & ~3u) == 0xe000) {
        /* the read port (its two low bits count the reads): what waits first, whole */
        GByteArray *t = g_queue_pop_head(&w->rxq);

        if (t) {
            memcpy(w->xfer.buf, t->data, MIN(t->len, w->xfer.len));
            g_byte_array_unref(t);
            if (g_queue_get_length(&w->rxq) == RX_QUEUE_MAX * 3 / 4 - 1) {
                qemu_flush_queued_packets(qemu_get_queue(w->nic));
            }
        }
        chip_irq(w);
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            w->xfer.buf[i] = io_read(w, func, w->xfer.incr ? a + i : a);
        }
    }
}

static void xfer_written(Rtl8189fs *w)
{
    unsigned i;

    if (w->xfer.func == 1 && w->xfer.addr >= 0x8000 && w->xfer.addr < 0xe000) {
        /* one of the three write ports; which queue a frame is for, its description says */
        tx_written(w, w->xfer.buf, w->xfer.len);
        chip_irq(w);
    } else if (w->xfer.func == 1 && w->xfer.addr >= 0x11000 && w->xfer.addr < 0x12000) {
        w->fw_bytes += w->xfer.len;             /* the firmware's window: thousands of words at each start */
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            io_write(w, w->xfer.func, w->xfer.incr ? w->xfer.addr + i : w->xfer.addr, w->xfer.buf[i]);
        }
    }
}

static size_t card_do_command(SDState *sd, SDRequest *req, uint8_t *resp, size_t respsz)
{
    Rtl8189fs *w = the_chip;
    unsigned func = (req->arg >> 28) & 7, a = (req->arg >> 9) & 0x1ffff;
    uint32_t r;

    switch (req->cmd) {
    case 5:                                     /* SDIO card, one function, 3.3 V */
        r = 0x80000000 | 1 << 28 | 0x00ff8000;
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

static size_t card_write_data(SDState *sd, const void *buf, size_t len)
{
    Rtl8189fs *w = the_chip;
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

static size_t card_read_data(SDState *sd, void *buf, size_t len)
{
    Rtl8189fs *w = the_chip;
    size_t n = w->xfer.active && !w->xfer.write ? MIN(len, w->xfer.len - w->xfer.pos) : 0;

    memset(buf, 0, len);
    memcpy(buf, w->xfer.buf + w->xfer.pos, n);
    w->xfer.pos += n;
    if (w->xfer.active && w->xfer.pos >= w->xfer.len) {
        w->xfer.active = false;
    }
    return len;
}

static bool card_receive_ready(SDState *sd)
{
    return the_chip->xfer.active && the_chip->xfer.write;
}

static bool card_data_ready(SDState *sd)
{
    return the_chip->xfer.active && !the_chip->xfer.write;
}

static uint8_t card_dat_lines(SDState *sd) { return 0xf; }
static bool card_cmd_line(SDState *sd) { return true; }
static bool card_inserted(SDState *sd) { return true; }
static bool card_readonly(SDState *sd) { return false; }
static void card_set_voltage(SDState *sd, uint16_t mv) { }

static void card_reset(DeviceState *dev)
{
    Rtl8189fs *w = the_chip;
    /*
     * The maker and the card, which the driver is bound by: Realtek, 0xf179.  The rest of the
     * card registers is what Linux wants to see of any SDIO card; a real chip's bytes are
     * not known.  The function says "wireless network" (7), which the driver's older source
     * asks for and this build does not look at.
     */
    static const uint8_t manfid[] = { 0x20, 4, 0x4c, 0x02, 0x79, 0xf1 };
    static const uint8_t cis0[] = { 0x22, 4, 0x00, 0x00, 0x02, 0x32, 0xff };
    /*
     * The efuse: what the chip is told at the factory, as "section, which words, the words".
     * Made up (the study's B.2.8, checked there by a decoder written after the driver's):
     * the mark 0x8129, eleven transmit power values, channel plan 0x20, crystal 0x20,
     * thermal 0x18, board option 0, version 1 - and the network address, set below.
     */
    static const uint8_t efuse[] = {
        0x0e, 0x29, 0x81, 0x20, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d, 0x3c, 0x2d, 0x2d, 0x2d,
        0x24, 0xef, 0x2c, 0x20, 0x20, 0x18, 0xff, 0x0f, 0x3a, 0xff, 0x00, 0x01, 0x00, 0x2f, 0x3e, 0x00,
        0xff, 0x6f, 0x41,
    };
    uint8_t *c = w->f0 + 0x2000;

    memset(w->f0, 0, sizeof(w->f0));
    memset(w->local, 0, sizeof(w->local));
    memset(w->mac, 0, sizeof(w->mac));
    memset(w->cam, 0, sizeof(w->cam));
    memset(&w->xfer, 0, offsetof(typeof(w->xfer), buf));
    mac_off(w);
    memset(w->efuse, 0xff, sizeof(w->efuse));
    memcpy(w->efuse, efuse, sizeof(efuse));
    memcpy(w->efuse + sizeof(efuse), w->conf.macaddr.a, 6);
    /*
     * The driver takes no "locally administered" address from an efuse (it makes up a random
     * one instead, a new one at each start), and the emulator's own addresses are such
     * (52:54:00...): the chip has the adapter's address without that bit.
     */
    w->efuse[sizeof(efuse)] &= ~0x02;
    w->f0[0x00] = 0x32;                         /* card register layout 2, SDIO 2.0 */
    w->f0[0x08] = 0x02;                         /* can do multi-block transfers */
    w->f0[0x0a] = 0x10;                         /* card information at 0x1000 */
    w->f0[0x13] = 0x01;                         /* high speed possible */
    memcpy(w->f0 + 0x1000, manfid, sizeof(manfid));
    memcpy(w->f0 + 0x1000 + sizeof(manfid), cis0, sizeof(cis0));
    w->f0[0x100] = 0x07;                        /* a wireless network function */
    w->f0[0x10a] = 0x20;                        /* its information at 0x2000 */
    memcpy(c, manfid, sizeof(manfid));
    c += sizeof(manfid);
    c[0] = 0x22; c[1] = 0x2a; c[2] = 1;         /* function description, 42 bytes */
    stw_le_p(c + 2 + 12, 512);                  /* largest block */
    c[2 + 0x2a] = 0xff;
    qemu_set_irq(w->irq, 0);
}

static void card_realize(DeviceState *dev, Error **errp)
{
}

static void card_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SDCardClass *sc = (SDCardClass *)klass;

    dc->desc = "RTL8189FS Wi-Fi (SDIO), and the air around it: scribbler with a password, and scribbler-open";
    dc->realize = card_realize;
    dc->vmsd = NULL;
    device_class_set_legacy_reset(dc, card_reset);
    sc->do_command = card_do_command;
    sc->write_data = card_write_data;
    sc->read_data = card_read_data;
    sc->receive_ready = card_receive_ready;
    sc->data_ready = card_data_ready;
    sc->get_dat_lines = card_dat_lines;
    sc->get_cmd_line = card_cmd_line;
    sc->get_inserted = card_inserted;
    sc->get_readonly = card_readonly;
    sc->set_voltage = card_set_voltage;
}

static const TypeInfo rtl8189fs_types[] = {
    {
        .name = TYPE_RTL8189FS,
        .parent = TYPE_SDMMC_COMMON,
        .class_init = card_class_init,
    },
};

DEFINE_TYPES(rtl8189fs_types)

void rtl8189fs_init(BusState *sdbus, qemu_irq sdio_irq, const char *nic_alias);

/*
 * The chip as a card on SDBUS, its interrupt line to SDIO_IRQ.  Its network adapter is the
 * -nic with this model's name, or with NIC_ALIAS (a board's name for "the Wi-Fi chip",
 * whichever it has).
 */
void rtl8189fs_init(BusState *sdbus, qemu_irq sdio_irq, const char *nic_alias)
{
    Rtl8189fs *w = g_new0(Rtl8189fs, 1);
    NICInfo *nd = qemu_find_nic_info(TYPE_RTL8189FS, true, nic_alias);
    const char *debug = scribbler_getenv("WIFI_DEBUG");
    DeviceState *card;

    the_chip = w;
    w->irq = sdio_irq;
    w->debug = debug ? MAX(1, atoi(debug)) : 0;
    g_queue_init(&w->rxq);
    w->beacon_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, air_beacons, w);
    w->eapol_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, air_eapol_start, w);
    if (nd) {
        w->conf.macaddr = nd->macaddr;
        w->conf.peers.ncs[0] = nd->netdev;
        nd->instantiated = 1;
    }
    qemu_macaddr_default_if_unset(&w->conf.macaddr);
    card = qdev_new(TYPE_RTL8189FS);
    /* the device's guard: QEMU's network code looks at it for every packet it delivers */
    w->nic = qemu_new_nic(&nic_info, &w->conf, TYPE_RTL8189FS, "wifi", &card->mem_reentrancy_guard, w);
    qemu_format_nic_info_str(qemu_get_queue(w->nic), w->conf.macaddr.a);
    qdev_realize_and_unref(card, sdbus, &error_fatal);
}
