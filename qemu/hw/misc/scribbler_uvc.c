/*
 * A USB webcam (USB Video Class 1.1): "scribbler-uvc".
 *
 * What the guest sees: a high-speed camera (bcdUSB 2.00; it describes its full-speed
 * configuration too) with an interface association of VideoControl (a camera terminal wired to
 * a streaming output terminal; no controls) and VideoStreaming offering MJPEG and YUYV (YUY2) at
 * 640x480, 1280x720, 1920x1080 (and res= when it is none of those), at fps= and the usual lower
 * rates (15 -> 15, 10, 5; 30 -> 30, 15, 10, 5): never above fps=, so a streamer that takes the
 * highest rate listed gets fps=; the default frame is res= at fps=.  Its id is
 * 1d6b:0102 (the Linux Foundation's webcam gadget: a generic UVC camera, no maker's id borrowed).
 *
 * Two ways to stream (transfer=):
 * - bulk (default): one bulk IN endpoint, as some real cameras do and Linux's uvcvideo takes.
 *   Payloads of dwMaxPayloadTransferSize (16 KiB) each begin with a header (FID, EOF); a payload
 *   ends with the transfer that fills it or with a short packet.  An IN for which nothing is due
 *   yet is held (USB_RET_ASYNC) until the next frame is: nothing polls while the camera waits.
 *   uvcvideo stops a bulk stream with CLEAR_FEATURE(ENDPOINT_HALT) on the endpoint.
 * - iso: an alternate setting 1 with one isochronous IN endpoint (1024 bytes, 1023 at full
 *   speed), a header in every packet; alternate setting 0 stops the stream.
 *
 * Where the pictures come from: the run process, over chardev= (a socket).  The camera says
 * "hello ID\n" when the socket opens (the device's id: one socket serves all cameras), then asks
 *   "want SEQ mjpeg|yuyv WIDTH HEIGHT\n"
 * once a frame interval, and only while the guest is reading (bulk: IN transfers come, or one is
 * held; iso: an alternate setting > 0 is selected) - no request is made for a camera nobody reads,
 * and "stop\n" is said when the guest stops.  The answer is "frame LEN\n" and LEN bytes (a JPEG or
 * WIDTH*HEIGHT*2 bytes of YUYV), "same\n" (nothing moved since the last frame: it is sent again),
 * or "none TEXT\n" (no picture to be had).  One request is outstanding at a time; a frame that
 * comes late is sent at the next interval, the last one again meanwhile.  Frames are paced by the
 * guest's clock (QEMU_CLOCK_VIRTUAL): a guest slowed down asks for fewer.
 *
 * Properties: chardev, res (WxH, default 1280x720), fps (default 15), transfer (bulk | iso).
 * QOM "status": a JSON object (streaming, format, size, rate, counts, the USB address).
 *
 * Stand-alone test of the descriptors, the PROBE/COMMIT negotiation and the payload framing:
 *   cc -DSCRIBBLER_UVC_TEST -o /tmp/uvc scribbler_uvc.c && /tmp/uvc
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_UVC_TEST
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "qemu/module.h"
#include "qom/object.h"
#else
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#endif

/* ---- the camera's own logic, plain C (the stand-alone test runs it) ---- */

#define UVC_MAX_SIZES       4
#define UVC_MAX_RATES       5
#define UVC_PROBE_LEN       34          /* UVC 1.1's probe/commit structure */
#define UVC_BULK_PAYLOAD    16384       /* uvcvideo's bulk URBs are at most 32 packets of 512 */
#define UVC_ISO_HS          1024
#define UVC_ISO_FS          1023
#define UVC_CLOCK           48000000u
#define UVC_FORMATS         2           /* 1 MJPEG, 2 YUYV */
#define UVC_MAX_DESCS       40          /* class-specific descriptors of the streaming interface */
#define UVC_CLASS_VIDEO     0x0e
#define UVC_CLASS_MISC      0xef

/* class-specific descriptor types and subtypes */
#define CS_INTERFACE        0x24
#define VC_HEADER           0x01
#define VC_INPUT_TERMINAL   0x02
#define VC_OUTPUT_TERMINAL  0x03
#define VS_INPUT_HEADER     0x01
#define VS_FORMAT_UNCOMPRESSED 0x04
#define VS_FRAME_UNCOMPRESSED  0x05
#define VS_FORMAT_MJPEG     0x06
#define VS_FRAME_MJPEG      0x07
#define VS_COLORFORMAT      0x0d

/* requests */
#define UVC_SET_CUR         0x01
#define UVC_GET_CUR         0x81
#define UVC_GET_MIN         0x82
#define UVC_GET_MAX         0x83
#define UVC_GET_RES         0x84
#define UVC_GET_LEN         0x85
#define UVC_GET_INFO        0x86
#define UVC_GET_DEF         0x87
#define VS_PROBE_CONTROL    0x01
#define VS_COMMIT_CONTROL   0x02

#define UVC_TERMINAL_CAMERA 1
#define UVC_TERMINAL_OUT    2
#define VC_EXTENSION_UNIT   0x06
#define UVC_XU_ID           3           /* identity=creality: the unit cam_util asks first */
#define UVC_XU_FW_SELECTOR  12
#define UVC_XU_FW_LEN       60

/* the extension unit's GUID: scribbler's own (nothing reads it) */
static const uint8_t uvc_guid_xu[16] = {
    's', 'c', 'r', 'i', 'b', 'b', 'l', 'e', 'r', '-', 'u', 'v', 'c', '-', 'x', 'u'
};

typedef struct UvcSize {
    uint16_t w, h;
} UvcSize;

typedef struct UvcConf {
    int nsizes, def_size;               /* def_size: index into sizes */
    UvcSize sizes[UVC_MAX_SIZES];
    int nrates;
    uint32_t intervals[UVC_MAX_RATES];  /* 100 ns units, shortest first */
    uint32_t def_interval;
    bool iso;
} UvcConf;

static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static inline uint32_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* The camera's sizes and rates from res= ("WxH") and fps=; false (and why in err) if they are no good. */
static bool uvc_conf_make(UvcConf *c, const char *res, unsigned fps, bool iso, char *err, size_t errlen)
{
    static const UvcSize std[] = { { 640, 480 }, { 1280, 720 }, { 1920, 1080 } };
    static const unsigned rates[] = { 30, 15, 10, 5 };
    unsigned w = 1280, h = 720, i, j;
    char tail;

    memset(c, 0, sizeof(*c));
    c->iso = iso;
    if (res && *res && (sscanf(res, "%ux%u%c", &w, &h, &tail) != 2 || w < 16 || h < 16 || w > 3840 || h > 2160 || (w & 1))) {
        snprintf(err, errlen, "res: WIDTHxHEIGHT, an even width, 16x16 to 3840x2160 - not \"%s\"", res);
        return false;
    }
    if (fps < 1 || fps > 30) {
        snprintf(err, errlen, "fps: 1 to 30, not %u", fps);
        return false;
    }
    for (i = 0; i < 3; i++) {
        c->sizes[c->nsizes++] = std[i];
    }
    for (i = 0; i < 3 && (std[i].w != w || std[i].h != h); i++) {
    }
    if (i == 3) {           /* its own size, in order of area */
        for (j = 0; j < 3 && (uint32_t)std[j].w * std[j].h < w * h; j++) {
        }
        memmove(&c->sizes[j + 1], &c->sizes[j], (3 - j) * sizeof(UvcSize));
        c->sizes[j] = (UvcSize) { w, h };
        c->nsizes = 4;
        i = j;
    }
    c->def_size = i;
    /* the rates offered: fps= itself, then the usual lower ones - never above fps=, so that a
     * streamer that takes the highest rate listed gets the one the camera was set to */
    c->def_interval = 10000000 / fps;
    c->intervals[c->nrates++] = c->def_interval;
    for (i = 0; i < 4; i++) {
        if (rates[i] < fps) {
            c->intervals[c->nrates++] = 10000000 / rates[i];
        }
    }
    return true;
}

static uint32_t uvc_frame_max(const UvcSize *s)
{
    return (uint32_t)s->w * s->h * 2;       /* YUYV's size; a JPEG is less */
}

/*
 * The class-specific descriptors of the VideoControl interface (VC) or of the VideoStreaming
 * interface (VS), one after the other into buf; where each begins in at[] (*n of them).
 * Returns the bytes written.
 */
static int uvc_vc_descs(uint8_t *buf, int *at, int *n, bool xu)
{
    uint8_t *p = buf;

    *n = 0;
    at[(*n)++] = p - buf;           /* header: UVC 1.1, one streaming interface (1) */
    p[0] = 13, p[1] = CS_INTERFACE, p[2] = VC_HEADER;
    put16(p + 3, 0x0110);
    put16(p + 5, 13 + 18 + (xu ? 27 : 0) + 9);
    put32(p + 7, UVC_CLOCK);
    p[11] = 1, p[12] = 1;
    p += 13;
    at[(*n)++] = p - buf;           /* the camera: an input terminal of type ITT_CAMERA, no controls */
    memset(p, 0, 18);
    p[0] = 18, p[1] = CS_INTERFACE, p[2] = VC_INPUT_TERMINAL, p[3] = UVC_TERMINAL_CAMERA;
    put16(p + 4, 0x0201);
    p[14] = 3;
    p += 18;
    if (xu) {                       /* identity=creality: the vendor's extension unit, between the two */
        at[(*n)++] = p - buf;
        memset(p, 0, 27);
        p[0] = 27, p[1] = CS_INTERFACE, p[2] = VC_EXTENSION_UNIT, p[3] = UVC_XU_ID;
        memcpy(p + 4, uvc_guid_xu, 16);
        p[20] = 1;                  /* bNumControls */
        p[21] = 1, p[22] = UVC_TERMINAL_CAMERA;     /* one input: the camera */
        p[23] = 2;                  /* bControlSize: selectors 1..16 */
        put16(p + 24, 1 << (UVC_XU_FW_SELECTOR - 1));
        p += 27;
    }
    at[(*n)++] = p - buf;           /* the streaming output terminal, fed by the camera (or the unit) */
    memset(p, 0, 9);
    p[0] = 9, p[1] = CS_INTERFACE, p[2] = VC_OUTPUT_TERMINAL, p[3] = UVC_TERMINAL_OUT;
    put16(p + 4, 0x0101);
    p[7] = xu ? UVC_XU_ID : UVC_TERMINAL_CAMERA;
    p += 9;
    return p - buf;
}

/*
 * identity=creality: what the K1 family's stock camera service asks of its camera (Creality's
 * firmware read, not copied: auto_uvc.sh, cam_util, cam_app of the K1 line's 1.3.x).
 * - cam_util -g asks the extension unit 3, control 12 (else unit 6, control 15) for 60 bytes with
 *   UVCIOC_CTRL_QUERY GET_CUR and prints them as "FwVersion: %s".
 * - auto_uvc.sh takes characters 15..23 of that as the camera's maker ("manufactory") and 25..30
 *   as its firmware version, and writes them to /tmp/.cam_version; without it cam_app ends.
 * - cam_app streams only from a maker in its list: STsmart_-, STJC-000I, JHTG-66K1, CCX2F3299,
 *   CCX2F3298; auto_uvc.sh offers a firmware update to the first two (from /usr/share/uvc/fw).
 * What real modules report there is known only from a real module: this camera says it is a
 * CCX2F3299 (one of the accepted ones that is never offered an update) with version 000100, the
 * first fifteen characters naming the emulator.
 */
static const char uvc_creality_fw[] = "SCRIBBLER_UVC__" "CCX2F3299" "_" "000100";

/* A request to the extension unit: the bytes answered into data (at most len), or -1 (a stall). */
static int uvc_xu_request(int req, int selector, uint8_t *data, int len)
{
    if (selector != UVC_XU_FW_SELECTOR) {
        return -1;
    }
    switch (req) {
    case UVC_GET_INFO:
        data[0] = 0x01;             /* GET only */
        return len < 1 ? len : 1;
    case UVC_GET_LEN:
        put16(data, UVC_XU_FW_LEN);
        return len < 2 ? len : 2;
    case UVC_GET_CUR:
    case UVC_GET_DEF:
    case UVC_GET_MIN:
    case UVC_GET_MAX: {
        uint8_t v[UVC_XU_FW_LEN] = { 0 };

        memcpy(v, uvc_creality_fw, sizeof(uvc_creality_fw));
        memcpy(data, v, len < UVC_XU_FW_LEN ? len : UVC_XU_FW_LEN);
        return len < UVC_XU_FW_LEN ? len : UVC_XU_FW_LEN;
    }
    case UVC_GET_RES:
        memset(data, 0, len < UVC_XU_FW_LEN ? len : UVC_XU_FW_LEN);
        return len < UVC_XU_FW_LEN ? len : UVC_XU_FW_LEN;
    }
    return -1;
}

static const uint8_t uvc_guid_yuy2[16] = {
    'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
};

static int uvc_vs_descs(const UvcConf *c, uint8_t *buf, int *at, int *n)
{
    uint8_t *p = buf, *head;
    int f, i, k;

    *n = 0;
    at[(*n)++] = 0;
    head = p;
    memset(p, 0, 13 + UVC_FORMATS);
    p[0] = 13 + UVC_FORMATS, p[1] = CS_INTERFACE, p[2] = VS_INPUT_HEADER, p[3] = UVC_FORMATS;
    p[6] = 0x81;                   /* bEndpointAddress */
    p[8] = UVC_TERMINAL_OUT;        /* bTerminalLink */
    p[12] = 1;                      /* bControlSize; bmaControls 0 */
    p += 13 + UVC_FORMATS;
    for (f = 1; f <= UVC_FORMATS; f++) {
        at[(*n)++] = p - buf;
        if (f == 1) {
            memset(p, 0, 11);
            p[0] = 11, p[1] = CS_INTERFACE, p[2] = VS_FORMAT_MJPEG, p[3] = f, p[4] = c->nsizes;
            p[5] = 1;               /* bmFlags: fixed size samples */
            p[6] = c->def_size + 1;
            p += 11;
        } else {
            memset(p, 0, 27);
            p[0] = 27, p[1] = CS_INTERFACE, p[2] = VS_FORMAT_UNCOMPRESSED, p[3] = f, p[4] = c->nsizes;
            memcpy(p + 5, uvc_guid_yuy2, 16);
            p[21] = 16, p[22] = c->def_size + 1;
            p += 27;
        }
        for (i = 0; i < c->nsizes; i++) {
            const UvcSize *s = &c->sizes[i];
            uint32_t bits = (uint32_t)s->w * s->h * 16;

            at[(*n)++] = p - buf;
            memset(p, 0, 26 + 4 * c->nrates);
            p[0] = 26 + 4 * c->nrates, p[1] = CS_INTERFACE, p[2] = f == 1 ? VS_FRAME_MJPEG : VS_FRAME_UNCOMPRESSED;
            p[3] = i + 1;
            put16(p + 5, s->w);
            put16(p + 7, s->h);
            put32(p + 9, (uint32_t)((uint64_t)bits * 10000000 / c->intervals[c->nrates - 1]));
            put32(p + 13, (uint32_t)((uint64_t)bits * 10000000 / c->intervals[0]));
            put32(p + 17, uvc_frame_max(s));
            put32(p + 21, c->def_interval);
            p[25] = c->nrates;
            for (k = 0; k < c->nrates; k++) {
                put32(p + 26 + 4 * k, c->intervals[k]);
            }
            p += 26 + 4 * c->nrates;
        }
        at[(*n)++] = p - buf;       /* colours: BT.709 primaries and transfer, SMPTE 170M matrix */
        p[0] = 6, p[1] = CS_INTERFACE, p[2] = VS_COLORFORMAT, p[3] = 1, p[4] = 1, p[5] = 4;
        p += 6;
    }
    put16(head + 4, p - buf);       /* wTotalLength: all of them */
    return p - buf;
}

/* ---- PROBE / COMMIT ---- */

typedef struct UvcParams {
    int format;                     /* 1 MJPEG, 2 YUYV */
    int size;                       /* index into the sizes */
    uint32_t interval;
} UvcParams;

static uint32_t uvc_payload(const UvcConf *c, bool high)
{
    return c->iso ? (high ? UVC_ISO_HS : UVC_ISO_FS) : UVC_BULK_PAYLOAD;
}

static void uvc_probe_write(const UvcConf *c, const UvcParams *v, bool high, uint8_t *b)
{
    memset(b, 0, UVC_PROBE_LEN);
    put16(b, 1);                    /* bmHint: dwFrameInterval kept */
    b[2] = v->format;
    b[3] = v->size + 1;
    put32(b + 4, v->interval);
    put16(b + 8, 1);                /* wKeyFrameRate */
    put32(b + 18, uvc_frame_max(&c->sizes[v->size]));
    put32(b + 22, uvc_payload(c, high));
    put32(b + 26, UVC_CLOCK);
    b[30] = 3;                      /* bmFramingInfo: FID and EOF are used */
    b[31] = 1, b[32] = 1, b[33] = 1;
}

/* What the guest asked for (len bytes of a probe), made one the camera can do. */
static void uvc_probe_fit(const UvcConf *c, const uint8_t *b, int len, UvcParams *v)
{
    int k, best = 0;
    uint32_t want;

    if (len >= 3 && b[2] >= 1 && b[2] <= UVC_FORMATS) {
        v->format = b[2];
    }
    if (len >= 4 && b[3] >= 1 && b[3] <= c->nsizes) {
        v->size = b[3] - 1;
    }
    want = len >= 8 ? get32(b + 4) : 0;
    if (want) {             /* the nearest rate there is */
        for (k = 1; k < c->nrates; k++) {
            uint32_t d0 = c->intervals[best] > want ? c->intervals[best] - want : want - c->intervals[best];
            uint32_t d1 = c->intervals[k] > want ? c->intervals[k] - want : want - c->intervals[k];

            if (d1 < d0) {
                best = k;
            }
        }
        v->interval = c->intervals[best];
    }
}

static void uvc_params_default(const UvcConf *c, UvcParams *v)
{
    v->format = 1;
    v->size = c->def_size;
    v->interval = c->def_interval;
}

/* ---- payloads ---- */

typedef struct UvcTx {
    const uint8_t *frame;
    uint32_t len, off;              /* the frame, and how much of it is sent */
    uint8_t hdr[6];
    int hdr_len, hdr_off;           /* the payload's header, and how much of it is sent */
    uint32_t left;                  /* the payload's frame bytes still to send */
    bool busy, fid;
} UvcTx;

#define UVC_HDR_EOH         0x80
#define UVC_HDR_PTS         0x04
#define UVC_HDR_EOF         0x02
#define UVC_HDR_FID         0x01

static void uvc_payload_begin(UvcTx *t, uint32_t payload, uint32_t mps, uint32_t pts)
{
    uint32_t rest = t->len - t->off, n = rest < payload - 2 ? rest : payload - 2;
    bool last = n == rest;

    t->hdr_len = 2;
    /* A last payload shorter than the transfer ends with a short packet - unless it is a whole
     * number of packets: then the next payload's bytes would run on into this transfer.  Such a
     * payload gets a longer header (with a time stamp) instead. */
    if (last && 2 + n < payload && (2 + n) % mps == 0) {
        t->hdr_len = 6;
    }
    t->hdr[0] = t->hdr_len;
    t->hdr[1] = UVC_HDR_EOH | (t->fid ? UVC_HDR_FID : 0) | (last ? UVC_HDR_EOF : 0) | (t->hdr_len == 6 ? UVC_HDR_PTS : 0);
    if (t->hdr_len == 6) {
        put32(t->hdr + 2, pts);
    }
    t->hdr_off = 0;
    t->left = n;
}

static void uvc_tx_start(UvcTx *t, const uint8_t *frame, uint32_t len, uint32_t payload, uint32_t mps, uint32_t pts)
{
    t->frame = frame;
    t->len = len;
    t->off = 0;
    t->fid = !t->fid;
    t->busy = true;
    uvc_payload_begin(t, payload, mps, pts);
}

/*
 * Bulk: as much of the payload as fits into a transfer of `size` bytes.  The transfer ends where
 * the payload does (a short one, or exactly full); the next one begins the next payload.
 */
static uint32_t uvc_bulk_take(UvcTx *t, uint8_t *out, uint32_t size, uint32_t payload, uint32_t mps, uint32_t pts)
{
    uint32_t n = 0, k;

    if (!t->busy) {
        return 0;
    }
    k = t->hdr_len - t->hdr_off;
    k = k < size ? k : size;
    memcpy(out, t->hdr + t->hdr_off, k);
    t->hdr_off += k;
    n += k;
    k = t->left < size - n ? t->left : size - n;
    memcpy(out + n, t->frame + t->off, k);
    t->off += k;
    t->left -= k;
    n += k;
    if (t->hdr_off == t->hdr_len && !t->left) {
        if (t->off == t->len) {
            t->busy = false;
        } else {
            uvc_payload_begin(t, payload, mps, pts);
        }
    }
    return n;
}

/* Isochronous: one packet of at most `size` bytes, a header in each. */
static uint32_t uvc_iso_take(UvcTx *t, uint8_t *out, uint32_t size)
{
    uint32_t n;

    if (!t->busy || size < 3) {
        return 0;
    }
    n = t->len - t->off < size - 2 ? t->len - t->off : size - 2;
    out[0] = 2;
    out[1] = UVC_HDR_EOH | (t->fid ? UVC_HDR_FID : 0) | (t->off + n == t->len ? UVC_HDR_EOF : 0);
    memcpy(out + 2, t->frame + t->off, n);
    t->off += n;
    if (t->off == t->len) {
        t->busy = false;
    }
    return n + 2;
}

#ifndef SCRIBBLER_UVC_TEST

/* ---- the QEMU device ---- */

typedef struct UvcFrame {
    uint8_t *data;
    uint32_t len;
} UvcFrame;

struct UvcState {
    USBDevice dev;
    CharFrontend chr;
    char *res;
    uint32_t fps;
    char *transfer;
    char *identity;
    bool creality;

    UvcConf conf;
    /* the descriptors, made for this camera's sizes and rates */
    uint8_t vc_buf[96], vs_buf[1024];
    USBDescOther vc_other[4], vs_other[UVC_MAX_DESCS];
    USBDescIface ifs_full[3], ifs_high[3];
    USBDescEndpoint ep_full, ep_high;
    USBDescIfaceAssoc iad_full, iad_high;
    USBDescConfig conf_full, conf_high;
    USBDescDevice dev_full, dev_high;
    USBDesc desc;

    UvcParams probe, commit;
    bool committed;

    /* streaming */
    bool active;
    QEMUTimer *tick;
    int64_t last_in;                /* the guest's last IN (virtual ns) */
    USBPacket *held;                /* a bulk IN waiting for the next frame */
    UvcTx tx;
    UvcFrame sending, ready;        /* the frame on the wire (sent again while no new one comes), the next one */
    uint32_t pts;

    /* the run process */
    bool connected, asked;
    uint32_t seq;
    char line[128];
    int line_n;
    UvcFrame rx;
    uint32_t rx_got;
    bool in_frame;
    char note[96];

    uint64_t n_requests, n_new, n_same, n_none, n_sent, n_bytes, n_starts;
};

#define TYPE_SCRIBBLER_UVC "scribbler-uvc"
OBJECT_DECLARE_SIMPLE_TYPE(UvcState, SCRIBBLER_UVC)

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER, STR_VC, STR_VS };

static const USBDescStrings uvc_strings = {
    [STR_MANUFACTURER] = "scribbler",
    [STR_PRODUCT] = "scribbler camera",
    [STR_SERIALNUMBER] = "SCRIBBLERCAM1",
    [STR_VC] = "Video Control",
    [STR_VS] = "Video Streaming",
};

/* identity=creality: the name its v4l2 device gets says so (scripts look for CREALITY in it) */
static const USBDescStrings uvc_strings_creality = {
    [STR_MANUFACTURER] = "scribbler",
    [STR_PRODUCT] = "CREALITY CAM (scribbler)",
    [STR_SERIALNUMBER] = "SCRIBBLERCAM1",
    [STR_VC] = "Video Control",
    [STR_VS] = "Video Streaming",
};

static bool uvc_high(UvcState *s)
{
    return s->dev.speed == USB_SPEED_HIGH;
}

static uint32_t uvc_mps(UvcState *s)
{
    return s->conf.iso ? uvc_payload(&s->conf, uvc_high(s)) : (uvc_high(s) ? 512 : 64);
}

static int64_t uvc_interval_ns(UvcState *s)
{
    return (int64_t)(s->committed ? s->commit.interval : s->conf.def_interval) * 100;
}

static void uvc_say(UvcState *s, const char *text)
{
    if (s->connected) {
        qemu_chr_fe_write_all(&s->chr, (const uint8_t *)text, strlen(text));
    }
}

/* Asks the run process for the next picture, if it has none to give yet. */
static void uvc_ask(UvcState *s)
{
    const UvcParams *v = s->committed ? &s->commit : &s->probe;
    char t[96];

    if (!s->connected || s->asked) {
        return;
    }
    snprintf(t, sizeof(t), "want %u %s %u %u\n", ++s->seq, v->format == 1 ? "mjpeg" : "yuyv",
             s->conf.sizes[v->size].w, s->conf.sizes[v->size].h);
    s->asked = true;
    s->n_requests++;
    uvc_say(s, t);
}

static void uvc_stop(UvcState *s, const char *why)
{
    if (s->active) {
        s->active = false;
        timer_del(s->tick);
        uvc_say(s, "stop\n");
        snprintf(s->note, sizeof(s->note), "stopped: %s", why);
    }
    s->tx.busy = false;
}

static void uvc_complete_held(UvcState *s)
{
    USBPacket *p = s->held;
    uint8_t buf[UVC_BULK_PAYLOAD];
    uint32_t n;

    if (!p || !s->tx.busy) {
        return;
    }
    n = uvc_bulk_take(&s->tx, buf, MIN(p->iov.size, sizeof(buf)), UVC_BULK_PAYLOAD, uvc_mps(s), s->pts);
    usb_packet_copy(p, buf, n);
    s->n_bytes += n;
    p->status = USB_RET_SUCCESS;
    s->held = NULL;
    usb_packet_complete(&s->dev, p);
}

/* Once a frame interval while the guest reads: the next frame onto the wire, the next asked for. */
static void uvc_tick(void *opaque)
{
    UvcState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), iv = uvc_interval_ns(s);

    if (!s->active) {
        return;
    }
    if (!s->conf.iso && !s->held && now - s->last_in > 3 * iv + 50000000) {
        uvc_stop(s, "the guest stopped reading");
        return;
    }
    if (!s->tx.busy) {
        if (s->ready.data) {
            g_free(s->sending.data);
            s->sending = s->ready;
            s->ready = (UvcFrame) { 0 };
        }
        if (s->sending.data) {
            s->pts += iv / 1000 * 48;       /* (the camera's clock: 48 MHz) */
            uvc_tx_start(&s->tx, s->sending.data, s->sending.len, uvc_payload(&s->conf, uvc_high(s)), uvc_mps(s), s->pts);
            s->n_sent++;
        }
    }
    uvc_ask(s);
    uvc_complete_held(s);
    timer_mod(s->tick, now + iv);
}

static void uvc_start(UvcState *s)
{
    if (s->active) {
        return;
    }
    s->active = true;
    s->n_starts++;
    s->note[0] = 0;
    s->tx.busy = false;
    timer_mod(s->tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

/* ---- from the run process ---- */

static int uvc_can_receive(void *opaque)
{
    return 65536;
}

static void uvc_got_line(UvcState *s)
{
    unsigned long len;

    s->line[s->line_n] = 0;
    if (sscanf(s->line, "frame %lu", &len) == 1 && len > 0 && len <= 3840u * 2160 * 2) {
        g_free(s->rx.data);
        s->rx.data = g_malloc(len);
        s->rx.len = len;
        s->rx_got = 0;
        s->in_frame = true;
        return;
    }
    s->asked = false;
    if (!strcmp(s->line, "same")) {
        s->n_same++;
    } else if (!strncmp(s->line, "none", 4)) {
        s->n_none++;
        snprintf(s->note, sizeof(s->note), "%s", s->line[4] ? s->line + 5 : "no picture");
    }
}

static void uvc_receive(void *opaque, const uint8_t *buf, int size)
{
    UvcState *s = opaque;

    while (size > 0) {
        if (s->in_frame) {
            uint32_t k = MIN((uint32_t)size, s->rx.len - s->rx_got);

            memcpy(s->rx.data + s->rx_got, buf, k);
            s->rx_got += k;
            buf += k;
            size -= k;
            if (s->rx_got == s->rx.len) {
                s->in_frame = false;
                s->asked = false;
                g_free(s->ready.data);
                s->ready = s->rx;
                s->rx = (UvcFrame) { 0 };
                s->n_new++;
                s->note[0] = 0;
            }
            continue;
        }
        if (*buf == '\n') {
            uvc_got_line(s);
            s->line_n = 0;
        } else if (s->line_n < (int)sizeof(s->line) - 1) {
            s->line[s->line_n++] = *buf;
        }
        buf++;
        size--;
    }
}

static void uvc_event(void *opaque, QEMUChrEvent event)
{
    UvcState *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        g_autofree char *hello = g_strdup_printf("hello %s\n", DEVICE(s)->id ? DEVICE(s)->id : "camera");

        s->connected = true;
        s->asked = false;
        s->line_n = 0;
        s->in_frame = false;
        uvc_say(s, hello);             /* which camera this is: the run process serves them all on one socket */
    } else if (event == CHR_EVENT_CLOSED) {
        s->connected = false;
        s->asked = false;
        s->in_frame = false;
    }
}

/* ---- USB ---- */

static void uvc_handle_reset(USBDevice *dev)
{
    UvcState *s = SCRIBBLER_UVC(dev);

    uvc_stop(s, "reset");
    uvc_params_default(&s->conf, &s->probe);
    s->commit = s->probe;
    s->committed = false;
}

static void uvc_set_interface(USBDevice *dev, int iface, int alt_old, int alt_new)
{
    UvcState *s = SCRIBBLER_UVC(dev);

    if (iface != 1) {
        return;
    }
    if (s->conf.iso && alt_new > 0) {
        uvc_start(s);
    } else {
        uvc_stop(s, "alternate setting 0");
    }
}

static void uvc_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    UvcState *s = SCRIBBLER_UVC(dev);
    int req = request & 0xff, sel = value >> 8;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    if (request == (EndpointOutRequest | USB_REQ_CLEAR_FEATURE) && value == 0 && (index & 0x8f) == (USB_DIR_IN | 1)) {
        uvc_stop(s, "the guest stopped the stream");        /* uvcvideo's STREAMOFF in bulk mode */
        return;
    }
    if (s->creality && (request >> 8) == (USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_IN) && (index & 0xff) == 0 && (index >> 8) == UVC_XU_ID) {
        int n = uvc_xu_request(req, sel, data, length);

        if (n >= 0) {
            p->actual_length = n;
            return;
        }
    }
    if ((request >> 8) == (USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_IN) || (request >> 8) == (USB_TYPE_CLASS | USB_RECIP_INTERFACE)) {
        if ((index & 0xff) == 1 && (sel == VS_PROBE_CONTROL || sel == VS_COMMIT_CONTROL)) {
            UvcParams v;

            switch (req) {
            case UVC_SET_CUR:
                v = sel == VS_PROBE_CONTROL ? s->probe : s->commit;
                uvc_probe_fit(&s->conf, data, length, &v);
                if (sel == VS_PROBE_CONTROL) {
                    s->probe = v;
                } else {
                    s->commit = v;
                    s->committed = true;
                    s->tx.busy = false;     /* a new stream begins with a whole frame */
                    if (s->sending.data) {
                        g_free(s->sending.data);
                        s->sending = (UvcFrame) { 0 };
                    }
                    g_free(s->ready.data);
                    s->ready = (UvcFrame) { 0 };
                }
                p->actual_length = 0;
                return;
            case UVC_GET_CUR:
            case UVC_GET_MIN:
            case UVC_GET_MAX:
            case UVC_GET_DEF:
                if (req == UVC_GET_DEF || req == UVC_GET_MIN) {
                    uvc_params_default(&s->conf, &v);
                    if (req == UVC_GET_MIN) {
                        v.interval = s->conf.intervals[0];
                    }
                } else if (req == UVC_GET_MAX) {
                    uvc_params_default(&s->conf, &v);
                    v.interval = s->conf.intervals[s->conf.nrates - 1];
                } else {
                    v = sel == VS_PROBE_CONTROL ? s->probe : s->commit;
                }
                uvc_probe_write(&s->conf, &v, uvc_high(s), data);
                p->actual_length = MIN(length, UVC_PROBE_LEN);
                return;
            case UVC_GET_LEN:
                put16(data, UVC_PROBE_LEN);
                p->actual_length = MIN(length, 2);
                return;
            case UVC_GET_INFO:
                data[0] = 3;        /* GET and SET */
                p->actual_length = MIN(length, 1);
                return;
            }
        }
    }
    p->status = USB_RET_STALL;
}

static void uvc_handle_data(USBDevice *dev, USBPacket *p)
{
    UvcState *s = SCRIBBLER_UVC(dev);
    uint8_t buf[UVC_BULK_PAYLOAD];
    uint32_t n;

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }
    s->last_in = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->conf.iso) {
        if (!s->active) {
            p->status = USB_RET_SUCCESS;     /* (alternate setting 0 has no endpoint: not reached) */
            return;
        }
        n = uvc_iso_take(&s->tx, buf, MIN(p->iov.size, sizeof(buf)));
        usb_packet_copy(p, buf, n);
        s->n_bytes += n;
        return;
    }
    if (!s->active) {
        uvc_start(s);
    }
    if (s->tx.busy && !s->held) {
        n = uvc_bulk_take(&s->tx, buf, MIN(p->iov.size, sizeof(buf)), UVC_BULK_PAYLOAD, uvc_mps(s), s->pts);
        usb_packet_copy(p, buf, n);
        s->n_bytes += n;
        return;
    }
    if (s->held) {
        p->status = USB_RET_NAK;            /* (one is held already) */
        return;
    }
    s->held = p;
    p->status = USB_RET_ASYNC;
}

static void uvc_cancel_packet(USBDevice *dev, USBPacket *p)
{
    UvcState *s = SCRIBBLER_UVC(dev);

    if (s->held == p) {
        s->held = NULL;
    }
}

static char *uvc_get_status(Object *obj, Error **errp)
{
    UvcState *s = SCRIBBLER_UVC(obj);
    const UvcParams *v = s->committed ? &s->commit : &s->probe;

    return g_strdup_printf("{\"streaming\": %s, \"format\": \"%s\", \"width\": %u, \"height\": %u, \"fps\": %.2f, \"transfer\": \"%s\", "
                           "\"speed\": %d, \"connected\": %s, \"requests\": %" PRIu64 ", \"new\": %" PRIu64 ", \"same\": %" PRIu64
                           ", \"none\": %" PRIu64 ", \"sent\": %" PRIu64 ", \"bytes\": %" PRIu64 ", \"starts\": %" PRIu64
                           ", \"last_frame\": %u, \"note\": \"%s\", \"address\": %d}",
                           s->active ? "true" : "false", v->format == 1 ? "mjpeg" : "yuyv", s->conf.sizes[v->size].w, s->conf.sizes[v->size].h,
                           1e7 / v->interval, s->conf.iso ? "iso" : "bulk", uvc_high(s) ? 480 : 12, s->connected ? "true" : "false",
                           s->n_requests, s->n_new, s->n_same, s->n_none, s->n_sent, s->n_bytes, s->n_starts, s->sending.len, s->note, s->dev.addr);
}

static void uvc_make_desc(UvcState *s)
{
    int at[UVC_MAX_DESCS], n, i, k;
    const bool iso = s->conf.iso;

    uvc_vc_descs(s->vc_buf, at, &n, s->creality);
    for (i = 0; i < n; i++) {
        s->vc_other[i] = (USBDescOther) { .data = s->vc_buf + at[i] };
    }
    k = n;
    uvc_vs_descs(&s->conf, s->vs_buf, at, &n);
    assert(n <= UVC_MAX_DESCS);
    for (i = 0; i < n; i++) {
        s->vs_other[i] = (USBDescOther) { .data = s->vs_buf + at[i] };
    }
    s->ep_full = (USBDescEndpoint) { .bEndpointAddress = USB_DIR_IN | 1,
                                     .bmAttributes = iso ? (USB_ENDPOINT_XFER_ISOC | 0x04) : USB_ENDPOINT_XFER_BULK,
                                     .wMaxPacketSize = iso ? UVC_ISO_FS : 64, .bInterval = iso ? 1 : 0 };
    s->ep_high = s->ep_full;
    s->ep_high.wMaxPacketSize = iso ? UVC_ISO_HS : 512;
    for (i = 0; i < 2; i++) {
        USBDescIface *f = i ? s->ifs_high : s->ifs_full;
        USBDescEndpoint *ep = i ? &s->ep_high : &s->ep_full;

        f[0] = (USBDescIface) { .bInterfaceNumber = 0, .bInterfaceClass = UVC_CLASS_VIDEO, .bInterfaceSubClass = 1,
                                .iInterface = STR_VC, .ndesc = k, .descs = s->vc_other };
        f[1] = (USBDescIface) { .bInterfaceNumber = 1, .bInterfaceClass = UVC_CLASS_VIDEO, .bInterfaceSubClass = 2,
                                .iInterface = STR_VS, .ndesc = n, .descs = s->vs_other,
                                .bNumEndpoints = iso ? 0 : 1, .eps = iso ? NULL : ep };
        f[2] = (USBDescIface) { .bInterfaceNumber = 1, .bAlternateSetting = 1, .bInterfaceClass = UVC_CLASS_VIDEO,
                                .bInterfaceSubClass = 2, .iInterface = STR_VS, .bNumEndpoints = 1, .eps = ep };
    }
    s->iad_full = (USBDescIfaceAssoc) { .bFirstInterface = 0, .bInterfaceCount = 2, .bFunctionClass = UVC_CLASS_VIDEO,
                                        .bFunctionSubClass = 3, .iFunction = STR_PRODUCT, .nif = iso ? 3 : 2, .ifs = s->ifs_full };
    s->iad_high = s->iad_full;
    s->iad_high.ifs = s->ifs_high;
    s->conf_full = (USBDescConfig) { .bNumInterfaces = 2, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE,
                                     .bMaxPower = 250, .nif_groups = 1, .if_groups = &s->iad_full };
    s->conf_high = s->conf_full;
    s->conf_high.if_groups = &s->iad_high;
    s->dev_full = (USBDescDevice) { .bcdUSB = 0x0200, .bDeviceClass = UVC_CLASS_MISC, .bDeviceSubClass = 2,
                                    .bDeviceProtocol = 1, .bMaxPacketSize0 = 64, .bNumConfigurations = 1, .confs = &s->conf_full };
    s->dev_high = s->dev_full;
    s->dev_high.confs = &s->conf_high;
    s->desc = (USBDesc) { .id = { .idVendor = 0x1d6b, .idProduct = 0x0102, .bcdDevice = 0x0100,
                                  .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIALNUMBER },
                          .full = &s->dev_full, .high = &s->dev_high, .str = s->creality ? uvc_strings_creality : uvc_strings };
}

static void uvc_realize(USBDevice *dev, Error **errp)
{
    UvcState *s = SCRIBBLER_UVC(dev);
    char err[128];
    bool iso;

    if (s->identity && strcmp(s->identity, "generic") && strcmp(s->identity, "creality")) {
        error_setg(errp, "identity: generic or creality, not \"%s\"", s->identity);
        return;
    }
    s->creality = s->identity && !strcmp(s->identity, "creality");
    if (s->transfer && strcmp(s->transfer, "bulk") && strcmp(s->transfer, "iso")) {
        error_setg(errp, "transfer: bulk or iso, not \"%s\"", s->transfer);
        return;
    }
    iso = s->transfer && !strcmp(s->transfer, "iso");
    if (!uvc_conf_make(&s->conf, s->res, s->fps, iso, err, sizeof(err))) {
        error_setg(errp, "%s", err);
        return;
    }
    uvc_make_desc(s);
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, uvc_tick, s);
    qemu_chr_fe_set_handlers(&s->chr, uvc_can_receive, uvc_receive, uvc_event, NULL, s, NULL, true);
    uvc_handle_reset(dev);
}

static void uvc_unrealize(USBDevice *dev)
{
    UvcState *s = SCRIBBLER_UVC(dev);

    uvc_stop(s, "pulled out");
    timer_free(s->tick);
    qemu_chr_fe_deinit(&s->chr, false);
    g_free(s->sending.data);
    g_free(s->ready.data);
    g_free(s->rx.data);
}

static const Property uvc_properties[] = {
    DEFINE_PROP_CHR("chardev", UvcState, chr),
    DEFINE_PROP_STRING("res", UvcState, res),
    DEFINE_PROP_UINT32("fps", UvcState, fps, 15),
    DEFINE_PROP_STRING("transfer", UvcState, transfer),
    DEFINE_PROP_STRING("identity", UvcState, identity),
};

static void uvc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = uvc_realize;
    uc->unrealize = uvc_unrealize;
    uc->product_desc = "scribbler camera";
    uc->handle_attach = usb_desc_attach;   /* the descriptors of the speed it is attached at */
    uc->handle_reset = uvc_handle_reset;
    uc->handle_control = uvc_handle_control;
    uc->handle_data = uvc_handle_data;
    uc->cancel_packet = uvc_cancel_packet;
    uc->set_interface = uvc_set_interface;
    dc->desc = "A USB webcam (UVC 1.1, MJPEG and YUYV) whose pictures come from a socket, asked for only while the guest reads";
    dc->hotpluggable = true;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    device_class_set_props(dc, uvc_properties);
    object_class_property_add_str(oc, "status", uvc_get_status, NULL);
}

static const TypeInfo uvc_type_info = {
    .name = TYPE_SCRIBBLER_UVC,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(UvcState),
    .class_init = uvc_class_init,
};

static void uvc_register_types(void)
{
    type_register_static(&uvc_type_info);
}

type_init(uvc_register_types)

#else /* SCRIBBLER_UVC_TEST */

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* Walks the descriptors as uvcvideo does: every one's length, the header's total, the chain. */
static void check_vs(const UvcConf *c)
{
    uint8_t b[1024];
    int at[UVC_MAX_DESCS], n, len = uvc_vs_descs(c, b, at, &n), pos = 0, formats = 0, frames = 0, i;

    CHECK((int)get16(b + 4) == len);
    CHECK(b[3] == UVC_FORMATS && b[8] == UVC_TERMINAL_OUT && b[6] == 0x81);
    for (i = 0; i < n; i++) {
        CHECK(at[i] == pos);
        CHECK(b[pos] >= 3 && b[pos + 1] == CS_INTERFACE);
        if (b[pos + 2] == VS_FORMAT_MJPEG || b[pos + 2] == VS_FORMAT_UNCOMPRESSED) {
            formats++;
            CHECK(b[pos + 4] == c->nsizes);
        }
        if (b[pos + 2] == VS_FRAME_MJPEG || b[pos + 2] == VS_FRAME_UNCOMPRESSED) {
            const uint8_t *f = b + pos;
            frames++;
            CHECK(f[0] == 26 + 4 * f[25]);
            CHECK(get32(f + 21) == c->def_interval);
            CHECK(get32(f + 17) == (uint32_t)get16(f + 5) * get16(f + 7) * 2);
        }
        pos += b[pos];
    }
    CHECK(pos == len && formats == 2 && frames == 2 * c->nsizes);
}

int main(void)
{
    UvcConf c;
    UvcParams v;
    UvcTx t = { 0 };
    char err[128];
    uint8_t b[256], probe[UVC_PROBE_LEN], *frame, *got, buf[UVC_BULK_PAYLOAD];
    int at[8], n, len;
    uint32_t sizes[] = { 512, 16384, 4096, 64, 1000 }, k, pos, i;
    int round;

    /* sizes and rates */
    CHECK(uvc_conf_make(&c, NULL, 15, false, err, sizeof(err)));
    CHECK(c.nsizes == 3 && c.def_size == 1 && c.nrates == 3 && c.def_interval == 666666);
    CHECK(c.intervals[0] == 666666 && c.intervals[1] == 1000000 && c.intervals[2] == 2000000);    /* 15, 10, 5: no 30 */
    CHECK(uvc_conf_make(&c, NULL, 30, false, err, sizeof(err)));
    CHECK(c.nrates == 4 && c.intervals[0] == 333333 && c.intervals[1] == 666666 && c.def_interval == 333333);
    CHECK(uvc_conf_make(&c, NULL, 1, false, err, sizeof(err)) && c.nrates == 1 && c.intervals[0] == 10000000);
    CHECK(uvc_conf_make(&c, "800x600", 20, false, err, sizeof(err)));
    CHECK(c.nsizes == 4 && c.def_size == 1 && c.sizes[1].w == 800 && c.sizes[2].w == 1280);
    CHECK(c.nrates == 4 && c.intervals[0] == 500000 && c.intervals[1] == 666666 && c.def_interval == 500000);
    CHECK(!uvc_conf_make(&c, "1280", 15, false, err, sizeof(err)));
    CHECK(!uvc_conf_make(&c, "1280x720", 60, false, err, sizeof(err)));
    CHECK(!uvc_conf_make(&c, "641x480", 15, false, err, sizeof(err)));
    CHECK(uvc_conf_make(&c, "3840x2160", 5, false, err, sizeof(err)) && c.def_size == 3);

    /* descriptors */
    len = uvc_vc_descs(b, at, &n, false);
    CHECK(n == 3 && len == 40 && (int)get16(b + 5) == len && get16(b + 3) == 0x0110);
    CHECK(b[at[1] + 2] == VC_INPUT_TERMINAL && get16(b + at[1] + 4) == 0x0201 && b[at[1]] == 18);
    CHECK(b[at[2] + 2] == VC_OUTPUT_TERMINAL && b[at[2] + 7] == b[at[1] + 3]);
    /* identity=creality: camera -> extension unit 3 (control 12) -> output, as uvcvideo chains them */
    len = uvc_vc_descs(b, at, &n, true);
    CHECK(n == 4 && len == 67 && (int)get16(b + 5) == len);
    CHECK(b[at[2] + 2] == VC_EXTENSION_UNIT && b[at[2]] == 27 && b[at[2] + 3] == UVC_XU_ID);
    CHECK(b[at[2] + 21] == 1 && b[at[2] + 22] == UVC_TERMINAL_CAMERA && b[at[2] + 23] == 2);
    CHECK(get16(b + at[2] + 24) == 1u << 11 && b[at[2]] == 24 + 1 + 2);
    CHECK(b[at[3] + 2] == VC_OUTPUT_TERMINAL && b[at[3] + 7] == UVC_XU_ID);
    {
        uint8_t v[64];
        char fw[61] = { 0 };

        CHECK(uvc_xu_request(UVC_GET_INFO, 12, v, 1) == 1 && v[0] == 1);
        CHECK(uvc_xu_request(UVC_GET_LEN, 12, v, 2) == 2 && get16(v) == 60);
        CHECK(uvc_xu_request(UVC_GET_CUR, 12, v, 60) == 60);
        memcpy(fw, v, 60);
        /* what auto_uvc.sh cuts out of it: the maker at 15 (9), the version at 25 (6) */
        CHECK(!strncmp(fw + 15, "CCX2F3299", 9) && !strncmp(fw + 25, "000100", 6) && !strchr(fw, ' ') && strlen(fw) == 31);
        CHECK(uvc_xu_request(UVC_GET_CUR, 15, v, 60) == -1);
    }
    uvc_conf_make(&c, NULL, 15, false, err, sizeof(err));
    check_vs(&c);
    uvc_conf_make(&c, "800x600", 20, true, err, sizeof(err));
    check_vs(&c);

    /* PROBE / COMMIT */
    uvc_conf_make(&c, NULL, 15, false, err, sizeof(err));
    uvc_params_default(&c, &v);
    uvc_probe_write(&c, &v, true, probe);
    CHECK(probe[2] == 1 && probe[3] == 2 && get32(probe + 4) == 666666);
    uvc_conf_make(&c, NULL, 30, false, err, sizeof(err));     /* (a camera set to 30 for the rest) */
    CHECK(get32(probe + 18) == 1280 * 720 * 2 && get32(probe + 22) == UVC_BULK_PAYLOAD && probe[31] == 1);
    memset(b, 0, sizeof(b));
    b[2] = 2, b[3] = 1;
    put32(b + 4, 333000);           /* about 30 */
    uvc_probe_fit(&c, b, 26, &v);   /* (a UVC 1.0 host's 26 bytes) */
    CHECK(v.format == 2 && v.size == 0 && v.interval == 333333);
    b[2] = 9, b[3] = 7;
    put32(b + 4, 0);
    uvc_probe_fit(&c, b, 34, &v);   /* nonsense: kept as it was */
    CHECK(v.format == 2 && v.size == 0 && v.interval == 333333);
    put32(b + 4, 2100000);
    uvc_probe_fit(&c, b, 34, &v);
    CHECK(v.interval == 2000000);
    uvc_conf_make(&c, NULL, 15, true, err, sizeof(err));
    uvc_probe_write(&c, &v, true, probe);
    CHECK(get32(probe + 22) == UVC_ISO_HS);

    /* bulk payloads: a frame comes out whole through transfers of any size, every payload
     * starting with a header, the frame's last one marked EOF; a payload never runs on into
     * the next transfer */
    for (round = 0; round < 5; round++) {
        uint32_t flen = round == 0 ? 100000 : round == 1 ? 16382 : round == 2 ? 16384 * 3 : round == 3 ? 510 : 16382 + 512;
        uint32_t size = sizes[round], plen = 0, pdone = 0;
        bool fid = !t.fid, eof = false, ended = true;

        frame = malloc(flen);
        got = malloc(flen);
        for (i = 0; i < flen; i++) {
            frame[i] = i * 7 + round;
        }
        uvc_tx_start(&t, frame, flen, UVC_BULK_PAYLOAD, 512, 1234);
        pos = 0;
        while (t.busy) {
            k = uvc_bulk_take(&t, buf, size, UVC_BULK_PAYLOAD, 512, 1234);
            CHECK(k > 0);
            if (ended) {            /* a payload begins: its header */
                CHECK(buf[0] == 2 || buf[0] == 6);
                CHECK((buf[1] & UVC_HDR_FID) == (fid ? 1 : 0) && (buf[1] & UVC_HDR_EOH));
                CHECK(!eof);
                eof = buf[1] & UVC_HDR_EOF;
                memcpy(got + pos, buf + buf[0], k - buf[0]);
                pos += k - buf[0];
                plen = k;
                pdone = 0;
            } else {
                memcpy(got + pos, buf, k);
                pos += k;
                plen += k;
            }
            pdone = plen;
            /* the transfer ends the payload when short, or when the payload is full */
            ended = k < size || pdone == UVC_BULK_PAYLOAD;
            if (!ended) {
                CHECK(k == size);
            }
            CHECK(!(ended && k == size && k % 512 == 0 && pdone != UVC_BULK_PAYLOAD && size > k));
        }
        CHECK(eof && ended && pos == flen && !memcmp(frame, got, flen));
        if (fails) {
            printf("  round %d: frame %u, transfers of %u\n", round, flen, size);
        }
        free(frame);
        free(got);
    }
    /* the last payload's length is never a whole number of packets short of the transfer */
    for (i = 1; i < 40000; i += 37) {
        uint32_t last;
        frame = calloc(i, 1);
        uvc_tx_start(&t, frame, i, UVC_BULK_PAYLOAD, 512, 0);
        last = 0;
        while (t.busy) {
            last = uvc_bulk_take(&t, buf, UVC_BULK_PAYLOAD, UVC_BULK_PAYLOAD, 512, 0);
        }
        CHECK(last == UVC_BULK_PAYLOAD || last % 512 != 0);
        free(frame);
    }
    /* isochronous packets: a header in each, EOF on the last */
    frame = malloc(3000);
    for (i = 0; i < 3000; i++) {
        frame[i] = i;
    }
    uvc_tx_start(&t, frame, 3000, 1024, 1024, 0);
    pos = 0;
    while (t.busy) {
        k = uvc_iso_take(&t, buf, 1024);
        CHECK(buf[0] == 2 && k <= 1024);
        CHECK(!memcmp(buf + 2, frame + pos, k - 2));
        pos += k - 2;
        CHECK(!!(buf[1] & UVC_HDR_EOF) == (pos == 3000));
    }
    CHECK(pos == 3000 && uvc_iso_take(&t, buf, 1024) == 0);
    free(frame);

    printf("%s\n", fails ? "FAILED" : "scribbler_uvc: all checks passed");
    return fails != 0;
}

#endif
