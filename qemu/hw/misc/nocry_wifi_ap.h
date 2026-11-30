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
    uint64_t pn[2];                 /* packet numbers of protected frames sent: to the client alone, to all */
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

/*
 * For chips that leave the 802.11 frames to the system ("soft MAC"): the access point's frames
 * as they are on the air, without the check sum at the end.  Each returns the frame's length;
 * the sequence number in bytes 22, 23 is left 0 for the sender to count.
 */
#define NOCRY_AP_MGMT_MAX   160     /* room for any of the management frames, the beacon too */
size_t nocry_ap_probe_response(const NocryAP *ap, const uint8_t *sta, uint8_t *out);
size_t nocry_ap_auth_response(const NocryAP *ap, const uint8_t *sta, uint16_t algorithm, uint16_t status, uint8_t *out);
size_t nocry_ap_assoc_response(const NocryAP *ap, const uint8_t *sta, bool reassoc, uint16_t status, uint8_t *out);
size_t nocry_ap_deauth(const NocryAP *ap, const uint8_t *sta, uint16_t reason, uint8_t *out);

/*
 * A network packet (Ethernet: to, from, type, payload) as a data frame from the access point:
 * header, LLC/SNAP, payload.  PROTECT: with a CCMP header and the 8 bytes of its check sum
 * (the pairwise key for a packet to the client alone, the group key - number 1 - for one to
 * all); CLEAR: the payload between them is left unencrypted, as a chip that decrypts by itself
 * hands a frame on.  OUT needs SIZE + NOCRY_AP_DATA_ROOM bytes.
 */
#define NOCRY_AP_DATA_ROOM  40
size_t nocry_ap_data_frame(NocryAPLink *l, const uint8_t *eth, size_t size, bool protect, bool clear, uint8_t *out);
/*
 * A data frame from the client to the access point, made a network packet: the length, or 0
 * (not a data frame with a payload, not for this access point, or its check sum is wrong).
 * A protected frame is decrypted with the pairwise key when ENCRYPTED; otherwise its payload
 * is taken to be in clear with no check sum after it (a chip that was to encrypt it itself).
 * ETH needs LEN bytes.
 */
size_t nocry_ap_data_to_eth(const NocryAPLink *l, const uint8_t *frame, size_t len, bool encrypted, uint8_t *eth);

#endif
