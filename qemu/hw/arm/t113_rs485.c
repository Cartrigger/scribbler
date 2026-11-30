/*
 * What hangs on the RS-485 line of a Creality printer with the T113 (230400 baud): closed-loop
 * motor drives, belt-tension modules, the RFID board - as far as the printer speaks to them.
 * Which of them a printer has is given by a description (rs485_describe() has its lines; the
 * machine's rs485-boards=FILE); the Creality Hi's two drives and RFID board are built in
 * (rs485_boards_hi()).  The K2's extruder drive is such a board too, but behind its tool
 * head's chip: t113_rs485.h gives the same boards to that chip's model.
 *
 * A frame: f7, address, length (of what follows), a flag, the command, data, CRC-8 (polynomial
 * 7) from the length on.
 *
 * The boards' boot loaders, which the printer's /usr/bin/mcu_util_485 speaks to when it starts
 * (from that program): "who is there" (a1) to a class of boards (motors fd, belts fc, RFID fb,
 * filament box fe) is answered with kind, mode and a 12-byte serial by each board of the
 * class, one after another; each is then given an address (a0), asked its version (f0 00) and
 * told to start its program (f0 02).  The Hi's: the two motors the tool looks for and the RFID
 * board - the boards the printer's firmware carries programs for (fw/F018/motor, /rfid).
 * Which of the three motor programs a Hi's motors take is a guess; the version said is the
 * file's, so nothing is written.  No belt board, no filament box: those waits (2 s and 6 s) a
 * printer without them has too.
 *
 * The motors' own program, which Klipper speaks to (addresses 0x81 x, 0x82 y; from Creality's
 * motor_control_wrapper, decompiled).  An answer has the same address and command and carries
 * the answer only - never the question again: Klipper takes the first frame with that address
 * and command for the answer.
 *   06 02 NN        read parameter NN: its value, 2 or 4 bytes by its kind
 *   06 01 NN value  write: the value now kept      06 03  save: 01
 *   0c 0b           faults and warnings, 4 bytes each: none      0c 05  clear them
 *   11 DD           what the "stall" line says (1 end of travel, 2 protection): taken, said back
 *   0e 02           its address      0f DD  versions      05 04  enable state      08 DD  a value
 * and by the K2's newer module (the layouts from its struct formats; ~/nocry-work/src/k2-rs485.md):
 *   12 02           the drive's own number, 8 bytes     13 02  the record of a fault: 66 bytes
 *   and those of its kind      14 02  the record of a cut: 70 bytes      15 02, 16 02  a sample
 *   of position, of speed: 16 bytes.  All zeros here but the number.
 * The Hi's parameters are t113_motor_params.h (the values a drive starts with are those the
 * printer's configuration wants, so nothing is written).  The belt modules' program: see
 * rs485_belt_answer().  What the printer writes is kept
 * while the emulator runs; with the machine's rs485-store=FILE it is also read from that file
 * at the start and written to it when the printer says "save".
 *
 * None of this was compared with real drives: the answers are what Creality's programs accept.
 *
 * The machine gives this to its RS-485 UART when no -serial is given for it; a -serial there takes its
 * place (tools/hi/bus485.py on a socket, for experiments).  NOCRY_RS485_DEBUG=1 prints every
 * frame with its direction and the machine's time.  Not in saved states.
 *
 * The frames' logic is in functions that know nothing of QEMU, with a test of their own:
 *   cc -DT113_RS485_TEST -o rs485test t113_rs485.c && ./rs485test
 */
#ifdef T113_RS485_TEST
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#else
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "t113_rs485.h"
#endif
#include "t113_motor_params.h"

#define RS485_FRAME_MAX     (3 + 255)
#define RS485_KEPT_MAX      16          /* bytes of a written parameter that are kept */
#define RS485_REPLIES_MAX   8
#define RS485_BOOT_MAX      12          /* boards with a boot loader */
#define RS485_DRIVES_MAX    6
#define RS485_BELTS_MAX     4

typedef struct Rs485Kept {
    uint8_t len;                        /* 0: not written */
    uint8_t value[RS485_KEPT_MAX];
} Rs485Kept;

/* a board's boot loader: the class it answers "who is there" in, what it says it is */
typedef struct Rs485Boot {
    uint8_t class, kind;
    uint8_t serial[12];
    char version[64];
} Rs485Boot;

/* a motor drive's program: its address, what it answers to a read of each parameter */
typedef struct Rs485Drive {
    uint8_t addr;
    uint8_t stall_mode;
    Rs485Kept param[256];               /* as it starts */
    Rs485Kept kept[256];                /* as the printer wrote it */
} Rs485Drive;

/* a belt-tension module's program: its address, what its strain gauge reads, what it keeps */
typedef struct Rs485Belt {
    uint8_t addr;
    uint32_t adc;                       /* the gauge's reading now */
    uint32_t kept[3];                   /* its position, the readings at 140 N and at 160 N */
} Rs485Belt;

/* the boards on the line, and what they remember */
typedef struct Rs485Boards {
    int nboot, ndrive, nbelt;
    Rs485Boot boot[RS485_BOOT_MAX];
    Rs485Drive drive[RS485_DRIVES_MAX];
    Rs485Belt belt[RS485_BELTS_MAX];
    uint8_t boot_addr[256];             /* address given to a boot loader -> its number + 1 */
    bool save;                          /* a drive was told to save its parameters */
} Rs485Boards;

typedef struct Rs485Frame {
    int len;
    uint8_t data[RS485_FRAME_MAX];
} Rs485Frame;

/* The Creality Hi's boards: two motor drives (x 0x81, y 0x82; t113_motor_params.h) and the RFID board. */
static void rs485_boards_hi(Rs485Boards *b)
{
    static const Rs485Boot boot[] = {
        { 0xfd, 2, { 'M', 'O', 'T', 'A', 0, 0, 0, 0, 0, 0, 0, 1 }, "mot2_023_C30-mot2_002_071" },
        { 0xfd, 2, { 'M', 'O', 'T', 'B', 0, 0, 0, 0, 0, 0, 0, 2 }, "mot2_023_C30-mot2_002_071" },
        { 0xfb, 4, { 'R', 'F', 'I', 'D', 0, 0, 0, 0, 0, 0, 0, 3 }, "rfd0_010_G21-rfd0_000_010" },
    };
    int d, n;

    memset(b, 0, sizeof(*b));
    b->nboot = 3;
    memcpy(b->boot, boot, sizeof(boot));
    b->ndrive = 2;
    for (d = 0; d < 2; d++) {
        b->drive[d].addr = 0x81 + d;
        for (n = 0; n < 256; n++) {
            const T113MotorParam *p = &t113_motor_params[n];

            b->drive[d].param[n].len = p->len;
            memcpy(b->drive[d].param[n].value, d ? p->y : p->x, p->len);
        }
    }
}

static Rs485Drive *rs485_drive(Rs485Boards *b, uint8_t addr)
{
    int d;

    for (d = 0; d < b->ndrive; d++) {
        if (b->drive[d].addr == addr) {
            return &b->drive[d];
        }
    }
    return NULL;
}

static int rs485_hex(const char *hex, uint8_t *out, int max)
{
    int n = 0;
    unsigned v;

    while (n < max && sscanf(hex + 2 * n, "%2x", &v) == 1) {
        out[n++] = v;
    }
    return n;
}

/*
 * One line of a description of the boards on a printer's line (the machine's rs485-boards=FILE):
 *   boot CLASS KIND SERIAL VERSION   a board's boot loader: the class it answers in (hex: fd
 *                                    motors, fc belts, fb RFID, fe filament box), its kind
 *                                    (hex), its serial (24 hex digits), the version it says
 *   drive ADDRESS                    a motor drive's program, at this address (hex)
 *   param ADDRESS NUMBER BYTES       what that drive answers to a read of parameter NUMBER
 *                                    (hex), as the bytes on the line
 *   belt ADDRESS AT140 AT160 NOW     a belt-tension module's program at this address (hex):
 *                                    what its strain gauge reads at 140 N and at 160 N (as
 *                                    calibrated in the factory and kept by the module), and
 *                                    what it reads now (decimal)
 * Empty lines and those beginning with # say nothing.  False when the line is not understood.
 */
static bool rs485_describe(Rs485Boards *b, const char *line)
{
    char word[16], c[64], d[80];
    unsigned x, y;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!strcmp(word, "boot") && sscanf(line, "%*s %x %x %63s %79s", &x, &y, c, d) == 4 && b->nboot < RS485_BOOT_MAX) {
        Rs485Boot *t = &b->boot[b->nboot];

        if (strlen(c) != 24 || rs485_hex(c, t->serial, 12) != 12 || strlen(d) >= sizeof(t->version)) {
            return false;
        }
        t->class = x;
        t->kind = y;
        strcpy(t->version, d);
        b->nboot++;
        return true;
    }
    if (!strcmp(word, "drive") && sscanf(line, "%*s %x", &x) == 1 && b->ndrive < RS485_DRIVES_MAX && !rs485_drive(b, x)) {
        b->drive[b->ndrive++].addr = x;
        return true;
    }
    if (!strcmp(word, "belt") && b->nbelt < RS485_BELTS_MAX) {
        unsigned at140, at160, now;

        if (sscanf(line, "%*s %x %u %u %u", &x, &at140, &at160, &now) != 4 || at140 == at160) {
            return false;
        }
        b->belt[b->nbelt++] = (Rs485Belt){ .addr = x, .adc = now, .kept = { 0, at140, at160 } };
        return true;
    }
    if (!strcmp(word, "param") && sscanf(line, "%*s %x %x %63s", &x, &y, c) == 3 && y < 256 && rs485_drive(b, x)) {
        Rs485Kept *k = &rs485_drive(b, x)->param[y];

        k->len = rs485_hex(c, k->value, RS485_KEPT_MAX);
        return k->len > 0;
    }
    return false;
}

static uint8_t rs485_crc8(const uint8_t *data, int len)
{
    uint8_t c = 0;
    int i, bit;

    for (i = 0; i < len; i++) {
        c ^= data[i];
        for (bit = 0; bit < 8; bit++) {
            c = c & 0x80 ? (uint8_t)(c << 1) ^ 7 : (uint8_t)(c << 1);
        }
    }
    return c;
}

static void rs485_make(Rs485Frame *f, uint8_t addr, uint8_t flag, uint8_t cmd, const uint8_t *data, int len)
{
    if (len > 250) {
        len = 250;
    }
    f->data[0] = 0xf7;
    f->data[1] = addr;
    f->data[2] = len + 3;
    f->data[3] = flag;
    f->data[4] = cmd;
    if (len) {
        memcpy(f->data + 5, data, len);
    }
    f->data[5 + len] = rs485_crc8(f->data + 2, len + 3);
    f->len = len + 6;
}

/* the boot loaders' answers; -1: not theirs */
static int rs485_boot_answer(Rs485Boards *b, uint8_t addr, uint8_t cmd, const uint8_t *data, int len, Rs485Frame *out)
{
    uint8_t reply[14];
    int i, n = 0;

    if (cmd == 0xa1) {
        memset(b->boot_addr, 0, sizeof(b->boot_addr));
        for (i = 0; i < b->nboot && n < RS485_REPLIES_MAX; i++) {
            if (b->boot[i].class == addr) {
                reply[0] = b->boot[i].kind;
                reply[1] = 1;
                memcpy(reply + 2, b->boot[i].serial, 12);
                rs485_make(&out[n++], addr, 0, 0xa1, reply, 14);
            }
        }
        return n;
    }
    if (cmd == 0xa0 && len >= 13) {
        for (i = 0; i < b->nboot; i++) {
            if (b->boot[i].class == addr && !memcmp(b->boot[i].serial, data + 1, 12)) {
                b->boot_addr[data[0]] = i + 1;
                reply[0] = b->boot[i].kind;
                reply[1] = 1;
                memcpy(reply + 2, b->boot[i].serial, 12);
                rs485_make(&out[0], data[0], 0, 0xa0, reply, 14);
                return 1;
            }
        }
        return 0;
    }
    if (cmd == 0xf0 && b->boot_addr[addr] && len) {
        const char *version = b->boot[b->boot_addr[addr] - 1].version;

        if (data[0] == 0) {
            rs485_make(&out[0], addr, 0, 0xf0, (const uint8_t *)version, strlen(version));
            return 1;
        }
        reply[0] = 0x21;                /* a new program: not taken */
        if (data[0] == 3) {
            reply[0] = 0x04;
        } else if (data[0] == 2) {
            b->boot_addr[addr] = 0;     /* its program runs: from now on it answers as a drive */
            reply[0] = 0x75;
        }
        rs485_make(&out[0], addr, 0, 0xf0, reply, 1);
        return 1;
    }
    return -1;
}

/* what a drive at this address says to a command */
static int rs485_drive_answer(Rs485Boards *b, uint8_t addr, uint8_t cmd, const uint8_t *data, int len, Rs485Frame *out)
{
    static const uint8_t versions[12] = { 1, 0, 0, 0, 1, 0, 1, 0, 2, 6, 1, 0 };
    static const uint8_t enabled[3] = { 0, 1, 1 };
    uint8_t zero[98] = { 0 }, one = 1;
    /* the drive's own number, as the newer printers ask for it: made up, the address in it */
    const uint8_t uuid[8] = { 'M', 'O', 'T', 0, 0, 0, 0, addr };
    const uint8_t *reply = zero;
    int n = 1;
    Rs485Drive *drive = rs485_drive(b, addr);

    if (!drive || !len) {
        return 0;
    }
    if (cmd == 0x06) {
        if (data[0] == 2 && len >= 2) {
            const Rs485Kept *k = &drive->kept[data[1]];
            const Rs485Kept *p = &drive->param[data[1]];

            if (k->len) {
                reply = k->value;
                n = k->len;
            } else if (p->len) {
                reply = p->value;
                n = p->len;
            } else {
                n = 2;
            }
        } else if (data[0] == 1 && len >= 3) {
            Rs485Kept *k = &drive->kept[data[1]];

            k->len = len - 2 > RS485_KEPT_MAX ? RS485_KEPT_MAX : len - 2;
            memcpy(k->value, data + 2, k->len);
            reply = data + 2;
            n = len - 2;
        } else if (data[0] == 3) {
            b->save = true;
            reply = &one;
        }
    } else if (cmd == 0x0c) {
        n = data[0] == 0x0b ? 8 : 1;
    } else if (cmd == 0x11) {
        drive->stall_mode = data[0];
        reply = data;
    } else if (cmd == 0x0e) {
        reply = &addr;
    } else if (cmd == 0x0f) {
        reply = versions;
        n = sizeof(versions);
    } else if (cmd == 0x05 && data[0] == 4) {
        reply = enabled;
        n = sizeof(enabled);
    } else if (cmd == 0x08) {
        n = 4;
    } else if (cmd == 0x12) {
        reply = uuid;
        n = sizeof(uuid);
    } else if (cmd == 0x13 || cmd == 0x14) {
        /* the record of a fault (13: and what belongs to its kind), of a cut (14): no fault, zeros, its number in it */
        memcpy(zero + 4, uuid, sizeof(uuid));
        n = cmd == 0x13 ? 98 : 70;
    } else if (cmd == 0x15 || cmd == 0x16) {
        n = 16;                         /* a sample of position, of speed: four numbers */
    }
    rs485_make(&out[0], addr, 0, cmd, reply, n);
    return 1;
}

static void rs485_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

/*
 * What a belt-tension module says (from Klipper's extras/belt_mdl.py, which is the printer's
 * side; numbers are 32 bits, high byte first):
 *   00          versions: four bytes (only printed there; these are made up)
 *   02 03       what it keeps: 03, its tensioner's position, the gauge's readings at 140 N and 160 N
 *   04 03 ...   keep these three instead: said back
 *   06          the gauge's reading now - the printer works the newtons out by the two kept ones
 *   08 DIR N    move the tensioner (1: tighten): said back.  The reading does not change by
 *               it here: a belt that starts in the wanted range is never moved.
 */
static int rs485_belt_answer(Rs485Boards *b, uint8_t addr, uint8_t cmd, const uint8_t *data, int len, Rs485Frame *out)
{
    static const uint8_t versions[4] = { 0x00, 0x17, 0x00, 0x01 };
    uint8_t reply[13];
    Rs485Belt *belt = NULL;
    int i;

    for (i = 0; i < b->nbelt; i++) {
        if (b->belt[i].addr == addr) {
            belt = &b->belt[i];
        }
    }
    if (!belt) {
        return -1;
    }
    switch (cmd) {
    case 0x00:
        rs485_make(&out[0], addr, 0, cmd, versions, sizeof(versions));
        return 1;
    case 0x04:
        for (i = 0; i < 3 && len >= 13; i++) {
            belt->kept[i] = (uint32_t)data[1 + 4 * i] << 24 | data[2 + 4 * i] << 16 | data[3 + 4 * i] << 8 | data[4 + 4 * i];
        }
        /* fall through */
    case 0x02:
        reply[0] = 3;
        for (i = 0; i < 3; i++) {
            rs485_be32(reply + 1 + 4 * i, belt->kept[i]);
        }
        rs485_make(&out[0], addr, 0, cmd, reply, 13);
        return 1;
    case 0x06:
        rs485_be32(reply, belt->adc);
        rs485_make(&out[0], addr, 0, cmd, reply, 4);
        return 1;
    case 0x08:
        rs485_make(&out[0], addr, 0, cmd, data, len);
        return 1;
    }
    return 0;
}

/*
 * One whole frame from the printer (f7 ... CRC, `len` bytes): the frames said back, in order
 * (the boot loaders' answers to "who is there" go out apart: the tool keeps one at a time).
 * A frame with a wrong CRC or too short for a command gets nothing.
 */
static int rs485_frame_answer(Rs485Boards *b, const uint8_t *f, int len, Rs485Frame out[RS485_REPLIES_MAX])
{
    int n;

    if (len < 6 || rs485_crc8(f + 2, len - 3) != f[len - 1]) {
        return 0;
    }
    n = rs485_boot_answer(b, f[1], f[4], f + 5, len - 6, out);
    if (n < 0) {
        n = rs485_belt_answer(b, f[1], f[4], f + 5, len - 6, out);
    }
    if (n < 0) {
        /* the command is f[4]; the flag f[3] is not looked at */
        n = rs485_drive_answer(b, f[1], f[4], f + 5, len - 6, out);
    }
    return n;
}

/*
 * The next whole frame in what has come in so far: its length, with `*skip` the bytes before
 * it to throw away; 0 when more must come first (`*skip` then says what can go already).
 */
static int rs485_next_frame(const uint8_t *buf, int have, int *skip)
{
    int at = 0;

    while (at < have && buf[at] != 0xf7) {
        at++;
    }
    *skip = at;
    if (have - at < 3 || have - at < 3 + buf[at + 2]) {
        return 0;
    }
    return 3 + buf[at + 2];
}

#ifndef T113_RS485_TEST

#define TYPE_CHARDEV_T113_RS485 "chardev-t113-rs485"
OBJECT_DECLARE_SIMPLE_TYPE(T113Rs485, CHARDEV_T113_RS485)

#define RS485_QUEUE     8
#define RS485_APART_NS  (60 * SCALE_MS)     /* between the answers of several boards to one question */
#define RS485_TURN_NS   (200 * SCALE_US)    /* from the end of a question to the answer's first byte */

struct T113Rs485 {
    Chardev parent;
    Rs485Boards boards;
    uint8_t in[2 * RS485_FRAME_MAX];
    int have;
    struct {
        Rs485Frame f;
        int64_t due;
    } out[RS485_QUEUE];
    int head, count, sent;              /* the queue of answers; bytes of the first already out */
    QEMUTimer *timer;
    char *store;
    bool debug;
};

Chardev *t113_rs485_new(const char *boards_file, bool hi_boards, const char *store);

static void rs485_say(T113Rs485 *s, char mark, const uint8_t *f, int len, const char *note)
{
    g_autoptr(GString) hex = g_string_new(NULL);
    int i;

    if (!s->debug) {
        return;
    }
    for (i = 0; i < len; i++) {
        g_string_append_printf(hex, "%02x", f[i]);
    }
    fprintf(stderr, "rs485 %12.6f %c %s%s\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, mark, hex->str, note);
}

/* the file of what the drives keep: lines of "address parameter value", all in hex */
static void rs485_store_read(T113Rs485 *s)
{
    FILE *f = s->store ? fopen(s->store, "r") : NULL;
    char line[128], value[64];
    unsigned addr, number;

    if (!f) {
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%x %x %63s", &addr, &number, value) == 3 && rs485_drive(&s->boards, addr) && number < 256) {
            Rs485Kept *k = &rs485_drive(&s->boards, addr)->kept[number];
            size_t n = strlen(value) / 2, i;
            unsigned byte;

            k->len = 0;
            for (i = 0; i < n && i < RS485_KEPT_MAX && sscanf(value + 2 * i, "%2x", &byte) == 1; i++) {
                k->value[k->len++] = byte;
            }
        }
    }
    fclose(f);
}

static void rs485_store_write(T113Rs485 *s)
{
    FILE *f = s->store ? fopen(s->store, "w") : NULL;
    int drive, number, i;

    if (!f) {
        if (s->store) {
            warn_report("rs485-store: cannot write %s", s->store);
        }
        return;
    }
    for (drive = 0; drive < s->boards.ndrive; drive++) {
        for (number = 0; number < 256; number++) {
            const Rs485Kept *k = &s->boards.drive[drive].kept[number];

            if (k->len) {
                fprintf(f, "%02x %02x ", s->boards.drive[drive].addr, number);
                for (i = 0; i < k->len; i++) {
                    fprintf(f, "%02x", k->value[i]);
                }
                fputc('\n', f);
            }
        }
    }
    fclose(f);
}

/* as much of the answers that are due as the UART takes now */
static void rs485_send(T113Rs485 *s)
{
    Chardev *chr = CHARDEV(s);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    while (s->count) {
        Rs485Frame *f = &s->out[s->head].f;
        int room;

        if (s->out[s->head].due > now) {
            timer_mod(s->timer, s->out[s->head].due);
            return;
        }
        room = qemu_chr_be_can_write(chr);
        if (room <= 0) {
            /* the UART says when it has read (rs485_accept_input); and in case it does not */
            timer_mod(s->timer, now + SCALE_MS);
            return;
        }
        if (!s->sent) {
            rs485_say(s, '<', f->data, f->len, "");
        }
        room = MIN(room, f->len - s->sent);
        qemu_chr_be_write(chr, f->data + s->sent, room);
        s->sent += room;
        if (s->sent == f->len) {
            s->sent = 0;
            s->head = (s->head + 1) % RS485_QUEUE;
            s->count--;
        }
    }
}

static void rs485_timer(void *opaque)
{
    rs485_send(opaque);
}

static void rs485_accept_input(Chardev *chr)
{
    rs485_send(CHARDEV_T113_RS485(chr));
}

/* what the printer sends */
static int rs485_write(Chardev *chr, const uint8_t *buf, int len)
{
    T113Rs485 *s = CHARDEV_T113_RS485(chr);
    Rs485Frame replies[RS485_REPLIES_MAX];
    int at, skip, flen, n, i;

    for (at = 0; at < len; at++) {
        if (s->have == sizeof(s->in)) {
            s->have = 0;
        }
        s->in[s->have++] = buf[at];
        while ((flen = rs485_next_frame(s->in, s->have, &skip)) > 0 || skip) {
            if (flen) {
                const uint8_t *f = s->in + skip;
                bool good = rs485_crc8(f + 2, flen - 3) == f[flen - 1];

                rs485_say(s, '>', f, flen, good ? "" : "  (bad crc)");
                n = rs485_frame_answer(&s->boards, f, flen, replies);
                for (i = 0; i < n && s->count < RS485_QUEUE; i++) {
                    int slot = (s->head + s->count++) % RS485_QUEUE;

                    s->out[slot].f = replies[i];
                    s->out[slot].due = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RS485_TURN_NS + i * RS485_APART_NS;
                }
                if (s->boards.save) {
                    s->boards.save = false;
                    rs485_store_write(s);
                }
            }
            memmove(s->in, s->in + skip + flen, s->have - skip - flen);
            s->have -= skip + flen;
        }
    }
    if (s->count) {
        /* never from inside the UART's own write: by the timer */
        timer_mod(s->timer, s->out[s->head].due);
    }
    return len;
}

static void rs485_finalize(Object *obj)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);

    if (s->timer) {
        timer_free(s->timer);
    }
    g_free(s->store);
}

static void rs485_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = rs485_write;
    cc->chr_accept_input = rs485_accept_input;
}

static const TypeInfo rs485_type_info = {
    .name = TYPE_CHARDEV_T113_RS485,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(T113Rs485),
    .instance_finalize = rs485_finalize,
    .class_init = rs485_class_init,
};

static void rs485_register_types(void)
{
    type_register_static(&rs485_type_info);
}

type_init(rs485_register_types);

/*
 * The far end of the RS-485 line, for the UART to be given.  The boards on it: those a file
 * describes (rs485_describe), or the Creality Hi's, or none.  `store`: see the head comment, or NULL.
 */
Chardev *t113_rs485_new(const char *boards_file, bool hi_boards, const char *store)
{
    Chardev *chr = qemu_chardev_new("rs485", TYPE_CHARDEV_T113_RS485, NULL, NULL, &error_fatal);
    T113Rs485 *s = CHARDEV_T113_RS485(chr);

    if (boards_file && *boards_file) {
        FILE *f = fopen(boards_file, "r");
        char line[256];
        int number = 0;

        if (!f) {
            error_report("rs485-boards: cannot read %s", boards_file);
            exit(1);
        }
        while (fgets(line, sizeof(line), f)) {
            number++;
            if (!rs485_describe(&s->boards, line)) {
                error_report("rs485-boards: %s, line %d: not understood: %s", boards_file, number, g_strchomp(line));
                exit(1);
            }
        }
        fclose(f);
    } else if (hi_boards) {
        rs485_boards_hi(&s->boards);
    }

    s->debug = getenv("NOCRY_RS485_DEBUG") != NULL;
    s->store = store && *store ? g_strdup(store) : NULL;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rs485_timer, s);
    rs485_store_read(s);
    return chr;
}

/* ---- the same boards for another model's line (t113_rs485.h) ---- */

struct Rs485Line {
    Rs485Boards boards;
    uint8_t in[2 * RS485_FRAME_MAX];
    int have;
};

Rs485Line *t113_rs485_line_new(const char *description, char **bad)
{
    Rs485Line *l = g_new0(Rs485Line, 1);
    g_auto(GStrv) lines = g_strsplit(description ?: "", "\n", -1);
    int i;

    for (i = 0; lines[i]; i++) {
        if (!rs485_describe(&l->boards, lines[i])) {
            if (bad) {
                *bad = g_strdup(lines[i]);
            }
            g_free(l);
            return NULL;
        }
    }
    return l;
}

int t113_rs485_line_byte(Rs485Line *l, uint8_t byte, uint8_t *out, int max)
{
    Rs485Frame replies[RS485_REPLIES_MAX];
    int skip, flen, n, i, len = 0;

    if (l->have == sizeof(l->in)) {
        l->have = 0;
    }
    l->in[l->have++] = byte;
    while ((flen = rs485_next_frame(l->in, l->have, &skip)) > 0 || skip) {
        if (flen) {
            n = rs485_frame_answer(&l->boards, l->in + skip, flen, replies);
            for (i = 0; i < n && len + replies[i].len <= max; i++) {
                memcpy(out + len, replies[i].data, replies[i].len);
                len += replies[i].len;
            }
        }
        memmove(l->in, l->in + skip + flen, l->have - skip - flen);
        l->have -= skip + flen;
    }
    return len;
}

#else /* T113_RS485_TEST */

static Rs485Boards boards;
static int failed;

static int unhex(const char *hex, uint8_t *out)
{
    int n = 0;
    unsigned b;

    while (sscanf(hex + 2 * n, "%2x", &b) == 1) {
        out[n++] = b;
    }
    return n;
}

/* the printer sends `request`; the answers, joined by a blank, must be `want` */
static void check(const char *what, const char *request, const char *want)
{
    uint8_t in[RS485_FRAME_MAX];
    Rs485Frame out[RS485_REPLIES_MAX];
    char got[RS485_REPLIES_MAX * (2 * RS485_FRAME_MAX + 1) + 1] = "";
    int len = unhex(request, in), skip, flen, n, i, k;


    flen = rs485_next_frame(in, len, &skip);
    n = flen ? rs485_frame_answer(&boards, in + skip, flen, out) : 0;
    for (i = 0; i < n; i++) {
        if (i) {
            strcat(got, " ");
        }
        for (k = 0; k < out[i].len; k++) {
            sprintf(got + strlen(got), "%02x", out[i].data[k]);
        }
    }
    if (strcmp(got, want)) {
        printf("FAILED %s: %s -> %s, expected %s\n", what, request, got, want);
        failed++;
    } else {
        printf("ok     %s: %s -> %s\n", what, request, *got ? got : "(nothing)");
    }
}

int main(void)
{
    rs485_boards_hi(&boards);
    /* the motors' program */
    check("read parameter 0c", "f781050006020c9e", "f7810500060200ba");
    check("read parameter 3e (the baud rate, 32 bits)", "f781050006023e00", "f7810700060003840007");
    check("faults and warnings", "f78104000c0b95", "f7810b000c0000000000000000fb");
    check("clear the faults", "f78104000c05bf", "f78104000c00a4");
    check("save", "f781040006032f", "f7810400060121");
    check("write parameter 0c", "f781070006010c0500f5", "f7810500060500d1");
    check("read it back", "f781050006020c9e", "f7810500060500d1");
    check("the other drive's is its own", "f782050006020c9e", "f7820500060200ba");
    check("a float, low byte first", "f7820500060204a6", "f782070006f7cc12389b");
    check("are you there", "f78204000e0280", "f78204000e8209");
    check("the stall line's mode", "f782040011011d", "f782040011011d");
    check("versions", "f78104000f009b", "f7810f000f010000000100010002060100cb");
    check("enable state", "f7810400050405", "f781060005000101aa");
    check("the filament box's addressing: nobody", "f74104000a01dd", "");
    check("a wrong CRC: nothing", "f781050006020c9f", "");
    check("noise before a frame", "00fff78104000c0b95", "f7810b000c0000000000000000fb");
    /* the boot loaders: who is there, an address each, version, start */
    check("motors, who is there", "f7fd0500a1fdfdce",
          "f7fd1100a102014d4f544100000000000000014b f7fd1100a102014d4f54420000000000000002c9");
    check("RFID, who is there", "f7fb0500a1fbfba2", "f7fb1100a10401524649440000000000000003c5");
    check("belts: none", "f7fc0500a1fcfcdc", "");
    check("address 85 for the first motor", "f7fd1000a0854d4f54410000000000000001bc", "f7851100a002014d4f54410000000000000001fe");
    check("its version", "f7850400f0004c", "f7851c00f06d6f74325f3032335f4333302d6d6f74325f3030325f303731b8");
    check("ready?", "f7850400f00345", "f7850400f00450");
    check("a new program: not taken", "f7850400f00973", "f7850400f021ab");
    check("start", "f7850400f00242", "f7850400f07500");
    check("started: the boot loader is gone", "f7850400f0004c", "");
    if (!boards.save) {
        printf("FAILED: \"save\" was not noted\n");
        failed++;
    }
    /* boards from a description, as the machine's rs485-boards=FILE gives them */
    {
        static const char *const lines[] = {
            "# a printer with three drives",
            "boot fd 02 4d4f54410000000000000001 mot2_022_C30-mot2_002_081",
            "boot fd 02 4d4f54420000000000000002 mot2_022_C30-mot2_002_081",
            "boot fd 02 4d4f54430000000000000003 mot2_022_C30-mot2_002_081",
            "drive 81", "drive 82", "drive 83",
            "param 83 0c 0500",
            "",
        };
        unsigned i;

        memset(&boards, 0, sizeof(boards));
        for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
            if (!rs485_describe(&boards, lines[i])) {
                printf("FAILED: description line not taken: %s\n", lines[i]);
                failed++;
            }
        }
        if (rs485_describe(&boards, "param 84 0c 0500") || rs485_describe(&boards, "boot fd 02 4d4f mot") ||
            rs485_describe(&boards, "drive 81") || rs485_describe(&boards, "nonsense 1 2")) {
            printf("FAILED: a wrong description line was taken\n");
            failed++;
        }
        check("described: three motors answer", "f7fd0500a1fdfdce",
              "f7fd1100a102014d4f544100000000000000014b f7fd1100a102014d4f54420000000000000002c9 f7fd1100a102014d4f54430000000000000003b7");
        check("described: the third drive's parameter", "f783050006020c9e", "f7830500060500d1");
        check("described: a parameter not given", "f781050006020c9e", "f781050006000090");
        check("described: no RFID board", "f7fb0500a1fbfba2", "");
        if (!rs485_describe(&boards, "belt 21 100000 120000 100000") || rs485_describe(&boards, "belt 22 5 5 5")) {
            printf("FAILED: the belt module's description\n");
            failed++;
        }
        check("the drive's own number", "f781040012022b", "f7810b00124d4f540000000081cb");
        check("belt module: versions", "f721030000bd", "f72107000000170001a0");
        check("belt module: what it keeps", "f721040002037b", "f7211000020300000000000186a00001d4c0ab");
        check("belt module: the gauge", "f721030006af", "f721070006000186a092");
        check("belt module: move", "f7210800080100000005ae", "f7210800080100000005ae");
        check("belt module: the other address is nobody's", "f722030006af", "");
    }
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}

#endif
