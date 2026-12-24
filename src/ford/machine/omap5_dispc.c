/*
 * TI OMAP5432 display controller (DISPC): four overlay pipelines composed into a
 * QEMU console, and the vsync interrupt. See missing[] for what is left out;
 * interlacing is too.
 * Register layout: Linux drivers/gpu/drm/omapdrm/dss/dispc.h and dispc.c.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/irq.h"
#include "qom/object.h"
#include "ui/console.h"
#include "omap5.h"
#include "migration/vmstate.h"

#define DISPC_SIZE            0x1000
#define DISPC_SYSCONFIG       0x010
#define SYSCONFIG_SOFTRESET   (1u << 1)
#define DISPC_SYSSTATUS       0x014
#define DISPC_IRQSTATUS       0x018
#define DISPC_IRQENABLE       0x01c
#define DISPC_LINE_NUMBER     0x060
#define IRQ_LINE_NUMBER       (1u << 5)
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
#define ATTR_PREMULT          (1u << 28)

#define FRAME_NS              (NANOSECONDS_PER_SECOND / 60)
#define MAX_WIDTH             2048
#define MAX_HEIGHT            2048
/* The DMM's views of tiles: no RAM for QEMU, each access is a call */
#define TILED_BASE            0x60000000u
#define TILED_END             0x78000000u
#define TILED_ACCESSES        (2 * MiB)     /* 2048 x 2048 x 32 bits, once */
/* A picture that took more of the host's time is followed by a pause */
#define SLOW_PICTURE_NS       (100 * SCALE_MS)
#define SLOW_PICTURE_PAUSE    4             /* times as long */
/*
 * Bytes from one pixel to the next: more is not drawn. The controller can do
 * more, but to fetch each pixel alone stops the emulator for too long.
 */
#define MAX_PIXEL_STEP        64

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

OBJECT_DECLARE_SIMPLE_TYPE(Omap5DispcState, OMAP5_DISPC)

struct Omap5DispcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq, pclk;                 /* pclk: a pixel clock is running */
    QEMUTimer *vsync;
    QemuConsole *console;
    uint32_t regs[DISPC_SIZE / 4];
    uint32_t logged[8];                 /* last logged pipeline setup */
    uint32_t missed;                    /* logged entries of missing[] */
    int64_t next_picture;               /* host time, after a slow one */
    unsigned tiled_left;                /* accesses for this picture */
};

#define REG(s, off) ((s)->regs[(off) / 4])

#define ATTR_FORMAT   (0xfu << 1)
#define ATTR_ROTATION (3u << 12)

/* What the controller can and this model leaves out: said when it is set. */
static const struct {
    uint32_t offset, bits;
    const char *what;
} missing[] = {
    { 0x044, 1u << 10 | 1u << 12, "a colour key" },         /* CONFIG */
    { 0x620, 1u << 10, "a colour key" },                    /* CONFIG2 */
    { 0x84c, 1u << 10, "a colour key" },                    /* CONFIG3 */
    { 0x044, 1u << 15, "a colour phase rotation" },
    { 0x620, 1u << 15, "a colour phase rotation" },
    { 0x84c, 1u << 15, "a colour phase rotation" },
    { 0x630, ~0u, "a gamma table" }, { 0x634, ~0u, "a gamma table" },
    { 0x638, ~0u, "a gamma table" }, { 0x850, ~0u, "a gamma table" },
    { 0x570, ATTR_ENABLE, "writeback to memory" },          /* WB_ATTRIBUTES */
    { 0x0cc, ATTR_ROTATION, "a rotated video picture" },
    { 0x15c, ATTR_ROTATION, "a rotated video picture" },
    { 0x370, ATTR_ROTATION, "a rotated video picture" },
    { 0x0cc, 3u << 5, "smooth scaling (the nearest pixel is taken)" },
    { 0x15c, 3u << 5, "smooth scaling (the nearest pixel is taken)" },
    { 0x370, 3u << 5, "smooth scaling (the nearest pixel is taken)" },
};

static void dispc_update_irq(Omap5DispcState *s)
{
    qemu_set_irq(s->irq, !!(REG(s, DISPC_IRQSTATUS) & REG(s, DISPC_IRQENABLE)));
}

static bool dispc_enabled(Omap5DispcState *s, int m)
{
    return REG(s, managers[m].control) & managers[m].enable;
}

static void dispc_update_pclk(Omap5DispcState *s)
{
    bool running = false;

    for (int m = 0; m < ARRAY_SIZE(managers); m++) {
        running |= dispc_enabled(s, m);
    }
    qemu_set_irq(s->pclk, running);
}

static void dispc_vsync(void *opaque)
{
    Omap5DispcState *s = opaque;
    bool running = false;

    for (int m = 0; m < ARRAY_SIZE(managers); m++) {
        if (dispc_enabled(s, m)) {
            REG(s, managers[m].control) &= ~managers[m].go;
            REG(s, DISPC_IRQSTATUS) |= managers[m].vsync;
            /* LCD1 has a line interrupt too: the firmware's end of frame */
            if (managers[m].vsync == IRQ_VSYNC &&
                REG(s, DISPC_LINE_NUMBER) <= (REG(s, managers[m].size) >> 16)) {
                REG(s, DISPC_IRQSTATUS) |= IRQ_LINE_NUMBER;
            }
            running = true;
        }
    }
    dispc_update_irq(s);
    if (running) {
        timer_mod(s->vsync, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FRAME_NS);
    }
}

static void dispc_soft_reset(Omap5DispcState *s)
{
    timer_del(s->vsync);
    memset(s->regs, 0, sizeof(s->regs));
    REG(s, DISPC_SYSSTATUS) = 1;        /* reset done */
    REG(s, DISPC_GLOBAL_ALPHA) = 0xffffffff;
    dispc_update_irq(s);
    qemu_set_irq(s->pclk, 0);
}

static void dispc_reset(DeviceState *dev)
{
    Omap5DispcState *s = OMAP5_DISPC(dev);

    dispc_soft_reset(s);
    s->next_picture = 0;                /* not for the soft reset: a way round it */
}

static uint64_t dispc_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5DispcState *s = opaque;

    return REG(s, offset);
}

static void dispc_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Omap5DispcState *s = opaque;
    uint32_t old = REG(s, offset);

    switch (offset) {
    case DISPC_IRQSTATUS:
        REG(s, offset) &= ~value;
        dispc_update_irq(s);
        return;
    case DISPC_SYSSTATUS:
        return;
    case DISPC_SYSCONFIG:
        if (value & SYSCONFIG_SOFTRESET) {
            dispc_soft_reset(s);
        }
        REG(s, offset) = value & ~SYSCONFIG_SOFTRESET;
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(missing); i++) {
        uint32_t set = value & missing[i].bits;

        /* no rotation: erratum i631 wants a 1 there for NV12 (format 0) */
        if (missing[i].bits == ATTR_ROTATION && set == 1u << 12 &&
            !(value & ATTR_FORMAT)) {
            continue;
        }
        if (offset == missing[i].offset && set && !(s->missed & 1u << i)) {
            s->missed |= 1u << i;
            qemu_log_mask(LOG_UNIMP, "dispc: 0x%03x <- 0x%08x asks for %s, "
                          "which is not modelled\n", (unsigned)offset,
                          (unsigned)value, missing[i].what);
        }
    }
    REG(s, offset) = value;
    dispc_update_pclk(s);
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
    .valid = { .min_access_size = 4, .max_access_size = 4 },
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

static uint32_t yuv(int y, int u, int v)
{
    int c = 298 * (y - 16), d = u - 128, e = v - 128;
    int r = (c + 409 * e + 128) >> 8;
    int g = (c - 100 * d - 208 * e + 128) >> 8;
    int b = (c + 516 * d + 128) >> 8;

    return argb(255, CLAMP(r, 0, 255), CLAMP(g, 0, 255), CLAMP(b, 0, 255));
}

/* One source pixel as ARGB8888. */
static uint32_t decode(enum pixel_format f, const uint8_t *line,
                       const uint8_t *chroma, unsigned x)
{
    const uint8_t *p = line + x * format_bytes(f);
    uint32_t v;

    switch (f) {
    case FMT_NV12:
        return yuv(line[x], chroma[x & ~1u], chroma[x | 1]);
    case FMT_YUYV:
        p = line + (x & ~1u) * 2;
        return yuv(p[(x & 1) * 2], p[1], p[3]);
    case FMT_UYVY:
        p = line + (x & ~1u) * 2;
        return yuv(p[(x & 1) * 2 + 1], p[0], p[2]);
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

static void blend(uint32_t *dst, uint32_t src, unsigned global, bool premult)
{
    unsigned a = (src >> 24) * global / 255;
    uint32_t out = 0xff000000;

    if (a == 255) {
        *dst = src | 0xff000000;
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

/*
 * Memory for a picture: "n" pieces of "size" bytes, "step" from one to the
 * next, put together in "to". Memory that is not there, and registers, read as
 * 0. "apart" has room for the whole.
 */
static bool dispc_fetch(Omap5DispcState *s, uint32_t addr, unsigned n,
                        unsigned size, int64_t step, uint8_t *to,
                        uint8_t *apart)
{
    static const MemTxAttrs ram_only = { .memory = 1 };
    size_t span = (n - 1) * ABS(step) + size, first = step < 0 ? span - size : 0;

    if (addr >= TILED_BASE && addr < TILED_END) {
        unsigned accesses = step == size ? DIV_ROUND_UP(addr % 8 + span, 8) : n;

        if (accesses > s->tiled_left) {
            OMAP5_LIMIT("a picture ends after %d accesses to tiles",
                        (int)TILED_ACCESSES);
            return false;
        }
        s->tiled_left -= accesses;
        if (step == size) {
            address_space_read(&omap5_dma_space, addr, MEMTXATTRS_UNSPECIFIED,
                               to, span);
            return true;
        }
        for (unsigned i = 0; i < n; i++) {
            address_space_read(&omap5_dma_space, (uint32_t)(addr + i * step),
                               MEMTXATTRS_UNSPECIFIED, to + i * size, size);
        }
        return true;
    }
    if (step == size) {
        apart = to;
    }
    memset(apart, 0, span);
    address_space_read(&omap5_dma_space, (uint32_t)(addr - first), ram_only,
                       apart, span);
    for (unsigned i = 0; i < n && step != size; i++) {
        memcpy(to + i * size, apart + first + i * step, size);
    }
    return true;
}

static void dispc_draw_pipe(Omap5DispcState *s, int n, int m, uint32_t *frame,
                            unsigned width, unsigned height)
{
    uint32_t attr = REG(s, pipes[n].attributes);
    enum pixel_format f;
    uint32_t pos, out, in;
    unsigned x0, y0, w, h, src_w, src_h, bpp, global;
    int64_t pixel_step, line_step;
    g_autofree uint8_t *line = NULL, *chroma = NULL, *apart = NULL;

    if (!(attr & ATTR_ENABLE) ||
        ((attr >> (n ? 16 : 8)) & 1) != managers[m].chout ||
        attr >> 30 != managers[m].chout2) {
        return;
    }
    f = (n ? video_formats : gfx_formats)[(attr >> 1) & 15];
    pos = REG(s, pipes[n].position);
    out = REG(s, pipes[n].size);
    in = n ? REG(s, pipes[n].picture) : out;
    x0 = pos & 0x7ff;
    y0 = (pos >> 16) & 0x7ff;
    w = (out & 0x7ff) + 1;
    h = ((out >> 16) & 0x7ff) + 1;
    src_w = (in & 0x7ff) + 1;
    src_h = ((in >> 16) & 0x7ff) + 1;
    global = (REG(s, DISPC_GLOBAL_ALPHA) >> (n * 8)) & 0xff;
    if (f == FMT_NONE) {
        return;
    }
    bpp = format_bytes(f);
    /* both increments are signed: a mirrored picture is read backwards */
    pixel_step = (int64_t)bpp + (int16_t)REG(s, pipes[n].pixel_inc) - 1;
    line_step = src_w * pixel_step + (int32_t)REG(s, pipes[n].row_inc) - 1;
    if (ABS(pixel_step) > MAX_PIXEL_STEP) {
        OMAP5_LIMIT("a picture with %" PRId64 " bytes from one pixel to the "
                    "next is not drawn", pixel_step);
        return;
    }
    line = g_malloc0(MAX_WIDTH * 4);
    chroma = g_malloc0(MAX_WIDTH * 2);
    if (pixel_step != bpp) {
        apart = g_malloc((src_w - 1) * ABS(pixel_step) + bpp);
    }

    for (unsigned y = 0; y < h && y0 + y < height; y++) {
        unsigned sy = y * src_h / h;
        uint32_t addr = REG(s, pipes[n].ba0) + (int64_t)sy * line_step;

        if (!dispc_fetch(s, addr, src_w, bpp, pixel_step, line, apart)) {
            return;
        }
        if (f == FMT_NV12) {
            addr = REG(s, ba0_uv[n]) + (int64_t)(sy / 2) * line_step;
            if (!dispc_fetch(s, addr, src_w, 1, 1, chroma, NULL)) {
                return;
            }
        }
        for (unsigned x = 0; x < w && x0 + x < width; x++) {
            blend(&frame[(y0 + y) * width + x0 + x],
                  decode(f, line, chroma, x * src_w / w), global,
                  attr & ATTR_PREMULT);
        }
    }
}

static void dispc_log_pipes(Omap5DispcState *s, int m)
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

/* Of this thread, so that a busy host does not make a picture slow */
static int64_t dispc_host_time(void)
{
    struct timespec t;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * NANOSECONDS_PER_SECOND + t.tv_nsec;
}

static void dispc_update_display(void *opaque)
{
    Omap5DispcState *s = opaque;
    int64_t used = dispc_host_time();
    DisplaySurface *surface = qemu_console_surface(s->console);
    unsigned width, height;
    uint32_t *frame;
    int m;

    if (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) < s->next_picture) {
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
    s->tiled_left = TILED_ACCESSES;
    frame = surface_data(surface);
    g_assert(surface_stride(surface) == width * 4);
    for (unsigned i = 0; i < width * height; i++) {
        frame[i] = 0xff000000;
    }
    /* ascending z order (ATTRIBUTES[27:26]), lower pipeline first on a tie */
    for (int z = 0; z < 4; z++) {
        for (int n = 0; n < ARRAY_SIZE(pipes); n++) {
            if (((REG(s, pipes[n].attributes) >> 26) & 3) == z) {
                dispc_draw_pipe(s, n, m, frame, width, height);
            }
        }
    }
    dpy_gfx_update_full(s->console);
    used = dispc_host_time() - used;
    if (used > SLOW_PICTURE_NS) {
        OMAP5_LIMIT("a picture took %" PRId64 " ms of the host's time, others "
                    "wait %d times as long", used / SCALE_MS,
                    SLOW_PICTURE_PAUSE);
        s->next_picture = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) +
                          used * SLOW_PICTURE_PAUSE;
    }
}

static const GraphicHwOps dispc_gfx_ops = {
    .gfx_update = dispc_update_display,
};

static const VMStateDescription dispc_vmstate = {
    .name = TYPE_OMAP5_DISPC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Omap5DispcState, DISPC_SIZE / 4),
        VMSTATE_UINT32_ARRAY(logged, Omap5DispcState, 8),
        VMSTATE_TIMER_PTR(vsync, Omap5DispcState),
        VMSTATE_END_OF_LIST()
    }
};

static void dispc_realize(DeviceState *dev, Error **errp)
{
    Omap5DispcState *s = OMAP5_DISPC(dev);

    s->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, dispc_vsync, s);
    s->console = graphic_console_init(dev, 0, &dispc_gfx_ops, s);
}

static void dispc_init(Object *obj)
{
    Omap5DispcState *s = OMAP5_DISPC(obj);

    memory_region_init_io(&s->iomem, obj, &dispc_ops, s, TYPE_OMAP5_DISPC,
                          DISPC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->pclk, "pclk", 1);
}

static void dispc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = dispc_realize;
    device_class_set_legacy_reset(dc, dispc_reset);
    dc->vmsd = &dispc_vmstate;
}

static const TypeInfo dispc_type = {
    .name = TYPE_OMAP5_DISPC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Omap5DispcState),
    .instance_init = dispc_init,
    .class_init = dispc_class_init,
};

static void dispc_register_types(void)
{
    type_register_static(&dispc_type);
}

type_init(dispc_register_types)
