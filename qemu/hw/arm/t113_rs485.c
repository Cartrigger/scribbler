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
 * and by the K2's newer module (the layouts from its struct formats; ~/scribbler-work/src/k2-rs485.md):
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
 * Filament boxes (CFS) on the line are a model of their own, creality_cfs.c: its description
 * lines (box, slot, climate, tube, speed) are taken here too, or come in a file of their own
 * (the machine's cfs=FILE; a feed unit for four filaments - the K3's CFS nano, creality_nano.c -
 * is described in the same file and shares the rest).  The boxes are asked first about every frame; their answers can
 * be late (a box takes seconds over a feed), so the answers wait in the order they are due.
 * The machine's cfs-link=FILE is the file the boxes share with the simulated machine
 * (creality_cfs.h, CfsLink), its cfs-store=FILE a file that keeps how the boxes were left
 * (which filament is in the tool head, what is left on the spools) from one run to the next.
 * While the printer runs, this device's properties cfs-control
 * and cfs-status (QMP: qom-set / qom-get at /chardevs/rs485) are the person at the boxes.
 *
 * The board that reads the tags of a K3's four spools (address 11) is here: "tag" lines in
 * that file, rs485_tags_answer() for its frames, the properties tags-control and tags-status.
 *
 * A unit can also be an emulator of its own that runs the unit's real program (unit_frame.c):
 * the machine's rs485-unit=ID[:ID...] names the character devices (sockets) that are the line
 * to them - t113_rs485_far(); the description then has no line for those units.
 *
 * The machine gives this to its RS-485 UART when no -serial is given for it; a -serial there takes its
 * place (tools/hi/bus485.py on a socket, for experiments).  SCRIBBLER_RS485_DEBUG=1 prints every
 * frame with its direction and the machine's time.  Not in saved states.
 *
 * The same on a CAN bus (the SPARKX i7 has its filament units there and no RS-485 line): the
 * byte stream is the RS-485 one, cut into CAN frames of up to 8 data bytes with nothing added.
 * The printer sends on identifier 3a1; a unit answers on its own (the feed unit - CFS nano -
 * 435, every other 431).  t113_rs485_can() joins this device to the board's CAN controller
 * (t113_can.c) instead of a UART: what the controller sends on 3a1 is put together to frames
 * here (rs485_can_in()), and the answers go back cut up (rs485_can_piece()), an answer's
 * pieces one behind the other a frame time apart - the printer's power-on tool checks an
 * answer when it has seen as many bytes as the length byte says, three short of the whole,
 * and throws it away if the rest is not there (i7-board.md 3.5).  Nothing the printer sent is
 * ever given back to it, and nothing goes into a controller that has no room.  The device
 * keeps its name and properties (/chardevs/rs485: cfs-control, nano-control, trace ...).
 *
 * The frames' logic is in functions that know nothing of QEMU, with a test of their own:
 *   cc -DT113_RS485_TEST -o rs485test t113_rs485.c creality_cfs.c creality_nano.c -lm && ./rs485test
 */
#ifdef T113_RS485_TEST
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "qom/object.h"
#include "system/cpu-timers.h"
#include "t113_rs485.h"
#include "t113_can.h"
#include "bxcan.h"
#endif
#include "t113_motor_params.h"
#include "creality_cfs.h"
#include "creality_nano.h"

#define RS485_FRAME_MAX     (3 + 255)
#define RS485_KEPT_MAX      16          /* bytes of a written parameter that are kept */
#define RS485_REPLIES_MAX   8
#define RS485_BOOT_MAX      12          /* boards with a boot loader */
#define RS485_DRIVES_MAX    6
#define RS485_BELTS_MAX     4
#define RS485_APART         (60 * 1000000ll)    /* ns between the answers of several boards to one question */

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

/*
 * The board that reads the tags of the spools (Creality's "rfd0": four readers, one a spool of
 * the K3's feed unit; channel A..D is the unit's inlet A..D): rs485_tags_answer() has its frames.
 */
typedef struct Rs485Tag {
    bool there;                         /* a spool with a tag is at this reader */
    char text[41];                      /* the tag's 40 characters (creality_cfs.c has the fields) */
    uint32_t total_mm, used_mm;         /* the spool's length, and how much of it the tag says is used */
    uint32_t pending_mm;                /* used length the printer has sent that is not on the tag yet */
    uint8_t seq;                        /* of the printer's last "used" frame, and its length: said twice, counted once */
    uint16_t last;
} Rs485Tag;

typedef struct Rs485Tags {
    bool fitted;                        /* the description has a "tag" line */
    bool off;                           /* its cable is pulled */
    uint8_t mode, current;              /* 0, 1: all readers by turns; 2: only `current`, and it writes */
    Rs485Tag ch[4];
} Rs485Tags;

/* the boards on the line, and what they remember */
typedef struct Rs485Boards {
    int nboot, ndrive, nbelt;
    Rs485Boot boot[RS485_BOOT_MAX];
    Rs485Drive drive[RS485_DRIVES_MAX];
    Rs485Belt belt[RS485_BELTS_MAX];
    uint8_t boot_addr[256];             /* address given to a boot loader -> its number + 1 */
    bool save;                          /* a drive was told to save its parameters */
    Cfs *cfs;                           /* the filament boxes (creality_cfs.c); NULL: none */
    Nano *nano;                         /* a feed unit for four filaments (creality_nano.c); NULL: none */
    Rs485Tags tags;                     /* the board that reads the spools' tags */
} Rs485Boards;

typedef struct Rs485Frame {
    int len;
    int64_t delay;                      /* ns from the end of the question to this answer's first byte */
    uint16_t can_id;                    /* on a CAN bus: the identifier of who says it; 0: RS485_CAN_UNITS */
    bool from_far;                      /* said by the unit at the line's far end (rs485_far_receive()), not by a board here */
    uint8_t data[RS485_FRAME_MAX];
} Rs485Frame;

/* the same frames on a CAN bus: the identifiers */
#define RS485_CAN_HOST      0x3a1       /* the printer's */
#define RS485_CAN_UNITS     0x431       /* a unit's answers (CFS lite, CFS mini) */
#define RS485_CAN_NANO      0x435       /* the feed unit's (CFS nano) */
#define RS485_CAN_GAP       (100 * 1000000ll)   /* ns: a frame begun and not gone on with for so long is forgotten */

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

static bool rs485_tags_describe(Rs485Tags *g, const char *line);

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
 *   box, slot, climate, tube, speed, state, left   filament boxes and what is in them: creality_cfs.c
 *   unit, inlet, path, at            a feed unit for four filaments (CFS nano): creality_nano.c
 *   tag LETTER WHAT [PERCENT]        the board that reads the spools' tags (address 11; its boot
 *                                    loader is a "boot fb 04 ..." line), and what is at its
 *                                    reader A to D: a tag's 40 characters and how much of the
 *                                    spool the tag says is left, or "none"
 *   tagused LETTER MM                ... how much of that spool the tag says is used (as the
 *                                    board was left: written by rs485_tags_save())
 * Empty lines and those beginning with # say nothing.  False when the line is not understood.
 */
static bool rs485_describe(Rs485Boards *b, const char *line)
{
    char word[16], c[64], d[80];
    unsigned x, y;

    if (sscanf(line, "%15s", word) != 1 || word[0] == '#') {
        return true;
    }
    if (!strcmp(word, "box") || !strcmp(word, "slot") || !strcmp(word, "climate") || !strcmp(word, "tube") || !strcmp(word, "selfstart") || !strcmp(word, "speed") ||
        !strcmp(word, "state") || !strcmp(word, "left")) {
        if (!b->cfs) {
            b->cfs = cfs_new();
        }
        return cfs_describe(b->cfs, line);
    }
    if (nano_word(word)) {
        if (!b->nano) {
            b->nano = nano_new();
        }
        return nano_describe(b->nano, line);
    }
    if (!strcmp(word, "tag") || !strcmp(word, "tagused")) {
        return rs485_tags_describe(&b->tags, line);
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
    f->delay = 0;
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
            /*
             * "Sector size".  With a byte below 0x80 the printer's tool sends a new program's
             * length and then no data (its frame length comes out as 0; cfs-nano-firmware.md 3.1):
             * right for a loader that could not take them.  A loader that can (the feed unit's
             * own, firmware/unit-boot) says c1.
             */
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

/* ---- the board that reads the spools' tags ---- */

static bool rs485_tag_text_ok(const char *t)
{
    int i;

    for (i = 0; i < 40; i++) {
        if (t[i] <= ' ' || t[i] > '~' || t[i] == ';' || t[i] == ':') {
            return false;
        }
    }
    return t[40] == 0;
}

/* a tag at a reader: its 40 characters, with so many percent of the spool left */
static bool rs485_tag_put(Rs485Tag *t, const char *text, unsigned percent)
{
    unsigned metres;

    if (strlen(text) != 40 || !rs485_tag_text_ok(text) || percent > 100) {
        return false;
    }
    memset(t, 0, sizeof(*t));
    t->there = true;
    strcpy(t->text, text);
    /* the tag's length field: metres; a kilogram of 1.75 mm PLA where it says none */
    t->total_mm = sscanf(text + 24, "%4u", &metres) == 1 && metres ? metres * 1000 : 330000;
    t->used_mm = (uint64_t)t->total_mm * (100 - percent) / 100;
    return true;
}

static bool rs485_tags_describe(Rs485Tags *g, const char *line)
{
    char word[16], letter[16], what[64];
    unsigned percent = 100, mm;

    if (sscanf(line, "%15s %15s %63s %u", word, letter, what, &percent) < 3 || letter[0] < 'A' || letter[0] > 'D' || letter[1]) {
        return false;
    }
    if (!strcmp(word, "tagused")) {
        Rs485Tag *t = &g->ch[letter[0] - 'A'];

        if (sscanf(what, "%u", &mm) == 1 && t->there && mm <= t->total_mm) {
            t->used_mm = mm;
        }
        return true;                    /* a line that no longer fits says nothing */
    }
    g->fitted = true;
    if (!strcmp(what, "none")) {
        memset(&g->ch[letter[0] - 'A'], 0, sizeof(g->ch[0]));
        return true;
    }
    return rs485_tag_put(&g->ch[letter[0] - 'A'], what, percent);
}

/* what a tag says is left of its spool, percent */
static uint8_t rs485_tag_left(const Rs485Tag *t)
{
    return t->total_mm ? (uint8_t)(((uint64_t)(t->total_mm - t->used_mm) * 100 + t->total_mm / 2) / t->total_mm) : 0;
}

/*
 * What the tag board says (from its program, rfd0_000_014 in the K3's firmware, decompiled;
 * ~/scribbler-work/src/k3-rfid.md).  It takes frames to 11 and to ff whose flag is ff, of no more
 * than 100 data bytes; the answer comes from 11 with the status in the flag's place.  A wrong
 * CRC at 11: status 2.  Its commands - any other gets no answer:
 *   02 MASK       the tags: for each reader in the mask "A:" and the tag's 40 characters, or
 *                 "unknown" where it reads none (it cannot tell an empty holder from a spool
 *                 without a tag), and ";"
 *   03 MASK       how much is left: four bytes, percent; ff for a reader not asked or without a tag
 *   04 MASK MODE  mode 1: idle - all readers by turns (the state's mode byte 0); mode 0: print -
 *                 only the lowest reader of the mask, and what the printer sends with 30 is
 *                 written to its tag (mode byte 2).  No data in the answer.
 *   0a            state: 00 00 00, the mode byte, a bit for each reader with a tag, a bit for each
 *                 whose tag is used up ("scrap": none here)
 *   0f ON         the "pre-load switch": 0 gives mode byte 1, anything else 0.  No data.
 *   14            program and serial number: "014" and zeros, 27 bytes
 *   30 MASK SEQ LENGTH(2)   so many mm more are used (the same SEQ and LENGTH twice count
 *                 once): only in print mode for its reader, else status 3.  Answer: what the tag
 *                 said was used before (4 bytes; ff ff ff ff without a tag), what is waiting to
 *                 be written (2 bytes).  Here it is on the tag as soon as it is answered.
 *   31 [MASK]     forget what was read at these readers (all four without a mask): they are read again
 *   55 N          test: N + 1      5b  the chip's number, 8 bytes (made up here)
 * Not answered: 56 (reset), 5a and 5c (factory).  -1: not this board's frame.
 */
static int rs485_tags_answer(Rs485Tags *g, uint8_t addr, uint8_t flag, uint8_t cmd, const uint8_t *data, int len, bool crc_ok, Rs485Frame *out)
{
    uint8_t reply[4 * 43];
    int n = 0, i, status = 0;

    if (!g->fitted || g->off || (addr != 0x11 && addr != 0xff) || flag != 0xff || len > 100) {
        return -1;
    }
    if (!crc_ok) {
        if (addr != 0x11) {
            return -1;
        }
        rs485_make(&out[0], 0x11, 2, cmd, NULL, 0);
        return 1;
    }
    switch (cmd) {
    case 0x02:
        for (i = 0; i < 4; i++) {
            if ((len ? data[0] : 0x0f) >> i & 1) {
                n += sprintf((char *)reply + n, "%c:%s;", 'A' + i, g->ch[i].there ? g->ch[i].text : "unknown");
            }
        }
        break;
    case 0x03:
        for (i = 0; i < 4; i++) {
            reply[n++] = (len ? data[0] : 0x0f) >> i & 1 && g->ch[i].there ? rs485_tag_left(&g->ch[i]) : 0xff;
        }
        break;
    case 0x04:
        if (len < 2 || data[1] > 1) {
            return 0;
        }
        g->mode = 0;
        g->current = 0;
        for (i = 0; i < 4 && !data[1]; i++) {
            if (data[0] >> i & 1) {
                g->current = i;
                g->mode = 2;
                break;
            }
        }
        break;
    case 0x0a:
        memset(reply, 0, 6);
        reply[3] = g->mode;
        for (i = 0; i < 4; i++) {
            reply[4] |= g->ch[i].there << i;
        }
        n = 6;
        break;
    case 0x0f:
        g->mode = len && data[0] ? 0 : 1;
        break;
    case 0x14:
        memset(reply, 0, 27);
        memcpy(reply, "014", 3);
        n = 27;
        break;
    case 0x30:
        if (len < 4 || g->mode != 2 || data[0] != 1 << g->current) {
            status = 3;
        } else {
            Rs485Tag *t = &g->ch[g->current];
            uint16_t mm = data[2] << 8 | data[3];

            if (t->seq != data[1] || t->last != mm || (!t->seq && !t->last)) {
                t->pending_mm += mm;
                t->seq = data[1];
                t->last = mm;
            }
            rs485_be32(reply, t->there ? t->used_mm : 0xffffffff);
            reply[4] = t->pending_mm >> 8;
            reply[5] = t->pending_mm;
            n = 6;
            if (t->there) {
                /* the board writes it to the tag a moment later */
                t->used_mm = t->used_mm + t->pending_mm > t->total_mm ? t->total_mm : t->used_mm + t->pending_mm;
                t->pending_mm = 0;
            }
        }
        break;
    case 0x31:
        for (i = 0; i < 4; i++) {
            if ((len ? data[0] : 0x0f) >> i & 1) {
                g->ch[i].pending_mm = 0;
                g->ch[i].seq = 0;
                g->ch[i].last = 0;
            }
        }
        break;
    case 0x55:
        reply[n++] = len ? data[0] + 1 : 1;
        break;
    case 0x5b:
        memcpy(reply, "TAGS\0\0\0\1", 8);
        n = 8;
        break;
    default:
        return addr == 0x11 ? 0 : -1;
    }
    rs485_make(&out[0], 0x11, status, cmd, reply, n);
    return 1;
}

/*
 * What a person does at the readers while the printer runs, one word: tag_a=off (the spool at
 * reader A is taken away, or turned so that its tag is not read), =on (back again), tag_a=TEXT or
 * tag_a=TEXT/PERCENT (another spool: its tag's 40 characters, what is left of it); tags=off (the
 * board's cable is pulled), =on.  False: not understood.
 */
static bool rs485_tags_control(Rs485Tags *g, const char *word)
{
    const char *value = strchr(word, '=');
    char text[41];
    unsigned percent = 100;
    Rs485Tag *t;

    if (!g->fitted || !value++ || strncmp(word, "tag", 3)) {
        return false;
    }
    if (!strncmp(word, "tags=", 5)) {
        g->off = !strcmp(value, "off");
        if (g->off) {
            g->mode = 0;                /* without power it forgets */
            g->current = 0;
        }
        return g->off || !strcmp(value, "on");
    }
    if (word[3] != '_' || (word[4] | 0x20) < 'a' || (word[4] | 0x20) > 'd' || word[5] != '=') {
        return false;
    }
    t = &g->ch[(word[4] | 0x20) - 'a'];
    if (!strcmp(value, "off") || !strcmp(value, "none")) {
        t->there = false;
        t->pending_mm = 0;
        return true;
    }
    if (!strcmp(value, "on")) {
        t->there = t->text[0] != 0;
        return t->there;
    }
    return sscanf(value, "%40[^/]/%u", text, &percent) >= 1 && rs485_tag_put(t, text, percent);
}

#define PUT(...) do { if (n < max - 1) { n += snprintf(out + n, max - n, __VA_ARGS__); } if (n > max - 1) { n = max - 1; } } while (0)

/* how the tags stand, as description lines for the next start ("tagused") */
static void rs485_tags_save(const Rs485Tags *g, char *out, int max)
{
    int n = 0, i;

    out[0] = 0;
    for (i = 0; i < 4 && g->fitted; i++) {
        if (g->ch[i].text[0] && g->ch[i].used_mm) {
            PUT("tagused %c %u\n", 'A' + i, g->ch[i].used_mm);
        }
    }
}

/* everything about the tag board at this moment, as JSON */
static void rs485_tags_status(const Rs485Tags *g, char *out, int max)
{
    static const char *const modes[] = { "idle", "idle", "print" };
    int n = 0, i;

    PUT("{\"connected\": %s, \"mode\": \"%s\", \"reader\": %d, \"tags\": [", g->off ? "false" : "true", modes[g->mode % 3], g->mode == 2 ? g->current : -1);
    for (i = 0; i < 4; i++) {
        const Rs485Tag *t = &g->ch[i];

        PUT("%s{\"read\": %s, \"tag\": \"%s\", \"left\": %d, \"used_mm\": %u}", i ? ", " : "", t->there ? "true" : "false", t->text,
            rs485_tag_left(t), t->used_mm);
    }
    PUT("]}");
}
#undef PUT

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

/* the filament boxes' frames, as this line's */
static int rs485_from_boxes(const CfsReply *from, int n, uint16_t can_id, Rs485Frame out[RS485_REPLIES_MAX])
{
    int i;

    for (i = 0; i < n; i++) {
        out[i].len = from[i].len;
        out[i].delay = from[i].delay_ns;
        out[i].can_id = can_id;
        memcpy(out[i].data, from[i].data, from[i].len);
    }
    return n;
}

/*
 * One whole frame from the printer (f7 ... CRC, `len` bytes) at the time `now` (ns): the
 * frames said back, in order, each with its delay (the boot loaders' answers to "who is
 * there" go out apart: the tool keeps one at a time).  A frame with a wrong CRC or too short
 * for a command gets nothing - but from a filament box it is addressed to.
 */
static int rs485_frame_answer(Rs485Boards *b, int64_t now, const uint8_t *f, int len, Rs485Frame out[RS485_REPLIES_MAX])
{
    int n, i;

    if (b->cfs) {
        CfsReply boxes[CFS_REPLIES_MAX];

        n = rs485_from_boxes(boxes, cfs_frame(b->cfs, now, f, len, boxes), 0, out);
        if (n) {
            return n;
        }
    }
    if (b->nano) {
        CfsReply unit[CFS_REPLIES_MAX];

        n = rs485_from_boxes(unit, nano_frame(b->nano, now, f, len, unit), nano_can_id(b->nano), out);
        if (n) {
            return n;
        }
    }
    if (len < 6) {
        return 0;
    }
    if (rs485_crc8(f + 2, len - 3) != f[len - 1]) {
        n = rs485_tags_answer(&b->tags, f[1], f[3], f[4], f + 5, len - 6, false, out);
        return n < 0 ? 0 : n;
    }
    n = rs485_boot_answer(b, f[1], f[4], f + 5, len - 6, out);
    if (n < 0) {
        n = rs485_belt_answer(b, f[1], f[4], f + 5, len - 6, out);
    }
    if (n < 0) {
        n = rs485_tags_answer(&b->tags, f[1], f[3], f[4], f + 5, len - 6, true, out);
    }
    if (n < 0) {
        /* the command is f[4]; the flag f[3] is not looked at */
        n = rs485_drive_answer(b, f[1], f[4], f + 5, len - 6, out);
    }
    for (i = 0; i < n; i++) {
        out[i].delay = i * RS485_APART;
        out[i].can_id = 0;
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

/*
 * On a CAN bus.  From the printer: the data bytes of one CAN frame with identifier `id`, at
 * the time `now`, behind what `buf` has (`*have` bytes of `max`; `*at`: when the last came).
 * Only the printer's identifier is taken; a half frame that was not gone on with for
 * RS485_CAN_GAP is dropped first (the units' own receivers start anew so).
 * rs485_next_frame() then finds the whole frames.  False: not the printer's, nothing taken.
 */
static bool rs485_can_in(uint8_t *buf, int *have, int max, int64_t *at, int64_t now, uint32_t id, const uint8_t *data, int len)
{
    if (id != RS485_CAN_HOST || len <= 0 || len > 8) {
        return false;
    }
    if (*have && (now - *at > RS485_CAN_GAP || *have + len > max)) {
        *have = 0;
    }
    memcpy(buf + *have, data, len);
    *have += len;
    *at = now;
    return true;
}

/* To the printer: the piece of the frame `f` that follows its first `sent` bytes; how many bytes (0: none left). */
static int rs485_can_piece(const Rs485Frame *f, int sent, uint8_t out[8])
{
    int n = f->len - sent;

    if (n <= 0) {
        return 0;
    }
    n = n > 8 ? 8 : n;
    memcpy(out, f->data + sent, n);
    return n;
}

/* how long a CAN frame of so many data bytes is on a bus of 500 kbit/s, ns (47 bits and 8 a byte, a fifth more for stuffing) */
static int64_t rs485_can_time(int len)
{
    return (47 + 8 * len) * 6 / 5 * 2000ll;
}

#ifndef T113_RS485_TEST

#define TYPE_CHARDEV_T113_RS485 "chardev-t113-rs485"
OBJECT_DECLARE_SIMPLE_TYPE(T113Rs485, CHARDEV_T113_RS485)

#define RS485_QUEUE     16
#define RS485_FARS      8                   /* units in emulators of their own on one line */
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
    QEMUTimer *cfs_timer;               /* the filament boxes' motors run by it */
    CfsLink *cfs_link;                  /* what they share with the simulated machine; NULL: nothing */
    char *cfs_store;                    /* the file that keeps how they were left; NULL: none */
    char cfs_stored[512];               /* what is in it */
    struct Rs485Far {                   /* the line goes on to units in emulators of their own (t113_rs485_far()) */
        struct T113Rs485 *line;
        CharFrontend be;
        uint8_t in[2 * RS485_FRAME_MAX];
        int have;
        int64_t at;                     /* when the first of those bytes came */
        bool can;                       /* on a CAN bus: CAN frames as records (bxcan.h) both ways */
        uint8_t rec[BXCAN_RECORD];
        int rec_have;
        uint32_t can_id;                /* the identifier the unit's frame in `in` comes on */
        bool told;                      /* a foreign identifier has been reported */
    } far_units[RS485_FARS];
    int nfar;
    T113Can *can;                       /* not a UART's line but this CAN controller's bus */
    int64_t in_at;                      /* CAN: when the last piece came from the printer */
    int64_t stuck;                      /* CAN: since when the controller has had no room; 0: it has */
};

Chardev *t113_rs485_new(const char *boards_file, bool hi_boards, const char *store);
void t113_rs485_cfs(Chardev *chr, const char *boxes_file, const char *link_file, const char *store_file);
void t113_rs485_can(Chardev *chr, T113Can *can);
void t113_rs485_far(Chardev *chr, Chardev *unit);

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
    fprintf(stderr, "%s %12.6f %c %s%s\n", s->can ? "canf7" : "rs485", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, mark, hex->str, note);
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

/* a whole frame to every unit at the far end but `except` (the one that said it) */
static void rs485_far_write(T113Rs485 *s, struct Rs485Far *except, const uint8_t *f, int len)
{
    int i;

    for (i = 0; i < s->nfar; i++) {
        if (&s->far_units[i] != except && !s->far_units[i].can) {
            qemu_chr_fe_write(&s->far_units[i].be, f, len);
        }
    }
}

/* a CAN frame to every unit at the far end but `except` */
static void rs485_far_can_write(T113Rs485 *s, struct Rs485Far *except, const T113CanFrame *f)
{
    BxCanFrame b = { .id = f->id, .ext = f->extended, .rtr = f->remote, .len = f->len };
    uint8_t rec[BXCAN_RECORD];
    int i;

    memcpy(b.data, f->data, sizeof(b.data));
    bxcan_pack(&b, rec);
    for (i = 0; i < s->nfar; i++) {
        if (&s->far_units[i] != except && s->far_units[i].can) {
            qemu_chr_fe_write(&s->far_units[i].be, rec, sizeof(rec));
        }
    }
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
        if (s->can) {
            /* the next piece, when the controller has room for it; the one after it a frame time later */
            T113CanFrame piece = { .id = f->can_id ? f->can_id : RS485_CAN_UNITS };

            if (t113_can_room(s->can) <= 0) {
                s->stuck = s->stuck ? s->stuck : now;
                if (now - s->stuck > 500 * SCALE_MS) {
                    /* nobody reads (the interface is down, the controller in reset): what waits is lost, as on a bus */
                    rs485_say(s, 'x', f->data, f->len, "  (not taken by the controller: dropped)");
                    s->count = s->sent = 0;
                    s->stuck = 0;
                    return;
                }
                timer_mod(s->timer, now + 100 * SCALE_US);
                return;
            }
            s->stuck = 0;
            if (!s->sent) {
                rs485_say(s, '<', f->data, f->len, f->can_id == RS485_CAN_NANO ? (f->from_far ? "  (435, unit)" : "  (435)")
                                                                               : (f->from_far ? "  (431, unit)" : "  (431)"));
            }
            piece.len = rs485_can_piece(f, s->sent, piece.data);
            t113_can_receive(s->can, &piece);
            if (!f->from_far) {
                rs485_far_can_write(s, NULL, &piece);   /* a bus: the units hear the models' answers (theirs they heard at once) */
            }
            s->sent += piece.len;
            if (s->sent >= f->len) {
                s->sent = 0;
                s->head = (s->head + 1) % RS485_QUEUE;
                s->count--;
            }
            if (s->count) {
                s->out[s->head].due = MAX(s->out[s->head].due, now + rs485_can_time(piece.len));
            }
            continue;
        }
        room = qemu_chr_be_can_write(chr);
        if (room <= 0) {
            /* the UART says when it has read (rs485_accept_input); and in case it does not */
            timer_mod(s->timer, now + SCALE_MS);
            return;
        }
        if (!s->sent) {
            rs485_say(s, '<', f->data, f->len, f->from_far ? "  (unit)" : "");
            if (!f->from_far) {
                rs485_far_write(s, NULL, f->data, f->len);      /* a line: the units hear the other boards */
            }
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

/* answers into the queue, which is kept in the order they are due */
static void rs485_queue(T113Rs485 *s, const Rs485Frame *replies, int n, int64_t now)
{
    int i, k;

    for (i = 0; i < n && s->count < RS485_QUEUE; i++) {
        int64_t due = now + RS485_TURN_NS + replies[i].delay;

        /* behind all that are due no later; never before one that is going out already */
        for (k = s->count; k > (s->sent ? 1 : 0) && s->out[(s->head + k - 1) % RS485_QUEUE].due > due; k--) {
            s->out[(s->head + k) % RS485_QUEUE] = s->out[(s->head + k - 1) % RS485_QUEUE];
        }
        s->out[(s->head + k) % RS485_QUEUE].f = replies[i];
        s->out[(s->head + k) % RS485_QUEUE].due = due;
        s->count++;
    }
    if (s->count) {
        /* never from inside the UART's own write: by the timer */
        timer_mod(s->timer, s->out[s->head].due);
    }
}

/*
 * The filament boxes and the simulated machine: what the machine says goes to the boxes
 * before they are asked or stepped, what the boxes say goes to the machine after.
 */
static void rs485_cfs_before(T113Rs485 *s)
{
    if (s->cfs_link && qatomic_read(&s->cfs_link->machine_seq)) {
        if (s->boards.cfs) {
            cfs_machine(s->boards.cfs, s->cfs_link->e_mm, qatomic_read(&s->cfs_link->cuts));
        }
        if (s->boards.nano) {
            nano_machine(s->boards.nano, s->cfs_link->e_mm, qatomic_read(&s->cfs_link->cuts),
                         qatomic_read(&s->cfs_link->in_head), qatomic_read(&s->cfs_link->gripped));
        }
    }
}

/* how the boxes and the feed unit stand, as lines for the next start; false: something moves */
static bool rs485_cfs_save(T113Rs485 *s, char *text, int max)
{
    int have;

    text[0] = 0;
    if (s->boards.cfs && !cfs_save(s->boards.cfs, text, max)) {
        return false;
    }
    have = strlen(text);
    if (s->boards.nano && !nano_save(s->boards.nano, text + have, max - have)) {
        return false;
    }
    have = strlen(text);
    rs485_tags_save(&s->boards.tags, text + have, max - have);
    return true;
}

static void rs485_cfs_after(T113Rs485 *s, int64_t now)
{
    int64_t wake = s->boards.cfs ? cfs_wake(s->boards.cfs) : -1, unit = s->boards.nano ? nano_wake(s->boards.nano) : -1;

    if (unit >= 0 && (wake < 0 || unit < wake)) {
        wake = unit;
    }
    if (s->cfs_link) {
        if (s->boards.cfs && cfs_boxes(s->boards.cfs) > 0) {
            /* (with no box of the model's - all of them run their own program - the units write it: unit_frame.c) */
            qatomic_set(&s->cfs_link->at_toolhead, cfs_at_toolhead(s->boards.cfs));
        }
        if (s->boards.nano) {
            qatomic_set(&s->cfs_link->loaded, nano_loaded(s->boards.nano));
            if (!s->boards.cfs) {
                qatomic_set(&s->cfs_link->at_toolhead, nano_at_toolhead(s->boards.nano));
            }
        }
        qatomic_set(&s->cfs_link->box_seq, s->cfs_link->box_seq + 1);
    }
    if (wake >= 0 && s->cfs_timer) {
        timer_mod(s->cfs_timer, now + wake);
    }
    if (s->cfs_store) {
        /* how the boxes stand, written down when it has changed and nothing moves */
        char text[sizeof(s->cfs_stored)];

        if (rs485_cfs_save(s, text, sizeof(text)) && strcmp(text, s->cfs_stored)) {
            FILE *f = fopen(s->cfs_store, "w");

            if (f) {
                fputs(text, f);
                fclose(f);
            }
            strcpy(s->cfs_stored, text);
        }
    }
}

static void rs485_cfs_timer(void *opaque)
{
    T113Rs485 *s = opaque;
    CfsReply boxes[CFS_REPLIES_MAX];
    Rs485Frame replies[RS485_REPLIES_MAX];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int n;

    rs485_cfs_before(s);
    if (s->boards.cfs) {
        n = rs485_from_boxes(boxes, cfs_step(s->boards.cfs, now, boxes), 0, replies);
        rs485_queue(s, replies, n, now);
    }
    if (s->boards.nano) {
        n = rs485_from_boxes(boxes, nano_step(s->boards.nano, now, boxes), nano_can_id(s->boards.nano), replies);
        rs485_queue(s, replies, n, now);
    }
    rs485_cfs_after(s, now);
}

/* frames in what has come from the printer so far: each is answered */
static void rs485_frames_in(T113Rs485 *s)
{
    Rs485Frame replies[RS485_REPLIES_MAX];
    int skip, flen, n;

    while ((flen = rs485_next_frame(s->in, s->have, &skip)) > 0 || skip) {
        if (flen) {
            const uint8_t *f = s->in + skip;
            bool good = rs485_crc8(f + 2, flen - 3) == f[flen - 1];

            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

            rs485_say(s, '>', f, flen, good ? "" : "  (bad crc)");
            /*
             * To the units at the far end, the frame in one piece: the printer's UART is given
             * its bytes one by one as the printer's program gets to them, and a millisecond
             * between two of them is to a unit's program the end of a frame (seen: a state
             * question in four hundred unanswered).  A real UART sends without such gaps.
             */
            rs485_far_write(s, NULL, f, flen);
            if (s->boards.cfs || s->boards.nano) {
                rs485_cfs_before(s);
            }
            n = rs485_frame_answer(&s->boards, now, f, flen, replies);
            rs485_queue(s, replies, n, now);
            if (s->boards.cfs || s->boards.nano || s->boards.tags.fitted) {
                rs485_cfs_after(s, now);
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

/* what the printer sends */
static int rs485_write(Chardev *chr, const uint8_t *buf, int len)
{
    T113Rs485 *s = CHARDEV_T113_RS485(chr);
    int at;

    for (at = 0; at < len; at++) {
        if (s->have == sizeof(s->in)) {
            s->have = 0;
        }
        s->in[s->have++] = buf[at];
        rs485_frames_in(s);
    }
    return len;
}

/*
 * The line's far end: units that are not boards in here but emulators of their own - a unit's
 * chip running its real program (unit_frame.c).  Every frame the printer says goes to each of
 * them (rs485_frames_in()), and what the boards in here answer; what one of them says goes to
 * the others at once (it is one line: every unit hears every other, and its program drops what
 * is not addressed to it) and to the printer's UART through the queue of answers, a whole frame
 * at a time (the printer's power-on tool loses a frame that reaches it in pieces), at the time
 * its last byte would have come in at 230400 baud.  Bytes that never become a frame are dropped
 * after 50 ms.  Collisions are not modelled: each frame is queued whole.
 */
#define RS485_BYTE_NS   43403

static int rs485_far_can_receive(void *opaque)
{
    struct Rs485Far *e = opaque;

    return sizeof(e->in) - e->have;
}

static void rs485_far_receive(void *opaque, const uint8_t *buf, int size)
{
    struct Rs485Far *e = opaque;
    T113Rs485 *s = e->line;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int skip, flen;

    if (e->have && now - e->at > 50 * SCALE_MS) {
        e->have = 0;
    }
    if (!e->have) {
        e->at = now;
    }
    memcpy(e->in + e->have, buf, size);
    e->have += size;
    while ((flen = rs485_next_frame(e->in, e->have, &skip)) > 0 || skip) {
        if (flen) {
            Rs485Frame f = { .len = flen, .from_far = true, .delay = (int64_t)flen * RS485_BYTE_NS };

            memcpy(f.data, e->in + skip, flen);
            rs485_far_write(s, e, f.data, flen);
            rs485_queue(s, &f, 1, now - RS485_TURN_NS);
        }
        memmove(e->in, e->in + skip + flen, e->have - skip - flen);
        e->have -= skip + flen;
        e->at = now;
    }
}

/*
 * On a CAN bus the far end's units speak CAN frames (records, bxcan.h).  Each frame goes to the
 * other units at once, as it is.  For the printer, a unit's frames are put together to whole
 * answers (f7 frames, as its pieces on its identifier come) and queued as the models' answers
 * are: handed to the controller back to back, a frame time apart, never into a full one.  Only
 * the units' answer identifiers (431, 435) ever reach the printer: the power-on tool
 * (mcu_util_can) stops listening at the first frame with another (i7-board.md 3.5) - anything
 * else is dropped, said once on standard error.
 */
static int rs485_far_rec_can_receive(void *opaque)
{
    struct Rs485Far *e = opaque;

    return sizeof(e->rec) - e->rec_have;
}

static void rs485_far_rec_receive(void *opaque, const uint8_t *buf, int size)
{
    struct Rs485Far *e = opaque;
    T113Rs485 *s = e->line;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    while (size > 0) {
        int n = MIN(size, (int)sizeof(e->rec) - e->rec_have), skip, flen;
        BxCanFrame b;
        T113CanFrame f;

        memcpy(e->rec + e->rec_have, buf, n);
        e->rec_have += n;
        buf += n;
        size -= n;
        if (e->rec_have < (int)sizeof(e->rec)) {
            break;
        }
        e->rec_have = 0;
        bxcan_unpack(e->rec, &b);
        f.id = b.id;
        f.extended = b.ext;
        f.remote = b.rtr;
        f.len = b.len;
        memcpy(f.data, b.data, sizeof(f.data));
        rs485_far_can_write(s, e, &f);
        if (b.ext || b.rtr || (b.id != RS485_CAN_UNITS && b.id != RS485_CAN_NANO)) {
            if (!e->told) {
                e->told = true;
                warn_report("rs485-unit: a unit sent a CAN frame with identifier %x%s: not given to the printer (only 431 and 435 are)",
                            b.id, b.ext ? " (29 bits)" : "");
            }
            continue;
        }
        if (e->have && (b.id != e->can_id || now - e->at > RS485_CAN_GAP || e->have + b.len > (int)sizeof(e->in))) {
            e->have = 0;
        }
        e->can_id = b.id;
        memcpy(e->in + e->have, b.data, b.len);
        e->have += b.len;
        e->at = now;
        while ((flen = rs485_next_frame(e->in, e->have, &skip)) > 0 || skip) {
            if (flen) {
                Rs485Frame fr = { .len = flen, .from_far = true, .can_id = b.id };

                memcpy(fr.data, e->in + skip, flen);
                rs485_queue(s, &fr, 1, now - RS485_TURN_NS);
            }
            memmove(e->in, e->in + skip + flen, e->have - skip - flen);
            e->have -= skip + flen;
        }
    }
}

/* one more unit at the line's far end (on a CAN bus, t113_rs485_can() first) */
void t113_rs485_far(Chardev *chr, Chardev *unit)
{
    T113Rs485 *s = CHARDEV_T113_RS485(chr);
    struct Rs485Far *e;

    if (s->nfar == RS485_FARS) {
        error_report("rs485-unit: at most %d units", RS485_FARS);
        exit(1);
    }
    e = &s->far_units[s->nfar++];
    e->line = s;
    e->can = s->can != NULL;
    qemu_chr_fe_init(&e->be, unit, &error_fatal);
    if (e->can) {
        qemu_chr_fe_set_handlers(&e->be, rs485_far_rec_can_receive, rs485_far_rec_receive, NULL, NULL, e, NULL, true);
    } else {
        qemu_chr_fe_set_handlers(&e->be, rs485_far_can_receive, rs485_far_receive, NULL, NULL, e, NULL, true);
    }
}

/* what the printer's CAN controller has put on the bus: a frame at a time */
static void rs485_can_sent(void *opaque, const T113CanFrame *f)
{
    T113Rs485 *s = opaque;

    rs485_far_can_write(s, NULL, f);            /* the units at the far end hear everything on the bus */
    if (!f->extended && !f->remote &&
        rs485_can_in(s->in, &s->have, sizeof(s->in), &s->in_at, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), f->id, f->data, f->len)) {
        rs485_frames_in(s);
    }
}

static void rs485_finalize(Object *obj)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);

    if (s->timer) {
        timer_free(s->timer);
    }
    if (s->cfs_timer) {
        timer_free(s->cfs_timer);
    }
    g_free(s->store);
    g_free(s->cfs_store);
}

/* the person at the filament boxes: words as cfs_control() takes them, with spaces between */
static void rs485_set_cfs_control(Object *obj, const char *value, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    if (!s->boards.cfs || !s->cfs_timer) {
        error_setg(errp, "cfs-control: this printer has no filament box");
        return;
    }
    for (i = 0; words[i]; i++) {
        if (*words[i] && !cfs_control(s->boards.cfs, now, words[i])) {
            error_setg(errp, "cfs-control: \"%s\" is not something that can be done to a filament box", words[i]);
            return;
        }
    }
    timer_mod(s->cfs_timer, now);
}

static char *rs485_get_cfs_status(Object *obj, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    char *out;

    if (!s->boards.cfs) {
        return g_strdup("null");
    }
    out = g_malloc(4096);
    cfs_status(s->boards.cfs, out, 4096);
    return out;
}

/* the person at the feed unit: words as nano_control() takes them */
static void rs485_set_nano_control(Object *obj, const char *value, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int i;

    if (!s->boards.nano || !s->cfs_timer) {
        error_setg(errp, "nano-control: this printer has no feed unit");
        return;
    }
    for (i = 0; words[i]; i++) {
        if (*words[i] && !nano_control(s->boards.nano, now, words[i])) {
            error_setg(errp, "nano-control: \"%s\" is not something that can be done to a feed unit", words[i]);
            return;
        }
    }
    timer_mod(s->cfs_timer, now);
}

static char *rs485_get_nano_status(Object *obj, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    char *out;

    if (!s->boards.nano) {
        return g_strdup("null");
    }
    out = g_malloc(2048);
    nano_status(s->boards.nano, out, 2048);
    return out;
}

/* the person at the tag readers: words as rs485_tags_control() takes them */
static void rs485_set_tags_control(Object *obj, const char *value, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    g_auto(GStrv) words = g_strsplit(value, " ", -1);
    int i;

    if (!s->boards.tags.fitted) {
        error_setg(errp, "tags-control: this printer has no board that reads spools' tags");
        return;
    }
    for (i = 0; words[i]; i++) {
        if (*words[i] && !rs485_tags_control(&s->boards.tags, words[i])) {
            error_setg(errp, "tags-control: \"%s\" is not something that can be done at the tag readers", words[i]);
            return;
        }
    }
    rs485_cfs_after(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static char *rs485_get_tags_status(Object *obj, Error **errp)
{
    T113Rs485 *s = CHARDEV_T113_RS485(obj);
    char *out;

    if (!s->boards.tags.fitted) {
        return g_strdup("null");
    }
    out = g_malloc(1024);
    rs485_tags_status(&s->boards.tags, out, 1024);
    return out;
}

/* the frames printed (as SCRIBBLER_RS485_DEBUG does from the start): "on" or "off", while the printer runs */
static void rs485_set_trace(Object *obj, const char *value, Error **errp)
{
    CHARDEV_T113_RS485(obj)->debug = !strcmp(value, "on");
}

static void rs485_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = rs485_write;
    cc->chr_accept_input = rs485_accept_input;
    object_class_property_add_str(oc, "cfs-control", NULL, rs485_set_cfs_control);
    object_class_property_add_str(oc, "cfs-status", rs485_get_cfs_status, NULL);
    object_class_property_add_str(oc, "trace", NULL, rs485_set_trace);
    object_class_property_add_str(oc, "nano-control", NULL, rs485_set_nano_control);
    object_class_property_add_str(oc, "nano-status", rs485_get_nano_status, NULL);
    object_class_property_add_str(oc, "tags-control", NULL, rs485_set_tags_control);
    object_class_property_add_str(oc, "tags-status", rs485_get_tags_status, NULL);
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
Chardev *t113_rs485_new_named(const char *id, const char *boards_file, bool hi_boards, const char *store);

Chardev *t113_rs485_new(const char *boards_file, bool hi_boards, const char *store)
{
    return t113_rs485_new_named("rs485", boards_file, hi_boards, store);
}

/* ... by another name: a second line of a machine (a USB adapter's, usb_adapter.c: "<id>-bus") */
Chardev *t113_rs485_new_named(const char *id, const char *boards_file, bool hi_boards, const char *store)
{
    Chardev *chr = qemu_chardev_new(id, TYPE_CHARDEV_T113_RS485, NULL, NULL, &error_fatal);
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

    s->debug = scribbler_getenv("RS485_DEBUG") != NULL;
    s->store = store && *store ? g_strdup(store) : NULL;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rs485_timer, s);
    rs485_store_read(s);
    return chr;
}

/*
 * Filament boxes on that line: those `boxes_file` describes (creality_cfs.c has the lines),
 * besides any the boards' description had; the file they share with the simulated machine;
 * the file that keeps how they were left.  Each may be NULL or empty.
 */
void t113_rs485_cfs(Chardev *chr, const char *boxes_file, const char *link_file, const char *store_file)
{
    T113Rs485 *s = CHARDEV_T113_RS485(chr);

    if (boxes_file && *boxes_file) {
        FILE *f = fopen(boxes_file, "r");
        char line[256];
        int number = 0;

        if (!f) {
            error_report("cfs: cannot read %s", boxes_file);
            exit(1);
        }
        while (fgets(line, sizeof(line), f)) {
            number++;
            /* a box's line, or the feed unit's: rs485_describe() knows which */
            if (!rs485_describe(&s->boards, line)) {
                error_report("cfs: %s, line %d: not understood: %s", boxes_file, number, g_strchomp(line));
                exit(1);
            }
        }
        fclose(f);
    }
    if (!s->boards.cfs && !s->boards.nano && !s->boards.tags.fitted) {
        return;
    }
    if (store_file && *store_file) {
        FILE *f = fopen(store_file, "r");
        char line[256];

        /* as they were left: lines that no longer fit the boxes say nothing */
        while (f && fgets(line, sizeof(line), f)) {
            if (s->boards.cfs && (!strncmp(line, "state ", 6) || !strncmp(line, "left ", 5))) {
                cfs_describe(s->boards.cfs, line);
            } else if (s->boards.nano && !strncmp(line, "at ", 3)) {
                nano_describe(s->boards.nano, line);
            } else if (s->boards.tags.fitted && !strncmp(line, "tagused ", 8)) {
                rs485_tags_describe(&s->boards.tags, line);
            }
        }
        if (f) {
            fclose(f);
        }
        s->cfs_store = g_strdup(store_file);
        rs485_cfs_save(s, s->cfs_stored, sizeof(s->cfs_stored));
    }
    if (!s->boards.cfs && !s->boards.nano) {
        return;                         /* the tag board alone: no motors, nothing shared with the machine */
    }
    s->cfs_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rs485_cfs_timer, s);
    if (s->boards.cfs && cfs_wake(s->boards.cfs) >= 0) {
        /* boxes whose program starts by itself (creality_cfs.c "selfstart"): the time runs from power-on */
        timer_mod(s->cfs_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + cfs_wake(s->boards.cfs));
    }
    if (link_file && *link_file) {
        s->cfs_link = cpu_clock_share_file(link_file, sizeof(CfsLink));
        if (!s->cfs_link) {
            error_report("cfs-link: cannot share %s", link_file);
            exit(1);
        }
    }
}

/*
 * Not a UART's line but the bus of this CAN controller (head comment): what the controller
 * sends comes here, the units' answers go into its receive queue.
 */
void t113_rs485_can(Chardev *chr, T113Can *can)
{
    T113Rs485 *s = CHARDEV_T113_RS485(chr);

    s->can = can;
    t113_can_listen(can, rs485_can_sent, s);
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
            n = rs485_frame_answer(&l->boards, 0, l->in + skip, flen, replies);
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
static int64_t test_now;            /* the time of the frames sent, ns */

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
    n = flen ? rs485_frame_answer(&boards, test_now, in + skip, flen, out) : 0;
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

/* time passes (ms): the frames the filament boxes send by themselves, joined by a blank, must be `want` */
static void later(const char *what, int ms, const char *want)
{
    CfsReply out[CFS_REPLIES_MAX];
    char got[CFS_REPLIES_MAX * (2 * CFS_FRAME_MAX + 1) + 1] = "";
    int n, i, k;

    test_now += ms * 1000000ll;
    n = cfs_step(boards.cfs, test_now, out);
    for (i = 0; i < n; i++) {
        if (i) {
            strcat(got, " ");
        }
        for (k = 0; k < out[i].len; k++) {
            sprintf(got + strlen(got), "%02x", out[i].data[k]);
        }
    }
    if (strcmp(got, want)) {
        printf("FAILED %s: after %d ms %s, expected %s\n", what, ms, *got ? got : "(nothing)", *want ? want : "(nothing)");
        failed++;
    } else {
        printf("ok     %s: after %d ms %s\n", what, ms, *got ? got : "(nothing)");
    }
}

/* the printer sends `request`: one answer, with this status and so many bytes of data */
static void status(const char *what, const char *request, int want, int data)
{
    uint8_t in[RS485_FRAME_MAX];
    Rs485Frame out[RS485_REPLIES_MAX];
    int len = unhex(request, in), n = rs485_frame_answer(&boards, test_now, in, len, out);

    if (n != 1 || out[0].data[3] != want || out[0].len != 6 + data) {
        printf("FAILED %s: %d answers, status %02x, %d bytes; expected status %02x, %d bytes\n", what, n, n ? out[0].data[3] : 0,
               n ? out[0].len - 6 : 0, want, data);
        failed++;
    } else {
        printf("ok     %s: status %02x\n", what, want);
    }
}

/* the measuring wheel's number must be between */
static void wheel(const char *what, double low, double high)
{
    static const uint8_t ask[] = { 0xf7, 0x01, 0x04, 0xff, 0x0e, 0x01, 0xa2 };
    Rs485Frame out[RS485_REPLIES_MAX];
    int n = rs485_frame_answer(&boards, test_now, ask, sizeof(ask), out);
    uint32_t u = n == 1 && out[0].len == 10 ? (uint32_t)out[0].data[5] << 24 | out[0].data[6] << 16 | out[0].data[7] << 8 | out[0].data[8] : 0;
    float v;

    memcpy(&v, &u, 4);
    if (n != 1 || out[0].len != 10 || v < low || v > high) {
        printf("FAILED %s: %g, expected %g to %g\n", what, v, low, high);
        failed++;
    } else {
        printf("ok     %s: %g\n", what, v);
    }
}

/* ---- the feed unit (creality_nano.c) ---- */

static uint8_t unit_reply[CFS_REPLIES_MAX][CFS_FRAME_MAX];
static int unit_replies;

/* the printer sends this command with this data to the unit's address `to`; how many answers (kept in unit_reply) */
static int unit_send(uint8_t to, uint8_t cmd, const char *data_hex)
{
    uint8_t f[RS485_FRAME_MAX] = { 0xf7, to, 0, 0xff, cmd };
    Rs485Frame out[RS485_REPLIES_MAX];
    int len = unhex(data_hex, f + 5), i;

    f[2] = len + 3;
    f[5 + len] = rs485_crc8(f + 2, len + 3);
    unit_replies = rs485_frame_answer(&boards, test_now, f, len + 6, out);
    for (i = 0; i < unit_replies; i++) {
        memcpy(unit_reply[i], out[i].data, out[i].len);
    }
    return unit_replies;
}

/* ... and it must answer once, from `from`, with this status and this data (NULL: any; "*N": N bytes of any) */
static void unit(const char *what, uint8_t to, uint8_t cmd, const char *data_hex, uint8_t from, int want, const char *want_hex)
{
    char got[2 * CFS_FRAME_MAX + 1] = "";
    const uint8_t *r = unit_reply[0];
    int n = unit_send(to, cmd, data_hex), k;
    bool ok;

    for (k = 5; n == 1 && k < 2 + r[2]; k++) {
        sprintf(got + strlen(got), "%02x", r[k]);
    }
    ok = n == 1 && r[1] == from && r[3] == want && r[4] == cmd && rs485_crc8(r + 2, r[2]) == r[2 + r[2]] &&
         (!want_hex || (want_hex[0] == '*' ? r[2] - 3 == atoi(want_hex + 1) : !strcmp(got, want_hex)));
    if (!ok) {
        printf("FAILED %s: %d answers, from %02x status %02x data %s; expected from %02x status %02x data %s\n", what, n, n ? r[1] : 0,
               n ? r[3] : 0, got, from, want, want_hex ? want_hex : "(any)");
        failed++;
    } else {
        printf("ok     %s: status %02x %s\n", what, want, got);
    }
}

static void unit_silent(const char *what, uint8_t to, uint8_t cmd, const char *data_hex)
{
    int n = unit_send(to, cmd, data_hex);

    printf(n ? "FAILED %s: %d answers, expected none\n" : "ok     %s: nothing\n", what, n);
    failed += n != 0;
}

/* time passes (ms), the extruder turning `e` mm in it: the answer the unit then sends by itself (cmd 0: none), with this status */
static double unit_e;
static uint32_t unit_cuts;
static int unit_head = -1;

static void unit_later(const char *what, int ms, double e, uint8_t cmd, int want)
{
    CfsReply out[CFS_REPLIES_MAX];
    int n = 0, got = 0, i, last = -1, status = -1;

    for (i = 0; i < ms / 10; i++) {
        test_now += 10 * 1000000ll;
        unit_e += e / (ms / 10);
        nano_machine(boards.nano, unit_e, unit_cuts, unit_head, unit_head >= 0);
        n = nano_step(boards.nano, test_now, out);
        if (n) {
            got += n;
            last = out[n - 1].data[4];
            status = out[n - 1].data[3];
        }
    }
    if (cmd ? got != 1 || last != cmd || status != want : got != 0) {
        printf("FAILED %s: after %d ms %d answers, the last to %02x with status %02x; expected %02x with status %02x\n", what, ms, got, last, status, cmd, want);
        failed++;
    } else {
        printf("ok     %s: after %d ms %s\n", what, ms, cmd ? "answered" : "(nothing)");
    }
}

/* a channel's odometer, by the state answer */
static double unit_wheel(int ch)
{
    const uint8_t *p = unit_reply[0] + 5 + 13 + 4 * ch;
    uint32_t u;
    float v;

    if (unit_send(0x35, 0x0a, "") != 1 || unit_reply[0][2] != 33) {
        return -1e9;
    }
    u = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
    memcpy(&v, &u, 4);
    return v;
}

static void unit_expect(const char *what, bool ok)
{
    printf(ok ? "ok     %s\n" : "FAILED %s\n", what);
    failed += !ok;
}

static void unit_tests(void)
{
    static const char *const lines[] = {
        "unit 4e414e4f0000000000000001 cfs4_300_G31-cfs4_326_000",
        "inlet A spool", "inlet B spool", "inlet C spool", "inlet D none", "path 700",
    };
    char text[512], json[2048];
    double w;
    int i;

    memset(&boards, 0, sizeof(boards));
    unit_expect("unit: a line before the unit is not understood", !rs485_describe(&boards, "nothing") && !nano_there(boards.nano));
    for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        if (!rs485_describe(&boards, lines[i])) {
            printf("FAILED: description line: %s\n", lines[i]);
            failed++;
        }
    }
    unit_expect("unit: bad lines", !rs485_describe(&boards, "inlet E spool") && !rs485_describe(&boards, "inlet A wood") && !rs485_describe(&boards, "path 5") &&
                !rs485_describe(&boards, "unit 4e41 cfs4_300_G31-cfs4_326_000"));
    /* at power-on: the boot loader, found by the printer's tool on the class fa */
    unit_silent("unit, boot loader: no program's command", 0x35, 0x0a, "");
    unit_silent("unit, boot loader: the reset frame of the start-up script", 0xeb, 0x56, "");
    check("unit, boot loader: who is there", "f7fa0500a1fafab0", "f7fa1100a108014e414e4f00000000000000013d");
    check("unit, boot loader: address 35", "f7fa1000a0354e414e4f00000000000000014a", "f7351100a008014e414e4f000000000000000188");
    unit("unit, boot loader: version", 0x35, 0xf0, "00", 0x35, 0, "636673345f3330305f4733312d636673345f3332365f303030");
    unit("unit, boot loader: sector size", 0x35, 0xf0, "03", 0x35, 0, "04");
    unit("unit, boot loader: start", 0x35, 0xf0, "02", 0x35, 0, "75");
    unit_silent("unit: the boot loader is gone", 0x35, 0xf0, "00");
    /* the program: what the printer asks when it first sees the unit */
    /* a unit that never ran: its three filaments are put in 5 s after the printer first asks (later starts: nothing, see the end) */
    unit("unit: state: nothing at the inlets yet", 0x35, 0x0a, "", 0x35, 0, "*30");
    unit_later("unit: the filaments are put in", 5100, 0, 0, 0);
    check("unit: state: three filaments put in", "f73503ff0a5c", "f73507300a0101010003");
    unit("unit: state: 30 bytes, idle, the cam at home", 0x35, 0x0a, "", 0x35, 0, "000000000000000000000000000000000000000000000000000000000006");
    /* board 300's program says it is kind 12 (Klipper: "CFS-Nano-Pro"); board 200's says 8 */
    check("unit: version (a2 at its address)", "f73503ffa20d", "f7351100a20c004e414e4f0000000000000001ec");
    unit_silent("unit: a2 to all: not answered", 0xff, 0xa2, "");
    unit("unit: program and serial number", 0x35, 0x14, "", 0x35, 0, "333236ffffffffffffffffffffffffffffffffffffff");
    unit("unit: channel order", 0x35, 0x22, "0000", 0x35, 0, "00");
    check("unit: pre-load lengths 580 / 95", "f73507ff200244005f43", "f7350300205d");
    check("unit: ... read back", "f73503ff218d", "f7350700210244005f8e");
    unit("unit: the inlets", 0x35, 0x08, "00", 0x35, 0, "0700000000");
    unit("unit: the buffers", 0x35, 0x05, "", 0x35, 0, "00000000");
    unit("unit: tags: it has no reader", 0x35, 0x02, "0f", 0x35, 0, "413a756e6b6e6f776e3b423a756e6b6e6f776e3b433a756e6b6e6f776e3b443a6e6f6e653b");
    unit("unit: what is left: not known", 0x35, 0x03, "0f", 0x35, 0, "ffffffff");
    unit("unit: test", 0x35, 0x55, "07", 0x35, 0, "08");
    unit("unit: too short a command", 0x35, 0x04, "01", 0x35, 1, "");
    unit_silent("unit: a command it does not know", 0x35, 0x15, "");
    unit_silent("unit: another address", 0x36, 0x0a, "");
    check("unit: a wrong CRC at its address", "f73503ff0a5d", "f73503020aa1");
    unit_send(0xfa, 0xa1, "fafa");
    unit_expect("unit: \"who is there\" for fa..fa: answered from fa, kind 12, program", unit_replies == 1 && unit_reply[0][1] == 0xfa && unit_reply[0][5] == 12 && unit_reply[0][6] == 0);
    unit_silent("unit: \"who is there\" for 35..35", 0xff, 0xa1, "3535");
    /* by itself (a unit that never ran: its filaments are put in now): each is fed 40 + 580 mm into its tube, one after another */
    unit("unit: mode: pre-loading", 0x35, 0x0c, "", 0x35, 0, NULL);
    unit_later("unit: pre-loading", 3000, 0, 0, 0);
    unit("unit: mode idle refused while it pre-loads", 0x35, 0x04, "0001", 0x35, 3, "01");
    unit_later("unit: pre-loading", 85000, 0, 0, 0);
    check("unit: state: three pre-loaded", "f73503ff0a5c", "f73507300a03030300d3");
    unit("unit: mode: idle", 0x35, 0x0c, "", 0x35, 0, "00");
    unit_expect("unit: no filament at the head's switch", nano_loaded(boards.nano) == 0);
    /* load A: its hot end (0) is in the head */
    unit_head = 0;
    unit_send(0x35, 0x04, "0001");
    unit_expect("unit: mode idle: answered when the cam has turned", unit_replies == 0);
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    unit("unit: wheel direction A", 0x35, 0x17, "0100", 0x35, 0, "");
    unit("unit: wheels to zero", 0x35, 0x0e, "0f00", 0x35, 0, "");
    unit("unit: feed A, stage 0: at once", 0x35, 0x10, "010000", 0x35, 0, "");
    unit("unit: feed B while A feeds: refused", 0x35, 0x10, "020000", 0x35, 3, "03");
    unit_later("unit: A on its way", 3000, 0, 0, 0);
    unit_expect("unit: not yet at the switch", nano_loaded(boards.nano) == 0);
    unit_later("unit: A on its way", 900, 0, 0, 0);
    unit_expect("unit: A at the head's switch", nano_loaded(boards.nano) == 1);
    unit("unit: feed, stage 1: the wheel, no error", 0x35, 0x10, "010100", 0x35, 0, "*4");
    unit("unit: feed, stage 2: stop", 0x35, 0x10, "010200", 0x35, 0, "");
    unit_later("unit: stopped", 300, 0, 0, 0);
    w = unit_wheel(0);
    unit_expect("unit: A's wheel shows the way to the switch", w > 83 && w < 96);
    unit_silent("unit: feed 15 mm slowly: answered at its end", 0x35, 0x10, "01050f");
    unit_later("unit: ... while the extruder turns 18 mm", 6000, 18, 0x10, 0);
    unit_expect("unit: A's wheel went on by more than 12", unit_wheel(0) - w > 12);
    w = unit_wheel(0);
    unit_silent("unit: let go of A", 0x35, 0x11, "0102");
    unit_later("unit: ... the cam", 1900, 0, 0x11, 0);
    unit_later("unit: the extruder alone, 10 mm", 1000, 10, 0, 0);
    /* (the wheel counts in edges of 2.33 mm) */
    unit_expect("unit: A's wheel follows the extruder", unit_wheel(0) - w > 7.6 && unit_wheel(0) - w < 12.4);
    unit_silent("unit: mode print, A", 0x35, 0x04, "0100");
    unit_later("unit: ... the cam", 2700, 0, 0x04, 0);
    unit("unit: state: printing, the cam on A's place (board 300 keeps A's buffer full)", 0x35, 0x0a, "", 0x35, 0, NULL);
    unit_expect("unit: ... mode 2, cam mask 0e", unit_reply[0][5 + 3] == 2 && unit_reply[0][5 + 29] == 0x0e);
    unit("unit: ... A's buffer reads full", 0x35, 0x05, "", 0x35, 0, "01000000");
    w = unit_wheel(0);
    unit_later("unit: printing 200 mm", 5000, 200, 0, 0);
    unit_expect("unit: A's wheel shows 200 more", unit_wheel(0) - w > 197.6 && unit_wheel(0) - w < 202.4);
    /* a nozzle change: B's hot end in the head; B is not loaded */
    unit_head = -1;
    unit_later("unit: the head is empty", 100, 0, 0, 0);
    unit_head = 1;
    unit_silent("unit: mode idle", 0x35, 0x04, "0001");
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    unit_silent("unit: mode print, B", 0x35, 0x04, "0200");
    unit_later("unit: ... the cam", 2700, 0, 0x04, 0);
    w = unit_wheel(0) + unit_wheel(1);
    unit_later("unit: the extruder turns with B's hot end, which has no filament in its gears", 500, 20, 0, 0);
    unit_expect("unit: no wheel turns; A stays loaded, B is not", unit_wheel(0) + unit_wheel(1) == w && nano_loaded(boards.nano) == 1);
    /* B runs out while "printing" from it */
    unit_expect("unit: controls", nano_control(boards.nano, test_now, "nano_b=empty") && !nano_control(boards.nano, test_now, "nano_e=out") &&
                !nano_control(boards.nano, test_now, "nano_a=up") && !nano_control(boards.nano, test_now, "cfs1a=out"));
    unit("unit: state: ran out while printing", 0x35, 0x0a, "", 0x35, 0x50, "*30");
    unit_silent("unit: mode idle", 0x35, 0x04, "0001");
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    check("unit: state: B was taken out", "f73503ff0a5c", "f73507300a00020000bd");
    /* unload A: cut, the extruder lets go, the unit pulls back */
    unit_head = 0;
    unit_cuts = 1;
    unit_later("unit: the cutter cuts A", 100, 0, 0, 0);
    unit_silent("unit: let go of A", 0x35, 0x11, "0102");
    unit_later("unit: ... the cam", 1900, 0, 0x11, 0);
    unit_later("unit: the extruder back 18 mm", 1200, -18, 0, 0);
    unit_silent("unit: grip A", 0x35, 0x11, "0100");
    unit_later("unit: ... the cam", 1900, 0, 0x11, 0);
    w = unit_wheel(0);
    unit_silent("unit: back 14 mm", 0x35, 0x11, "010e");
    unit_later("unit: ... while the extruder turns back", 1000, -30, 0x11, 0);
    unit_expect("unit: A's wheel went back by 14; nothing at the head's switch", w - unit_wheel(0) > 11.6 && w - unit_wheel(0) < 16.4 && nano_loaded(boards.nano) == 0);
    unit_silent("unit: back 100 mm", 0x35, 0x11, "0164");
    unit_later("unit: ...", 3500, 0, 0x11, 0);
    unit_expect("unit: A's wheel went back by 114", w - unit_wheel(0) > 111.6 && w - unit_wheel(0) < 116.4);
    unit_silent("unit: let go of A", 0x35, 0x11, "0102");
    unit_later("unit: ... the cam", 1900, 0, 0x11, 0);
    /* a filament stuck in the unit: the feed ends with error 9 */
    nano_control(boards.nano, test_now, "nano_c=jam");
    unit("unit: feed C, stage 0", 0x35, 0x10, "040000", 0x35, 0, "");
    unit_later("unit: C does not move", 2500, 0, 0, 0);
    unit("unit: feed, stage 1: error 9", 0x35, 0x10, "040100", 0x35, 9, "*4");
    unit("unit: state: error 9, mode 4", 0x35, 0x0a, "", 0x35, 9, "*30");
    unit_silent("unit: mode idle clears it", 0x35, 0x04, "0001");
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    unit("unit: state: no error", 0x35, 0x0a, "", 0x35, 0, "*30");
    /* how it stands, for the next start */
    nano_status(boards.nano, json, sizeof(json));
    unit_expect("unit: how it stands", nano_save(boards.nano, text, sizeof(text)) && strstr(text, "at A 5") && strstr(text, "at D 0\n") &&
                strstr(json, "\"mode\": \"idle\"") && rs485_describe(&boards, "at A 712"));
    unit_expect("unit: ... taken again: A at the switch", nano_loaded(boards.nano) == 1);
    /*
     * A filament pulled out and pushed in again: pre-loaded, 620 mm into its tube, short of
     * the head's switch.
     */
    unit_head = 1;
    nano_control(boards.nano, test_now, "nano_b=out");
    unit_later("unit: B out", 3000, 0, 0, 0);
    nano_control(boards.nano, test_now, "nano_b=in");
    unit("unit: state: B was taken out and put in", 0x35, 0x0a, "", 0x35, 0x30, NULL);
    unit_later("unit: B is pre-loaded with its hot end in the head", 30000, 0, 0, 0);
    unit("unit: state: B pre-loaded", 0x35, 0x0a, "", 0x35, 0x30, "00030000");
    nano_status(boards.nano, json, sizeof(json));
    unit_expect("unit: ... and stands 620 mm in, not in the head's switch",
                !(nano_loaded(boards.nano) & 2) && strstr(json, "{\"spool\": true, \"tip\": 620.0"));
    /*
     * Printing from A (its filament stands at the gears of its hot end, which is in the head),
     * and what can go wrong with it.  Stuck in the unit: the extruder's gears slip, the wheel
     * stands whichever way they turn, the buffer runs empty and the refill fails - error 52.
     */
    unit_head = 0;
    unit_send(0x35, 0x0a, "");
    unit_silent("unit: mode print, A", 0x35, 0x04, "0100");
    unit_later("unit: ... the cam", 2700, 0, 0x04, 0);
    w = unit_wheel(0);
    unit_later("unit: printing 100 mm", 2000, 100, 0, 0);
    unit_expect("unit: A's wheel shows 100 more", unit_wheel(0) - w > 97.6 && unit_wheel(0) - w < 102.4);
    w = unit_wheel(0);
    unit_expect("unit: A sticks in the unit", nano_control(boards.nano, test_now, "nano_a=jam"));
    unit_later("unit: the extruder turns 10 mm", 1000, 10, 0, 0);
    unit("unit: the buffers: A's still full", 0x35, 0x05, "", 0x35, 0, "01000000");
    unit_later("unit: ... and takes 3 mm back", 300, -3, 0, 0);
    unit_expect("unit: A's wheel has not moved, either way", unit_wheel(0) == w);
    unit_later("unit: the extruder turns 15 mm more", 1000, 15, 0, 0);
    unit("unit: A's buffer is empty", 0x35, 0x05, "", 0x35, 0, "02000000");
    unit("unit: ... in the inlets' answer too", 0x35, 0x08, "", 0x35, 0, "0702000000");
    unit("unit: state: no error yet", 0x35, 0x0a, "", 0x35, 0, "*30");
    unit_later("unit: the refill stalls, twice", 7000, 10, 0, 0);
    unit("unit: state: error 52", 0x35, 0x0a, "", 0x35, 0x52, "*30");
    unit_expect("unit: ... mode 4, the wheel where it was", unit_reply[0][5 + 3] == 4 && unit_wheel(0) == w);
    unit("unit: mode print refused in the error", 0x35, 0x04, "0100", 0x35, 3, "04");
    unit_expect("unit: A comes free", nano_control(boards.nano, test_now, "nano_a=ok"));
    unit_silent("unit: mode idle clears it", 0x35, 0x04, "0001");
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    unit("unit: the buffers: as before", 0x35, 0x05, "", 0x35, 0, "01000000");
    /* stuck beyond the unit (a blocked hot end): the wheel stands, the unit finds nothing wrong */
    unit_silent("unit: mode print, A", 0x35, 0x04, "0100");
    unit_later("unit: ... the cam", 2700, 0, 0x04, 0);
    unit_expect("unit: A's hot end is blocked", nano_control(boards.nano, test_now, "nano_a=clog"));
    unit_later("unit: the extruder turns 60 mm", 9000, 60, 0, 0);
    unit("unit: state: no error", 0x35, 0x0a, "", 0x35, 0, "*30");
    unit("unit: the buffers: nothing wrong", 0x35, 0x05, "", 0x35, 0, "01000000");
    unit_expect("unit: A's wheel has not moved", unit_wheel(0) == w && nano_control(boards.nano, test_now, "nano_a=ok"));
    /*
     * A's spool runs out while it is printed from: error 50 at once.  What is ahead of the
     * spool's end goes on with the extruder; the wheel counts until the end has passed it,
     * the head's switch opens when the end has passed the switch, and the gears lose it.
     */
    unit_later("unit: printing 20 mm", 1000, 20, 0, 0);
    w = unit_wheel(0);
    unit_expect("unit: A's spool ends", nano_control(boards.nano, test_now, "nano_a=empty"));
    unit("unit: state: ran out while printing", 0x35, 0x0a, "", 0x35, 0x50, "*30");
    unit_later("unit: printing 20 mm", 1000, 20, 0, 0);
    unit_expect("unit: the wheel still counts", unit_wheel(0) - w > 17.6 && unit_wheel(0) - w < 22.4);
    unit_later("unit: printing 100 mm", 2000, 100, 0, 0);
    unit_expect("unit: ... until the end has passed it, 30 mm in", unit_wheel(0) - w > 27.6 && unit_wheel(0) - w < 32.4);
    unit_later("unit: printing 570 mm", 12000, 570, 0, 0);
    unit_expect("unit: the end is 10 mm short of the head's switch: filament there", nano_loaded(boards.nano) & 1);
    unit_later("unit: printing 15 mm", 1000, 15, 0, 0);
    unit_expect("unit: the end has passed the head's switch", !(nano_loaded(boards.nano) & 1));
    unit_later("unit: the extruder turns 100 mm more", 2000, 100, 0, 0);
    nano_status(boards.nano, json, sizeof(json));
    unit_expect("unit: what is left stays in the hot end, its end at the gears; the wheel stood",
                strstr(json, "\"tail\": 712.") && unit_wheel(0) - w > 27.6 && unit_wheel(0) - w < 32.4);
    unit_silent("unit: mode idle", 0x35, 0x04, "0001");
    unit_later("unit: ... the cam", 1900, 0, 0x04, 0);
    unit("unit: state: A was taken out", 0x35, 0x0a, "", 0x35, 0x30, "02000000");
    unit_expect("unit: kept for the next start with its end", nano_save(boards.nano, text, sizeof(text)) && strstr(text, "at A 772 712\n"));
    unit_expect("unit: a new filament at A", nano_control(boards.nano, test_now, "nano_a=in"));
    nano_status(boards.nano, json, sizeof(json));
    unit_expect("unit: ... from the inlet, with a spool behind it", strstr(json, "[{\"spool\": true, \"tip\": 0.0") && strstr(json, "\"tail\": -1.0"));
    unit_later("unit: A is pre-loaded", 30000, 0, 0, 0);
    unit("unit: state: A put in and pre-loaded", 0x35, 0x0a, "", 0x35, 0x30, "03000000");
    unit_expect("unit: a filament that ran out, from the kept state: at the switch, nothing at the inlet",
                rs485_describe(&boards, "at A 772 300") && (nano_loaded(boards.nano) & 1));
    unit("unit: ... the inlets", 0x35, 0x08, "", 0x35, 0, NULL);
    unit_expect("unit: ... A's is empty", !(unit_reply[0][5] & 1));
    unit_expect("unit: ... and back", nano_control(boards.nano, test_now, "nano_a=out") && nano_control(boards.nano, test_now, "nano_a=in"));
    unit_later("unit: A is pre-loaded again", 30000, 0, 0, 0);
    unit_send(0x35, 0x0a, "");
    unit_head = -1;
    /* its cable pulled and put back */
    nano_control(boards.nano, test_now, "nano=off");
    unit_silent("unit: cable out", 0x35, 0x0a, "");
    nano_control(boards.nano, test_now, "nano=on");
    unit_later("unit: cable in: the boot loader", 1000, 0, 0, 0);
    unit_silent("unit: ... no program yet", 0x35, 0x0a, "");
    unit_later("unit: ... which starts the program by itself", 30000, 0, 0, 0);
    /* the filaments that are at its inlets are not news to it: no event, no pre-load (the first start was different) */
    unit("unit: ... state: nothing to tell", 0x35, 0x0a, "", 0x35, 0, "*30");
    /* back to the boot loader, as at every start of the printer */
    check("unit: back to the boot loader: acknowledged", "f7eb03ff56cf", "f73503005618");
    unit_later("unit: 100 ms", 150, 0, 0, 0);
    unit_silent("unit: its program is gone", 0x35, 0x0a, "");
    check("unit: the boot loader answers", "f7fa0500a1fafab0", "f7fa1100a108014e414e4f00000000000000013d");
}

/* ---- the board that reads the spools' tags ---- */

static void tags_tests(void)
{
    static const char *const lines[] = {
        "boot fb 04 544147530000000000000001 rfd0_010_G21-rfd0_000_014",
        "tag A AB1240276A21010010E539350330000001000000 100", "tag B none",
        "tag C AB1240276A21010010FDD8350330000003000000 50", "tag D none",
    };
    static const char all[] = "A:AB1240276A21010010E539350330000001000000;B:unknown;C:AB1240276A21010010FDD8350330000003000000;D:unknown;";
    uint8_t quiet[] = { 0xf7, 0x11, 0x03, 0x00, 0x0a, 0 };
    Rs485Frame out[RS485_REPLIES_MAX];
    char text[512], json[1024];
    int i;

    memset(&boards, 0, sizeof(boards));
    unit_silent("tags: no board described, no answer", 0x11, 0x0a, "");
    for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        if (!rs485_describe(&boards, lines[i])) {
            printf("FAILED: description line: %s\n", lines[i]);
            failed++;
        }
    }
    unit_expect("tags: bad lines", !rs485_describe(&boards, "tag E none") && !rs485_describe(&boards, "tag A short") &&
                !rs485_describe(&boards, "tag A AB1240276A21010010E539350330000001000000 101") &&
                !rs485_describe(&boards, "tag A AB1240276A21010010E5393503300000010000;0"));
    /* its boot loader, for the printer's tool */
    unit_send(0xfb, 0xa1, "fbfb");
    unit_expect("tags, boot loader: who is there: kind 4", unit_replies == 1 && unit_reply[0][1] == 0xfb && unit_reply[0][5] == 4 && unit_reply[0][7] == 'T');
    unit_send(0xfb, 0xa0, "11544147530000000000000001");
    unit_expect("tags, boot loader: address 11", unit_replies == 1 && unit_reply[0][1] == 0x11);
    unit("tags, boot loader: version", 0x11, 0xf0, "00", 0x11, 0, "726664305f3031305f4732312d726664305f3030305f303134");
    unit("tags, boot loader: start", 0x11, 0xf0, "02", 0x11, 0, "75");
    /* its program */
    unit("tags: state: idle, tags at A and C", 0x11, 0x0a, "", 0x11, 0, "000000000500");
    unit("tags: the four readers", 0x11, 0x02, "0f", 0x11, 0, "*106");
    unit_expect("tags: ... two tags, two \"unknown\"", !memcmp(unit_reply[0] + 5, all, 106));
    unit("tags: reader B alone", 0x11, 0x02, "02", 0x11, 0, "423a756e6b6e6f776e3b");
    unit("tags: what is left", 0x11, 0x03, "0f", 0x11, 0, "64ff32ff");
    unit("tags: what is left at A", 0x11, 0x03, "01", 0x11, 0, "64ffffff");
    unit("tags: used length outside print mode: status 3", 0x11, 0x30, "0401000a", 0x11, 3, "");
    unit("tags: print mode, C", 0x11, 0x04, "0400", 0x11, 0, "");
    unit("tags: state: print", 0x11, 0x0a, "", 0x11, 0, "000000020500");
    unit("tags: used length for A while C prints: status 3", 0x11, 0x30, "0101000a", 0x11, 3, "");
    unit("tags: C, 1000 mm more used: 165000 before, 1000 waiting", 0x11, 0x30, "040103e8", 0x11, 0, "0002848803e8");
    unit("tags: the same frame again: counted once", 0x11, 0x30, "040103e8", 0x11, 0, "000288700000");
    unit("tags: the next 1000 mm", 0x11, 0x30, "040203e8", 0x11, 0, "0002887003e8");
    unit("tags: what is left at C: 49 %", 0x11, 0x03, "04", 0x11, 0, "ffff31ff");
    unit_silent("tags: a mode it does not know", 0x11, 0x04, "0402");
    unit("tags: idle", 0x11, 0x04, "0401", 0x11, 0, "");
    unit("tags: state: idle", 0x11, 0x0a, "", 0x11, 0, "000000000500");
    unit("tags: pre-load switch off", 0x11, 0x0f, "00", 0x11, 0, "");
    unit("tags: state: mode byte 1", 0x11, 0x0a, "", 0x11, 0, "000000010500");
    unit("tags: pre-load switch on", 0x11, 0x0f, "01", 0x11, 0, "");
    unit("tags: state: mode byte 0", 0x11, 0x0a, "", 0x11, 0, "000000000500");
    unit("tags: program version", 0x11, 0x14, "", 0x11, 0, "303134000000000000000000000000000000000000000000000000");
    unit("tags: test", 0x11, 0x55, "07", 0x11, 0, "08");
    unit("tags: the chip's number", 0x11, 0x5b, "", 0x11, 0, "5441475300000001");
    unit("tags: forget and read again", 0x11, 0x31, "0f", 0x11, 0, "");
    unit("tags: a question to all (ff) is answered from 11", 0xff, 0x0a, "", 0x11, 0, "000000000500");
    unit_silent("tags: a command it does not know", 0x11, 0x10, "010000");
    unit_silent("tags: factory test", 0x11, 0x5a, "0f");
    unit_silent("tags: another address", 0x12, 0x0a, "");
    quiet[5] = rs485_crc8(quiet + 2, 3);
    unit_expect("tags: a frame whose flag is not ff: nothing", rs485_frame_answer(&boards, test_now, quiet, 6, out) == 0);
    check("tags: a wrong CRC at its address: status 2", "f71103ff0a5d", "f71103020aa1");
    check("tags: a wrong CRC to all: nothing", "f7ff03ff0a5d", "");
    /* the person at the readers */
    unit_expect("tags: controls", rs485_tags_control(&boards.tags, "tag_c=off") && !rs485_tags_control(&boards.tags, "tag_e=off") &&
                !rs485_tags_control(&boards.tags, "tag_d=on") && !rs485_tags_control(&boards.tags, "nano_a=out") &&
                !rs485_tags_control(&boards.tags, "tag_a=short"));
    unit("tags: C's spool taken away", 0x11, 0x0a, "", 0x11, 0, "000000000100");
    unit("tags: ... \"unknown\"", 0x11, 0x02, "04", 0x11, 0, "433a756e6b6e6f776e3b");
    unit("tags: ... nothing known of what is left", 0x11, 0x03, "0f", 0x11, 0, "64ffffff");
    unit_expect("tags: C back, another spool at B", rs485_tags_control(&boards.tags, "tag_c=on") &&
                rs485_tags_control(&boards.tags, "tag_b=AB1240276A210100101E88E50330000002000000/80"));
    unit("tags: state: A, B, C", 0x11, 0x0a, "", 0x11, 0, "000000000700");
    unit("tags: what is left", 0x11, 0x03, "0f", 0x11, 0, "645031ff");
    rs485_tags_save(&boards.tags, text, sizeof(text));
    rs485_tags_status(&boards.tags, json, sizeof(json));
    unit_expect("tags: how they stand", !strcmp(text, "tagused B 66000\ntagused C 167000\n") && strstr(json, "\"mode\": \"idle\"") &&
                strstr(json, "\"left\": 49") && rs485_describe(&boards, "tagused C 1000") && rs485_describe(&boards, "tagused D 5"));
    unit("tags: ... taken again", 0x11, 0x03, "0f", 0x11, 0, "645064ff");
    unit_expect("tags: cable out", rs485_tags_control(&boards.tags, "tags=off"));
    unit_silent("tags: ... silent", 0x11, 0x0a, "");
    unit_expect("tags: cable in", rs485_tags_control(&boards.tags, "tags=on") && !rs485_tags_control(&boards.tags, "tags=up"));
    unit("tags: ... state", 0x11, 0x0a, "", 0x11, 0, "000000000700");
}

/* ---- the same on a CAN bus, and the feed unit of a printer with one tool head ---- */

static uint8_t can_buf[2 * RS485_FRAME_MAX];
static int can_have;
static int64_t can_at;

/* the printer's controller sends `hex` cut into CAN frames on `id`; the units' answers as the CAN frames they go back in: "ID:DATA ID:DATA" */
static void can_check(const char *what, uint32_t id, const char *hex, const char *want)
{
    uint8_t in[RS485_FRAME_MAX], piece[8];
    Rs485Frame out[RS485_REPLIES_MAX];
    char got[4096] = "";
    int len = unhex(hex, in), at, skip, flen, n, i, k, sent;

    for (at = 0; at < len; at += 8) {
        test_now += rs485_can_time(len - at > 8 ? 8 : len - at);
        if (!rs485_can_in(can_buf, &can_have, sizeof(can_buf), &can_at, test_now, id, in + at, len - at > 8 ? 8 : len - at)) {
            continue;
        }
        while ((flen = rs485_next_frame(can_buf, can_have, &skip)) > 0 || skip) {
            n = flen ? rs485_frame_answer(&boards, test_now, can_buf + skip, flen, out) : 0;
            for (i = 0; i < n; i++) {
                for (sent = 0; (k = rs485_can_piece(&out[i], sent, piece)) > 0; sent += k) {
                    int b;

                    sprintf(got + strlen(got), "%s%x:", *got ? " " : "", out[i].can_id ? out[i].can_id : RS485_CAN_UNITS);
                    for (b = 0; b < k; b++) {
                        sprintf(got + strlen(got), "%02x", piece[b]);
                    }
                }
            }
            memmove(can_buf, can_buf + skip + flen, can_have - skip - flen);
            can_have -= skip + flen;
        }
    }
    if (strcmp(got, want)) {
        printf("FAILED %s: %s -> %s, expected %s\n", what, hex, *got ? got : "(nothing)", *want ? want : "(nothing)");
        failed++;
    } else {
        printf("ok     %s: %s -> %s\n", what, hex, *got ? got : "(nothing)");
    }
}

static int unit_at(void)
{
    return nano_at_toolhead(boards.nano);
}

static void can_tests(void)
{
    static const char *const lines[] = {
        "unit 4e414e4f0000000000000001 cfs4_015_G31-cfs4_154_000",
        "inlet A spool", "inlet B spool", "inlet C none", "inlet D none", "heads 1", "path 550",
    };
    char json[2048];
    double w;
    int i;

    memset(&boards, 0, sizeof(boards));
    for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        if (!rs485_describe(&boards, lines[i])) {
            printf("FAILED: description line: %s\n", lines[i]);
            failed++;
        }
    }
    unit_e = 0;
    unit_cuts = 0;
    unit_head = -1;
    test_now += 1000000000ll;
    /* the printer's power-on tool (mcu_util_can), as seen on "i7 work" */
    can_check("can: restart into the boot loader, to all: nothing said", 0x3a1, "f7ff03ff56cf", "");
    can_check("can: who is there, class f9 (CFS mini): nobody", 0x3a1, "f7f90500a1f9f986", "");
    can_check("can: who is there, class fa: the unit's boot loader, in three frames on 435", 0x3a1, "f7fa0500a1fafab0",
              "435:f7fa1100a108014e 435:414e4f0000000000 435:0000013d");
    can_check("can: address 35 (three frames in, three out)", 0x3a1, "f7fa1000a0354e414e4f00000000000000014a",
              "435:f7351100a008014e 435:414e4f0000000000 435:00000188");
    can_check("can: version", 0x3a1, "f7350400f0004c", "435:f7351c00f0636673 435:345f3031355f4733 435:312d636673345f31 435:35345f3030301c");
    can_check("can: a frame on another identifier is not the printer's", 0x431, "f7350400f0004c", "");
    can_check("can: nor the unit's own", 0x435, "f7350400f0004c", "");
    can_check("can: start the program", 0x3a1, "f7350400f00242", "435:f7350400f07500");
    /* half a frame, then silence: forgotten */
    can_check("can: half a frame", 0x3a1, "f73505ff", "");
    test_now += 200 * 1000000ll;
    can_check("can: ... forgotten after 100 ms; the next whole frame is answered", 0x3a1, "f73503ff0c4e", "435:f73504000c00a4");
    /* the program (cfs4_154) */
    can_check("can: Klipper's who is there, class fa: from 35, at once, mode 0", 0x3a1, "f7fa0500a1fafab0", "435:f7351100a108004e 435:414e4f0000000000 435:000001a9");
    unit_silent("one head: nothing at eb", 0xeb, 0x0c, "");
    unit_silent("one head: no a3", 0x35, 0xa3, "");
    unit_silent("one head: no command 02", 0x35, 0x02, "0f");
    unit_silent("one head: no command 03", 0x35, 0x03, "0f");
    unit("one head: version 154, no serial number", 0x35, 0x14, "", 0x35, 0, "313534ffffffffffffffffffffffffffffffffffffff");
    unit_later("one head: 2.5 s: pre-loading (nothing to move: the filaments stand where it leaves them)", 2500, 0, 0, 0);
    unit("one head: state: A and B pre-loaded", 0x35, 0x0a, "", 0x35, 0x30, "03030000");
    unit("one head: state", 0x35, 0x0a, "", 0x35, 0, "*30");
    unit_expect("one head: nothing in the tool head's switch", unit_at() == 0);
    nano_status(boards.nano, json, sizeof(json));
    unit_expect("one head: A and B stand 95 mm short of the join", strstr(json, "\"heads\": 1") && strstr(json, "\"tip\": 450.0, \"wheel\": 0.0") && nano_loaded(boards.nano) == 0);
    /* load A as box_cfs_nano.py does it */
    unit_send(0x35, 0x04, "0001");
    unit_later("one head: mode idle (the cam goes to an inlet without filament)", 700, 0, 0x04, 0);
    unit("one head: feed A straight (stage 0): at once", 0x35, 0x10, "010000", 0x35, 0, "");
    unit_later("one head: 2 s", 2000, 0, 0, 0);
    unit("one head: stage 1: the odometer, no error", 0x35, 0x10, "010100", 0x35, 0, "*4");
    unit_later("one head: 1.5 s more", 1500, 0, 0, 0);
    unit_expect("one head: A is in the tool head's switch", unit_at() == 1);
    unit("one head: stop (stage 2)", 0x35, 0x10, "010200", 0x35, 0, "");
    unit_later("one head: stopped", 200, 0, 0, 0);
    w = unit_wheel(0);
    unit_send(0x35, 0x10, "01050e");
    unit_expect("one head: 14 mm slowly: answered later", unit_replies == 0);
    unit_later("one head: ... while the extruder takes 13 mm", 6500, 13, 0x10, 0);
    unit_expect("one head: the odometer shows more than 12 mm", unit_wheel(0) - w > 12);
    unit_send(0x35, 0x11, "0102");
    unit_later("one head: let go (11 02)", 700, 0, 0x11, 0);
    w = unit_wheel(0);
    unit_later("one head: the extruder alone, 8 mm", 3000, 8, 0, 0);
    unit_expect("one head: the odometer follows", unit_wheel(0) - w > 7.9);
    unit_later("one head: 60 mm more: to the nozzle", 6000, 60, 0, 0);
    /* B cannot pass A */
    unit("one head: feed B straight", 0x35, 0x10, "020000", 0x35, 0, "");
    unit_later("one head: B runs against A at the join", 6000, 0, 0, 0);
    unit("one head: stage 1: stalled, error 9", 0x35, 0x10, "020100", 0x35, 9, "*4");
    unit_expect("one head: still A in the switch", unit_at() == 1);
    unit_send(0x35, 0x04, "0001");
    unit_later("one head: mode idle", 700, 0, 0x04, 0);
    unit_send(0x35, 0x1f, "0203dc0064");
    unit_later("one head: B back 100 mm (1f)", 6000, 0, 0, 0);
    unit_send(0x35, 0x04, "0001");
    unit_later("one head: mode idle", 700, 0, 0x04, 0);
    /* unload A: the cut, then 1f with the extruder turning back */
    unit_cuts++;
    unit_later("one head: the cut", 100, 0, 0, 0);
    unit("one head: pull A back 30 mm at 3 mm/s (1f): answered at once", 0x35, 0x1f, "01030f001e", 0x35, 0, "");
    unit_later("one head: ... the extruder turning back 30 mm in 10 s", 10000, -30, 0, 0);
    unit_send(0x35, 0x04, "0001");
    unit_later("one head: mode idle ends the pull", 700, 0, 0x04, 0);
    unit_expect("one head: out of the tool head's switch", unit_at() == 0);
    unit("one head: 50 mm more (1f)", 0x35, 0x1f, "01030f0032", 0x35, 0, "");
    unit_later("one head: ... the extruder 20 mm", 6700, -20, 0, 0);
    unit_send(0x35, 0x04, "0001");
    unit_later("one head: mode idle ends it after 6.7 s", 700, 0, 0x04, 0);
    unit_send(0x35, 0x11, "0102");
    unit_later("one head: let go", 700, 0, 0x11, 0);
    /* now B can go */
    unit("one head: feed B straight", 0x35, 0x10, "020000", 0x35, 0, "");
    unit_later("one head: 4 s", 4000, 0, 0, 0);
    unit_expect("one head: B is in the tool head's switch", unit_at() == 2);
    unit("one head: stop", 0x35, 0x10, "020200", 0x35, 0, "");
    unit_later("one head: stopped", 200, 0, 0, 0);
    unit_expect("one head: how it stands can be written down", nano_save(boards.nano, json, sizeof(json)) && strstr(json, "at B 5"));
}

/* ---- a CFS lite (creality_cfs.c with a "cfs2" version), as on the SPARKX i7's CAN bus ---- */

static void lite_tests(void)
{
    static const char *const lines[] = {
        "box 4c4954450000000000000001 cfs2_030_G31-cfs2_000_054 NOCRYVMLITE00000001", "tube 550",
        "slot 1 A AB1240276A21010010E539350330000001000000 100", "slot 1 B unknown", "slot 1 C none", "slot 1 D none",
    };
    char json[2048];
    int i;

    memset(&boards, 0, sizeof(boards));
    for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
        if (!rs485_describe(&boards, lines[i])) {
            printf("FAILED: description line: %s\n", lines[i]);
            failed++;
        }
    }
    can_have = 0;
    test_now += 1000000000ll;
    /* its boot loader, for the printer's power-on tool: class fa, kind 5; the tool gives it address 90 */
    can_check("lite: who is there, class fe: not its class", 0x3a1, "f7fe0500a1fefef8", "");
    can_check("lite: who is there, class fa: kind 5, boot loader, on 431", 0x3a1, "f7fa0500a1fafab0",
              "431:f7fa1100a105014c 431:4954450000000000 431:00000102");
    unit("lite: address 90", 0xfa, 0xa0, "904c4954450000000000000001", 0x90, 0, "05014c4954450000000000000001");
    unit("lite: version", 0x90, 0xf0, "00", 0x90, 0, "636673325f3033305f4733312d636673325f3030305f303534");
    unit("lite: erase private flash: done", 0x90, 0xf0, "06", 0x90, 0, "20");
    unit("lite: start the program", 0x90, 0xf0, "02", 0x90, 0, "75");
    /* its program: address 31 from the start */
    unit_silent("lite: the loader's address is gone", 0x90, 0x0a, "");
    unit("lite: who holds 31 (a3)", 0x31, 0xa3, "", 0x31, 0, "05004c4954450000000000000001");
    unit("lite: who is there, a range that holds fa: from 31, kind 5, program", 0xfa, 0xa1, "fafa", 0x31, 0, "05004c4954450000000000000001");
    unit_silent("lite: who is there, class f9", 0xf9, 0xa1, "f9f9");
    unit("lite: address 31 given", 0xfa, 0xa0, "314c4954450000000000000001", 0x31, 0, "05004c4954450000000000000001");
    unit("lite: online check", 0x31, 0xa2, "", 0x31, 0, "05004c4954450000000000000001");
    unit("lite: version and serial number", 0x31, 0x14, "", 0x31, 0, "3035344e4f435259564d4c4954453030303030303031");
    unit("lite: state: pre-loading (4 bytes: temperature, humidity, changed, mode)", 0x31, 0x0a, "", 0x31, 0, "19230001");
    unit("lite: a command of the wrong length: status 1", 0x31, 0x0e, "0f", 0x31, 1, "");
    later("lite: two spools", 4200, "");
    unit("lite: state: A and B have changed", 0x31, 0x0a, "", 0x31, 0, "19230300");
    unit("lite: ... said once", 0x31, 0x0a, "", 0x31, 0, "19230000");
    unit("lite: connect sync, start", 0x31, 0x01, "01", 0x31, 0, "");
    unit("lite: state in the sync: A and B pre-loaded", 0x31, 0x0a, "", 0x31, 0x30, "03030000");
    unit("lite: ... then the plain state", 0x31, 0x0a, "", 0x31, 0, "19230000");
    unit("lite: connect sync, finished", 0x31, 0x01, "00", 0x31, 0, "");
    unit("lite: the tags", 0x31, 0x02, "0f", 0x31, 0, NULL);
    unit("lite: inlets and buffers (08): A and B in, all buffers empty", 0x31, 0x08, "", 0x31, 0, "0302020202");
    unit("lite: buffers (05)", 0x31, 0x05, "", 0x31, 0, "02020202");
    unit("lite: mode", 0x31, 0x0c, "", 0x31, 0, "00");
    unit("lite: the odometers: four floats", 0x31, 0x0e, "0f01", 0x31, 0, "00000000000000000000000000000000");
    unit("lite: pre-load on", 0x31, 0x0d, "0f01", 0x31, 0, "");
    unit("lite: 0f, 16, 17 are taken", 0x31, 0x0f, "00", 0x31, 0, "");
    unit("lite: ... 16", 0x31, 0x16, "00", 0x31, 0, "");
    unit("lite: ... 17", 0x31, 0x17, "0100", 0x31, 0, "");
    unit("lite: used length written", 0x31, 0x0b, "000105", 0x31, 0, "");
    /* the staged feed, as the filament box's */
    unit_send(0x31, 0x10, "010000");
    unit_expect("lite: feed A, stage 0: takes its time", unit_replies == 0);
    later("lite: ... A past the hub", 6000, "f731040010000f");
    cfs_status(boards.cfs, json, sizeof(json));
    unit_expect("lite: how it stands", strstr(json, "\"kind\": \"lite\", \"address\": 49") && strstr(json, "\"out\": 0"));
    unit("lite: inlets and buffers with A out", 0x31, 0x08, "", 0x31, 0, NULL);
    /* as the i7 goes on: its "hardware status", feed on (stage 3) while its extruder takes the filament, the odometer rising, let go (stage 4 with no length) */
    unit("lite: 59 is taken", 0x31, 0x59, "", 0x31, 0, "");
    unit_send(0x31, 0x10, "010100");
    later("lite: stage 1: until nothing moves (the filament at the extruder's gears)", 9000, "f731030010cd");
    unit_expect("lite: A is in the tool head's switch", cfs_at_toolhead(boards.cfs) == 1);
    unit("lite: stage 3: feed on, answered at once", 0x31, 0x10, "010303", 0x31, 0, "");
    unit_send(0x31, 0x0e, "0f01");
    {
        uint32_t u = (uint32_t)unit_reply[0][5] << 24 | unit_reply[0][6] << 16 | unit_reply[0][7] << 8 | unit_reply[0][8];
        float v;

        memcpy(&v, &u, 4);
        unit_expect("lite: the odometer of A counts up as the filament goes out", unit_replies == 1 && v > 500);
    }
    unit_send(0x31, 0x10, "010400");
    later("lite: stage 4 with no length: answered a moment later", 100, "f731030010cd");
    unit("lite: mode 4 is taken", 0x31, 0x04, "0104", 0x31, 0, "");
    unit("lite: mode idle", 0x31, 0x04, "0001", 0x31, 0, "");
    /* the cut, and the extruder letting go of what is left (the printer's 20 mm back) */
    cfs_machine(boards.cfs, 0, 0);
    later("lite: the machine is there", 50, "");
    cfs_machine(boards.cfs, 0, 1);
    later("lite: the cut", 100, "");
    cfs_machine(boards.cfs, -25, 1);
    later("lite: the extruder turns back", 1000, "");
    unit_send(0x31, 0x11, "0100");
    later("lite: pull until the buffer is empty", 6000, "f731030011ca");
    unit_send(0x31, 0x11, "0101");
    later("lite: A back in its slot", 12000, "f731030011ca");
    /* restart into the boot loader, to all (the tool's -B) */
    unit("lite: 56 to ff", 0xff, 0x56, "", 0x31, 0, "");
    later("lite: 100 ms", 150, "");
    unit_silent("lite: its program is gone", 0x31, 0x0a, "");
    can_check("lite: the boot loader again", 0x3a1, "f7fa0500a1fafab0", "431:f7fa1100a105014c 431:4954450000000000 431:00000102");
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
    /* filament boxes (creality_cfs.c): one box with white PLA in A, a spool without a tag in B, red PLA half used in C */
    {
        static const char *const lines[] = {
            "box 43465341000000000000000a cfs0_050_G30-cfs0_000_152 CFS0000000000000001",
            "slot 1 A AB1240276A21010010FFFFFF0330000001000000", "slot 1 B unknown", "slot 1 C AB1240276A21010010E539350330000001000000 50", "slot 1 D none",
            "climate 1 25 40", "tube 1100", "speed 100",
        };
        double e = 0;
        unsigned i;
        int t;

        memset(&boards, 0, sizeof(boards));
        for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
            if (!rs485_describe(&boards, lines[i])) {
                printf("FAILED: description line not taken: %s\n", lines[i]);
                failed++;
            }
        }
        if (rs485_describe(&boards, "slot 2 A none") || rs485_describe(&boards, "slot 1 E none") || rs485_describe(&boards, "slot 1 A short") ||
            rs485_describe(&boards, "box 4346 cfs0_050_G30-cfs0_000_152 X")) {
            printf("FAILED: a wrong description line of a box was taken\n");
            failed++;
        }
        /* as the printer starts: the box is in its boot loader, where the update tool finds it */
        check("box, boot loader: back to the boot loader - it is there", "f7eb03ff56cf", "");
        check("box, boot loader: who is there", "f7fe0500a1fefef8", "f7fe1100a1010143465341000000000000000a85");
        check("box, boot loader: no program's command", "f70103ff0a5c", "");
        check("box, boot loader: address 01", "f7fe1000a00143465341000000000000000af5", "f7011100a0010143465341000000000000000a30");
        check("box, boot loader: version", "f7010400f0004c", "f7011c00f0636673305f3035305f4733302d636673305f3030305f3135327f");
        check("box, boot loader: sector size", "f7010400f00345", "f7010400f00450");
        check("box, boot loader: erase private flash", "f7010400f0065e", "f7010400f020ac");
        check("box, boot loader: start", "f7010400f00242", "f7010400f07500");
        check("box, boot loader: gone", "f7010400f0004c", "");
        /* its program, without an address: as Klipper's auto_addr finds and numbers it */
        check("box: nobody holds address 01 yet", "f7010300a3dd", "");
        check("box: no address, no answer to a command at 01", "f70103ff0a5c", "");
        check("box: who has no address", "f7fe0500a1fefef8", "f7fe1100a1010043465341000000000000000a11");
        check("box: address 01, said three times", "f7fe1000a00143465341000000000000000af5", "f7011100a0010043465341000000000000000aa4 f7011100a0010043465341000000000000000aa4 f7011100a0010043465341000000000000000aa4");
        check("box: with an address it is silent to who-has-none", "f7fe0500a1fefef8", "");
        check("box: online check", "f7010300a2da", "f7011100a2010043465341000000000000000ac9");
        check("box: who holds address 01", "f7010300a3dd", "f7011100a3010043465341000000000000000a7c");
        check("box: who holds address 02: nobody", "f7020300a3dd", "");
        /* it draws in the spools it finds and reads their tags, 2 s each; the printer hears of it in the state answer */
        check("box: state: pre-loading", "f70103ff0a5c", "f70109000a19280001000005");
        check("box: mode idle while it pre-loads: status 3", "f70105ff04000190", "f7010303049e");
        later("box: three spools", 6100, "");
        check("box: state: A, B, C are pre-loaded", "f70103ff0a5c", "f70107300a03030300d3");
        /* commands */
        check("box: state (25 C, 40 %, idle)", "f70103ff0a5c", "f70109000a1928000000006e");
        check("box: mode idle", "f70105ff04000190", "f701030004a1");
        check("box: a wrong length", "f70104ff040027", "f701030104b4");
        check("box: an unknown command", "f70103ff54c1", "f70103015403");
        check("box: a wrong CRC", "f70103ff0500", "f7010302058c");
        check("box: version and serial number", "f70103ff1406", "f701190014313532434653303030303030303030303030303030315a");
        check("box: spools at the inlets", "f70104ff0800db", "f70104000807e5");
        check("box: nothing at the hub", "f70104ff0801dc", "f70104000800f0");
        check("box: buffer empty", "f70103ff0571", "f7010400050217");
        check("box: tags", "f70104ff020f74", "f7016a0002413a414231323430323736413231303130303130464646464646303333303030303030313030303030303b423a756e6b6e6f776e3b433a414231323430323736413231303130303130453533393335303333303030303030313030303030303b443a6e6f6e653b65");
        check("box: what is left", "f70104ff030f61", "f70107000364ff320040");
        check("box: hardware", "f70103ff1501", "f70113001510203040506000000000000000000000ad");
        check("box: test", "f70104ff55072b", "f701040055082d");
        /* feeding an empty slot: status 08, a moment later */
        check("box: feed D, which is empty: status 08 (sent 1.5 s later)", "f70106ff10080000f9", "f701040810005e");
        /* loading A: to the hub, down the tube, into the gears; the buffer fills */
        check("box: feed A, stage 0: takes its time", "f70106ff10010000c3", "");
        later("box: ... not yet", 4000, "");
        later("box: ... done", 400, "f701040010000f");
        check("box: A at the hub", "f70104ff0801dc", "f70104000801f7");
        check("box: feed A, stage 4: acknowledged at once", "f70106ff1001040097", "f701030010cd");
        cfs_machine(boards.cfs, e, 0);
        later("box: on its way", 7000, "");
        if (cfs_at_toolhead(boards.cfs)) {
            printf("FAILED: filament at the tool head after 7 s of 7.8\n");
            failed++;
        }
        later("box: arrived", 1000, "");
        if (cfs_at_toolhead(boards.cfs) != 1) {
            printf("FAILED: no filament at the tool head after 8 s\n");
            failed++;
        }
        status("box: feed A, stage 5 while it feeds", "f70106ff1001050082", 0x00, 4);
        later("box: the gears hold it, the buffer is full, the wheel stands", 1000, "");
        status("box: stage 5: the feed has ended, nothing moves", "f70106ff1001050082", 0x0c, 0);
        status("box: stage 5 again: said once", "f70106ff1001050082", 0x00, 4);
        check("box: buffer full", "f70103ff0571", "f701040005011e");
        /* the extruder takes it: 5 mm, then the box checks its buffer, then 18 mm more */
        cfs_machine(boards.cfs, e += 5, 0);
        check("box: feed A, stage 6: the buffer is filled again first", "f70106ff10010600bd", "");
        later("box: ... full", 100, "f701030010cd");
        check("box: feed A, stage 6 with the buffer full: at once", "f70106ff10010600bd", "f701030010cd");
        cfs_machine(boards.cfs, e += 18, 0);
        check("box: the extruder has taken from the buffer", "f70103ff0571", "f7010400050019");
        check("box: mode print, A", "f70105ff04010082", "f701030004a1");
        check("box: state: printing from A", "f70103ff0a5c", "f70109000a192800020100ad");
        /* printing: the box keeps up by itself; the wheel shows what the extruder took */
        check("box: wheel to zero", "f70104ff0e00a5", "f70103000e97");
        for (t = 0; t < 100; t++) {
            cfs_machine(boards.cfs, e += 1, 0);
            later("box: printing", 100, "");
        }
        wheel("box: the wheel after 100 mm", -130, -70);
        /* unloading: cut, pull to the buffer, the extruder lets go, pull to the slot */
        check("box: mode idle", "f70105ff04000190", "f701030004a1");
        cfs_machine(boards.cfs, e, 1);
        check("box: cut; pull back to the buffer", "f70105ff110000f5", "");
        later("box: ... taut", 400, "f701030011ca");
        check("box: buffer empty", "f70103ff0571", "f70104000502" "17");
        check("box: pull back to the slot with the filament still in the gears: not at once", "f70105ff110101e7", "");
        later("box: ... it does not come", 3600, "f701031411c9");
        cfs_machine(boards.cfs, e -= 20, 1);
        check("box: pull back to the slot", "f70105ff110101e7", "");
        later("box: ... on its way back", 10000, "");
        if (cfs_at_toolhead(boards.cfs)) {
            printf("FAILED: filament still at the tool head\n");
            failed++;
        }
        later("box: ... in its slot", 1500, "f701030011ca");
        check("box: nothing at the hub", "f70104ff0801dc", "f70104000800f0");
        /* the person at the box */
        if (!cfs_control(boards.cfs, test_now, "cfs1b=out") || cfs_control(boards.cfs, test_now, "cfs2b=out") || cfs_control(boards.cfs, test_now, "cfs1b=up")) {
            printf("FAILED: the box's controls\n");
            failed++;
        }
        check("box: state: B was taken out", "f70103ff0a5c", "f70107300a00020000bd");
        check("box: state: said once", "f70103ff0a5c", "f70109000a1928000000006e");
        cfs_control(boards.cfs, test_now, "cfs1d=in");
        check("box: state: D was put in", "f70103ff0a5c", "f70107300a000000016c");
        later("box: pre-loading", 2100, "");
        check("box: state: D is pre-loaded", "f70103ff0a5c", "f70107300a0000000362");
        /* how the boxes stand is written down for the next start, and taken again */
        {
            char text[512], json[2048];

            if (!cfs_save(boards.cfs, text, sizeof(text)) || !strstr(text, "left 1 A 3298") || strstr(text, "state") ||
                !rs485_describe(&boards, "state 1 C 1110 12") || !rs485_describe(&boards, "left 1 A 1000") ||
                !rs485_describe(&boards, "state 1 B 1110 12")) {
                printf("FAILED: how the boxes stand: %s\n", text);
                failed++;
            }
            cfs_status(boards.cfs, json, sizeof(json));
            if (cfs_at_toolhead(boards.cfs) != 3 || !cfs_save(boards.cfs, text, sizeof(text)) || !strstr(text, "state 1 C 1110 12\nleft 1 A 1000\n") ||
                !strstr(json, "\"out\": 2")) {
                printf("FAILED: the boxes as they were left: %s %s\n", text, json);
                failed++;
            }
            check("box: C is at the hub (as it was left)", "f70104ff0801dc", "f70104000804ec");
            check("box: pull C back to the slot", "f70105ff110401a6", "");
            later("box: ... in its slot", 12000, "f701030011ca");
        }
        /* back to the boot loader, as at every start of the printer */
        check("box: back to the boot loader: acknowledged", "f7eb03ff56cf", "f70103005618");
        later("box: 100 ms", 150, "");
        check("box: its program is gone", "f70103ff0a5c", "");
        check("box: the boot loader answers", "f7fe0500a1fefef8", "f7fe1100a1010143465341000000000000000a85");
        check("box: Klipper's loader-to-application", "f7ff04000b01c8", "");
        check("box: its program again, without an address", "f7fe0500a1fefef8", "f7fe1100a1010043465341000000000000000a11");
    }
    /* a box that was left with a filament in the tool head, started again: it does not pre-load when that filament comes back */
    {
        static const char *const lines[] = {
            "box 43465341000000000000000a cfs0_050_G30-cfs0_000_152 NOCRYVMCFS000000001",
            "slot 1 A AB1240276A21010010E539350330000001000000 100", "slot 1 B AB1240276A210100101E88E50330000002000000 100",
            "slot 1 C unknown", "slot 1 D none", "state 1 A 1110 12",
        };
        char json[2048];
        int i;

        memset(&boards, 0, sizeof(boards));
        for (i = 0; i < (int)(sizeof(lines) / sizeof(lines[0])); i++) {
            if (!rs485_describe(&boards, lines[i])) {
                printf("FAILED: description line: %s\n", lines[i]);
                failed++;
            }
        }
        test_now += 1000000000ll;
        check("kept: Klipper's loader-to-application", "f7ff04000b01c8", "");
        check("kept: address 01", "f7fe1000a00143465341000000000000000af5", "f7011100a0010043465341000000000000000aa4 f7011100a0010043465341000000000000000aa4 f7011100a0010043465341000000000000000aa4");
        later("kept: 5 s with A in the tool head", 5000, "");
        check("kept: state: idle, nothing to tell (A past the hub)", "f70103ff0a5c", "f70109000a192300000100c4");
        unit_expect("kept: A is at the tool head", cfs_at_toolhead(boards.cfs) == 1);
        check("kept: pull A back to the slot", "f70105ff110101e7", "");
        later("kept: ... in its slot", 12000, "f701030011ca");
        unit_expect("kept: nothing at the tool head", cfs_at_toolhead(boards.cfs) == 0);
        later("kept: 2.4 s, as the printer waits", 2400, "");
        check("kept: state: still idle - no pre-loading of the spools it was started with", "f70103ff0a5c", "f70109000a192300000000d1");
        check("kept: feed B, stage 0: taken (not status 3)", "f70106ff100200007e", "");
        later("kept: ... B at the hub", 6000, "f701040010000f");
        cfs_status(boards.cfs, json, sizeof(json));
        unit_expect("kept: B is out of the box", strstr(json, "\"out\": 1") != NULL);
        /* a spool put in afterwards is still pre-loaded and told */
        check("kept: B back", "f70105ff110201d8", "");
        later("kept: ... in its slot", 12000, "f701030011ca");
        cfs_control(boards.cfs, test_now, "cfs1d=in");
        check("kept: state: D was put in", "f70103ff0a5c", "f70107300a000000016c");
        later("kept: pre-loading D", 2100, "");
        check("kept: state: D is pre-loaded", "f70103ff0a5c", "f70107300a0000000362");
    }
    unit_tests();
    tags_tests();
    can_tests();
    lite_tests();
    {
        /* the K1 CFS kit's box ("selfstart"): its program starts by itself, unless a tool speaks the loader's protocol */
        Cfs *k = cfs_new();
        CfsReply out[CFS_REPLIES_MAX];
        char st[4096];
        bool loader, started;

        cfs_describe(k, "selfstart 5");
        cfs_describe(k, "box 43465341000000000000000a cfs0_050_G30-cfs0_000_152 KIT1");
        cfs_step(k, 1000000ll, out);
        cfs_status(k, st, sizeof(st));
        loader = strstr(st, "boot loader") != NULL;
        cfs_step(k, 4000000000ll, out);
        cfs_status(k, st, sizeof(st));
        loader = loader && strstr(st, "boot loader") != NULL;
        cfs_step(k, 6100000000ll, out);
        cfs_status(k, st, sizeof(st));
        started = strstr(st, "no address") != NULL;
        printf("%s selfstart: in its loader at power-on and 4 s on, its program (no address yet) after 5 s\n", loader && started ? "ok    " : "FAILED");
        failed += !(loader && started);
        cfs_free(k);
    }
    printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}

#endif
