/*
 * OMAP3730 display subsystem: DISPC with the graphics and two video pipelines on the LCD output.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/qdev-properties.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "omap3.h"

#define R(off) (s->regs[(0x400 + (off)) / 4])

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Dss, OMAP3_DSS)
struct Omap3Dss {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion *memory;               /* property: what the display controller reaches */
    AddressSpace as;
    QemuConsole *con;
    DeviceState *prcm;                  /* property: where the pixel clock comes from */
    QEMUTimer *vsync;
    QEMUTimer *line;                    /* the line of DISPC_LINE_NUMBER */
    int64_t frame;                      /* start of the vertical synchronisation */
    qemu_irq irq;
    uint32_t regs[0x1000 / 4];
    uint32_t live[0x400 / 4];           /* DISPC registers latched by GOLCD */
};

static void dss_irq(Omap3Dss *s)
{
    qemu_set_irq(s->irq, !!(R(0x18) & R(0x1c)));
}

/* Time of one frame, from the pixel clock and the blanking; 1/60 s as long as these make no sense */
static int64_t dss_period(Omap3Dss *s)
{
    uint32_t h = s->live[0x64 / 4], v = s->live[0x68 / 4], size = s->live[0x7c / 4], div = s->live[0x70 / 4];
    uint64_t pixels = (uint64_t)((size & 0x7ff) + 1 + (h & 0xff) + 1 + extract32(h, 8, 12) + 1 + (h >> 20) + 1) *
                      (extract32(size, 16, 11) + 1 + (v & 0xff) + 1 + extract32(v, 8, 12) + (v >> 20));
    uint32_t clock = omap3_prcm_dss_clk(s->prcm) / MAX(extract32(div, 16, 8), 1) / MAX(div & 0xff, 1);
    uint64_t ns = clock ? muldiv64(pixels, NANOSECONDS_PER_SECOND, clock) : 0;

    return ns >= 2000000 && ns <= NANOSECONDS_PER_SECOND ? ns : NANOSECONDS_PER_SECOND / 60;
}

/* The line that the panel gets; it stands still in the blanking */
static uint32_t dss_line(Omap3Dss *s)
{
    uint32_t v = s->live[0x68 / 4], lines = extract32(s->live[0x7c / 4], 16, 11) + 1;
    uint32_t before = (v & 0xff) + 1 + (v >> 20), all = before + lines + extract32(v, 8, 12);
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->frame;
    uint32_t at = MIN(muldiv64(MAX(t, 0), all, dss_period(s)), all - 1);

    return !(R(0x40) & 1) ? 0x7ff : at < before ? lines - 1 : MIN(at - before, lines - 1);
}

/* The time from the start of a frame to the start of the line that DISPC_LINE_NUMBER names, or -1 if there is none */
static int64_t dss_line_time(Omap3Dss *s)
{
    uint32_t v = s->live[0x68 / 4], lines = extract32(s->live[0x7c / 4], 16, 11) + 1;
    uint32_t before = (v & 0xff) + 1 + (v >> 20), n = s->live[0x60 / 4] & 0x7ff;

    return n < lines ? muldiv64(before + n, dss_period(s), before + lines + extract32(v, 8, 12)) : -1;
}

static void dss_line_reached(void *opaque)
{
    Omap3Dss *s = opaque;

    if (R(0x40) & 1) {
        R(0x18) |= 1 << 5;                      /* PROGRAMMEDLINENUMBER */
        dss_irq(s);
    }
}

/* A frame begins: the time of its end, and of the line that somebody may wait for */
static void dss_frame(Omap3Dss *s)
{
    int64_t line = dss_line_time(s);

    timer_mod(s->vsync, s->frame + dss_period(s));
    if ((R(0x40) & 1) && line >= 0) {
        timer_mod(s->line, s->frame + line);
    } else {
        timer_del(s->line);
    }
}

static void dss_vsync(void *opaque)
{
    Omap3Dss *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), period = dss_period(s);

    s->frame = now - s->frame < 2 * period ? s->frame + period : now;       /* no drift; a late host skips frames */
    if (R(0x40) & 1) {
        R(0x18) |= 1 << 1;
        if (R(0x40) & (1 << 5)) {
            memcpy(s->live, &R(0), sizeof(s->live));
            R(0x40) &= ~(1 << 5);
        }
        dss_irq(s);
    }
    dss_frame(s);
}

static uint64_t dss_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Dss *s = opaque;
    switch (a) {
    case 0x000: return 0x20;
    case 0x014: case 0x414: case 0x814: return 1;
    case 0x400: return 0x30;
    case 0x45c: return dss_line(s);
    }
    return s->regs[a / 4];
}

static void dss_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Dss *s = opaque;
    switch (a) {
    case 0x418:
        s->regs[a / 4] &= ~v;
        break;
    case 0x440:
        if (!(v & 1) && (R(0x40) & 1)) {
            R(0x18) |= 1;                        /* FRAMEDONE */
        }
        if (v & (1 << 6)) {                      /* no digital output: GODIGITAL completes */
            v &= ~(1 << 6);
        }
        if ((v & 1) && !(R(0x40) & 1)) {         /* enabled: the shadow registers take effect at once */
            v &= ~(1 << 5);
            memcpy(s->live, &R(0), sizeof(s->live));
            s->regs[a / 4] = v;
            s->frame = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            dss_frame(s);
        }
        s->regs[a / 4] = v;
        break;
    case 0x010:
    case 0x410:
        s->regs[a / 4] = v & ~2;
        break;
    case 0xc08:                                  /* VENC_F_CONTROL: reset clears itself */
        s->regs[a / 4] = v & ~(1 << 8);
        break;
    default:
        s->regs[a / 4] = v;
    }
    dss_irq(s);
}

static Omap3RegKind dss_kind(hwaddr a)
{
    return a == 0x418 ? OMAP3_REG_ONES : OMAP3_REG_WORD;
}

OMAP3_REG_OPS(dss);

static int fmt_bytes(int f)
{
    return f >= 0xc || f == 8 ? 4 : f == 9 ? 3 : f <= 3 ? 1 : 2;
}

static uint32_t yuv(int y, int u, int v)
{
    int c = 298 * (y - 16), r, g, b;
    u -= 128;
    v -= 128;
    r = (c + 409 * v + 128) >> 8;
    g = (c - 100 * u - 208 * v + 128) >> 8;
    b = (c + 516 * u + 128) >> 8;
    return 0xff000000 | MIN(MAX(r, 0), 255) << 16 | MIN(MAX(g, 0), 255) << 8 | MIN(MAX(b, 0), 255);
}

static uint32_t fetch(const uint8_t *line, int x, int f)
{
    const uint8_t *p = line + (hwaddr)x * fmt_bytes(f);
    uint32_t v;
    switch (f) {
    case 4:                                     /* RGB12 */
    case 5:                                     /* ARGB4444 */
        v = lduw_le_p(p);
        return (f == 4 ? 0xff000000 : ((v >> 12) * 0x11u) << 24) |
               (((v >> 8) & 15) * 0x11) << 16 | (((v >> 4) & 15) * 0x11) << 8 | (v & 15) * 0x11;
    case 6:
        v = lduw_le_p(p);
        return 0xff000000 | ((v >> 11) * 255 / 31) << 16 | (((v >> 5) & 63) * 255 / 63) << 8 |
               ((v & 31) * 255 / 31);
    case 8: return 0xff000000 | ldl_le_p(p);
    case 9: return 0xff000000 | p[2] << 16 | p[1] << 8 | p[0];
    case 10:                                    /* YUYV */
        p = line + (x & ~1) * 2;
        return yuv(p[(x & 1) * 2], p[1], p[3]);
    case 11:                                    /* UYVY */
        p = line + (x & ~1) * 2;
        return yuv(p[(x & 1) * 2 + 1], p[0], p[2]);
    case 12: return ldl_le_p(p);
    case 13: v = ldl_le_p(p); return v >> 8 | v << 24;
    case 14: v = ldl_le_p(p); return v >> 8 | 0xff000000;
    }
    return 0xff000000;
}

static void draw_layer(Omap3Dss *s, uint32_t *fb, int w, int h, uint32_t base, uint32_t pos,
                       uint32_t size, uint32_t pic, int fmt, int32_t rowinc, int32_t pixinc,
                       bool blend, bool premultiplied, uint32_t galpha)
{
    int dw = (size & 0x7ff) + 1, dh = ((size >> 16) & 0x7ff) + 1;
    int sw = (pic & 0x7ff) + 1, sh = ((pic >> 16) & 0x7ff) + 1;
    int x0 = pos & 0x7ff, y0 = (pos >> 16) & 0x7ff;
    int bpp = fmt_bytes(fmt);
    int64_t pitch = (int64_t)sw * bpp + rowinc - 1;
    g_autofree uint8_t *line = g_malloc0(sw * bpp + 8);

    if (pixinc != 1) {
        qemu_log_mask(LOG_UNIMP, "omap3-dss: pixel increment %d\n", pixinc);
    }
    for (int y = 0; y < dh && y0 + y < h; y++) {
        address_space_read(&s->as, base + pitch * (y * sh / dh), MEMTXATTRS_UNSPECIFIED, line, sw * bpp);
        for (int x = 0; x < dw && x0 + x < w; x++) {
            uint32_t v = fetch(line, x * sw / dw, fmt);
            uint32_t *d = &fb[(y0 + y) * w + x0 + x];
            uint32_t al = blend ? (v >> 24) * galpha / 255 : 255;
            uint32_t by = blend && premultiplied ? galpha : al;         /* TRM figure 7-82 */
            if (al == 255) {
                *d = v & 0xffffff;
            } else if (by) {
                uint32_t c = 0;
                for (int i = 0; i < 24; i += 8) {
                    c |= MIN(((v >> i & 255) * by + (*d >> i & 255) * (255 - al)) >> 8, 255) << i;
                }
                *d = c;
            }
        }
    }
}

static void dss_update(void *opaque)
{
    Omap3Dss *s = opaque;
#define L(off) (s->live[(off) / 4])
    int w = (L(0x7c) & 0x7ff) + 1, h = ((L(0x7c) >> 16) & 0x7ff) + 1;
    DisplaySurface *surf;
    g_autofree uint32_t *fb = NULL;
    bool blend = L(0x44) & (1 << 18);

    if (!(R(0x40) & 1) || w < 16 || h < 16) {
        w = 800;
        h = 480;
    }
    surf = qemu_console_surface(s->con);
    if (surface_width(surf) != w || surface_height(surf) != h) {
        qemu_console_resize(s->con, w, h);
        surf = qemu_console_surface(s->con);
    }
    fb = g_new(uint32_t, w * h);
    for (int i = 0; i < w * h; i++) {
        fb[i] = L(0x4c) & 0xffffff;
    }
    if (R(0x40) & 1) {
        uint32_t ga = L(0x74);
        /* Bottom to top. The alpha blender puts the graphics above the video pipelines, TRM 7.4.2.4.1 */
        for (int i = 0; i < 3; i++) {
            int layer = blend ? (i + 1) % 3 : i;            /* 0 graphics, 1 and 2 video */
            uint32_t o = 0xbc + 0x90 * (layer - 1);
            uint32_t at = layer ? L(o + 0x10) : L(0xa0);
            int fmt = (at >> 1) & 15;
            bool premultiplied = (at & (1 << 28)) && (fmt == 5 || fmt == 12 || fmt == 13);

            if (!(at & 1)) {
                continue;
            }
            if (!layer) {
                draw_layer(s, fb, w, h, L(0x80), L(0x88), L(0x8c), L(0x8c), fmt, L(0xac), L(0xb0), blend,
                           premultiplied, ga & 0xff);
            } else {                                        /* video 1 knows no alpha */
                draw_layer(s, fb, w, h, L(o), L(o + 8), L(o + 0xc), L(o + 0x28), fmt, L(o + 0x1c), L(o + 0x20),
                           blend && layer == 2, premultiplied, (ga >> 16) & 0xff);
            }
        }
    }
    for (int y = 0; y < h; y++) {
        memcpy(surface_data(surf) + y * surface_stride(surf), fb + y * w, w * 4);
    }
    dpy_gfx_update_full(s->con);
}

static const GraphicHwOps dss_gfx = { .gfx_update = dss_update };

static void dss_reset(DeviceState *dev)
{
    Omap3Dss *s = OMAP3_DSS(dev);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->live, 0, sizeof(s->live));
    s->frame = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->vsync, s->frame + NANOSECONDS_PER_SECOND / 60);
    timer_del(s->line);
}

static void dss_realize(DeviceState *dev, Error **errp)
{
    Omap3Dss *s = OMAP3_DSS(dev);
    if (!s->memory || !s->prcm) {
        error_setg(errp, "omap3-dss: the memory or the prcm property is not set");
        return;
    }
    address_space_init(&s->as, s->memory, "omap3-dss");
    s->con = graphic_console_init(dev, 0, &dss_gfx, s);
    /* the radio draws no pointer: show one, or viewers that hide their own leave nothing to aim with */
    dpy_cursor_define(s->con, cursor_builtin_left_ptr());
    dpy_mouse_set(s->con, 0, 0, true);
    s->vsync = timer_new_ns(QEMU_CLOCK_VIRTUAL, dss_vsync, s);
    s->line = timer_new_ns(QEMU_CLOCK_VIRTUAL, dss_line_reached, s);
}

static void dss_init(Object *obj)
{
    Omap3Dss *s = OMAP3_DSS(obj);
    memory_region_init_io(&s->mmio, obj, &dss_ops, s, TYPE_OMAP3_DSS, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property dss_props[] = {
    DEFINE_PROP_LINK("memory", Omap3Dss, memory, TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_LINK("prcm", Omap3Dss, prcm, TYPE_DEVICE, DeviceState *),
};

static void dss_class_init(ObjectClass *oc, void *data)
{
    device_class_set_props(DEVICE_CLASS(oc), dss_props);
    DEVICE_CLASS(oc)->realize = dss_realize;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), dss_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

static const TypeInfo omap3_dss_types[] = {
    { .name = TYPE_OMAP3_DSS, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Dss), .instance_init = dss_init,
      .class_init = dss_class_init },
};
DEFINE_TYPES(omap3_dss_types)
