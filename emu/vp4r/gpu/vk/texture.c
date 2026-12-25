/*
 * Textures: layouts and formats. The numbers of the formats and orders are
 * those of the PS Vita's GXM; the guest driver's own table of formats agrees
 * where it has them. ETC1 is after its specification (OES_compressed_ETC1_
 * RGB8_texture), PVRTC after S. Fenney, "Texture Compression using
 * Low-Frequency Signal Modulation", 2003, and IMG's public format notes.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "texture.h"
#include <stdlib.h>
#include <string.h>

enum { U8, S8, U4444, U8332, U1555, U565, S5S5U6, U8U8, S8S8, U16, S16, F16,
       U8888, S8888, U2101010, U16U16, S16S16, F16F16, F32, F32M, X8S8S8U8,
       X8U24, NONE16, U32, S32, SE5M9, F111110, F16X4, U16X4, S16X4, F32F32,
       U32U32 };
enum { PVRTC2 = FORMAT_EXTENDED, PVRTC4, PVRTCII2, PVRTCII4, ETC1,
       YUV420 = FORMAT_YUV420 };

typedef struct {
    uint8_t guest_bytes, components, host_format, host_bytes, copied;
} FormatInfo;

#define COPY(b, c, h)       { b, c, h, b, 1 }
#define EXPAND(b, c, h, n)  { b, c, h, n, 0 }
static const FormatInfo formats[32] = {
    [U8] = COPY(1, 1, HOST_R8), [S8] = COPY(1, 1, HOST_R8S),
    [U4444] = EXPAND(2, 4, HOST_RGBA8, 4),
    [U1555] = EXPAND(2, 4, HOST_RGBA8, 4),
    [U565] = EXPAND(2, 3, HOST_RGBA8, 4),
    [U8U8] = COPY(2, 2, HOST_RG8), [S8S8] = COPY(2, 2, HOST_RG8S),
    [U16] = COPY(2, 1, HOST_R16), [S16] = COPY(2, 1, HOST_R16S),
    [F16] = COPY(2, 1, HOST_R16F),
    [U8888] = COPY(4, 4, HOST_RGBA8), [S8888] = COPY(4, 4, HOST_RGBA8S),
    [U2101010] = COPY(4, 4, HOST_RGB10A2),
    [U16U16] = COPY(4, 2, HOST_RG16), [S16S16] = COPY(4, 2, HOST_RG16S),
    [F16F16] = COPY(4, 2, HOST_RG16F), [F32] = COPY(4, 1, HOST_R32F),
    [X8U24] = EXPAND(4, 1, HOST_R32F, 4),
    [SE5M9] = COPY(4, 3, HOST_RGB9E5), [F111110] = COPY(4, 3, HOST_RG11B10F),
    [F16X4] = COPY(8, 4, HOST_RGBA16F), [U16X4] = COPY(8, 4, HOST_RGBA16),
    [S16X4] = COPY(8, 4, HOST_RGBA16S), [F32F32] = COPY(8, 2, HOST_RG32F),
};

#define O CH_0
#define I CH_1
#define A CH_C0
#define B CH_C1
#define C CH_C2
#define D CH_C3
/* by components and swizzle; GXM names them from the highest one down */
static const uint8_t channels[4][8][4] = {
    { { A, O, O, I }, { A, O, O, O }, { A, I, I, I }, { A, A, A, A },
      { A, A, A, O }, { A, A, A, I }, { O, O, O, A }, { I, I, I, A } },
    { { A, B, O, I }, { A, B, O, O }, { A, A, A, B }, { B, B, B, A },
      { A, B, A, B }, { B, A, O, O } },
    { { A, B, C, I }, { C, B, A, I } },
    { { A, B, C, D }, { C, B, A, D }, { D, C, B, A }, { B, C, D, A },
      { A, B, C, I }, { C, B, A, I }, { D, C, B, I }, { B, C, D, I } },
};
static const uint8_t channel_sets[4] = { 8, 6, 2, 8 };
#undef O
#undef I
#undef A
#undef B
#undef C
#undef D

static unsigned pow2(unsigned n)
{
    unsigned p = 1;

    while (p < n) {
        p *= 2;
    }
    return p;
}

static unsigned align(unsigned n, unsigned to)
{
    return (n + to - 1) & ~(to - 1);
}

bool texture_plan(Front *f, const Texture *t, TexturePlan *p)
{
    bool extended = t->format & FORMAT_EXTENDED;
    const FormatInfo *info = extended ? NULL : &formats[t->format];
    unsigned components = extended ? 4 : info->components;
    size_t guest = 0, host = 0;

    *p = (TexturePlan) { .levels = t->levels, .faces = t->faces };
    if (t->format == PVRTCII2 || t->format == PVRTCII4 || !components) {
        front_say(f, SGX_UNKNOWN, "texture %08x %08x: format is not supported",
                  t->word[0], t->word[1]);
        return false;
    }
    if (t->swizzle >= channel_sets[components - 1]) {
        front_say(f, SGX_UNKNOWN, "texture %08x %08x: order %u", t->word[1],
                  t->word[3], t->swizzle);
        return false;
    }
    /* the order of YUV is that of U and V, and texture_unpack() sees to it */
    memcpy(p->channel, channels[components - 1][t->format == YUV420 ? 0 :
                                                t->swizzle], 4);
    p->format = extended ? HOST_RGBA8 : info->host_format;
    p->host_bytes = extended ? 4 : info->host_bytes;
    for (unsigned l = 0; l < TEXTURE_MAX_LEVELS && l < p->levels; l++) {
        unsigned w = t->width >> l, h = t->height >> l;

        if (!w && !h) {
            /* the driver gives 13 for every texture with mipmaps */
            p->levels = l;
            break;
        }
        w = w ? w : 1;
        h = h ? h : 1;
        p->level[l].width = w;
        p->level[l].height = h;
        p->level[l].guest = guest;
        p->level[l].host = host;
        if (t->format == YUV420) {
            p->level[l].stride = t->stride;
            guest += (size_t)t->stride * (h + (h + 1) / 2 - 1) + align(w, 2);
        } else if (extended) {
            /* 64 bits for 4 x 4 or, PVRTC with 2 bits, 8 x 4 texels */
            unsigned bw = pow2(align(w, t->format == PVRTC2 ? 8 : 4) /
                               (t->format == PVRTC2 ? 8 : 4));
            unsigned bh = pow2(align(h, 4) / 4);

            if (t->format != ETC1) {            /* it interpolates blocks */
                bw = bw < 2 ? 2 : bw;
                bh = bh < 2 ? 2 : bh;
            }
            p->level[l].stride = bw;
            guest += (size_t)bw * bh * 8;
        } else if (t->layout == LAYOUT_TWIDDLED || t->layout == LAYOUT_CUBE) {
            p->level[l].stride = pow2(w) * info->guest_bytes;
            guest += (size_t)pow2(w) * pow2(h) * info->guest_bytes;
        } else if (t->layout == LAYOUT_TILED) {
            p->level[l].stride = align(w, 32) * info->guest_bytes;
            guest += (size_t)p->level[l].stride * align(h, 32);
        } else if (t->layout == LAYOUT_LINEAR) {
            p->level[l].stride = align(w, 8) * info->guest_bytes;
            guest += (size_t)p->level[l].stride * h;
        } else {
            p->level[l].stride = t->stride;
            /* not the padding of the last row, which may be unmapped */
            guest += (size_t)t->stride * (h - 1) + w * info->guest_bytes;
        }
        host += (size_t)w * h * p->host_bytes;
        host = (host + 15) & ~(size_t)15;
    }
    if (p->levels > TEXTURE_MAX_LEVELS) {
        p->levels = TEXTURE_MAX_LEVELS;
    }
    p->guest_size = guest * p->faces;
    p->host_size = host * p->faces;
    return true;
}

bool texture_in_bytes(const uint32_t word[4])
{
    HostFormat h = formats[word[1] >> 24 & 31].host_format;

    return word[0] >> 31 ||         /* compressed */
           (formats[word[1] >> 24 & 31].components &&
            (h == HOST_R8 || h == HOST_RG8 || h == HOST_RGBA8));
}

/*
 * The bits of x and y take turns, y first; what the longer side has more goes
 * on top. (public knowledge of PowerVR's twiddled order)
 */
uint32_t texture_twiddle(uint32_t x, uint32_t y, uint32_t width,
                         uint32_t height)
{
    uint32_t small = width < height ? width : height, at = 0;
    unsigned bits = 0;

    for (; (1u << bits) < small; bits++) {
        at |= ((y >> bits) & 1) << (2 * bits) |
              ((x >> bits) & 1) << (2 * bits + 1);
    }
    return at | ((width > height ? x : y) >> bits) << (2 * bits);
}

static uint8_t widen(unsigned v, unsigned bits)
{
    unsigned max = (1u << bits) - 1;

    return ((v & max) * 255 + max / 2) / max;
}

static void put32(uint8_t *out, uint32_t v)
{
    out[0] = v;
    out[1] = v >> 8;
    out[2] = v >> 16;
    out[3] = v >> 24;
}

static void expand(unsigned format, unsigned swizzle, const uint8_t *in,
                   uint8_t *out)
{
    unsigned v = in[0] | in[1] << 8;

    switch (format) {
    case U4444:
        for (int c = 0; c < 4; c++) {
            out[c] = widen(v >> (4 * c), 4);
        }
        break;
    case U1555:
        /* the single bit is alpha: at the bottom in orders ...A and ...1 */
        if (swizzle & 2) {
            out[0] = widen(v, 1);
            out[1] = widen(v >> 1, 5);
            out[2] = widen(v >> 6, 5);
            out[3] = widen(v >> 11, 5);
        } else {
            out[0] = widen(v, 5);
            out[1] = widen(v >> 5, 5);
            out[2] = widen(v >> 10, 5);
            out[3] = widen(v >> 15, 1);
        }
        break;
    case U565:
        out[0] = widen(v, 5);
        out[1] = widen(v >> 5, 6);
        out[2] = widen(v >> 11, 5);
        out[3] = 255;
        break;
    case X8U24: {
        float depth = (in[0] | in[1] << 8 | in[2] << 16) / 16777215.0f;
        uint32_t word;

        memcpy(&word, &depth, 4);
        put32(out, word);
        break;
    }
    }
}

/* ---- compressed formats ---- */

static uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void etc1_block(const uint8_t *in, uint8_t out[4][4][4])
{
    static const uint8_t tables[8][2] = {
        { 2, 8 }, { 5, 17 }, { 9, 29 }, { 13, 42 },
        { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 },
    };
    unsigned msb = in[4] << 8 | in[5], lsb = in[6] << 8 | in[7];
    bool flip = in[3] & 1;
    int base[2][3];

    for (int c = 0; c < 3; c++) {
        if (in[3] & 2) {                /* 5 bits and a signed difference */
            int a = in[c] >> 3, d = in[c] & 7;
            int b = (a + (d >= 4 ? d - 8 : d)) & 31;

            base[0][c] = a << 3 | a >> 2;
            base[1][c] = b << 3 | b >> 2;
        } else {
            base[0][c] = (in[c] >> 4) * 17;
            base[1][c] = (in[c] & 15) * 17;
        }
    }
    for (int x = 0; x < 4; x++) {
        for (int y = 0; y < 4; y++) {
            int bit = x * 4 + y, half = (flip ? y : x) >= 2;
            const uint8_t *table = tables[(in[3] >> (half ? 2 : 5)) & 7];
            int d = table[(lsb >> bit) & 1];

            d = (msb >> bit) & 1 ? -d : d;
            for (int c = 0; c < 3; c++) {
                out[y][x][c] = clamp8(base[half][c] + d);
            }
            out[y][x][3] = 255;
        }
    }
}

typedef struct {
    int a[4], b[4];             /* 5, 5, 5 and 4 bits */
    uint32_t mod;
    bool punch;                 /* 4 bits: punch-through; 2: interpolated */
} PvrtcBlock;

static void pvrtc_colours(uint32_t w, PvrtcBlock *k)
{
    /* colour A: bits 15:1, colour B: bits 31:16; opaque ones have bit 15 of
     * their half set */
    if (w & 0x8000) {
        k->a[0] = (w >> 10) & 31;
        k->a[1] = (w >> 5) & 31;
        k->a[2] = ((w >> 1) & 15) << 1 | ((w >> 4) & 1);
        k->a[3] = 15;
    } else {
        k->a[0] = ((w >> 8) & 15) << 1 | ((w >> 11) & 1);
        k->a[1] = ((w >> 4) & 15) << 1 | ((w >> 7) & 1);
        k->a[2] = ((w >> 1) & 7) << 2 | ((w >> 2) & 3);
        k->a[3] = ((w >> 12) & 7) << 1;
    }
    if (w >> 31) {
        k->b[0] = (w >> 26) & 31;
        k->b[1] = (w >> 21) & 31;
        k->b[2] = (w >> 16) & 31;
        k->b[3] = 15;
    } else {
        k->b[0] = ((w >> 24) & 15) << 1 | ((w >> 27) & 1);
        k->b[1] = ((w >> 20) & 15) << 1 | ((w >> 23) & 1);
        k->b[2] = ((w >> 16) & 15) << 1 | ((w >> 19) & 1);
        k->b[3] = ((w >> 28) & 7) << 1;
    }
    k->punch = w & 1;
}

/* how much of colour B texel (x, y) of the block has, in eighths; "through":
 * it is transparent */
static int pvrtc_modulation(const PvrtcBlock *grid, unsigned bw, unsigned bh,
                            unsigned bx, unsigned by, int x, int y, bool two,
                            bool *through)
{
    static const uint8_t four[4] = { 0, 3, 5, 8 }, holes[4] = { 0, 4, 4, 8 };
    const PvrtcBlock *k = &grid[by * bw + bx];
    unsigned v;

    *through = false;
    if (!two) {
        v = (k->mod >> (2 * (y * 4 + x))) & 3;
        *through = k->punch && v == 2;
        return k->punch ? holes[v] : four[v];
    }
    if (!k->punch) {
        return (k->mod >> (y * 8 + x)) & 1 ? 8 : 0;
    }
    /* every other texel has 2 bits, the ones between are interpolated */
    if (!((x ^ y) & 1)) {
        uint32_t mod = k->mod;

        v = (mod >> (2 * (y * 4 + x / 2))) & 3;
        /* the low bit of a texel, or of two, tells how to interpolate */
        if (x == 0 && y == 0) {
            v = mod & 2 ? 3 : 0;
        } else if (x == 4 && y == 2 && mod & 1) {
            v = (mod >> 21) & 1 ? 3 : 0;
        }
        return four[v];
    } else {
        bool one_way = k->mod & 1, vertical = (k->mod >> 20) & 1, t;
        int sum = 0, n = 0;

        for (int i = 0; i < 4; i++) {
            static const int8_t step[4][2] = { {-1,0}, {1,0}, {0,-1}, {0,1} };
            int nx = x + step[i][0], ny = y + step[i][1];
            unsigned ox = bx, oy = by;

            if (one_way && vertical != (i >= 2)) {
                continue;
            }
            if (nx < 0 || nx > 7) {
                ox = (bx + (nx < 0 ? bw - 1 : 1)) % bw;
                nx &= 7;
            }
            if (ny < 0 || ny > 3) {
                oy = (by + (ny < 0 ? bh - 1 : 1)) % bh;
                ny &= 3;
            }
            /* the neighbour has a value of its own in every mode: it is of
             * the other colour of the chequerboard */
            sum += pvrtc_modulation(grid, bw, bh, ox, oy, nx, ny, two, &t);
            n++;
        }
        return (sum + n / 2) / n;
    }
}

static bool pvrtc_level(const uint8_t *guest, unsigned bw, unsigned bh,
                        unsigned width, unsigned height, bool two,
                        uint8_t *out)
{
    PvrtcBlock *grid = malloc((size_t)bw * bh * sizeof(*grid));
    int w = two ? 8 : 4;

    if (!grid) {
        return false;
    }
    for (unsigned y = 0; y < bh; y++) {
        for (unsigned x = 0; x < bw; x++) {
            const uint8_t *in = guest + texture_twiddle(x, y, bw, bh) * 8;
            PvrtcBlock *k = &grid[y * bw + x];

            k->mod = in[0] | in[1] << 8 | in[2] << 16 | (uint32_t)in[3] << 24;
            pvrtc_colours(in[4] | in[5] << 8 | in[6] << 16 |
                          (uint32_t)in[7] << 24, k);
        }
    }
    for (unsigned y = 0; y < height; y++) {
        for (unsigned x = 0; x < width; x++) {
            /* colours are those of the block at its centre */
            int fx = (int)(x % w) - w / 2, fy = (int)(y % 4) - 2;
            unsigned x0 = (x / w + (fx < 0 ? bw - 1 : 0)) % bw;
            unsigned y0 = (y / 4 + (fy < 0 ? bh - 1 : 0)) % bh;
            const PvrtcBlock *k[4] = {
                &grid[y0 * bw + x0], &grid[y0 * bw + (x0 + 1) % bw],
                &grid[(y0 + 1) % bh * bw + x0],
                &grid[(y0 + 1) % bh * bw + (x0 + 1) % bw],
            };
            bool through;
            int m = pvrtc_modulation(grid, bw, bh, x / w, y / 4, x % w, y % 4,
                                     two, &through);

            fx = fx < 0 ? fx + w : fx;
            fy = fy < 0 ? fy + 4 : fy;
            for (int c = 0; c < 4; c++) {
                int weight[4] = { (w - fx) * (4 - fy), fx * (4 - fy),
                                  (w - fx) * fy, fx * fy };
                int a = 0, b = 0, scale = w * 4;

                for (int i = 0; i < 4; i++) {
                    a += k[i]->a[c] * weight[i];
                    b += k[i]->b[c] * weight[i];
                }
                /* 5 bits to 8 (alpha: 4), with the fraction kept */
                if (c < 3) {
                    a = (a * 8 + a / 4) / scale;
                    b = (b * 8 + b / 4) / scale;
                } else {
                    a = a * 17 / scale;
                    b = b * 17 / scale;
                }
                out[c] = (a * (8 - m) + b * m) / 8;
            }
            if (through) {
                out[3] = 0;
            }
            out += 4;
        }
    }
    free(grid);
    return true;
}

static int field(uint32_t word, unsigned at, unsigned bits)
{
    return (int32_t)(word << (32 - bits - at)) >> (32 - bits);
}

/*
 * The texture unit gives red, green and blue. Which field of the registers is
 * which follows from the numbers that the driver writes (seen): they are those of
 * BT.601, factors in 1/512 and what is added in 1/2. The chip filters Y, U and V
 * and then converts; here texels are converted, with the U and V of their square.
 */
static void unpack_yuv(const Texture *t, const uint8_t *in, uint8_t *out)
{
    const uint32_t *r = t->yuv;
    int y_factor[3] = { field(r[0], 0, 12), field(r[0], 16, 12),
                        field(r[1], 0, 12) };
    int u_factor[3] = { 0, field(r[2], 0, 12), field(r[2], 16, 12) };
    int v_factor[3] = { field(r[3], 0, 12), field(r[3], 16, 12), 0 };
    int add[3] = { field(r[4], 16, 13), field(r[5], 0, 13),
                   field(r[5], 16, 13) };
    const uint8_t *chroma = in + (size_t)t->stride * t->height;
    unsigned v_first = !t->swizzle;     /* 0: V first, assumed */

    for (unsigned y = 0; y < t->height; y++) {
        const uint8_t *luma = in + (size_t)y * t->stride;
        const uint8_t *pair = chroma + (size_t)(y / 2) * t->stride;

        for (unsigned x = 0; x < t->width; x++, out += 4) {
            int u = pair[(x & ~1u) + v_first], v = pair[(x & ~1u) + !v_first];

            for (int c = 0; c < 3; c++) {
                out[c] = clamp8((y_factor[c] * luma[x] + u_factor[c] * u +
                                 v_factor[c] * v + add[c] * 256 + 256) >> 9);
            }
            out[3] = 255;
        }
    }
}

static bool unpack_face(const Texture *t, const TexturePlan *p,
                        const uint8_t *guest, uint8_t *host)
{
    for (unsigned l = 0; l < p->levels; l++) {
        unsigned w = p->level[l].width, h = p->level[l].height;
        const uint8_t *in = guest + p->level[l].guest;
        uint8_t *out = host + p->level[l].host;
        const FormatInfo *info;
        unsigned size, pw = pow2(w), ph = pow2(h);

        if (t->format == YUV420) {
            unpack_yuv(t, in, out);
            continue;
        }
        if (t->format == PVRTC2 || t->format == PVRTC4) {
            unsigned bh = pow2(align(h, 4) / 4);

            if (!pvrtc_level(in, p->level[l].stride, bh < 2 ? 2 : bh, w, h,
                             t->format == PVRTC2, out)) {
                return false;
            }
            continue;
        }
        if (t->format == ETC1) {
            unsigned bw = p->level[l].stride, bh = pow2(align(h, 4) / 4);

            for (unsigned y = 0; y < h; y += 4) {
                for (unsigned x = 0; x < w; x += 4) {
                    uint8_t block[4][4][4];

                    etc1_block(in + texture_twiddle(x / 4, y / 4, bw, bh) * 8,
                               block);
                    for (unsigned j = 0; j < 4 && y + j < h; j++) {
                        memcpy(out + ((y + j) * w + x) * 4, block[j],
                               (w - x < 4 ? w - x : 4) * 4);
                    }
                }
            }
            continue;
        }
        info = &formats[t->format];
        size = info->guest_bytes;
        for (unsigned y = 0; y < h; y++) {
            uint8_t *row = out + (size_t)y * w * info->host_bytes;
            unsigned step;

            /* "step" texels lie side by side in the guest's memory */
            for (unsigned x = 0; x < w; x += step) {
                const uint8_t *from;

                if (t->layout == LAYOUT_TWIDDLED ||
                    t->layout == LAYOUT_CUBE) {
                    from = in + (size_t)texture_twiddle(x, y, pw, ph) * size;
                    step = 1;
                } else if (t->layout == LAYOUT_TILED) {
                    from = in + (size_t)texture_tile(x, y,
                                    p->level[l].stride / size) * size;
                    step = w - x < 32 ? w - x : 32;
                } else {
                    from = in + (size_t)y * p->level[l].stride;
                    step = w;
                }
                if (info->copied) {
                    memcpy(row + x * size, from, step * size);
                } else {
                    for (unsigned i = 0; i < step; i++) {
                        expand(t->format, t->swizzle, from + i * size,
                               row + (x + i) * info->host_bytes);
                    }
                }
            }
        }
    }
    return true;
}

bool texture_unpack(const Texture *t, const TexturePlan *p,
                    const uint8_t *guest, uint8_t *host)
{
    for (unsigned n = 0; n < p->faces; n++) {
        if (!unpack_face(t, p, guest + n * (p->guest_size / p->faces),
                         host + n * (p->host_size / p->faces))) {
            return false;
        }
    }
    return true;
}

/* ---- targets ---- */

/* 8 bits to fewer, rounded */
static unsigned narrow(unsigned v, unsigned bits)
{
    unsigned max = (1u << bits) - 1;

    return (v * max + 127) / 255;
}

/*
 * Which channel (x is 0) the lowest component gets, the next one, and so on, by
 * order: ABGR, ARGB, RGBA, BGRA, as in the textures. ARGB goes with the window
 * buffers (seen), and is what undoes itself when the texture of the same order
 * loads the target again.
 */
static const uint8_t target_order[4][4] = {
    { 0, 1, 2, 3 }, { 2, 1, 0, 3 }, { 3, 2, 1, 0 }, { 3, 0, 1, 2 },
};

/* bit 23 with order 1 is the driver's alpha-only target (table) */
static unsigned single_channel(const Target *t)
{
    return (t->format_word & 0x00800000) && t->swizzle ? 24 : 0;
}

void target_pack_row(const Target *t, const uint32_t *word, uint8_t *out,
                     unsigned count)
{
    const uint8_t *from = target_order[t->swizzle];

    if (t->format == 0) {
        switch (t->swizzle) {
        case 0:
            for (unsigned i = 0; i < count; i++) {
                put32(out + i * 4, word[i]);
            }
            return;
        case 1:
            for (unsigned i = 0; i < count; i++) {
                uint32_t v = word[i];

                put32(out + i * 4, (v & 0xff00ff00) | ((v >> 16) & 0xff) |
                      (v & 0xff) << 16);
            }
            return;
        }
        for (unsigned i = 0; i < count; i++) {
            for (int c = 0; c < 4; c++) {
                out[i * 4 + c] = word[i] >> (8 * from[c]);
            }
        }
        return;
    }
    if (t->format == 8) {
        unsigned shift = single_channel(t);

        for (unsigned i = 0; i < count; i++) {
            out[i] = word[i] >> shift;
        }
        return;
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned c[4], v = 0;

        for (int k = 0; k < 4; k++) {
            c[k] = (word[i] >> (8 * from[k])) & 0xff;
        }
        if (t->format == 3) {           /* no alpha: 0 and 1 are the orders */
            v = narrow(c[0], 5) | narrow(c[1], 6) << 5 | narrow(c[2], 5) << 11;
        } else if (t->format == 5) {
            for (int k = 0; k < 4; k++) {
                v |= narrow(c[k], 4) << (4 * k);
            }
        } else if (t->swizzle & 2) {
            v = narrow(c[0], 1) | narrow(c[1], 5) << 1 |
                narrow(c[2], 5) << 6 | narrow(c[3], 5) << 11;
        } else {
            v = narrow(c[0], 5) | narrow(c[1], 5) << 5 |
                narrow(c[2], 5) << 10 | narrow(c[3], 1) << 15;
        }
        out[i * 2] = v;
        out[i * 2 + 1] = v >> 8;
    }
}

void target_unpack_row(const Target *t, const uint8_t *in, uint32_t *word,
                       unsigned count)
{
    const uint8_t *to = target_order[t->swizzle];

    for (unsigned i = 0; i < count; i++, in += t->bytes) {
        unsigned v = in[0] | (t->bytes > 1 ? in[1] << 8 : 0);
        unsigned c[4] = { 0, 0, 0, 255 };
        uint32_t out = 0;

        switch (t->format) {
        case 0:
            for (int k = 0; k < 4; k++) {
                c[k] = in[k];
            }
            break;
        case 3:
            c[0] = widen(v, 5);
            c[1] = widen(v >> 5, 6);
            c[2] = widen(v >> 11, 5);
            break;
        case 5:
            for (int k = 0; k < 4; k++) {
                c[k] = widen(v >> (4 * k), 4);
            }
            break;
        case 8:
            word[i] = v << single_channel(t);
            continue;
        default:
            if (t->swizzle & 2) {
                c[0] = widen(v, 1);
                c[1] = widen(v >> 1, 5);
                c[2] = widen(v >> 6, 5);
                c[3] = widen(v >> 11, 5);
            } else {
                c[0] = widen(v, 5);
                c[1] = widen(v >> 5, 5);
                c[2] = widen(v >> 10, 5);
                c[3] = widen(v >> 15, 1);
            }
        }
        for (int k = 0; k < 4; k++) {
            out |= (uint32_t)c[k] << (8 * to[k]);
        }
        word[i] = out;
    }
}
