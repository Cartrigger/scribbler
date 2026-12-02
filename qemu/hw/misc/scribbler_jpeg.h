/* A baseline JPEG decoder for emulated video hardware: see scribbler_jpeg.c. */
#ifndef SCRIBBLER_JPEG_H
#define SCRIBBLER_JPEG_H

#include <stdint.h>
#include <stddef.h>

#define MIN_VALUES(k)   ((k) < 256 ? (k) : 256)

typedef struct ScribblerJpegHuff {
    uint8_t counts[16];             /* how many codes there are of each length, 1 to 16 bits */
    uint8_t values[256];            /* what they stand for, shortest codes first */
    int nvalues;
    int first_code[17], first_index[17];
} ScribblerJpegHuff;

typedef struct ScribblerJpegComp {
    int id;
    int h, v;                       /* blocks of this component in a unit, across and down (1 or 2) */
    int qt, dc, ac;                 /* which tables it uses */
    uint8_t *plane;                 /* the result: rows of stride bytes */
    int stride, rows;
} ScribblerJpegComp;

typedef struct ScribblerJpeg {
    int width, height, ncomp, restart;
    uint16_t qt[4][64];             /* in the order the coefficients come in the data (zigzag) */
    ScribblerJpegHuff dc[2], ac[2];
    ScribblerJpegComp comp[3];
    int hmax, vmax;                 /* set by the decoding: the largest factors */
} ScribblerJpeg;

void scribbler_jpeg_huffman(ScribblerJpegHuff *h, const uint8_t counts[16], const uint8_t *values);
long scribbler_jpeg_headers(ScribblerJpeg *j, const uint8_t *file, size_t len);
int scribbler_jpeg_scan(ScribblerJpeg *j, const uint8_t *data, size_t len);
void scribbler_jpeg_free(ScribblerJpeg *j);

#endif
