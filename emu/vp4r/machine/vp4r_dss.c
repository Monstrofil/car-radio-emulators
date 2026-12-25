/*
 * TI DRA74x display controller (DISPC): four overlay pipelines composed into a
 * QEMU console, and the vsync interrupt. Scaling is bilinear; color
 * keys, gamma tables, writeback and interlacing are not modelled.
 * Register layout: Linux drivers/gpu/drm/omapdrm/dss/dispc.h and dispc.c.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "qom/object.h"
#include "ui/console.h"
#include "vp4r_dss.h"
#include "migration/vmstate.h"

#define DISPC_SIZE            0x1000
#define DISPC_SYSSTATUS       0x014
#define DISPC_IRQSTATUS       0x018
#define DISPC_IRQENABLE       0x01c
#define DISPC_CONTROL         0x040
#define DISPC_GLOBAL_ALPHA    0x074
#define DISPC_CONTROL2        0x238
#define DISPC_CONTROL3        0x848

#define CONTROL_ENABLE        (1u << 0)
#define CONTROL_DIGIT_ENABLE  (1u << 1)
#define CONTROL_GO            (1u << 5)
#define CONTROL_DIGIT_GO      (1u << 6)

#define IRQ_FRAMEDONE         (1u << 0)
#define IRQ_VSYNC             (1u << 1)
#define IRQ_EVSYNC            (3u << 2)
#define IRQ_VSYNC2            (1u << 18)
#define IRQ_FRAMEDONE2        (1u << 22)
#define IRQ_FRAMEDONETV       (1u << 24)
#define IRQ_VSYNC3            (1u << 28)
#define IRQ_FRAMEDONE3        (1u << 30)

#define ATTR_ENABLE           (1u << 0)
#define ATTR_SCALE            (3u << 5)     /* across, down */
#define ATTR_FULL_RANGE       (1u << 11)
#define ATTR_PREMULT          (1u << 28)

#define FRAME_NS              (NANOSECONDS_PER_SECOND / 60)
#define MAX_WIDTH             2048
#define MAX_PIXEL_STEP        64
#define SLOW_DRAW_NS          (50 * SCALE_MS)
#define MAX_HEIGHT            2048

/* Output managers in the order the console prefers them */
static const struct {
    const char *name;
    uint32_t control, enable, go, size, vsync, framedone;
    uint8_t chout, chout2;              /* routing bits of a pipeline */
} managers[] = {
    { "LCD3", DISPC_CONTROL3, CONTROL_ENABLE, CONTROL_GO, 0x834,
      IRQ_VSYNC3, IRQ_FRAMEDONE3, 0, 2 },
    { "LCD1", DISPC_CONTROL, CONTROL_ENABLE, CONTROL_GO, 0x07c,
      IRQ_VSYNC, IRQ_FRAMEDONE, 0, 0 },
    { "LCD2", DISPC_CONTROL2, CONTROL_ENABLE, CONTROL_GO, 0x3cc,
      IRQ_VSYNC2, IRQ_FRAMEDONE2, 0, 1 },
    { "TV", DISPC_CONTROL, CONTROL_DIGIT_ENABLE, CONTROL_DIGIT_GO, 0x078,
      IRQ_EVSYNC, IRQ_FRAMEDONETV, 1, 0 },
};

/* Pipelines: GFX, VID1, VID2, VID3 (register offsets within DISPC) */
static const struct {
    uint32_t ba0, position, size, attributes, row_inc, pixel_inc, picture;
} pipes[] = {
    { 0x080, 0x088, 0x08c, 0x0a0, 0x0ac, 0x0b0, 0 },
    { 0x0bc, 0x0c4, 0x0c8, 0x0cc, 0x0d8, 0x0dc, 0x0e4 },
    { 0x14c, 0x154, 0x158, 0x15c, 0x168, 0x16c, 0x174 },
    { 0x308, 0x39c, 0x3a8, 0x370, 0x3a4, 0x398, 0x394 },
};
/* NV12 chroma base address; GFX has none */
static const uint32_t ba0_uv[] = { 0, 0x600, 0x608, 0x610 };
/* The first of five registers for the conversion from YUV to RGB */
static const uint32_t conversions[] = { 0, 0x130, 0x1c0, 0x374 };

enum pixel_format {
    FMT_NONE, FMT_NV12, FMT_XRGB4444, FMT_RGBA4444, FMT_RGBX4444,
    FMT_ARGB4444, FMT_RGB565, FMT_ARGB1555, FMT_XRGB8888, FMT_RGB888,
    FMT_YUYV, FMT_UYVY, FMT_ARGB8888, FMT_RGBA8888, FMT_RGBX8888,
    FMT_XRGB1555,
};

/* ATTRIBUTES[4:1], for the video pipelines and for GFX */
static const uint8_t video_formats[16] = {
    FMT_NV12, FMT_XRGB4444, FMT_RGBA4444, FMT_NONE,
    FMT_RGBX4444, FMT_ARGB4444, FMT_RGB565, FMT_ARGB1555,
    FMT_XRGB8888, FMT_RGB888, FMT_YUYV, FMT_UYVY,
    FMT_ARGB8888, FMT_RGBA8888, FMT_RGBX8888, FMT_XRGB1555,
};
static const uint8_t gfx_formats[16] = {
    FMT_NONE, FMT_NONE, FMT_NONE, FMT_NONE,
    FMT_RGBX4444, FMT_ARGB4444, FMT_RGB565, FMT_ARGB1555,
    FMT_XRGB8888, FMT_RGB888, FMT_XRGB4444, FMT_RGBA4444,
    FMT_ARGB8888, FMT_RGBA8888, FMT_RGBX8888, FMT_XRGB1555,
};

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rDispcState, VP4R_DISPC)

struct Vp4rDispcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *vsync;
    QemuConsole *console;
    uint32_t regs[DISPC_SIZE / 4];
    uint32_t logged[8];                 /* last logged pipeline setup */
    int64_t next_draw;                  /* host time, after a slow picture */
    bool show_all;                      /* also what has not changed */
};

#define REG(s, off) ((s)->regs[(off) / 4])
#define COPY(regs, off) ((regs)[(off) / 4])

static void dispc_update_irq(Vp4rDispcState *s)
{
    qemu_set_irq(s->irq, !!(REG(s, DISPC_IRQSTATUS) & REG(s, DISPC_IRQENABLE)));
}

static bool dispc_enabled(Vp4rDispcState *s, int m)
{
    return REG(s, managers[m].control) & managers[m].enable;
}

static void dispc_vsync(void *opaque)
{
    Vp4rDispcState *s = opaque;
    bool running = false;

    for (int m = 0; m < ARRAY_SIZE(managers); m++) {
        if (dispc_enabled(s, m)) {
            REG(s, managers[m].control) &= ~managers[m].go;
            REG(s, DISPC_IRQSTATUS) |= managers[m].vsync;
            running = true;
        }
    }
    dispc_update_irq(s);
    if (running) {
        timer_mod(s->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FRAME_NS);
    }
}

static uint64_t dispc_read(void *opaque, hwaddr offset, unsigned size)
{
    Vp4rDispcState *s = opaque;

    return REG(s, offset);
}

static void dispc_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Vp4rDispcState *s = opaque;
    uint32_t old = REG(s, offset);

    switch (offset) {
    case DISPC_IRQSTATUS:
        REG(s, offset) &= ~value;
        dispc_update_irq(s);
        return;
    case DISPC_SYSSTATUS:
        return;
    }
    REG(s, offset) = value;
    for (int m = 0; m < ARRAY_SIZE(managers); m++) {
        if (offset != managers[m].control) {
            continue;
        }
        if ((old & ~value) & managers[m].enable) {
            REG(s, DISPC_IRQSTATUS) |= managers[m].framedone;
        }
        if ((value & ~old) & managers[m].enable) {
            qemu_log_mask(LOG_UNIMP, "dispc: %s enabled, %ux%u\n",
                          managers[m].name,
                          (REG(s, managers[m].size) & 0x7ff) + 1,
                          ((REG(s, managers[m].size) >> 16) & 0x7ff) + 1);
            if (!timer_pending(s->vsync)) {
                timer_mod(s->vsync,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FRAME_NS);
            }
        }
    }
    dispc_update_irq(s);
}

static const MemoryRegionOps dispc_ops = {
    .read = dispc_read,
    .write = dispc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static unsigned format_bytes(enum pixel_format f)
{
    switch (f) {
    case FMT_NV12:
        return 1;
    case FMT_RGB888:
        return 3;
    case FMT_XRGB8888:
    case FMT_ARGB8888:
    case FMT_RGBA8888:
    case FMT_RGBX8888:
        return 4;
    default:
        return 2;
    }
}

static uint32_t argb(unsigned a, unsigned r, unsigned g, unsigned b)
{
    return a << 24 | r << 16 | g << 8 | b;
}

/* Factors of 1/256, in the order Y, Cb, Cr for each of red, green and blue */
typedef struct Conversion {
    int factor[3][3], black;
} Conversion;

/*
 * The registers, as the OMAP display drivers name their fields: RCR RY, GY RCB,
 * GCB GCR, BCR BY, BCB, each with 11 bits, two to a register.
 */
static void get_conversion(const uint32_t *regs, int n, Conversion *c)
{
    static const uint8_t place[9][2] = {    /* red, green, blue; Y, Cb, Cr */
        { 0, 0 }, { 1, 0 }, { 0, 16 }, { 1, 16 }, { 2, 16 }, { 2, 0 },
        { 3, 0 }, { 4, 0 }, { 3, 16 },
    };

    for (int i = 0; i < 9; i++) {
        c->factor[i / 3][i % 3] = !n ? 0 :
            sextract32(COPY(regs, conversions[n] + place[i][0] * 4), place[i][1],
                      11);
    }
    c->black = COPY(regs, pipes[n].attributes) & ATTR_FULL_RANGE ? 0 : 16;
}

static uint32_t yuv(const Conversion *c, int y, int u, int v)
{
    int out[3];

    for (int i = 0; i < 3; i++) {
        out[i] = (c->factor[i][0] * (y - c->black) + c->factor[i][1] * (u - 128) +
                  c->factor[i][2] * (v - 128) + 128) >> 8;
        out[i] = CLAMP(out[i], 0, 255);
    }
    return argb(255, out[0], out[1], out[2]);
}

/* One source pixel as ARGB8888. Inline: with a known format its loop is short */
static inline QEMU_ALWAYS_INLINE uint32_t decode(enum pixel_format f, const Conversion *c,
                       const uint8_t *line, const uint8_t *chroma, unsigned x)
{
    const uint8_t *p = line + x * format_bytes(f);
    uint32_t v;

    switch (f) {
    case FMT_NV12:
        return yuv(c, line[x], chroma[x & ~1u], chroma[x | 1]);
    case FMT_YUYV:
        p = line + (x & ~1u) * 2;
        return yuv(c, p[(x & 1) * 2], p[1], p[3]);
    case FMT_UYVY:
        p = line + (x & ~1u) * 2;
        return yuv(c, p[(x & 1) * 2 + 1], p[0], p[2]);
    case FMT_RGB888:
        return argb(255, p[2], p[1], p[0]);
    case FMT_ARGB8888:
        return ldl_le_p(p);
    case FMT_XRGB8888:
        return ldl_le_p(p) | 0xff000000;
    case FMT_RGBA8888:
        v = ldl_le_p(p);
        return v >> 8 | v << 24;
    case FMT_RGBX8888:
        return ldl_le_p(p) >> 8 | 0xff000000;
    default:
        break;
    }
    v = lduw_le_p(p);
    switch (f) {
    case FMT_RGB565:
        return argb(255, ((v >> 11) * 527 + 23) / 64,
                    (((v >> 5) & 63) * 259 + 33) / 64,
                    ((v & 31) * 527 + 23) / 64);
    case FMT_ARGB1555:
    case FMT_XRGB1555:
        return argb(f == FMT_XRGB1555 || (v & 0x8000) ? 255 : 0,
                    ((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31,
                    (v & 31) * 255 / 31);
    case FMT_ARGB4444:
    case FMT_XRGB4444:
        return argb(f == FMT_XRGB4444 ? 255 : (v >> 12) * 17,
                    ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17);
    default:                            /* RGBA4444, RGBX4444 */
        return argb(f == FMT_RGBX4444 ? 255 : (v & 15) * 17, (v >> 12) * 17,
                    ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17);
    }
}

static inline void blend(uint32_t *dst, uint32_t src, unsigned global, bool premult)
{
    unsigned a = (src >> 24) * global / 255;
    uint32_t out = 0xff000000;

    if (a == 255) {
        *dst = src | 0xff000000;
        return;
    }
    if (!src) {                         /* nothing to add, all of the old stays */
        *dst |= 0xff000000;
        return;
    }
    for (int shift = 0; shift < 24; shift += 8) {
        unsigned s = (src >> shift) & 0xff, d = (*dst >> shift) & 0xff;
        unsigned c = (premult ? s * global : s * a) / 255 +
                     d * (255 - a) / 255;

        out |= MIN(c, 255) << shift;
    }
    *dst = out;
}

/* Scan-out reads memory; registers of devices are nobody's picture */
static const MemTxAttrs ram_only = { .memory = 1 };

/* A pipeline's source */
typedef struct Source {
    enum pixel_format format;
    Conversion conversion;
    hwaddr base, chroma_base;
    unsigned width, bpp;
    int64_t pixel_step, line_step;
    uint8_t *line, *chroma;
    /* the last two lines that were decoded, and their numbers */
    uint32_t *pixels[2];
    int64_t number[2];
} Source;

static void read_line(Source *src, unsigned y, uint32_t *pixels)
{
    hwaddr addr = src->base + (int64_t)y * src->line_step;
    unsigned bpp = src->bpp;

    if (src->pixel_step == bpp) {
        address_space_read(&address_space_memory, addr, ram_only, src->line,
                           src->width * bpp);
    } else if (src->pixel_step > bpp && src->pixel_step <= MAX_PIXEL_STEP) {
        /* pixels with a gap between them, near enough to be read together */
        address_space_read(&address_space_memory, addr, ram_only, src->line,
                           (src->width - 1) * src->pixel_step + bpp);
        for (unsigned x = 1; x < src->width; x++) {
            memmove(src->line + x * bpp, src->line + x * src->pixel_step, bpp);
        }
    } else {
        for (unsigned x = 0; x < src->width; x++) {
            address_space_read(&address_space_memory, addr + x * src->pixel_step,
                               ram_only, src->line + x * bpp, bpp);
        }
    }
    if (src->format == FMT_NV12) {
        address_space_read(&address_space_memory,
                           src->chroma_base + (int64_t)(y / 2) * src->line_step,
                           ram_only, src->chroma, (src->width + 1) & ~1u);
    }
    switch (src->format) {
#define DECODE_LINE(f)                                                        \
    case f:                                                                   \
        for (unsigned x = 0; x < src->width; x++) {                           \
            pixels[x] = decode(f, &src->conversion, src->line, src->chroma, x); \
        }                                                                     \
        break
    DECODE_LINE(FMT_NV12);
    DECODE_LINE(FMT_RGB565);
    DECODE_LINE(FMT_XRGB8888);
    DECODE_LINE(FMT_ARGB8888);
    DECODE_LINE(FMT_RGBA8888);
    DECODE_LINE(FMT_RGBX8888);
#undef DECODE_LINE
    default:
        for (unsigned x = 0; x < src->width; x++) {
            pixels[x] = decode(src->format, &src->conversion, src->line,
                               src->chroma, x);
        }
    }
}

/* Neighbours are asked for one after the other, so they never share a place */
static const uint32_t *get_line(Source *src, unsigned y)
{
    if (src->number[y & 1] != y) {
        read_line(src, y, src->pixels[y & 1]);
        src->number[y & 1] = y;
    }
    return src->pixels[y & 1];
}

/* part of 256: how much of b */
static uint32_t mix(uint32_t a, uint32_t b, unsigned part)
{
    uint32_t even = 0xff00ff, low, high;

    low = ((a & even) * (256 - part) + (b & even) * part) >> 8 & even;
    high = (a >> 8 & even) * (256 - part) + (b >> 8 & even) * part;
    return low | (high & ~even);
}

/* Where an output pixel's middle lies in the source, in 1/256 pixels */
static unsigned scaled(unsigned at, unsigned in, unsigned out)
{
    int64_t place = ((2 * (int64_t)at + 1) * in * 256 / out - 256) / 2;

    return CLAMP(place, 0, (int64_t)(in - 1) * 256);
}

/* A pipeline that takes part in the picture */
typedef struct Pipe {
    Source src;
    unsigned x0, y0, w, h, src_h, global;
    bool smooth, premult;
} Pipe;

/* False: it shows nothing. "p" is all zero before. */
static bool pipe_open(const uint32_t *regs, int n, int m, Pipe *p)
{
    uint32_t attr = COPY(regs, pipes[n].attributes);
    uint32_t pos, out, in;
    Source *src = &p->src;

    if (!(attr & ATTR_ENABLE) ||
        ((attr >> (n ? 16 : 8)) & 1) != managers[m].chout ||
        attr >> 30 != managers[m].chout2) {
        return false;
    }
    src->format = (n ? video_formats : gfx_formats)[(attr >> 1) & 15];
    if (src->format == FMT_NONE) {
        return false;
    }
    pos = COPY(regs, pipes[n].position);
    out = COPY(regs, pipes[n].size);
    in = n ? COPY(regs, pipes[n].picture) : out;
    p->x0 = pos & 0x7ff;
    p->y0 = (pos >> 16) & 0x7ff;
    p->w = (out & 0x7ff) + 1;
    p->h = ((out >> 16) & 0x7ff) + 1;
    src->width = (in & 0x7ff) + 1;
    p->src_h = ((in >> 16) & 0x7ff) + 1;
    p->global = (COPY(regs, DISPC_GLOBAL_ALPHA) >> (n * 8)) & 0xff;
    p->premult = attr & ATTR_PREMULT;
    p->smooth = n && (attr & ATTR_SCALE) &&
                (src->width != p->w || p->src_h != p->h);
    get_conversion(regs, n, &src->conversion);
    src->base = COPY(regs, pipes[n].ba0);
    src->chroma_base = COPY(regs, ba0_uv[n]);
    src->bpp = format_bytes(src->format);
    src->pixel_step = src->bpp + (int32_t)COPY(regs, pipes[n].pixel_inc) - 1;
    src->line_step = src->width * src->pixel_step +
                     (int32_t)COPY(regs, pipes[n].row_inc) - 1;
    src->line = g_malloc0(MAX_WIDTH * MAX_PIXEL_STEP);
    src->chroma = g_malloc0(MAX_WIDTH * 2);
    src->pixels[0] = g_new(uint32_t, 2 * MAX_WIDTH);
    src->pixels[1] = src->pixels[0] + MAX_WIDTH;
    src->number[0] = src->number[1] = -1;
    return true;
}

static void pipe_close(Pipe *p)
{
    g_free(p->src.line);
    g_free(p->src.chroma);
    g_free(p->src.pixels[0]);
}

/*
 * A pipeline's part of line y of the picture. One that scales takes the mean of
 * the two nearest pixels and lines, by distance. The chip has a filter of up to 5
 * lines and 8 pixels instead, whose coefficients the driver loads; they are not
 * looked at.
 */
static void pipe_line(Pipe *p, unsigned y, uint32_t *row, unsigned width)
{
    Source *src = &p->src;
    uint32_t *to = row + p->x0;
    const uint32_t *a, *b;
    unsigned w, at;

    if (y < p->y0 || y - p->y0 >= p->h || p->x0 >= width) {
        return;
    }
    y -= p->y0;
    w = MIN(p->w, width - p->x0);
    if (!p->smooth) {
        a = get_line(src, y * p->src_h / p->h);
        if (src->width == p->w) {
            for (unsigned x = 0; x < w; x++) {
                blend(&to[x], a[x], p->global, p->premult);
            }
            return;
        }
        for (unsigned x = 0; x < w; x++) {
            blend(&to[x], a[x * src->width / p->w], p->global, p->premult);
        }
        return;
    }
    at = scaled(y, p->src_h, p->h);
    a = get_line(src, at >> 8);
    b = at & 255 ? get_line(src, (at >> 8) + 1) : a;
    for (unsigned x = 0; x < w; x++) {
        unsigned ax = scaled(x, src->width, p->w), i = ax >> 8;
        uint32_t pixel = mix(a[i], b[i], at & 255);

        if (ax & 255) {
            pixel = mix(pixel, mix(a[i + 1], b[i + 1], at & 255), ax & 255);
        }
        blend(&to[x], pixel, p->global, p->premult);
    }
}

/*
 * Compose the picture of manager m and put into "frame" the lines that are not
 * there yet; "first" and "end" say which these are, if there are any.
 */
static void dispc_compose(const uint32_t *regs, int m, uint32_t *frame,
                          unsigned width, unsigned height, unsigned *first,
                          unsigned *end)
{
    g_autofree uint32_t *row = g_new(uint32_t, width);
    Pipe pipe[ARRAY_SIZE(pipes)] = { 0 };
    int count = 0;

    /* ascending z order (ATTRIBUTES[27:26]), lower pipeline first on a tie */
    for (int z = 0; z < 4; z++) {
        for (int n = 0; n < ARRAY_SIZE(pipes); n++) {
            if (((COPY(regs, pipes[n].attributes) >> 26) & 3) == z &&
                pipe_open(regs, n, m, &pipe[count])) {
                count++;
            }
        }
    }
    *first = *end = 0;
    for (unsigned y = 0; y < height; y++, frame += width) {
        for (unsigned x = 0; x < width; x++) {
            row[x] = 0xff000000;
        }
        for (int i = 0; i < count; i++) {
            pipe_line(&pipe[i], y, row, width);
        }
        if (memcmp(frame, row, width * 4)) {
            memcpy(frame, row, width * 4);
            *first = *end ? *first : y;
            *end = y + 1;
        }
    }
    for (int i = 0; i < count; i++) {
        pipe_close(&pipe[i]);
    }
}

static void dispc_log_pipes(Vp4rDispcState *s, int m)
{
    for (int n = 0; n < ARRAY_SIZE(pipes); n++) {
        uint32_t attr = REG(s, pipes[n].attributes);
        uint32_t setup = attr ^ REG(s, pipes[n].size) << 3;

        if (setup != s->logged[n]) {
            s->logged[n] = setup;
            qemu_log_mask(LOG_UNIMP, "dispc: pipe %d attr 0x%08x ba 0x%08x "
                          "pos 0x%08x size 0x%08x picture 0x%08x row_inc %d "
                          "(%s)\n", n, attr, REG(s, pipes[n].ba0),
                          REG(s, pipes[n].position), REG(s, pipes[n].size),
                          n ? REG(s, pipes[n].picture) : 0,
                          (int32_t)REG(s, pipes[n].row_inc), managers[m].name);
        }
    }
}

void vp4r_show(QemuConsole *console, int y, int lines)
{
    static int64_t since, spent;
    static unsigned pictures;
    int64_t start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME), now;

    dpy_gfx_update(console, 0, y, surface_width(qemu_console_surface(console)),
                   lines);
    if (!qemu_console_is_visible(console)) {
        return;                         /* only another device reads it */
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    since = pictures ? since : start;
    spent += now - start;
    if (++pictures == 50) {
        qemu_log_mask(LOG_UNIMP, "display: %u pictures in %.1f s, %.1f ms to "
                      "show one\n", pictures, (now - since) / 1e9,
                      spent / 1e6 / pictures);
        pictures = 0;
        spent = 0;
    }
}

static void dispc_update_display(void *opaque)
{
    Vp4rDispcState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->console);
    int64_t start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    unsigned width, height, first, end;
    g_autofree uint32_t *regs = NULL;
    int m;

    if (start < s->next_draw) {
        return;
    }

    for (m = 0; m < ARRAY_SIZE(managers) && !dispc_enabled(s, m); m++) {
    }
    if (m == ARRAY_SIZE(managers)) {
        return;                         /* keep the last picture */
    }
    width = (REG(s, managers[m].size) & 0x7ff) + 1;
    height = ((REG(s, managers[m].size) >> 16) & 0x7ff) + 1;
    if (width < 16 || height < 16 || width > MAX_WIDTH || height > MAX_HEIGHT) {
        return;
    }
    if (surface_width(surface) != width || surface_height(surface) != height) {
        qemu_console_resize(s->console, width, height);
        surface = qemu_console_surface(s->console);
    }
    dispc_log_pipes(s, m);
    g_assert(surface_stride(surface) == width * 4);
    /*
     * The guest's processors need the lock at each access to a device, and must
     * not wait for a picture. Only this thread changes the console's surface.
     */
    regs = g_memdup2(s->regs, sizeof(s->regs));
    bql_unlock();
    dispc_compose(regs, m, surface_data(surface), width, height, &first, &end);
    start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - start;
    bql_lock();
    if (s->show_all) {
        s->show_all = false;
        first = 0;
        end = height;
    }
    if (first < end) {          /* else the same picture is there already */
        vp4r_show(s->console, first, end - first);
    }
    /* A picture that takes long must not keep the emulator from everything else */
    s->next_draw = start < SLOW_DRAW_NS ? 0 :
                   qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 4 * start;
}

static void dispc_invalidate(void *opaque)
{
    VP4R_DISPC(opaque)->show_all = true;
}

static const GraphicHwOps dispc_gfx_ops = {
    .invalidate = dispc_invalidate,
    .gfx_update = dispc_update_display,
};

static const VMStateDescription dispc_vmstate = {
    .name = TYPE_VP4R_DISPC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Vp4rDispcState, DISPC_SIZE / 4),
        VMSTATE_UINT32_ARRAY(logged, Vp4rDispcState, 8),
        VMSTATE_TIMER_PTR(vsync, Vp4rDispcState),
        VMSTATE_END_OF_LIST()
    }
};

static void dispc_reset(DeviceState *dev)
{
    Vp4rDispcState *s = VP4R_DISPC(dev);

    timer_del(s->vsync);
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, DISPC_SYSSTATUS) = 1;        /* reset done */
    REG(s, DISPC_GLOBAL_ALPHA) = 0xffffffff;
    dispc_update_irq(s);
}

static void dispc_realize(DeviceState *dev, Error **errp)
{
    Vp4rDispcState *s = VP4R_DISPC(dev);

    s->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, dispc_vsync, s);
    s->console = graphic_console_init(dev, 0, &dispc_gfx_ops, s);
}

static void dispc_init(Object *obj)
{
    Vp4rDispcState *s = VP4R_DISPC(obj);

    memory_region_init_io(&s->iomem, obj, &dispc_ops, s, TYPE_VP4R_DISPC,
                          DISPC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void dispc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = dispc_realize;
    device_class_set_legacy_reset(dc, dispc_reset);
    dc->vmsd = &dispc_vmstate;
}

static const TypeInfo dispc_type = {
    .name = TYPE_VP4R_DISPC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Vp4rDispcState),
    .instance_init = dispc_init,
    .class_init = dispc_class_init,
};

static void dispc_register_types(void)
{
    type_register_static(&dispc_type);
}

type_init(dispc_register_types)
