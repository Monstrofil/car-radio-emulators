/*
 * A decoder for the macroblocks of H.264 slices, see h264_mb.h. Numbers in
 * brackets are clauses and tables of ITU-T H.264.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdlib.h>
#include <string.h>
#include "h264_mb.h"

enum { KIND_INTER, KIND_I4, KIND_I8, KIND_I16, KIND_PCM };

#define IS_INTRA(mb) ((mb)->kind != KIND_INTER)
#define NO_TAG UINT32_MAX

/* The macroblock while it is made. Its lines have one byte for the left
 * neighbour in front, and line 0 is the one above; 8 bytes more at the right */
#define LINE 32
typedef struct Work {
    H264Decoder *d;
    H264Mb *mb, *a, *b, *c, *e;         /* left, above, above right, above left */
    uint32_t x, y;
    uint8_t luma[17 * LINE], chroma[2][9 * LINE];
    int32_t coefficient[16 * 16], chroma_coefficient[2][4][16];
    int32_t luma_dc[16], chroma_dc[2][4];
    bool bad;
} Work;

#define LUMA(w, bx, by) ((w)->luma + LINE + 1 + (by) * LINE + (bx))
#define CHROMA(w, p, bx, by) ((w)->chroma[p] + LINE + 1 + (by) * LINE + (bx))

static int clip(int low, int high, int value)
{
    return value < low ? low : value > high ? high : value;
}

static uint8_t pixel(int value)
{
    return value & ~255 ? (value < 0 ? 0 : 255) : value;
}

/* ------------------------------------------------------------------------
 * Tables
 */
static const uint8_t block_x[16] = { 0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3 };
static const uint8_t block_y[16] = { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3 };
/* The place in decoding order of a block that is counted line by line */
static const uint8_t block_order[16] = {
    0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15
};

static const uint8_t zigzag4[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const uint8_t zigzag8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

static const uint8_t norm4[6][3] = {
    { 10, 16, 13 }, { 11, 18, 14 }, { 13, 20, 16 },
    { 14, 23, 18 }, { 16, 25, 20 }, { 18, 29, 23 }
};
static const uint8_t norm8[6][6] = {
    { 20, 18, 32, 19, 25, 24 }, { 22, 19, 35, 21, 28, 26 },
    { 26, 23, 42, 24, 33, 31 }, { 28, 25, 45, 26, 35, 33 },
    { 32, 28, 51, 30, 40, 38 }, { 36, 32, 58, 34, 46, 43 }
};

static const uint8_t chroma_qp[52] = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 29, 30, 31, 32, 32, 33,
    34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39
};

/* coded_block_pattern (Table 9-4) */
static const uint8_t cbp_intra[48] = {
    47, 31, 15,  0, 23, 27, 29, 30,  7, 11, 13, 14, 39, 43, 45, 46,
    16,  3,  5, 10, 12, 19, 21, 26, 28, 35, 37, 42, 44,  1,  2,  4,
     8, 17, 18, 20, 24,  6,  9, 22, 25, 32, 33, 34, 36, 40, 38, 41
};
static const uint8_t cbp_inter[48] = {
     0, 16,  1,  2,  4,  8, 32,  3,  5, 10, 12, 15, 47,  7, 11, 13,
    14,  6,  9, 31, 35, 37, 42, 44, 33, 34, 36, 40, 39, 43, 45, 46,
    17, 18, 20, 24, 19, 21, 26, 28, 23, 27, 29, 30, 22, 25, 38, 41
};

/* coeff_token (Table 9-5): [table][4 * total + trailing ones] */
static const uint8_t token_length[3][68] = {
    {
         1,  0,  0,  0,  6,  2,  0,  0,  8,  6,  3,  0,  9,  8,  7,  5,
        10,  9,  8,  6, 11, 10,  9,  7, 13, 11, 10,  8, 13, 13, 11,  9,
        13, 13, 13, 10, 14, 14, 13, 11, 14, 14, 14, 13, 15, 15, 14, 14,
        15, 15, 15, 14, 16, 15, 15, 15, 16, 16, 16, 15, 16, 16, 16, 16,
        16, 16, 16, 16
    }, {
         2,  0,  0,  0,  6,  2,  0,  0,  6,  5,  3,  0,  7,  6,  6,  4,
         8,  6,  6,  4,  8,  7,  7,  5,  9,  8,  8,  6, 11,  9,  9,  6,
        11, 11, 11,  7, 12, 11, 11,  9, 12, 12, 12, 11, 12, 12, 12, 11,
        13, 13, 13, 12, 13, 13, 13, 13, 13, 14, 13, 13, 14, 14, 14, 13,
        14, 14, 14, 14
    }, {
         4,  0,  0,  0,  6,  4,  0,  0,  6,  5,  4,  0,  6,  5,  5,  4,
         7,  5,  5,  4,  7,  5,  5,  4,  7,  6,  6,  4,  7,  6,  6,  4,
         8,  7,  7,  5,  8,  8,  7,  6,  9,  8,  8,  7,  9,  9,  8,  8,
         9,  9,  9,  8, 10,  9,  9,  9, 10, 10, 10, 10, 10, 10, 10, 10,
        10, 10, 10, 10
    }
};
static const uint8_t token_code[3][68] = {
    {
         1,  0,  0,  0,  5,  1,  0,  0,  7,  4,  1,  0,  7,  6,  5,  3,
         7,  6,  5,  3,  7,  6,  5,  4, 15,  6,  5,  4, 11, 14,  5,  4,
         8, 10, 13,  4, 15, 14,  9,  4, 11, 10, 13, 12, 15, 14,  9, 12,
        11, 10, 13,  8, 15,  1,  9, 12, 11, 14, 13,  8,  7, 10,  9, 12,
         4,  6,  5,  8
    }, {
         3,  0,  0,  0, 11,  2,  0,  0,  7,  7,  3,  0,  7, 10,  9,  5,
         7,  6,  5,  4,  4,  6,  5,  6,  7,  6,  5,  8, 15,  6,  5,  4,
        11, 14, 13,  4, 15, 10,  9,  4, 11, 14, 13, 12,  8, 10,  9,  8,
        15, 14, 13, 12, 11, 10,  9, 12,  7, 11,  6,  8,  9,  8, 10,  1,
         7,  6,  5,  4
    }, {
        15,  0,  0,  0, 15, 14,  0,  0, 11, 15, 13,  0,  8, 12, 14, 12,
        15, 10, 11, 11, 11,  8,  9, 10,  9, 14, 13,  9,  8, 10,  9,  8,
        15, 14, 13, 13, 11, 14, 10, 12, 15, 10, 13, 12, 11, 14,  9, 12,
         8, 10, 13,  8, 13,  7,  9, 12,  9, 12, 11, 10,  5,  8,  7,  6,
         1,  4,  3,  2
    }
};
static const uint8_t token_dc_length[20] = {
    2, 0, 0, 0, 6, 1, 0, 0, 6, 6, 3, 0, 6, 7, 7, 6, 6, 8, 8, 7
};
static const uint8_t token_dc_code[20] = {
    1, 0, 0, 0, 7, 1, 0, 0, 4, 6, 1, 0, 3, 3, 2, 5, 2, 3, 2, 0
};

/* total_zeros (Tables 9-7 and 9-8, then 9-9 a) by the number of coefficients */
static const uint8_t zeros_length[15][16] = {
    { 1, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 9 },
    { 3, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 6, 6, 6, 6 },
    { 4, 3, 3, 3, 4, 4, 3, 3, 4, 5, 5, 6, 5, 6 },
    { 5, 3, 4, 4, 3, 3, 3, 4, 3, 4, 5, 5, 5 },
    { 4, 4, 4, 3, 3, 3, 3, 3, 4, 5, 4, 5 },
    { 6, 5, 3, 3, 3, 3, 3, 3, 4, 3, 6 },
    { 6, 5, 3, 3, 3, 2, 3, 4, 3, 6 },
    { 6, 4, 5, 3, 2, 2, 3, 3, 6 },
    { 6, 6, 4, 2, 2, 3, 2, 5 },
    { 5, 5, 3, 2, 2, 2, 4 },
    { 4, 4, 3, 3, 1, 3 },
    { 4, 4, 2, 1, 3 },
    { 3, 3, 1, 2 },
    { 2, 2, 1 },
    { 1, 1 }
};
static const uint8_t zeros_code[15][16] = {
    { 1, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 1 },
    { 7, 6, 5, 4, 3, 5, 4, 3, 2, 3, 2, 3, 2, 1, 0 },
    { 5, 7, 6, 5, 4, 3, 4, 3, 2, 3, 2, 1, 1, 0 },
    { 3, 7, 5, 4, 6, 5, 4, 3, 3, 2, 2, 1, 0 },
    { 5, 4, 3, 7, 6, 5, 4, 3, 2, 1, 1, 0 },
    { 1, 1, 7, 6, 5, 4, 3, 2, 1, 1, 0 },
    { 1, 1, 5, 4, 3, 3, 2, 1, 1, 0 },
    { 1, 1, 1, 3, 3, 2, 2, 1, 0 },
    { 1, 0, 1, 3, 2, 1, 1, 1 },
    { 1, 0, 1, 3, 2, 1, 1 },
    { 0, 1, 1, 2, 1, 3 },
    { 0, 1, 1, 1, 1 },
    { 0, 1, 1, 1 },
    { 0, 1, 1 },
    { 0, 1 }
};
static const uint8_t zeros_dc_length[3][4] = {
    { 1, 2, 3, 3 }, { 1, 2, 2 }, { 1, 1 }
};
static const uint8_t zeros_dc_code[3][4] = {
    { 1, 1, 1, 0 }, { 1, 1, 0 }, { 1, 0 }
};
/* run_before (Table 9-10) by the zeros that are left */
static const uint8_t run_length[7][15] = {
    { 1, 1 }, { 1, 2, 2 }, { 2, 2, 2, 2 }, { 2, 2, 2, 3, 3 },
    { 2, 2, 3, 3, 3, 3 }, { 2, 3, 3, 3, 3, 3, 3 },
    { 3, 3, 3, 3, 3, 3, 3, 4, 5, 6, 7, 8, 9, 10, 11 }
};
static const uint8_t run_code[7][15] = {
    { 1, 0 }, { 1, 1, 0 }, { 3, 2, 1, 0 }, { 3, 2, 1, 1, 0 },
    { 3, 2, 3, 2, 1, 0 }, { 3, 0, 1, 3, 2, 5, 4 },
    { 7, 6, 5, 4, 3, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 }
};

/* Arithmetic decoder (Tables 9-44 and 9-45) */
static const uint8_t range_lps[64][4] = {
    { 128, 176, 208, 240 }, { 128, 167, 197, 227 }, { 128, 158, 187, 216 },
    { 123, 150, 178, 205 }, { 116, 142, 169, 195 }, { 111, 135, 160, 185 },
    { 105, 128, 152, 175 }, { 100, 122, 144, 166 }, {  95, 116, 137, 158 },
    {  90, 110, 130, 150 }, {  85, 104, 123, 142 }, {  81,  99, 117, 135 },
    {  77,  94, 111, 128 }, {  73,  89, 105, 122 }, {  69,  85, 100, 116 },
    {  66,  80,  95, 110 }, {  62,  76,  90, 104 }, {  59,  72,  86,  99 },
    {  56,  69,  81,  94 }, {  53,  65,  77,  89 }, {  51,  62,  73,  85 },
    {  48,  59,  69,  80 }, {  46,  56,  66,  76 }, {  43,  53,  63,  72 },
    {  41,  50,  59,  69 }, {  39,  48,  56,  65 }, {  37,  45,  54,  62 },
    {  35,  43,  51,  59 }, {  33,  41,  48,  56 }, {  32,  39,  46,  53 },
    {  30,  37,  43,  50 }, {  29,  35,  41,  48 }, {  27,  33,  39,  45 },
    {  26,  31,  37,  43 }, {  24,  30,  35,  41 }, {  23,  28,  33,  39 },
    {  22,  27,  32,  37 }, {  21,  26,  30,  35 }, {  20,  24,  29,  33 },
    {  19,  23,  27,  31 }, {  18,  22,  26,  30 }, {  17,  21,  25,  28 },
    {  16,  20,  23,  27 }, {  15,  19,  22,  25 }, {  14,  18,  21,  24 },
    {  14,  17,  20,  23 }, {  13,  16,  19,  22 }, {  12,  15,  18,  21 },
    {  12,  14,  17,  20 }, {  11,  14,  16,  19 }, {  11,  13,  15,  18 },
    {  10,  12,  15,  17 }, {  10,  12,  14,  16 }, {   9,  11,  13,  15 },
    {   9,  11,  12,  14 }, {   8,  10,  12,  14 }, {   8,   9,  11,  13 },
    {   7,   9,  11,  12 }, {   7,   9,  10,  12 }, {   7,   8,  10,  11 },
    {   6,   8,   9,  11 }, {   6,   7,   9,  10 }, {   6,   7,   8,   9 },
    {   2,   2,   2,   2 }
};
static const uint8_t next_lps[64] = {
     0,  0,  1,  2,  2,  4,  4,  5,  6,  7,  8,  9,  9, 11, 11, 12,
    13, 13, 15, 15, 16, 16, 18, 18, 19, 19, 21, 21, 22, 22, 23, 24,
    24, 25, 26, 26, 27, 27, 28, 29, 29, 30, 30, 30, 31, 32, 32, 33,
    33, 33, 34, 34, 35, 35, 35, 36, 36, 36, 37, 37, 37, 38, 38, 63
};
/* Contexts of significant_coeff_flag and last_.. in 8x8 blocks (Table 9-43) */
static const uint8_t significant8[63] = {
     0,  1,  2,  3,  4,  5,  5,  4,  4,  3,  3,  4,  4,  4,  5,  5,
     4,  4,  4,  4,  3,  3,  6,  7,  7,  7,  8,  9, 10,  9,  8,  7,
     7,  6, 11, 12, 13, 11,  6,  7,  8,  9, 14, 10,  9,  8,  6, 11,
    12, 13, 11,  6,  9, 14, 10,  9, 11, 12, 13, 11, 14, 10, 12
};
static const uint8_t last8[63] = {
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4,
    5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7, 8, 8, 8
};

/* Deblocking (Tables 8-16 and 8-17) */
static const uint8_t alpha_table[52] = {
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  4,  4,
     5,  6,  7,  8,  9, 10, 12, 13, 15, 17, 20, 22, 25, 28, 32, 36, 40, 45,
    50, 56, 63, 71, 80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255
};
static const uint8_t beta_table[52] = {
     0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  2,  2,
     2,  3,  3,  3,  3,  4,  4,  4,  6,  6,  7,  7,  8,  8,  9,  9, 10, 10,
    11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16, 17, 17, 18, 18
};
static const uint8_t tc0_table[52][3] = {
    { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 },
    { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 },
    { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 },
    { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 1 },
    { 0, 0, 1 }, { 0, 1, 1 }, { 0, 1, 1 }, { 1, 1, 1 }, { 1, 1, 1 },
    { 1, 1, 1 }, { 1, 1, 1 }, { 1, 1, 2 }, { 1, 1, 2 }, { 1, 1, 2 },
    { 1, 1, 2 }, { 1, 2, 3 }, { 1, 2, 3 }, { 2, 2, 3 }, { 2, 2, 4 },
    { 2, 3, 4 }, { 2, 3, 4 }, { 3, 3, 5 }, { 3, 4, 6 }, { 3, 4, 6 },
    { 4, 5, 7 }, { 4, 5, 8 }, { 4, 6, 9 }, { 5, 7, 10 }, { 6, 8, 11 },
    { 6, 8, 13 }, { 7, 10, 14 }, { 8, 11, 16 }, { 9, 12, 18 }, { 10, 13, 20 },
    { 11, 15, 23 }, { 13, 17, 25 }
};

/* ------------------------------------------------------------------------
 * Bitstream
 */
uint32_t h264_feed(H264Decoder *d, const uint8_t *data, uint32_t size)
{
    uint32_t used = d->bit >> 3, taken = 0;

    if (used > 2048 && used <= d->length) {     /* make room */
        memmove(d->window, d->window + used, d->length - used);
        memmove(d->raw, d->raw + used, (d->length - used + 1) * 4);
        d->length -= used;
        d->bit &= 7;
    }
    while (taken < size && !d->window_end && d->length < H264_WINDOW) {
        uint8_t byte = data[taken++];

        d->raw_length++;
        if (d->zeros >= 2 && byte <= 3) {
            d->zeros = 0;
            if (byte == 3) {
                continue;
            }
            d->window_end = true;               /* zeros or a start code */
            break;
        }
        d->zeros = byte ? 0 : d->zeros + 1;
        d->raw[d->length] = d->raw_length - 1;
        d->window[d->length++] = byte;
    }
    if (!d->window_end) {
        d->raw[d->length] = d->raw_length;
    } else if (taken) {
        /* The position after the last bit is that of the first zero there */
        d->raw[d->length] = d->raw_length - 1;
        while (d->length && !d->window[d->length - 1]) {
            d->length--;
        }
    }
    memset(d->window + d->length, 0, 8);
    return taken;
}

uint32_t h264_position(const H264Decoder *d, uint32_t *bit)
{
    uint32_t byte = d->bit >> 3;

    *bit = d->bit & 7;
    if (byte >= d->length) {
        *bit = 0;
        return d->raw[d->length];
    }
    return d->raw[byte];
}

static uint32_t show_bits(const H264Decoder *d, int count)
{
    uint32_t byte = d->bit >> 3;
    const uint8_t *p = d->window + byte;

    if (byte >= d->length) {
        return 0;
    }
    return ((uint64_t)p[0] << 32 | (uint32_t)p[1] << 24 | p[2] << 16 |
            p[3] << 8 | p[4]) >> (40 - (d->bit & 7) - count) &
           ((1ull << count) - 1);
}

/* At most 32 bits. Behind the end there are zeros, and the position stays small */
static uint32_t get_bits(H264Decoder *d, int count)
{
    uint32_t value = show_bits(d, count);

    if (d->bit <= d->length * 8) {
        d->bit += count;
    }
    return value;
}

static bool overrun(const H264Decoder *d)
{
    return d->bit > d->length * 8;
}

/* Less than 2^31, so it can be an int. No number in slice data is that long */
static uint32_t get_ue(Work *w)
{
    int zeros = 0;

    while (!get_bits(w->d, 1)) {
        if (++zeros > 30) {
            w->bad = true;
            return 0;
        }
    }
    return (1u << zeros) - 1 + (zeros ? get_bits(w->d, zeros) : 0);
}

static int32_t get_se(Work *w)
{
    uint32_t value = get_ue(w);

    return value & 1 ? (int32_t)(value / 2 + 1) : -(int32_t)(value / 2);
}

/* more_rbsp_data() */
static bool more_data(const H264Decoder *d)
{
    uint32_t last;

    if (!d->window_end) {
        return true;
    }
    if (!d->length) {
        return false;
    }
    last = d->length * 8 - 1 - __builtin_ctz(d->window[d->length - 1]);
    return d->bit < last;
}

static void cabac_start(H264Decoder *d)
{
    d->bit = (d->bit + 7) & ~7;
    d->range = 510;
    d->offset = get_bits(d, 9);
}

static int bin(H264Decoder *d, int context)
{
    uint8_t *state = &d->slice.context[context];
    int index = *state >> 1, value = *state & 1, shift;
    uint32_t lps = range_lps[index][(d->range >> 6) & 3];

    d->range -= lps;
    if (d->offset >= d->range) {
        d->offset -= d->range;
        d->range = lps;
        *state = next_lps[index] << 1 | (index ? value : !value);
        value = !value;
    } else if (index < 62) {
        *state += 2;
    }
    if (d->range < 256) {
        shift = __builtin_clz(d->range) - 23;
        d->range <<= shift;
        d->offset = d->offset << shift | get_bits(d, shift);
    }
    return value;
}

static int bin_equal(H264Decoder *d)
{
    d->offset = d->offset << 1 | get_bits(d, 1);
    if (d->offset >= d->range) {
        d->offset -= d->range;
        return 1;
    }
    return 0;
}

/* The bit behind the last one that was read is then the next in the stream */
static int bin_last(H264Decoder *d)
{
    d->range -= 2;
    if (d->offset >= d->range) {
        return 1;
    }
    if (d->range < 256) {
        d->range <<= 1;
        d->offset = d->offset << 1 | get_bits(d, 1);
    }
    return 0;
}

/* Exp-Golomb with equal bins, order k */
static uint32_t bins_golomb(Work *w, int k)
{
    uint32_t value = 0;

    while (bin_equal(w->d)) {
        value += 1u << k;
        if (++k > 24) {
            w->bad = true;
            return 0;
        }
    }
    while (k--) {
        value += (uint32_t)bin_equal(w->d) << k;
    }
    return value;
}

/* ------------------------------------------------------------------------
 * Neighbours
 */

/* The macroblock with block bx, by, which may be one outside; NULL: not there */
static H264Mb *at(Work *w, int bx, int by)
{
    if (by < 0) {
        return bx < 0 ? w->e : bx > 3 ? w->c : w->b;
    }
    return bx < 0 ? w->a : bx > 3 ? NULL : w->mb;
}

#define BLOCK(bx, by) (((by) & 3) * 4 + ((bx) & 3))

/* ------------------------------------------------------------------------
 * Coefficients. They are scaled when they come, except DC
 */
static int32_t scale(int32_t level, int32_t factor, int qp6, int bits)
{
    if (qp6 >= bits) {
        return (uint32_t)level * factor << (qp6 - bits);
    }
    return (int32_t)((uint32_t)level * factor + (1u << (bits - 1 - qp6))) >>
           (bits - qp6);
}

typedef struct Block {
    int32_t *out;
    const uint8_t *scan;                /* from the first coefficient on */
    const int32_t *factor;              /* NULL: do not scale */
    int qp6, bits, max, step;           /* step: 4 parts of an 8x8 block */
} Block;

static void put_level(const Block *b, int index, int32_t level)
{
    int place = b->scan[index * b->step];

    b->out[place] = b->factor ?
        scale(level, b->factor[place], b->qp6, b->bits) : level;
}

static int find_code(H264Decoder *d, const uint8_t *length, const uint8_t *code,
                     int count)
{
    uint32_t next = show_bits(d, 16);

    for (int i = 0; i < count; i++) {
        if (length[i] && next >> (16 - length[i]) == code[i]) {
            get_bits(d, length[i]);
            return i;
        }
    }
    return -1;
}

static int get_token(Work *w, int nc)
{
    H264Decoder *d = w->d;
    int table = nc < 2 ? 0 : nc < 4 ? 1 : 2, value;

    if (nc < 0) {
        value = find_code(d, token_dc_length, token_dc_code, 20);
    } else if (nc >= 8) {
        value = get_bits(d, 6);
        value = value == 3 ? 0 : value + 4;
    } else {
        uint16_t fast = d->token[table][show_bits(d, 8)];

        if (fast) {
            get_bits(d, fast >> 8);
            return fast & 0xff;
        }
        value = find_code(d, token_length[table], token_code[table], 68);
    }
    if (value < 0 || (value & 3) > value >> 2) {
        w->bad = true;
        return 0;
    }
    return value;
}

/* residual_block_cavlc() (9.2); the number of coefficients */
static int block_cavlc(Work *w, const Block *b, int nc)
{
    H264Decoder *d = w->d;
    int token = get_token(w, nc), total = token >> 2, ones = token & 3;
    int suffix = total > 10 && ones < 3, zeros = 0, index;
    int32_t level[16];

    if (!total || total > b->max) {
        w->bad |= total != 0;
        return 0;
    }
    for (int i = 0; i < total; i++) {
        int prefix = 0, size;
        uint32_t code;

        if (i < ones) {
            level[i] = get_bits(d, 1) ? -1 : 1;
            continue;
        }
        while (!get_bits(d, 1)) {
            if (++prefix > 25) {
                w->bad = true;
                return 0;
            }
        }
        code = (uint32_t)(prefix < 15 ? prefix : 15) << suffix;
        size = prefix == 14 && !suffix ? 4 : prefix >= 15 ? prefix - 3 : suffix;
        if (size) {
            code += get_bits(d, size);
        }
        if (prefix >= 15 && !suffix) {
            code += 15;
        }
        if (prefix >= 16) {
            code += (1u << (prefix - 3)) - 4096;
        }
        if (i == ones && ones < 3) {
            code += 2;
        }
        level[i] = code & 1 ? -(int32_t)(code / 2) - 1 : (int32_t)(code / 2) + 1;
        if (!suffix) {
            suffix = 1;
        }
        if (abs(level[i]) > 3 << (suffix - 1) && suffix < 6) {
            suffix++;
        }
    }
    if (total < b->max) {
        zeros = nc < 0 ?
            find_code(d, zeros_dc_length[total - 1], zeros_dc_code[total - 1],
                      5 - total) :
            find_code(d, zeros_length[total - 1], zeros_code[total - 1],
                      17 - total);
    }
    index = zeros + total - 1;
    if (zeros < 0 || index >= b->max) {
        w->bad = true;
        return 0;
    }
    for (int i = 0; i < total; i++) {
        put_level(b, index, level[i]);
        if (zeros && i < total - 1) {
            int left = zeros > 7 ? 7 : zeros;
            int run = find_code(d, run_length[left - 1], run_code[left - 1],
                                left == 7 ? 15 : left + 1);

            if (run < 0 || run > zeros) {
                w->bad = true;
                return 0;
            }
            zeros -= run;
            index -= run;
        }
        index--;
    }
    return total;
}

/* residual_block_cabac() (7.3.5.3.3), without coded_block_flag */
static int block_cabac(Work *w, const Block *b, int category)
{
    static const uint16_t map[6] = { 105, 120, 134, 149, 152, 402 };
    static const uint16_t last[6] = { 166, 181, 195, 210, 213, 417 };
    static const uint16_t size[6] = { 227, 237, 247, 257, 266, 426 };
    H264Decoder *d = w->d;
    uint8_t index[64];
    int count = 0, i, above1 = 0, equal1 = 0;

    for (i = 0; i < b->max - 1; i++) {
        int s = category == 5 ? significant8[i] : category == 3 && i > 2 ? 2 : i;
        int l = category == 5 ? last8[i] : s;

        if (bin(d, map[category] + s)) {
            index[count++] = i;
            if (bin(d, last[category] + l)) {
                break;
            }
        }
    }
    if (i == b->max - 1) {
        index[count++] = i;
    }
    for (i = count - 1; i >= 0; i--) {
        int first = above1 ? 0 : equal1 >= 3 ? 4 : 1 + equal1;
        int32_t level = 1;

        if (bin(d, size[category] + first)) {
            int limit = category == 3 ? 3 : 4;
            int next = size[category] + 5 + (above1 < limit ? above1 : limit);

            level = 2;
            while (level < 15 && bin(d, next)) {
                level++;
            }
            if (level == 15) {
                level += bins_golomb(w, 0);
            }
            above1++;
        } else {
            equal1++;
        }
        put_level(b, index[i], bin_equal(d) ? -level : level);
    }
    return count;
}

/* The count of a block beside; -1 if it is not there. plane 0 Y, 1 Cb, 2 Cr */
static int neighbour_count(Work *w, int plane, int bx, int by)
{
    H264Mb *mb = at(w, bx, by);

    if (!mb) {
        return -1;
    }
    return plane ? mb->count[12 + plane * 4 + (by & 1) * 2 + (bx & 1)] :
                   mb->count[BLOCK(bx, by)];
}

static int block_4x4(Work *w, const Block *b, int plane, int bx, int by,
                     int category)
{
    H264Decoder *d = w->d;
    int left = neighbour_count(w, plane, bx - 1, by);
    int above = neighbour_count(w, plane, bx, by - 1);
    int nc;

    if (d->slice.cabac) {
        int missing = IS_INTRA(w->mb);

        nc = (left < 0 ? missing : left > 0) +
             2 * (above < 0 ? missing : above > 0);
        return bin(d, 85 + category * 4 + nc) ? block_cabac(w, b, category) : 0;
    }
    nc = left >= 0 && above >= 0 ? (left + above + 1) >> 1 :
         left >= 0 ? left : above >= 0 ? above : 0;
    return block_cavlc(w, b, nc);
}

/* plane as above; category 0 or 3 */
static int block_dc(Work *w, const Block *b, int plane, int category)
{
    H264Decoder *d = w->d;
    int missing = IS_INTRA(w->mb), context, count;

    if (!d->slice.cabac) {
        return category == 3 ? block_cavlc(w, b, -1) :
                               block_4x4(w, b, 0, 0, 0, 0);
    }
    context = (w->a ? (w->a->dc >> plane) & 1 : missing) +
              2 * (w->b ? (w->b->dc >> plane) & 1 : missing);
    if (!bin(d, 85 + category * 4 + context)) {
        return 0;
    }
    count = block_cabac(w, b, category);
    w->mb->dc |= 1 << plane;
    return count;
}

static int mb_chroma_qp(const H264Slice *slice, int plane, int qp)
{
    return chroma_qp[clip(0, 51, qp + slice->chroma_offset[plane])];
}

/* residual() (7.3.5.3) */
static void get_residual(Work *w)
{
    static const uint8_t scan_dc[4] = { 0, 1, 2, 3 };
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    int list = IS_INTRA(mb) ? 0 : 3, qp = d->qp;
    bool i16 = mb->kind == KIND_I16;

    memset(w->coefficient, 0, sizeof(w->coefficient));
    memset(w->luma_dc, 0, sizeof(w->luma_dc));
    memset(w->chroma_dc, 0, sizeof(w->chroma_dc));
    memset(w->chroma_coefficient, 0, sizeof(w->chroma_coefficient));
    if (i16) {
        Block b = { w->luma_dc, zigzag4, NULL, 0, 0, 16, 1 };

        block_dc(w, &b, 0, 0);
    }
    for (int i8 = 0; i8 < 4 && !w->bad; i8++) {
        if (!((mb->cbp >> i8) & 1)) {
            continue;
        }
        if (mb->transform_8x8) {
            Block b = { w->coefficient + i8 * 64, zigzag8,
                        d->scale8[list != 0][qp % 6], qp / 6, 6, 64, 1 };
            uint16_t blocks = 0x33 << ((i8 & 1) * 2 + (i8 >> 1) * 8);
            int count = 0;

            if (d->slice.cabac) {
                count = block_cabac(w, &b, 5);
            }
            for (int i = 0; i < 4; i++) {
                int bx = block_x[i8 * 4 + i], by = block_y[i8 * 4 + i];

                if (d->slice.cabac) {
                    mb->count[BLOCK(bx, by)] = count;
                } else {
                    b.scan = zigzag8 + i;
                    b.max = 16;
                    b.step = 4;
                    mb->count[BLOCK(bx, by)] = block_4x4(w, &b, 0, bx, by, 2);
                    count += mb->count[BLOCK(bx, by)];
                }
            }
            mb->coded |= count ? blocks : 0;
            continue;
        }
        for (int i = i8 * 4; i < i8 * 4 + 4 && !w->bad; i++) {
            int bx = block_x[i], by = block_y[i], block = BLOCK(bx, by);
            Block b = { w->coefficient + i * 16, zigzag4 + i16,
                        d->scale4[list][qp % 6], qp / 6, 4, 16 - i16, 1 };

            mb->count[block] = block_4x4(w, &b, 0, bx, by, i16 ? 1 : 2);
            mb->coded |= (mb->count[block] != 0) << block;
        }
    }
    for (int p = 0; p < 2 && mb->cbp & 0x30 && !w->bad; p++) {
        Block b = { w->chroma_dc[p], scan_dc, NULL, 0, 0, 4, 1 };

        block_dc(w, &b, p + 1, 3);
    }
    for (int p = 0; p < 2 && mb->cbp & 0x20; p++) {
        int qpc = mb_chroma_qp(&d->slice, p, qp);

        for (int i = 0; i < 4 && !w->bad; i++) {
            Block b = { w->chroma_coefficient[p][i], zigzag4 + 1,
                        d->scale4[list + 1 + p][qpc % 6], qpc / 6, 4, 15, 1 };

            mb->count[16 + p * 4 + i] =
                block_4x4(w, &b, p + 1, i & 1, i >> 1, 4);
        }
    }
}

/* ------------------------------------------------------------------------
 * Transforms (8.5). Arithmetic without overflow for any coefficients
 */
static void add_4x4(uint8_t *out, const int32_t *c)
{
    uint32_t t[16];

    for (int i = 0; i < 4; i++) {
        const int32_t *r = c + i * 4;
        uint32_t e0 = (uint32_t)r[0] + r[2], e1 = (uint32_t)r[0] - r[2];
        uint32_t e2 = (uint32_t)(r[1] >> 1) - r[3];
        uint32_t e3 = (uint32_t)r[1] + (r[3] >> 1);

        t[i * 4] = e0 + e3;
        t[i * 4 + 1] = e1 + e2;
        t[i * 4 + 2] = e1 - e2;
        t[i * 4 + 3] = e0 - e3;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t *r = t + i;
        uint32_t e0 = r[0] + r[8] + 32, e1 = r[0] - r[8] + 32;
        uint32_t e2 = (uint32_t)((int32_t)r[4] >> 1) - r[12];
        uint32_t e3 = r[4] + (uint32_t)((int32_t)r[12] >> 1);
        uint32_t sum[4] = { e0 + e3, e1 + e2, e1 - e2, e0 - e3 };

        for (int j = 0; j < 4; j++) {
            uint8_t *p = out + j * LINE + i;

            *p = pixel(*p + ((int32_t)sum[j] >> 6));
        }
    }
}

#define SHR(x, n) ((uint32_t)((int32_t)(x) >> (n)))

static void line_8(uint32_t *t, int s)
{
    uint32_t a0 = t[0] + t[4 * s], a2 = t[0] - t[4 * s];
    uint32_t a4 = SHR(t[2 * s], 1) - t[6 * s], a6 = t[2 * s] + SHR(t[6 * s], 1);
    uint32_t b0 = a0 + a6, b2 = a2 + a4, b4 = a2 - a4, b6 = a0 - a6;
    uint32_t a1 = t[5 * s] - t[3 * s] - t[7 * s] - SHR(t[7 * s], 1);
    uint32_t a3 = t[s] + t[7 * s] - t[3 * s] - SHR(t[3 * s], 1);
    uint32_t a5 = t[7 * s] - t[s] + t[5 * s] + SHR(t[5 * s], 1);
    uint32_t a7 = t[3 * s] + t[5 * s] + t[s] + SHR(t[s], 1);
    uint32_t b1 = a1 + SHR(a7, 2), b7 = a7 - SHR(a1, 2);
    uint32_t b3 = a3 + SHR(a5, 2), b5 = SHR(a3, 2) - a5;

    t[0] = b0 + b7;
    t[s] = b2 + b5;
    t[2 * s] = b4 + b3;
    t[3 * s] = b6 + b1;
    t[4 * s] = b6 - b1;
    t[5 * s] = b4 - b3;
    t[6 * s] = b2 - b5;
    t[7 * s] = b0 - b7;
}

static void add_8x8(uint8_t *out, const int32_t *c)
{
    uint32_t t[64];

    memcpy(t, c, sizeof(t));
    for (int i = 0; i < 8; i++) {
        line_8(t + i * 8, 1);
    }
    for (int i = 0; i < 8; i++) {
        line_8(t + i, 8);
        for (int j = 0; j < 8; j++) {
            uint8_t *p = out + j * LINE + i;

            *p = pixel(*p + ((int32_t)(t[j * 8 + i] + 32) >> 6));
        }
    }
}

/* DC of an intra 16x16 macroblock, to the first coefficient of each block */
static void spread_luma_dc(Work *w)
{
    H264Decoder *d = w->d;
    int32_t factor = d->scale4[0][d->qp % 6][0];
    uint32_t t[16];

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 4; i++) {
            int s = pass ? 4 : 1, base = pass ? i : i * 4;
            uint32_t r[4];

            for (int j = 0; j < 4; j++) {
                r[j] = pass ? t[base + j * s] : (uint32_t)w->luma_dc[base + j];
            }
            t[base] = r[0] + r[1] + r[2] + r[3];
            t[base + s] = r[0] + r[1] - r[2] - r[3];
            t[base + 2 * s] = r[0] - r[1] - r[2] + r[3];
            t[base + 3 * s] = r[0] - r[1] + r[2] - r[3];
        }
    }
    for (int i = 0; i < 16; i++) {
        w->coefficient[i * 16] = scale(t[BLOCK(block_x[i], block_y[i])], factor,
                                       d->qp / 6, 6);
    }
}

static void add_chroma(Work *w)
{
    H264Decoder *d = w->d;
    int list = IS_INTRA(w->mb) ? 1 : 4;

    if (!(w->mb->cbp & 0x30)) {
        return;
    }
    for (int p = 0; p < 2; p++) {
        int qp = mb_chroma_qp(&d->slice, p, d->qp);
        uint32_t factor = d->scale4[list + p][qp % 6][0];
        uint32_t c[4], f[4];

        for (int i = 0; i < 4; i++) {
            c[i] = w->chroma_dc[p][i];
        }
        f[0] = c[0] + c[1] + c[2] + c[3];
        f[1] = c[0] - c[1] + c[2] - c[3];
        f[2] = c[0] + c[1] - c[2] - c[3];
        f[3] = c[0] - c[1] - c[2] + c[3];
        for (int i = 0; i < 4; i++) {
            w->chroma_coefficient[p][i][0] =
                (int32_t)(f[i] * factor << (qp / 6)) >> 5;
            add_4x4(CHROMA(w, p, (i & 1) * 4, (i >> 1) * 4),
                    w->chroma_coefficient[p][i]);
        }
    }
}

/* ------------------------------------------------------------------------
 * Intra prediction (8.3)
 */
static bool can_use(const Work *w, const H264Mb *mb)
{
    return mb && (IS_INTRA(mb) || !w->d->slice.constrained_intra);
}

/*
 * 4x4 and 8x8 are the same but for the size and a filter of the neighbours.
 * n[0] is the corner, n[1..] go right above it, n[-1..] down at the left.
 */
static bool predict_directional(uint8_t *out, int size, int mode,
                                const uint8_t *n, bool left, bool above,
                                bool corner)
{
    static const uint8_t needs[9] = { 2, 1, 0, 2, 7, 7, 7, 2, 1 };
    int need = needs[mode], sum = 0, count = 0;

    if ((need & 1 && !left) || (need & 2 && !above) || (need & 4 && !corner)) {
        return false;
    }
#define N(i) ((int)n[i])
#define AVG2(i) ((N(i) + N((i) + 1) + 1) >> 1)
#define AVG3(i) ((N((i) - 1) + 2 * N(i) + N((i) + 1) + 2) >> 2)
    if (mode == 2) {
        for (int i = 1; i <= size; i++) {
            sum += (above ? n[i] : 0) + (left ? n[-i] : 0);
        }
        count = (left + above) * size;
        sum = count ? (sum + count / 2) / count : 128;
    }
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            int v = 0, z;

            switch (mode) {
            case 0:
                v = N(1 + x);
                break;
            case 1:
                v = N(-1 - y);
                break;
            case 2:
                v = sum;
                break;
            case 3:                             /* down left */
                v = x + y == 2 * size - 2 ?
                    (N(2 * size - 1) + 3 * N(2 * size) + 2) >> 2 :
                    AVG3(x + y + 2);
                break;
            case 4:                             /* down right */
                v = AVG3(x - y);
                break;
            case 5:                             /* vertical right */
                z = 2 * x - y;
                v = z >= 0 ? (z & 1 ? AVG3(x - (y >> 1)) : AVG2(x - (y >> 1))) :
                    z == -1 ? AVG3(0) : AVG3(-(y - 2 * x - 1));
                break;
            case 6:                             /* horizontal down */
                z = 2 * y - x;
                v = z >= 0 ? (z & 1 ? AVG3(-(y - (x >> 1))) :
                              AVG2(-(y - (x >> 1)) - 1)) :
                    z == -1 ? AVG3(0) : AVG3(x - 2 * y - 1);
                break;
            case 7:                             /* vertical left */
                z = x + (y >> 1);
                v = y & 1 ? AVG3(z + 2) : AVG2(z + 1);
                break;
            case 8:                             /* horizontal up */
                z = x + 2 * y;
                if (z > 2 * size - 3) {
                    v = N(-size);
                } else if (z == 2 * size - 3) {
                    v = (N(-size + 1) + 3 * N(-size) + 2) >> 2;
                } else {
                    z = y + (x >> 1);
                    v = x & 1 ? AVG3(-(z + 2)) : AVG2(-(z + 2));
                }
                break;
            }
            out[y * LINE + x] = v;
        }
    }
    return true;
#undef AVG3
#undef AVG2
#undef N
}

static bool intra_block(Work *w, int bx, int by, int size, int mode)
{
    uint8_t *out = LUMA(w, bx * 4, by * 4);
    int blocks = size / 4, order = block_order[BLOCK(bx, by)];
    bool left = bx || can_use(w, w->a), above = by || can_use(w, w->b);
    bool corner = bx ? (by || above) : by ? left : can_use(w, w->e);
    bool right;
    uint8_t store[33], *n = store + 16, f[33];

    if (by) {
        right = bx + blocks < 4 &&
                block_order[BLOCK(bx + blocks, by - 1)] < order;
    } else {
        right = bx + blocks < 4 ? above : can_use(w, w->c);
    }
    n[0] = out[-LINE - 1];
    for (int i = 0; i < size; i++) {
        n[-1 - i] = out[i * LINE - 1];
        n[1 + i] = out[-LINE + i];
        n[1 + size + i] = out[-LINE + (right ? size + i : size - 1)];
    }
    if (size == 8) {                    /* 8.3.2.2.1 */
        uint8_t *g = f + 16;

        memcpy(f, store, sizeof(f));
        if (above) {
            g[1] = ((corner ? n[0] : n[1]) + 2 * n[1] + n[2] + 2) >> 2;
            for (int i = 2; i < 16; i++) {
                g[i] = (n[i - 1] + 2 * n[i] + n[i + 1] + 2) >> 2;
            }
            g[16] = (n[15] + 3 * n[16] + 2) >> 2;
        }
        if (corner) {
            g[0] = above && left ? (n[-1] + 2 * n[0] + n[1] + 2) >> 2 :
                   above ? (3 * n[0] + n[1] + 2) >> 2 :
                   left ? (3 * n[0] + n[-1] + 2) >> 2 : n[0];
        }
        if (left) {
            g[-1] = ((corner ? n[0] : n[-1]) + 2 * n[-1] + n[-2] + 2) >> 2;
            for (int i = 2; i < 8; i++) {
                g[-i] = (n[1 - i] + 2 * n[-i] + n[-i - 1] + 2) >> 2;
            }
            g[-8] = (n[-7] + 3 * n[-8] + 2) >> 2;
        }
        n = g;
    }
    return predict_directional(out, size, mode, n, left, above, corner);
}

/* Modes: 0 vertical, 1 horizontal, 2 DC, 3 plane. Luma 16x16 and chroma 8x8 */
static bool predict_whole(uint8_t *out, int size, int mode, bool left,
                          bool above, bool corner)
{
    const uint8_t *top = out - LINE;
    int h = 0, v = 0, half = size / 2, a, b, c;

    if ((mode == 0 && !above) || (mode == 1 && !left) ||
        (mode == 3 && !(left && above && corner))) {
        return false;
    }
    if (mode == 2 && size == 8) {               /* each 4x4 on its own */
        for (int i = 0; i < 4; i++) {
            int bx = (i & 1) * 4, by = (i >> 1) * 4, st = 0, sl = 0, dc;

            for (int j = 0; j < 4; j++) {
                st += top[bx + j];
                sl += out[(by + j) * LINE - 1];
            }
            if (i == 1 && above) {
                dc = (st + 2) >> 2;
            } else if (i == 2 && left) {
                dc = (sl + 2) >> 2;
            } else if (above && left) {
                dc = (st + sl + 4) >> 3;
            } else {
                dc = above ? (st + 2) >> 2 : left ? (sl + 2) >> 2 : 128;
            }
            for (int j = 0; j < 4; j++) {
                memset(out + (by + j) * LINE + bx, dc, 4);
            }
        }
        return true;
    }
    if (mode == 2) {
        int sum = 0, count = (left + above) * size;

        for (int i = 0; i < size; i++) {
            sum += (above ? top[i] : 0) + (left ? out[i * LINE - 1] : 0);
        }
        sum = count ? (sum + count / 2) / count : 128;
        for (int y = 0; y < size; y++) {
            memset(out + y * LINE, sum, size);
        }
        return true;
    }
    if (mode < 2) {
        for (int y = 0; y < size; y++) {
            if (mode == 0) {
                memcpy(out + y * LINE, top, size);
            } else {
                memset(out + y * LINE, out[y * LINE - 1], size);
            }
        }
        return true;
    }
    for (int i = 1; i <= half; i++) {
        h += i * (top[half - 1 + i] - top[half - 1 - i]);
        v += i * (out[(half - 1 + i) * LINE - 1] -
                  out[(half - 1 - i) * LINE - 1]);
    }
    a = 16 * (out[(size - 1) * LINE - 1] + top[size - 1]);
    b = size == 16 ? (5 * h + 32) >> 6 : (34 * h + 32) >> 6;
    c = size == 16 ? (5 * v + 32) >> 6 : (34 * v + 32) >> 6;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            out[y * LINE + x] = pixel((a + b * (x - half + 1) +
                                       c * (y - half + 1) + 16) >> 5);
        }
    }
    return true;
}

static void make_intra(Work *w)
{
    H264Mb *mb = w->mb;
    bool left = can_use(w, w->a), above = can_use(w, w->b);
    bool corner = can_use(w, w->e), good = true;

    if (mb->kind == KIND_I16) {
        good = predict_whole(LUMA(w, 0, 0), 16, mb->mode[0], left, above, corner);
        spread_luma_dc(w);
    }
    for (int i = 0; i < 16 && good; i++) {
        int bx = block_x[i], by = block_y[i];

        if (mb->kind == KIND_I8) {
            good = intra_block(w, bx, by, 8, mb->mode[BLOCK(bx, by)]);
            add_8x8(LUMA(w, bx * 4, by * 4), w->coefficient + i * 16);
            i += 3;
            continue;
        }
        if (mb->kind == KIND_I4) {
            good = intra_block(w, bx, by, 4, mb->mode[BLOCK(bx, by)]);
        }
        add_4x4(LUMA(w, bx * 4, by * 4), w->coefficient + i * 16);
    }
    for (int p = 0; p < 2 && good; p++) {
        static const uint8_t modes[4] = { 2, 1, 0, 3 };

        good = predict_whole(CHROMA(w, p, 0, 0), 8, modes[mb->chroma_mode], left,
                             above, corner);
    }
    if (!good) {
        w->bad = true;
        return;
    }
    add_chroma(w);
}

/* ------------------------------------------------------------------------
 * Motion compensation (8.4.2)
 */
static bool load_reference(H264Decoder *d, int number)
{
    size_t size = (size_t)d->width * d->height * 256;

    if (!d->ref_loaded[number]) {
        if (!d->ref_y[number]) {
            d->ref_y[number] = malloc(size);
            d->ref_uv[number] = malloc(size / 2);
        }
        d->ref_bad[number] = !d->ref_y[number] || !d->ref_uv[number] ||
            !d->io.reference(d->io.opaque, number, d->ref_y[number],
                             d->ref_uv[number]);
        d->ref_loaded[number] = true;
    }
    return !d->ref_bad[number];
}

/* Outside the picture its border goes on. A pixel has "step" bytes */
static const uint8_t *fetch(const uint8_t *plane, int width, int height,
                            int step, int x, int y, int w, int h, uint8_t *store,
                            int *stride)
{
    if (x >= 0 && y >= 0 && x + w <= width && y + h <= height) {
        *stride = width * step;
        return plane + (size_t)y * width * step + x * step;
    }
    for (int j = 0; j < h; j++) {
        const uint8_t *line = plane +
            (size_t)clip(0, height - 1, y + j) * width * step;

        for (int i = 0; i < w; i++) {
            memcpy(store + (j * w + i) * step,
                   line + clip(0, width - 1, x + i) * step, step);
        }
    }
    *stride = w * step;
    return store;
}

#define TAP6(p, s) ((p)[-2 * (s)] - 5 * (p)[-(s)] + 20 * (p)[0] + \
                    20 * (p)[s] - 5 * (p)[2 * (s)] + (p)[3 * (s)])

static void half_pixels(uint8_t *out, const uint8_t *in, int stride, int step,
                        int w, int h)
{
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const uint8_t *p = in + y * stride + x;

            out[y * 16 + x] = pixel((TAP6(p, step) + 16) >> 5);
        }
    }
}

static void average(uint8_t *out, const uint8_t *in, int stride, int w, int h)
{
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            out[y * 16 + x] = (out[y * 16 + x] + in[y * stride + x] + 1) >> 1;
        }
    }
}

/* Lines of 16 bytes come out */
static void luma_block(uint8_t *out, const uint8_t *in, int stride, int w, int h,
                       int fx, int fy)
{
    uint8_t other[16 * 16];

    if (!fx && !fy) {
        for (int y = 0; y < h; y++) {
            memcpy(out + y * 16, in + y * stride, w);
        }
    } else if (!fy) {
        half_pixels(out, in, stride, 1, w, h);
        if (fx != 2) {
            average(out, in + (fx == 3), stride, w, h);
        }
    } else if (!fx) {
        half_pixels(out, in, stride, stride, w, h);
        if (fy != 2) {
            average(out, in + (fy == 3) * stride, stride, w, h);
        }
    } else if (fx == 2 || fy == 2) {
        int middle[21 * 16];

        for (int y = 0; y < h + 5; y++) {
            for (int x = 0; x < w; x++) {
                middle[y * 16 + x] = TAP6(in + (y - 2) * stride + x, 1);
            }
        }
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const int *p = middle + (y + 2) * 16 + x;

                out[y * 16 + x] = pixel((TAP6(p, 16) + 512) >> 10);
            }
        }
        if (fy != 2) {
            half_pixels(other, in + (fy == 3) * stride, stride, 1, w, h);
            average(out, other, 16, w, h);
        } else if (fx != 2) {
            half_pixels(other, in + (fx == 3), stride, stride, w, h);
            average(out, other, 16, w, h);
        }
    } else {
        half_pixels(out, in + (fy == 3) * stride, stride, 1, w, h);
        half_pixels(other, in + (fx == 3), stride, stride, w, h);
        average(out, other, 16, w, h);
    }
}

typedef struct Prediction {
    uint8_t y[16 * 16], c[2][16 * 8];
} Prediction;

/* bx, by, w, h in pixels, inside the macroblock */
static void predict_from(Work *w, int list, int index, const int16_t *mv,
                         int bx, int by, int bw, int bh, Prediction *out)
{
    H264Decoder *d = w->d;
    int number = d->slice.ref[list][index];
    int width = d->width * 16, height = d->height * 16, stride;
    int x = w->x * 16 + bx, y = w->y * 16 + by, fx, fy;
    uint8_t store[21 * 21];
    const uint8_t *in;

    if (!load_reference(d, number)) {
        w->bad = true;
        return;
    }
    in = fetch(d->ref_y[number], width, height, 1, x + (mv[0] >> 2) - 2,
               y + (mv[1] >> 2) - 2, bw + 5, bh + 5, store, &stride);
    luma_block(out->y, in + 2 * stride + 2, stride, bw, bh, mv[0] & 3,
               mv[1] & 3);
    fx = mv[0] & 7;
    fy = mv[1] & 7;
    in = fetch(d->ref_uv[number], width / 2, height / 2, 2, x / 2 + (mv[0] >> 3),
               y / 2 + (mv[1] >> 3), bw / 2 + 1, bh / 2 + 1, store, &stride);
    for (int j = 0; j < bh / 2; j++) {
        for (int i = 0; i < bw; i++) {
            const uint8_t *p = in + j * stride + i;

            out->c[i & 1][j * 16 + i / 2] =
                ((8 - fx) * (8 - fy) * p[0] + fx * (8 - fy) * p[2] +
                 (8 - fx) * fy * p[stride] + fx * fy * p[stride + 2] + 32) >> 6;
        }
    }
}

/* One plane of a prediction into the macroblock, with weights (8.4.2.3) */
static void weigh(uint8_t *out, const uint8_t *p0, const uint8_t *p1, int w,
                  int h, bool weighted, int shift, int w0, int o0, int w1, int o1)
{
    for (int y = 0; y < h; y++, out += LINE, p0 += 16, p1 += 16) {
        if (!weighted && p0 == p1) {
            memcpy(out, p0, w);
            continue;
        }
        for (int x = 0; x < w; x++) {
            if (!weighted) {
                out[x] = (p0[x] + p1[x] + 1) >> 1;
            } else if (p0 == p1) {
                out[x] = pixel((shift ? (p0[x] * w0 + (1 << (shift - 1))) >> shift
                                      : p0[x] * w0) + o0);
            } else {
                out[x] = pixel(((p0[x] * w0 + p1[x] * w1 + (1 << shift)) >>
                                (shift + 1)) + ((o0 + o1 + 1) >> 1));
            }
        }
    }
}

static void predict_part(Work *w, int bx, int by, int bw, int bh)
{
    const H264Slice *slice = &w->d->slice;
    const H264Mb *mb = w->mb;
    int block = BLOCK(bx / 4, by / 4), i8 = (by / 8) * 2 + bx / 8;
    int ref0 = mb->ref[0][i8], ref1 = mb->ref[1][i8];
    int first = ref0 >= 0 ? 0 : 1;
    bool two = ref0 >= 0 && ref1 >= 0, weighted = slice->weighting == 1;
    Prediction p[2], *p0 = &p[first], *p1 = two ? &p[1] : p0;

    if (ref0 >= 0) {
        predict_from(w, 0, ref0, mb->mv[0][block], bx, by, bw, bh, &p[0]);
    }
    if (ref1 >= 0) {
        predict_from(w, 1, ref1, mb->mv[1][block], bx, by, bw, bh, &p[1]);
    }
    if (w->bad) {
        return;
    }
    for (int plane = 0; plane < 3; plane++) {
        int shift = 0, w0 = 0, w1 = 0, o0 = 0, o1 = 0;
        int half = plane != 0;

        if (weighted) {
            const H264Weight *e0 = &slice->weight[first][first ? ref1 : ref0];
            const H264Weight *e1 = &slice->weight[1][ref1 < 0 ? 0 : ref1];

            shift = slice->weight_shift[half];
            w0 = e0->weight[plane];
            o0 = e0->offset[plane];
            w1 = e1->weight[plane];
            o1 = e1->offset[plane];
        } else if (slice->weighting == 2 && two) {
            shift = 5;
            w1 = w->d->implicit[ref0][ref1];
            w0 = 64 - w1;
        }
        weigh(plane ? CHROMA(w, plane - 1, bx / 2, by / 2) : LUMA(w, bx, by),
              plane ? p0->c[plane - 1] : p0->y, plane ? p1->c[plane - 1] : p1->y,
              bw >> half, bh >> half, shift || w0 || w1 || weighted, shift,
              w0, o0, w1, o1);
    }
}

static bool same_motion(const H264Mb *mb, int block, int other)
{
    return !memcmp(mb->mv[0][block], mb->mv[0][other], 4) &&
           !memcmp(mb->mv[1][block], mb->mv[1][other], 4);
}

static void make_inter(Work *w)
{
    H264Mb *mb = w->mb;
    bool same = true;

    for (int i = 1; i < 16 && same; i++) {
        same = same_motion(mb, 0, i);
    }
    for (int list = 0; list < 2; list++) {
        for (int i = 1; i < 4; i++) {
            same &= mb->ref[list][i] == mb->ref[list][0];
        }
    }
    if (same) {
        predict_part(w, 0, 0, 16, 16);
    }
    for (int i8 = 0; i8 < 4 && !same && !w->bad; i8++) {
        int bx = (i8 & 1) * 2, by = (i8 >> 1) * 2, block = BLOCK(bx, by);

        if (same_motion(mb, block, block + 1) &&
            same_motion(mb, block, block + 4) &&
            same_motion(mb, block, block + 5)) {
            predict_part(w, bx * 4, by * 4, 8, 8);
            continue;
        }
        for (int i = 0; i < 4 && !w->bad; i++) {
            predict_part(w, (bx + (i & 1)) * 4, (by + (i >> 1)) * 4, 4, 4);
        }
    }
    if (w->bad) {
        return;
    }
    for (int i = 0; i < 16; i++) {
        uint8_t *out = LUMA(w, block_x[i] * 4, block_y[i] * 4);

        if (!((mb->coded >> BLOCK(block_x[i], block_y[i])) & 1)) {
            continue;
        }
        if (mb->transform_8x8) {
            add_8x8(out, w->coefficient + i * 16);
            i += 3;
        } else {
            add_4x4(out, w->coefficient + i * 16);
        }
    }
    add_chroma(w);
}

/* ------------------------------------------------------------------------
 * Motion vectors (8.4.1)
 */

/* Reference index of a block beside, -1 none, -2 not there */
static int motion_at(Work *w, int list, int bx, int by, int order,
                     const int16_t **mv)
{
    static const int16_t none[2];
    H264Mb *mb = at(w, bx, by);
    int ref;

    *mv = none;
    if (!mb || (mb == w->mb && block_order[BLOCK(bx, by)] >= order)) {
        return -2;
    }
    ref = mb->ref[list][((by & 3) >> 1) * 2 + ((bx & 3) >> 1)];
    if (ref >= 0) {
        *mv = mb->mv[list][BLOCK(bx, by)];
    }
    return ref;
}

typedef struct Neighbours {
    int ref[3];
    const int16_t *mv[3];
} Neighbours;

static void look_around(Work *w, int list, int bx, int by, int bw, Neighbours *n)
{
    int order = block_order[BLOCK(bx, by)];

    n->ref[0] = motion_at(w, list, bx - 1, by, order, &n->mv[0]);
    n->ref[1] = motion_at(w, list, bx, by - 1, order, &n->mv[1]);
    n->ref[2] = motion_at(w, list, bx + bw, by - 1, order, &n->mv[2]);
    if (n->ref[2] == -2) {
        n->ref[2] = motion_at(w, list, bx - 1, by - 1, order, &n->mv[2]);
    }
}

static int median(int a, int b, int c)
{
    int low = a < b ? a : b, high = a < b ? b : a;

    return c < low ? low : c > high ? high : c;
}

static void predict_median(const Neighbours *n, int ref, int16_t *mv)
{
    int equal = 0, which = 0;

    if (n->ref[1] == -2 && n->ref[2] == -2 && n->ref[0] != -2) {
        memcpy(mv, n->mv[0], 4);
        return;
    }
    for (int i = 0; i < 3; i++) {
        if (n->ref[i] == ref) {
            equal++;
            which = i;
        }
    }
    if (equal == 1) {
        memcpy(mv, n->mv[which], 4);
        return;
    }
    for (int i = 0; i < 2; i++) {
        mv[i] = median(n->mv[0][i], n->mv[1][i], n->mv[2][i]);
    }
}

/* bw, bh in blocks. Partitions of 16x8 and 8x16 have a favourite neighbour */
static void predict_mv(Work *w, int list, int ref, int bx, int by, int bw, int bh,
                       int16_t *mv)
{
    Neighbours n;
    int favourite = -1;

    look_around(w, list, bx, by, bw, &n);
    if (bw == 4 && bh == 2) {
        favourite = by ? 0 : 1;
    } else if (bw == 2 && bh == 4) {
        favourite = bx ? 2 : 0;
    }
    if (favourite >= 0 && n.ref[favourite] == ref) {
        memcpy(mv, n.mv[favourite], 4);
    } else {
        predict_median(&n, ref, mv);
    }
}

static void set_mv(H264Mb *mb, int list, int bx, int by, int bw, int bh,
                   const int16_t *mv)
{
    for (int y = by; y < by + bh; y++) {
        for (int x = bx; x < bx + bw; x++) {
            memcpy(mb->mv[list][BLOCK(x, y)], mv, 4);
        }
    }
}

static void skip_p(Work *w)
{
    H264Mb *mb = w->mb;
    int16_t mv[2] = { 0, 0 };
    Neighbours n;

    memset(mb->ref[0], 0, 4);
    look_around(w, 0, 0, 0, 4, &n);
    if (n.ref[0] != -2 && n.ref[1] != -2 &&
        (n.ref[0] || n.mv[0][0] || n.mv[0][1]) &&
        (n.ref[1] || n.mv[1][0] || n.mv[1][1])) {
        predict_median(&n, 0, mv);
    }
    set_mv(mb, 0, 0, 0, 4, 4, mv);
}

/* Motion data as it is kept: vectors, then tags with the index in bits 3:0 */
static uint32_t get_le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(uint8_t *p, uint32_t value)
{
    for (int i = 0; i < 4; i++) {
        p[i] = value >> (i * 8);
    }
}

static void store_motion(Work *w)
{
    H264Decoder *d = w->d;
    const H264Mb *mb = w->mb;
    uint8_t data[H264_MOTION];

    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < 16; i++) {
            put_le32(data + list * 64 + i * 4,
                     (uint16_t)mb->mv[list][i][0] |
                     (uint32_t)(uint16_t)mb->mv[list][i][1] << 16);
        }
        for (int i = 0; i < 4; i++) {
            int ref = mb->ref[list][i];

            put_le32(data + 128 + list * 16 + i * 4,
                     ref < 0 ? NO_TAG : mb->tag[list][i] | (ref & 15));
        }
    }
    d->io.store_motion(d->io.opaque, d->mb, data);
}

/* DistScaleFactor of references with these POCs */
static int distance_scale(int32_t current, int32_t poc0, int32_t poc1)
{
    int tb = clip(-128, 127, (int32_t)((uint32_t)current - poc0));
    int td = clip(-128, 127, (int32_t)((uint32_t)poc1 - poc0));
    int tx = td ? (16384 + abs(td / 2)) / td : 0;

    return clip(-1024, 1023, (tb * tx + 32) >> 6);
}

/* The 8x8 blocks of the mask get the motion of direct mode (8.4.1.2) */
static void direct_motion(Work *w, int mask)
{
    H264Decoder *d = w->d;
    const H264Slice *slice = &d->slice;
    H264Mb *mb = w->mb;
    int other = slice->ref[1][0], ref[2] = { -1, -1 };
    int16_t predicted[2][2] = { { 0 } };
    uint8_t data[H264_MOTION];
    bool spatial = slice->direct_spatial, both_none = false;

    d->io.load_motion(d->io.opaque, other, d->mb, data);
    if (spatial) {
        for (int list = 0; list < 2; list++) {
            Neighbours n;

            look_around(w, list, 0, 0, 4, &n);
            for (int i = 0; i < 3; i++) {
                if (n.ref[i] >= 0 && (ref[list] < 0 || n.ref[i] < ref[list])) {
                    ref[list] = n.ref[i];
                }
            }
            if (ref[list] >= 0) {
                predict_median(&n, ref[list], predicted[list]);
            }
        }
        if (ref[0] < 0 && ref[1] < 0) {
            ref[0] = ref[1] = 0;
            both_none = true;
        }
    }
    for (int i = 0; i < 16; i++) {
        int i8 = i >> 2, bx = block_x[i], by = block_y[i], from, list = 0;
        uint32_t tag;
        int16_t mv[2], out[2][2];

        if (!((mask >> i8) & 1)) {
            i += 3;
            continue;
        }
        /* The corner's vector counts for the whole 8x8 block */
        from = slice->direct_8x8_inference ? (i8 >> 1) * 12 + (i8 & 1) * 3 :
               BLOCK(bx, by);
        tag = get_le32(data + 128 + i8 * 4);
        if (tag == NO_TAG) {
            tag = get_le32(data + 144 + i8 * 4);
            list = 1;
        }
        mv[0] = get_le32(data + list * 64 + from * 4);
        mv[1] = get_le32(data + list * 64 + from * 4) >> 16;
        if (tag == NO_TAG) {
            mv[0] = mv[1] = 0;
        }
        if (spatial) {
            bool still = !slice->long_term[other] && tag != NO_TAG &&
                         !(tag & 15) && abs(mv[0]) <= 1 && abs(mv[1]) <= 1;

            for (int l = 0; l < 2; l++) {
                bool zero = both_none || ref[l] < 0 || (!ref[l] && still);

                mb->ref[l][i8] = ref[l];
                memcpy(out[l], zero ? (int16_t[2]) { 0, 0 } : predicted[l], 4);
            }
        } else {
            int index = 0, number, factor;

            if (tag != NO_TAG) {
                while (index < slice->refs[0] &&
                       slice->tag[slice->ref[0][index]] != (tag & ~15u)) {
                    index++;
                }
                if (index == slice->refs[0]) {  /* a reference that is lost */
                    index = 0;
                }
            }
            number = slice->ref[0][index];
            factor = distance_scale(slice->current_poc, slice->poc[number],
                                    slice->poc[other]);
            mb->ref[0][i8] = index;
            mb->ref[1][i8] = 0;
            for (int j = 0; j < 2; j++) {
                if (slice->long_term[number] ||
                    slice->poc[number] == slice->poc[other]) {
                    out[0][j] = mv[j];
                    out[1][j] = 0;
                } else {
                    out[0][j] = (factor * mv[j] + 128) >> 8;
                    out[1][j] = out[0][j] - mv[j];
                }
            }
        }
        for (int l = 0; l < 2; l++) {
            set_mv(mb, l, bx, by, 1, 1, out[l]);
        }
    }
}

/* ------------------------------------------------------------------------
 * Syntax elements of a macroblock
 */
static int get_ref(Work *w, int list, int i8)
{
    H264Decoder *d = w->d;
    int refs = d->slice.refs[list], value = 0;
    int bx = (i8 & 1) * 2, by = (i8 >> 1) * 2;

    if (d->slice.cabac) {
        H264Mb *a = at(w, bx - 1, by), *b = at(w, bx, by - 1);
        int left = (by & 2) | (((bx - 1) & 3) >> 1);
        int above = ((by - 1) & 2) | (bx >> 1);
        int context = 0;

        if (refs < 2) {
            return 0;
        }
        context = (a ? (a->ref_above0[list] >> left) & 1 : 0) +
                  2 * (b ? (b->ref_above0[list] >> above) & 1 : 0);
        while (bin(d, 54 + context)) {
            context = (context >> 2) + 4;
            if (++value >= 32) {
                break;
            }
        }
    } else if (refs == 2) {
        value = !get_bits(d, 1);
    } else if (refs > 2) {
        value = get_ue(w);
    }
    if (value >= refs) {
        w->bad = true;
        return 0;
    }
    return value;
}

static int get_mvd(Work *w, int list, int bx, int by, int axis)
{
    H264Decoder *d = w->d;
    H264Mb *a, *b;
    int sum, value = 1, context, base = 40 + axis * 7;

    if (!d->slice.cabac) {
        return get_se(w);
    }
    a = at(w, bx - 1, by);
    b = at(w, bx, by - 1);
    sum = (a ? a->mvd[list][BLOCK(bx - 1, by)][axis] : 0) +
          (b ? b->mvd[list][BLOCK(bx, by - 1)][axis] : 0);
    if (!bin(d, base + (sum > 2) + (sum > 32))) {
        return 0;
    }
    context = base + 3;
    while (value < 9 && bin(d, context)) {
        context += value < 4;
        value++;
    }
    if (value == 9) {
        value += bins_golomb(w, 3);
    }
    return bin_equal(d) ? -value : value;
}

static void get_vector(Work *w, int list, int bx, int by, int bw, int bh,
                       int shape_w, int shape_h)
{
    H264Mb *mb = w->mb;
    int ref = mb->ref[list][(by >> 1) * 2 + (bx >> 1)], delta[2];
    int16_t mv[2];

    predict_mv(w, list, ref, bx, by, shape_w, shape_h, mv);
    for (int i = 0; i < 2; i++) {
        delta[i] = get_mvd(w, list, bx, by, i);
        mv[i] = (uint32_t)mv[i] + delta[i];
        delta[i] = clip(0, 127, delta[i] < 0 ? -(int64_t)delta[i] > 127 ? 127 :
                                -delta[i] : delta[i]);
    }
    set_mv(mb, list, bx, by, bw, bh, mv);
    for (int y = by; y < by + bh; y++) {
        for (int x = bx; x < bx + bw; x++) {
            mb->mvd[list][BLOCK(x, y)][0] = delta[0];
            mb->mvd[list][BLOCK(x, y)][1] = delta[1];
        }
    }
}

static void set_ref(H264Mb *mb, int list, int i8, int ref)
{
    mb->ref[list][i8] = ref;
    if (ref > 0) {
        mb->ref_above0[list] |= 1 << i8;
    }
}

/* mb_type of P and B: shape 0 16x16, 1 16x8, 2 8x16; bit 0, 1: lists 0, 1 */
static void get_partitions(Work *w, int shape, const uint8_t *lists)
{
    H264Mb *mb = w->mb;
    int parts = shape ? 2 : 1;
    int bw = shape == 2 ? 2 : 4, bh = shape == 1 ? 2 : 4;

    for (int list = 0; list < 2; list++) {
        for (int part = 0; part < parts; part++) {
            int i8 = shape == 1 ? part * 2 : part;
            int ref = -1;

            if ((lists[part] >> list) & 1) {
                ref = get_ref(w, list, i8);
            }
            set_ref(mb, list, i8, ref);
            if (shape != 1) {
                set_ref(mb, list, i8 + 2, ref);
            }
            if (shape != 2) {
                set_ref(mb, list, i8 + 1, ref);
            }
            if (!shape) {
                set_ref(mb, list, 3, ref);
            }
        }
    }
    for (int list = 0; list < 2; list++) {
        for (int part = 0; part < parts && !w->bad; part++) {
            if ((lists[part] >> list) & 1) {
                get_vector(w, list, shape == 2 ? part * 2 : 0,
                           shape == 1 ? part * 2 : 0, bw, bh, bw, bh);
            }
        }
    }
}

static int get_sub_type(Work *w)
{
    H264Decoder *d = w->d;
    int type;

    if (d->slice.type == H264_P) {
        if (!d->slice.cabac) {
            type = get_ue(w);
            w->bad |= type > 3;
            return type & 3;
        }
        return bin(d, 21) ? 0 : !bin(d, 22) ? 1 : bin(d, 23) ? 2 : 3;
    }
    if (!d->slice.cabac) {
        type = get_ue(w);
        w->bad |= type > 12;
        return w->bad ? 0 : type;
    }
    if (!bin(d, 36)) {
        return 0;
    }
    if (!bin(d, 37)) {
        return 1 + bin(d, 39);
    }
    type = 3;
    if (bin(d, 38)) {
        if (bin(d, 39)) {
            return 11 + bin(d, 39);
        }
        type += 4;
    }
    type += 2 * bin(d, 39);
    return type + bin(d, 39);
}

/* True if transform_size_8x8_flag is possible */
static bool get_sub_partitions(Work *w, bool refs_are_0)
{
    /* Of B: lists and shape: 0 8x8, 1 8x4, 2 4x8, 3 4x4 */
    static const uint8_t b_lists[13] = { 0, 1, 2, 3, 1, 1, 2, 2, 3, 3, 1, 2, 3 };
    static const uint8_t b_shape[13] = { 0, 0, 0, 0, 1, 2, 1, 2, 1, 2, 3, 3, 3 };
    const H264Slice *slice = &w->d->slice;
    H264Mb *mb = w->mb;
    uint8_t lists[4], shape[4];
    int direct = 0;
    bool large = true;

    for (int i = 0; i < 4; i++) {
        int type = get_sub_type(w);

        if (slice->type == H264_P) {
            lists[i] = 1;
            shape[i] = type;
        } else {
            lists[i] = b_lists[type];
            shape[i] = b_shape[type];
            direct |= !type << i;
        }
        large &= direct >> i & 1 ? slice->direct_8x8_inference : !shape[i];
    }
    if (w->bad) {
        return false;
    }
    if (direct) {
        direct_motion(w, direct);
    }
    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < 4; i++) {
            if ((direct >> i) & 1) {
                continue;
            }
            set_ref(mb, list, i, !((lists[i] >> list) & 1) ? -1 :
                    refs_are_0 ? 0 : get_ref(w, list, i));
        }
    }
    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < 4; i++) {
            int bw = shape[i] >= 2 ? 1 : 2, bh = shape[i] & 1 ? 1 : 2;

            if (!((lists[i] >> list) & 1)) {
                continue;
            }
            for (int y = 0; y < 2; y += bh) {
                for (int x = 0; x < 2 && !w->bad; x += bw) {
                    get_vector(w, list, (i & 1) * 2 + x, (i >> 1) * 2 + y, bw, bh,
                               bw, bh);
                }
            }
        }
    }
    return large;
}

/* mb_type of I; in P and B slices what follows their prefix */
static int bins_intra_type(Work *w, int base, bool intra_slice)
{
    H264Decoder *d = w->d;
    int type;

    if (intra_slice) {
        int context = (w->a && w->a->kind != KIND_I4 && w->a->kind != KIND_I8) +
                      (w->b && w->b->kind != KIND_I4 && w->b->kind != KIND_I8);

        if (!bin(d, base + context)) {
            return 0;
        }
        base += 2;
    } else if (!bin(d, base)) {
        return 0;
    }
    if (bin_last(d)) {
        return 25;
    }
    type = 1 + 12 * bin(d, base + 1);
    if (bin(d, base + 2)) {
        type += 4 + 4 * bin(d, base + 2 + intra_slice);
    }
    type += 2 * bin(d, base + 3 + intra_slice);
    return type + bin(d, base + 3 + 2 * intra_slice);
}

/* As in the syntax: intra types follow those of the slice */
static int get_type(Work *w)
{
    H264Decoder *d = w->d;
    int bits;

    if (!d->slice.cabac) {
        return get_ue(w);
    }
    if (d->slice.type == H264_I) {
        return bins_intra_type(w, 3, true);
    }
    if (d->slice.type == H264_P) {
        if (bin(d, 14)) {
            return 5 + bins_intra_type(w, 17, false);
        }
        return bin(d, 15) ? 2 - bin(d, 17) : 3 * bin(d, 16);
    }
    if (!bin(d, 27 + (w->a && !w->a->direct) + (w->b && !w->b->direct))) {
        return 0;
    }
    if (!bin(d, 30)) {
        return 1 + bin(d, 32);
    }
    bits = bin(d, 31) << 3;
    bits |= bin(d, 32) << 2;
    bits |= bin(d, 32) << 1;
    bits |= bin(d, 32);
    if (bits < 8) {
        return bits + 3;
    } else if (bits == 13) {
        return 23 + bins_intra_type(w, 32, false);
    } else if (bits == 14) {
        return 11;
    } else if (bits == 15) {
        return 22;
    }
    bits = bits << 1 | bin(d, 32);
    return bits - 4;
}

static int mode_at(Work *w, int bx, int by)
{
    H264Mb *mb = at(w, bx, by);

    if (!can_use(w, mb)) {
        return -1;
    }
    return mb->kind == KIND_I4 || mb->kind == KIND_I8 ? mb->mode[BLOCK(bx, by)] :
                                                        2;
}

static void get_intra_modes(Work *w)
{
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    int step = mb->kind == KIND_I8 ? 4 : 1;

    for (int i = 0; i < 16; i += step) {
        int bx = block_x[i], by = block_y[i];
        int left = mode_at(w, bx - 1, by), above = mode_at(w, bx, by - 1);
        int mode = left < 0 || above < 0 ? 2 : left < above ? left : above;
        bool cabac = d->slice.cabac;

        if (!(cabac ? bin(d, 68) : (int)get_bits(d, 1))) {
            int rest;

            if (cabac) {
                rest = bin(d, 69);
                rest |= bin(d, 69) << 1;
                rest |= bin(d, 69) << 2;
            } else {
                rest = get_bits(d, 3);
            }
            mode = rest + (rest >= mode);
        }
        mb->mode[BLOCK(bx, by)] = mode;
        if (step == 4) {
            mb->mode[BLOCK(bx + 1, by)] = mode;
            mb->mode[BLOCK(bx, by + 1)] = mode;
            mb->mode[BLOCK(bx + 1, by + 1)] = mode;
        }
    }
}

static void get_chroma_mode(Work *w)
{
    H264Decoder *d = w->d;
    int mode;

    if (d->slice.cabac) {
        mode = bin(d, 64 + (w->a && w->a->chroma_mode) +
                      (w->b && w->b->chroma_mode));
        if (mode) {
            mode += bin(d, 67);
            mode += mode == 2 && bin(d, 67);
        }
    } else {
        mode = get_ue(w);
        w->bad |= mode < 0 || mode > 3;
    }
    w->mb->chroma_mode = mode & 3;
}

static void get_cbp(Work *w)
{
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    int cbp = 0, context;

    if (!d->slice.cabac) {
        uint32_t code = get_ue(w);

        w->bad |= code > 47;
        mb->cbp = w->bad ? 0 : IS_INTRA(mb) ? cbp_intra[code] : cbp_inter[code];
        return;
    }
    for (int i = 0; i < 4; i++) {
        int left = i & 1 ? !((cbp >> (i - 1)) & 1) :
                   w->a && !((w->a->cbp >> (i + 1)) & 1);
        int above = i & 2 ? !((cbp >> (i - 2)) & 1) :
                    w->b && !((w->b->cbp >> (i + 2)) & 1);

        cbp |= bin(d, 73 + left + 2 * above) << i;
    }
    context = (w->a && w->a->cbp >> 4) + 2 * (w->b && w->b->cbp >> 4);
    if (bin(d, 77 + context)) {
        context = (w->a && w->a->cbp >> 4 == 2) + 2 * (w->b && w->b->cbp >> 4 == 2);
        cbp |= 16 << bin(d, 81 + context);
    }
    mb->cbp = cbp;
}

static void get_transform_size(Work *w)
{
    H264Decoder *d = w->d;

    w->mb->transform_8x8 = d->slice.cabac ?
        bin(d, 399 + (w->a && w->a->transform_8x8) +
               (w->b && w->b->transform_8x8)) : (int)get_bits(d, 1);
}

static void get_qp_delta(Work *w)
{
    H264Decoder *d = w->d;
    int delta;

    if (d->slice.cabac) {
        int context = d->last_delta, value = 0;

        while (bin(d, 60 + context)) {
            context = 2 + (context >> 1);
            if (++value > 52) {
                w->bad = true;
                return;
            }
        }
        delta = value & 1 ? (value + 1) >> 1 : -(value >> 1);
    } else {
        delta = get_se(w);
    }
    if (delta < -26 || delta > 25) {
        w->bad = true;
        return;
    }
    d->last_delta = delta != 0;
    d->qp = (d->qp + delta + 52) % 52;
}

static void get_pcm(Work *w)
{
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    const uint8_t *from;

    d->bit = (d->bit + 7) & ~7;
    if (d->bit / 8 + 384 > d->length) {
        w->bad = true;
        return;
    }
    from = d->window + d->bit / 8;
    for (int y = 0; y < 16; y++, from += 16) {
        memcpy(LUMA(w, 0, y), from, 16);
    }
    for (int p = 0; p < 2; p++) {
        for (int y = 0; y < 8; y++, from += 8) {
            memcpy(CHROMA(w, p, 0, y), from, 8);
        }
    }
    d->bit += 384 * 8;
    if (d->slice.cabac) {
        cabac_start(d);
    }
    memset(mb->count, 16, sizeof(mb->count));
    mb->cbp = 0x2f;
    mb->dc = 7;
    mb->coded = 0xffff;
    d->last_delta = false;
}

/* macroblock_layer() */
static void get_macroblock(Work *w)
{
    static const uint8_t b_lists[2][11] = {     /* mb_type / 2 */
        { 1, 3, 1, 2, 1, 2, 1, 2, 3, 3, 3 },
        { 2, 0, 1, 2, 2, 1, 3, 3, 1, 2, 3 }
    };
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    int type = get_type(w), first = d->slice.type == H264_I ? 0 :
                                    d->slice.type == H264_P ? 5 : 23;
    bool can_8x8 = true;

    if (w->bad || type < 0 || type > first + 25) {
        w->bad = true;
        return;
    }
    if (type >= first) {
        type -= first;
        memset(mb->ref, -1, sizeof(mb->ref));
        if (type == 25) {
            mb->kind = KIND_PCM;
            get_pcm(w);
            return;
        }
        mb->kind = type ? KIND_I16 : KIND_I4;
        if (!type) {
            if (d->slice.transform_8x8) {
                get_transform_size(w);
                mb->kind = mb->transform_8x8 ? KIND_I8 : KIND_I4;
            }
            get_intra_modes(w);
        } else {
            memset(mb->mode, (type - 1) & 3, sizeof(mb->mode));
            mb->cbp = (type > 12 ? 15 : 0) | ((type - 1) / 4 % 3) << 4;
        }
        get_chroma_mode(w);
        if (!type) {
            get_cbp(w);
        }
    } else {
        if (d->slice.type == H264_P) {
            static const uint8_t lists[2] = { 1, 1 };

            if (type < 3) {
                get_partitions(w, type, lists);
            } else {
                can_8x8 = get_sub_partitions(w, type == 4);
            }
        } else if (type == 0) {
            mb->direct = true;
            direct_motion(w, 15);
            can_8x8 = d->slice.direct_8x8_inference;
        } else if (type == 22) {
            can_8x8 = get_sub_partitions(w, false);
        } else if (type < 4) {
            uint8_t lists[2] = { type, 0 };

            get_partitions(w, 0, lists);
        } else {
            uint8_t lists[2] = { b_lists[0][type / 2], b_lists[1][type / 2] };

            get_partitions(w, 1 + (type & 1), lists);
        }
        if (w->bad) {
            return;
        }
        get_cbp(w);
        if (mb->cbp & 15 && d->slice.transform_8x8 && can_8x8) {
            get_transform_size(w);
        }
    }
    if (w->bad) {
        return;
    }
    if (mb->cbp || mb->kind == KIND_I16) {
        get_qp_delta(w);
        if (!w->bad) {
            get_residual(w);
        }
    } else {
        d->last_delta = false;
        memset(w->coefficient, 0, sizeof(w->coefficient));
    }
}

/* ------------------------------------------------------------------------
 * Deblocking (8.7), of one macroblock and what it touches of its neighbours
 */
static void filter_edge(uint8_t *p, int across, int along, int count,
                        int alpha, int beta, int strength, int tc0, bool chroma)
{
    for (int i = 0; i < count; i++, p += along) {
        int p0 = p[-across], p1 = p[-2 * across];
        int q0 = p[0], q1 = p[across], p2, q2, tc, delta;
        bool ap, aq;

        if (abs(p0 - q0) >= alpha || abs(p1 - p0) >= beta ||
            abs(q1 - q0) >= beta) {
            continue;
        }
        if (chroma) {
            if (strength == 4) {
                p[-across] = (2 * p1 + p0 + q1 + 2) >> 2;
                p[0] = (2 * q1 + q0 + p1 + 2) >> 2;
                continue;
            }
            tc = tc0 + 1;
        } else {
            p2 = p[-3 * across];
            q2 = p[2 * across];
            ap = abs(p2 - p0) < beta;
            aq = abs(q2 - q0) < beta;
            if (strength == 4) {
                bool strong = abs(p0 - q0) < (alpha >> 2) + 2;

                if (ap && strong) {
                    int p3 = p[-4 * across];

                    p[-across] = (p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3;
                    p[-2 * across] = (p2 + p1 + p0 + q0 + 2) >> 2;
                    p[-3 * across] = (2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3;
                } else {
                    p[-across] = (2 * p1 + p0 + q1 + 2) >> 2;
                }
                if (aq && strong) {
                    int q3 = p[3 * across];

                    p[0] = (p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3;
                    p[across] = (p0 + q0 + q1 + q2 + 2) >> 2;
                    p[2 * across] = (2 * q3 + 3 * q2 + q1 + q0 + p0 + 4) >> 3;
                } else {
                    p[0] = (2 * q1 + q0 + p1 + 2) >> 2;
                }
                continue;
            }
            if (ap) {
                p[-2 * across] = p1 + clip(-tc0, tc0,
                    (p2 + ((p0 + q0 + 1) >> 1) - 2 * p1) >> 1);
            }
            if (aq) {
                p[across] = q1 + clip(-tc0, tc0,
                    (q2 + ((p0 + q0 + 1) >> 1) - 2 * q1) >> 1);
            }
            tc = tc0 + ap + aq;
        }
        delta = clip(-tc, tc, (4 * (q0 - p0) + p1 - q1 + 4) >> 3);
        p[-across] = pixel(p0 + delta);
        p[0] = pixel(q0 - delta);
    }
}

static bool far_apart(const int16_t *a, const int16_t *b)
{
    return abs(a[0] - b[0]) >= 4 || abs(a[1] - b[1]) >= 4;
}

static bool motion_differs(const H264Mb *p, int pb, const H264Mb *q, int qb)
{
    int p8 = (pb >> 3) * 2 + ((pb & 3) >> 1), q8 = (qb >> 3) * 2 + ((qb & 3) >> 1);
    uint32_t p0 = p->tag[0][p8], p1 = p->tag[1][p8];
    uint32_t q0 = q->tag[0][q8], q1 = q->tag[1][q8];
    bool straight, crossed;

    /* Vectors of a list that is not used are 0 in both */
    straight = p0 == q0 && p1 == q1 &&
               !far_apart(p->mv[0][pb], q->mv[0][qb]) &&
               !far_apart(p->mv[1][pb], q->mv[1][qb]);
    crossed = p0 == q1 && p1 == q0 &&
              !far_apart(p->mv[0][pb], q->mv[1][qb]) &&
              !far_apart(p->mv[1][pb], q->mv[0][qb]);
    return !straight && !crossed;
}

static void deblock(Work *w)
{
    H264Decoder *d = w->d;
    const H264Slice *slice = &d->slice;
    H264Mb *mb = w->mb;
    int stride = d->width * 16;
    uint8_t *luma = d->y + (size_t)w->y * 16 * stride + w->x * 16;
    uint8_t *chroma = d->uv + (size_t)w->y * 8 * stride + w->x * 16;

    if (slice->no_deblocking == 1) {
        return;
    }
    for (int down = 0; down < 2; down++) {
        H264Mb *beside = down ? (w->y ? mb - d->width : NULL) :
                                (w->x ? mb - 1 : NULL);
        int across = down ? stride : 1, along = down ? 1 : stride;
        int across_uv = down ? stride : 2, along_uv = down ? 2 : stride;

        if (beside && (!beside->slice || (slice->no_deblocking == 2 &&
                                          beside->slice != mb->slice))) {
            beside = NULL;
        }
        for (int edge = 0; edge < 4; edge++) {
            H264Mb *p = edge ? mb : beside;
            int qp, a, b;

            if (!p || (edge & 1 && mb->transform_8x8)) {
                continue;
            }
            for (int i = 0; i < 4; i++) {
                int qb = down ? edge * 4 + i : i * 4 + edge;
                int pb = down ? ((edge - 1) & 3) * 4 + i :
                                i * 4 + ((edge - 1) & 3);
                int strength;

                if (IS_INTRA(p) || IS_INTRA(mb)) {
                    strength = edge ? 3 : 4;
                } else if ((p->coded >> pb | mb->coded >> qb) & 1) {
                    strength = 2;
                } else {
                    strength = motion_differs(p, pb, mb, qb);
                }
                if (!strength) {
                    continue;
                }
                qp = (p->qp + mb->qp + 1) >> 1;
                a = clip(0, 51, qp + slice->alpha_offset);
                b = clip(0, 51, qp + slice->beta_offset);
                filter_edge(luma + edge * 4 * across + i * 4 * along, across,
                            along, 4, alpha_table[a], beta_table[b], strength,
                            strength < 4 ? tc0_table[a][strength - 1] : 0, false);
                for (int c = 0; c < 2 && !(edge & 1); c++) {
                    qp = (mb_chroma_qp(slice, c, p->qp) +
                          mb_chroma_qp(slice, c, mb->qp) + 1) >> 1;
                    a = clip(0, 51, qp + slice->alpha_offset);
                    b = clip(0, 51, qp + slice->beta_offset);
                    filter_edge(chroma + c + edge * 2 * across_uv +
                                i * 2 * along_uv, across_uv, along_uv, 2,
                                alpha_table[a], beta_table[b], strength,
                                strength < 4 ? tc0_table[a][strength - 1] : 0,
                                true);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------
 * Slices and macroblocks
 */
static H264Mb *neighbour(H264Decoder *d, bool inside, uint32_t back)
{
    H264Mb *mb;

    if (!inside || d->mb < back) {
        return NULL;
    }
    mb = &d->mbs[d->mb - back];
    return mb->slice == d->slice_number ? mb : NULL;
}

static uint8_t *top_line(H264Decoder *d, int plane)
{
    return d->top + (plane ? d->width * (8 + plane * 8) : 0);
}

/* The pixels around, as they were before deblocking */
static void begin(Work *w, H264Decoder *d)
{
    w->d = d;
    w->bad = false;
    w->x = d->mb % d->width;
    w->y = d->mb / d->width;
    w->a = neighbour(d, w->x, 1);
    w->b = neighbour(d, w->y, d->width);
    w->c = neighbour(d, w->y && w->x + 1 < d->width, d->width - 1);
    w->e = neighbour(d, w->x && w->y, d->width + 1);
    w->mb = &d->mbs[d->mb];
    memset(w->mb, 0, sizeof(*w->mb));
    memset(w->mb->ref, -1, sizeof(w->mb->ref));
    for (int p = 0; p < 3; p++) {
        int size = p ? 8 : 16;
        uint8_t *to = p ? w->chroma[p - 1] : w->luma;
        int more = p ? 0 : w->x + 1 < d->width ? 8 : 0;

        to[0] = d->corner[p];
        memcpy(to + 1, top_line(d, p) + w->x * size, size + more);
        memset(to + 1 + size + more, 0, LINE - 1 - size - more);
        for (int i = 0; i < size; i++) {
            to[(i + 1) * LINE] = d->left[p][i];
        }
    }
}

static void finish(Work *w)
{
    H264Decoder *d = w->d;
    H264Mb *mb = w->mb;
    int stride = d->width * 16;
    uint8_t *y = d->y + (size_t)w->y * 16 * stride + w->x * 16;
    uint8_t *uv = d->uv + (size_t)w->y * 8 * stride + w->x * 16;

    for (int i = 0; i < 16; i++) {
        memcpy(y + i * stride, LUMA(w, 0, i), 16);
        d->left[0][i] = *LUMA(w, 15, i);
    }
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            uv[i * stride + j * 2] = *CHROMA(w, 0, j, i);
            uv[i * stride + j * 2 + 1] = *CHROMA(w, 1, j, i);
        }
        d->left[1][i] = *CHROMA(w, 0, 7, i);
        d->left[2][i] = *CHROMA(w, 1, 7, i);
    }
    for (int p = 0; p < 3; p++) {
        int size = p ? 8 : 16;
        uint8_t *line = top_line(d, p) + w->x * size;

        d->corner[p] = line[size - 1];
        memcpy(line, p ? CHROMA(w, p - 1, 0, 7) : LUMA(w, 0, 15), size);
    }
    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < 4; i++) {
            int ref = mb->ref[list][i];

            mb->tag[list][i] = ref < 0 ? NO_TAG :
                               d->slice.tag[d->slice.ref[list][ref]];
        }
    }
    mb->qp = mb->kind == KIND_PCM ? 0 : d->qp;
    mb->slice = d->slice_number;
    deblock(w);
    store_motion(w);
}

int h264_macroblock(H264Decoder *d)
{
    Work w;
    bool skip = false, last;

    if (d->mb >= d->width * d->height) {
        return H264_ERROR;
    }
    begin(&w, d);
    if (d->slice.type != H264_I) {
        if (d->slice.cabac) {
            skip = bin(d, (d->slice.type == H264_P ? 11 : 24) +
                          (w.a && !w.a->skip) + (w.b && !w.b->skip));
        } else {
            if (d->skip_run < 0) {
                uint32_t run = get_ue(&w);

                if (w.bad || run > d->width * d->height - d->mb) {
                    return H264_ERROR;
                }
                d->skip_run = run;
            }
            skip = d->skip_run > 0;
        }
    }
    if (skip) {
        w.mb->skip = true;
        d->last_delta = false;
        if (d->slice.type == H264_P) {
            skip_p(&w);
        } else {
            w.mb->direct = true;
            direct_motion(&w, 15);
        }
    } else {
        get_macroblock(&w);
    }
    if (w.bad || overrun(d)) {
        return H264_ERROR;
    }
    if (IS_INTRA(w.mb)) {
        if (w.mb->kind != KIND_PCM) {
            make_intra(&w);
        }
    } else {
        make_inter(&w);
    }
    if (w.bad) {
        return H264_ERROR;
    }
    if (d->slice.cabac) {
        last = bin_last(d);
        if (overrun(d)) {
            return H264_ERROR;
        }
    } else if (skip) {
        last = !--d->skip_run && !more_data(d);
    } else {
        d->skip_run = -1;
        last = !more_data(d);
    }
    finish(&w);
    d->mb++;
    return last || d->mb == d->width * d->height ? H264_END : H264_MORE;
}

void h264_restore(H264Decoder *d)
{
    const H264Slice *s = &d->slice;

    for (int m = 0; m < 6; m++) {
        for (int i = 0; i < 16; i++) {
            int x = i & 1, y = (i >> 2) & 1;

            for (int list = 0; list < 6; list++) {
                d->scale4[list][m][i] = s->scaling4[list][i] *
                                        norm4[m][x && y ? 1 : x || y ? 2 : 0];
            }
        }
        for (int i = 0; i < 64; i++) {
            /* By the place in 4 columns and lines: symmetrical */
            static const uint8_t kinds[4][4] = {
                { 0, 3, 4, 3 }, { 3, 1, 5, 1 }, { 4, 5, 2, 5 }, { 3, 1, 5, 1 }
            };
            int kind = kinds[(i >> 3) & 3][i & 3];

            for (int list = 0; list < 2; list++) {
                d->scale8[list][m][i] = s->scaling8[list][i] * norm8[m][kind];
            }
        }
    }
    for (int i = 0; i < s->refs[0]; i++) {
        for (int j = 0; j < s->refs[1]; j++) {
            int a = s->ref[0][i], b = s->ref[1][j];
            int weight = distance_scale(s->current_poc, s->poc[a],
                                        s->poc[b]) >> 2;

            if (s->long_term[a] || s->long_term[b] || s->poc[a] == s->poc[b] ||
                weight < -64 || weight > 128) {
                weight = 32;
            }
            d->implicit[i][j] = weight;
        }
    }
}

bool h264_slice(H264Decoder *d)
{
    H264Slice *s = &d->slice;

    if (!d->mbs || s->first >= d->width * d->height || s->type > H264_B ||
        s->qp > 51 || s->refs[0] > 32 || s->refs[1] > 32 ||
        s->no_deblocking > 2 || (s->type != H264_I && !s->refs[0]) ||
        (s->type == H264_B && !s->refs[1]) || s->weight_shift[0] > 7 ||
        s->weight_shift[1] > 7) {
        return false;
    }
    for (int list = 0; list < 2; list++) {
        for (int i = 0; i < s->refs[list]; i++) {
            if (s->ref[list][i] >= H264_REFS) {
                return false;
            }
        }
    }
    for (int i = 0; i < H264_CONTEXTS; i++) {
        s->context[i] &= 127;
    }
    if (s->type != H264_B) {
        s->refs[1] = 0;
        s->weighting &= 1;
    }
    h264_restore(d);
    d->slice_number++;
    d->mb = s->first;
    d->qp = s->qp;
    d->skip_run = -1;
    d->last_delta = false;
    if (s->cabac) {
        cabac_start(d);
    }
    return true;
}

static void free_picture(H264Decoder *d)
{
    free(d->mbs);
    free(d->y);
    free(d->uv);
    free(d->top);
    d->mbs = NULL;
    d->y = d->uv = d->top = NULL;
    for (int i = 0; i < H264_REFS; i++) {
        free(d->ref_y[i]);
        free(d->ref_uv[i]);
        d->ref_y[i] = d->ref_uv[i] = NULL;
        d->ref_loaded[i] = false;
    }
    d->width = d->height = 0;
}

bool h264_picture(H264Decoder *d, uint32_t width, uint32_t height)
{
    size_t mbs = (size_t)width * height;

    if (width != d->width || height != d->height || !d->mbs) {
        free_picture(d);
        if (!width || !height || width > H264_MAX_SIDE || height > H264_MAX_SIDE) {
            return false;
        }
        d->mbs = malloc(mbs * sizeof(H264Mb));
        d->y = malloc(mbs * 256);
        d->uv = malloc(mbs * 128);
        d->top = malloc(width * 32);
        if (!d->mbs || !d->y || !d->uv || !d->top) {
            free_picture(d);
            return false;
        }
        d->width = width;
        d->height = height;
    }
    memset(d->mbs, 0, mbs * sizeof(H264Mb));
    memset(d->y, 0, mbs * 256);
    memset(d->uv, 128, mbs * 128);
    memset(d->top, 0, width * 32);
    memset(d->ref_loaded, 0, sizeof(d->ref_loaded));
    d->slice_number = d->mb = 0;
    return true;
}

void h264_init(H264Decoder *d, const H264Io *io)
{
    memset(d, 0, sizeof(*d));
    d->io = *io;
    for (int table = 0; table < 3; table++) {
        for (int i = 0; i < 68; i++) {
            int length = token_length[table][i];

            for (int j = 0; length && length <= 8 && j < 1 << (8 - length); j++) {
                d->token[table][token_code[table][i] << (8 - length) | j] =
                    length << 8 | i;
            }
        }
    }
}

void h264_free(H264Decoder *d)
{
    free_picture(d);
}
