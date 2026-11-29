/*
 * The access points the emulated Wi-Fi chips find.
 *
 * Two networks: "nocry-vm", open, and "nocry-vm-pass" with the password "nocry111" (WPA2 with
 * AES: RSN, pairwise and group cipher CCMP, key management PSK).  The chips modelled here do
 * the radio's work themselves and hand the system plain network packets, so nothing is ever
 * encrypted; but the key agreement runs between the printer's wpa_supplicant and the access
 * point, as EAPOL packets, and a program that asks for a Wi-Fi password gets a true answer:
 * the right one joins, a wrong one fails in the second message's check sum and the access
 * point lets the client go, as a real one does.
 *
 * IEEE 802.11-2016, 12.7 (the 4-way handshake, the key hierarchy) and RFC 3394 (the wrapping
 * of the group key).  HMAC-SHA1 from GLib, AES from QEMU's own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/guest-random.h"
#include "qemu/timer.h"
#include "crypto/aes.h"
#include "nocry_wifi_ap.h"

static NocryAP aps[NOCRY_AP_COUNT] = {
    { .ssid = "nocry-vm", .bssid = { 0x02, 0x6e, 0x6f, 0x63, 0x72, 0x79 }, .channel = 6, .rssi = -40 },
    { .ssid = "nocry-vm-pass", .password = "nocry111",
      .bssid = { 0x02, 0x6e, 0x6f, 0x63, 0x72, 0x7a }, .channel = 11, .rssi = -48 },
};
static bool aps_ready;

static const uint8_t rsn_ie[] = { 0x30, 0x14, 0x01, 0x00,
                                  0x00, 0x0f, 0xac, 0x04,               /* group: CCMP */
                                  0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,   /* pairwise: CCMP */
                                  0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,   /* key management: PSK */
                                  0x00, 0x00 };

static void hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *a, size_t alen,
                      const uint8_t *b, size_t blen, uint8_t out[20])
{
    GHmac *h = g_hmac_new(G_CHECKSUM_SHA1, key, klen);
    gsize n = 20;

    g_hmac_update(h, a, alen);
    if (blen) {
        g_hmac_update(h, b, blen);
    }
    g_hmac_get_digest(h, out, &n);
    g_hmac_unref(h);
}

/* PBKDF2 with HMAC-SHA1, 4096 rounds: the password and the network's name make the key */
static void pmk_from_password(const char *password, const char *ssid, uint8_t pmk[32])
{
    uint8_t out[40];
    int block, i, j;

    for (block = 1; block <= 2; block++) {
        uint8_t u[20], t[20], index[4];

        stl_be_p(index, block);
        hmac_sha1((const uint8_t *)password, strlen(password), (const uint8_t *)ssid, strlen(ssid), index, 4, u);
        memcpy(t, u, 20);
        for (i = 1; i < 4096; i++) {
            hmac_sha1((const uint8_t *)password, strlen(password), u, 20, NULL, 0, u);
            for (j = 0; j < 20; j++) {
                t[j] ^= u[j];
            }
        }
        memcpy(out + (block - 1) * 20, t, 20);
    }
    memcpy(pmk, out, 32);
}

static void aps_init(void)
{
    int i;

    if (!aps_ready) {
        for (i = 0; i < NOCRY_AP_COUNT; i++) {
            if (aps[i].password) {
                pmk_from_password(aps[i].password, aps[i].ssid, aps[i].pmk);
            }
        }
        aps_ready = true;
    }
}

const NocryAP *nocry_ap(int n)
{
    aps_init();
    return n >= 0 && n < NOCRY_AP_COUNT ? &aps[n] : NULL;
}

const NocryAP *nocry_ap_by_bssid(const uint8_t *bssid)
{
    int i;

    for (i = 0; i < NOCRY_AP_COUNT; i++) {
        if (!memcmp(aps[i].bssid, bssid, 6)) {
            return nocry_ap(i);
        }
    }
    return NULL;
}

const NocryAP *nocry_ap_by_ssid(const uint8_t *ssid, size_t len)
{
    int i;

    for (i = 0; i < NOCRY_AP_COUNT; i++) {
        if (strlen(aps[i].ssid) == len && !memcmp(aps[i].ssid, ssid, len)) {
            return nocry_ap(i);
        }
    }
    return NULL;
}

uint16_t nocry_ap_capability(const NocryAP *ap)
{
    return 0x0401 | (ap->password ? 0x0010 : 0);        /* an access point, short slots; "privacy" */
}

size_t nocry_ap_ies(const NocryAP *ap, uint8_t *out)
{
    static const uint8_t rates[8] = { 0x82, 0x84, 0x8b, 0x96, 0x24, 0x30, 0x48, 0x6c };
    uint8_t *p = out;
    size_t n = strlen(ap->ssid);

    *p++ = 0; *p++ = n; memcpy(p, ap->ssid, n); p += n;
    *p++ = 1; *p++ = 8; memcpy(p, rates, 8); p += 8;
    *p++ = 3; *p++ = 1; *p++ = ap->channel;
    if (ap->password) {
        memcpy(p, rsn_ie, sizeof(rsn_ie)); p += sizeof(rsn_ie);
    }
    return p - out;
}

size_t nocry_ap_beacon(const NocryAP *ap, uint8_t *out)
{
    uint8_t *p = out;

    stw_le_p(p, 0x0080);                                /* a beacon */
    stw_le_p(p + 2, 0);
    memset(p + 4, 0xff, 6);
    memcpy(p + 10, ap->bssid, 6);
    memcpy(p + 16, ap->bssid, 6);
    stw_le_p(p + 22, 0);
    p += 24;
    stq_le_p(p, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL)); /* the access point's clock */
    stw_le_p(p + 8, 100);                               /* a beacon every 102.4 ms */
    stw_le_p(p + 10, nocry_ap_capability(ap));
    p += 12;
    return p - out + nocry_ap_ies(ap, p);
}

/* ---- the key agreement ---- */

#define KEY_INFO_V2         0x0002      /* HMAC-SHA1 check sum, AES key wrap */
#define KEY_INFO_PAIRWISE   0x0008
#define KEY_INFO_INSTALL    0x0040
#define KEY_INFO_ACK        0x0080
#define KEY_INFO_MIC        0x0100
#define KEY_INFO_SECURE     0x0200
#define KEY_INFO_ENCRYPTED  0x1000

/* the packet: 4 bytes of 802.1X header, then the key descriptor */
enum { E_TYPE = 4, E_INFO = 5, E_KEYLEN = 7, E_REPLAY = 9, E_NONCE = 17, E_MIC = 81, E_DATALEN = 97, E_DATA = 99 };

/* PRF-384: the pairwise keys from the master key, both addresses and both nonces */
static void ptk_derive(NocryAPLink *l, const uint8_t *snonce)
{
    static const char label[] = "Pairwise key expansion";
    uint8_t data[sizeof(label) + 76 + 1], *d = data + sizeof(label), digest[20];
    const uint8_t *aa = l->ap->bssid;
    int i;

    memcpy(data, label, sizeof(label));                 /* with its closing zero */
    if (memcmp(aa, l->sta, 6) < 0) {
        memcpy(d, aa, 6); memcpy(d + 6, l->sta, 6);
    } else {
        memcpy(d, l->sta, 6); memcpy(d + 6, aa, 6);
    }
    if (memcmp(l->anonce, snonce, 32) < 0) {
        memcpy(d + 12, l->anonce, 32); memcpy(d + 44, snonce, 32);
    } else {
        memcpy(d + 12, snonce, 32); memcpy(d + 44, l->anonce, 32);
    }
    for (i = 0; i < 3; i++) {
        d[76] = i;
        hmac_sha1(l->ap->pmk, 32, data, sizeof(data), NULL, 0, digest);
        memcpy(l->ptk + i * 20, digest, MIN(20, 48 - i * 20));
    }
}

static void eapol_mic(const NocryAPLink *l, const uint8_t *eapol, size_t len, uint8_t mic[16])
{
    g_autofree uint8_t *copy = g_memdup2(eapol, len);
    uint8_t digest[20];

    memset(copy + E_MIC, 0, 16);
    hmac_sha1(l->ptk, 16, copy, len, NULL, 0, digest);
    memcpy(mic, digest, 16);
}

/* RFC 3394: LEN bytes (a multiple of 8) wrapped with KEK into LEN + 8 */
static void aes_wrap(const uint8_t *kek, const uint8_t *in, size_t len, uint8_t *out)
{
    AES_KEY key;
    uint8_t a[8], b[16];
    size_t n = len / 8, i, j;

    AES_set_encrypt_key(kek, 128, &key);
    memset(a, 0xa6, 8);
    memcpy(out + 8, in, len);
    for (j = 0; j < 6; j++) {
        for (i = 1; i <= n; i++) {
            memcpy(b, a, 8);
            memcpy(b + 8, out + 8 * i, 8);
            AES_encrypt(b, b, &key);
            memcpy(a, b, 8);
            a[7] ^= n * j + i;
            a[6] ^= (n * j + i) >> 8;
            memcpy(out + 8 * i, b + 8, 8);
        }
    }
    memcpy(out, a, 8);
}

static void eapol_send(NocryAPLink *l, uint16_t info, const uint8_t *keydata, size_t datalen)
{
    uint8_t p[E_DATA + 128] = { 0 };
    size_t len = E_DATA + datalen;

    p[0] = 2;                           /* 802.1X-2004 */
    p[1] = 3;                           /* a key packet */
    stw_be_p(p + 2, len - 4);
    p[E_TYPE] = 2;                      /* RSN */
    stw_be_p(p + E_INFO, info);
    stw_be_p(p + E_KEYLEN, 16);
    stq_be_p(p + E_REPLAY, ++l->replay);
    memcpy(p + E_NONCE, l->anonce, 32);
    stw_be_p(p + E_DATALEN, datalen);
    if (datalen) {
        memcpy(p + E_DATA, keydata, datalen);
    }
    if (info & KEY_INFO_MIC) {
        eapol_mic(l, p, len, p + E_MIC);
    }
    l->send(l->opaque, p, len);
}

void nocry_ap_link_start(NocryAPLink *l, const NocryAP *ap, const uint8_t *sta,
                         void (*send)(void *opaque, const uint8_t *eapol, size_t len), void *opaque)
{
    memset(l, 0, sizeof(*l));
    l->ap = ap;
    l->send = send;
    l->opaque = opaque;
    memcpy(l->sta, sta, 6);
    if (!ap->password) {
        l->state = 3;
        return;
    }
    qemu_guest_getrandom_nofail(l->anonce, 32);
    qemu_guest_getrandom_nofail(l->gtk, 16);
    l->state = 1;
    eapol_send(l, KEY_INFO_V2 | KEY_INFO_PAIRWISE | KEY_INFO_ACK, NULL, 0);
}

int nocry_ap_eapol(NocryAPLink *l, const uint8_t *eapol, size_t len)
{
    uint8_t mic[16];
    uint16_t info;

    if (!l->ap || l->state <= 0 || l->state == 3 || len < E_DATA || eapol[1] != 3) {
        return l->state == 3 ? 1 : 0;
    }
    info = lduw_be_p(eapol + E_INFO);
    if (!(info & KEY_INFO_MIC) || ldq_be_p(eapol + E_REPLAY) != l->replay) {
        return 0;
    }
    len = MIN(len, 4 + (size_t)lduw_be_p(eapol + 2));
    if (l->state == 1) {
        /* the second message: the client's nonce; its check sum proves the password */
        uint8_t data[sizeof(rsn_ie) + 6 + 16 + 16], wrapped[sizeof(data) + 8], *d = data;
        size_t n;

        ptk_derive(l, eapol + E_NONCE);
        eapol_mic(l, eapol, len, mic);
        if (memcmp(mic, eapol + E_MIC, 16)) {
            l->state = -1;
            return -1;
        }
        /* the third: "install the keys", with the group key wrapped in the key-encryption key */
        memcpy(d, rsn_ie, sizeof(rsn_ie)); d += sizeof(rsn_ie);
        *d++ = 0xdd; *d++ = 22; *d++ = 0x00; *d++ = 0x0f; *d++ = 0xac; *d++ = 1;
        *d++ = 1;                       /* key number 1 */
        *d++ = 0;
        memcpy(d, l->gtk, 16); d += 16;
        n = d - data;
        if (n % 8) {
            *d++ = 0xdd;
            while ((d - data) % 8) {
                *d++ = 0;
            }
            n = d - data;
        }
        aes_wrap(l->ptk + 16, data, n, wrapped);
        l->state = 2;
        eapol_send(l, KEY_INFO_V2 | KEY_INFO_PAIRWISE | KEY_INFO_INSTALL | KEY_INFO_ACK | KEY_INFO_MIC |
                      KEY_INFO_SECURE | KEY_INFO_ENCRYPTED, wrapped, n + 8);
        return 0;
    }
    /* the fourth: the client has the keys */
    eapol_mic(l, eapol, len, mic);
    if (memcmp(mic, eapol + E_MIC, 16)) {
        return 0;
    }
    l->state = 3;
    return 1;
}
