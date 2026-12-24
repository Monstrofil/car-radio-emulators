/*
 * i.MX6 IPUv3H, the part that scans out to a display: IDMAC channels 23
 * (background), 27 (foreground) and 28 (without display processor), buffer
 * flips, the composition in the display processor, the interrupts of a frame.
 *
 * The timing generators (DI), the DC microcode and the DMFC are only stored.
 * A frame takes 1/60 s whatever their registers say. The image converter,
 * the rotator, the de-interlacer and the camera inputs are not there; when
 * one is switched on, the log says so. It also does for three functions of the
 * display processor: gamut mapping, the narrow output range of YUV, and gamma,
 * for which Freescale's manuals contradict each other, see README.md.
 *
 * Register offsets and bits: Freescale's GPL driver, drivers/mxc/ipu3. Colour
 * conversion: "Color Space Conversion unit" in the chapters on the IPU of the
 * reference manuals of i.MX51, i.MX53 and i.MX6; the driver's own
 * _rgb_to_yuv() calculates the same.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "exec/address-spaces.h"
#include "system/dma.h"
#include "imx6_ipu.h"
#include "dma_ram.h"

#define FRAME_NS    (NANOSECONDS_PER_SECOND / 60)
#define CHANNELS    64

/* offsets from the IPU base + 0x200000 */
enum {
    CM = 0x00000, IDMAC = 0x08000, IC = 0x20000, CSI0 = 0x30000,
    CSI1 = 0x38000, DI0 = 0x40000, DI1 = 0x48000, SMFC = 0x50000,
    DC = 0x58000, DMFC = 0x60000, VDI = 0x68000, CPMEM = 0x100000,
    SRM = 0x140000, TPMEM = 0x160000, DC_TMPL = 0x180000, IO_SIZE = 0x200000
};

/* common registers, by index */
enum {
    IPU_CONF = 0, IPU_INT_CTRL = 0x3c / 4, IPU_SRM_PRI2 = 0xa4 / 4,
    IPU_MEM_RST = 0xdc / 4, IPU_GPR = 0xe4 / 4, IPU_DB_MODE = 0x150 / 4,
    IPU_TRB_MODE = 0x178 / 4, IPU_INT_STAT = 0x200 / 4,
    IPU_CUR_BUF = 0x23c / 4, IPU_SRM_STAT = 0x24c / 4,
    IPU_TASK_STAT = 0x250 / 4, IPU_DISP_TASK_STAT = 0x254 / 4,
    IPU_TRI_CUR_BUF = 0x258 / 4, IPU_BUF0_RDY = 0x268 / 4,
    IPU_BUF1_RDY = 0x270 / 4, IPU_ALT_BUF0_RDY = 0x278 / 4,
    IPU_BUF2_RDY = 0x288 / 4, CM_REGS = 0x400
};
#define INT_REGS 15

/* IPU_CONF */
#define CONF_CSI    0x00000003
#define CONF_IC     0x00000004
#define CONF_ROT    0x00000008
#define CONF_DP     0x00000020
#define CONF_DI(n)  (0x40 << (n))
#define CONF_DC     0x00000200
#define CONF_VDI    0x00001000

/* IDMAC, by index */
enum { IDMAC_CHA_EN = 1, IDMAC_CHA_BUSY = 0x100 / 4 };

/* display processor, synchronous flow, by index */
enum { DP_COM_CONF = 0, DP_WIND_CTRL = 1, DP_FG_POS = 2, DP_CSC_A = 0x44 / 4 };
#define DP_FG_EN    0x1
#define DP_GWSEL    0x2         /* the graphics plane: 1 foreground */
#define DP_GWAM     0x4         /* alpha: 1 global, 0 from the pixels */
#define DP_GWCKE    0x8         /* colour key */
#define DP_CSC      0x300       /* colour conversion: */
#define DP_CSC_BOTH 0x100       /* of the combined picture */
#define DP_CSC_BG   0x200
#define DP_CSC_FG   0x300
#define DP_GAMUT    0x400
#define DP_YUV_SAT  0x800
#define DP_GAMMA    0x3000

/* interrupts, numbered through the 15 status registers */
enum {
    IRQ_NFACK = 64, IRQ_DP_SF_START = 450, IRQ_DP_SF_END = 451,
    IRQ_DC_FC_1 = 457, IRQ_VSYNC_PRE_0 = 462
};

enum { CH_BG = 23, CH_FG = 27, CH_DC = 28 };

typedef struct {
    hwaddr base;
    unsigned width, height, stride, bpp, format, u_off, v_off, uv_stride;
    uint8_t comp_off[4], comp_len[4];   /* red, green, blue, alpha */
} Plane;

typedef struct {
    Plane bg, fg;
    bool overlay;
    uint32_t conf, ctrl;        /* of the display processor */
    uint32_t csc[6];            /* its colour conversion, if it is on */
    unsigned fx, fy, width, height;
} Picture;

struct Imx6IpuState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    qemu_irq sync_irq, err_irq;
    QEMUTimer *frame;
    uint32_t *regs;             /* the whole range, each block stored */
    Picture shown;              /* what imx6_ipu_render() has drawn last, */
    uint8_t *shown_raw;         /* and the bytes that it was made from */
    uint32_t told;              /* bits of DP_COM_CONF that the log has named */
};

static uint32_t *block(Imx6IpuState *s, uint32_t offset)
{
    return s->regs + offset / 4;
}

static bool channel_bit(const uint32_t *regs, unsigned first, unsigned ch)
{
    return regs[first + ch / 32] >> (ch % 32) & 1;
}

static void update_irq(Imx6IpuState *s)
{
    uint32_t *cm = block(s, CM);
    bool sync = false, err = false;

    for (unsigned i = 0; i < INT_REGS; i++) {
        bool on = cm[IPU_INT_CTRL + i] & cm[IPU_INT_STAT + i];

        /* status registers 5, 6, 9 and 10 are errors */
        if (i == 4 || i == 5 || i == 8 || i == 9) {
            err |= on;
        } else {
            sync |= on;
        }
    }
    qemu_set_irq(s->sync_irq, sync);
    qemu_set_irq(s->err_irq, err);
}

static void event(Imx6IpuState *s, unsigned irq)
{
    block(s, CM)[IPU_INT_STAT + irq / 32] |= 1u << (irq % 32);
}

static unsigned third_buffer(unsigned ch)
{
    return ch == CH_BG ? 69 : ch == CH_FG ? 70 : 71;
}

/* bits BIT.. of 160-bit word WORD of a channel's parameters */
static uint32_t param(Imx6IpuState *s, unsigned ch, unsigned word,
                      unsigned bit, unsigned len)
{
    const uint32_t *p = block(s, CPMEM) + ch * 16 + word * 8 + bit / 32;
    uint64_t v = p[0] | (uint64_t)p[1] << 32;

    return extract64(v, bit % 32, len);
}

static unsigned current_buffer(Imx6IpuState *s, unsigned ch)
{
    const uint32_t *cm = block(s, CM);

    if (channel_bit(cm, IPU_TRB_MODE, ch)) {
        return (cm[IPU_TRI_CUR_BUF + ch * 2 / 32] >> (ch * 2 % 32) & 3) % 3;
    }
    return channel_bit(cm, IPU_CUR_BUF, ch);
}

/* One frame of a channel is out: go to the next buffer, if it is ready. */
static void end_of_frame(Imx6IpuState *s, unsigned ch)
{
    static const unsigned rdy[] = { IPU_BUF0_RDY, IPU_BUF1_RDY, IPU_BUF2_RDY };
    uint32_t *cm = block(s, CM), bit = 1u << (ch % 32);
    bool triple = channel_bit(cm, IPU_TRB_MODE, ch);
    unsigned count = triple ? 3 : channel_bit(cm, IPU_DB_MODE, ch) ? 2 : 1;
    unsigned cur = current_buffer(s, ch), next = (cur + 1) % count;

    event(s, ch);
    event(s, IRQ_NFACK + ch);           /* and the next one begins */
    if (count > 1 && (cm[rdy[next] + ch / 32] & bit)) {
        cm[rdy[cur] + ch / 32] &= ~bit;
        if (triple) {
            unsigned shift = ch * 2 % 32;
            uint32_t *r = &cm[IPU_TRI_CUR_BUF + ch * 2 / 32];

            *r = (*r & ~(3u << shift)) | next << shift;
        } else {
            cm[IPU_CUR_BUF + ch / 32] ^= bit;
        }
        cur = next;
    }
    cm[rdy[cur] + ch / 32] &= ~bit;     /* the buffer is in use */
}

/* the channel that feeds a display interface, or 0 */
static unsigned source(Imx6IpuState *s, unsigned di)
{
    uint32_t conf = block(s, CM)[IPU_CONF];
    const uint32_t *dc = block(s, DC), *idmac = block(s, IDMAC);
    uint32_t sync = dc[0x1c / 4], dp = dc[0x5c / 4];

    if (!(conf & CONF_DI(di)) || !(conf & CONF_DC)) {
        return 0;
    }
    /* DC write channel 5 is the display processor, 1 is IDMAC channel 28 */
    if ((conf & CONF_DP) && (dp >> 5 & 7) == 4 && (dp >> 2 & 1) == di &&
        channel_bit(idmac, IDMAC_CHA_EN, CH_BG)) {
        return CH_BG;
    }
    if ((sync >> 5 & 7) == 4 && (sync >> 2 & 1) == di &&
        channel_bit(idmac, IDMAC_CHA_EN, CH_DC)) {
        return CH_DC;
    }
    return 0;
}

static bool foreground(Imx6IpuState *s)
{
    return (block(s, SRM)[DP_COM_CONF] & DP_FG_EN) &&
           channel_bit(block(s, IDMAC), IDMAC_CHA_EN, CH_FG);
}

static bool scanning(Imx6IpuState *s)
{
    return source(s, 0) || source(s, 1);
}

static void frame_tick(void *opaque)
{
    Imx6IpuState *s = opaque;

    for (unsigned di = 0; di < 2; di++) {
        unsigned ch = source(s, di);

        if (!ch) {
            continue;
        }
        end_of_frame(s, ch);
        if (ch == CH_BG) {
            if (foreground(s)) {
                end_of_frame(s, CH_FG);
            }
            event(s, IRQ_DP_SF_START);
            event(s, IRQ_DP_SF_END);
        } else {
            event(s, IRQ_DC_FC_1);
        }
        event(s, IRQ_VSYNC_PRE_0 + di);
    }
    update_irq(s);
    if (scanning(s)) {
        timer_mod(s->frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FRAME_NS);
    }
}

static void check_scanning(Imx6IpuState *s)
{
    if (scanning(s) && !timer_pending(s->frame)) {
        timer_mod(s->frame, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FRAME_NS);
    }
}

static bool get_plane(Imx6IpuState *s, unsigned ch, Plane *p)
{
    static const uint8_t bpp[] = { 32, 24, 18, 16, 12, 8, 4, 0 };
    unsigned buf = current_buffer(s, ch);

    p->width = param(s, ch, 0, 125, 13) + 1;
    p->height = param(s, ch, 0, 138, 12) + 1;
    p->bpp = bpp[param(s, ch, 0, 107, 3)];
    p->stride = param(s, ch, 1, 102, 14) + 1;
    p->format = param(s, ch, 1, 85, 4);
    p->u_off = param(s, ch, 0, 46, 22) * 8;
    p->v_off = param(s, ch, 0, 68, 22) * 8;
    p->uv_stride = param(s, ch, 1, 128, 14) + 1;
    for (unsigned i = 0; i < 4; i++) {
        p->comp_len[i] = param(s, ch, 1, 116 + i * 3, 3) + 1;
        p->comp_off[i] = param(s, ch, 1, 128 + i * 5, 5);
    }
    p->base = buf == 2 ? param(s, third_buffer(ch), 1, 0, 29)
                       : param(s, ch, 1, 29 * buf, 29);
    p->base <<= 3;
    return p->base && p->width > 1 && p->height > 1;
}

/* YUV pixels go through the display processor as Y, U, V in place of R, G, B */
static uint32_t yuv(uint8_t y, uint8_t u, uint8_t v)
{
    return 0xff000000 | y << 16 | u << 8 | v;
}

#define MAX_WIDTH   4096
#define MAX_RAW     (MAX_WIDTH * 4)

static unsigned plane_width(const Plane *p)
{
    return MIN(p->width, MAX_WIDTH);
}

/* How many bytes line_read() gives for a line, 0: unknown format */
static unsigned raw_size(const Plane *p)
{
    unsigned w = plane_width(p);

    switch (p->format) {
    case 7:                             /* RGB, packed as described */
        return p->bpp == 16 || p->bpp == 24 || p->bpp == 32 ? w * p->bpp / 8
                                                            : 0;
    case 8:                             /* YUYV */
    case 10:                            /* UYVY */
        return ROUND_UP(w, 2) * 2;
    case 1:                             /* 4:2:2 planar */
    case 2:                             /* 4:2:0 planar */
    case 4:                             /* 4:2:0, U and V interleaved */
        return ROUND_UP(w, 2) * 2;
    }
    return 0;
}

/* The bytes of one line; for planar formats Y, U and V one after the other */
static void line_read(const Plane *p, unsigned y, uint8_t *raw)
{
    hwaddr row = p->base + (hwaddr)y * p->stride;
    unsigned w = ROUND_UP(plane_width(p), 2);

    switch (p->format) {
    case 1:
    case 2:
    case 4:
        ram_read(row, raw, w);
        row = p->base + (hwaddr)(p->format == 1 ? y : y / 2) * p->uv_stride;
        if (p->format == 4) {
            ram_read(row + p->u_off, raw + w, w);
        } else {
            ram_read(row + p->u_off, raw + w, w / 2);
            ram_read(row + p->v_off, raw + w + w / 2, w / 2);
        }
        break;
    default:
        ram_read(row, raw, raw_size(p));
    }
}

/* The same line as ARGB 8888, or AYUV: nothing is converted here */
static void line_convert(const Plane *p, const uint8_t *raw, uint32_t *out)
{
    static const uint8_t argb_off[4] = { 8, 16, 24, 0 };
    static const uint8_t argb_len[4] = { 8, 8, 8, 8 };
    unsigned w = plane_width(p), even = ROUND_UP(w, 2);
    const uint8_t *u = raw + even, *v = u + even / 2;
    unsigned bytes = p->bpp / 8;

    if (!raw_size(p)) {
        memset(out, 0, w * 4);
        return;
    }
    switch (p->format) {
    case 7:
        if (bytes == 4 && !memcmp(p->comp_off, argb_off, 4) &&
            !memcmp(p->comp_len, argb_len, 4)) {
            for (unsigned x = 0; x < w; x++) {
                out[x] = ldl_le_p(raw + x * 4);
            }
            break;
        }
        for (unsigned x = 0; x < w; x++) {
            uint32_t pixel = 0, c[4];

            for (unsigned i = 0; i < bytes; i++) {      /* big endian */
                pixel = pixel << 8 | raw[x * bytes + (bytes - 1 - i)];
            }
            pixel <<= 32 - p->bpp;
            for (unsigned i = 0; i < 4; i++) {
                uint32_t f = pixel << p->comp_off[i] >> (32 - p->comp_len[i]);

                f <<= 8 - p->comp_len[i];
                c[i] = f | f >> p->comp_len[i];
            }
            out[x] = (p->bpp == 32 ? c[3] : 0xff) << 24 | c[0] << 16 |
                     c[1] << 8 | c[2];
        }
        break;
    case 8:
    case 10:
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *q = raw + (x & ~1) * 2;
            bool uyvy = p->format == 10;

            out[x] = yuv(raw[x * 2 + uyvy], q[uyvy ? 0 : 1], q[uyvy ? 2 : 3]);
        }
        break;
    default:
        for (unsigned x = 0; x < w; x++) {
            out[x] = p->format == 4 ? yuv(raw[x], u[x & ~1], u[x | 1])
                                    : yuv(raw[x], u[x / 2], v[x / 2]);
        }
    }
}

bool imx6_ipu_size(Imx6IpuState *s, unsigned di, int *width, int *height)
{
    unsigned ch = source(s, di);
    Plane p;

    if (!ch || !get_plane(s, ch, &p)) {
        return false;
    }
    *width = plane_width(&p);
    *height = p.height;
    return true;
}

/*
 * Colour conversion of a line. For each result: three weights, signed, 8 bits
 * behind the point; an offset, signed, 2 bits behind it; an exponent.
 */
static void line_csc(const uint32_t *csc, uint32_t *line, unsigned width)
{
    int a[9], b[3], shift[3];

    for (unsigned i = 0; i < 9; i++) {
        a[i] = sextract32(csc[i / 2], i % 2 * 16, 10);
    }
    b[0] = sextract32(csc[4], 16, 14);
    b[1] = sextract32(csc[5], 0, 14);
    b[2] = sextract32(csc[5], 16, 14);
    /* codes 0 to 3 are the exponents 2, 1, 0 and -1 */
    shift[0] = 2 + extract32(csc[4], 30, 2);
    shift[1] = 2 + extract32(csc[5], 14, 2);
    shift[2] = 2 + extract32(csc[5], 30, 2);
    for (unsigned x = 0; x < width; x++) {
        int c0 = line[x] >> 16 & 0xff, c1 = line[x] >> 8 & 0xff;
        int c2 = line[x] & 0xff;
        uint32_t pixel = line[x] & 0xff000000;

        for (unsigned i = 0; i < 3; i++) {
            const int *w = a + i * 3;
            int sum = ((w[0] * c0 + w[1] * c1 + w[2] * c2) >> 4) + b[i] * 4 +
                      (1 << (shift[i] - 1));

            sum >>= shift[i];
            pixel |= (uint32_t)MAX(0, MIN(sum, 255)) << (16 - 8 * i);
        }
        line[x] = pixel;
    }
}

/* Lay the foreground over a line of the background */
static void line_combine(const Picture *k, const uint32_t *fg, uint32_t *bg)
{
    for (unsigned x = k->fx; x < k->width && x < k->fx + k->fg.width; x++) {
        uint32_t f = fg[x - k->fx], b = bg[x], mix = 0;
        uint32_t graphics = k->conf & DP_GWSEL ? f : b;
        unsigned a = k->conf & DP_GWAM ? k->ctrl >> 24 : graphics >> 24;

        if ((k->conf & DP_GWCKE) && !((graphics ^ k->ctrl) & 0xffffff)) {
            a = 0;
        }
        /* alpha is that of the graphics plane, the other is under */
        a += a >> 7;
        for (unsigned i = 0; i < 24; i += 8) {
            uint32_t g = graphics >> i & 0xff;
            uint32_t o = (k->conf & DP_GWSEL ? b : f) >> i & 0xff;

            mix |= (g * a + o * (256 - a)) >> 8 << i;
        }
        bg[x] = mix;
    }
}

bool imx6_ipu_render(Imx6IpuState *s, unsigned di, DisplaySurface *surface,
                     bool all, int *top, int *bottom)
{
    const uint32_t *dp = block(s, SRM);
    unsigned ch = source(s, di), bg_size, size;
    uint32_t csc;
    uint32_t fg_line[MAX_WIDTH], bg_line[MAX_WIDTH];
    uint8_t raw[2 * MAX_RAW];
    Picture k;

    *top = *bottom = 0;
    memset(&k, 0, sizeof(k));           /* compared below, with the gaps */
    if (!ch || !get_plane(s, ch, &k.bg)) {
        return false;
    }
    if (ch == CH_BG && foreground(s) && get_plane(s, CH_FG, &k.fg)) {
        k.overlay = true;
        k.conf = dp[DP_COM_CONF];
        k.ctrl = dp[DP_WIND_CTRL];
        k.fx = dp[DP_FG_POS] >> 16 & 0x7ff;
        k.fy = dp[DP_FG_POS] & 0x7ff;
    }
    csc = ch == CH_BG ? dp[DP_COM_CONF] & DP_CSC : 0;
    if (csc) {
        k.conf |= csc;
        memcpy(k.csc, dp + DP_CSC_A, sizeof(k.csc));
    }
    k.width = MIN(surface_width(surface), plane_width(&k.bg));
    k.height = MIN(surface_height(surface), k.bg.height);
    bg_size = raw_size(&k.bg);
    size = bg_size + (k.overlay ? raw_size(&k.fg) : 0);

    if (memcmp(&k, &s->shown, sizeof(k))) {
        g_free(s->shown_raw);
        s->shown_raw = g_try_malloc0((size_t)size * k.height);
        s->shown = k;
        all = true;
        if (!bg_size || (k.overlay && size == bg_size)) {
            const Plane *p = bg_size ? &k.fg : &k.bg;

            qemu_log_mask(LOG_UNIMP, "ipu: pixel format %u with %u bits\n",
                          p->format, p->bpp);
        }
    }
    for (unsigned y = 0; y < k.height; y++) {
        bool both = k.overlay && y >= k.fy && y < k.fy + k.fg.height;
        unsigned n = both ? size : bg_size;
        uint8_t *old = s->shown_raw ? s->shown_raw + (size_t)size * y : NULL;

        line_read(&k.bg, y, raw);
        if (both) {
            line_read(&k.fg, y - k.fy, raw + bg_size);
        }
        if (!all && old && !memcmp(raw, old, n)) {
            continue;
        }
        if (old) {
            memcpy(old, raw, n);
        }
        line_convert(&k.bg, raw, bg_line);
        if (csc == DP_CSC_BG) {
            line_csc(k.csc, bg_line, k.width);
        }
        if (both) {
            line_convert(&k.fg, raw + bg_size, fg_line);
            if (csc == DP_CSC_FG) {
                line_csc(k.csc, fg_line, plane_width(&k.fg));
            }
            line_combine(&k, fg_line, bg_line);
        }
        if (csc == DP_CSC_BOTH) {
            line_csc(k.csc, bg_line, k.width);
        }
        memcpy(surface_data(surface) + y * surface_stride(surface), bg_line,
               k.width * 4);
        *top = *bottom ? *top : y;
        *bottom = y + 1;
    }
    return *bottom > 0;
}

static uint64_t ipu_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6IpuState *s = opaque;
    const uint32_t *idmac = block(s, IDMAC);
    unsigned r = offset / 4;

    if (r == IDMAC / 4 + IDMAC_CHA_BUSY) {
        uint32_t busy = 0;

        for (unsigned di = 0; di < 2; di++) {
            unsigned ch = source(s, di);

            busy |= ch ? 1u << ch : 0;
            if (ch == CH_BG && foreground(s)) {
                busy |= 1u << CH_FG;
            }
        }
        return busy & idmac[IDMAC_CHA_EN];
    }
    return s->regs[r];
}

static void cm_write(Imx6IpuState *s, unsigned r, uint32_t value)
{
    uint32_t *cm = block(s, CM);

    if (r >= IPU_INT_STAT && r < IPU_INT_STAT + INT_REGS) {
        cm[r] &= ~value;
    } else if ((r >= IPU_CUR_BUF && r < IPU_SRM_STAT) ||
               (r >= IPU_TRI_CUR_BUF && r < IPU_BUF0_RDY)) {
        cm[r] &= ~value;                /* back to buffer 0 */
    } else if (r >= IPU_BUF0_RDY && r < IPU_BUF2_RDY + 2) {
        if (cm[IPU_GPR] & 0xf0300000) {
            cm[r] &= ~value;
        } else {
            cm[r] |= value;
        }
    } else if (r == IPU_MEM_RST) {
        for (unsigned i = 0; (value >> 31) && i < 0x20000 / 4; i++) {
            block(s, CPMEM)[i] = 0;
        }
        cm[r] = value & 0x7fffffff;     /* done at once */
    } else if (r == IPU_SRM_STAT || r == IPU_TASK_STAT ||
               r == IPU_DISP_TASK_STAT) {
        return;
    } else {
        if (r == IPU_CONF) {
            uint32_t on = value & ~cm[r];

            if (on & (CONF_CSI | CONF_IC | CONF_ROT | CONF_VDI)) {
                qemu_log_mask(LOG_UNIMP, "ipu: image converter, rotator or "
                              "camera input switched on, IPU_CONF 0x%08x\n",
                              value);
            }
        }
        cm[r] = value;
    }
}

static void dp_check(Imx6IpuState *s, uint32_t conf)
{
    uint32_t bits = conf & (DP_GAMUT | DP_YUV_SAT | DP_GAMMA) & ~s->told;

    s->told |= bits;
    if (bits & (DP_GAMUT | DP_YUV_SAT)) {
        qemu_log_mask(LOG_UNIMP, "ipu: gamut mapping or narrow YUV range, "
                      "DP_COM_CONF 0x%08x: not carried out\n", conf);
    }
    if (bits & DP_GAMMA) {
        qemu_log_mask(LOG_UNIMP, "ipu: gamma correction, DP_COM_CONF 0x%08x: "
                      "not carried out\n", conf);
    }
}

static void ipu_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Imx6IpuState *s = opaque;

    if (offset < IDMAC) {
        cm_write(s, offset / 4 % CM_REGS, value);
    } else {
        if (offset == SRM + DP_COM_CONF * 4) {
            dp_check(s, value);
        }
        s->regs[offset / 4] = value;
    }
    update_irq(s);
    if (offset < CPMEM) {
        check_scanning(s);
    }
}

static const MemoryRegionOps ipu_ops = {
    .read = ipu_read,
    .write = ipu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void imx6_ipu_reset(DeviceState *dev)
{
    Imx6IpuState *s = IMX6_IPU(dev);

    timer_del(s->frame);
    memset(s->regs, 0, IO_SIZE);
    update_irq(s);
}

static void imx6_ipu_realize(DeviceState *dev, Error **errp)
{
    Imx6IpuState *s = IMX6_IPU(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    s->regs = g_malloc0(IO_SIZE);
    s->frame = timer_new_ns(QEMU_CLOCK_VIRTUAL, frame_tick, s);
    memory_region_init_io(&s->io, OBJECT(s), &ipu_ops, s, "imx6-ipu", IO_SIZE);
    sysbus_init_mmio(sbd, &s->io);
    sysbus_init_irq(sbd, &s->sync_irq);
    sysbus_init_irq(sbd, &s->err_irq);
}

static void imx6_ipu_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = imx6_ipu_realize;
    dc->desc = "i.MX6 IPUv3H display output";
    device_class_set_legacy_reset(dc, imx6_ipu_reset);
}

static const TypeInfo imx6_ipu_info = {
    .name = TYPE_IMX6_IPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6IpuState),
    .class_init = imx6_ipu_class_init,
};

static void imx6_ipu_register(void)
{
    type_register_static(&imx6_ipu_info);
}
type_init(imx6_ipu_register)
