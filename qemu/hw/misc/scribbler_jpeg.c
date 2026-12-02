/*
 * A baseline JPEG decoder, for emulated video hardware that decodes JPEG by itself
 * (Allwinner's video engine, which the Creality Hi's boot pictures go through).
 *
 * Such hardware is not handed a file: the program reads the file's headers and gives the
 * hardware the tables, the picture's size and the compressed data.  So the decoder here is in
 * two parts: the state (ScribblerJpeg: tables, components, size), and the decoding of one scan's
 * data with it.  scribbler_jpeg_headers() fills the state from a whole file, for where that is
 * what there is.
 *
 * What it decodes: sequential, Huffman coded, 8 bits a sample, one to three components, each
 * sampled once or twice in each direction, with or without restart markers - "baseline".
 * The result is each component as its own plane, at its own resolution, in whole blocks
 * (so wider and taller than the picture where its size is not a multiple of the unit's).
 *
 * Standalone test: cc -DSCRIBBLER_JPEG_TEST -o jpegtest scribbler_jpeg.c -lm; ./jpegtest in.jpg out.ppm
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "scribbler_jpeg.h"

/* the order the 64 coefficients of a block come in */
static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* A Huffman table as the file has it (how many codes of each length, then their values) made ready for decoding. */
void scribbler_jpeg_huffman(ScribblerJpegHuff *h, const uint8_t counts[16], const uint8_t *values)
{
    int code = 0, k = 0, len;

    memcpy(h->counts, counts, 16);
    for (len = 1; len <= 16; len++) {
        h->first_code[len] = code;
        h->first_index[len] = k;
        k += counts[len - 1];
        code = (code + counts[len - 1]) << 1;
    }
    memcpy(h->values, values, MIN_VALUES(k));
    h->nvalues = MIN_VALUES(k);
}

typedef struct Bits {
    const uint8_t *p, *end;
    uint32_t hold;
    int have;
    int marker;                     /* a marker met in the data (0xd0..0xd7 restart, 0xd9 end), or 0 */
} Bits;

static int bit(Bits *b)
{
    if (!b->have) {
        int c = 0;

        if (!b->marker && b->p < b->end) {
            c = *b->p++;
            if (c == 0xff) {
                int n = b->p < b->end ? *b->p : 0xd9;

                if (n == 0) {
                    b->p++;                     /* ff 00: a data byte ff */
                } else {
                    b->marker = n;              /* the data ends here; zeros from now on */
                    b->p++;
                    c = 0;
                }
            }
        }
        b->hold = c;
        b->have = 8;
    }
    b->have--;
    return b->hold >> b->have & 1;
}

static int bits(Bits *b, int n)
{
    int v = 0;

    while (n--) {
        v = v << 1 | bit(b);
    }
    return v;
}

static int symbol(Bits *b, const ScribblerJpegHuff *h)
{
    int code = 0, len;

    for (len = 1; len <= 16; len++) {
        code = code << 1 | bit(b);
        if (code - h->first_code[len] < h->counts[len - 1] && code >= h->first_code[len]) {
            int i = h->first_index[len] + code - h->first_code[len];

            return i < h->nvalues ? h->values[i] : 0;
        }
    }
    return 0;
}

/* a value of n bits as the format writes signed numbers */
static int extend(int v, int n)
{
    return n && v < 1 << (n - 1) ? v - (1 << n) + 1 : v;
}

static void idct(const int in[64], uint8_t *out, int stride)
{
    static double c[8][8];
    static int ready;
    double tmp[64];
    int x, y, u;

    if (!ready) {
        for (x = 0; x < 8; x++) {
            for (u = 0; u < 8; u++) {
                c[x][u] = (u ? 1.0 : M_SQRT1_2) * cos((2 * x + 1) * u * M_PI / 16) / 2;
            }
        }
        ready = 1;
    }
    for (y = 0; y < 8; y++) {                   /* rows */
        for (x = 0; x < 8; x++) {
            double s = 0;

            for (u = 0; u < 8; u++) {
                s += c[x][u] * in[y * 8 + u];
            }
            tmp[y * 8 + x] = s;
        }
    }
    for (x = 0; x < 8; x++) {                   /* columns */
        for (y = 0; y < 8; y++) {
            double s = 0;
            int v;

            for (u = 0; u < 8; u++) {
                s += c[y][u] * tmp[u * 8 + x];
            }
            v = lrint(s) + 128;
            out[y * stride + x] = v < 0 ? 0 : v > 255 ? 255 : v;
        }
    }
}

void scribbler_jpeg_free(ScribblerJpeg *j)
{
    int i;

    for (i = 0; i < 3; i++) {
        free(j->comp[i].plane);
        j->comp[i].plane = NULL;
    }
}

/*
 * Decode a scan: data is what follows the scan's header, to the end of the picture or
 * beyond.  The components' planes are made here.  Returns 0, or -1 where the state cannot
 * be a picture.
 */
int scribbler_jpeg_scan(ScribblerJpeg *j, const uint8_t *data, size_t len)
{
    Bits b = { .p = data, .end = data + len };
    int hmax = 1, vmax = 1, i, mx, my, units_x, units_y, left = j->restart, pred[3] = { 0, 0, 0 };

    if (j->ncomp < 1 || j->ncomp > 3 || !j->width || !j->height || j->width > 8192 || j->height > 8192) {
        return -1;
    }
    for (i = 0; i < j->ncomp; i++) {
        ScribblerJpegComp *c = &j->comp[i];

        if (c->h < 1 || c->h > 2 || c->v < 1 || c->v > 2 || c->qt > 3 || c->dc > 1 || c->ac > 1) {
            return -1;
        }
        hmax = c->h > hmax ? c->h : hmax;
        vmax = c->v > vmax ? c->v : vmax;
    }
    if (j->ncomp == 1) {
        /* one component alone is not interleaved: its unit is one block, whatever its factors say */
        j->comp[0].h = j->comp[0].v = hmax = vmax = 1;
    }
    units_x = (j->width + 8 * hmax - 1) / (8 * hmax);
    units_y = (j->height + 8 * vmax - 1) / (8 * vmax);
    for (i = 0; i < j->ncomp; i++) {
        ScribblerJpegComp *c = &j->comp[i];

        c->stride = units_x * c->h * 8;
        c->rows = units_y * c->v * 8;
        free(c->plane);
        c->plane = calloc(c->stride, c->rows);
        if (!c->plane) {
            return -1;
        }
    }
    j->hmax = hmax;
    j->vmax = vmax;

    for (my = 0; my < units_y; my++) {
        for (mx = 0; mx < units_x; mx++) {
            if (j->restart && !left) {
                /* a restart marker stands here: predictions start afresh, on a byte boundary */
                b.have = 0;
                if (!b.marker && b.p + 1 < b.end && b.p[0] == 0xff && (b.p[1] & 0xf8) == 0xd0) {
                    b.p += 2;
                }
                if (b.marker >= 0xd0 && b.marker <= 0xd7) {
                    b.marker = 0;
                }
                pred[0] = pred[1] = pred[2] = 0;
                left = j->restart;
            }
            left--;
            for (i = 0; i < j->ncomp; i++) {
                ScribblerJpegComp *c = &j->comp[i];
                const uint16_t *q = j->qt[c->qt];
                int bx, by;

                for (by = 0; by < c->v; by++) {
                    for (bx = 0; bx < c->h; bx++) {
                        int block[64] = { 0 }, k, t = symbol(&b, &j->dc[c->dc]);

                        pred[i] += extend(bits(&b, t & 15), t & 15);
                        block[0] = pred[i] * q[0];
                        for (k = 1; k < 64; k++) {
                            int rs = symbol(&b, &j->ac[c->ac]), run = rs >> 4, size = rs & 15;

                            if (!size) {
                                if (run != 15) {
                                    break;      /* the rest of the block is zero */
                                }
                                k += 15;
                                continue;
                            }
                            k += run;
                            if (k > 63) {
                                break;
                            }
                            block[zigzag[k]] = extend(bits(&b, size), size) * q[k];
                        }
                        idct(block, c->plane + ((my * c->v + by) * 8) * c->stride + (mx * c->h + bx) * 8, c->stride);
                    }
                }
            }
        }
    }
    return 0;
}

/*
 * Read a whole file's headers into the state.  Returns where the scan's data starts (an
 * offset into the file), or -1: not a baseline JPEG.
 */
long scribbler_jpeg_headers(ScribblerJpeg *j, const uint8_t *f, size_t len)
{
    size_t at = 2;

    if (len < 4 || f[0] != 0xff || f[1] != 0xd8) {
        return -1;
    }
    while (at + 4 <= len) {
        int m, n;
        const uint8_t *p;

        if (f[at] != 0xff) {
            return -1;
        }
        m = f[at + 1];
        if (m == 0xff) {
            at++;
            continue;
        }
        n = f[at + 2] << 8 | f[at + 3];
        if (n < 2 || at + 2 + n > len) {
            return -1;
        }
        p = f + at + 4;
        n -= 2;
        at += 4 + n;                            /* the next one */
        if (m == 0xdb) {                        /* quantisation tables, in the coefficients' order */
            while (n >= 65) {
                int wide = p[0] >> 4, id = p[0] & 15, i;

                if (id > 3 || n < 1 + 64 * (wide ? 2 : 1)) {
                    return -1;
                }
                for (i = 0; i < 64; i++) {
                    j->qt[id][i] = wide ? p[1 + 2 * i] << 8 | p[2 + 2 * i] : p[1 + i];
                }
                p += 1 + 64 * (wide ? 2 : 1);
                n -= 1 + 64 * (wide ? 2 : 1);
            }
        } else if (m == 0xc4) {                 /* Huffman tables */
            while (n >= 17) {
                int ac = p[0] >> 4, id = p[0] & 15, total = 0, i;

                for (i = 0; i < 16; i++) {
                    total += p[1 + i];
                }
                if (id > 1 || ac > 1 || total > 256 || n < 17 + total) {
                    return -1;
                }
                scribbler_jpeg_huffman(ac ? &j->ac[id] : &j->dc[id], p + 1, p + 17);
                p += 17 + total;
                n -= 17 + total;
            }
        } else if (m == 0xc0 || m == 0xc1) {    /* the frame: sequential */
            int i;

            if (n < 6 || p[0] != 8 || p[5] < 1 || p[5] > 3 || n < 6 + 3 * p[5]) {
                return -1;
            }
            j->height = p[1] << 8 | p[2];
            j->width = p[3] << 8 | p[4];
            j->ncomp = p[5];
            for (i = 0; i < j->ncomp; i++) {
                j->comp[i].id = p[6 + 3 * i];
                j->comp[i].h = p[7 + 3 * i] >> 4;
                j->comp[i].v = p[7 + 3 * i] & 15;
                j->comp[i].qt = p[8 + 3 * i];
            }
        } else if (m >= 0xc2 && m <= 0xcf && m != 0xc8 && m != 0xcc) {
            return -1;                          /* progressive, arithmetic, lossless: not here */
        } else if (m == 0xdd && n >= 2) {
            j->restart = p[0] << 8 | p[1];
        } else if (m == 0xda) {                 /* the scan: which tables each component uses */
            int i, k;

            if (n < 1 || p[0] != j->ncomp || n < 1 + 2 * p[0] + 3) {
                return -1;
            }
            for (i = 0; i < p[0]; i++) {
                for (k = 0; k < j->ncomp; k++) {
                    if (j->comp[k].id == p[1 + 2 * i]) {
                        j->comp[k].dc = p[2 + 2 * i] >> 4;
                        j->comp[k].ac = p[2 + 2 * i] & 15;
                    }
                }
            }
            return at;
        }
    }
    return -1;
}

#ifdef SCRIBBLER_JPEG_TEST
#include <stdio.h>

int main(int argc, char **argv)
{
    static uint8_t file[1 << 22];
    ScribblerJpeg j = { 0 };
    FILE *f = fopen(argv[1], "rb");
    size_t len = f ? fread(file, 1, sizeof(file), f) : 0;
    long at = scribbler_jpeg_headers(&j, file, len);
    int x, y;

    if (at < 0 || scribbler_jpeg_scan(&j, file + at, len - at) < 0) {
        fprintf(stderr, "not decoded\n");
        return 1;
    }
    fprintf(stderr, "%dx%d, %d components, %dx%d sampling, restart %d\n", j.width, j.height, j.ncomp, j.hmax, j.vmax, j.restart);
    f = fopen(argv[2], "wb");
    fprintf(f, "P6 %d %d 255\n", j.width, j.height);
    for (y = 0; y < j.height; y++) {
        for (x = 0; x < j.width; x++) {
            double Y = j.comp[0].plane[y * j.comp[0].stride + x], cb = 0, cr = 0;
            int rgb[3], i;

            if (j.ncomp == 3) {
                const ScribblerJpegComp *u = &j.comp[1], *v = &j.comp[2];

                cb = u->plane[(y * u->v / j.vmax) * u->stride + x * u->h / j.hmax] - 128.0;
                cr = v->plane[(y * v->v / j.vmax) * v->stride + x * v->h / j.hmax] - 128.0;
            }
            rgb[0] = lrint(Y + 1.402 * cr);
            rgb[1] = lrint(Y - 0.344136 * cb - 0.714136 * cr);
            rgb[2] = lrint(Y + 1.772 * cb);
            for (i = 0; i < 3; i++) {
                fputc(rgb[i] < 0 ? 0 : rgb[i] > 255 ? 255 : rgb[i], f);
            }
        }
    }
    fclose(f);
    return 0;
}
#endif
