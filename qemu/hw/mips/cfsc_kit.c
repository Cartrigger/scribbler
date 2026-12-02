/*
 * The K1 family's CFS-C kit on its CAN bus, behind the printer's USB-to-CAN adapter
 * (x2000_cfsc.c): the frame layer and the two devices, the filament box and the cutter-and-
 * buffer module.  What the frames are and what the printer expects of the devices is from
 * Creality's programs on both ends, written up in ~/scribbler-work/src/cfs-c.md (3.3 the cutting,
 * 3.4 the addressing, 4.2 the commands); nothing was compared with a real kit.  "Chosen"
 * marks what is not from them.
 *
 * The frame layer (cfs-c.md 3.3).  A frame is the family's f7 frame (f7, address, length,
 * flag, command, data, CRC-8 over length to data), cut into CAN frames of 8 bytes: identifier
 * = destination's low byte + (piece number << 8).  The printer writes (message number << 4) +
 * the address's low nibble into the frame's address byte; a device takes frames by the
 * identifier's low byte (its class, or its address once it has one), collects the pieces, and
 * answers on identifier (piece << 8) | the address byte it was sent - so the message number
 * goes back - with its own address in the frame.  Unasked: "here I am" (a1) on 0x0a0 (box) /
 * 0x0aa (module) while it has no address, state pushes (aa) on 0x0a0 | address.
 *
 * The box is creality_cfs.c's model with the kit's flavour (a version beginning "cfsc"): the
 * same slots, hub, path and stages, and the kit's commands 0b, 14, 16, 24, 25, 26, 31.  This
 * file adds what it says by itself: a1 every 3 to 7 s while it has no address (cfs-c.md 3.4),
 * and every second (chosen) its flag-00 state push - temperature and humidity in turn, the
 * slots' switches in the high nibble and the joint's in the low (the printer shows a spool
 * when its switch bit comes in it).
 *
 * The cutter module (cfs-c.md 4.2, the module's dispatcher): class fd, kind 2; a1 every
 * 1.5 s (chosen; "every 150 ticks of its loop") while it has no address; a0 / a2 answered with
 * kind, 00, its number; 0a its count (4 bytes, little end first), the motor's state (0 good),
 * the light barrier; 0b sets the count; 17 moves the blade carriage left (00) or right (01),
 * answered when there; 18 its speed; 22 the barrier; 23 the carriage's keys (1 right, 2 left);
 * 24 stage 1 left, stage 2 right - the move right is the cut: what is beyond the blade is cut
 * off the filament (creality_cfs.c cfs_cut_at()), the count goes up; 21 is not answered (the
 * module's program has no such command).  Its state is pushed on a change and every 2 s
 * (chosen).  Where things are, chosen: the barrier where the box model's "module" line says
 * (400 mm from the hub unless set), the blade 10 mm on; a carriage move takes 0.8 s.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef CFSC_KIT_TEST
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "qemu/osdep.h"
#endif
#include "cfsc_kit.h"

#define MS              1000000ll
#define KIT_BLADE       10.0            /* mm from the module's barrier to its blade (chosen) */
#define KIT_MOVE_NS     (800 * MS)      /* a move of the blade's carriage (chosen) */

enum { POS_NONE, POS_RIGHT, POS_LEFT };

typedef struct KitRx {
    uint8_t buf[72];
    int have, next;
} KitRx;

struct CfsKit {
    Cfs *box;
    KitRx rx[256];              /* pieces being put together, by the identifier's low byte */
    uint8_t box_abyte[256];     /* the address byte of the box's last request of each command */
    int64_t now, box_announce_at, box_push_at, module_announce_at, module_push_at;
    bool push_humidity;
    uint32_t random;
    struct {
        bool off;               /* its cable pulled */
        uint8_t uid[12];
        uint8_t addr;           /* fd until given one */
        uint32_t count;
        int pos, moving;        /* where the carriage is (POS_*); moving to (0: standing) */
        bool cut;               /* the move under way cuts */
        int64_t move_end;
        uint8_t move_cmd, move_abyte, speed;
        uint8_t pushed[6];      /* the state last pushed */
    } m;
    KitOut *out;
    int nout;
};

static uint8_t kit_crc8(const uint8_t *data, int len)
{
    uint8_t crc = 0;
    int i, b;

    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (b = 0; b < 8; b++) {
            crc = crc & 0x80 ? (uint8_t)(crc << 1) ^ 0x07 : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

int64_t kit_frame_ns(int len)
{
    return (47 + 8 * len) * 1200;       /* bits at 1 Mbit/s, a fifth more for stuffing */
}

/* a whole f7 frame onto the bus, cut into pieces on identifier (piece << 8) | idlow */
static void kit_put(CfsKit *k, uint8_t idlow, const uint8_t *f, int len, int64_t delay)
{
    int sent, piece;

    for (sent = piece = 0; sent < len && k->nout < KIT_OUT_MAX; piece++) {
        KitOut *o = &k->out[k->nout++];
        int n = len - sent < 8 ? len - sent : 8;

        o->f.id = (uint32_t)piece << 8 | idlow;
        o->f.len = n;
        memcpy(o->f.data, f + sent, n);
        sent += n;
        delay += kit_frame_ns(n);
        o->delay_ns = delay;
    }
}

/* a frame of a device's own: f7, address, length, flag, command, data, CRC */
static void kit_say(CfsKit *k, uint8_t idlow, uint8_t addr, uint8_t flag, uint8_t cmd, const uint8_t *data, int len, int64_t delay)
{
    uint8_t f[80];

    f[0] = 0xf7;
    f[1] = addr;
    f[2] = len + 3;
    f[3] = flag;
    f[4] = cmd;
    memcpy(f + 5, data, len);
    f[5 + len] = kit_crc8(f + 2, len + 3);
    kit_put(k, idlow, f, len + 6, delay);
}

static void kit_from_box(CfsKit *k, const CfsReply *r, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        uint8_t cmd = r[i].len > 4 ? r[i].data[4] : 0, idlow = k->box_abyte[cmd];

        kit_put(k, idlow ? idlow : 0x10 | (r[i].data[1] & 0x0f), r[i].data, r[i].len, r[i].delay_ns);
    }
}

CfsKit *kit_new(Cfs *box)
{
    CfsKit *k = calloc(1, sizeof(*k));
    static const uint8_t uid[12] = { 'C', 'U', 'T', 0, 0, 0, 0, 0, 0, 0, 0, 0x05 };   /* chosen */

    k->box = box;
    k->random = 12345;
    memcpy(k->m.uid, uid, 12);
    k->m.addr = 0xfd;
    k->m.pos = POS_RIGHT;               /* homed to the right, as the printer leaves it (cfs-c.md 3.4 step 8) */
    k->m.speed = 0x5a;
    k->box_announce_at = 500 * MS;      /* after its program starts (chosen) */
    k->module_announce_at = 700 * MS;
    return k;
}

void kit_free(CfsKit *k)
{
    free(k);
}

/* ---- the cutter module ---- */

static uint8_t module_barrier(const CfsKit *k)
{
    return k->box && cfs_filament_at(k->box, cfs_module_at(k->box));
}

static void module_state(const CfsKit *k, uint8_t d[6])
{
    d[0] = k->m.count;
    d[1] = k->m.count >> 8;
    d[2] = k->m.count >> 16;
    d[3] = k->m.count >> 24;
    d[4] = 0;                           /* the motor: good */
    d[5] = module_barrier(k);
}

static void module_move(CfsKit *k, int to, bool cut, uint8_t cmd, uint8_t abyte)
{
    k->m.moving = to;
    k->m.cut = cut;
    k->m.move_cmd = cmd;
    k->m.move_abyte = abyte;
    k->m.move_end = k->now + KIT_MOVE_NS;
}

static void module_frame(CfsKit *k, uint8_t dest, uint8_t abyte, const uint8_t *f, int len)
{
    uint8_t cmd = f[4], d[16];
    const uint8_t *data = f + 5;
    int n = len - 6;

    if (k->m.off || kit_crc8(f + 2, len - 3) != f[len - 1]) {
        return;
    }
    if (cmd == 0xa0) {
        if (dest == 0xfd && n >= 13 && !memcmp(data + 1, k->m.uid, 12)) {
            k->m.addr = data[0];
            d[0] = 2;
            d[1] = 0;
            memcpy(d + 2, k->m.uid, 12);
            kit_say(k, abyte, k->m.addr, 0, cmd, d, 14, 0);
        }
        return;
    }
    if (dest != k->m.addr || k->m.addr == 0xfd) {
        return;                         /* not addressed to it, or it has no address yet */
    }
    switch (cmd) {
    case 0xa2:
        d[0] = 2;
        d[1] = 0;
        memcpy(d + 2, k->m.uid, 12);
        kit_say(k, abyte, k->m.addr, 0, cmd, d, 14, 0);
        return;
    case 0x0a:
        module_state(k, d);
        kit_say(k, abyte, k->m.addr, 0, cmd, d, 6, 0);
        return;
    case 0x0b:
        if (n >= 4) {
            k->m.count = data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24;
        }
        kit_say(k, abyte, k->m.addr, n >= 4 ? 0 : 8, cmd, NULL, 0, 0);
        return;
    case 0x17:
    case 0x24:
        if (n < 1 || k->m.moving || (cmd == 0x24 && data[0] != 1 && data[0] != 2) || (cmd == 0x17 && data[0] > 1)) {
            kit_say(k, abyte, k->m.addr, 1, cmd, NULL, 0, 0);
            return;
        }
        /* 17: 00 left, 01 right; 24: stage 1 left, stage 2 right - the cut */
        module_move(k, (cmd == 0x17 ? data[0] == 1 : data[0] == 2) ? POS_RIGHT : POS_LEFT, cmd == 0x24 && data[0] == 2, cmd, abyte);
        return;
    case 0x18:
        if (n >= 1 && data[0] >= 0x32 && data[0] <= 0x5a) {
            k->m.speed = data[0];
        }
        kit_say(k, abyte, k->m.addr, 0, cmd, NULL, 0, 0);
        return;
    case 0x22:
        d[0] = module_barrier(k);
        kit_say(k, abyte, k->m.addr, 0, cmd, d, 1, 0);
        return;
    case 0x23:
        d[0] = k->m.moving ? POS_NONE : k->m.pos;
        kit_say(k, abyte, k->m.addr, 0, cmd, d, 1, 0);
        return;
    case 0x25:
    case 0x26:
        kit_say(k, abyte, k->m.addr, 0, cmd, NULL, 0, 0);
        return;
    }
    /* 21 and anything else: the module's program has no such command - no answer */
}

static void module_step(CfsKit *k)
{
    uint8_t d[16];

    if (k->m.off) {
        return;
    }
    if (k->m.moving && k->now >= k->m.move_end) {
        k->m.pos = k->m.moving;
        k->m.moving = 0;
        if (k->m.cut) {
            if (k->box) {
                cfs_cut_at(k->box, cfs_module_at(k->box) + KIT_BLADE);
            }
            k->m.count++;
        }
        kit_say(k, k->m.move_abyte, k->m.addr, 0, k->m.move_cmd, NULL, 0, 0);
    }
    if (k->m.addr == 0xfd) {
        if (k->now >= k->module_announce_at) {
            d[0] = 2;
            d[1] = 0;
            memcpy(d + 2, k->m.uid, 12);
            kit_say(k, 0xaa, 0xfd, 0, 0xa1, d, 14, 0);
            k->module_announce_at = k->now + 1500 * MS;
        }
        return;
    }
    module_state(k, d);
    if (memcmp(d, k->m.pushed, 6) || k->now >= k->module_push_at) {
        memcpy(k->m.pushed, d, 6);
        kit_say(k, 0xa0 | (k->m.addr & 0x0f), k->m.addr, 0, 0xaa, d, 6, 0);
        k->module_push_at = k->now + 2000 * MS;
    }
}

/* ---- the box's own frames ---- */

static void box_step(CfsKit *k)
{
    CfsReply r[CFS_REPLIES_MAX];
    uint8_t uid[12], kind, addr, slots, joint, d[16];
    int temp, humidity, i, n;

    if (!k->box) {
        return;
    }
    n = cfs_step(k->box, k->now, r);
    kit_from_box(k, r, n);
    for (i = 0; i < cfs_boxes(k->box); i++) {
        if (cfs_box_unaddressed(k->box, i, uid, &kind)) {
            if (k->now >= k->box_announce_at) {
                d[0] = kind;
                d[1] = 0;
                memcpy(d + 2, uid, 12);
                kit_say(k, 0xa0, 0xfe, 0, 0xa1, d, 14, 0);
                k->random = k->random * 1103515245u + 12345u;
                k->box_announce_at = k->now + 3000 * MS + (k->random >> 16) % 4000 * MS;
            }
        } else if (cfs_box_sensors(k->box, i, &addr, &temp, &humidity, &slots, &joint) && k->now >= k->box_push_at) {
            d[0] = k->push_humidity ? 0x80 | (humidity & 0x7f) : temp & 0x7f;
            d[1] = slots << 4 | joint;
            d[2] = d[3] = 0;
            kit_say(k, 0xa0 | (addr & 0x0f), addr, 0, 0xaa, d, 4, 0);
            k->push_humidity = !k->push_humidity;
            k->box_push_at = k->now + 1000 * MS;
        }
    }
}

/* ---- the bus ---- */

int kit_frame(CfsKit *k, int64_t now, const KitCan *in, KitOut out[KIT_OUT_MAX])
{
    uint8_t dest = in->id & 0xff, f[72];
    int piece = (in->id >> 8) & 7, len;
    KitRx *rx = &k->rx[dest];

    k->out = out;
    k->nout = 0;
    k->now = now;
    if (piece == 0) {
        rx->have = 0;
        rx->next = 0;
        if (!in->len || in->data[0] != 0xf7) {
            return 0;
        }
    } else if (piece != rx->next || !rx->have) {
        rx->have = 0;                   /* a piece missed: the frame is thrown away */
        return 0;
    }
    if (rx->have + in->len > (int)sizeof(rx->buf)) {
        rx->have = 0;
        return 0;
    }
    memcpy(rx->buf + rx->have, in->data, in->len);
    rx->have += in->len;
    rx->next = piece + 1;
    if (rx->have < 3 || rx->have < rx->buf[2] + 3) {
        return 0;
    }
    len = rx->buf[2] + 3;
    memcpy(f, rx->buf, len);
    rx->have = 0;
    if (len < 6) {
        return 0;
    }
    {
        uint8_t abyte = f[1];

        if (dest == 0xfd || (dest == k->m.addr && k->m.addr != 0xfd)) {
            module_frame(k, dest, abyte, f, len);
        } else if (k->box) {
            CfsReply r[CFS_REPLIES_MAX];
            int n;

            /* the box takes it by the identifier: its class or its address, as the address byte it knows */
            f[1] = dest;
            k->box_abyte[f[4]] = abyte;
            n = cfs_frame(k->box, now, f, len, r);
            kit_from_box(k, r, n);
        }
    }
    return k->nout;
}

int kit_step(CfsKit *k, int64_t now, KitOut out[KIT_OUT_MAX])
{
    k->out = out;
    k->nout = 0;
    k->now = now;
    box_step(k);
    module_step(k);
    return k->nout;
}

int64_t kit_wake(const CfsKit *k)
{
    int64_t w = k->box ? cfs_wake(k->box) : -1;

    if (w < 0 || w > 100 * MS) {
        w = 100 * MS;                   /* the announcements and pushes */
    }
    if (k->m.moving) {
        w = k->m.move_end > k->now && k->m.move_end - k->now < w ? k->m.move_end - k->now : w;
    }
    return w;
}

void kit_status(const CfsKit *k, char *out, int max)
{
    snprintf(out, max, "{\"cutter\": {\"online\": %s, \"address\": %d, \"count\": %u, \"carriage\": \"%s\", \"barrier\": %s}}",
             k->m.off ? "false" : "true", k->m.addr == 0xfd ? 0 : k->m.addr, k->m.count,
             k->m.moving ? "moving" : k->m.pos == POS_LEFT ? "left" : "right", module_barrier(k) ? "true" : "false");
}

bool kit_control(CfsKit *k, const char *word)
{
    if (!strcmp(word, "cfs_cutter=off")) {
        k->m.off = true;
        k->m.addr = 0xfd;
        k->m.moving = 0;
        return true;
    }
    if (!strcmp(word, "cfs_cutter=on")) {
        k->m.off = false;
        return true;
    }
    return false;
}

#ifdef CFSC_KIT_TEST
/*
 * cc -DCFSC_KIT_TEST -I<repo>/qemu -o kittest cfsc_kit.c ../arm/creality_cfs.c -lm && ./kittest
 * The exchanges of cfs-c.md 3.4 (k1frames.py made those frames from both ends' code).
 */
static int failed;

static void show(const KitOut *o, int n, char *s)
{
    int i, j;

    *s = 0;
    for (i = 0; i < n; i++) {
        s += sprintf(s, "%s%03X#", i ? " " : "", o[i].f.id);
        for (j = 0; j < o[i].f.len; j++) {
            s += sprintf(s, "%02X", o[i].f.data[j]);
        }
    }
}

static int send(CfsKit *k, int64_t now, const char *frames, KitOut *out)
{
    char copy[512], *tok, *save = NULL;
    int n = 0;

    strcpy(copy, frames);
    for (tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
        KitCan c = { 0 };
        unsigned x, i;

        sscanf(tok, "%x#", &x);
        c.id = x;
        for (i = 0; tok[4 + 2 * i] && i < 8; i++) {
            sscanf(tok + 4 + 2 * i, "%2x", &x);
            c.data[i] = x;
        }
        c.len = i;
        n = kit_frame(k, now, &c, out);
    }
    return n;
}

static void check(const char *what, const char *got, const char *want)
{
    if (strstr(got, want)) {
        printf("ok     %s\n", what);
    } else {
        printf("FAILED %s: %s\n       want %s\n", what, got, want);
        failed++;
    }
}

int main(void)
{
    Cfs *c = cfs_new();
    CfsKit *k;
    KitOut out[KIT_OUT_MAX];
    char s[2048];
    int n;
    int64_t t;

    cfs_describe(c, "box 43465343000000000000000a cfsc_100_G32-cfsc_000_027 KIT0001");
    cfs_describe(c, "slot 1 A unknown");
    cfs_describe(c, "slot 1 B none");
    cfs_describe(c, "tube 1000");
    k = kit_new(c);
    memcpy(k->m.uid, (const uint8_t[12]){ 0x43, 0x55, 0x54, 0, 0, 0, 0, 0, 0, 0, 0, 0x05 }, 12);
    n = kit_step(k, 1000 * MS, out);
    show(out, n, s);
    check("the box says it is there", s, "0A0#F7FE1100A1010043 1A0#4653430000000000 2A0#00000AE3");
    check("the module says it is there", s, "0AA#F7FD1100A1020043 1AA#5554000000000000 2AA#000005BE");
    n = send(k, 1100 * MS, "0FE#F71E1000A0014346 1FE#5343000000000000 2FE#000A07", out);
    show(out, n, s);
    check("a0: the box confirms from address 1 on 01E", s, "01E#F7011100A0010043 11E#4653430000000000 21E#00000A56");
    n = send(k, 1200 * MS, "001#F7110300A2DA", out);
    show(out, n, s);
    check("a2 to the box: answered on 011", s, "011#F7011100A2010043 111#4653430000000000 211#00000A3B");
    n = send(k, 1300 * MS, "0FD#F71D1000A0054355 1FD#5400000000000000 2FD#00052C", out);
    show(out, n, s);
    check("a0: the module confirms from address 5", s, "01D#F7051100A0020043 11D#5554000000000000 21D#0000050B");
    n = send(k, 1400 * MS, "005#F71503FF0A5C", out);
    show(out, n, s);
    check("the module's state: count 0, motor 0, barrier 0", s, "015#F70509000A000000");
    for (t = 1500 * MS, n = 0; t < 3000 * MS && !n; t += 100 * MS) {
        n = kit_step(k, t, out);
    }
    show(out, n, s);
    check("the box pushes its state (aa) on 0A1 with slot A's switch", s, "0A1#F7010700AA");
    if (!strstr(s, "0A1#F7010700AA1910")) {
        check("... temperature 25, switches 1 / joint 0", s, "0A1#F7010700AA1910");
    }
    kit_free(k);
    cfs_free(c);
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
#endif
