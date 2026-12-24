/*
 * SGX530 (OMAP3730) as the QNX driver of the CMC firmware uses it: a functional replacement of the
 * GPU microkernel and of the rasterizer, around an interpreter of the shader core's programs.
 *
 * The driver starts the microkernel, posts commands to a ring in GPU memory and rings a doorbell
 * (EVENT_KICK). The model answers the handshake, walks the rings through the GPU page tables and
 * executes the 2D "transfer" commands of the PVR2D library, which is all that the compositor
 * (screen) needs. What a transfer does with its textures is in a small program for the shader core
 * (USSE); usse/ decodes and runs it for each pixel that is not like one before. 3D (OpenGL ES) kicks are
 * reported and not drawn. What is not known here is never drawn as something else: the target stays as
 * it was, and the log has it once, without any -d item for it.
 *
 * Answers that are constants of this model and not results: the revision, the version and the structure sizes
 * that the microkernel reports (sgx_version, those of the driver of firmware 18.45.01), and the entry points.
 *
 * Like the GPU this works beside the CPU, in a thread of its own: a kick returns at once, the interrupt
 * comes when the work is done, a soft reset ends it, and it stands still while the machine is stopped.
 * The thread must never take the main lock: whoever ends or stops it holds that and waits. An access to
 * an address without RAM would take it, inside of QEMU, also where nothing is. So all of them say that
 * they want memory only (ram_only) and go through address_space_read and _rw, which heed that before
 * they lock; address_space_ldl and its like do not.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "qemu/lockable.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/qdev-properties.h"
#include "hw/irq.h"
#include "system/runstate.h"
#include "omap3.h"
#define Type UsseType            /* the name is taken by QOM */
#include "usse/isa.h"
#undef Type

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Sgx, OMAP3_SGX)

#define R_SOFT_RESET   0x080
#define R_EVENT_STATUS 0x12c
#define R_EVENT_ENABLE 0x130
#define R_EVENT_CLEAR  0x134
#define R_KICKER_BASE  0xac4
#define R_EVENT_KICK   0xac8
#define R_USE_BASE     0xa0c
#define R_PDS_BASE     0xab8
#define R_TASK_COUNT   0xb10
#define R_PAGE_DIR     0xc84
#define EVENT_SW       0x4000

struct Omap3Sgx {
    SysBusDevice parent;
    MemoryRegion io;
    qemu_irq irq;
    MemoryRegion *memory;           /* property: what the GPU reaches */
    AddressSpace as;
    uint32_t reg[0x10000 / 4];

    QemuThread thread;
    QEMUBH *done_bh;
    QemuMutex lock;
    QemuCond work, idle;
    /* under the lock */
    bool kicked, busy, done;
    struct SgxJob { uint32_t pd, kicker, pds, use; } next;      /* registers at the time of the kick */
    bool cancel;                    /* atomic; the thread gives up at the next line of a picture */
    uint32_t tasks;                 /* atomic: commands and lines of pictures done, runs of the timer task */
    bool stopped;                   /* the machine is; atomic for a look without the lock */
    bool parked;                    /* the thread stands still in the middle of its work, for that */
    bool started;                   /* the microkernel runs: from the first kick to the reset */
    int64_t idle_since;             /* virtual ms */
    /* of the thread; others change it only while that is idle */
    struct SgxJob job;
    uint32_t control;               /* GPU address of the microkernel's control block */
    struct { const char *what; uint32_t w[4]; } seen[64];
    unsigned n_seen;
};

/* Something that is not drawn: in the log once, whatever -d says */
static void sgx_unknown_why(Omap3Sgx *s, const char *what, const uint32_t *w, int n, const char *why)
{
    uint32_t v[4] = { 0 };

    memcpy(v, w, MIN(n, 4) * 4);
    for (int i = 0; i < s->n_seen; i++) {
        if (s->seen[i].what == what && !memcmp(s->seen[i].w, v, sizeof(v))) {
            return;
        }
    }
    if (s->n_seen < ARRAY_SIZE(s->seen)) {
        s->seen[s->n_seen].what = what;
        memcpy(s->seen[s->n_seen++].w, v, sizeof(v));
        qemu_log("sgx: %s: %08x %08x %08x %08x%s%s\n", what, v[0], v[1], v[2], v[3], *why ? ", " : "", why);
    }
}

static void sgx_unknown(Omap3Sgx *s, const char *what, const uint32_t *w, int n)
{
    sgx_unknown_why(s, what, w, n, "");
}

/*
 * The thread asks this after each piece of work, at the latest after a line of a picture: true if it is to give up.
 * It waits here while the machine is stopped.
 */
static bool sgx_ended(Omap3Sgx *s)
{
    if (qatomic_read(&s->stopped)) {
        QEMU_LOCK_GUARD(&s->lock);
        s->parked = true;
        qemu_cond_signal(&s->idle);
        while (s->stopped && !qatomic_read(&s->cancel)) {
            qemu_cond_wait(&s->work, &s->lock);
        }
        s->parked = false;
    }
    return qatomic_read(&s->cancel);
}

/* --- GPU memory: two level page tables, 4 KiB pages, 28 bit addresses --- */

static const MemTxAttrs ram_only = { .memory = 1 };

static uint32_t phys_ldl(Omap3Sgx *s, hwaddr a)
{
    uint32_t v;
    return address_space_read(&s->as, a, ram_only, &v, 4) == MEMTX_OK ? le32_to_cpu(v) : 0;
}

static bool gpu_page(Omap3Sgx *s, uint32_t pd, uint32_t va, hwaddr *pa)
{
    uint32_t e = phys_ldl(s, (pd & ~0xfffu) + ((va >> 22) & 0x3ff) * 4);
    if (e & 1) {
        e = phys_ldl(s, (e & ~0xfffu) + ((va >> 12) & 0x3ff) * 4);
    }
    *pa = (e & ~0xfffu) | (va & 0xfff);
    return e & 1;
}

static bool gpu_rw(Omap3Sgx *s, uint32_t pd, uint32_t va, void *buf, uint32_t len, bool write)
{
    uint8_t *p = buf;
    while (len) {
        uint32_t n = MIN(len, 0x1000 - (va & 0xfff));
        hwaddr pa;
        if (!gpu_page(s, pd, va, &pa)) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: page fault at %08x (directory %08x)\n", va, pd);
            if (!write) {
                memset(p, 0, len);
            }
            return false;
        }
        if (address_space_rw(&s->as, pa, ram_only, p, n, write) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: no memory at %08x (GPU address %08x)\n", (unsigned)pa, va);
            if (!write) {
                memset(p, 0, len);
            }
            return false;
        }
        p += n;
        va += n;
        len -= n;
    }
    return true;
}

static uint32_t gpu_ldl(Omap3Sgx *s, uint32_t pd, uint32_t va)
{
    uint32_t v = 0;
    gpu_rw(s, pd, va, &v, 4, false);
    return le32_to_cpu(v);
}

static void gpu_stl(Omap3Sgx *s, uint32_t pd, uint32_t va, uint32_t v)
{
    v = cpu_to_le32(v);
    gpu_rw(s, pd, va, &v, 4, true);
}

static bool gpu_words(Omap3Sgx *s, uint32_t pd, uint32_t va, uint32_t *w, int n)
{
    bool ok = gpu_rw(s, pd, va, w, n * 4, false);
    for (int i = 0; i < n; i++) {
        w[i] = le32_to_cpu(w[i]);
    }
    return ok;
}

/* --- pixels: everything is converted to and from 8888 with alpha on top --- */

enum { TEX_A8 = 0, TEX_L8 = 1, TEX_4444 = 2, TEX_1555 = 4, TEX_565 = 5, TEX_A8L8 = 7,
       TEX_8888 = 0xc, TEX_RAW32 = 0xe, TEX_YUYV = 0x1c, TEX_UYVY = 0x1d };
enum { PBE_8888 = 0, PBE_565 = 3, PBE_1555 = 4, PBE_4444 = 5, PBE_A8L8 = 7, PBE_8 = 8,
       PBE_RAW32 = 0xb };

#define X4(v) (((v) & 15) * 17)
#define X5(v) (((v) & 31) << 3 | ((v) & 31) >> 2)
#define X6(v) (((v) & 63) << 2 | ((v) & 63) >> 4)
#define ARGB(a, r, g, b) ((uint32_t)(a) << 24 | (uint32_t)(r) << 16 | (g) << 8 | (b))

static int tex_bytes(int fmt)
{
    switch (fmt) {
    case TEX_A8: case TEX_L8: return 1;
    case TEX_4444: case TEX_1555: case TEX_565: case TEX_A8L8: case TEX_YUYV: case TEX_UYVY:
        return 2;
    case TEX_8888: case TEX_RAW32: return 4;
    default: return 0;
    }
}

/*
 * One byte for each pixel comes in two kinds. The driver sets bit 30 of the state for alpha pictures, which it copies
 * as they are, and not for the indices of a palette, which its program takes from the lowest byte.
 */
static uint32_t tex_decode(int fmt, bool alpha, const uint8_t *row, int x)
{
    uint32_t v;
    switch (fmt) {
    case TEX_A8:
        return alpha ? ARGB(row[x], 0, 0, 0) : row[x];
    case TEX_L8:
        return ARGB(255, row[x], row[x], row[x]);
    case TEX_4444:
        v = lduw_le_p(row + x * 2);
        return ARGB(X4(v >> 12), X4(v >> 8), X4(v >> 4), X4(v));
    case TEX_1555:
        v = lduw_le_p(row + x * 2);
        return ARGB(v >> 15 ? 255 : 0, X5(v >> 10), X5(v >> 5), X5(v));
    case TEX_565:
        v = lduw_le_p(row + x * 2);
        return ARGB(255, X5(v >> 11), X6(v >> 5), X5(v));
    case TEX_A8L8:
        v = lduw_le_p(row + x * 2);
        return ARGB(v >> 8, v & 255, v & 255, v & 255);
    case TEX_YUYV:
    case TEX_UYVY: {
        /* YUYV in memory for the first, UYVY for the second [driver]; video range BT.601 */
        const uint8_t *p = row + (x & ~1) * 2;
        int o = fmt == TEX_UYVY;
        int y = (p[(x & 1) * 2 + o] - 16) * 298, u = p[1 - o] - 128, w = p[3 - o] - 128;
        int r = (y + 409 * w + 128) >> 8, g = (y - 100 * u - 208 * w + 128) >> 8;
        int b = (y + 516 * u + 128) >> 8;
        return ARGB(255, MAX(0, MIN(r, 255)), MAX(0, MIN(g, 255)), MAX(0, MIN(b, 255)));
    }
    default:
        return ldl_le_p(row + x * 4);
    }
}

static int pbe_bytes(int fmt)
{
    switch (fmt) {
    case PBE_8: return 1;
    case PBE_565: case PBE_1555: case PBE_4444: case PBE_A8L8: return 2;
    case PBE_8888: case PBE_RAW32: return 4;
    default: return 0;
    }
}

static void pbe_put(int fmt, uint8_t *row, int x, uint32_t c)
{
    uint32_t a = c >> 24, r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
    switch (fmt) {
    case PBE_8: row[x] = a; break;
    case PBE_565: stw_le_p(row + x * 2, (r >> 3) << 11 | (g >> 2) << 5 | b >> 3); break;
    case PBE_1555:
        stw_le_p(row + x * 2, (a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3); break;
    case PBE_4444:
        stw_le_p(row + x * 2, (a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4); break;
    case PBE_A8L8: stw_le_p(row + x * 2, a << 8 | r); break;
    default: stl_le_p(row + x * 4, c); break;
    }
}

/* --- transfer commands --- */

#define MAX_LAYERS 3            /* the two bits of the command can hold no more */
#define MAX_CONSTANTS 16        /* secondary attributes that a transfer sets */

typedef struct {
    int fmt, w, h, x0, y0, x1, y1;                      /* the part that was read */
    uint32_t *px;
} Image;

static uint32_t use_address(Omap3Sgx *s, uint32_t w)
{
    return ((w & 0xf0) << 11 | (w & 0x7ff00) >> 4 | (w & 0xf) << 19) +
        ((s->job.use & 0xffffff) << 8);
}

static bool image_read(Omap3Sgx *s, uint32_t pd, const uint32_t *t, const float uv[3][2], Image *im)
{
    uint32_t words = (t[0] >> 3 & 0x3f) << 3 | (t[0] >> 18 & 7) << 9 | (t[0] >> 1 & 3) << 12 |
        t[1] >> 29 | (t[1] >> 23 & 1) << 14;
    int bpp, stride = (words + 1) * 4;
    float u0, u1, v0, v1;

    im->fmt = t[1] >> 24 & 0x1f;
    im->w = (t[1] >> 12 & 0x7ff) + 1;
    im->h = (t[1] & 0x7ff) + 1;
    bpp = tex_bytes(im->fmt);
    if (!bpp || !(t[0] & 0x80000000)) {
        sgx_unknown(s, "texture not supported, nothing drawn", (uint32_t[]){ t[0], t[1] }, 2);
        return false;
    }
    u0 = MIN(uv[0][0], MIN(uv[1][0], uv[2][0])), u1 = MAX(uv[0][0], MAX(uv[1][0], uv[2][0]));
    v0 = MIN(uv[0][1], MIN(uv[1][1], uv[2][1])), v1 = MAX(uv[0][1], MAX(uv[1][1], uv[2][1]));
    im->x0 = MAX(0, MIN((int)(u0 * im->w) - 1, im->w - 1)) & ~1;
    im->y0 = MAX(0, MIN((int)(v0 * im->h) - 1, im->h - 1));
    im->x1 = MAX(im->x0 + 1, MIN((int)(u1 * im->w) + 2, im->w));
    im->y1 = MAX(im->y0 + 1, MIN((int)(v1 * im->h) + 2, im->h));

    int n = im->x1 - im->x0;
    g_autofree uint8_t *row = g_malloc((n + 1) * bpp);
    im->px = g_new(uint32_t, (size_t)n * (im->y1 - im->y0));
    for (int y = im->y0; y < im->y1 && !sgx_ended(s); y++) {
        gpu_rw(s, pd, (t[2] & ~3u) + y * stride + im->x0 * bpp, row, ((n + 1) & ~1) * bpp, false);
        for (int x = 0; x < n; x++) {
            im->px[(size_t)(y - im->y0) * n + x] = tex_decode(im->fmt, t[0] >> 30 & 1, row, x);
        }
    }
    return true;
}

static int image_x(const Image *im, int x)
{
    return MAX(im->x0, MIN(x, im->x1 - 1));
}

static int image_y(const Image *im, int y)
{
    return MAX(im->y0, MIN(y, im->y1 - 1));
}

static uint32_t image_at(const Image *im, int x, int y)
{
    return im->px[(size_t)(image_y(im, y) - im->y0) * (im->x1 - im->x0) + image_x(im, x) - im->x0];
}

static uint32_t image_sample(const Image *im, float u, float v, bool linear)
{
    u *= im->w;
    v *= im->h;
    if (!linear) {
        return image_at(im, floorf(u), floorf(v));
    }
    u -= 0.5f;
    v -= 0.5f;
    int x = floorf(u), y = floorf(v), fx = (u - x) * 256, fy = (v - y) * 256;
    uint32_t a = image_at(im, x, y), b = image_at(im, x + 1, y);
    uint32_t c = image_at(im, x, y + 1), d = image_at(im, x + 1, y + 1), r = 0;
    for (int i = 0; i < 32; i += 8) {
        uint32_t t = (a >> i & 255) * (256 - fx) + (b >> i & 255) * fx;
        uint32_t w = (c >> i & 255) * (256 - fx) + (d >> i & 255) * fx;
        r |= ((t * (256 - fy) + w * fy) >> 16) << i;
    }
    return r;
}

/* --- the programs of the data sequencer (PDS) --- */

/*
 * They hand constants on: a transfer has one that sets the secondary attributes and one for each pixel. The
 * driver puts constants before the code (in the order of the memory: 8 words of the first bank, 8 of the
 * second, 8 of the first and so on). An instruction gives a unit a pair of words of the first bank and one
 * of the second. What the fields mean is seen by comparing the instructions of the driver's programs for one
 * to three textures and one to seven constants with the places where it puts those.
 */
#define PDS_HALT    0xaf000000
#define PDS_PAIR(w) ((w) >> 18 & 0x1f)                      /* which pair of the first bank */
#define PDS_WORD(w) (((w) >> 13 & 1) * 2 + ((w) >> 7 & 1))  /* which word of the second one */
#define PDS_OP(w, varies) ((w) & ~(0x1fu << 18 | (varies)))

typedef struct {
    bool task;                                          /* a shader program follows */
    uint32_t use;                                       /* where */
    uint32_t constant[MAX_CONSTANTS];
    int iterators, textures;
    uint32_t iterator[MAX_LAYERS], texture[MAX_LAYERS][3];
} Pds;

static bool pds_run(Omap3Sgx *s, uint32_t pd, uint32_t where, Pds *p)
{
    uint32_t data[32], base = s->job.pds + ((where & 0xffffff) << 4), size = (where >> 26) * 4, w = 0;

    memset(p, 0, sizeof(*p));
    if (size > ARRAY_SIZE(data)) {
        sgx_unknown(s, "PDS program not known, nothing drawn", &where, 1);
        return false;
    }
    if (!gpu_words(s, pd, base, data, size)) {
        return false;
    }
    for (int i = 0; i < 16; i++) {
        if (!gpu_words(s, pd, base + (size + i) * 4, &w, 1)) {
            return false;
        }
        if (w == PDS_HALT) {
            return true;
        }
        uint32_t pair = (PDS_PAIR(w) & 3) * 2 + (PDS_PAIR(w) >> 2) * 16, word = 8 + PDS_WORD(w);
        if (pair + 1 >= size) {
            break;
        }
        if (PDS_OP(w, 0) == 0x07000206 && !(data[pair + 1] & ~0xff00u) &&
            data[pair + 1] >> 8 < MAX_CONSTANTS) {      /* a secondary attribute: value, number */
            p->constant[data[pair + 1] >> 8] = data[pair];
        } else if (PDS_OP(w, 0x800) == 0x07000002 && p->iterators < MAX_LAYERS) {   /* iterate */
            p->iterator[p->iterators++] = data[pair + (w >> 11 & 1)];
        } else if (PDS_OP(w, 0x2080) == 0x07000304 && word < size && p->textures < MAX_LAYERS) {
            uint32_t *t = p->texture[p->textures++];    /* the texture for it */
            t[0] = data[pair], t[1] = data[pair + 1], t[2] = data[word];
        } else if (PDS_OP(w, 0) == 0x07000305 && word < size && !p->task) {     /* the shader program */
            p->task = true;
            p->use = data[pair];
        } else {
            break;
        }
    }
    sgx_unknown(s, "PDS instruction not known, nothing drawn", &w, 1);
    return false;
}

/* --- pixel programs --- */

/*
 * What a program puts out depends on what goes in, and pictures have few different pixels beside each other:
 * the results are kept, and the program runs once for each input.
 */
#define KEPT 1024               /* a power of two */
#define LINE_STEPS (1 << 20)    /* instructions that a line of a picture may take */

typedef struct {
    Omap3Sgx *s;
    uint32_t pd;
    Program program;
    int inputs;
    uint32_t constant[MAX_CONSTANTS];
    Image palette;              /* the texture whose state is in the constants, once the program asks for it */
    unsigned steps;
    struct { uint32_t in[MAX_LAYERS], out; bool valid; } kept[KEPT];
} Shader;

typedef struct {
    Omap3Sgx *s;
    uint32_t pd;
} CodeSource;

static bool shader_read(void *opaque, uint32_t address, uint32_t *word)
{
    CodeSource *from = opaque;

    return gpu_words(from->s, from->pd, address, word, 1);
}

static bool shader_load(Omap3Sgx *s, uint32_t pd, uint32_t address, Program *program)
{
    CodeSource from = { s, pd };
    UsseError e;
    char why[160];
    bool ok = usse_load_core(USSE_SGX530, address, 0, shader_read, &from, program, &e);

    if (!ok && e.unmapped) {
        return false;                                   /* the log has the page fault */
    }
    for (int i = 0; ok && i < program->count; i++) {
        const Insn *in = &program->insn[i];

        if (!usse_supported(in, why)) {
            g_strlcpy(e.reason, why, sizeof(e.reason));
            ok = false;
        } else if (in->parts && in->part[0].dst.bank == USSE_SECONDARY_ATTR) {
            g_strlcpy(e.reason, "writes to the constants", sizeof(e.reason));
            ok = false;
        }
        e.code = in->code;
    }
    if (!ok) {
        sgx_unknown_why(s, "pixel program not known, nothing drawn", (uint32_t[]){ e.code, e.code >> 32 }, 2,
                        e.reason);
        usse_unload(program);
    }
    return ok;
}

static bool shader_sample(Cpu *cpu, int state, const float at[2], int lod, const float level[4], float texel[4])
{
    static const float whole[3][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 } };
    Shader *shader = cpu->opaque;
    uint32_t c;

    if (state != 0 || lod || !(at[0] >= -16 && at[0] <= 16 && at[1] >= -16 && at[1] <= 16)) {
        return false;
    }
    if (!shader->palette.px && !image_read(shader->s, shader->pd, shader->constant, whole, &shader->palette)) {
        return false;
    }
    c = image_sample(&shader->palette, at[0], at[1], false);
    for (int i = 0; i < 4; i++) {
        texel[i] = (c >> i * 8 & 255) / 255.0f;
    }
    return true;
}

static bool shader_run(Shader *shader, const uint32_t *in, uint32_t *out)
{
    uint32_t hash = (in[0] * 0x9e3779b1u ^ in[1] * 0x85ebca77u ^ in[2] * 0xc2b2ae3du) >> 22;
    typeof(shader->kept[0]) *kept = &shader->kept[hash % KEPT];

    if (!kept->valid || memcmp(kept->in, in, sizeof(kept->in))) {
        uint32_t pa[MAX_LAYERS];
        UsseError e;
        Cpu cpu = { .pa = pa, .pa_words = shader->inputs, .sa = shader->constant, .sa_words = MAX_CONSTANTS,
                    .sample = shader_sample, .opaque = shader, .steps = &shader->steps };

        memcpy(pa, in, sizeof(pa));
        if (!usse_run(&shader->program, &cpu, &e)) {
            sgx_unknown_why(shader->s, "pixel program stopped, drawing not finished",
                            (uint32_t[]){ e.code, e.code >> 32 }, 2, e.reason);
            return false;
        }
        memcpy(kept->in, in, sizeof(kept->in));
        kept->out = cpu.o[0];
        kept->valid = true;
    }
    *out = kept->out;
    return true;
}

/* --- a transfer --- */

typedef struct {
    Image im;
    float uv[3][2];             /* at three corners of the rectangle */
    bool linear;
    int *column;                /* if u depends on x alone and v on y alone: the column of the picture for each x */
    uint32_t *texel;            /* of the present line */
} Layer;

/* The texels of n pixels from x on, in line y. x, y: from the corner of the rectangle, whose size is w * h */
static void layer_line(Layer *l, int x, int n, int y, float w, float h)
{
    float (*uv)[2] = l->uv, fy = (y + 0.5f) / h;

    if (!l->linear && uv[1][1] == uv[0][1] && uv[2][0] == uv[0][0]) {
        const uint32_t *line = &l->im.px[(size_t)(image_y(&l->im, floorf((uv[0][1] + fy * (uv[2][1] - uv[0][1])) *
                                                                         l->im.h)) - l->im.y0) *
                                         (l->im.x1 - l->im.x0)];
        if (!l->column) {
            l->column = g_new(int, n);
            for (int i = 0; i < n; i++) {
                float fx = (x + i + 0.5f) / w;
                l->column[i] = image_x(&l->im, floorf((uv[0][0] + fx * (uv[1][0] - uv[0][0])) * l->im.w)) - l->im.x0;
            }
        }
        for (int i = 0; i < n; i++) {
            l->texel[i] = line[l->column[i]];
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        float fx = (x + i + 0.5f) / w;
        l->texel[i] = image_sample(&l->im, uv[0][0] + fx * (uv[1][0] - uv[0][0]) + fy * (uv[2][0] - uv[0][0]),
                                   uv[0][1] + fx * (uv[1][1] - uv[0][1]) + fy * (uv[2][1] - uv[0][1]), l->linear);
    }
}

/* The registers that an end of tile program loads for the pixel back end: five immediates */
static bool pbe_state(Omap3Sgx *s, uint32_t pd, uint32_t address, uint32_t *pbe)
{
    uint32_t code[10];
    char why[160];
    Insn in;

    if (!gpu_words(s, pd, address, code, 10)) {
        return false;
    }
    for (int i = 0; i < 5; i++) {
        if (!usse_decode_core(USSE_SGX530, address + i * 8, (uint64_t)code[i * 2 + 1] << 32 | code[i * 2], &in,
                              why) || in.kind != K_LIMM || in.pred != P_ALWAYS) {
            sgx_unknown(s, "end of tile program not known, nothing drawn", &code[i * 2], 2);
            return false;
        }
        pbe[i] = in.imm;
    }
    return true;
}

/*
 * A row to the target. The back end can turn the picture by 90, 180 or 270 degrees, within the clip rectangle's size
 * rounded up to whole tiles of 16 pixels (found with the driver's rotations: their results are right with that).
 */
static void target_write(Omap3Sgx *s, uint32_t pd, uint32_t dst, int stride, int bpp, int turn, int w, int h,
                         int x, int y, int n, uint8_t *row)
{
    if (!turn) {
        gpu_rw(s, pd, dst + y * stride + x * bpp, row, n * bpp, true);
        return;
    }
    w = ROUND_UP(w, 16);
    h = ROUND_UP(h, 16);
    for (int i = 0; i < n; i++, x++) {
        int tx = turn == 1 ? h - 1 - y : turn == 2 ? w - 1 - x : y;
        int ty = turn == 1 ? x : turn == 2 ? h - 1 - y : w - 1 - x;
        gpu_rw(s, pd, dst + ty * stride + tx * bpp, row + i * bpp, bpp, true);
    }
}

static void sgx_draw(Omap3Sgx *s, uint32_t pd, const uint32_t *cmd, Shader *shader, Layer *layer)
{
    uint32_t vtx[3 + 3 * 2 * MAX_LAYERS + 8], ev, pbe[5];
    uint32_t va = (cmd[6] & 0xfff00000) + ((cmd[0] & 0x1ffffff) << 4);
    int layers = cmd[0] >> 25 & 3;
    Pds first, each;

    /* where it goes */
    if (!gpu_words(s, pd, cmd[0xf] + cmd[9], &ev, 1) || !pbe_state(s, pd, use_address(s, ev), pbe)) {
        return;
    }
    int fmt = pbe[2] >> 28, bpp = pbe_bytes(fmt), stride = ((pbe[4] & 0x3fff) + 1) * 2 * bpp;
    int cx0 = pbe[0] & 0xfff, cy0 = pbe[0] >> 12 & 0xfff;
    int cx1 = (pbe[1] & 0xfff) + 1, cy1 = (pbe[1] >> 12 & 0xfff) + 1;
    uint32_t dst = pbe[3] & ~3u;
    int turn = pbe[3] & 3;
    if (!bpp || (pbe[2] >> 26 & 3)) {
        sgx_unknown(s, "target not supported, nothing drawn", (uint32_t[]){ pbe[2], pbe[4] }, 2);
        return;
    }

    /* what is drawn: a rectangle given by three corners, with its programs */
    if (!gpu_words(s, pd, va, vtx, 3 + layers * 6 + 8) ||
        !pds_run(s, pd, vtx[0], &first) || !pds_run(s, pd, vtx[2], &each)) {
        return;
    }
    const uint32_t *pos = vtx + 3 + layers * 6 + 2;
    int x0 = (int)(pos[0] >> 20) - 0x400, y0 = (int)(pos[0] >> 4 & 0xfff) - 0x400;
    int x1 = (int)(pos[2] >> 20) - 0x400, y1 = (int)(pos[4] >> 4 & 0xfff) - 0x400;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    float w = x1 - x0, h = y1 - y0;
    bool ok = each.task && each.iterators == layers && each.textures == layers && !first.iterators &&
        !first.textures;
    for (int i = 0; ok && i < layers; i++) {
        /* texture i at coordinate set i, the texel to primary attribute i; 0x800 marks the last one */
        ok = each.iterator[i] == (0xf000 | (i == layers - 1) << 11 | i);
    }
    if (!ok) {
        sgx_unknown(s, "inputs of the pixel program not known, nothing drawn", each.iterator, 3);
        return;
    }

    memcpy(shader->constant, first.constant, sizeof(first.constant));
    if (first.task) {                                   /* it can change the constants, before all pixels */
        Cpu cpu = { .pa = shader->constant, .pa_words = MAX_CONSTANTS, .steps = &shader->steps };
        Program program;
        UsseError e;

        if (!shader_load(s, pd, use_address(s, first.use), &program)) {
            return;
        }
        shader->steps = LINE_STEPS;
        ok = usse_run(&program, &cpu, &e);
        usse_unload(&program);
        if (!ok) {
            sgx_unknown_why(s, "program for the constants stopped, nothing drawn",
                            (uint32_t[]){ e.code, e.code >> 32 }, 2, e.reason);
            return;
        }
    }
    if (!shader_load(s, pd, use_address(s, each.use), &shader->program)) {
        return;
    }
    for (int k = 0; k < layers; k++) {
        Layer *l = &layer[k];

        for (int i = 0; i < 3; i++) {
            memcpy(l->uv[i], &vtx[3 + (i * layers + k) * 2], 8);
            if (!(fabsf(l->uv[i][0]) <= 16 && fabsf(l->uv[i][1]) <= 16)) {
                sgx_unknown(s, "texture coordinates not supported, nothing drawn", (uint32_t *)l->uv[i], 2);
                return;
            }
        }
        if (!image_read(s, pd, each.texture[k], l->uv, &l->im)) {
            return;
        }
        l->linear = (each.texture[k][0] & 0x1400) &&
            (fabsf(fabsf(l->uv[1][0] - l->uv[0][0]) * l->im.w - w) > 0.01f ||
             fabsf(fabsf(l->uv[2][1] - l->uv[0][1]) * l->im.h - h) > 0.01f) && l->uv[1][1] == l->uv[0][1];
    }

    int bx0 = MAX(x0, cx0), bx1 = MIN(x1, cx1), by0 = MAX(y0, cy0), by1 = MIN(y1, cy1);
    qemu_log_mask(LOG_UNIMP, "sgx: %d textures, %d instructions, %08x %dx%d fmt %x -> %08x fmt %x stride %d "
                  "(%d,%d)-(%d,%d) constants %08x %08x\n", layers, shader->program.count,
                  each.texture[0][2] & ~3, layer[0].im.w, layer[0].im.h, layer[0].im.fmt, dst, fmt, stride,
                  bx0, by0, bx1, by1, shader->constant[0], shader->constant[1]);
    if (bx1 <= bx0) {
        by1 = by0;
    }
    g_autofree uint8_t *row = g_malloc(MAX(stride, MAX(bx1 - bx0, 0) * bpp) + 16);
    uint32_t in[MAX_LAYERS] = { 0 }, c = 0;
    bool known = false;                         /* c is the result for in */
    shader->inputs = layers;
    for (int k = 0; k < layers; k++) {
        layer[k].texel = g_new(uint32_t, MAX(bx1 - bx0, 1));
    }
    for (int y = by0; y < by1 && (turn || bx1 * bpp <= stride) && !sgx_ended(s); y++) {
        shader->steps = LINE_STEPS;
        for (int k = 0; k < layers; k++) {
            layer_line(&layer[k], bx0 - x0, bx1 - bx0, y - y0, w, h);
        }
        for (int x = 0; x < bx1 - bx0; x++) {
            for (int k = 0; k < layers; k++) {
                known &= in[k] == layer[k].texel[x];
                in[k] = layer[k].texel[x];
            }
            if (!known && !shader_run(shader, in, &c)) {
                return;
            }
            known = true;
            pbe_put(fmt, row, x, c);
        }
        target_write(s, pd, dst, stride, bpp, turn, cx1, cy1, bx0, y, bx1 - bx0, row);
        qatomic_inc(&s->tasks);
    }
}

static void sgx_blit(Omap3Sgx *s, uint32_t pd, const uint32_t *cmd)
{
    g_autofree Shader *shader = g_new0(Shader, 1);
    Layer layer[MAX_LAYERS] = { 0 };

    shader->s = s;
    shader->pd = pd;
    sgx_draw(s, pd, cmd, shader, layer);
    usse_unload(&shader->program);
    g_free(shader->palette.px);
    for (int k = 0; k < MAX_LAYERS; k++) {
        g_free(layer[k].im.px);
        g_free(layer[k].column);
        g_free(layer[k].texel);
    }
}

static void sync_done(Omap3Sgx *s, uint32_t pd, uint32_t addr, uint32_t pending)
{
    if (addr) {
        gpu_stl(s, pd, addr, pending + 1);
    }
}

#define TRANSFER_RING 0x10000

/*
 * Flags of a transfer command, named as in the public kernel driver. A copy onto itself takes two commands by way of
 * a buffer. The driver counts them as one: the first says NO_SYNC_UPDATE and names what waits, the second
 * KEEP_PENDING and names nothing (SGXSubmitTransferKM leaves its addresses out). So the first is only begun when the
 * second is there, and both together are complete.
 */
enum { TQ_NO_SYNC_UPDATE = 1, TQ_KEEP_PENDING = 2, TQ_DUMMY = 0x20 };

static void sgx_transfer(Omap3Sgx *s, uint32_t ctx)
{
    uint32_t c[5], ptr[2], cmd[0x4a], first[0x4a] = { 0 }, done = 0;

    if (!gpu_words(s, s->job.pd, ctx, c, 5) || !gpu_words(s, c[1], c[4], ptr, 2)) {
        return;
    }
    while (ptr[0] != ptr[1]) {
        uint32_t pd = c[1], at = c[3] + ptr[1], size;
        if ((ptr[0] | ptr[1]) >= TRANSFER_RING || !gpu_words(s, pd, at, cmd, 0x4a)) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: transfer ring %08x, pointers %x %x\n", c[3], ptr[0], ptr[1]);
            return;
        }
        size = cmd[0x1a];
        done += size;
        if (!size || size & 3 || size >= TRANSFER_RING || done > TRANSFER_RING) {
            /* the read pointer would never meet the write pointer */
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: transfer command of %#x bytes, ring dropped\n", size);
            gpu_stl(s, pd, c[4] + 4, ptr[0]);
            return;
        }
        if ((cmd[0x1b] & TQ_NO_SYNC_UPDATE) && ((ptr[1] + size) & (TRANSFER_RING - 1)) == ptr[0]) {
            return;
        }
        if (!(cmd[0x1b] & TQ_DUMMY)) {
            sgx_blit(s, pd, cmd);
        }
        if (sgx_ended(s)) {
            return;
        }
        smp_wmb();                              /* the picture before the word that says it is complete */
        /* let the waiting parties go on: sources, targets, the two queues, status words */
        const uint32_t *sync = cmd[0x1b] & TQ_KEEP_PENDING ? first : cmd;
        if (cmd[0x1b] & TQ_NO_SYNC_UPDATE) {
            memcpy(first, cmd, sizeof(first));
        } else {
            for (int i = 0; i < MIN(sync[0x1c], 4); i++) {
                sync_done(s, pd, sync[0x1e + i * 4], sync[0x1d + i * 4]);
            }
            for (int i = 0; i < MIN(sync[0x2d], 2); i++) {
                sync_done(s, pd, sync[0x31 + i * 4], sync[0x30 + i * 4]);
            }
        }
        sync_done(s, pd, cmd[0x37], cmd[0x36]);
        sync_done(s, pd, cmd[0x3b], cmd[0x3a]);
        for (int i = 0; i < MIN(cmd[0x3e], 4); i++) {
            if (cmd[0x3f + i * 2]) {
                gpu_stl(s, pd, cmd[0x3f + i * 2], cmd[0x40 + i * 2]);
            }
        }
        ptr[1] = (ptr[1] + size) & (TRANSFER_RING - 1);
        gpu_stl(s, pd, c[4] + 4, ptr[1]);
    }
}

/* --- microkernel --- */

/* entry points the driver was given for its commands */
enum { UK_POWER = 0x1e6, UK_TRANSFER = 0x20d, UK_TA = 0x22c, UK_CLEANUP = 0x25d,
       UK_INVALIDATE = 0x29b, UK_PROCESS = 0x2a1, UK_MISC = 0x2d1 };
enum { HOST_INIT = 0, HOST_POWER = 4, HOST_CLEANUP = 8, HOST_INVALIDATE = 12 };

static void sgx_or(Omap3Sgx *s, uint32_t pd, uint32_t a, uint32_t bits)
{
    gpu_stl(s, pd, a, gpu_ldl(s, pd, a) | bits);
}

/* build and structure sizes that the driver compares with its own */
static void sgx_version(Omap3Sgx *s, uint32_t pd, uint32_t a)
{
    static const uint32_t sizes[] = { 0x24c, 0x1a0, 0x450, 0xac, 0x88, 0x48, 0x3c, 0x148, 0x2c,
                                      0x6c, 0x70, 0x40, 0x20 };
    gpu_stl(s, pd, a + 0x0c, 0x10610);
    gpu_stl(s, pd, a + 0x10, 0xf89);
    gpu_stl(s, pd, a + 0x1c, 0x6001c);
    for (int i = 0; i < ARRAY_SIZE(sizes); i++) {
        gpu_stl(s, pd, a + 0x28 + i * 4, sizes[i]);
    }
    sgx_or(s, pd, a, 1);
}

/* The interrupt to the CPU, by way of the main loop */
static void sgx_done(Omap3Sgx *s)
{
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        s->done = true;
    }
    qemu_bh_schedule(s->done_bh);
}

static void sgx_work(Omap3Sgx *s)
{
    uint32_t pd = s->job.pd, kicker = s->job.kicker;
    bool idle = true;
    uint32_t host, ccb, ctl, w, r;

    /* the control block begins with its own address; the driver allocates it after the kicker */
    for (uint32_t a = (kicker + 31) & ~31u; !s->control && a < kicker + 0x1000; a += 32) {
        if (gpu_ldl(s, pd, a) == a) {
            s->control = a;
        }
    }
    if (!s->control || gpu_ldl(s, pd, s->control) != s->control) {
        qemu_log_mask(LOG_UNIMP, "sgx: no control block near %08x\n", kicker);
        s->control = 0;
        return;
    }
    host = gpu_ldl(s, pd, s->control + 4);
    ctl = gpu_ldl(s, pd, s->control + 8);
    ccb = gpu_ldl(s, pd, s->control + 0x68);
    if (!(gpu_ldl(s, pd, host + HOST_INIT) & 1)) {
        gpu_stl(s, pd, host + HOST_INIT, 1);
    }

    w = gpu_ldl(s, pd, ctl) & 0xff;
    for (r = gpu_ldl(s, pd, ctl + 4) & 0xff; r != w && !sgx_ended(s); r = (r + 1) & 0xff) {
        uint32_t c[8];
        gpu_words(s, pd, ccb + r * 32, c, 8);
        switch (c[0]) {
        case UK_TRANSFER:
            sgx_transfer(s, c[3]);
            break;
        case UK_POWER:
            if (c[3] == 1 || c[3] == 2) {
                gpu_stl(s, pd, host + HOST_POWER, gpu_ldl(s, pd, host + HOST_POWER) |
                        (c[3] == 1 ? 8 : 4));
            }
            break;
        case UK_CLEANUP:
            sgx_or(s, pd, host + HOST_CLEANUP, 1);
            break;
        case UK_INVALIDATE:
            sgx_or(s, pd, host + HOST_INVALIDATE, 1);
            break;
        case UK_PROCESS:
            break;
        case UK_MISC:
            sgx_version(s, pd, c[3]);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "sgx: command %x %08x %08x %08x %08x %08x\n", c[0], c[1], c[2], c[3], c[4], c[5]);
            sgx_unknown(s, c[0] == UK_TA ? "3D, not drawn" : "command not known", c, 1);
            break;
        }
        qatomic_inc(&s->tasks);
        if (sgx_ended(s)) {
            return;
        }
        gpu_stl(s, pd, ctl + 4, (r + 1) & 0xff);
        sgx_done(s);
        idle = false;
    }
    if (idle) {                         /* a kick without a command is answered too */
        sgx_done(s);
    }
}

/*
 * The driver resets a GPU whose task counter stands still. It counts here what was done, and the timer task that the
 * microkernel starts for itself each millisecond while it waits. A thread that hangs shows a counter that stands.
 */
static uint32_t sgx_timer_tasks(Omap3Sgx *s)            /* under the lock */
{
    return s->started && !s->busy ? qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) - s->idle_since : 0;
}

static void *sgx_thread(void *opaque)
{
    Omap3Sgx *s = opaque;

    rcu_register_thread();
    for (;;) {
        WITH_QEMU_LOCK_GUARD(&s->lock) {
            s->busy = false;
            s->idle_since = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
            qemu_cond_signal(&s->idle);
            while (!s->kicked || s->stopped) {
                qemu_cond_wait(&s->work, &s->lock);
            }
            s->kicked = false;
            qatomic_add(&s->tasks, sgx_timer_tasks(s));
            s->busy = true;
            s->job = s->next;
        }
        sgx_work(s);
    }
    return NULL;
}

/* Ends what the thread does, at the latest after a line of a picture, and forgets it */
static void sgx_stop(Omap3Sgx *s)
{
    qatomic_set(&s->cancel, true);
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        s->kicked = false;
        qemu_cond_signal(&s->work);             /* it may be parked */
        while (s->busy) {
            qemu_cond_wait(&s->idle, &s->lock);
        }
        qatomic_add(&s->tasks, sgx_timer_tasks(s));
        s->started = false;
        s->done = false;
        s->control = 0;
    }
    qatomic_set(&s->cancel, false);
}

/* The machine goes on, or stops: then nobody writes to its memory any more */
static void sgx_vm_state(void *opaque, bool running, RunState state)
{
    Omap3Sgx *s = opaque;

    QEMU_LOCK_GUARD(&s->lock);
    qatomic_set(&s->stopped, !running);
    qemu_cond_signal(&s->work);
    while (!running && s->busy && !s->parked) {
        qemu_cond_wait(&s->idle, &s->lock);
    }
}

static void sgx_update(Omap3Sgx *s)
{
    qemu_set_irq(s->irq, !!(s->reg[R_EVENT_STATUS / 4] & s->reg[R_EVENT_ENABLE / 4]));
}

static void sgx_done_bh(void *opaque)
{
    Omap3Sgx *s = opaque;

    WITH_QEMU_LOCK_GUARD(&s->lock) {
        if (s->done) {
            s->reg[R_EVENT_STATUS / 4] |= EVENT_SW;
            s->done = false;
        }
    }
    sgx_update(s);
}

static void sgx_kick(Omap3Sgx *s)
{
    QEMU_LOCK_GUARD(&s->lock);
    s->next = (struct SgxJob) { s->reg[R_PAGE_DIR / 4], s->reg[R_KICKER_BASE / 4], s->reg[R_PDS_BASE / 4],
                                s->reg[R_USE_BASE / 4] };
    if (!s->started) {
        s->started = true;
        s->idle_since = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    }
    s->kicked = true;
    qemu_cond_signal(&s->work);
}

static uint64_t sgx_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Sgx *s = opaque;
    switch (a) {
    case 0x14:                      /* revision 1.2.5 */
        return 0x00010205;
    case R_TASK_COUNT: {
        QEMU_LOCK_GUARD(&s->lock);
        return qatomic_read(&s->tasks) + sgx_timer_tasks(s);
    }
    }
    return s->reg[a / 4];
}

static void sgx_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Sgx *s = opaque;

    switch (a) {
    case R_EVENT_CLEAR:
        s->reg[R_EVENT_STATUS / 4] &= ~v;
        break;
    case R_SOFT_RESET:
        if (v) {
            sgx_stop(s);
        }
        s->reg[a / 4] = v;
        break;
    case R_KICKER_BASE:                 /* another microkernel */
        sgx_stop(s);
        s->reg[a / 4] = v;
        break;
    case R_EVENT_KICK:
        if (v & 1) {
            sgx_kick(s);
        }
        break;
    default:
        s->reg[a / 4] = v;
        break;
    }
    sgx_update(s);
}

static const MemoryRegionOps sgx_ops = {
    .read = sgx_read, .write = sgx_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sgx_reset(DeviceState *dev)
{
    Omap3Sgx *s = OMAP3_SGX(dev);
    sgx_stop(s);
    memset(s->reg, 0, sizeof(s->reg));
    sgx_update(s);
}

static void sgx_realize(DeviceState *dev, Error **errp)
{
    Omap3Sgx *s = OMAP3_SGX(dev);

    if (!s->memory) {
        error_setg(errp, "omap3-sgx: the memory property is not set");
        return;
    }
    address_space_init(&s->as, s->memory, "omap3-sgx");
    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->work);
    qemu_cond_init(&s->idle);
    s->done_bh = qemu_bh_new(sgx_done_bh, s);
    s->busy = true;
    s->stopped = !runstate_is_running();
    qemu_add_vm_change_state_handler(sgx_vm_state, s);
    qemu_thread_create(&s->thread, "sgx", sgx_thread, s, QEMU_THREAD_DETACHED);
}

static void sgx_init(Object *obj)
{
    Omap3Sgx *s = OMAP3_SGX(obj);
    memory_region_init_io(&s->io, obj, &sgx_ops, s, "omap3-sgx", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property sgx_props[] = {
    DEFINE_PROP_LINK("memory", Omap3Sgx, memory, TYPE_MEMORY_REGION, MemoryRegion *),
};

static void sgx_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->realize = sgx_realize;
    device_class_set_props(DEVICE_CLASS(oc), sgx_props);
    device_class_set_legacy_reset(DEVICE_CLASS(oc), sgx_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

static const TypeInfo sgx_types[] = {
    {
        .name = TYPE_OMAP3_SGX, .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap3Sgx), .instance_init = sgx_init,
        .class_init = sgx_class_init,
    },
};
DEFINE_TYPES(sgx_types)
