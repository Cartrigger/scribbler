/*
 * The video unit "helix" at 0x13200000, as far as the firmware uses it: its JPEG decoder,
 * which the boot animation (/usr/bin/boot_display, 230 pictures) is played with.
 *
 * The kernel's driver reads the picture's headers itself.  What the hardware gets is a list
 * of register writes in memory (value, then "valid | last | register"), started by writing
 * the list's address to the control register: Huffman tables in the unit's own packed form,
 * quantisation tables, the address of the entropy-coded data and of the two planes to decode
 * to (NV12), the number of macroblocks.  The last write of the list is the trigger; when the
 * picture is done the unit sets "end of frame | JPEG" in its status and interrupts.
 *
 * Here: baseline pictures with 4:2:0 sampling and no restart markers, which is what the
 * driver's set-up allows.  A picture is decoded at once.  The H.264 encoder that shares the
 * unit, and the decoder "felix" next to it, are not modelled.
 *
 * Layouts: Ingenic's driver, drivers/media/platform/ingenic-vcodec/helix (jpgd.c, api/).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "x2000.h"
#include <math.h>

#define X2000_VPU           0x13200000
#define X2000_IRQ_HELIX     62

#define SCH_GLBC            0x00000
#define CFGC_SW_RESET       0x00004
#define SCH_STAT            0x00034
#define CFGC_ACM_CTRL       0x00084
#define JPGC                0xe0000     /* trigger, set-up, status, addresses ... */
#define JPGC_TRIG           0x00
#define JPGC_STAT           0x08
#define JPGC_BSA            0x0c
#define JPGC_P0A            0x10
#define JPGC_P1A            0x14
#define JPGC_NMCU           0x28
#define JPGC_P0C            0x30
#define JPGC_WIDTH          0x40
#define JPGC_HUFB           0xe1200     /* per table and code length: where its symbols start, less its first code */
#define JPGC_HUFM           0xe1300     /* per table: the first code of each length, packed */
#define JPGC_QMEM           0xe1400
#define JPGC_HUFS           0xe1800     /* symbols: AC 0, twelve shared by the DC tables, AC 1 */

#define STAT_ENDF           (1 << 0)
#define STAT_ACFGERR        (1 << 2)
#define STAT_JPGEND         (1 << 4)
#define STAT_BSERR          (1 << 7)

typedef struct X2000Vpu {
    X2000State *s;
    MemoryRegion io;
    uint32_t glbc, stat;
    uint32_t jpgc[0x80 / 4];
    uint32_t hufb[64], hufm[16], hufs[336], qmem[256];

    /* the picture being decoded */
    hwaddr bs;
    uint8_t buf[4096];
    unsigned buf_len, buf_pos;
    uint32_t bits;
    int nbits;
    bool bad;
    uint32_t consumed;
    uint16_t first[4][17], count[4][16];    /* per Huffman table: first code and number of codes of each length */
} X2000Vpu;

static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static void vpu_irq(X2000Vpu *v)
{
    qemu_set_irq(v->s->irq[X2000_IRQ_HELIX], v->stat && (v->glbc & (0x3f << 16)));
}

/* ---- the entropy-coded data ---- */

static int next_byte(X2000Vpu *v)
{
    if (v->buf_pos >= v->buf_len) {
        if (address_space_read(&address_space_memory, v->bs, MEMTXATTRS_UNSPECIFIED,
                               v->buf, sizeof(v->buf)) != MEMTX_OK) {
            v->bad = true;
            return 0;
        }
        v->bs += sizeof(v->buf);
        v->buf_len = sizeof(v->buf);
        v->buf_pos = 0;
    }
    v->consumed++;
    return v->buf[v->buf_pos++];
}

static int get_bit(X2000Vpu *v)
{
    if (!v->nbits) {
        int b = next_byte(v);

        if (b == 0xff && next_byte(v) != 0) {   /* a marker: the data has ended early */
            v->bad = true;
            b = 0;
        }
        v->bits = b;
        v->nbits = 8;
    }
    return v->bits >> --v->nbits & 1;
}

static int get_bits(X2000Vpu *v, int n)
{
    int x = 0;

    while (n--) {
        x = x << 1 | get_bit(v);
    }
    return x;
}

/*
 * The tables as the driver writes them: table 0 is AC 0, 1 is DC 0, 2 is AC 1, 3 is DC 1.
 * HUFB[table * 16 + l] is, for codes of l + 1 bits, the place of their first symbol less
 * their first code.  The codes are the canonical ones, so the number of codes of each length
 * follows from two neighbouring entries.
 */
static void huff_setup(X2000Vpu *v)
{
    static const unsigned base[4] = { 0, 162, 174, 162 };
    int t, l;

    for (t = 0; t < 4; t++) {
        unsigned code = 0, place = base[t];

        for (l = 0; l < 16; l++) {
            unsigned n = l < 15 ? (place - 2 * code - v->hufb[t * 16 + l + 1]) & 0x1ff : 256;

            v->first[t][l] = code;
            v->count[t][l] = n;
            place += n;
            code = (code + n) << 1;
        }
    }
}

static int huff_symbol(X2000Vpu *v, int t)
{
    unsigned code = 0;
    int l;

    for (l = 0; l < 16; l++) {
        code = code << 1 | get_bit(v);
        if (code - v->first[t][l] < v->count[t][l]) {
            unsigned sym = v->hufs[(v->hufb[t * 16 + l] + code) & 0x1ff] & 0xff;

            return t & 1 ? (sym >> (t & 2 ? 4 : 0)) & 15 : sym;     /* the DC tables share their entries */
        }
    }
    v->bad = true;
    return 0;
}

static int extend(int x, int s)
{
    return s && x < 1 << (s - 1) ? x - (1 << s) + 1 : x;
}

static void idct(const int *in, uint8_t *out, int stride)
{
    static double c[8][8];
    double tmp[64];
    int x, y, u;

    if (c[0][0] == 0) {
        for (x = 0; x < 8; x++) {
            for (u = 0; u < 8; u++) {
                c[x][u] = (u ? 0.5 : 0.5 * M_SQRT1_2) * cos((2 * x + 1) * u * M_PI / 16);
            }
        }
    }
    for (y = 0; y < 8; y++) {                   /* rows */
        for (x = 0; x < 8; x++) {
            double sum = 0;

            for (u = 0; u < 8; u++) {
                sum += c[x][u] * in[y * 8 + u];
            }
            tmp[y * 8 + x] = sum;
        }
    }
    for (x = 0; x < 8; x++) {                   /* columns */
        for (y = 0; y < 8; y++) {
            double sum = 0;

            for (u = 0; u < 8; u++) {
                sum += c[y][u] * tmp[u * 8 + x];
            }
            out[y * stride + x] = CLAMP((int)floor(sum + 128.5), 0, 255);
        }
    }
}

/* one 8x8 block of a component: Huffman, dequantise, inverse transform */
static void block(X2000Vpu *v, uint32_t pxc, int *pred, uint8_t *out, int stride)
{
    const uint32_t *q = v->qmem + ((pxc >> 2) & 3) * 64;
    int dc = 1 | (pxc & 1) << 1, ac = (pxc & 2);
    int coef[64] = { 0 };
    int k, s;

    s = huff_symbol(v, dc);
    *pred += extend(get_bits(v, s), s);
    coef[0] = *pred * (int)q[0];
    for (k = 1; k < 64 && !v->bad; k++) {
        int rs = huff_symbol(v, ac);

        s = rs & 15;
        if (!s) {
            if (rs != 0xf0) {
                break;                          /* end of block */
            }
            k += 15;
            continue;
        }
        k += rs >> 4;
        if (k > 63) {
            v->bad = true;
            break;
        }
        coef[zigzag[k]] = extend(get_bits(v, s), s) * (int)q[k];
    }
    idct(coef, out, stride);
}

static void jpeg_decode(X2000Vpu *v)
{
    unsigned mbw = (v->jpgc[JPGC_WIDTH / 4] & 0x7fff) + 1;
    unsigned nmcu = v->jpgc[JPGC_NMCU / 4] + 1, mbh = (nmcu + mbw - 1) / mbw;
    const uint32_t *pxc = &v->jpgc[JPGC_P0C / 4];
    unsigned w = mbw * 16, h = mbh * 16, mx, my, i;
    g_autofree uint8_t *luma = NULL, *chroma = NULL;
    int pred[3] = { 0 };
    uint8_t cb[64], cr[64];

    if (!(v->jpgc[JPGC_WIDTH / 4] & 0x8000) || (pxc[0] >> 4 & 15) != 3 || mbw > 256 || mbh > 256) {
        qemu_log_mask(LOG_UNIMP, "x2000-vpu: JPEG set-up not modelled (width %08x, component 0 %02x)\n",
                      v->jpgc[JPGC_WIDTH / 4], pxc[0]);
        v->stat = STAT_ENDF | STAT_JPGEND | STAT_BSERR;
        return;
    }
    luma = g_malloc0(w * h);
    chroma = g_malloc(w * h / 2);
    memset(chroma, 128, w * h / 2);
    v->bs = v->jpgc[JPGC_BSA / 4];
    v->buf_len = v->buf_pos = 0;
    v->nbits = 0;
    v->bad = false;
    v->consumed = 0;
    huff_setup(v);
    for (my = 0; my < mbh && !v->bad; my++) {
        for (mx = 0; mx < mbw && !v->bad; mx++) {
            for (i = 0; i < 4; i++) {
                block(v, pxc[0], &pred[0], luma + (my * 16 + (i >> 1) * 8) * w + mx * 16 + (i & 1) * 8, w);
            }
            block(v, pxc[1], &pred[1], cb, 8);
            block(v, pxc[2], &pred[2], cr, 8);
            for (i = 0; i < 64; i++) {
                uint8_t *p = chroma + (my * 8 + i / 8) * w + mx * 16 + (i % 8) * 2;

                p[0] = cb[i];
                p[1] = cr[i];
            }
        }
    }
    address_space_write(&address_space_memory, v->jpgc[JPGC_P0A / 4], MEMTXATTRS_UNSPECIFIED, luma, w * h);
    address_space_write(&address_space_memory, v->jpgc[JPGC_P1A / 4], MEMTXATTRS_UNSPECIFIED, chroma, w * h / 2);
    v->jpgc[JPGC_STAT / 4] = 0x80000000 | (v->consumed & 0xffffff);
    v->stat = STAT_ENDF | STAT_JPGEND | (v->bad ? STAT_BSERR : 0);
}

/* ---- registers ---- */

static void vpu_reg_write(X2000Vpu *v, uint32_t reg, uint32_t val)
{
    if (reg >= JPGC_HUFS && reg < JPGC_HUFS + 4 * 336) {
        v->hufs[(reg - JPGC_HUFS) / 4] = val;
    } else if (reg >= JPGC_QMEM && reg < JPGC_QMEM + 4 * 256) {
        v->qmem[(reg - JPGC_QMEM) / 4] = val;
    } else if (reg >= JPGC_HUFM && reg < JPGC_HUFM + 4 * 16) {
        v->hufm[(reg - JPGC_HUFM) / 4] = val;
    } else if (reg >= JPGC_HUFB && reg < JPGC_HUFB + 4 * 64) {
        v->hufb[(reg - JPGC_HUFB) / 4] = val & 0x1ff;
    } else if (reg >= JPGC && reg < JPGC + 0x80) {
        v->jpgc[(reg - JPGC) / 4] = val;
        if (reg == JPGC + JPGC_TRIG && (val & 2)) {
            jpeg_decode(v);
        }
    } else if (reg == SCH_GLBC) {
        v->glbc = val;
    }
}

/* the list of register writes the driver prepared */
static void vpu_run_list(X2000Vpu *v, hwaddr list)
{
    uint32_t e[2];
    int n;

    for (n = 0; n < 4096; n++, list += 8) {
        if (address_space_read(&address_space_memory, list, MEMTXATTRS_UNSPECIFIED, e, 8) != MEMTX_OK ||
            !(le32_to_cpu(e[1]) & 0x80000000)) {
            v->stat = STAT_ENDF | STAT_ACFGERR;
            return;
        }
        vpu_reg_write(v, le32_to_cpu(e[1]) & 0xffffc, le32_to_cpu(e[0]));
        if (le32_to_cpu(e[1]) & 0x40000000) {
            return;
        }
    }
}

static uint64_t vpu_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000Vpu *v = opaque;

    switch (addr) {
    case SCH_GLBC: return v->glbc;
    case CFGC_SW_RESET: return 4;               /* the bus is idle: a reset has always finished */
    case SCH_STAT: return v->stat;
    }
    if (addr >= JPGC && addr < JPGC + 0x80) {
        return v->jpgc[(addr - JPGC) / 4];
    }
    return 0;
}

static void vpu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000Vpu *v = opaque;

    switch (addr) {
    case CFGC_SW_RESET:
        if (val & 2) {
            v->stat = 0;
        }
        break;
    case CFGC_ACM_CTRL:
        if (val & 1) {
            vpu_run_list(v, val & 0xffffff80);
        }
        break;
    default:
        vpu_reg_write(v, addr, val);
    }
    vpu_irq(v);
}

static const MemoryRegionOps vpu_ops = {
    .read = vpu_read, .write = vpu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4, .impl.max_access_size = 4,
};

void x2000_vpu_reset(X2000State *s)
{
    X2000Vpu *v = s->vpu;

    v->glbc = v->stat = 0;
    memset(v->jpgc, 0, sizeof(v->jpgc));
    vpu_irq(v);
}

void x2000_vpu_init(X2000State *s, MemoryRegion *sysmem)
{
    X2000Vpu *v = g_new0(X2000Vpu, 1);

    s->vpu = v;
    v->s = s;
    memory_region_init_io(&v->io, OBJECT(s), &vpu_ops, v, "x2000.helix", 0x100000);
    memory_region_add_subregion(sysmem, X2000_VPU, &v->io);
}
