/*
 * The access points the emulated Wi-Fi chips find: what they announce, and the far side of
 * the WPA2 key agreement for the one with a password.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOCRY_WIFI_AP_H
#define NOCRY_WIFI_AP_H

#define NOCRY_AP_COUNT  2

typedef struct NocryAP {
    const char *ssid;
    const char *password;           /* NULL: an open network */
    uint8_t bssid[6];
    uint8_t channel;                /* 2.4 GHz */
    int8_t rssi;
    uint8_t pmk[32];
} NocryAP;

/* a client's key agreement with one of them */
typedef struct NocryAPLink {
    const NocryAP *ap;
    uint8_t sta[6];
    uint8_t anonce[32], ptk[48];    /* ptk: KCK 16, KEK 16, TK 16 */
    uint8_t gtk[16];
    uint64_t replay;
    int state;                      /* 0 none, 1 first message sent, 2 third sent, 3 done, -1 refused */
    void (*send)(void *opaque, const uint8_t *eapol, size_t len);
    void *opaque;
} NocryAPLink;

const NocryAP *nocry_ap(int n);
const NocryAP *nocry_ap_by_bssid(const uint8_t *bssid);
const NocryAP *nocry_ap_by_ssid(const uint8_t *ssid, size_t len);

/* capability field of beacons; the information elements (SSID, rates, channel, RSN) */
uint16_t nocry_ap_capability(const NocryAP *ap);
size_t nocry_ap_ies(const NocryAP *ap, uint8_t *out);
/* a whole beacon as sent on the air: 24 bytes of header, 12 of fixed fields, the elements */
size_t nocry_ap_beacon(const NocryAP *ap, uint8_t *out);

/*
 * After the client has associated: for a network with a password the access point sends the
 * first message of four (through SEND: the EAPOL packet, what follows the type 0x888e in a
 * frame).  nocry_ap_eapol() takes the client's packets: 0 goes on, 1 the keys are agreed,
 * -1 refused (a wrong password shows in the second message's check sum).
 */
void nocry_ap_link_start(NocryAPLink *l, const NocryAP *ap, const uint8_t *sta,
                         void (*send)(void *opaque, const uint8_t *eapol, size_t len), void *opaque);
int nocry_ap_eapol(NocryAPLink *l, const uint8_t *eapol, size_t len);

#endif
