/*
 * A Wi-Fi chip several of the boards have: a Broadcom BCM43430 / BCM43438 (the modules AP6212
 * and AP6212A), as an SDIO card.  On the Ingenic X2000 boards it is on MSC1's bus
 * (../mips/x2000.c), on the Snapmaker U1's RK3562 on the DesignWare host's (../arm/rk3562.c).
 *
 * Not a radio.  The chip is modelled at the level its drivers talk to it (Broadcom's "dhd" in
 * Creality's firmware, brcmfmac in mainline kernels):
 *
 *   SDIO card      CMD5/3/7/52/53, the card registers (CCCR, FBR, CIS)
 *   function 1     the window onto the chip's internal bus: core table, chip id, clock and power
 *                  answers, core reset, and 512 KiB of RAM the driver loads the chip's firmware into
 *   function 2     once the "firmware runs": frames with a small header (SDPCM), carrying
 *                  commands and their answers, events, and network packets
 *
 * The firmware the driver downloads is stored and never run; this file plays its part.  A scan
 * finds the networks of scribbler_wifi_ap.c: "scribbler-open", open, and "scribbler" with the
 * password "scribbler" (WPA2, AES).  The key agreement for that one is between the system's
 * wpa_supplicant and that file's access point, in packets through here (the driver is told
 * that the chip does not do it by itself: "sup_wpa" reads 0); a wrong password ends as on a
 * real network, with the access point letting the client go.  After joining, network packets
 * go to and from the emulator's network backend ("-nic user" by default), so the board is on
 * a network without any other network hardware.
 *
 * Layouts and numbers: the kernel's brcmfmac driver (chip.c, sdio.c, bcdc.c, fweh.h, fwil_types.h).
 * Three drivers talk to it: the K1 family's 1.3.x line (Linux 4.4, Broadcom's dhd 1.363), its
 * CFS-C line (Linux 5.10, Cypress's dhd 101.10, the module cywdhd.ko), which wants more of a chip:
 * the extended event mask, events of exactly their stated length, and station records; and the
 * Snapmaker U1's (Linux 6.1, Rockchip's build of dhd 101.10.591, bcmdhd.ko).
 *
 * Two lines beside the bus, each the board's to connect: the chip's interrupt to the host
 * ("host wake", level, high while the chip has something to say) and, where the board
 * switches the chip, its enable line WL_REG_ON: low holds the chip in reset, and it then
 * answers nothing on the bus (scribbler_bcm43430_reg_on).
 * SCRIBBLER_WIFI_DEBUG=1 prints every command and the status of its answer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "net/net.h"
#include "hw/sd/sd.h"
#include "hw/sd/sdmmc-internal.h"
#include "hw/core/irq.h"
#include "hw/core/qdev.h"
#include "qemu/timer.h"
#include "scribbler_wifi_ap.h"
#include "scribbler_bcm43430.h"

#define WIFI_RAM_SIZE   0x80000
#define CORE_CC         0x18000000      /* chip common, with the power management registers */
#define CORE_D11        0x18001000
#define CORE_SDIO       0x18002000
#define CORE_ARM        0x18003000
#define CORE_RAM        0x18004000
#define WRAP_OFF        0x00100000      /* each core's "wrapper" (reset, clock gate) */
#define EROM_BASE       0x18109000      /* the core table */

#define I_HMB_FRAME_IND 0x40            /* a frame waits for the host */
#define I_HMB_HOST_INT  0x80            /* the mailbox has news */

#define CH_CONTROL      0
#define CH_EVENT        1
#define CH_DATA         2

#define BCME_NOTASSOCIATED  (-38)
#define BCME_UNSUPPORTED    (-23)

typedef struct Bcm43430 {
    qemu_irq *wake;                 /* the chip's interrupt line to the SoC: a GPIO input of the board's */
    bool has_reg_on, powered;       /* the board switches the chip (WL_REG_ON); the line's level */
    const char *nic_model;
    NICState *nic;
    NICConf conf;
    uint8_t mac[6];

    /* SDIO */
    uint16_t rca;
    uint8_t f0[0x3000];             /* card registers and CIS */
    uint8_t f1misc[0x20];
    struct {
        bool active, write, inc;
        unsigned func, addr, len, pos;
        uint8_t buf[512 * 512];
    } xfer;

    /* the chip behind function 1 */
    uint8_t ram[WIFI_RAM_SIZE];
    GHashTable *regs;
    uint32_t erom[64];
    bool running;                   /* the driver has loaded and started the firmware */
    const ScribblerAP *ap;              /* the network joined; before any, the open one */
    const ScribblerAP *want;            /* the network the driver asked for last, NULL: none of ours */
    ScribblerAPLink link;               /* the key agreement with it */
    QEMUTimer *eapol_timer;
    QEMUTimer *scan_timer;          /* a scan's results come when this runs out (wifi_scan_done) */
    uint16_t scan_sync;             /* the scan's number, for its results */
    bool on_air;                    /* the board has a network: without one a scan finds nothing */
    uint32_t reason;                /* of the next event */
    uint32_t intstatus, hostintmask;

    /* function 2 */
    GQueue rxq;                     /* GByteArray frames for the host */
    unsigned rd_off;
    uint8_t rx_seq, tx_seq;
    uint8_t event_mask[64];
    bool joined;
    int64_t join_ms;                /* when (virtual clock) */
    int debug;                      /* SCRIBBLER_WIFI_DEBUG: every command and its answer's status on stderr */
} Bcm43430;

static Bcm43430 *the_wifi;         /* one chip per board; the card object carries no state of its own */

/* Joined to a network and past its key agreement: the frames go through (the machine's "net-links") */
bool scribbler_bcm43430_up(void)
{
    return the_wifi && the_wifi->on_air && the_wifi->joined && the_wifi->link.state == 3;
}
#define ap_mac          (w->ap->bssid)
#define WIFI_SSID       (w->ap->ssid)
#define WIFI_CHANNEL    (w->ap->channel)

/* ---- frames to the host ---- */

static void wifi_irq(Bcm43430 *w)
{
    if (!g_queue_is_empty(&w->rxq)) {
        w->intstatus |= I_HMB_FRAME_IND;
    }
    qemu_set_irq(*w->wake, !!(w->intstatus & w->hostintmask));
}

static void wifi_queue(Bcm43430 *w, int channel, const void *data, size_t len)
{
    GByteArray *f = g_byte_array_sized_new(12 + len);
    uint8_t h[12] = { 0 };

    stw_le_p(h, 12 + len);
    stw_le_p(h + 2, ~(12 + len));
    h[4] = w->rx_seq++;
    h[5] = channel;
    h[7] = 12;                      /* where the payload starts */
    h[9] = w->tx_seq + 32;          /* the host may send up to this sequence number */
    g_byte_array_append(f, h, 12);
    g_byte_array_append(f, data, len);
    g_queue_push_tail(&w->rxq, f);
    wifi_irq(w);
}

static void wifi_event(Bcm43430 *w, uint32_t type, uint32_t status, uint16_t flags,
                       const void *data, size_t len)
{
    /*
     * (+ 2: the two bytes of padding a chip sends behind an event's data, which the length in
     * its header counts; the CFS-C line's driver drops an event whose packet is not exactly
     * that long: "Invalid event frame, err = -24")
     */
    g_autofree uint8_t *p = g_malloc0(4 + 14 + 10 + 48 + len + 2);
    uint8_t *e = p + 4;

    if (type < 512 && !(w->event_mask[type / 8] & (1 << (type % 8)))) {
        return;                     /* the driver did not ask for this one */
    }
    p[0] = 0x20;                    /* packet header: version 2, interface 0 */
    memcpy(e, w->mac, 6);
    memcpy(e + 6, ap_mac, 6);
    stw_be_p(e + 12, 0x886c);       /* Broadcom's own packet type */
    stw_be_p(e + 14, 0x8001);
    stw_be_p(e + 16, 48 + len + 8);
    e[18] = 0;
    e[19] = 0x00; e[20] = 0x10; e[21] = 0x18;
    stw_be_p(e + 22, 1);            /* "event" */
    e += 24;
    stw_be_p(e, 2);
    stw_be_p(e + 2, flags);
    stl_be_p(e + 4, type);
    stl_be_p(e + 8, status);
    stl_be_p(e + 12, w->reason);
    w->reason = 0;
    stl_be_p(e + 20, len);
    memcpy(e + 24, ap_mac, 6);
    strcpy((char *)e + 30, "wl0");
    memcpy(e + 48, data, len);
    wifi_queue(w, CH_EVENT, p, 4 + 14 + 10 + 48 + len + 2);
}

/* ---- the one network a scan finds ---- */

struct bss_info {                   /* struct brcmf_bss_info_le, version 109 */
    uint32_t version, length;
    uint8_t bssid[6];
    uint16_t beacon_period, capability;
    uint8_t ssid_len, ssid[32];
    struct { uint32_t count; uint8_t rates[16]; } rateset;
    uint16_t chanspec, atim_window;
    uint8_t dtim_period;
    int16_t rssi;
    int8_t phy_noise;
    uint8_t n_cap;
    uint32_t nbss_cap;
    uint8_t ctl_ch;
    uint32_t reserved32;
    uint8_t flags, reserved[3], basic_mcs[16];
    uint16_t ie_offset;
    uint32_t ie_length;
    int16_t snr;
};

static size_t wifi_bss_info(const ScribblerAP *ap, uint8_t *out)
{
    static const uint8_t rates[8] = { 0x82, 0x84, 0x8b, 0x96, 0x24, 0x30, 0x48, 0x6c };
    struct bss_info b = {
        .version = cpu_to_le32(109),
        .beacon_period = cpu_to_le16(100), .capability = cpu_to_le16(scribbler_ap_capability(ap)),
        .ssid_len = strlen(ap->ssid),
        .rateset.count = cpu_to_le32(8),
        .chanspec = cpu_to_le16(0x1000 | ap->channel), .dtim_period = 1,
        .rssi = cpu_to_le16(ap->rssi), .phy_noise = -95, .ctl_ch = ap->channel,
        .ie_offset = cpu_to_le16(sizeof(b)), .snr = cpu_to_le16(95 + ap->rssi),
    };
    uint8_t ie[96];
    size_t n = scribbler_ap_ies(ap, ie);

    memcpy(b.bssid, ap->bssid, 6);
    memcpy(b.ssid, ap->ssid, b.ssid_len);
    memcpy(b.rateset.rates, rates, 8);
    b.ie_length = cpu_to_le32(n);
    b.length = cpu_to_le32(sizeof(b) + n);
    memcpy(out, &b, sizeof(b));
    memcpy(out + sizeof(b), ie, n);
    return sizeof(b) + n;
}

/*
 * A scan's results and its end ("escan" events), some time after it was asked for, as a real
 * chip's come after it has listened on each channel.  Sent at once - right behind the answer
 * to the request - they reached Broadcom's driver before it had marked its scan as running
 * ("wl_escan_handler : escan is not ready"), were dropped, and the scan ended in its own
 * time-out ten seconds later with nothing found ("wl_scan_timeout : scanned AP count (0)"):
 * now and then with networks, every time without (a printer with network "none").
 */
static void wifi_scan(Bcm43430 *w, uint16_t sync_id)
{
    w->scan_sync = sync_id;
    timer_mod(w->scan_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 300);
}

static void wifi_scan_done(void *opaque)
{
    Bcm43430 *w = opaque;
    uint16_t sync_id = w->scan_sync;
    uint8_t r[12 + 256];
    int i;

    if (!w->running) {
        return;                             /* the chip was reset meanwhile */
    }
    for (i = 0; w->on_air && i < SCRIBBLER_AP_COUNT; i++) {
        size_t n = wifi_bss_info(scribbler_ap(i), r + 12);

        stl_le_p(r, 12 + n);
        stl_le_p(r + 4, 109);
        stw_le_p(r + 8, sync_id);
        stw_le_p(r + 10, 1);
        wifi_event(w, 69, 8, 0, r, 12 + n); /* scan result, more to come */
    }
    stl_le_p(r, 12);
    stl_le_p(r + 4, 109);
    stw_le_p(r + 8, sync_id);
    stw_le_p(r + 10, 0);
    wifi_event(w, 69, 0, 0, r, 12);         /* scan finished */
}

/* ---- the access point's side of joining ---- */

static void wifi_eapol_out(void *opaque, const uint8_t *eapol, size_t len)
{
    Bcm43430 *w = opaque;
    g_autofree uint8_t *p = g_malloc0(4 + 14 + len);

    p[0] = 0x20;
    memcpy(p + 4, w->mac, 6);
    memcpy(p + 10, w->ap->bssid, 6);
    p[16] = 0x88; p[17] = 0x8e;
    memcpy(p + 18, eapol, len);
    wifi_queue(w, CH_DATA, p, 4 + 14 + len);
}

static void wifi_eapol_start(void *opaque)
{
    Bcm43430 *w = opaque;

    if (w->joined) {
        scribbler_ap_link_start(&w->link, w->ap, w->mac, wifi_eapol_out, w);
    }
}

static void wifi_join(Bcm43430 *w, bool up)
{
    if (up && !w->want) {
        /* no network of that name here */
        w->joined = false;
        wifi_event(w, 0, 3, 0, NULL, 0);    /* "set SSID": no networks */
        return;
    }
    if (up) {
        /* a scan still under way is given up for the join, as the driver has given it up by now */
        timer_del(w->scan_timer);
        w->ap = w->want;
        w->joined = true;
        w->join_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        w->link.state = 0;
        if (w->ap->password) {
            /* the access point opens the key agreement, a moment after it has said yes */
            timer_mod(w->eapol_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
        } else {
            scribbler_ap_link_start(&w->link, w->ap, w->mac, wifi_eapol_out, w);
        }
        wifi_event(w, 3, 0, 0, NULL, 0);    /* authenticated */
        wifi_event(w, 7, 0, 0, NULL, 0);    /* associated */
        wifi_event(w, 16, 0, 1, NULL, 0);   /* link up */
        wifi_event(w, 0, 0, 0, NULL, 0);    /* "set SSID" done */
        qemu_flush_queued_packets(qemu_get_queue(w->nic));
    } else if (w->joined) {
        w->joined = false;
        w->link.state = 0;
        timer_del(w->eapol_timer);
        wifi_event(w, 16, 0, 0, NULL, 0);   /* link down */
    }
}

/* ---- commands ---- */

/* Answers to "get variable NAME".  -1: no such variable; other negative values: that error. */
static int wifi_getvar(Bcm43430 *w, const char *name, uint8_t *out, size_t max)
{
    static const char *const ones[] = { "mpc", "nmode", "rxchain", "txchain", "ampdu_ba_wsize" };
    static const char *const zeros[] = {
        "roam_off", "arp_ol", "arpoe", "bcn_timeout", "vhtmode", "txbf", "clmload_status", "wsec",
        "wpa_auth", "auth", "mfp", "tdls_enable", "apsta", "ndoe", "toe_ol", "obss_coex", "sup_wpa",
        "ampdu_mpdu", "dtim_assoc", "mimo_bw_cap", "arp_version", "p2p_disc", "pfn", "lpc", "bw_cap", "join_pref", "qtxpower", "scb_probe",
    };
    int i;

    if (!strcmp(name, "cur_etheraddr") || !strcmp(name, "perm_etheraddr")) {
        memcpy(out, w->mac, 6);
    } else if (!strcmp(name, "ver")) {
        snprintf((char *)out, max, "wl0: Nov 28 2026 12:00:00 version 7.45.98.118 (scribbler) FWID 01-0\n");
    } else if (!strcmp(name, "clmver")) {
        snprintf((char *)out, max, "API: 12.2 Data: scribbler\n");
    } else if (!strcmp(name, "cap")) {
        snprintf((char *)out, max, "sta wme 802.11d 802.11h rm ampdu ampdu_tx ampdu_rx amsdurx");
    } else if (!strcmp(name, "event_msgs")) {
        memcpy(out, w->event_mask, MIN(max, sizeof(w->event_mask)));
    } else if (!strcmp(name, "country")) {
        memcpy(out, "US\0\0", 4);
        stl_le_p(out + 4, 0);
        memcpy(out + 8, "US\0\0", 4);
    } else if (!strcmp(name, "chanspec")) {
        stl_le_p(out, 0x1000 | WIFI_CHANNEL);
    } else if (!strcmp(name, "chanspecs")) {
        stl_le_p(out, 11);
        for (i = 0; i < 11 && 8 + 4 * i <= max; i++) {
            stl_le_p(out + 4 + 4 * i, 0x1000 | (i + 1));
        }
    } else if (!strcmp(name, "per_chan_info")) {
        stl_le_p(out, 3);                       /* a channel the chip and the country allow */
    } else if (!strcmp(name, "assoc_info")) {
        memset(out, 0, MIN(max, 16));
    } else if (!strcmp(name, "phy_rssi_ant")) {
        /* struct wl_rssi_ant: version 0, one antenna, its signal, their sum (the CFS-C line's driver asks) */
        if (max < 16) {
            return -14;
        }
        memset(out, 0, 16);
        stl_le_p(out + 4, 1);
        out[8] = out[12] = (int8_t)w->ap->rssi;
    } else if (!strcmp(name, "sta_info")) {
        /*
         * The access point as a station record (struct sta_info version 4): asked for by the
         * CFS-C line's driver before it reports the signal and rate of the link, every second
         * while joined ("GET STA INFO failed, -23" and no signal without it).
         */
        if (!w->joined) {
            return BCME_NOTASSOCIATED;
        }
        if (max < 176) {
            return -14;                             /* BCME_BUFTOOSHORT */
        }
        memset(out, 0, 176);
        stw_le_p(out, 4);
        stw_le_p(out + 2, 176);
        stw_le_p(out + 4, scribbler_ap_capability(w->ap));
        stl_le_p(out + 8, 0x08 | 0x10 | 0x20 | 0x02);  /* authenticated, associated, authorized, WME */
        memcpy(out + 16, ap_mac, 6);
        stl_le_p(out + 44, (qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) - w->join_ms) / 1000);
        stl_le_p(out + 68, 72000);                  /* last rates, kbit/s (WLC_GET_RATE says 72 Mbit/s) */
        stl_le_p(out + 72, 72000);
        out[144] = (int8_t)w->ap->rssi;             /* average signal, first antenna */
        out[148] = (uint8_t)-95;                    /* noise */
        stw_le_p(out + 152, 1);                     /* association id */
    } else {
        for (i = 0; i < ARRAY_SIZE(ones); i++) {
            if (!strcmp(name, ones[i])) {
                stl_le_p(out, 1);
                return 0;
            }
        }
        for (i = 0; i < ARRAY_SIZE(zeros); i++) {
            if (!strcmp(name, zeros[i])) {
                return 0;
            }
        }
        return -1;
    }
    return 0;
}

static void wifi_command(Bcm43430 *w, const uint8_t *req, size_t reqlen)
{
    uint32_t cmd = ldl_le_p(req), len = MIN(ldl_le_p(req + 4), 8192u), flags = ldl_le_p(req + 8);
    bool set = flags & 2;
    size_t inlen = reqlen - 16;
    g_autofree uint8_t *rsp = g_malloc0(16 + len + 4);
    g_autofree char *in = g_malloc0(inlen + 64);
    uint8_t *out = rsp + 16;
    int32_t status = 0;
    const char *name = in, *val;
    bool do_scan = false, do_join = false, do_leave = false;
    uint16_t sync_id = 0;

    memcpy(in, req + 16, inlen);
    switch (cmd) {
    case 0: stl_le_p(out, 0x14e46c77); break;                   /* magic */
    case 1: stl_le_p(out, 2); break;                            /* interface version: current channel format */
    case 12: stl_le_p(out, 144); break;                         /* rate, in 500 kbit/s */
    case 23:                                                    /* which access point */
        if (w->joined) {
            memcpy(out, ap_mac, 6);
        } else {
            status = BCME_NOTASSOCIATED;
        }
        break;
    case 25:                                                    /* which network name */
        if (w->joined) {
            stl_le_p(out, strlen(WIFI_SSID));
            memcpy(out + 4, WIFI_SSID, strlen(WIFI_SSID));
        }
        break;
    case 26:                                                    /* join a network: length, name */
        w->want = inlen >= 4 && w->on_air ? scribbler_ap_by_ssid((const uint8_t *)in + 4, MIN(ldl_le_p(in), 32)) : NULL;
        do_join = true;
        break;
    case 29: stl_le_p(out, WIFI_CHANNEL); stl_le_p(out + 4, WIFI_CHANNEL); break;
    case 50:
        /*
         * WLC_SCAN: Broadcom's driver here scans with "escan" and sends this only to give a
         * scan up (wl_cfg80211_scan_abort: one channel, number -1) - after joining, say.  So
         * nothing answers it; results for it found no scan running ("escan is not ready").
         */
        timer_del(w->scan_timer);
        break;
    case 52: do_leave = true; break;
    case 98:                                                    /* chip and board revisions */
        stl_le_p(out, 0x14e4); stl_le_p(out + 4, 0x43e2); stl_le_p(out + 12, 1); stl_le_p(out + 16, 39);
        stl_le_p(out + 20, 0x0726); stl_le_p(out + 24, 0x14e4); stl_le_p(out + 28, 0x1101);
        stl_le_p(out + 44, 43430);
        break;
    case 127: stl_le_p(out, w->ap->rssi); break;                 /* signal strength */
    case 136:                                                   /* the joined network's record */
        if (w->joined && len >= 260) {
            stl_le_p(out, 4 + wifi_bss_info(w->ap, out + 4));
        } else {
            status = BCME_NOTASSOCIATED;
        }
        break;
    case 140: stl_le_p(out, 1); stl_le_p(out + 4, 2); break;    /* bands: 2.4 GHz only */
    case 262: case 263:                                         /* get / set a named variable */
        if (!strncmp(name, "bsscfg:", 7)) {                     /* "bsscfg:NAME\0" + interface index */
            name += 7;
            val = name + strlen(name) + 1 + 4;
        } else {
            val = name + strlen(name) + 1;
        }
        if (cmd == 262 && !set && !strcmp(name, "event_msgs_ext")) {
            /*
             * The event mask as struct eventmsgs_ext: version, command, length, largest length
             * to get, the mask.  The CFS-C line's driver (Cypress dhd 101.10) sets its events
             * through this one only, and gives up bringing the chip up when it cannot read it
             * ("read event mask ext failed -23").
             */
            unsigned n = MIN(MIN((unsigned)(uint8_t)val[2], sizeof(w->event_mask)), len >= 4 ? len - 4 : 0);

            out[0] = 1;
            out[2] = n;
            out[3] = sizeof(w->event_mask);
            memcpy(out + 4, w->event_mask, n);
        } else if (cmd == 262 && !set) {
            int r = wifi_getvar(w, name, out, len);

            if (r == -1) {
                qemu_log_mask(LOG_UNIMP, "bcm43430: get of unknown variable '%s'\n", name);
                status = BCME_UNSUPPORTED;
            } else if (r < 0) {
                status = r;
            }
        } else if (!strcmp(name, "event_msgs")) {
            memcpy(w->event_mask, val, MIN(sizeof(w->event_mask), (size_t)(in + inlen - val)));
        } else if (!strcmp(name, "event_msgs_ext") && in + inlen - val >= 4) {
            /* command 1: set the bits given, 2: clear them, 3: the mask as given */
            const uint8_t *m = (const uint8_t *)val + 4;
            unsigned i, n = MIN(MIN((unsigned)(uint8_t)val[2], sizeof(w->event_mask)), (unsigned)(in + inlen - val - 4));

            for (i = 0; i < n; i++) {
                switch (val[1]) {
                case 1: w->event_mask[i] |= m[i]; break;
                case 2: w->event_mask[i] &= ~m[i]; break;
                case 3: w->event_mask[i] = m[i]; break;
                }
            }
        } else if (!strcmp(name, "cur_etheraddr")) {
            memcpy(w->mac, val, 6);
        } else if (!strcmp(name, "escan")) {
            /* struct wl_escan_params: version, action (1 start, 3 abort), sync id, ... */
            sync_id = lduw_le_p(val + 6);
            if (lduw_le_p(val + 4) == 3) {
                timer_del(w->scan_timer);           /* given up by the driver: no results come */
            } else {
                do_scan = true;
            }
        } else if (!strcmp(name, "join")) {
            w->want = w->on_air ? scribbler_ap_by_ssid((const uint8_t *)val + 4, MIN(ldl_le_p(val), 32)) : NULL;
            do_join = true;
        } else if (!strcmp(name, "bus:txglom") || !strcmp(name, "bus:rxglom")) {
            status = BCME_UNSUPPORTED;                          /* frames are sent one by one */
        } else {
            qemu_log_mask(LOG_UNIMP, "bcm43430: set of variable '%s' ignored\n", name);
        }
        break;
    default:
        if (!set) {
            qemu_log_mask(LOG_UNIMP, "bcm43430: command %u answered with zeros\n", cmd);
        }
    }
    if (w->debug) {
        fprintf(stderr, "bcm43430: %s %u%s%s -> %d\n", set ? "set" : "get", cmd,
                cmd == 262 || cmd == 263 ? " " : "", cmd == 262 || cmd == 263 ? name : "", status);
    }
    stl_le_p(rsp, cmd);
    stl_le_p(rsp + 4, len);
    stl_le_p(rsp + 8, (flags & 0xfffff002) | (status ? 1 : 0));
    stl_le_p(rsp + 12, status);
    wifi_queue(w, CH_CONTROL, rsp, 16 + len);
    if (do_scan) {
        wifi_scan(w, sync_id);
    }
    if (do_join || do_leave) {
        wifi_join(w, do_join);
    }
}

/* A frame from the host on function 2. */
static void wifi_frame(Bcm43430 *w, const uint8_t *f, size_t len)
{
    unsigned flen = lduw_le_p(f), doff;

    if (len < 12 || flen < 12 || flen > len || (flen ^ lduw_le_p(f + 2)) != 0xffff) {
        return;
    }
    w->tx_seq = f[4];
    doff = f[7];
    if (doff < 12 || doff > flen) {
        return;
    }
    switch (f[5] & 0xf) {
    case CH_CONTROL:
        if (flen - doff >= 16) {
            wifi_command(w, f + doff, flen - doff);
        }
        break;
    case CH_DATA:
        doff += 4 + f[doff + 3] * 4;        /* packet header, and what it says follows it */
        if (w->joined && doff + 14 <= flen) {
            if (f[doff + 12] == 0x88 && f[doff + 13] == 0x8e) {
                int r = scribbler_ap_eapol(&w->link, f + doff + 14, flen - doff - 14);

                if (r < 0) {
                    /* a wrong password: the access point lets the client go ("4-way handshake timeout") */
                    w->reason = 15;
                    wifi_event(w, 6, 0, 0, NULL, 0);
                    wifi_join(w, false);
                } else if (r > 0) {
                    qemu_flush_queued_packets(qemu_get_queue(w->nic));
                }
            } else if (w->link.state == 3) {
                qemu_send_packet(qemu_get_queue(w->nic), f + doff, flen - doff);
            }
        }
        break;
    }
}

/* ---- network backend ---- */

static bool wifi_can_receive(NetClientState *nc)
{
    Bcm43430 *w = qemu_get_nic_opaque(nc);

    return w->joined && w->link.state == 3 && g_queue_get_length(&w->rxq) < 64;
}

static ssize_t wifi_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Bcm43430 *w = qemu_get_nic_opaque(nc);
    g_autofree uint8_t *p = g_malloc0(4 + size);

    if (!w->joined || w->link.state != 3 || size > 2000) {
        return size;
    }
    p[0] = 0x20;
    memcpy(p + 4, buf, size);
    wifi_queue(w, CH_DATA, p, 4 + size);
    return size;
}

static NetClientInfo wifi_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = wifi_can_receive,
    .receive = wifi_receive,
};

/* ---- the chip's internal bus ---- */

static void wifi_boot(Bcm43430 *w)
{
    w->running = true;
    w->rx_seq = w->tx_seq = 0;
    w->joined = false;
    memset(w->event_mask, 0, sizeof(w->event_mask));
    w->intstatus |= I_HMB_HOST_INT;         /* mailbox: "firmware ready", protocol version 4 */
    wifi_irq(w);
}

static uint32_t reg_read(Bcm43430 *w, uint32_t a)
{
    uint32_t v = GPOINTER_TO_UINT(g_hash_table_lookup(w->regs, GUINT_TO_POINTER(a)));

    if (a >= EROM_BASE && a < EROM_BASE + sizeof(w->erom)) {
        return w->erom[(a - EROM_BASE) / 4];
    }
    if ((a & 0xfff) == 0x1e0 && a < CORE_CC + WRAP_OFF) {
        return v | 0x00030000;              /* every core: the clocks asked for are there */
    }
    switch (a) {
    case CORE_CC + 0x000: return 0x1541a9a6;    /* BCM43430, revision 1 */
    case CORE_CC + 0x004: return 0x10480000;    /* capabilities: has power management */
    case CORE_CC + 0x0fc: return EROM_BASE;
    case CORE_CC + 0x604: return 0x18;          /* power management revision */
    case CORE_CC + 0x608: return v | 0x0c;      /* its status: clocks available */
    case CORE_SDIO + 0x20: return w->intstatus;
    case CORE_SDIO + 0x24: return w->hostintmask;
    case CORE_SDIO + 0x4c: return w->running ? 0x0004000a : 0;
    case CORE_RAM + 0x00: return 0x10;          /* one bank ... */
    case CORE_RAM + 0x40: return 0x3f;          /* ... of 64 * 8 KiB */
    }
    return v;
}

static void reg_write(Bcm43430 *w, uint32_t a, uint32_t v)
{
    uint32_t old = GPOINTER_TO_UINT(g_hash_table_lookup(w->regs, GUINT_TO_POINTER(a)));

    g_hash_table_insert(w->regs, GUINT_TO_POINTER(a), GUINT_TO_POINTER(v));
    switch (a) {
    case CORE_SDIO + 0x20:
        w->intstatus &= ~v;                     /* written ones clear */
        wifi_irq(w);
        break;
    case CORE_SDIO + 0x24:
        w->hostintmask = v;
        wifi_irq(w);
        break;
    case CORE_ARM + WRAP_OFF + 0x800:           /* the processor's reset released with firmware in RAM */
        if ((old & 1) && !(v & 1) && ldl_le_p(w->ram + 4)) {    /* word 1: the reset vector */
            wifi_boot(w);
        } else if (v & 1) {
            w->running = false;
        }
        break;
    }
}

static void bp_read(Bcm43430 *w, uint32_t a, uint8_t *buf, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++, a++) {
        buf[i] = a < WIFI_RAM_SIZE ? w->ram[a] : reg_read(w, a & ~3) >> ((a & 3) * 8);
    }
}

static void bp_write(Bcm43430 *w, uint32_t a, const uint8_t *buf, size_t len)
{
    size_t i = 0;

    while (i < len) {
        if (a < WIFI_RAM_SIZE) {
            w->ram[a++] = buf[i++];
        } else if (!(a & 3) && len - i >= 4) {
            reg_write(w, a, ldl_le_p(buf + i));
            a += 4;
            i += 4;
        } else {                                /* part of a register: keep its other bytes */
            uint32_t v = GPOINTER_TO_UINT(g_hash_table_lookup(w->regs, GUINT_TO_POINTER(a & ~3)));

            reg_write(w, a & ~3, deposit32(v, (a & 3) * 8, 8, buf[i]));
            a++;
            i++;
        }
    }
}

/* The core table as the drivers' parsers expect it: for each core two words that name it, its
 * master port, the address of its registers and the address of its wrapper. */
static void wifi_build_erom(Bcm43430 *w)
{
    static const struct { uint16_t id; uint8_t rev; uint32_t base; } cores[] = {
        { 0x800, 39, CORE_CC }, { 0x812, 39, CORE_D11 }, { 0x829, 21, CORE_SDIO },
        { 0x82a, 9, CORE_ARM }, { 0x80e, 14, CORE_RAM },
    };
    uint32_t *e = w->erom;
    int i;

    for (i = 0; i < ARRAY_SIZE(cores); i++) {
        *e++ = 0x4bf00001 | cores[i].id << 8;                   /* maker, part number */
        *e++ = cores[i].rev << 24 | 1 << 14 | 1 << 9 | 1 << 4 | 1;  /* 1 master wrapper, 1 slave and 1 master port */
        *e++ = i << 8 | 3;                                      /* master port */
        *e++ = cores[i].base | 0 << 6 | 5;                      /* registers, 4 KiB */
        *e++ = (cores[i].base + WRAP_OFF) | 3 << 6 | 5;         /* master wrapper */
    }
    *e = 0xf;                                                   /* end of table */
}

/* ---- SDIO ---- */

static uint32_t f1_window(Bcm43430 *w)
{
    return (w->f1misc[0xa] & 0x80) << 8 | w->f1misc[0xb] << 16 | (uint32_t)w->f1misc[0xc] << 24;
}

static uint8_t io_read(Bcm43430 *w, unsigned func, unsigned a)
{
    uint8_t v = 0;

    if (func == 0) {
        if (a == 0x03) {                        /* functions ready: 1 always, 2 once the firmware runs */
            return w->f0[0x02] & (w->running ? 0x06 : 0x02);
        }
        return a < sizeof(w->f0) ? w->f0[a] : 0;
    }
    if (func == 1 && a >= 0x10000 && a < 0x10020) {
        v = w->f1misc[a - 0x10000];
        if (a == 0x1000e) {
            v |= 0xc0;                          /* clocks available */
        } else if (a == 0x1001f && (v & 1)) {
            v |= 2;                             /* awake */
        }
        return v;
    }
    if (func == 1 && a >= 0x8000 && a < 0x10000) {
        bp_read(w, f1_window(w) | (a & 0x7fff), &v, 1);
    }
    return v;
}

static void wifi_drop_frame(Bcm43430 *w)
{
    GByteArray *f = g_queue_pop_head(&w->rxq);

    /* room again: the network may send on (it stopped when the queue was full) */
    if (g_queue_get_length(&w->rxq) == 63) {
        qemu_flush_queued_packets(qemu_get_queue(w->nic));
    }

    if (f) {
        g_byte_array_unref(f);
    }
    w->rd_off = 0;
}

static void io_write(Bcm43430 *w, unsigned func, unsigned a, uint8_t v)
{
    if (func == 0) {
        if (a == 0x06) {                        /* abort: the frame being read is given up */
            if ((v & 7) == 2 && w->rd_off) {
                wifi_drop_frame(w);
            }
            w->xfer.active = false;
            if (v & 8) {                        /* card reset */
                w->running = false;
            }
        } else if (a < 0x1000 && a != 0x00 && a != 0x08 && a != 0x09 && a != 0x0a && a != 0x0b) {
            w->f0[a] = v;
        }
        wifi_irq(w);
    } else if (func == 1 && a >= 0x10000 && a < 0x10020) {
        w->f1misc[a - 0x10000] = v;
        if (a == 0x1000d && (v & 1) && w->rd_off) {     /* "read frame terminate" */
            wifi_drop_frame(w);
            wifi_irq(w);
        }
    } else if (func == 1 && a >= 0x8000 && a < 0x10000) {
        bp_write(w, f1_window(w) | (a & 0x7fff), &v, 1);
    }
}

/* Function 2, read: the bytes of the frame at the head of the queue, then zeros. */
static void f2_read(Bcm43430 *w, uint8_t *buf, size_t len)
{
    GByteArray *f = g_queue_peek_head(&w->rxq);
    size_t n;

    memset(buf, 0, len);
    if (!f) {
        return;
    }
    n = MIN(len, f->len - w->rd_off);
    memcpy(buf, f->data + w->rd_off, n);
    w->rd_off += n;
    if (w->rd_off >= f->len) {
        wifi_drop_frame(w);
    }
    wifi_irq(w);
}

static void xfer_start(Bcm43430 *w, uint32_t arg)
{
    unsigned func = (arg >> 28) & 7, count = arg & 0x1ff, a = (arg >> 9) & 0x1ffff, i;
    unsigned blk = func ? lduw_le_p(w->f0 + func * 0x100 + 0x10) : lduw_le_p(w->f0 + 0x10);

    w->xfer.len = arg & (1 << 27) ? count * (blk ? blk : 512) : (count ? count : 512);
    w->xfer.len = MIN(w->xfer.len, sizeof(w->xfer.buf));
    w->xfer.write = arg >> 31;
    w->xfer.inc = arg & (1 << 26);
    w->xfer.func = func;
    w->xfer.addr = a;
    w->xfer.pos = 0;
    w->xfer.active = true;
    if (w->xfer.write) {
        return;
    }
    if (func == 2) {
        f2_read(w, w->xfer.buf, w->xfer.len);
    } else if (func == 1 && a >= 0x8000 && a < 0x10000) {
        bp_read(w, f1_window(w) | (a & 0x7fff), w->xfer.buf, w->xfer.len);
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            w->xfer.buf[i] = io_read(w, func, w->xfer.inc ? a + i : a);
        }
    }
}

static void xfer_written(Bcm43430 *w)
{
    unsigned a = w->xfer.addr, i;

    if (w->xfer.func == 2) {
        if (w->running) {
            wifi_frame(w, w->xfer.buf, w->xfer.len);
        }
    } else if (w->xfer.func == 1 && a >= 0x8000 && a < 0x10000) {
        bp_write(w, f1_window(w) | (a & 0x7fff), w->xfer.buf, w->xfer.len);
    } else {
        for (i = 0; i < w->xfer.len; i++) {
            io_write(w, w->xfer.func, w->xfer.inc ? a + i : a, w->xfer.buf[i]);
        }
    }
}

static size_t wifi_do_command(SDState *sd, SDRequest *req, uint8_t *resp, size_t respsz)
{
    Bcm43430 *w = the_wifi;
    unsigned func = (req->arg >> 28) & 7, a = (req->arg >> 9) & 0x1ffff;
    uint32_t r;

    if (!w->powered) {
        return 0;                               /* held in reset by its enable line */
    }
    switch (req->cmd) {
    case 5:                                     /* SDIO card, two functions, 3.3 V */
        r = 0x80000000 | 2 << 28 | 0x00ff8000;
        break;
    case 3:
        w->rca = 1;
        r = w->rca << 16;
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
    Bcm43430 *w = the_wifi;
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
    Bcm43430 *w = the_wifi;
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

static void wifi_chip_reset(Bcm43430 *w)
{
    static const uint8_t cis0[] = { 0x20, 4, 0xd0, 0x02, 0xa6, 0xa9,       /* maker Broadcom, card 0xa9a6 */
                                    0x22, 4, 0x00, 0x20, 0x00, 0x32, 0xff };
    uint8_t *c;

    while (!g_queue_is_empty(&w->rxq)) {
        wifi_drop_frame(w);
    }
    memset(w->f0, 0, sizeof(w->f0));
    memset(w->f1misc, 0, sizeof(w->f1misc));
    memset(&w->xfer, 0, offsetof(typeof(w->xfer), buf));
    g_hash_table_remove_all(w->regs);
    w->running = w->joined = false;
    timer_del(w->scan_timer);
    w->link.state = 0;
    w->intstatus = w->hostintmask = 0;
    w->f0[0x00] = 0x32;                         /* card register layout 2, SDIO 2.0 */
    w->f0[0x08] = 0x02;                         /* can do multi-block transfers */
    w->f0[0x0a] = 0x10;                         /* card information at 0x1000 */
    w->f0[0x13] = 0x01;                         /* high speed possible */
    memcpy(w->f0 + 0x1000, cis0, sizeof(cis0));
    w->f0[0x10a] = w->f0[0x20a] = 0x20;         /* both functions: information at 0x2000 */
    c = w->f0 + 0x2000;
    c[0] = 0x22; c[1] = 0x2a; c[2] = 1;         /* function description, 42 bytes */
    stw_le_p(c + 2 + 12, 512);                  /* largest block */
    c[2 + 0x2a] = 0xff;
    qemu_set_irq(*w->wake, 0);
}

static void wifi_reset(DeviceState *dev)
{
    Bcm43430 *w = the_wifi;

    w->powered = !w->has_reg_on;                /* (a line the board drives rests low) */
    wifi_chip_reset(w);
}

/* The chip's enable line (WL_REG_ON), for a board that has it on a GPIO: a qemu_irq handler. */
void scribbler_bcm43430_reg_on(void *opaque, int n, int level)
{
    Bcm43430 *w = the_wifi;

    if (!w || !w->has_reg_on || w->powered == (level != 0)) {
        return;
    }
    w->powered = level != 0;
    wifi_chip_reset(w);
}

static void wifi_realize(DeviceState *dev, Error **errp)
{
}

static void wifi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SDCardClass *sc = (SDCardClass *)klass;

    dc->desc = "Broadcom BCM43430 Wi-Fi (SDIO), as one open network";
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
        .name = TYPE_SCRIBBLER_BCM43430,
        .parent = TYPE_SDMMC_COMMON,
        .class_init = wifi_class_init,
    },
};

DEFINE_TYPES(wifi_types)

/*
 * The chip, as a card on SDBUS.  WAKE: where the board keeps the line its interrupt goes to
 * (looked at when it changes).  NIC_MODEL: the name a -nic of the command line gives the chip
 * its network by ("x2000-wifi" on the X2000 boards; a -nic without a model is taken too).
 * HAS_REG_ON: the board drives the chip's enable line (scribbler_bcm43430_reg_on).
 */
void scribbler_bcm43430_init(BusState *sdbus, qemu_irq *wake, const char *nic_model, bool has_reg_on)
{
    Bcm43430 *w = g_new0(Bcm43430, 1);
    NICInfo *nd = qemu_find_nic_info(nic_model, true, NULL);
    const char *debug = scribbler_getenv("WIFI_DEBUG");
    DeviceState *card;

    the_wifi = w;
    w->wake = wake;
    w->nic_model = nic_model;
    w->has_reg_on = has_reg_on;
    w->powered = !has_reg_on;
    w->debug = debug ? MAX(1, atoi(debug)) : 0;
    w->regs = g_hash_table_new(NULL, NULL);
    g_queue_init(&w->rxq);
    wifi_build_erom(w);
    w->ap = scribbler_ap(0);
    w->eapol_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_eapol_start, w);
    w->scan_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, wifi_scan_done, w);
    w->on_air = nd != NULL;     /* (-nic none: no network in range, as for a printer far from any) */
    if (nd) {
        w->conf.macaddr = nd->macaddr;
        w->conf.peers.ncs[0] = nd->netdev;
        nd->instantiated = 1;
    }
    qemu_macaddr_default_if_unset(&w->conf.macaddr);
    memcpy(w->mac, w->conf.macaddr.a, 6);
    card = qdev_new(TYPE_SCRIBBLER_BCM43430);
    /* the device's guard: QEMU's network code looks at it for every packet it delivers */
    w->nic = qemu_new_nic(&wifi_net_info, &w->conf, nic_model, "wifi",
                          &card->mem_reentrancy_guard, w);
    qemu_format_nic_info_str(qemu_get_queue(w->nic), w->conf.macaddr.a);
    qdev_realize_and_unref(card, sdbus, &error_fatal);
}
