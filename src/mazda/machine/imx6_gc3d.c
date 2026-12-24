/*
 * 3D engine of the Vivante GC2000: vertex fetch, shader interpreter,
 * rasteriser, texture units, pixel engine, fast clear and resolve engine.
 *
 * Sources: register and instruction database and hardware notes of the
 * etnaviv project (rnndb, doc/hardware.md, doc/isa.md). The parts modelled
 * are those that the CMU's browser uses, seen in a trace of its command
 * stream, and their near relatives. A draw or resolve that needs anything
 * else is logged and not carried out.
 *
 * Differences from the silicon that are known: work ends at once, so there
 * are no caches to flush; colour tiles are never stored compressed; vertices
 * are snapped to 1/256 pixel (the precision of the real unit is not known).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "imx6_gc.h"

#define PIPES       2       /* pixel pipes of the GC2000 */
#define N           32      /* vertices or pixels that a shader runs on */
#define TEMPS       64
#define MAX_VARY    12
#define SAMPLERS    12

/* Limits of this model, not of the chip; what goes beyond them is logged */
#define MAX_PRIMS   0x10000             /* in one draw: 41 MB of vertices */
#define MAX_TEXELS  (64 << 20)          /* in one draw: 256 MB */

#define ST(a)       (s->state[(a) / 4])

typedef float Reg[4][N];

static float as_float(uint32_t v)
{
    union { uint32_t u; float f; } x = { .u = v };

    return x.f;
}

#define missing(...)    gc_missing(s, __VA_ARGS__)

/* ---- states with write masks ---- */

typedef struct MaskedField {
    uint16_t reg;
    uint8_t mask_bit, hi, lo;
} MaskedField;

static const MaskedField masked[] = {
    { 0x0a34, 3, 2, 2 }, { 0x0a34, 5, 4, 4 }, { 0x0a34, 10, 9, 8 },
    { 0x0a34, 14, 13, 12 }, { 0x0a34, 18, 17, 16 }, { 0x0a34, 23, 22, 22 },
    { 0x1400, 3, 1, 0 }, { 0x1400, 5, 4, 4 }, { 0x1400, 11, 10, 8 },
    { 0x1400, 13, 12, 12 }, { 0x1400, 17, 16, 16 }, { 0x1400, 19, 18, 18 },
    { 0x1400, 21, 20, 20 }, { 0x1400, 25, 24, 24 }, { 0x1400, 27, 26, 26 },
    { 0x141c, 4, 1, 0 }, { 0x141c, 5, 15, 8 }, { 0x141c, 6, 23, 16 },
    { 0x141c, 7, 31, 24 },
    { 0x1420, 1, 0, 0 }, { 0x1420, 7, 6, 4 }, { 0x1420, 16, 15, 8 },
    { 0x1428, 1, 0, 0 }, { 0x1428, 2, 7, 4 }, { 0x1428, 3, 11, 8 },
    { 0x1428, 15, 14, 12 }, { 0x1428, 17, 16, 16 }, { 0x1428, 18, 23, 20 },
    { 0x1428, 19, 27, 24 }, { 0x1428, 31, 30, 28 },
    { 0x142c, 4, 3, 0 }, { 0x142c, 12, 11, 8 }, { 0x142c, 17, 16, 16 },
    { 0x142c, 21, 20, 20 }, { 0x142c, 31, 30, 24 },
    { 0x14a4, 4, 3, 0 }, { 0x14a4, 10, 6, 5 }, { 0x14a4, 7, 9, 8 },
    { 0x14a4, 11, 19, 12 }, { 0x14a4, 23, 21, 20 }, { 0x14a4, 27, 26, 24 },
    { 0x14a4, 30, 31, 31 },
};

/*
 * The bits of every state that make a difference here, or that make none for
 * the picture. "Checked" are those that end a draw with a line in the log.
 */
const GcKnown gc3d_known[] = {
    /* front end */
    { 0x0600, 16, 0xffffffbf }, { 0x0644, 1, ~0u }, { 0x0648, 1, 0x103 },
    { 0x0670, 1, ~0u },                 /* when to flush caches */
    { 0x0674, 1, ~0u },                 /* restart index: checked in 0x648 */
    { 0x067c, 1, 0, 0xffffffff }, { 0x0780, 16, 0, 0x3f800000 },
    { 0x0680, 8, ~0u }, { 0x06a0, 8, ~0u },
    { 0x3814, 1, 0x11 },                /* reuse of vertices: a cache */
    { 0x3818, 1, 0x000bf1fb },          /* checked */
    { 0x381c, 1, 0xff }, { 0x3820, 1, ~0u },    /* sizes of the varyings */
    { 0x3834, 2, ~0u },                 /* more varyings than there can be */
    { 0x3828, 2, ~0u },                 /* their use; point sprites: checked */
    /* vertex shader, primitive assembly */
    { 0x0804, 1, 0xff }, { 0x0808, 1, 0x80001f1f }, { 0x080c, 1, 0x3f },
    { 0x0810, 4, ~0u }, { 0x0820, 4, ~0u }, { 0x085c, 1, ~0u },
    { 0x0800, 1, ~0u }, { 0x1000, 1, ~0u }, { 0x1018, 1, 0, 0x01000000 },
                                        /* the code's range, for older chips */
    { 0x0850, 1, 0, 0x3e8 }, { 0x0854, 1, 0, 0x100 }, { 0x0858, 1, 0, 0x1005 },
    { 0x0830, 1, ~0u },                 /* load balancing */
    { 0x0a00, 6, ~0u },
    { 0x0a18, 2, ~0u },                 /* lines and points: checked */
    { 0x0a28, 1, 0x11 }, { 0x0a2c, 1, ~0u },
    { 0x0a30, 1, 0xffff },              /* number of varyings */
    { 0x0a34, 1, 0x00c7773c },          /* checked */
    { 0x0a38, 2, ~0u },                 /* wide lines */
    { 0x0a40, 16, 0x2f1 },              /* flat shading: checked */
    /* set-up, rasteriser */
    { 0x0c00, 2, ~0u }, { 0x0c08, 2, ~0u, 0x45000000 },     /* 2048.0 */
    { 0x0c1c, 1, 0, 0x42000000 },
    { 0x0c10, 2, ~0u },                 /* depth offset: no depth buffer */
    { 0x0c18, 1, 1 },                   /* last pixel of a line */
    { 0x0c20, 2, ~0u },                 /* the scissor again, with a margin */
    { 0x0e00, 1, 0xf3 },
    { 0x0e04, 1, ~0u }, { 0x0e10, 4, ~0u }, { 0x0e40, 16, ~0u },
                                        /* sample positions */
    { 0x0e08, 1, 0x17000031 },          /* early depth test */
    /* pixel shader */
    { 0x1004, 1, 0x3f }, { 0x1008, 1, 0x00011f1f }, { 0x100c, 1, 0x7f },
    { 0x1010, 1, 0x71e }, { 0x101c, 1, ~0u },
    /* pixel engine */
    { 0x1400, 1, 0x0f3f3f3b },          /* depth and stencil: checked */
    { 0x1404, 5, ~0u }, { 0x1418, 2, ~0u }, { 0x1480, 2, ~0u },
    { 0x14a0, 1, ~0u }, { 0x14b8, 1, ~0u },
    { 0x1420, 1, 0x0001fff3 },          /* alpha test: checked */
    { 0x1424, 1, ~0u }, { 0x1428, 1, ~0u }, { 0x142c, 1, 0xff331f1f },
    { 0x1430, 1, ~0u },                 /* chips with one pixel pipe */
    { 0x1434, 1, 0x3ffff }, { 0x1460, 2, ~0u },
    { 0x145c, 1, 0, 0x10 },
    { 0x14a4, 1, 0xc80fffff, 0x000e400c },              /* checked */
    { 0x14a8, 2, ~0u, 0xffffffff },     /* no dithering; checked */
    /* resolve engine and tile status */
    { 0x1600, 1, ~0u }, { 0x1604, 1, 0x60005fff },
    { 0x1608, 1, ~0u }, { 0x1610, 1, ~0u },     /* one pixel pipe */
    { 0x160c, 1, 0xe803ffff }, { 0x1614, 1, 0xe803ffff },
    { 0x1620, 1, ~0u }, { 0x1630, 2, ~0u }, { 0x163c, 1, 0x3ffff },
    { 0x1640, 4, ~0u }, { 0x16a0, 1, 0x303 }, { 0x16b0, 1, ~0u },
    { 0x16c0, 2, ~0u }, { 0x16e0, 2, ~0u }, { 0x1700, 2, 0x1fff1fff },
    { 0x1650, 1, 1 },                   /* flush the cache */
    { 0x1654, 1, 0x6ffb, 0x00200000 },            /* switch-off when all is drawn over */
    { 0x1658, 8, ~0u },
    { 0x16a4, 3, ~0u },                 /* depth */
    { 0x1720, 24, ~0u },                /* status of textures: checked */
    { 0x1678, 1, 0x131 }, { 0x167c, 9, ~0u },
    /* textures */
    { 0x2000, 12, 0xfffbffff },         /* bit 19 rounds the co-ordinates */
    { 0x2040, 12, ~0u }, { 0x2080, 12, 0x200fffff },
    { 0x20c0, 12, ~0u },                /* mip levels: checked */
    { 0x21c0, 12, 0x7fffff3f, 0x00321000 },
    { 0x2400, 0x380 / 4, ~0u },
    /* uniforms, code */
    { 0x5000, 1024, ~0u }, { 0x7000, 1024, ~0u }, { 0xc000, 2048, ~0u },
    { }
};

/* A set mask bit in the written value keeps the old contents of its field */
static uint32_t apply_masks(uint32_t reg, uint32_t old, uint32_t value)
{
    for (int i = 0; i < ARRAY_SIZE(masked); i++) {
        const MaskedField *m = &masked[i];

        if (m->reg == reg && (value >> m->mask_bit & 1)) {
            uint32_t bits = MAKE_64BIT_MASK(m->lo, m->hi - m->lo + 1);

            value = (value & ~bits & ~(1u << m->mask_bit)) | (old & bits);
        }
    }
    return value;
}

/* ---- surfaces ---- */

typedef enum { LINEAR, TILED, SUPER_TILED } Layout;

typedef struct Surface {
    uint32_t addr[PIPES];
    uint32_t stride;            /* of a pixel row, or of a row of 4x4 tiles */
    unsigned bpp;
    Layout layout;
    bool multi;                 /* the tiles are spread over the pipes */
    bool ts;                    /* tile status applies */
} Surface;

#define BIT_OF(v, n)    (((v) >> (n)) & 1)

/* GPU address of the four pixels at (x & ~3, y): always contiguous */
static uint32_t surface_addr(const Surface *f, unsigned x, unsigned y)
{
    unsigned tx = x >> 2, ty = y >> 2, tile = 16 * f->bpp, pipe = 0, i, row;

    if (f->layout == LINEAR) {
        return f->addr[0] + y * f->stride + (x & ~3) * f->bpp;
    }
    if (f->layout == TILED) {
        i = tx;
        row = ty;
        if (f->multi) {
            pipe = (tx ^ ty) & 1;
            i = (tx & ~1) | (ty & 1);
            row = ty >> 1;
        }
        i = row * f->stride + i * tile;
    } else {
        i = BIT_OF(tx, 0) | BIT_OF(tx, 2) << 4 | BIT_OF(tx, 3) << 5;
        if (f->multi) {
            pipe = BIT_OF(tx, 1) ^ BIT_OF(ty, 0);
            i |= BIT_OF(ty, 1) << 1 | BIT_OF(ty, 2) << 2 | BIT_OF(ty, 0) << 3 |
                 BIT_OF(ty, 3) << 6 | BIT_OF(ty, 4) << 7;
            row = ty >> 5;
        } else {
            i |= BIT_OF(ty, 0) << 1 | BIT_OF(ty, 1) << 2 | BIT_OF(tx, 1) << 3 |
                 BIT_OF(ty, 2) << 6 | BIT_OF(ty, 3) << 7;
            row = ty >> 4;
        }
        i = row * f->stride * 16 + ((tx >> 4) * 256 + i) * tile;
    }
    return f->addr[pipe] + i + (y & 3) * 4 * f->bpp;
}

/*
 * Tile status: two bits for every 64 bytes, 1 stands for "cleared". Tiles are
 * marked as such by a resolve that fills the status memory with 0x55.
 */
static uint8_t *ts_byte(Imx6GcState *s, uint32_t addr, int *shift)
{
    uint32_t off = addr - ST(0x165c);

    *shift = (off >> 6 & 3) * 2;
    return gc_host(s, ST(0x1658) + (off >> 8), 1, true);
}

static bool tile_is_clear(Imx6GcState *s, uint32_t addr)
{
    int shift;
    uint8_t *p = ts_byte(s, addr, &shift);
    unsigned v = p ? *p >> shift & 3 : 0;

    if (v > 1) {
        missing("tile status %d (compressed colour)", v);
    }
    return v == 1;
}

/* Memory of the four pixels at addr, for drawing: resolves a cleared tile */
static uint8_t *surface_draw_ptr(Imx6GcState *s, const Surface *f,
                                 uint32_t addr)
{
    if (f->ts && tile_is_clear(s, addr)) {
        int shift;
        uint8_t *p = ts_byte(s, addr, &shift), *tile;

        if (p) {
            *p &= ~(3 << shift);
        }
        tile = gc_host(s, addr & ~63u, 64, true);
        if (!tile) {
            return NULL;
        }
        for (int i = 0; i < 64; i += 4) {
            stl_le_p(tile + i, ST(0x1660));
        }
    }
    return gc_host(s, addr, 4 * f->bpp, true);
}

static bool surface_has_ts(Imx6GcState *s, uint32_t addr)
{
    return (ST(0x1654) & 2) && ST(0x165c) == addr;
}

/* ---- pixel formats, common to PE and RS: 0xAARRGGBB in between ---- */

static unsigned format_bpp(unsigned format)
{
    return format <= 4 ? 2 : format <= 6 ? 4 : 0;
}

static uint32_t expand(uint32_t v, int bits)
{
    return bits == 4 ? v * 0x11 : bits == 5 ? v << 3 | v >> 2 :
           bits == 6 ? v << 2 | v >> 4 : v * 0xff;
}

static uint32_t pixel_get(const uint8_t *p, unsigned format)
{
    uint32_t v = format <= 4 ? lduw_le_p(p) : ldl_le_p(p), a = 0xff;

    switch (format) {
    case 1:
        a = expand(v >> 12, 4);
        /* fall through */
    case 0:
        return a << 24 | expand(v >> 8 & 15, 4) << 16 |
               expand(v >> 4 & 15, 4) << 8 | expand(v & 15, 4);
    case 3:
        a = expand(v >> 15, 1);
        /* fall through */
    case 2:
        return a << 24 | expand(v >> 10 & 31, 5) << 16 |
               expand(v >> 5 & 31, 5) << 8 | expand(v & 31, 5);
    case 4:
        return a << 24 | expand(v >> 11, 5) << 16 |
               expand(v >> 5 & 63, 6) << 8 | expand(v & 31, 5);
    case 5:
        return v | 0xff000000;
    default:
        return v;
    }
}

static void pixel_put(uint8_t *p, unsigned format, uint32_t v)
{
    uint32_t a = v >> 24, r = v >> 16 & 255, g = v >> 8 & 255, b = v & 255;

    switch (format) {
    case 0:
    case 1:
        stw_le_p(p, (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4);
        break;
    case 2:
    case 3:
        stw_le_p(p, (a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3);
        break;
    case 4:
        stw_le_p(p, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
        break;
    default:
        stl_le_p(p, v);
    }
}

/* ---- resolve engine ---- */

static bool resolve(Imx6GcState *s)
{
    uint32_t cfg = ST(0x1604), clear = ST(0x163c);
    unsigned w = extract32(ST(0x1620), 0, 16), h = ST(0x1620) >> 16;
    unsigned from = extract32(cfg, 0, 5), to = extract32(cfg, 8, 5);
    unsigned total = 0;
    bool swap = cfg & 1u << 29, flip = cfg & 1u << 30;
    Surface src = {
        .addr = { ST(0x16c0), ST(0x16c4) },
        .stride = extract32(ST(0x160c), 0, 18), .bpp = format_bpp(from),
        .layout = !(cfg & 0x80) ? LINEAR :
                  ST(0x160c) >> 31 ? SUPER_TILED : TILED,
        .multi = ST(0x160c) & 1u << 30, .ts = surface_has_ts(s, ST(0x16c0)),
    };
    Surface dst = {
        .addr = { ST(0x16e0), ST(0x16e4) },
        .stride = extract32(ST(0x1614), 0, 18), .bpp = format_bpp(to),
        .layout = !(cfg & 0x4000) ? LINEAR :
                  ST(0x1614) >> 31 ? SUPER_TILED : TILED,
        .multi = ST(0x1614) & 1u << 30,
    };

    if (!src.bpp || !dst.bpp || (cfg & 0x60)) {
        return missing("resolve with configuration 0x%08x", cfg);
    }
    if ((ST(0x160c) | ST(0x1614)) & 0x28000000) {
        return missing("resolve with strides 0x%08x, 0x%08x", ST(0x160c),
                       ST(0x1614));
    }
    if (extract32(clear, 16, 2) > 1 ||
        (extract32(clear, 16, 2) && (clear & 15) != 15)) {
        return missing("resolve with clear control 0x%08x", clear);
    }
    if (!extract32(clear, 16, 2) && to <= 4 && from > 4 &&
        (ST(0x1630) != 0xffffffff || ST(0x1634) != 0xffffffff)) {
        /* it changes the lowest bit of a colour here and there: go on */
        missing("dithering in a resolve, 0x%08x 0x%08x", ST(0x1630),
                ST(0x1634));
    }
    if (ST(0x16a0) & 0x303) {
        return missing("resolve with extra configuration 0x%08x", ST(0x16a0));
    }
    for (int p = 0; p < PIPES; p++) {
        total = MAX(total, (ST(0x1700 + p * 4) >> 16) + h);
    }
    for (int p = 0; p < PIPES; p++) {
        unsigned ox = extract32(ST(0x1700 + p * 4), 0, 13);
        unsigned oy = extract32(ST(0x1700 + p * 4), 16, 13);

        for (unsigned y = oy; y < oy + h; y++) {
            if (!gc_spend(s, 64 + w * 4)) {
                return false;
            }
            for (unsigned x = ox & ~3; x < ox + w; x += 4) {
                uint32_t to_addr = surface_addr(&dst, x,
                                                flip ? total - 1 - y : y);
                uint32_t addr = 0, px[4];
                const uint8_t *in = NULL;
                uint8_t *out;

                if (clear & 0x10000) {
                    out = gc_host(s, to_addr, 4 * dst.bpp, true);
                    if (!out) {
                        return false;
                    }
                    for (int i = 0; i < 4 * dst.bpp; i += 4) {
                        stl_le_p(out + i, ST(0x1640));
                    }
                    continue;
                }
                addr = surface_addr(&src, x, y);
                if (src.ts && tile_is_clear(s, addr)) {
                    uint8_t fill[4];

                    stl_le_p(fill, ST(0x1660));
                    for (int i = 0; i < 4; i++) {
                        px[i] = pixel_get(fill + (i * src.bpp & 3), from);
                    }
                } else {
                    in = gc_host(s, addr, 4 * src.bpp, false);
                    if (!in) {
                        return false;
                    }
                    for (int i = 0; i < 4; i++) {
                        px[i] = pixel_get(in + i * src.bpp, from);
                    }
                }
                out = gc_host(s, to_addr, 4 * dst.bpp, true);
                if (!out) {
                    return false;
                }
                for (int i = 0; i < 4; i++) {
                    uint32_t v = px[i];

                    if (swap) {
                        v = (v & 0xff00ff00) | (v >> 16 & 255) |
                            (v & 255) << 16;
                    }
                    pixel_put(out + i * dst.bpp, to, v);
                }
            }
        }
    }
    return true;
}

/* ---- textures ---- */

typedef struct Texture {
    int w, h;
    unsigned wrap_u, wrap_v;
    bool linear;
    uint8_t swizzle[4];
    uint32_t *texel;            /* the level, untiled, as 0xAABBGGRR */
} Texture;

static uint32_t texel_get(const uint8_t *p, unsigned format)
{
    uint32_t v;

    switch (format) {
    case 1: /* A8 */
        return (uint32_t)*p << 24;
    case 2: /* L8 */
        return 0xff000000 | *p * 0x010101u;
    case 3: /* I8 */
        return *p * 0x01010101u;
    case 4: /* A8L8 */
        return (uint32_t)p[1] << 24 | p[0] * 0x010101u;
    case 5: /* A4R4G4B4 */
    case 6:
        v = pixel_get(p, 6 - format);
        break;
    case 7: /* A8R8G8B8 */
    case 8:
        v = pixel_get(p, 13 - format);
        break;
    case 9: /* A8B8G8R8 */
        return ldl_le_p(p);
    case 10:
        return ldl_le_p(p) | 0xff000000;
    case 11: /* R5G6B5 */
        v = pixel_get(p, 4);
        break;
    default: /* A1R5G5B5, X1R5G5B5 */
        v = pixel_get(p, 15 - format);
    }
    return (v & 0xff00ff00) | (v >> 16 & 255) | (v & 255) << 16;
}

/* BT.601, black at 16 and white at 235: GUESSED, the usual one for video */
static uint32_t yuv_to_rgb(int y, int u, int v)
{
    int c = 298 * (y - 16) + 128, d = u - 128, e = v - 128;
    int r = (c + 409 * e) >> 8, g = (c - 100 * d - 208 * e) >> 8;
    int b = (c + 516 * d) >> 8;

    return 0xff000000 | (uint32_t)MAX(0, MIN(b, 255)) << 16 |
           (uint32_t)MAX(0, MIN(g, 255)) << 8 | (uint32_t)MAX(0, MIN(r, 255));
}

/* room: how many texels may still be loaded for this draw */
static bool texture_load(Imx6GcState *s, unsigned n, Texture *t, size_t *room)
{
    enum { YUY2 = 14 };
    static const uint8_t bpp[] = {
        0, 1, 1, 1, 2, 2, 2, 4, 4, 4, 4, 2, 2, 2, 2
    };
    uint32_t c0 = ST(0x2000 + n * 4), c1 = ST(0x21c0 + n * 4);
    unsigned format = extract32(c0, 13, 5), halign = extract32(c1, 26, 3);
    unsigned min = extract32(c0, 7, 2), mag = extract32(c0, 11, 2);
    unsigned align;
    Surface f = { .addr = { ST(0x2400 + n * 4) } };

    t->w = extract32(ST(0x2040 + n * 4), 0, 16);
    t->h = ST(0x2040 + n * 4) >> 16;
    if ((c0 & 7) != 2 || !format || format >= ARRAY_SIZE(bpp) ||
        extract32(c0, 20, 4) || (c1 & 0x4100003f) || halign > 2) {
        return missing("texture with configuration 0x%08x 0x%08x", c0, c1);
    }
    if (n < 8 && (ST(0x1720 + n * 4) & 1)) {
        return missing("texture with tile status");
    }
    if (extract32(c0, 9, 2) && extract32(ST(0x20c0 + n * 4), 1, 10)) {
        return missing("texture with mip levels");
    }
    if (min != mag || min < 1 || min > 2) {
        return missing("texture filters %d, %d", min, mag);
    }
    if (!t->w || !t->h || t->w > 8192 || t->h > 8192) {
        return missing("texture of %dx%d", t->w, t->h);
    }
    t->linear = min == 2;
    t->wrap_u = extract32(c0, 3, 2);
    t->wrap_v = extract32(c0, 5, 2);
    if (t->wrap_u == 3 || t->wrap_v == 3) {
        return missing("texture border colour");
    }
    for (int i = 0; i < 4; i++) {
        t->swizzle[i] = extract32(c1, 8 + 4 * i, 3);
    }
    f.bpp = bpp[format];
    f.layout = halign == 2 ? SUPER_TILED : TILED;
    align = halign == 2 ? 64 : halign == 1 ? 16 : 4;
    f.stride = ROUND_UP(t->w, align) * 4 * f.bpp;

    if ((size_t)t->w * t->h > *room) {
        return missing("more than %d texels in a draw", MAX_TEXELS);
    }
    *room -= (size_t)t->w * t->h;
    t->texel = g_try_new(uint32_t, (size_t)t->w * t->h);
    if (!t->texel) {
        return missing("texture: no memory on the host");
    }
    for (int y = 0; y < t->h; y++) {
        uint32_t *out = t->texel + (size_t)y * t->w;

        if (!gc_spend(s, 64 + t->w * 2)) {
            return false;
        }

        for (int x = 0; x < t->w; x += 4) {
            const uint8_t *p = gc_host(s, surface_addr(&f, x, y), 4 * f.bpp,
                                       false);

            if (!p) {
                return false;
            }
            for (int i = 0; i < MIN(4, t->w - x); i++) {
                out[x + i] = format == YUY2 ?
                    yuv_to_rgb(p[i * 2], p[(i & ~1) * 2 + 1],
                               p[(i & ~1) * 2 + 3]) :
                    texel_get(p + i * f.bpp, format);
            }
        }
    }
    return true;
}

static int wrap(int i, int size, unsigned mode)
{
    if (mode == 2) {
        return i < 0 ? 0 : i >= size ? size - 1 : i;
    }
    if (mode == 0) {
        i %= size;
        return i < 0 ? i + size : i;
    }
    i %= 2 * size;
    i = i < 0 ? i + 2 * size : i;
    return i < size ? i : 2 * size - 1 - i;
}

static void texture_sample(const Texture *t, float u, float v, float out[4])
{
    float x = u * t->w, y = v * t->h, c[4];

    /* keeps the conversion to int defined, NaN included */
    x = x > -1e6f ? MIN(x, 1e6f) : -1e6f;
    y = y > -1e6f ? MIN(y, 1e6f) : -1e6f;
    if (!t->linear) {
        uint32_t p = t->texel[(size_t)wrap(floorf(y), t->h, t->wrap_v) * t->w +
                              wrap(floorf(x), t->w, t->wrap_u)];

        for (int i = 0; i < 4; i++) {
            c[i] = (p >> (8 * i) & 255) * (1 / 255.0f);
        }
    } else {
        float fx = floorf(x - 0.5f), fy = floorf(y - 0.5f);
        float ax = x - 0.5f - fx, ay = y - 0.5f - fy;
        int x0 = wrap(fx, t->w, t->wrap_u), x1 = wrap(fx + 1, t->w, t->wrap_u);
        const uint32_t *r0, *r1;

        r0 = t->texel + (size_t)wrap(fy, t->h, t->wrap_v) * t->w;
        r1 = t->texel + (size_t)wrap(fy + 1, t->h, t->wrap_v) * t->w;
        for (int i = 0; i < 4; i++) {
            float a = r0[x0] >> (8 * i) & 255, b = r0[x1] >> (8 * i) & 255;
            float d = r1[x0] >> (8 * i) & 255, e = r1[x1] >> (8 * i) & 255;
            float top = a + (b - a) * ax, bottom = d + (e - d) * ax;

            c[i] = (top + (bottom - top) * ay) * (1 / 255.0f);
        }
    }
    for (int i = 0; i < 4; i++) {
        unsigned k = t->swizzle[i];

        out[i] = k < 4 ? c[k] : k == 5;
    }
}

/* ---- shaders ---- */

typedef struct Operand {
    bool use, neg, abs;
    uint8_t group, amode, swizzle;
    uint16_t reg;
} Operand;

typedef struct Insn {
    uint8_t op, cond, dst, mask, tex, tex_swizzle;
    bool sat, dst_use;
    Operand src[3];
} Insn;

typedef struct Shader {
    Insn code[512];
    unsigned len;
    const uint32_t *uniform;
    Texture *tex;
    Reg t[TEMPS];
    bool killed[N];
} Shader;

enum {
    OP_NOP = 0x00, OP_ADD = 0x01, OP_MAD = 0x02, OP_MUL = 0x03, OP_DP3 = 0x05,
    OP_DP4 = 0x06, OP_MOV = 0x09, OP_RCP = 0x0c, OP_RSQ = 0x0d,
    OP_SELECT = 0x0f, OP_SET = 0x10, OP_EXP = 0x11, OP_LOG = 0x12,
    OP_FRC = 0x13, OP_TEXKILL = 0x17, OP_TEXLD = 0x18, OP_SQRT = 0x21,
    OP_FLOOR = 0x25, OP_CEIL = 0x26, OP_SIGN = 0x27,
};

static Operand operand(bool use, unsigned reg, unsigned swizzle, bool neg,
                       bool abs, unsigned amode, unsigned group)
{
    return (Operand) { use, neg, abs, group, amode, swizzle, reg };
}

static bool shader_decode(Imx6GcState *s, Shader *sh, uint32_t range,
                          const char *name)
{
    unsigned first = range & 0xffff, last = range >> 16;

    if (last < first || last >= 512) {
        return missing("%s shader range 0x%08x", name, range);
    }
    sh->len = last - first + 1;
    for (unsigned i = 0; i < sh->len; i++) {
        const uint32_t *w = &ST(0xc000 + (first + i) * 16);
        Insn *in = &sh->code[i];
        unsigned type = BIT_OF(w[1], 21) | w[2] >> 30 << 1;
        bool ok;

        in->op = extract32(w[0], 0, 6) | BIT_OF(w[2], 16) << 6;
        in->cond = extract32(w[0], 6, 5);
        in->sat = BIT_OF(w[0], 11);
        in->dst_use = BIT_OF(w[0], 12);
        in->dst = extract32(w[0], 16, 7);
        in->mask = extract32(w[0], 23, 4);
        in->tex = extract32(w[0], 27, 5);
        in->tex_swizzle = extract32(w[1], 3, 8);
        in->src[0] = operand(BIT_OF(w[1], 11), extract32(w[1], 12, 9),
                             extract32(w[1], 22, 8), BIT_OF(w[1], 30),
                             BIT_OF(w[1], 31), extract32(w[2], 0, 3),
                             extract32(w[2], 3, 3));
        in->src[1] = operand(BIT_OF(w[2], 6), extract32(w[2], 7, 9),
                             extract32(w[2], 17, 8), BIT_OF(w[2], 25),
                             BIT_OF(w[2], 26), extract32(w[2], 27, 3),
                             extract32(w[3], 0, 3));
        in->src[2] = operand(BIT_OF(w[3], 3), extract32(w[3], 4, 9),
                             extract32(w[3], 14, 8), BIT_OF(w[3], 22),
                             BIT_OF(w[3], 23), extract32(w[3], 25, 3),
                             extract32(w[3], 28, 3));

        switch (in->op) {
        case OP_NOP: case OP_ADD: case OP_MAD: case OP_MUL: case OP_DP3:
        case OP_DP4: case OP_MOV: case OP_RCP: case OP_RSQ: case OP_SELECT:
        case OP_SET: case OP_EXP: case OP_LOG: case OP_FRC: case OP_TEXKILL:
        case OP_SQRT: case OP_FLOOR: case OP_CEIL: case OP_SIGN:
            ok = true;
            break;
        case OP_TEXLD:
            ok = sh->tex && in->tex < SAMPLERS && !(w[1] & 7) &&
                 in->src[0].use;
            break;
        default:
            ok = false;
        }
        /* conditions: compare, and tests of the first operand */
        ok &= in->cond <= 6 || (in->cond >= 11 && in->cond <= 15);
        ok &= !type && !extract32(w[0], 13, 3) && in->dst < TEMPS;
        for (int k = 0; k < 3; k++) {
            const Operand *o = &in->src[k];

            ok &= !o->use || (!o->amode && (o->group == 2 || o->group == 3 ||
                                            (!o->group && o->reg < TEMPS)));
            ok &= !o->use || o->group < 2 || o->reg < 128;
        }
        if (!ok) {
            return missing("%s shader instruction %08x %08x %08x %08x", name,
                           w[0], w[1], w[2], w[3]);
        }
    }
    return true;
}

static void fetch(const Shader *sh, const Operand *o, Reg out)
{
    for (int c = 0; c < 4; c++) {
        unsigned k = o->swizzle >> (2 * c) & 3;

        if (!o->use) {
            memset(out[c], 0, sizeof(out[c]));
            continue;
        }
        if (o->group) {
            float v = as_float(sh->uniform[(o->reg + (o->group - 2) * 128) * 4
                                           + k]);

            for (int i = 0; i < N; i++) {
                out[c][i] = v;
            }
        } else {
            memcpy(out[c], sh->t[o->reg][k], sizeof(out[c]));
        }
        if (o->abs) {
            for (int i = 0; i < N; i++) {
                out[c][i] = fabsf(out[c][i]);
            }
        }
        if (o->neg) {
            for (int i = 0; i < N; i++) {
                out[c][i] = -out[c][i];
            }
        }
    }
}

static bool condition(unsigned cond, float a, float b)
{
    switch (cond) {
    case 0:  return true;
    case 1:  return a > b;
    case 2:  return a < b;
    case 3:  return a >= b;
    case 4:  return a <= b;
    case 5:  return a == b;
    case 6:  return a != b;
    case 11: return a != 0;
    case 12: return a >= 0;
    case 13: return a > 0;
    case 14: return a <= 0;
    default: return a < 0;
    }
}

#define EACH(expr)                                                      \
    do {                                                                \
        for (int c = 0; c < 4; c++) {                                   \
            for (int i = 0; i < N; i++) {                               \
                d[c][i] = (expr);                                       \
            }                                                           \
        }                                                               \
    } while (0)

static void shader_run(Shader *sh, unsigned count)
{
    Reg a, b, e, d;

    for (unsigned pc = 0; pc < sh->len; pc++) {
        const Insn *in = &sh->code[pc];

        if (in->op == OP_NOP) {
            continue;
        }
        fetch(sh, &in->src[0], a);
        fetch(sh, &in->src[1], b);
        fetch(sh, &in->src[2], e);
        switch (in->op) {
        case OP_ADD:    EACH(a[c][i] + e[c][i]); break;
        case OP_MAD:    EACH(a[c][i] * b[c][i] + e[c][i]); break;
        case OP_MUL:    EACH(a[c][i] * b[c][i]); break;
        case OP_DP3:
            EACH(a[0][i] * b[0][i] + a[1][i] * b[1][i] + a[2][i] * b[2][i]);
            break;
        case OP_DP4:
            EACH(a[0][i] * b[0][i] + a[1][i] * b[1][i] + a[2][i] * b[2][i] +
                 a[3][i] * b[3][i]);
            break;
        case OP_MOV:    EACH(e[c][i]); break;
        case OP_RCP:    EACH(1.0f / e[c][i]); break;
        case OP_RSQ:    EACH(1.0f / sqrtf(e[c][i])); break;
        case OP_SQRT:   EACH(sqrtf(e[c][i])); break;
        case OP_EXP:    EACH(exp2f(e[c][i])); break;
        case OP_LOG:    EACH(log2f(e[c][i])); break;
        case OP_FRC:    EACH(e[c][i] - floorf(e[c][i])); break;
        case OP_FLOOR:  EACH(floorf(e[c][i])); break;
        case OP_CEIL:   EACH(ceilf(e[c][i])); break;
        case OP_SIGN:   EACH((e[c][i] > 0) - (e[c][i] < 0)); break;
        case OP_SET:
            EACH(condition(in->cond, a[c][i], b[c][i]) ? 1.0f : 0.0f);
            break;
        case OP_SELECT:
            EACH(condition(in->cond, a[c][i], b[c][i]) ? b[c][i] : e[c][i]);
            break;
        case OP_TEXKILL:
            for (int i = 0; i < N; i++) {
                for (int c = 0; c < 4; c++) {
                    sh->killed[i] |= condition(in->cond, a[c][i], b[c][i]);
                }
            }
            continue;
        case OP_TEXLD:
            for (unsigned i = 0; i < count; i++) {
                float t[4];

                texture_sample(&sh->tex[in->tex], a[0][i], a[1][i], t);
                for (int c = 0; c < 4; c++) {
                    d[c][i] = t[in->tex_swizzle >> (2 * c) & 3];
                }
            }
            break;
        }
        if (!in->dst_use) {
            continue;
        }
        for (int c = 0; c < 4; c++) {
            float *out = sh->t[in->dst][c];

            if (!(in->mask >> c & 1)) {
                continue;
            }
            if (in->sat) {
                for (int i = 0; i < N; i++) {
                    out[i] = d[c][i] > 0 ? MIN(d[c][i], 1.0f) : 0;
                }
            } else {
                memcpy(out, d[c], sizeof(d[c]));
            }
        }
    }
}

/* ---- vertices ---- */

typedef struct Vertex {
    float x, y, z, rhw;
    float vary[MAX_VARY][4];
} Vertex;

static bool vertex_fetch(Imx6GcState *s, uint32_t index, float in[16][4],
                         unsigned count)
{
    for (unsigned n = 0; n < count; n++) {
        static const uint8_t size[] = { 1, 1, 2, 2, 4, 4, 0, 0, 4, 0, 0, 4 };
        uint32_t cfg = ST(0x600 + n * 4);
        unsigned type = cfg & 15, stream = extract32(cfg, 8, 4);
        unsigned comps = extract32(cfg, 12, 2) ?: 4;
        bool norm = extract32(cfg, 14, 2) == 2;
        uint32_t addr;
        uint8_t raw[16];

        if (type >= ARRAY_SIZE(size) || !size[type] || (cfg & 0x30) ||
            stream > 7 || ST(0x6a0 + stream * 4) >> 16) {
            return missing("vertex element 0x%08x", cfg);
        }
        addr = ST(0x680 + stream * 4) + extract32(cfg, 16, 8) +
               index * (ST(0x6a0 + stream * 4) & 0xffff);
        if (!gc_read(s, addr, raw, comps * size[type])) {
            return false;
        }
        in[n][0] = in[n][1] = in[n][2] = 0;
        in[n][3] = 1;
        for (unsigned c = 0; c < comps; c++) {
            const uint8_t *p = raw + c * size[type];
            float v, max;

            switch (type) {
            case 0:  v = (int8_t)*p; max = 127; break;
            case 1:  v = *p; max = 255; break;
            case 2:  v = (int16_t)lduw_le_p(p); max = 32767; break;
            case 3:  v = lduw_le_p(p); max = 65535; break;
            case 4:  v = (int32_t)ldl_le_p(p); max = 2147483647.0f; break;
            case 5:  v = (uint32_t)ldl_le_p(p); max = 4294967295.0f; break;
            case 8:  v = as_float(ldl_le_p(p)); max = 1; break;
            default: v = (int32_t)ldl_le_p(p) / 65536.0f; max = 1; break;
            }
            in[n][c] = norm ? MAX(v / max, -1.0f) : v;
        }
    }
    return true;
}

static bool vertices_run(Imx6GcState *s, Shader *vs, const uint32_t *index,
                         unsigned total, Vertex *out, unsigned varyings)
{
    unsigned inputs = ST(0x808) & 31;
    unsigned pos = ST(0x810) & 0xff;

    if (inputs > 16 || (ST(0x808) >> 31)) {
        return missing("vertex shader inputs 0x%08x", ST(0x808));
    }
    for (unsigned at = 0; at < total; at += N) {
        unsigned n = MIN(N, total - at);

        if (!gc_spend(s, 256 + n * inputs * 64 + vs->len * 64)) {
            return false;
        }
        memset(vs->t, 0, sizeof(vs->t));
        for (unsigned i = 0; i < n; i++) {
            float in[16][4];

            if (!vertex_fetch(s, index[at + i], in, inputs)) {
                return false;
            }
            for (unsigned k = 0; k < inputs; k++) {
                unsigned r = ST(0x820 + (k & ~3)) >> (8 * (k & 3)) & 63;

                for (int c = 0; c < 4; c++) {
                    vs->t[r][c][i] = in[k][c];
                }
            }
        }
        shader_run(vs, n);
        for (unsigned i = 0; i < n; i++) {
            Vertex *v = &out[at + i];
            float w = vs->t[pos & 63][3][i], z = vs->t[pos & 63][2][i];

            if (!(w > 1e-6f)) {
                return missing("clipping at the eye plane");
            }
            if (!(z >= -1e-4f * w && z <= 1.0001f * w)) {
                return missing("clipping at the near or far plane");
            }
            v->rhw = 1 / w;
            v->x = vs->t[pos & 63][0][i] * v->rhw * as_float(ST(0xa00)) +
                   as_float(ST(0xa0c));
            v->y = vs->t[pos & 63][1][i] * v->rhw * as_float(ST(0xa04)) +
                   as_float(ST(0xa10));
            v->z = vs->t[pos & 63][2][i] * v->rhw * as_float(ST(0xa08)) +
                   as_float(ST(0xa14));
            for (unsigned k = 0; k < varyings; k++) {
                unsigned o = k + 1;
                unsigned r = ST(0x810 + (o & ~3)) >> (8 * (o & 3)) & 63;

                for (int c = 0; c < 4; c++) {
                    v->vary[k][c] = vs->t[r][c][i] * v->rhw;
                }
            }
        }
    }
    return true;
}

/* ---- pixels ---- */

typedef struct Raster {
    Shader *ps;
    Surface rt;
    unsigned varyings, out_reg, format, components;
    bool saturate, blend;
    unsigned src_func[2], dst_func[2], eq[2];   /* colour, alpha */
    float constant[4];
    int left, top, right, bottom;
} Raster;

static float blend_factor(unsigned func, int c, const float *src,
                          const float *dst, const float *k)
{
    switch (func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return src[c];
    case 3:  return 1 - src[c];
    case 4:  return src[3];
    case 5:  return 1 - src[3];
    case 6:  return dst[3];
    case 7:  return 1 - dst[3];
    case 8:  return dst[c];
    case 9:  return 1 - dst[c];
    case 10: return c == 3 ? 1 : MIN(src[3], 1 - dst[3]);
    case 11: return k[3];
    case 12: return 1 - k[3];
    case 13: return k[c];
    default: return 1 - k[c];
    }
}

static void pixel_write(const Raster *r, uint8_t *p, const float *src)
{
    static const uint8_t shift[4] = { 16, 8, 0, 24 };
    uint32_t old = pixel_get(p, r->format), v = 0;
    float dst[4];

    for (int c = 0; c < 4; c++) {
        dst[c] = (old >> shift[c] & 255) * (1 / 255.0f);
    }
    for (int c = 0; c < 4; c++) {
        float x = src[c];

        if (r->blend) {
            int a = c == 3;
            float sf = x * blend_factor(r->src_func[a], c, src, dst,
                                        r->constant);
            float df = dst[c] * blend_factor(r->dst_func[a], c, src, dst,
                                             r->constant);

            switch (r->eq[a]) {
            case 0:  x = sf + df; break;
            case 1:  x = sf - df; break;
            case 2:  x = df - sf; break;
            case 3:  x = MIN(src[c], dst[c]); break;
            default: x = MAX(src[c], dst[c]); break;
            }
        }
        x = x > 0 ? MIN(x, 1.0f) : 0;
        v |= (r->components >> c & 1 ? (uint32_t)(x * 255.0f + 0.5f)
                                     : old >> shift[c] & 255) << shift[c];
    }
    pixel_put(p, r->format, v);
}

static bool span(Imx6GcState *s, Raster *r, const Vertex *v[3],
                 const float bary[3][N], int x, int y, unsigned n)
{
    Shader *ps = r->ps;
    uint8_t *quad = NULL;
    float w[N];

    for (unsigned i = 0; i < N; i++) {
        float rhw = bary[0][i] * v[0]->rhw + bary[1][i] * v[1]->rhw +
                    bary[2][i] * v[2]->rhw;

        w[i] = 1 / rhw;
        ps->t[0][0][i] = x + i + 0.5f;
        ps->t[0][1][i] = y + 0.5f;
        ps->t[0][2][i] = bary[0][i] * v[0]->z + bary[1][i] * v[1]->z +
                         bary[2][i] * v[2]->z;
        ps->t[0][3][i] = rhw;
    }
    for (unsigned k = 0; k < r->varyings; k++) {
        for (int c = 0; c < 4; c++) {
            for (unsigned i = 0; i < N; i++) {
                ps->t[k + 1][c][i] = (bary[0][i] * v[0]->vary[k][c] +
                                      bary[1][i] * v[1]->vary[k][c] +
                                      bary[2][i] * v[2]->vary[k][c]) * w[i];
            }
        }
    }
    memset(ps->killed, 0, sizeof(ps->killed));
    shader_run(ps, n);

    for (unsigned i = 0; i < n; i++) {
        unsigned px = x + i;
        float c[4];

        if (!quad || !(px & 3)) {
            quad = surface_draw_ptr(s, &r->rt, surface_addr(&r->rt, px, y));
            if (!quad) {
                return false;
            }
        }
        if (ps->killed[i]) {
            continue;
        }
        for (int k = 0; k < 4; k++) {
            float f = ps->t[r->out_reg][k][i];

            c[k] = !r->saturate ? f : f > 0 ? MIN(f, 1.0f) : 0;
        }
        pixel_write(r, quad + (px & 3) * r->rt.bpp, c);
    }
    return true;
}

static bool triangle(Imx6GcState *s, Raster *r, const Vertex *a,
                     const Vertex *b, const Vertex *c)
{
    const Vertex *v[3] = { a, b, c };
    int64_t x[3], y[3], area, dx[3], dy[3], bias[3];
    int64_t x0, x1, y0, y1;
    double inv;

    for (int i = 0; i < 3; i++) {
        if (!(fabsf(v[i]->x) < 1e6f && fabsf(v[i]->y) < 1e6f)) {
            return missing("vertices far outside the guard band");
        }
        x[i] = llrintf(v[i]->x * 256);
        y[i] = llrintf(v[i]->y * 256);
    }
    area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
    if (!area) {
        return true;
    }
    if (area < 0) {
        const Vertex *t = v[1];

        v[1] = v[2];
        v[2] = t;
        x0 = x[1], x[1] = x[2], x[2] = x0;
        y0 = y[1], y[1] = y[2], y[2] = y0;
        area = -area;
    }
    inv = 1.0 / area;
    x0 = MAX(r->left, MIN(MIN(x[0], x[1]), x[2]) >> 8);
    x1 = MIN(r->right, (MAX(MAX(x[0], x[1]), x[2]) >> 8) + 1);
    y0 = MAX(r->top, MIN(MIN(y[0], y[1]), y[2]) >> 8);
    y1 = MIN(r->bottom, (MAX(MAX(y[0], y[1]), y[2]) >> 8) + 1);
    /* edge i lies opposite to vertex i; top and left edges are inside */
    for (int i = 0; i < 3; i++) {
        int p = (i + 1) % 3, q = (i + 2) % 3;

        dx[i] = -(y[q] - y[p]);
        dy[i] = x[q] - x[p];
        bias[i] = dx[i] > 0 || (!dx[i] && dy[i] > 0) ? 0 : -1;
    }
    for (int64_t py = y0; py < y1; py++) {
        int64_t from = x0, to = x1, e[3];

        if (!gc_spend(s, 32)) {
            return false;
        }
        for (int i = 0; i < 3; i++) {
            int p = (i + 1) % 3;
            int64_t step = dx[i] * 256, v0;

            /* at the centre of pixel (0, py) */
            e[i] = dx[i] * (128 - x[p]) + dy[i] * (py * 256 + 128 - y[p]);
            v0 = e[i] + bias[i];
            if (!step) {
                if (v0 < 0) {
                    to = from;
                }
            } else if (step > 0) {
                if (v0 < 0) {
                    from = MAX(from, (-v0 + step - 1) / step);
                }
            } else {
                to = v0 < 0 ? from : MIN(to, v0 / -step + 1);
            }
        }
        for (int64_t px = from; px < to; px += N) {
            float bary[3][N];

            if (!gc_spend(s, 512 + r->ps->len * 64)) {
                return false;
            }
            for (int i = 0; i < 3; i++) {
                double at = (e[i] + dx[i] * 256 * px) * inv;
                double step = dx[i] * 256 * inv;

                for (int k = 0; k < N; k++) {
                    bary[i][k] = at + step * k;
                }
            }
            if (!span(s, r, v, (const float (*)[N])bary, px, py,
                      MIN(N, to - px))) {
                return false;
            }
        }
    }
    return true;
}

/* ---- draw ---- */

/* A pixel is inside of an edge when its centre is */
static int scissor(uint32_t edge)
{
    float v = as_float(edge) - 0.5f;

    return v > 0 ? v < 8192 ? (int)ceilf(v) : 8192 : 0;
}

static bool raster_setup(Imx6GcState *s, Raster *r)
{
    uint32_t depth = ST(0x1400), alpha = ST(0x1428), colour = ST(0x142c);
    uint32_t pa = ST(0xa34);
    bool depth_off = !(depth & 3) || (depth & 1u << 24) ||
                     (extract32(depth, 8, 3) == 7 && !(depth & 1u << 12));

    if (!depth_off || (ST(0x141c) & 3)) {
        return missing("depth or stencil test, 0x%08x 0x%08x", depth,
                       ST(0x141c));
    }
    if (ST(0x1420) & 1) {
        return missing("alpha test");
    }
    if (extract32(pa, 8, 2) || extract32(pa, 12, 2) != 2 || (pa & 0x14)) {
        return missing("primitive assembly 0x%08x", pa);
    }
    for (unsigned k = 0; !extract32(pa, 16, 2) && k + 1 < (ST(0x1008) & 31) &&
                         k < 16; k++) {
        if (!(ST(0xa40 + k * 4) & 1)) {
            return missing("flat shading");
        }
    }
    if (!(ST(0xa28) & 0x10)) {
        return missing("pixels with their centre at the corner");
    }
    if (ST(0x3818) & 3) {
        return missing("multisampling 0x%08x", ST(0x3818));
    }
    if (extract32(colour, 24, 7) || (ST(0x14a4) & 0x80000300)) {
        return missing("colour format 0x%08x, 0x%08x", colour, ST(0x14a4));
    }
    if ((ST(0x14a4) & 15) != 12) {
        return missing("logic operation %d", ST(0x14a4) & 15);
    }
    if (extract32(ST(0x14a4), 12, 8) != 0xe4) {
        return missing("colour channels in the order 0x%02x",
                       extract32(ST(0x14a4), 12, 8));
    }
    r->format = colour & 15;
    if (r->format <= 4 && (ST(0x14a8) & ST(0x14ac)) != 0xffffffff) {
        /* it changes the lowest bit of a colour here and there: go on */
        missing("dithering, 0x%08x 0x%08x", ST(0x14a8), ST(0x14ac));
    }
    r->components = extract32(colour, 8, 4);
    r->rt = (Surface) {
        .addr = { ST(0x1460), ST(0x1464) },
        /* here it counts one pixel row, in the resolve engine a tile row */
        .stride = extract32(ST(0x1434), 0, 18) * 4,
        .bpp = format_bpp(r->format),
        .layout = colour & 1u << 20 ? SUPER_TILED : TILED,
        .multi = true, .ts = surface_has_ts(s, ST(0x1460)),
    };
    if (!r->rt.bpp || !r->rt.stride) {
        return missing("colour format 0x%08x", colour);
    }
    r->blend = alpha & 1;
    r->src_func[0] = extract32(alpha, 4, 4);
    r->dst_func[0] = extract32(alpha, 8, 4);
    r->eq[0] = extract32(alpha, 12, 3);
    r->src_func[1] = r->src_func[0];
    r->dst_func[1] = r->dst_func[0];
    r->eq[1] = r->eq[0];
    if (alpha & 1u << 16) {
        r->src_func[1] = extract32(alpha, 20, 4);
        r->dst_func[1] = extract32(alpha, 24, 4);
        r->eq[1] = extract32(alpha, 28, 3);
    }
    for (int c = 0; c < 4; c++) {
        static const uint8_t shift[4] = { 16, 8, 0, 24 };

        r->constant[c] = (ST(0x1424) >> shift[c] & 255) / 255.0f;
    }
    r->saturate = ST(0x1010) & 2;
    r->out_reg = ST(0x1004) & 63;
    r->varyings = (ST(0x1008) & 31) ? (ST(0x1008) & 31) - 1 : 0;
    if (r->varyings > MAX_VARY || (ST(0x1008) & 0x10000) ||
        extract32(ST(0x1010), 8, 3)) {
        return missing("pixel shader set-up 0x%08x 0x%08x", ST(0x1008),
                       ST(0x1010));
    }
    r->left = scissor(ST(0xc00));
    r->top = scissor(ST(0xc04));
    r->right = scissor(ST(0xc08));
    r->bottom = scissor(ST(0xc0c));
    r->right = MIN(r->right, r->rt.stride / (4 * r->rt.bpp));
    return true;
}

static bool draw(Imx6GcState *s, unsigned type, const uint32_t *index,
                 unsigned prims)
{
    unsigned count = type == 4 ? prims * 3 : prims + 2;
    g_autofree Shader *vs = g_new0(Shader, 1);
    g_autofree Shader *ps = g_new0(Shader, 1);
    g_autofree Vertex *vtx = g_new(Vertex, count);
    Texture tex[SAMPLERS] = { };
    Raster r = { .ps = ps };
    size_t room = MAX_TEXELS;
    bool ok;

    vs->uniform = &ST(0x5000);
    ps->uniform = &ST(0x7000);
    ps->tex = tex;
    ok = raster_setup(s, &r) &&
         shader_decode(s, vs, ST(0x85c), "vertex") &&
         shader_decode(s, ps, ST(0x101c), "pixel") &&
         vertices_run(s, vs, index, count, vtx, r.varyings);
    for (unsigned i = 0; ok && i < ps->len; i++) {
        unsigned n = ps->code[i].tex;

        if (ps->code[i].op == OP_TEXLD && !tex[n].texel) {
            ok = texture_load(s, n, &tex[n], &room);
        }
    }
    for (unsigned i = 0; ok && i < prims && (ok = gc_spend(s, 64)); i++) {
        ok = type == 4 ? triangle(s, &r, &vtx[i * 3], &vtx[i * 3 + 1],
                                  &vtx[i * 3 + 2]) :
             type == 5 ? triangle(s, &r, &vtx[i], &vtx[i + 1], &vtx[i + 2]) :
                         triangle(s, &r, &vtx[0], &vtx[i + 1], &vtx[i + 2]);
    }
    for (int i = 0; i < SAMPLERS; i++) {
        g_free(tex[i].texel);
    }
    return ok;
}

void gc3d_draw(Imx6GcState *s, bool indexed, unsigned type, uint32_t start,
               uint32_t prims, uint32_t base)
{
    unsigned size = extract32(ST(0x648), 0, 2), count;
    g_autofree uint32_t *index = NULL;

    if (type < 4 || type > 6 || !prims || prims > MAX_PRIMS) {
        missing("primitive type %d, %u of them", type, prims);
        return;
    }
    count = type == 4 ? prims * 3 : prims + 2;
    index = g_new(uint32_t, count);
    if (!indexed) {
        for (unsigned i = 0; i < count; i++) {
            index[i] = start + i;
        }
    } else {
        if (size > 2 || start || (ST(0x648) & 0x100)) {
            missing("index stream 0x%08x, start %u", ST(0x648), start);
            return;
        }
        for (unsigned i = 0; i < count; i++) {
            uint8_t raw[4] = { };

            if (!gc_spend(s, 32) || !gc_read(s, ST(0x644) + (i << size), raw, 1 << size)) {
                return;
            }
            index[i] = ldl_le_p(raw) + base;
        }
    }
    draw(s, type, index, prims);
}

/* Planes of a YUV 4:2:0 picture to a tiled YUY2 texture, on a resolve kick */
static bool yuv_tiler(Imx6GcState *s)
{
    uint32_t cfg = ST(0x1678), y_base = ST(0x1680), y_stride = ST(0x1684);
    unsigned w = ST(0x167c) & 0xffff, h = ST(0x167c) >> 16;
    unsigned format = extract32(cfg, 4, 2), step = format == 1 ? 2 : 1;
    uint32_t c_base[2] = { ST(0x1688), format == 1 ? ST(0x1688) + 1 :
                                                     ST(0x1690) };
    uint32_t c_stride[2] = { ST(0x168c), format == 1 ? ST(0x168c) :
                                                       ST(0x1694) };
    int swap = !!(cfg & 0x100);
    Surface dst = {
        .addr = { ST(0x1698) }, .stride = ST(0x169c) * 4, .bpp = 2,
        .layout = TILED,
    };

    if (format > 1 || (y_base & 3) || (y_stride & 3)) {
        return missing("YUV tiler with configuration 0x%08x", cfg);
    }
    for (unsigned y = 0; y < h; y++) {
        if (!gc_spend(s, 64 + w * 8)) {
            return false;
        }
        for (unsigned x = 0; x < w; x += 4) {
            const uint8_t *luma = gc_host(s, y_base + y * y_stride + x, 4,
                                          false);
            uint8_t *out = gc_host(s, surface_addr(&dst, x, y), 8, true);

            if (!luma || !out) {
                return false;
            }
            for (int i = 0; i < 4; i++) {   /* Y U Y V */
                int plane = (i & 1) ^ swap;
                const uint8_t *c = gc_host(s, c_base[plane] +
                                           y / 2 * c_stride[plane] +
                                           (x + i) / 2 * step, 1, false);

                if (!c) {
                    return false;
                }
                out[i * 2] = luma[i];
                out[i * 2 + 1] = *c;
            }
        }
    }
    return true;
}

void gc3d_write_state(Imx6GcState *s, unsigned state, uint32_t value)
{
    switch (state * 4) {
    case 0x0a34: case 0x1400: case 0x141c: case 0x1420: case 0x1428:
    case 0x142c: case 0x14a4:
        value = apply_masks(state * 4, s->state[state], value);
        break;
    }
    s->state[state] = value;
    if (state * 4 == 0x1600) {
        if (ST(0x1678) & 1) {
            yuv_tiler(s);
        } else {
            resolve(s);
        }
    } else if (state * 4 == 0x16b0 && value) {
        missing("resolve in place");
    }
}
