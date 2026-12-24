/*
 * 2D engine of the Vivante GC320.
 *
 * Done: clear, bit blit and stretch blit from memory with ROP2/3/4, colour
 * keys, alpha blending, solid and monochrome patterns; the three filter
 * blits. Linear and 4x4-tiled surfaces. A drawing that needs anything else is
 * logged and not carried out: lines, multi source blits, sources in the
 * command stream, rotation, mirrored blits, super tiles, colour patterns.
 *
 * Registers: the etnaviv project (rnndb/state_2d.xml, doc/2d.md). All
 * numbers below are the byte addresses used there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "imx6_gc.h"

enum {
    SRC_ADDRESS = 0x1200, SRC_STRIDE = 0x1204, SRC_CONFIG = 0x120c,
    SRC_ORIGIN = 0x1210, SRC_COLOR_BG = 0x1218, SRC_COLOR_FG = 0x121c,
    STRETCH_X = 0x1220, STRETCH_Y = 0x1224, DST_ADDRESS = 0x1228,
    DST_STRIDE = 0x122c, DST_CONFIG = 0x1234, PAT_CONFIG = 0x123c,
    PAT_LOW = 0x1240, PAT_HIGH = 0x1244, PAT_MASK_LOW = 0x1248,
    PAT_BG = 0x1250, PAT_FG = 0x1254, ROP = 0x125c, CLIP_TL = 0x1260,
    CLIP_BR = 0x1264, CONFIG = 0x126c, SRC_FRACTION = 0x1278,
    ALPHA_CONTROL = 0x127c, ALPHA_MODES = 0x1280, U_ADDRESS = 0x1284,
    U_STRIDE = 0x1288, V_ADDRESS = 0x128c, V_STRIDE = 0x1290,
    VR_CONFIG = 0x1294, VR_SRC_LOW = 0x1298, VR_SRC_HIGH = 0x129c,
    VR_ORIGIN_X = 0x12a0, VR_ORIGIN_Y = 0x12a4, VR_WIN_LOW = 0x12a8,
    VR_WIN_HIGH = 0x12ac, PE_CONFIG = 0x12b0, ROT_ANGLE = 0x12bc,
    CLEAR_VALUE32 = 0x12c0, DST_KEY = 0x12c4, GLOBAL_SRC = 0x12c8,
    GLOBAL_DST = 0x12cc, MULTIPLY = 0x12d0, TRANSPARENCY = 0x12d4,
    PE_CONTROL = 0x12d8, SRC_KEY_HIGH = 0x12dc, DST_KEY_HIGH = 0x12e0,
    VR_CONFIG_EX = 0x12e4, SRC_EX_CONFIG = 0x1300, FILTER = 0x1800,
    H_FILTER = 0x2800, V_FILTER = 0x2a00, PALETTE = 0x3400,
    SRC_ROTATION = 0x1208, DST_ROTATION = 0x1230, DITHER = 0x12e8
};

enum {
    X4R4G4B4, A4R4G4B4, X1R5G5B5, A1R5G5B5, R5G6B5, X8R8G8B8, A8R8G8B8,
    YUY2, UYVY, INDEX8, MONOCHROME, YV12 = 15, A8, NV12, NV16
};

enum {
    CMD_CLEAR, CMD_LINE, CMD_BIT_BLT, CMD_BIT_BLT_REVERSED, CMD_STRETCH_BLT
};

typedef struct {
    uint32_t address, stride;
    unsigned format, swizzle;
    bool tiled;
    uint32_t u_address, u_stride, v_address, v_stride;
    bool bt709, vu;
} Surface;

typedef struct {
    int left, top, right, bottom;
} Rect;

static uint32_t reg(Imx6GcState *s, unsigned address)
{
    return s->state[address / 4];
}

/*
 * Some registers have groups of fields with a mask bit: a write changes the
 * group only when its mask bit is 0.
 */
static const struct {
    uint16_t address;
    struct { uint32_t fields; uint8_t mask_bit; } group[4];
} masked[] = {
    { VR_CONFIG, { { 0x3, 3 } } },
    { PE_CONFIG, { { 0x3, 3 } } },
    { ROT_ANGLE, { { 0x7, 8 }, { 0x38, 9 }, { 0x3000, 15 },
                   { 0x30000, 19 } } },
    { TRANSPARENCY, { { 0x333, 12 }, { 0x3330000, 28 },
                      { 0x20000000, 31 } } },
    { PE_CONTROL, { { 0x1, 3 }, { 0x10, 7 }, { 0x100, 11 } } },
    { VR_CONFIG_EX, { { 0x3, 3 }, { 0xf0, 8 } } },
};

/*
 * The bits of every state that make a difference here, or that make none for
 * the picture. "Checked" are those that end a drawing with a line in the log.
 */
const GcKnown gc2d_known[] = {
    { SRC_ADDRESS, 1, ~0u }, { SRC_STRIDE, 1, 0x3ffff },
    { SRC_ROTATION, 1, 0x1ffff },       /* checked */
    { SRC_CONFIG, 1, 0xff30b1ff },      /* checked; bits 0-5: older chips */
    { SRC_ORIGIN, 1, ~0u },
    { 0x1214, 1, ~0u },                 /* source size: the origin and the */
                                        /* stretch factors say it as well */
    { SRC_COLOR_BG, 2, ~0u }, { STRETCH_X, 2, 0x7fffffff },
    { DST_ADDRESS, 1, ~0u }, { DST_STRIDE, 1, 0x3ffff },
    { DST_ROTATION, 1, 0x1ffff },       /* checked */
    { DST_CONFIG, 1, 0x0433f11f },      /* checked */
    { 0x1238, 1, ~0u }, { PAT_CONFIG, 1, 0x007700df },  /* checked */
    { PAT_LOW, 4, ~0u }, { PAT_BG, 2, ~0u }, { ROP, 1, 0x30ffff },
    { CLIP_TL, 2, 0x7fff7fff },
    { 0x1268, 1, ~0u }, { 0x1270, 2, ~0u },     /* clear, in older chips */
    { CONFIG, 1, 0x31 },                /* checked */
    { SRC_FRACTION, 1, ~0u },
    { ALPHA_CONTROL, 1, 0xffff0001 },   /* bits 16-31: older chips */
    { ALPHA_MODES, 1, 0xff113311 },
    { U_ADDRESS, 1, ~0u }, { U_STRIDE, 1, 0x3ffff },
    { V_ADDRESS, 1, ~0u }, { V_STRIDE, 1, 0x3ffff },
    { VR_CONFIG, 1, 0xb }, { VR_SRC_LOW, 6, ~0u },
    { PE_CONFIG, 1, 0xb },              /* when to read the destination */
    { 0x12b4, 2, 0xffff },              /* for rotation */
    { ROT_ANGLE, 1, ~0u },              /* checked; the driver writes ones */
                                        /* to the bits without a meaning */
    { CLEAR_VALUE32, 4, ~0u }, { MULTIPLY, 1, 0x00100311 },
    { TRANSPARENCY, 1, 0x90001333 },    /* checked */
    { PE_CONTROL, 1, ~0u },             /* the same; bit 8, conversion to */
                                        /* RGB, is for YUV destinations */
    { SRC_KEY_HIGH, 2, ~0u },
    { VR_CONFIG_EX, 1, 0x1fb },         /* checked */
    { DITHER, 2, ~0u },                 /* checked */
    { 0x12f0, 4, ~0u },                 /* the order of the pixels */
    { SRC_EX_CONFIG, 1, 0x109 },        /* checked */
    { 0x1304, 1, ~0u }, { 0x1308, 1, 0x70707 },     /* only for these */
    { FILTER, 77, ~0u }, { H_FILTER, 77, ~0u }, { V_FILTER, 77, ~0u },
    { PALETTE, 256, ~0u },
    { 0x3818, 1, ~0u },                 /* samples per pixel, for 3D */
    { }
};

/* ---- pixels, always as ARGB 8888 in between ---- */

static unsigned bytes_per_pixel(unsigned format)
{
    switch (format) {
    case X8R8G8B8:
    case A8R8G8B8:
        return 4;
    case INDEX8:
    case A8:
    case YV12:
    case NV12:
    case NV16:
        return 1;
    default:
        return 2;
    }
}

/* change between the order of the surface and ARGB */
static uint32_t swizzle(uint32_t c, unsigned mode, bool store)
{
    switch (mode) {
    case 1:                             /* RGBA */
        return store ? rol32(c, 8) : ror32(c, 8);
    case 2:                             /* ABGR */
        return (c & 0xff00ff00) | (c >> 16 & 0xff) | (c & 0xff) << 16;
    case 3:                             /* BGRA */
        return bswap32(c);
    default:
        return c;
    }
}

static uint32_t widen(uint32_t v, unsigned bits)
{
    v <<= 8 - bits;
    return v | v >> bits | (bits == 1 ? (v >> 7) * 0x7f : 0);
}

static uint32_t unpack(Imx6GcState *s, const Surface *f, uint32_t v)
{
    uint32_t c;

    switch (f->format) {
    case X4R4G4B4:
    case A4R4G4B4:
        c = widen(v >> 12 & 15, 4) << 24 | widen(v >> 8 & 15, 4) << 16 |
            widen(v >> 4 & 15, 4) << 8 | widen(v & 15, 4);
        break;
    case X1R5G5B5:
    case A1R5G5B5:
        c = widen(v >> 15 & 1, 1) << 24 | widen(v >> 10 & 31, 5) << 16 |
            widen(v >> 5 & 31, 5) << 8 | widen(v & 31, 5);
        break;
    case R5G6B5:
        c = 0xff000000 | widen(v >> 11 & 31, 5) << 16 |
            widen(v >> 5 & 63, 6) << 8 | widen(v & 31, 5);
        break;
    case A8:
        return v << 24;
    case INDEX8:
        return reg(s, PALETTE + (v & 0xff) * 4);
    default:
        c = v;
    }
    c = swizzle(c, f->swizzle, false);
    if (f->format == X4R4G4B4 || f->format == X1R5G5B5 ||
        f->format == X8R8G8B8) {
        c |= 0xff000000;
    }
    return c;
}

static uint32_t pack(const Surface *f, uint32_t c)
{
    if (f->format == A8) {
        return c >> 24;
    }
    c = swizzle(c, f->swizzle, true);
    switch (f->format) {
    case X4R4G4B4:
    case A4R4G4B4:
        return (c >> 28 & 15) << 12 | (c >> 20 & 15) << 8 |
               (c >> 12 & 15) << 4 | (c >> 4 & 15);
    case X1R5G5B5:
    case A1R5G5B5:
        return (c >> 31) << 15 | (c >> 19 & 31) << 10 | (c >> 11 & 31) << 5 |
               (c >> 3 & 31);
    case R5G6B5:
        return (c >> 19 & 31) << 11 | (c >> 10 & 63) << 5 | (c >> 3 & 31);
    default:
        return c;
    }
}

/* The formulas and limits are those of the GC320 manual */
static uint32_t yuv(const Surface *f, int y, int u, int v)
{
    int a = 298 * (MAX(16, MIN(235, y)) - 16) + 128, r, g, b;

    u = MAX(16, MIN(240, u)) - 128;
    v = MAX(16, MIN(240, v)) - 128;
    if (f->bt709) {
        r = a + 461 * v;
        g = a - 55 * u - 137 * v;
        b = a + 543 * u;
    } else {
        r = a + 410 * v;
        g = a - 101 * u - 209 * v;
        b = a + 519 * u;
    }
    r = MAX(0, MIN(255, r >> 8));
    g = MAX(0, MIN(255, g >> 8));
    b = MAX(0, MIN(255, b >> 8));
    return 0xff000000 | r << 16 | g << 8 | b;
}

/* The largest co-ordinate; more than that in a register is no picture */
#define MAX_COORD   0xffff

/* Raw bytes of pixels X.. of line Y, between memory and a line */
static bool line_bytes(Imx6GcState *s, const Surface *f, int x, int y, int n,
                       uint8_t *line, bool write)
{
    unsigned bpp = bytes_per_pixel(f->format);

    if (!f->tiled) {
        uint32_t at = f->address + y * f->stride + x * bpp;

        return write ? gc_write(s, at, line, n * bpp)
                     : gc_read(s, at, line, n * bpp);
    }
    while (n > 0) {
        int part = MIN(n, 4 - x % 4);
        uint32_t at = f->address + y / 4 * 4 * f->stride + x / 4 * 16 * bpp +
                      (y % 4 * 4 + x % 4) * bpp;

        if (!(write ? gc_write(s, at, line, part * bpp)
                    : gc_read(s, at, line, part * bpp))) {
            return false;
        }
        line += part * bpp;
        x += part;
        n -= part;
    }
    return true;
}

static bool load_line(Imx6GcState *s, const Surface *f, int x, int y, int n,
                      uint32_t *out)
{
    unsigned bpp = bytes_per_pixel(f->format);
    g_autofree uint8_t *raw = g_malloc((n + 4) * 4);
    g_autofree uint8_t *cu = NULL, *cv = NULL;
    int x0 = x & ~1, pairs = (x + n + 1) / 2 - x / 2;

    if (x < 0 || y < 0) {
        return false;
    }
    switch (f->format) {
    case YUY2:
    case UYVY:
        if (!line_bytes(s, f, x0, y, pairs * 2, raw, false)) {
            return false;
        }
        for (int i = 0; i < n; i++) {
            const uint8_t *p = raw + (x + i - x0) / 2 * 4;
            bool uyvy = f->format == UYVY;
            uint8_t luma = p[(x + i) % 2 * 2 + uyvy];
            uint8_t u = p[uyvy ? 0 : 1], v = p[uyvy ? 2 : 3];

            out[i] = f->vu ? yuv(f, luma, v, u) : yuv(f, luma, u, v);
        }
        return true;
    case YV12:
    case NV12:
    case NV16: {
        int cy = f->format == NV16 ? y : y / 2;

        cu = g_malloc(pairs * 2);
        cv = g_malloc(pairs * 2);
        if (!line_bytes(s, f, x, y, n, raw, false)) {
            return false;
        }
        if (f->format == YV12) {
            if (!gc_read(s, f->u_address + cy * f->u_stride + x / 2, cu,
                         pairs) ||
                !gc_read(s, f->v_address + cy * f->v_stride + x / 2, cv,
                         pairs)) {
                return false;
            }
        } else if (!gc_read(s, f->u_address + cy * f->u_stride + x0, cu,
                            pairs * 2)) {
            return false;
        }
        for (int i = 0; i < n; i++) {
            int c = (x + i) / 2 - x / 2;
            uint8_t u = f->format == YV12 ? cu[c] : cu[c * 2];
            uint8_t v = f->format == YV12 ? cv[c] : cu[c * 2 + 1];

            out[i] = f->vu ? yuv(f, raw[i], v, u) : yuv(f, raw[i], u, v);
        }
        return true;
    }
    }
    if (!line_bytes(s, f, x, y, n, raw, false)) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        uint32_t v = bpp == 4 ? ldl_le_p(raw + i * 4) :
                     bpp == 2 ? lduw_le_p(raw + i * 2) : raw[i];

        out[i] = unpack(s, f, v);
    }
    return true;
}

static bool store_line(Imx6GcState *s, const Surface *f, int x, int y, int n,
                       const uint32_t *in)
{
    unsigned bpp = bytes_per_pixel(f->format);
    g_autofree uint8_t *raw = g_malloc(n * 4);

    for (int i = 0; i < n; i++) {
        uint32_t v = pack(f, in[i]);

        if (bpp == 4) {
            stl_le_p(raw + i * 4, v);
        } else if (bpp == 2) {
            stw_le_p(raw + i * 2, v);
        } else {
            raw[i] = v;
        }
    }
    return line_bytes(s, f, x, y, n, raw, true);
}

/* ---- mixing ---- */

static uint32_t scale(uint32_t c, const uint8_t factor[4])
{
    uint32_t r = 0;

    for (int i = 0; i < 4; i++) {
        uint32_t v = (c >> (i * 8) & 0xff) * factor[i] + 127;

        r |= (v / 255) << (i * 8);
    }
    return r;
}

/* the factor for one operand; alpha and colour belong to the other one */
static void blend_factor(unsigned mode, uint32_t alpha, uint32_t color,
                         uint32_t own_alpha, uint8_t factor[4])
{
    for (int i = 0; i < 4; i++) {
        uint32_t c = color >> (i * 8) & 0xff;

        switch (mode) {
        case 0:
            factor[i] = 0;
            break;
        case 1:
            factor[i] = 255;
            break;
        case 2:
            factor[i] = alpha;
            break;
        case 3:
            factor[i] = 255 - alpha;
            break;
        case 4:
            factor[i] = c;
            break;
        case 5:
            factor[i] = 255 - c;
            break;
        default:                        /* 6, 7: saturated */
            factor[i] = i == 3 ? 255 : MIN(own_alpha, 255 - alpha);
        }
    }
}

static uint32_t operand_alpha(uint32_t color, uint32_t global, bool inverse,
                              unsigned mode)
{
    uint32_t a = color >> 24;

    a = inverse ? 255 - a : a;
    return mode == 1 ? global >> 24 :
           mode == 2 ? (a * (global >> 24) + 127) / 255 : a;
}

static uint32_t premultiply(uint32_t c, uint32_t alpha)
{
    uint8_t f[4] = { alpha, alpha, alpha, 255 };

    return scale(c, f);
}

static uint32_t blend(Imx6GcState *s, uint32_t src, uint32_t dst)
{
    uint32_t modes = reg(s, ALPHA_MODES), mul = reg(s, MULTIPLY), r = 0;
    uint32_t gs = reg(s, GLOBAL_SRC), gd = reg(s, GLOBAL_DST), as, ad;
    uint8_t fs[4], fd[4];

    as = operand_alpha(src, gs, modes & 1, modes >> 8 & 3);
    ad = operand_alpha(dst, gd, modes >> 4 & 1, modes >> 12 & 3);
    if (mul & 1) {
        src = premultiply(src, src >> 24);
    }
    if (mul & 0x10) {
        dst = premultiply(dst, dst >> 24);
    }
    if ((mul >> 8 & 3) == 1) {
        src = premultiply(src, gs >> 24);
    } else if ((mul >> 8 & 3) == 2) {
        uint8_t f[4] = { gs, gs >> 8, gs >> 16, 255 };

        src = scale(src, f);
    }
    src = (src & 0xffffff) | as << 24;
    dst = (dst & 0xffffff) | ad << 24;
    /* bits 27 and 31: take the operand's own alpha instead */
    blend_factor(modes >> 24 & 7, modes >> 27 & 1 ? as : ad, dst, as, fs);
    blend_factor(modes >> 28 & 7, modes >> 31 & 1 ? ad : as, src, ad, fd);
    src = scale(src, fs);
    dst = scale(dst, fd);
    for (int i = 0; i < 32; i += 8) {
        r |= MIN((src >> i & 0xff) + (dst >> i & 0xff), 255) << i;
    }
    if (mul >> 20 & 1) {                /* divide the colour by alpha */
        uint32_t a = r >> 24, d = r & 0xff000000;

        for (int i = 0; a && i < 24; i += 8) {
            d |= MIN((r >> i & 0xff) * 255 / a, 255) << i;
        }
        r = d;
    }
    return r;
}

static uint32_t rop3(uint8_t code, uint32_t dst, uint32_t src, uint32_t pat)
{
    uint32_t r = 0;

    switch (code) {
    case 0xcc:
        return src;
    case 0xaa:
        return dst;
    case 0xf0:
        return pat;
    }
    for (int i = 0; i < 8; i++) {
        if (code >> i & 1) {
            r |= (i & 1 ? dst : ~dst) & (i & 2 ? src : ~src) &
                 (i & 4 ? pat : ~pat);
        }
    }
    return r;
}

static bool in_key(uint32_t c, uint32_t low, uint32_t high)
{
    for (int i = 0; i < 32; i += 8) {
        uint32_t v = c >> i & 0xff;

        if (v < (low >> i & 0xff) || v > (high >> i & 0xff)) {
            return false;
        }
    }
    return true;
}

static uint32_t pattern(Imx6GcState *s, int x, int y)
{
    uint32_t config = reg(s, PAT_CONFIG);
    unsigned bit;

    if (!(config & 0x10)) {
        return reg(s, PAT_FG);
    }
    bit = ((y + (config >> 20 & 7)) & 7) * 8 + ((x + (config >> 16 & 7)) & 7);
    return reg(s, PAT_LOW + bit / 32 * 4) >> (bit % 32) & 1 ? reg(s, PAT_FG)
                                                            : reg(s, PAT_BG);
}

/* ---- drawing ---- */

static void get_surfaces(Imx6GcState *s, Surface *src, Surface *dst)
{
    uint32_t c = reg(s, SRC_CONFIG), d = reg(s, DST_CONFIG);
    uint32_t pe = reg(s, PE_CONTROL);

    *src = (Surface) {
        .address = reg(s, SRC_ADDRESS), .stride = reg(s, SRC_STRIDE) & 0x3ffff,
        .format = c >> 24 & 31, .swizzle = c >> 20 & 3, .tiled = c >> 7 & 1,
        .u_address = reg(s, U_ADDRESS), .u_stride = reg(s, U_STRIDE) & 0x3ffff,
        .v_address = reg(s, V_ADDRESS), .v_stride = reg(s, V_STRIDE) & 0x3ffff,
        .bt709 = pe & 1, .vu = pe >> 4 & 1,
    };
    *dst = (Surface) {
        .address = reg(s, DST_ADDRESS), .stride = reg(s, DST_STRIDE) & 0x3ffff,
        .format = d & 31, .swizzle = d >> 16 & 3, .tiled = d >> 8 & 1,
    };
}

/*
 * Is all modelled that this drawing asks for? What the states say about
 * something that it does not use, a pattern for example, does not matter.
 */
static bool can_draw(Imx6GcState *s, const Surface *src, const Surface *dst,
                     bool use_src, bool use_pattern)
{
    uint32_t c = reg(s, SRC_CONFIG), d = reg(s, DST_CONFIG);
    uint32_t key = reg(s, TRANSPARENCY), pattern = reg(s, PAT_CONFIG);

    if (reg(s, ROT_ANGLE) & 0x3303f || reg(s, CONFIG) & 1 ||
        (reg(s, DST_ROTATION) >> 16 & 1) ||
        (use_src && (reg(s, SRC_ROTATION) >> 16 & 1))) {
        return gc_missing(s, "rotation or mirror, 0x%x 0x%x 0x%x 0x%x",
                          reg(s, ROT_ANGLE), reg(s, CONFIG),
                          reg(s, SRC_ROTATION), reg(s, DST_ROTATION));
    }
    if ((use_src && (reg(s, SRC_EX_CONFIG) & 0x109)) || d >> 26 & 1) {
        return gc_missing(s, "multi, super or minor tiles, 0x%x 0x%x",
                          reg(s, SRC_EX_CONFIG), d);
    }
    if ((use_src && c >> 30) || (d >> 20 & 3)) {
        return gc_missing(s, "byte order, 0x%x 0x%x", c, d);
    }
    if (dst->format > A8R8G8B8 && dst->format != A8) {
        return gc_missing(s, "destination format %u", dst->format);
    }
    if (use_src && ((c & 0x100) || src->format == MONOCHROME)) {
        return gc_missing(s, "source in the command stream, 0x%08x", c);
    }
    if (use_src && src->format > MONOCHROME &&
        (src->format < YV12 || src->format > NV16)) {
        return gc_missing(s, "source format %u", src->format);
    }
    if (use_src && src->tiled && src->format >= YV12 &&
        src->format != A8) {
        return gc_missing(s, "tiled source of format %u", src->format);
    }
    if ((key & 3) == 1 || (key & 0x30) || (key & 0x300) == 0x100) {
        return gc_missing(s, "transparency by a mask or pattern, 0x%x", key);
    }
    if ((key & 3) == 2 && src->format > A8R8G8B8 && src->format != A8) {
        return gc_missing(s, "colour key for source format %u", src->format);
    }
    if (use_pattern && (pattern & 0x10) && (pattern & 15) != MONOCHROME) {
        return gc_missing(s, "colour pattern, 0x%x", pattern);
    }
    if (dst->format < X8R8G8B8 && use_src &&
        (reg(s, DITHER) & reg(s, DITHER + 4)) != 0xffffffff &&
        (reg(s, DITHER) | reg(s, DITHER + 4))) {
        /* it changes the lowest bit of a colour here and there: go on */
        gc_missing(s, "dithering, 0x%08x 0x%08x", reg(s, DITHER),
                   reg(s, DITHER + 4));
    }
    return true;
}

/* What the raster operation looks at, by its code for a visible pixel */
static bool rop_uses(Imx6GcState *s, bool pattern)
{
    uint32_t rop = reg(s, ROP);
    unsigned type = rop >> 20 & 3;
    uint8_t codes[2] = { rop, type == 3 ? rop >> 8 : rop };

    if (type < 2) {                     /* pattern or source, 4 bits */
        return pattern == !type && (rop >> 2 & 3) != (rop & 3);
    }
    for (int i = 0; i < 2; i++) {
        if (pattern ? (codes[i] >> 4) != (codes[i] & 15)
                    : (codes[i] >> 2 & 0x33) != (codes[i] & 0x33)) {
            return true;
        }
    }
    return false;
}

static bool clip(Imx6GcState *s, const Rect *r, Rect *c)
{
    uint32_t tl = reg(s, CLIP_TL), br = reg(s, CLIP_BR);

    c->left = MAX(r->left, (int)(tl & 0x7fff));
    c->top = MAX(r->top, (int)(tl >> 16 & 0x7fff));
    c->right = MIN(r->right, (int)(br & 0x7fff));
    c->bottom = MIN(r->bottom, (int)(br >> 16 & 0x7fff));
    return c->left < c->right && c->top < c->bottom;
}

/*
 * The colour keys are in the format of their surface: the stock driver takes
 * them so from its caller, or packs an ARGB colour into that format first.
 */
static void mix_line(Imx6GcState *s, const Surface *from, const Surface *dst,
                     int x, int y, int n, uint32_t *src)
{
    uint32_t rop = reg(s, ROP), key = reg(s, TRANSPARENCY);
    uint32_t src_low = unpack(s, from, reg(s, SRC_COLOR_BG));
    uint32_t src_high = unpack(s, from, reg(s, SRC_KEY_HIGH));
    uint32_t dst_low = unpack(s, dst, reg(s, DST_KEY));
    uint32_t dst_high = unpack(s, dst, reg(s, DST_KEY_HIGH));
    bool alpha = reg(s, ALPHA_CONTROL) & 1;
    unsigned type = rop >> 20 & 3;
    uint8_t fg = rop, bg = type == 3 ? rop >> 8 : rop;
    g_autofree uint32_t *old = NULL;

    if (type < 2) {                     /* ROP2: pattern or source, 4 bits */
        fg &= 15;
        fg = type ? fg | fg << 4 : (fg & 3) * 5 | (fg >> 2 & 3) * 0x50;
        bg = fg;
    }
    if (alpha || fg != 0xcc || (key & 0x333)) {
        old = g_new(uint32_t, n);
        if (!load_line(s, dst, x, y, n, old)) {
            return;
        }
        for (int i = 0; i < n; i++) {
            bool hidden = false;
            uint32_t c;

            if ((key & 3) == 2) {
                hidden |= in_key(src[i], src_low, src_high);
            }
            if ((key >> 8 & 3) == 2) {
                hidden |= !in_key(old[i], dst_low, dst_high);
            }
            c = rop3(hidden ? bg : fg, old[i], src[i], pattern(s, x + i, y));
            src[i] = alpha && !hidden ? blend(s, c, old[i]) : c;
        }
    }
    store_line(s, dst, x, y, n, src);
}

static void clear(Imx6GcState *s, const Surface *dst, const Rect *r)
{
    int n = r->right - r->left;
    g_autofree uint32_t *line = g_new(uint32_t, n);

    for (int i = 0; i < n; i++) {
        line[i] = reg(s, CLEAR_VALUE32);
    }
    for (int y = r->top; y < r->bottom; y++) {
        if (!gc_spend(s, 64 + n * (dst->tiled ? 16 : 2)) ||
            !store_line(s, dst, r->left, y, n, line)) {
            return;
        }
    }
}

static void blit(Imx6GcState *s, const Surface *src, const Surface *dst,
                 const Rect *whole, const Rect *r, bool stretch, bool needed)
{
    uint32_t origin = reg(s, SRC_ORIGIN), config = reg(s, SRC_CONFIG);
    uint32_t frac = stretch ? reg(s, SRC_FRACTION) : 0;
    int64_t fx = stretch ? reg(s, STRETCH_X) : 0x10000;
    int64_t fy = stretch ? reg(s, STRETCH_Y) : 0x10000;
    int n = r->right - r->left;
    /* relative: counted from the place in the destination */
    int from_x = config & 0x40 ? 0 : whole->left;
    int from_y = config & 0x40 ? 0 : whole->top;
    int64_t x0 = ((int64_t)(int16_t)origin << 16) + (frac & 0xffff) +
                 (r->left - from_x) * fx;
    int64_t y0 = ((int64_t)(int16_t)(origin >> 16) << 16) + (frac >> 16) +
                 (r->top - from_y) * fy;
    int64_t first = x0 >> 16, last = (x0 + (n - 1) * fx) >> 16;
    g_autofree uint32_t *in = NULL;
    g_autofree uint32_t *line = g_new(uint32_t, n);

    if (needed) {
        if (first < 0 || last > MAX_COORD) {
            qemu_log_mask(LOG_GUEST_ERROR, "gc2d: source from %" PRId64
                          " to %" PRId64 "\n", first, last);
            return;
        }
        in = g_new(uint32_t, last - first + 1);
    }
    for (int y = r->top; y < r->bottom; y++) {
        int64_t sy = (y0 + (y - r->top) * fy) >> 16;

        if (!gc_spend(s, 64 + n * (dst->tiled ? 32 : 16) +
                      (needed ? last - first : 0) * (src->tiled ? 20 : 4))) {
            return;
        }
        if (!needed) {
            memset(line, 0, n * 4);
        } else if (sy < 0 || sy > MAX_COORD ||
                   !load_line(s, src, first, sy, last - first + 1, in)) {
            return;
        } else {
            for (int i = 0; i < n; i++) {
                line[i] = in[((x0 + i * fx) >> 16) - first];
            }
        }
        mix_line(s, src, dst, r->left, y, n, line);
    }
}

void gc2d_draw(Imx6GcState *s, const uint32_t *rects, unsigned nrects,
               const uint32_t *data, unsigned ndata)
{
    unsigned command = reg(s, DST_CONFIG) >> 12 & 15;
    bool blits = command != CMD_CLEAR;
    bool use_src = blits && (rop_uses(s, false) ||
                             (reg(s, TRANSPARENCY) & 3) == 2);
    Surface src, dst;

    get_surfaces(s, &src, &dst);
    if (command == CMD_LINE || command > CMD_STRETCH_BLT) {
        gc_missing(s, "command %u", command);
        return;
    }
    if (ndata) {
        gc_missing(s, "source in the command stream");
        return;
    }
    if (!can_draw(s, &src, &dst, use_src, blits && rop_uses(s, true))) {
        return;
    }
    for (unsigned i = 0; i < nrects; i++) {
        Rect r = {
            (int16_t)rects[i * 2], (int16_t)(rects[i * 2] >> 16),
            (int16_t)rects[i * 2 + 1], (int16_t)(rects[i * 2 + 1] >> 16),
        }, c;

        if (!gc_spend(s, 64)) {
            return;
        }
        if (!clip(s, &r, &c)) {
            continue;
        }
        if (command == CMD_CLEAR) {
            clear(s, &dst, &c);
        } else {
            blit(s, &src, &dst, &r, &c, command == CMD_STRETCH_BLT,
                 use_src);
        }
    }
}

/* ---- filter blits: 9 taps, 32 positions between two pixels ---- */

static int coefficient(Imx6GcState *s, unsigned table, unsigned pos,
                       unsigned tap)
{
    /* the table has positions 0 to 16, the others are its mirror image */
    unsigned i = pos <= 16 ? pos * 9 + tap : (32 - pos) * 9 + 8 - tap;

    return (int16_t)(reg(s, table + i / 2 * 4) >> (i % 2 * 16));
}

static uint32_t filter(Imx6GcState *s, unsigned table, unsigned pos,
                       const uint32_t *const px[9])
{
    int sum[4] = { 0x2000, 0x2000, 0x2000, 0x2000 };
    uint32_t r = 0;

    for (unsigned t = 0; t < 9; t++) {
        int k = coefficient(s, table, pos, t);

        for (int i = 0; k && i < 4; i++) {
            sum[i] += k * (int)(*px[t] >> (i * 8) & 0xff);
        }
    }
    for (int i = 0; i < 4; i++) {
        r |= (uint32_t)MAX(0, MIN(255, sum[i] >> 14)) << (i * 8);
    }
    return r;
}

/*
 * What a filter blit does besides filtering. It blends, says the manual of the
 * GC320; it does not say what a key is compared with, the pixels before or
 * after the filter. The stock driver sets no key and always the same raster
 * operation. The clip rectangle: "N/A" in one table of the manual, "supported"
 * in its summary, "always on (except with filter blits)" in rnndb. The driver
 * does not set it for a filter blit, so what is there is from another drawing.
 */
static bool can_filter(Imx6GcState *s, const Rect *win)
{
    uint32_t rop = reg(s, ROP), key = reg(s, TRANSPARENCY);
    unsigned type = rop >> 20 & 3;
    Rect c;

    if (key & 0x333) {
        return gc_missing(s, "filter blit with transparency, 0x%x", key);
    }
    if (type == 0 || (type == 1 ? (rop & 15) != 0xc : (rop & 0xff) != 0xcc)) {
        return gc_missing(s, "filter blit with raster operation 0x%x", rop);
    }
    if (!clip(s, win, &c) || c.left != win->left || c.top != win->top ||
        c.right != win->right || c.bottom != win->bottom) {
        gc_missing(s, "clipping of a filter blit, drawn as a whole");
    }
    return true;
}

static void filter_blit(Imx6GcState *s, unsigned mode)
{
    uint32_t lo = reg(s, VR_SRC_LOW), hi = reg(s, VR_SRC_HIGH);
    uint32_t wl = reg(s, VR_WIN_LOW), wh = reg(s, VR_WIN_HIGH);
    Rect img = { (int16_t)lo, (int16_t)(lo >> 16), (int16_t)hi,
                 (int16_t)(hi >> 16) };
    Rect win = { (int16_t)wl, (int16_t)(wl >> 16), (int16_t)wh,
                 (int16_t)(wh >> 16) };
    int64_t ox = (int32_t)reg(s, VR_ORIGIN_X), oy = (int32_t)reg(s, VR_ORIGIN_Y);
    bool hor = mode != 1, ver = mode != 0;
    int64_t fx = hor ? reg(s, STRETCH_X) : 0x10000;
    int64_t fy = ver ? reg(s, STRETCH_Y) : 0x10000;
    unsigned htab = mode == 2 ? H_FILTER : FILTER;
    unsigned vtab = mode == 2 ? V_FILTER : FILTER;
    int w = img.right - img.left, h = img.bottom - img.top;
    int n = win.right - win.left;
    g_autofree uint32_t *in = NULL, *line = NULL;
    Surface src, dst;

    get_surfaces(s, &src, &dst);
    if (!can_draw(s, &src, &dst, true, false)) {
        return;
    }
    if ((reg(s, VR_CONFIG_EX) & 0xf0) && (reg(s, VR_CONFIG_EX) & 0xf0) != 0x90) {
        gc_missing(s, "filter with %u taps", reg(s, VR_CONFIG_EX) >> 4 & 15);
        return;
    }
    if (w <= 0 || h <= 0 || n <= 0 || w > 8192 || h > 8192) {
        qemu_log_mask(LOG_GUEST_ERROR, "gc2d: filter blit of %dx%d\n", w, h);
        return;
    }
    if (win.left < 0 || win.top < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "gc2d: filter blit to %d,%d\n",
                      win.left, win.top);
        return;
    }
    if (!can_filter(s, &win)) {
        return;
    }
    in = g_try_new0(uint32_t, (size_t)w * h);
    line = g_new(uint32_t, n);
    if (!in) {
        return;
    }
    for (int y = 0; y < h; y++) {
        if (!gc_spend(s, 64 + w * (src.tiled ? 20 : 4)) ||
            !load_line(s, &src, img.left, img.top + y, w, in + y * w)) {
            return;
        }
    }
    for (int y = win.top; y < win.bottom; y++) {
        int64_t sy = oy + (y - win.top) * fy;

        for (int i = 0; i < n; i++) {
            int64_t sx = ox + i * fx;
            uint32_t column[9];
            const uint32_t *px[9];

            if (i % 32 == 0 && !gc_spend(s, hor && ver ? 32 * 400 : 32 * 60)) {
                return;
            }
            for (int t = 0; t < 9; t++) {
                int64_t row = (sy >> 16) + (ver ? t - 4 : 0) - img.top;

                if (!ver && t) {
                    break;
                }
                row = MAX(0, MIN(h - 1, row));
                for (int k = 0; k < 9; k++) {
                    int64_t col = (sx >> 16) + (hor ? k - 4 : 0) - img.left;

                    px[k] = &in[row * w + MAX(0, MIN(w - 1, col))];
                }
                column[t] = hor ? filter(s, htab, sx >> 11 & 31, px) : *px[0];
            }
            if (ver) {
                for (int t = 0; t < 9; t++) {
                    px[t] = &column[t];
                }
                line[i] = filter(s, vtab, sy >> 11 & 31, px);
            } else {
                line[i] = column[0];
            }
        }
        mix_line(s, &src, &dst, win.left, y, n, line);
    }
}

void gc2d_write_state(Imx6GcState *s, unsigned state, uint32_t value)
{
    unsigned address = state * 4;
    uint32_t old = s->state[state];

    s->state[state] = value;
    for (int i = 0; i < ARRAY_SIZE(masked); i++) {
        if (masked[i].address != address) {
            continue;
        }
        for (int g = 0; g < 4 && masked[i].group[g].fields; g++) {
            uint32_t fields = masked[i].group[g].fields;

            if (value >> masked[i].group[g].mask_bit & 1) {
                s->state[state] = (s->state[state] & ~fields) | (old & fields);
            }
        }
    }
    if (address == VR_CONFIG && !(value & 8)) {
        filter_blit(s, value & 3);
    }
}
