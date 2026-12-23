/*
 * i.MX6 IPUv3H, the part that scans out to a display: IDMAC channels 23
 * (background), 27 (foreground) and 28 (without display processor), buffer
 * flips, the composition in the display processor, the interrupts of a frame.
 *
 * The timing generators (DI), the DC microcode and the DMFC are only stored.
 * A frame takes 1/60 s whatever their registers say. The image converter,
 * the rotator, the de-interlacer and the camera inputs are not there; when
 * one is switched on, the log says so.
 *
 * Register offsets and bits: Freescale's GPL driver, drivers/mxc/ipu3.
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
enum { DP_COM_CONF = 0, DP_WIND_CTRL = 1, DP_FG_POS = 2 };
#define DP_FG_EN    0x1
#define DP_GWSEL    0x2         /* the graphics plane: 1 foreground */
#define DP_GWAM     0x4         /* alpha: 1 global, 0 from the pixels */
#define DP_GWCKE    0x8         /* colour key */

/* interrupts, numbered through the 15 status registers */
enum {
    IRQ_NFACK = 64, IRQ_DP_SF_START = 450, IRQ_DP_SF_END = 451,
    IRQ_DC_FC_1 = 457, IRQ_VSYNC_PRE_0 = 462
};

enum { CH_BG = 23, CH_FG = 27, CH_DC = 28 };

struct Imx6IpuState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    qemu_irq sync_irq, err_irq;
    QEMUTimer *frame;
    uint32_t *regs;             /* the whole range, each block stored */
};

typedef struct {
    hwaddr base;
    unsigned width, height, stride, bpp, format, u_off, v_off, uv_stride;
    uint8_t comp_off[4], comp_len[4];   /* red, green, blue, alpha */
} Plane;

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
        return cm[IPU_TRI_CUR_BUF + ch * 2 / 32] >> (ch * 2 % 32) & 3;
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

static uint32_t yuv(int y, int u, int v)
{
    int c = 298 * (y - 16) + 128, r, g, b;

    r = (c + 409 * (v - 128)) >> 8;
    g = (c - 100 * (u - 128) - 208 * (v - 128)) >> 8;
    b = (c + 516 * (u - 128)) >> 8;
    return 0xff000000 | (r < 0 ? 0 : MIN(r, 255)) << 16 |
           (g < 0 ? 0 : MIN(g, 255)) << 8 | (b < 0 ? 0 : MIN(b, 255));
}

static void read_mem(hwaddr addr, void *buf, size_t len)
{
    if (dma_memory_read(&address_space_memory, addr, buf, len,
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        memset(buf, 0, len);
    }
}

/* One line of a plane as ARGB 8888 */
static void fetch_line(const Plane *p, unsigned y, uint32_t *out)
{
    uint8_t line[0x4000 + 8], u[0x2000], v[0x2000];
    hwaddr row = p->base + (hwaddr)y * p->stride;
    unsigned w = MIN(p->width, 4096);

    switch (p->format) {
    case 7:                             /* RGB, packed as described */
        read_mem(row, line, w * p->bpp / 8);
        for (unsigned x = 0; x < w; x++) {
            unsigned bytes = p->bpp / 8;
            uint32_t raw = 0, c[4];

            for (unsigned i = 0; i < bytes; i++) {      /* big endian */
                raw = raw << 8 | line[x * bytes + (bytes - 1 - i)];
            }
            raw <<= 32 - p->bpp;
            for (unsigned i = 0; i < 4; i++) {
                uint32_t f = raw << p->comp_off[i] >> (32 - p->comp_len[i]);

                f <<= 8 - p->comp_len[i];
                c[i] = f | f >> p->comp_len[i];
            }
            out[x] = (p->bpp == 32 ? c[3] : 0xff) << 24 | c[0] << 16 |
                     c[1] << 8 | c[2];
        }
        break;
    case 8:                             /* YUYV */
    case 10:                            /* UYVY */
        read_mem(row, line, w * 2);
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *q = line + (x & ~1) * 2;
            bool uyvy = p->format == 10;

            out[x] = yuv(line[x * 2 + uyvy], q[uyvy ? 0 : 1], q[uyvy ? 2 : 3]);
        }
        break;
    case 1:                             /* 4:2:2 planar */
    case 2:                             /* 4:2:0 planar */
    case 4:                             /* 4:2:0, U and V interleaved */
        read_mem(row, line, w);
        row = p->base + (hwaddr)(p->format == 1 ? y : y / 2) * p->uv_stride;
        if (p->format == 4) {
            read_mem(row + p->u_off, u, MIN(w, sizeof(u)));
        } else {
            read_mem(row + p->u_off, u, w / 2);
            read_mem(row + p->v_off, v, w / 2);
        }
        for (unsigned x = 0; x < w; x++) {
            out[x] = p->format == 4 ? yuv(line[x], u[x & ~1], u[x | 1])
                                    : yuv(line[x], u[x / 2], v[x / 2]);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ipu: pixel format %u\n", p->format);
        memset(out, 0, w * 4);
    }
}

bool imx6_ipu_size(Imx6IpuState *s, unsigned di, int *width, int *height)
{
    unsigned ch = source(s, di);
    Plane p;

    if (!ch || !get_plane(s, ch, &p)) {
        return false;
    }
    *width = MIN(p.width, 4096);
    *height = p.height;
    return true;
}

void imx6_ipu_render(Imx6IpuState *s, unsigned di, DisplaySurface *surface)
{
    const uint32_t *dp = block(s, SRM);
    uint32_t conf = dp[DP_COM_CONF], ctrl = dp[DP_WIND_CTRL];
    unsigned fx = dp[DP_FG_POS] >> 16 & 0x7ff, fy = dp[DP_FG_POS] & 0x7ff;
    unsigned ch = source(s, di);
    g_autofree uint32_t *fg_line = g_new(uint32_t, 4096);
    g_autofree uint32_t *bg_line = g_new(uint32_t, 4096);
    Plane bg, fg;
    bool overlay;

    if (!ch || !get_plane(s, ch, &bg)) {
        return;
    }
    overlay = ch == CH_BG && foreground(s) && get_plane(s, CH_FG, &fg);
    for (int y = 0; y < surface_height(surface) && y < bg.height; y++) {
        uint32_t *out = surface_data(surface) + y * surface_stride(surface);
        int w = MIN(surface_width(surface), bg.width);

        fetch_line(&bg, y, bg_line);
        if (overlay && y >= fy && y < fy + fg.height) {
            fetch_line(&fg, y - fy, fg_line);
            for (unsigned x = fx; x < w && x < fx + fg.width; x++) {
                uint32_t f = fg_line[x - fx], b = bg_line[x], mix = 0;
                uint32_t graphics = conf & DP_GWSEL ? f : b;
                unsigned a = conf & DP_GWAM ? ctrl >> 24 : graphics >> 24;

                if ((conf & DP_GWCKE) && !((graphics ^ ctrl) & 0xffffff)) {
                    a = 0;
                }
                /* alpha is that of the graphics plane, the other is under */
                a += a >> 7;
                for (unsigned i = 0; i < 24; i += 8) {
                    uint32_t g = graphics >> i & 0xff;
                    uint32_t o = (conf & DP_GWSEL ? b : f) >> i & 0xff;

                    mix |= (g * a + o * (256 - a)) >> 8 << i;
                }
                bg_line[x] = mix;
            }
        }
        memcpy(out, bg_line, w * 4);
    }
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

static void ipu_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Imx6IpuState *s = opaque;

    if (offset < IDMAC) {
        cm_write(s, offset / 4 % CM_REGS, value);
    } else {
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
