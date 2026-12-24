/*
 * i.MX6 VPU (Chips&Media CODA960): register interface of the BIT processor,
 * with its VP8 decoder.
 *
 * The BIT processor runs firmware that the guest downloads. The model does not
 * execute that code; it carries out the commands that the code implements, and
 * libvpx decodes the pictures. Without downloaded code nothing answers. The
 * version number in the reply is taken from the downloaded code.
 *
 * Commands: firmware version, sequence start and end, frame buffers, picture,
 * buffer flush. Codecs other than VP8, the encoder, tiled frame buffers and
 * rotation are logged and fail.
 *
 * Sources: Linux drivers/media/platform/coda (registers, order of the frame
 * buffer table), the player in the firmware (what it reads back).
 * GUESSED: time per command, number of frame buffers asked for (one per VP8
 * reference and one to decode into).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "qom/object.h"
#include "dma_ram.h"
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>

#define TYPE_IMX6_VPU "imx6-vpu"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6VpuState, IMX6_VPU)

#define VPU_SIZE        0x3c000
#define CODE_WORDS      4096            /* 16 bit each, in the chip */
#define INSTANCES       4
#define MAX_FRAMES      32

enum {
    CODE_RUN = 0x000, CODE_DOWN = 0x004, INT_CLEAR = 0x00c, INT_STATUS = 0x010,
    CODE_RESET = 0x014, CUR_PC = 0x018, SW_RESET = 0x024,
    SW_RESET_STATUS = 0x034,
    PARA_BUF = 0x108, STREAM_CTRL = 0x10c, FRAME_MEM_CTRL = 0x110,
    STREAM_PARAM = 0x114, RD_PTR = 0x120, WR_PTR = 0x124, DISPLAY_FLAGS = 0x150,
    BUSY = 0x160, RUN_COMMAND = 0x164, RUN_INDEX = 0x168, RUN_CODEC = 0x16c,
    INT_ENABLE = 0x170, INT_REASON = 0x174, RUN_AUX = 0x178,
    /* sequence start */
    SEQ_BB_START = 0x180, SEQ_BB_SIZE = 0x184, SEQ_SUCCESS = 0x1c0,
    SEQ_SRC_SIZE = 0x1c4, SEQ_FRAME_NEED = 0x1cc, SEQ_FRAME_DELAY = 0x1d0,
    SEQ_ERR_REASON = 0x1e0, SEQ_RATE_NR = 0x1e4, SEQ_RATE_DR = 0x1e8,
    /* frame buffers */
    FB_NUM = 0x180, FB_STRIDE = 0x184,
    /* picture */
    PIC_ROT_MODE = 0x180, PIC_ROT_Y = 0x188, PIC_ROT_CB = 0x18c,
    PIC_ROT_CR = 0x190, PIC_OPTION = 0x194, PIC_ROT_STRIDE = 0x1b8,
    PIC_SIZE = 0x1bc, PIC_FRAME_NUM = 0x1c0, PIC_FRAME_IDX = 0x1c4,
    PIC_ERR_MB = 0x1c8, PIC_TYPE = 0x1cc, PIC_SUCCESS = 0x1d8,
    PIC_CUR_IDX = 0x1dc,
    /* version */
    FW_VERSION = 0x1c0, FW_CODE_REV = 0x1c4,
};

enum {
    CMD_SEQ_INIT = 1, CMD_SEQ_END = 2, CMD_PIC_RUN = 3, CMD_SET_FRAME_BUF = 4,
    CMD_DEC_BUF_FLUSH = 8, CMD_FIRMWARE_GET = 15,
};

enum { CODEC_VPX = 7, AUX_VP8 = 2 };
enum { INT_BIT_BUF_EMPTY = 14 };
enum { STREAM_END = 1 << 2 };

/* The decoder is made for 1080p; a compressed picture is never that long */
enum { MAX_W = 1920, MAX_H = 1088, MAX_PICTURE = 4 << 20 };

typedef struct VpuInstance {
    bool open;
    vpx_codec_ctx_t codec;
    uint32_t start, size;               /* ring buffer of the stream */
    uint32_t y[MAX_FRAMES], cb[MAX_FRAMES], cr[MAX_FRAMES];
    unsigned frames, stride, next, count;
} VpuInstance;

struct Imx6VpuState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    qemu_irq irq;
    QEMUTimer done;
    uint32_t regs[0x200 / 4];
    uint16_t code[CODE_WORDS];
    bool running, waiting;              /* waiting: for more of the stream */
    VpuInstance inst[INSTANCES];
};

#define REG(s, a) ((s)->regs[(a) / 4])

/* ---- stream ---- */

static uint32_t stream_level(Imx6VpuState *s, VpuInstance *v)
{
    uint32_t rd = REG(s, RD_PTR), wr = REG(s, WR_PTR);

    return v->size ? (wr + v->size - rd) % v->size : 0;
}

static void stream_peek(Imx6VpuState *s, VpuInstance *v, uint32_t skip,
                        uint8_t *to, uint32_t n)
{
    uint32_t at = (REG(s, RD_PTR) - v->start + skip) % v->size;
    uint32_t first = MIN(n, v->size - at);

    ram_read(v->start + at, to, first);
    ram_read(v->start, to + first, n - first);
}

static void stream_skip(Imx6VpuState *s, VpuInstance *v, uint32_t n)
{
    REG(s, RD_PTR) = v->start + (REG(s, RD_PTR) - v->start + n) % v->size;
}

/* ---- pictures ---- */

static void store_plane(uint32_t to, uint32_t stride, const uint8_t *from,
                        int from_stride, unsigned width, unsigned height)
{
    for (unsigned y = 0; y < height; y++) {
        ram_write(to + y * stride, from + y * from_stride,
                                  width);
    }
}

static void store_picture(Imx6VpuState *s, const vpx_image_t *img, uint32_t y,
                          uint32_t cb, uint32_t cr, uint32_t stride)
{
    unsigned w = img->d_w, h = img->d_h, cw = (w + 1) / 2, ch = (h + 1) / 2;

    store_plane(y, stride, img->planes[0], img->stride[0], w, h);
    if (REG(s, FRAME_MEM_CTRL) & 4) {   /* Cb and Cr take turns */
        g_autofree uint8_t *line = g_malloc(cw * 2);

        for (unsigned i = 0; i < ch; i++) {
            const uint8_t *u = img->planes[1] + i * img->stride[1];
            const uint8_t *v = img->planes[2] + i * img->stride[2];

            for (unsigned x = 0; x < cw; x++) {
                line[x * 2] = u[x];
                line[x * 2 + 1] = v[x];
            }
            ram_write(cb + i * stride, line, cw * 2);
        }
    } else {
        store_plane(cb, stride / 2, img->planes[1], img->stride[1], cw, ch);
        store_plane(cr, stride / 2, img->planes[2], img->stride[2], cw, ch);
    }
}

/* A frame buffer that is not on display, or -1 */
static int free_frame(Imx6VpuState *s, VpuInstance *v)
{
    for (unsigned i = 0; i < v->frames; i++) {
        unsigned n = (v->next + i) % v->frames;

        if (!(REG(s, DISPLAY_FLAGS) & (1u << n))) {
            v->next = (n + 1) % v->frames;
            return n;
        }
    }
    return -1;
}

/* False: the picture is not complete in the ring buffer yet */
static bool picture(Imx6VpuState *s, VpuInstance *v)
{
    uint32_t level = stream_level(s, v), len;
    bool end = REG(s, STREAM_PARAM) & STREAM_END;
    g_autofree uint8_t *data = NULL;
    uint8_t head[12];
    vpx_codec_iter_t iter = NULL;
    vpx_codec_stream_info_t info = { };
    vpx_image_t *img;
    int n;

    REG(s, PIC_SUCCESS) = 0;
    REG(s, PIC_ERR_MB) = 0;
    REG(s, PIC_CUR_IDX) = REG(s, PIC_FRAME_IDX) = -1;
    if (level >= sizeof(head)) {
        stream_peek(s, v, 0, head, sizeof(head));
        len = ldl_le_p(head);
    }
    if (level >= sizeof(head) && len > MAX_PICTURE) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: picture of %u bytes\n", len);
        return true;
    }
    if (level < sizeof(head) || len > level - sizeof(head)) {
        REG(s, PIC_SUCCESS) = end;      /* with no picture: end of the film */
        return end;
    }
    n = free_frame(s, v);
    if (n < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: all frame buffers in use\n");
        return true;
    }
    data = g_malloc(len);
    stream_peek(s, v, sizeof(head), data, len);
    stream_skip(s, v, sizeof(head) + len);
    info.sz = sizeof(info);
    if (vpx_codec_peek_stream_info(vpx_codec_vp8_dx(), data, len, &info) ==
        VPX_CODEC_OK && info.is_kf && (info.w > MAX_W || info.h > MAX_H)) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: picture of %ux%u\n", info.w,
                      info.h);
        return true;
    }
    if (vpx_codec_decode(&v->codec, data, len, NULL, 0) != VPX_CODEC_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: picture %u: %s\n", v->count,
                      vpx_codec_error(&v->codec));
        return true;
    }
    REG(s, PIC_SUCCESS) = 1;
    REG(s, PIC_TYPE) = len ? data[0] & 1 : 1;       /* 0 for a key frame */
    REG(s, PIC_FRAME_NUM) = v->count++;
    REG(s, PIC_CUR_IDX) = n;
    img = vpx_codec_get_frame(&v->codec, &iter);
    if (!img) {                         /* a frame that is not to be shown */
        REG(s, PIC_FRAME_IDX) = -3;
        return true;
    }
    REG(s, PIC_SIZE) = img->d_w << 16 | img->d_h;
    store_picture(s, img, v->y[n], v->cb[n], v->cr[n], v->stride);
    if (REG(s, PIC_ROT_MODE) & 0x10) {
        if (REG(s, PIC_ROT_MODE) & 0xf) {
            qemu_log_mask(LOG_UNIMP, "vpu: rotation mode 0x%x\n",
                          REG(s, PIC_ROT_MODE));
        }
        store_picture(s, img, REG(s, PIC_ROT_Y), REG(s, PIC_ROT_CB),
                      REG(s, PIC_ROT_CR), REG(s, PIC_ROT_STRIDE));
    }
    REG(s, PIC_FRAME_IDX) = n;
    REG(s, DISPLAY_FLAGS) |= 1u << n;
    return true;
}

/* ---- commands ---- */

static void close_instance(VpuInstance *v)
{
    if (v->open) {
        vpx_codec_destroy(&v->codec);
    }
    memset(v, 0, sizeof(*v));
}

/* The stream has the headers of an IVF file */
static void sequence_start(Imx6VpuState *s, VpuInstance *v)
{
    uint8_t head[32];

    REG(s, SEQ_SUCCESS) = 0;
    REG(s, SEQ_ERR_REASON) = 0;
    if (REG(s, RUN_CODEC) != CODEC_VPX || REG(s, RUN_AUX) != AUX_VP8) {
        qemu_log_mask(LOG_UNIMP, "vpu: codec %u, variant %u\n",
                      REG(s, RUN_CODEC), REG(s, RUN_AUX));
        return;
    }
    close_instance(v);
    v->start = REG(s, SEQ_BB_START);
    v->size = REG(s, SEQ_BB_SIZE) * 1024;
    if (stream_level(s, v) < sizeof(head)) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: no sequence header\n");
        return;
    }
    stream_peek(s, v, 0, head, sizeof(head));
    if (memcmp(head, "DKIF", 4) || memcmp(head + 8, "VP80", 4)) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: not a VP8 stream\n");
        return;
    }
    if (vpx_codec_dec_init(&v->codec, vpx_codec_vp8_dx(), NULL, 0)) {
        qemu_log_mask(LOG_GUEST_ERROR, "vpu: libvpx does not start\n");
        return;
    }
    v->open = true;
    stream_skip(s, v, lduw_le_p(head + 6));
    REG(s, SEQ_SRC_SIZE) = lduw_le_p(head + 12) << 16 | lduw_le_p(head + 14);
    REG(s, SEQ_RATE_NR) = ldl_le_p(head + 16);
    REG(s, SEQ_RATE_DR) = ldl_le_p(head + 20);
    REG(s, SEQ_FRAME_NEED) = 4;
    REG(s, SEQ_FRAME_DELAY) = 0;
    REG(s, SEQ_SUCCESS) = 1;
}

static void set_frames(Imx6VpuState *s, VpuInstance *v)
{
    uint32_t t[MAX_FRAMES * 3 + 1];

    v->frames = MIN(REG(s, FB_NUM), MAX_FRAMES);
    v->stride = REG(s, FB_STRIDE);
    if (REG(s, FRAME_MEM_CTRL) & 0x600) {
        qemu_log_mask(LOG_UNIMP, "vpu: tiled frame buffers, mode 0x%x\n",
                      REG(s, FRAME_MEM_CTRL));
    }
    ram_read(REG(s, PARA_BUF), t, sizeof(t) & ~7);
    for (unsigned i = 0; i < v->frames; i++) {
        /* the table is in 64 bit words, high half first */
        v->y[i] = le32_to_cpu(t[(i * 3) ^ 1]);
        v->cb[i] = le32_to_cpu(t[(i * 3 + 1) ^ 1]);
        v->cr[i] = le32_to_cpu(t[(i * 3 + 2) ^ 1]);
    }
}

/* The code stores two constants, joined, in the version register */
static void firmware_version(Imx6VpuState *s)
{
    REG(s, FW_VERSION) = 0;
    REG(s, FW_CODE_REV) = 0;
    for (unsigned i = 0; i + 8 <= CODE_WORDS; i++) {
        const uint16_t *c = s->code + i;

        if (c[0] == 0xe004 && c[2] == 0xae20 && c[3] == 0xe005 &&
            c[5] == 0xe056 && c[6] == 0xe0c2 && c[7] == FW_VERSION / 4) {
            REG(s, FW_VERSION) = (uint32_t)c[1] << 16 | c[4];
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "vpu: no version number in the firmware\n");
}

static void raise_irq(Imx6VpuState *s, unsigned reason)
{
    if (REG(s, INT_ENABLE) & (1u << reason)) {
        REG(s, INT_REASON) |= 1u << reason;
        REG(s, INT_STATUS) = 1;
        qemu_irq_raise(s->irq);
    }
}

static void vpu_done(void *opaque)
{
    Imx6VpuState *s = opaque;
    unsigned cmd = REG(s, RUN_COMMAND);
    VpuInstance *v = &s->inst[REG(s, RUN_INDEX) % INSTANCES];

    switch (cmd) {
    case CMD_SEQ_INIT:
        sequence_start(s, v);
        break;
    case CMD_SEQ_END:
        close_instance(v);
        break;
    case CMD_SET_FRAME_BUF:
        set_frames(s, v);
        break;
    case CMD_PIC_RUN:
        if (!v->open || !v->frames) {
            qemu_log_mask(LOG_GUEST_ERROR, "vpu: picture without sequence\n");
            REG(s, PIC_SUCCESS) = 0;
        } else if (!picture(s, v)) {
            s->waiting = true;          /* stays busy */
            raise_irq(s, INT_BIT_BUF_EMPTY);
            return;
        }
        break;
    case CMD_DEC_BUF_FLUSH:
        REG(s, RD_PTR) = REG(s, WR_PTR);
        break;
    case CMD_FIRMWARE_GET:
        firmware_version(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "vpu: command %u\n", cmd);
        break;
    }
    REG(s, BUSY) = 0;
    raise_irq(s, cmd);
}

static void start(Imx6VpuState *s, int64_t ns)
{
    s->waiting = false;
    timer_mod(&s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

/* ---- registers ---- */

static uint64_t vpu_read(void *opaque, hwaddr addr, unsigned size)
{
    Imx6VpuState *s = opaque;

    if (addr >= 0x100 && addr < 0x200) {
        return REG(s, addr);
    }
    switch (addr) {
    case CODE_RUN:
    case INT_STATUS:
    case CODE_RESET:
        return REG(s, addr);
    case CUR_PC:                        /* only zero or not matters */
        return s->running;
    case SW_RESET_STATUS:
        return 0;                       /* resets end at once */
    }
    qemu_log_mask(LOG_UNIMP, "vpu: read 0x%04x\n", (unsigned)addr);
    return 0;
}

static void vpu_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    Imx6VpuState *s = opaque;

    if (addr >= 0x100 && addr < 0x200) {
        REG(s, addr) = value;
        if (addr == RUN_COMMAND && s->running) {
            start(s, value == CMD_PIC_RUN ? 4 * SCALE_MS : 50 * SCALE_US);
        } else if (s->waiting && (addr == WR_PTR || addr == STREAM_PARAM)) {
            start(s, 4 * SCALE_MS);
        }
        return;
    }
    switch (addr) {
    case CODE_RUN:
        REG(s, addr) = value;
        s->running = value & 1;
        if (s->running) {
            REG(s, BUSY) = 0;           /* the code's own start is over */
        }
        break;
    case CODE_DOWN:
        s->code[(value >> 16) % CODE_WORDS] = value;
        break;
    case INT_CLEAR:
        if (value & 1) {
            REG(s, INT_STATUS) = 0;
            qemu_irq_lower(s->irq);
        }
        break;
    case CODE_RESET:
        REG(s, addr) = value;
        break;
    case SW_RESET:
        timer_del(&s->done);
        s->waiting = false;
        REG(s, BUSY) = 0;
        REG(s, INT_STATUS) = REG(s, INT_REASON) = 0;
        qemu_irq_lower(s->irq);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "vpu: write 0x%04x = 0x%08x\n",
                      (unsigned)addr, (unsigned)value);
    }
}

static const MemoryRegionOps vpu_ops = {
    .read = vpu_read,
    .write = vpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void vpu_reset(DeviceState *dev)
{
    Imx6VpuState *s = IMX6_VPU(dev);

    timer_del(&s->done);
    qemu_irq_lower(s->irq);
    memset(s->regs, 0, sizeof(s->regs));
    s->running = s->waiting = false;
    for (unsigned i = 0; i < INSTANCES; i++) {
        close_instance(&s->inst[i]);
    }
}

static void vpu_init(Object *obj)
{
    Imx6VpuState *s = IMX6_VPU(obj);

    memory_region_init_io(&s->io, obj, &vpu_ops, s, "imx6-vpu", VPU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    timer_init_ns(&s->done, QEMU_CLOCK_VIRTUAL, vpu_done, s);
}

static void vpu_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), vpu_reset);
}

static const TypeInfo vpu_info = {
    .name = TYPE_IMX6_VPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6VpuState),
    .instance_init = vpu_init,
    .class_init = vpu_class_init,
};

static void vpu_register_types(void)
{
    type_register_static(&vpu_info);
}

type_init(vpu_register_types)
