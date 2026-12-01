/*
 * Ingenic X2000E: the display controller (DPU), shown as the emulator's screen.
 *
 * Software gives the controller a chain of frame descriptors (up to four layers each, the
 * "composer") or a chain of plain frame buffers (the "simple read" path), starts it, and gets
 * "frame done" events back.  Here a timer plays the panel's refresh; at each one the current
 * descriptor is taken, the events it asks for are raised, and the chain moves on.  The picture
 * is drawn from the descriptor when the window refreshes.
 *
 * Layouts: Ingenic's kernel driver (drivers/video/fbdev/ingenic/fb_stage: dpu_reg.h,
 * dpu_dma_desc.h).  Writeback: a frame descriptor with wb_en and without direct_en is composed
 * into memory, not shown (32 bits a pixel only).  Not modelled: the layers' own rotation, the
 * colour-space registers (video layers use fixed BT.601), the controller's own address
 * translation, MIPI and "smart" panels.  The separate rotator unit is at the end of this file.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "ui/console.h"
#include "x2000.h"

#define DC_FRM_CFG_ADDR     0x0000
#define DC_FRM_CFG_CTRL     0x0004
#define DC_RDMA_CHAIN_ADDR  0x1000
#define DC_RDMA_CHAIN_CTRL  0x1004
#define DC_CTRL             0x2000
#define DC_ST               0x2004
#define DC_CLR_ST           0x2008
#define DC_INTC             0x200c
#define DC_INT_FLAG         0x2010
#define DC_FRM_DES          0x2100
#define DC_RDMA_DES         0x2114
#define DC_FRM_CHAIN_SITE   0x2200
#define DC_RDMA_CHAIN_SITE  0x2204
#define DC_TFT_HDE          0x9008
#define DC_TFT_VDE          0x900c

#define ST_DISP_END         (1u << 17)
#define ST_CMP_START        (1u << 14)
#define ST_CMP_END          (1u << 9)
#define ST_STOP_SRD_ACK     (1u << 7)
#define ST_STOP_CMP_ACK     (1u << 6)
#define ST_DIRECT_WORKING   (1u << 4)
#define ST_SRD_WORKING      (1u << 3)
#define ST_SRD_START        (1u << 2)
#define ST_SRD_END          (1u << 1)
#define ST_WORKING          (1u << 0)
#define ST_EVENTS           (0x8003ffc6u)

#define X2000_IRQ_LCD       31
#define REFRESH_HZ          60

typedef struct X2000Dpu {
    X2000State *s;
    MemoryRegion io;
    QemuConsole *con;
    uint32_t *pic;                  /* the panel's picture, before it is turned for the window */
    uint32_t *pic_shown;            /* ... and as the window has it */
    int pic_w, pic_h, turn_shown;
    QEMUTimer *vsync;
    uint32_t reg[0x10000 / 4];
    uint32_t st;                    /* event flags */
    bool cmp, srd;                  /* which path runs */
    uint32_t frame, chain;          /* descriptor being shown / next one to take */
    uint32_t shown, shown_srd;      /* what the window draws from (0: nothing) */
    bool shown_is_srd;
    uint32_t wb;                    /* frame descriptor to compose into memory (0: none) */
} X2000Dpu;

static void dpu_irq(X2000Dpu *d)
{
    qemu_set_irq(d->s->irq[X2000_IRQ_LCD], !!(d->st & d->reg[DC_INTC >> 2]));
}

static void dpu_read_mem(hwaddr addr, void *buf, size_t len)
{
    if (address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len) != MEMTX_OK) {
        memset(buf, 0, len);
    }
}

static void dpu_writeback(X2000Dpu *d);

static void dpu_vsync(void *opaque)
{
    X2000Dpu *d = opaque;
    uint32_t desc[11];

    if (d->wb) {
        /* a frame composed into memory, not shown (the simple-read chain goes on showing) */
        dpu_writeback(d);
    }
    if (d->cmp) {
        dpu_read_mem(d->frame, desc, sizeof(desc));
        d->shown = d->frame;
        d->shown_is_srd = false;
        /* the descriptor names the events it wants: composing begun and ended, frame shown */
        d->st |= desc[10] & (ST_CMP_START | ST_CMP_END | ST_DISP_END | (1u << 15));
        if (desc[2] & 1) {                      /* "stop" */
            d->cmp = false;
        } else if (desc[2] & 8) {               /* go on with the simple-read chain */
            d->cmp = false;
            d->srd = true;
        } else {
            d->frame = desc[0];
        }
    } else if (d->srd) {
        dpu_read_mem(d->chain, desc, 5 * 4);
        d->shown_srd = d->chain;
        d->shown_is_srd = true;
        d->st |= desc[4] & (ST_SRD_START | ST_SRD_END | ST_DISP_END);
        uint32_t ctrl = 0;

        dpu_read_mem(d->reg[DC_FRM_CFG_ADDR >> 2] + 8, &ctrl, 4);
        if ((desc[3] & 2) && (le32_to_cpu(ctrl) & 6) == 2) {
            /* the composer only writes frames back (the rotator's pictures): showing goes on */
            d->chain = desc[0];
        } else if (desc[3] & 2) {               /* go on with the composer */
            d->srd = false;
            d->cmp = true;
        } else if (!(desc[3] & 1)) {            /* not the end of the chain */
            d->chain = desc[0];
        }
    }
    dpu_irq(d);
    if (d->cmp || d->srd || d->wb) {
        timer_mod(d->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / REFRESH_HZ);
    }
}

static void dpu_kick(X2000Dpu *d)
{
    if (!timer_pending(d->vsync)) {
        timer_mod(d->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / REFRESH_HZ);
    }
}

static uint64_t dpu_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000Dpu *d = opaque;

    switch (addr) {
    case DC_ST:
        return d->st | (d->cmp ? ST_WORKING | ST_DIRECT_WORKING : 0) | (d->srd ? ST_WORKING | ST_SRD_WORKING : 0);
    case DC_INT_FLAG:
        return d->st & d->reg[DC_INTC >> 2];
    case DC_FRM_CHAIN_SITE: case DC_FRM_DES:
        return d->frame;
    case DC_RDMA_CHAIN_SITE: case DC_RDMA_DES:
        return d->chain;
    }
    return d->reg[addr >> 2];
}

static void dpu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000Dpu *d = opaque;

    d->reg[addr >> 2] = val;
    switch (addr) {
    case DC_FRM_CFG_CTRL:
        if (val & 1) {
            uint32_t ctrl;

            /*
             * A frame that is written back to memory and not shown (FrameCtrl wb_en without
             * direct_en): the CFS-C line's Linux 5.10 composes each frame so, has the rotator
             * turn it, and shows the result through the simple-read chain, which runs on.
             */
            dpu_read_mem(d->reg[DC_FRM_CFG_ADDR >> 2] + 8, &ctrl, 4);
            ctrl = le32_to_cpu(ctrl);
            if ((ctrl & 6) == 2) {
                d->wb = d->reg[DC_FRM_CFG_ADDR >> 2];
                dpu_kick(d);
                break;
            }
            d->frame = d->reg[DC_FRM_CFG_ADDR >> 2];
            d->cmp = true;
            d->srd = false;
            dpu_kick(d);
        }
        break;
    case DC_RDMA_CHAIN_CTRL:
        if (val & 1) {
            d->chain = d->reg[DC_RDMA_CHAIN_ADDR >> 2];
            d->srd = true;
            d->cmp = false;
            dpu_kick(d);
        }
        break;
    case DC_CTRL:
        /*
         * Stop the composer (bits 0, 3) or the simple-read chain (bits 1, 4).  The "general"
         * stop (bits 3, 4: at the frame's end) is answered with an event; the "quick" one
         * (bits 0, 1) is not - Ingenic's driver polls the "working" bits after it (fb_stage/
         * dpu_ctrl.c, dpu_reg.h: "STOP_CMP_ACK: display channel general stop").  Creality's
         * driver blanks the screen with a quick stop, has the events enabled and no code to
         * clear them: an event here kept one CPU in the interrupt handler for good.
         */
        if (val & 0x09) {
            d->cmp = false;
            if (val & 0x08) {
                d->st |= ST_STOP_CMP_ACK;
            }
        }
        if (val & 0x12) {
            d->srd = false;
            if (val & 0x10) {
                d->st |= ST_STOP_SRD_ACK;
            }
        }
        dpu_irq(d);
        break;
    case DC_CLR_ST:
        d->st &= ~(uint32_t)val;
        dpu_irq(d);
        break;
    case DC_INTC:
        dpu_irq(d);
        break;
    }
}

static const MemoryRegionOps dpu_ops = {
    .read = dpu_read, .write = dpu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- drawing ---- */

enum { FMT_555 = 0, FMT_1555 = 1, FMT_565 = 2, FMT_888 = 4, FMT_8888 = 5, FMT_NV12 = 8, FMT_NV21 = 9 };

/* the three colour components of a pixel can sit in any order */
static uint32_t reorder(uint32_t rgb, unsigned color)
{
    uint8_t c[3] = { rgb >> 16, rgb >> 8, rgb };
    static const uint8_t order[6][3] = { {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0} };

    if (!color || color > 5) {
        return rgb;
    }
    return (rgb & 0xff000000) | c[order[color][0]] << 16 | c[order[color][1]] << 8 | c[order[color][2]];
}

static inline uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* One line of a layer as ARGB. */
static void fetch_line(uint32_t *out, unsigned w, unsigned y, unsigned fmt, unsigned color,
                       uint32_t buf, uint32_t stride, uint32_t uv_buf, uint32_t uv_stride)
{
    g_autofree uint8_t *raw = g_malloc(w * 4);
    g_autofree uint8_t *uv = NULL;
    unsigned x;

    switch (fmt) {
    case FMT_565: case FMT_555: case FMT_1555:
        dpu_read_mem(buf + (hwaddr)y * stride * 2, raw, w * 2);
        for (x = 0; x < w; x++) {
            unsigned p = raw[2 * x] | raw[2 * x + 1] << 8, r, g, b, a = 255;

            if (fmt == FMT_565) {
                r = p >> 11; g = (p >> 5) & 0x3f; b = p & 0x1f;
                r = r << 3 | r >> 2; g = g << 2 | g >> 4; b = b << 3 | b >> 2;
            } else {
                r = (p >> 10) & 0x1f; g = (p >> 5) & 0x1f; b = p & 0x1f;
                r = r << 3 | r >> 2; g = g << 3 | g >> 2; b = b << 3 | b >> 2;
                a = fmt == FMT_1555 && !(p & 0x8000) ? 0 : 255;
            }
            out[x] = reorder(a << 24 | r << 16 | g << 8 | b, color);
        }
        break;
    case FMT_NV12: case FMT_NV21:
        uv = g_malloc(w + 2);
        dpu_read_mem(buf + (hwaddr)y * stride, raw, w);
        dpu_read_mem(uv_buf + (hwaddr)(y / 2) * uv_stride, uv, w + 1);
        for (x = 0; x < w; x++) {
            int yy = raw[x] - 16, u = uv[(x & ~1) + (fmt == FMT_NV21)] - 128, v = uv[(x & ~1) + (fmt == FMT_NV12)] - 128;

            out[x] = 0xff000000 | clamp8((298 * yy + 409 * v + 128) >> 8) << 16 |
                     clamp8((298 * yy - 100 * u - 208 * v + 128) >> 8) << 8 |
                     clamp8((298 * yy + 516 * u + 128) >> 8);
        }
        break;
    default:                                    /* 32 bits a pixel */
        dpu_read_mem(buf + (hwaddr)y * stride * 4, raw, w * 4);
        for (x = 0; x < w; x++) {
            uint32_t p = ldl_le_p(raw + 4 * x);

            out[x] = reorder(fmt == FMT_8888 ? p : p | 0xff000000, color);
        }
    }
}

static void draw_layer(X2000Dpu *d, const uint32_t *l, bool scaled)
{
    unsigned sw = l[0] & 0xfff, sh = (l[0] >> 16) & 0xfff;
    unsigned tw = scaled ? l[3] & 0xfff : sw, th = scaled ? (l[3] >> 16) & 0xfff : sh;
    unsigned px = l[6] & 0xfff, py = (l[6] >> 16) & 0xfff;
    unsigned fmt = (l[1] >> 16) & 0xf, color = (l[1] >> 10) & 7;
    unsigned galpha = l[1] & 0x2000 ? l[1] & 0xff : 255;
    int W = d->pic_w, H = d->pic_h;
    g_autofree uint32_t *line = NULL;
    unsigned x, y, last = ~0u;

    if (!sw || !sh || !tw || !th || !l[2]) {
        return;
    }
    line = g_new(uint32_t, sw);
    for (y = 0; y < th && py + y < H; y++) {
        unsigned sy = (uint64_t)y * sh / th;
        uint32_t *dst = d->pic + (py + y) * W;

        if (sy != last) {
            fetch_line(line, sw, sy, fmt, color, l[2], l[9], l[10], l[11]);
            last = sy;
        }
        for (x = 0; x < tw && px + x < W; x++) {
            uint32_t p = line[(uint64_t)x * sw / tw];
            unsigned a = (p >> 24) * galpha / 255;

            if (a == 255) {
                dst[px + x] = p;
            } else if (a) {
                uint32_t q = dst[px + x];
                unsigned r = (((p >> 16) & 0xff) * a + ((q >> 16) & 0xff) * (255 - a)) / 255;
                unsigned g = (((p >> 8) & 0xff) * a + ((q >> 8) & 0xff) * (255 - a)) / 255;
                unsigned b = ((p & 0xff) * a + (q & 0xff) * (255 - a)) / 255;

                dst[px + x] = 0xff000000 | r << 16 | g << 8 | b;
            }
        }
    }
}

/*
 * The frame descriptor d->wb composed into its writeback buffer (32 bits a pixel, stride in
 * pixels; wb_format 0 is the only one seen), its events raised; the chain followed unless the
 * descriptor says "stop".
 */
static void dpu_writeback(X2000Dpu *d)
{
    uint32_t f[11], l[12];
    uint32_t *keep = d->pic;
    int keep_w = d->pic_w, keep_h = d->pic_h, w, h, stride, z, n, y;

    dpu_read_mem(d->wb, f, sizeof(f));
    w = f[1] & 0xfff;
    h = (f[1] >> 16) & 0xfff;
    stride = f[4] ? f[4] : w;
    if (w > 0 && h > 0 && stride >= w && f[3]) {
        d->pic = g_new0(uint32_t, w * h);
        d->pic_w = w;
        d->pic_h = h;
        for (z = 0; z < 4; z++) {               /* bottom to top */
            for (n = 0; n < 4; n++) {
                if ((f[9] >> (4 + n) & 1) && ((f[9] >> (8 + 2 * n)) & 3) == z) {
                    dpu_read_mem(f[5 + n], l, sizeof(l));
                    draw_layer(d, l, f[9] >> n & 1);
                }
            }
        }
        for (y = 0; y < h * w; y++) {
            d->pic[y] |= 0xff000000;            /* the written frame has no transparency */
        }
        for (y = 0; y < h; y++) {
            address_space_write(&address_space_memory, f[3] + (hwaddr)y * stride * 4, MEMTXATTRS_UNSPECIFIED,
                                d->pic + y * w, w * 4);
        }
        g_free(d->pic);
        d->pic = keep;
        d->pic_w = keep_w;
        d->pic_h = keep_h;
    }
    d->st |= f[10] & (ST_CMP_START | ST_CMP_END | ST_DISP_END | (1u << 15));
    d->wb = (f[2] & 1) ? 0 : f[0];
}

static bool dpu_update(void *opaque)
{
    X2000Dpu *d = opaque;
    DisplaySurface *surf;
    uint32_t hde = d->reg[DC_TFT_HDE >> 2], vde = d->reg[DC_TFT_VDE >> 2];
    int w = (hde & 0xfff) - ((hde >> 16) & 0xfff), h = (vde & 0xfff) - ((vde >> 16) & 0xfff);
    uint32_t f[11] = { 0 }, l[12], srd[5];
    int z, n, x, y, turn, sw, sh;

    if (!d->shown_is_srd && d->shown) {
        dpu_read_mem(d->shown, f, sizeof(f));
        if (w <= 0 || h <= 0) {                 /* panel timing not set: take the frame's size */
            w = f[1] & 0xfff;
            h = (f[1] >> 16) & 0xfff;
        }
    }
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) {
        w = 480;
        h = 272;
    }
    if (d->pic_w != w || d->pic_h != h) {
        d->pic = g_renew(uint32_t, d->pic, w * h);
        d->pic_shown = g_renew(uint32_t, d->pic_shown, w * h);
        d->pic_w = w;
        d->pic_h = h;
        d->turn_shown = -1;
    }
    memset(d->pic, 0, sizeof(uint32_t) * w * h);

    if (d->shown_is_srd && d->shown_srd) {
        dpu_read_mem(d->shown_srd, srd, sizeof(srd));
        memset(l, 0, sizeof(l));
        l[0] = h << 16 | w;
        l[1] = ((srd[3] >> 19) & 0xf) << 16 | ((srd[3] >> 16) & 7) << 10;
        l[2] = srd[1];
        l[9] = srd[2];
        draw_layer(d, l, false);
    } else if (d->shown) {
        for (z = 0; z < 4; z++) {               /* bottom to top */
            for (n = 0; n < 4; n++) {
                if ((f[9] >> (4 + n) & 1) && ((f[9] >> (8 + 2 * n)) & 3) == z) {
                    dpu_read_mem(f[5 + n], l, sizeof(l));
                    draw_layer(d, l, f[9] >> n & 1);
                }
            }
        }
    }

    /*
     * To the window, turned as the machine's "rotate" says - if anything changed: drawing the
     * window is the emulator's main thread at work, with the lock the processors need.
     */
    turn = d->s->rotate / 90;
    if (turn == d->turn_shown && !memcmp(d->pic, d->pic_shown, sizeof(uint32_t) * w * h)) {
        return true;
    }
    memcpy(d->pic_shown, d->pic, sizeof(uint32_t) * w * h);
    d->turn_shown = turn;
    sw = turn & 1 ? h : w;
    sh = turn & 1 ? w : h;
    surf = qemu_console_surface(d->con);
    if (surface_width(surf) != sw || surface_height(surf) != sh) {
        qemu_console_resize(d->con, sw, sh);
        surf = qemu_console_surface(d->con);
    }
    for (y = 0; y < sh; y++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(surf) + y * surface_stride(surf));
        const uint32_t *src;

        switch (turn) {
        case 0:
            memcpy(dst, d->pic + y * w, sizeof(uint32_t) * w);
            break;
        case 1:                                 /* the picture's left edge is the window's top */
            for (x = 0, src = d->pic + (h - 1) * w + y; x < sw; x++, src -= w) {
                dst[x] = *src;
            }
            break;
        case 2:
            for (x = 0, src = d->pic + (h - 1 - y) * w + w - 1; x < sw; x++, src--) {
                dst[x] = *src;
            }
            break;
        default:
            for (x = 0, src = d->pic + w - 1 - y; x < sw; x++, src += w) {
                dst[x] = *src;
            }
        }
    }
    qemu_console_update_full(d->con);
    return true;
}

static void dpu_invalidate(void *opaque)
{
    X2000Dpu *d = opaque;

    d->turn_shown = -1;             /* draw the next picture whatever it is */
}

static const GraphicHwOps dpu_gfx_ops = {
    .invalidate = dpu_invalidate,
    .gfx_update = dpu_update,
};

void x2000_dpu_reset(X2000State *s)
{
    X2000Dpu *d = s->dpu;

    memset(d->reg, 0, sizeof(d->reg));
    d->reg[0x2014 >> 2] = 0x00cf0000;           /* reset values seen on a board: clock-gate enables */
    d->reg[0x8000 >> 2] = 0x000000e0;
    d->st = 0;
    d->cmp = d->srd = d->shown_is_srd = false;
    d->frame = d->chain = d->shown = d->shown_srd = d->wb = 0;
    timer_del(d->vsync);
    dpu_irq(d);
}

/*
 * ---- the rotator (0x13070000, interrupt 29) ----
 *
 * A memory-to-memory unit that turns a picture by 0, 90, 180 or 270 degrees.  The CFS-C
 * line's Linux 5.10 uses it for every frame: its soc_fb.ko (is_rotated=1, rotator_angle=1)
 * gives programs an 800 x 480 frame buffer and has each frame turned into the 480 x 800
 * panel's, and boot_display does the same through /dev/jz_rotator.  Layout, read from that
 * firmware's soc_rotator.ko (no source): registers 0x00 descriptor address, 0x04 height << 16 |
 * width, 0x08 configuration (angle bits 4-5, 1 = 90 degrees; flips bits 6, 7; destination
 * format bits 12-14; source format bits 24-27), 0x0c control (bit 0 start), 0x10 status
 * (bit 2 frame end, bit 1 stop acknowledged), 0x14 write 1 to clear, 0x18 interrupt enable.
 * Descriptor (0x20 bytes): next, source address, source stride (pixels), 1, destination
 * address, destination stride (pixels), flags.  The whole frame is done when started.
 * The direction of a quarter turn is taken as clockwise: the K1's window turns the panel's
 * picture back by 270 degrees, as for the older firmware that turned its pictures itself.
 */
typedef struct X2000Rot {
    X2000State *s;
    MemoryRegion io;
    uint32_t reg[0x40 / 4];
    uint32_t st;
} X2000Rot;

#define ROT_IRQ     29

static void rot_irq(X2000Rot *r)
{
    qemu_set_irq(r->s->irq[ROT_IRQ], !!(r->st & r->reg[0x18 >> 2] & 6));
}

/* bytes per pixel of the unit's own format numbers (soc_rotator.ko's tables) */
static int rot_src_bpp(unsigned f)
{
    return f == 4 || f == 5 ? 4 : f == 6 ? 1 : 2;
}

static int rot_dst_bpp(unsigned f)
{
    return f == 0 ? 4 : f == 4 ? 1 : 2;
}

static uint32_t rot_pixel(const uint8_t *p, int from, int to)
{
    uint32_t v = from == 4 ? ldl_le_p(p) : from == 2 ? lduw_le_p(p) : *p;

    if (from == 2 && to == 4) {             /* RGB565 -> XRGB8888 */
        uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        v = 0xff000000u | ((r << 19 | r << 14) & 0xff0000) | ((g << 10 | g << 4) & 0xff00) | (b << 3 | b >> 2);
    } else if (from == 4 && to == 2) {      /* XRGB8888 -> RGB565 */
        v = ((v >> 8) & 0xf800) | ((v >> 5) & 0x07e0) | ((v >> 3) & 0x001f);
    }
    return v;
}

static void rot_run(X2000Rot *r)
{
    uint32_t desc[8];
    uint32_t cfg = r->reg[0x08 >> 2];
    int w = r->reg[0x04 >> 2] & 0x7ff, h = (r->reg[0x04 >> 2] >> 16) & 0x7ff;
    int angle = (cfg >> 4) & 3, sb = rot_src_bpp((cfg >> 24) & 15), db = rot_dst_bpp((cfg >> 12) & 7);
    bool flip_x = cfg & (1 << 6), flip_y = cfg & (1 << 7);
    uint8_t *src, *dst;
    int ow, oh;

    dpu_read_mem(r->reg[0] & 0x1fffffff, desc, sizeof(desc));
    for (int i = 0; i < 8; i++) {
        desc[i] = le32_to_cpu(desc[i]);
    }
    hwaddr sa = desc[1] & 0x1fffffff, da = desc[4] & 0x1fffffff;
    int ss = desc[2] ? desc[2] : w, ds = desc[5];
    ow = angle & 1 ? h : w;
    oh = angle & 1 ? w : h;
    if (!ds) {
        ds = ow;
    }
    if (w > 0 && h > 0) {
        src = g_malloc((size_t)ss * h * sb);
        dst = g_malloc0((size_t)ds * oh * db);
        dpu_read_mem(sa, src, (size_t)ss * h * sb);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int fx = flip_x ? w - 1 - x : x, fy = flip_y ? h - 1 - y : y, tx, ty;
                switch (angle) {
                case 1:  tx = h - 1 - fy; ty = fx; break;           /* a quarter turn clockwise */
                case 2:  tx = w - 1 - fx; ty = h - 1 - fy; break;
                case 3:  tx = fy; ty = w - 1 - fx; break;
                default: tx = fx; ty = fy; break;
                }
                uint32_t v = rot_pixel(src + ((size_t)y * ss + x) * sb, sb, db);
                uint8_t *o = dst + ((size_t)ty * ds + tx) * db;
                if (db == 4) {
                    stl_le_p(o, v);
                } else if (db == 2) {
                    stw_le_p(o, v);
                } else {
                    *o = v;
                }
            }
        }
        address_space_write(&address_space_memory, da, MEMTXATTRS_UNSPECIFIED, dst, (size_t)ds * oh * db);
        g_free(src);
        g_free(dst);
    }
    r->reg[0x0c >> 2] &= ~1u;
    r->st |= 1u << 2;                       /* frame end */
    rot_irq(r);
}

static uint64_t rot_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000Rot *r = opaque;

    if (addr == 0x10) {
        return r->st;
    }
    return addr == 0x14 ? 0 : r->reg[(addr & 0x3f) >> 2];
}

static void rot_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000Rot *r = opaque;

    switch (addr) {
    case 0x10:
        return;
    case 0x14:
        r->st &= ~(uint32_t)val;
        rot_irq(r);
        return;
    case 0x0c:
        r->reg[3] = val;
        if (val & ((1 << 1) | (1 << 2))) {  /* quick or general stop: acknowledged at once */
            r->reg[3] &= ~1u;
            if (val & (1 << 2)) {
                r->st |= 1u << 1;
            }
            rot_irq(r);
        } else if (val & 1) {
            rot_run(r);
        }
        return;
    default:
        r->reg[(addr & 0x3f) >> 2] = val;
        if (addr == 0x18) {
            rot_irq(r);
        }
    }
}

static const MemoryRegionOps rot_ops = {
    .read = rot_read, .write = rot_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void x2000_dpu_init(X2000State *s, MemoryRegion *sysmem)
{
    X2000Dpu *d = g_new0(X2000Dpu, 1);
    X2000Rot *r = g_new0(X2000Rot, 1);

    r->s = s;
    memory_region_init_io(&r->io, OBJECT(s), &rot_ops, r, "x2000.rotator", 0x10000);
    memory_region_add_subregion(sysmem, 0x13070000, &r->io);

    s->dpu = d;
    d->s = s;
    memory_region_init_io(&d->io, OBJECT(s), &dpu_ops, d, "x2000.dpu", 0x10000);
    memory_region_add_subregion(sysmem, 0x13050000, &d->io);
    d->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, dpu_vsync, d);
    d->con = qemu_graphic_console_create(NULL, 0, &dpu_gfx_ops, d);
    qemu_console_resize(d->con, 480, 272);
}
