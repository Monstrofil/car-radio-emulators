/*
 * A renderer for the SGX544 on the host's CPU, behind the interface of
 * sgx_gpu.h: the front end tells what the guest's words mean, the interpreter
 * runs the guest's own vertex and fragment programs, and triangles are filled
 * here, one after the other.
 *
 * Not done: stencil, depth bias, lines and points, clipping at the near plane.
 * What is met of these is logged and left out.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "isa.h"
#include "numeric.h"
#include "texture.h"

#define MAX_SCENES      8
#define MAX_CACHED      64
#define MAX_SLOTS       12
#define MAX_SIDE        4096
#define THREADS         4
#define THREAD_PIXELS   16384           /* fewer are not worth a thread */
#define SUBPIXEL        256             /* steps in a pixel: assumed */

typedef struct {
    Texture t;
    TexturePlan p;
    uint32_t *texels[TEXTURE_MAX_LEVELS];       /* x in the lowest byte */
    uint32_t *memory;
} Image;

/* A scene: what the kicks up to its last one have drawn */
typedef struct {
    bool open;
    uint32_t id, context;
    unsigned width, height;             /* from pixel 0,0 */
    uint32_t *colour;                   /* the register that programs see */
    float *depth;
    uint8_t *allowed;                   /* by the draws that are masks */
} Scene;

struct SgxGpu {
    SgxHost host;
    Front front;
    uint64_t said[FRONT_MAX_SAID];
    Scene scene[MAX_SCENES];
    unsigned next_scene;
    Image *image[MAX_CACHED];           /* of the command being drawn */
    unsigned images;
    unsigned steps;                     /* left for the command being drawn */
    bool incomplete;                    /* something of it was left out */
    const atomic_bool *cancel;
    SgxStats stats;
};

/*
 * What the interpreter may run for one command: some 1000 instructions for each
 * pixel of the screen. Chosen; nothing of the HMI has reached it.
 */
#define STEPS_PER_COMMAND   400000000

typedef enum { SHADE_RUN, SHADE_COPY, SHADE_OVER } Shade;

/* A fragment program, ready to run */
typedef struct {
    PixelProgram pds;
    Program code;
    Shade shade;
    Image *unit[MAX_UNITS];             /* sampled before it starts */
    unsigned textures;                  /* sampled by the code */
    struct { unsigned reg; Image *image; } texture[USSE_MAX_TEXTURES];
    uint32_t sa[USSE_MAX_SECONDARY];
} Fragment;

typedef struct {
    double x, y, z, w;
    float value[MAX_SLOTS][4];
} Vertex;

static bool read_code(void *opaque, uint32_t address, uint32_t *word)
{
    uint8_t b[4];

    if (!front_read(opaque, address, b, 4)) {
        return false;
    }
    *word = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
    return true;
}

static void say_program(Front *f, const char *stage, const UsseError *e)
{
    front_say(f, SGX_UNKNOWN, "%s program: 0x%08x: %08x %08x: %s", stage,
              e->address, (uint32_t)e->code, (uint32_t)(e->code >> 32),
              e->reason);
}

/* ---- textures ---- */

static void image_free(Image *m)
{
    if (m) {
        free(m->memory);
        free(m);
    }
}

static void convert(const TexturePlan *p, const uint8_t *in, uint32_t *out,
                    size_t count)
{
    for (size_t i = 0; i < count; i++, in += p->host_bytes) {
        uint32_t v = 0;

        for (int c = 0; c < 4; c++) {
            unsigned from = p->channel[c];

            v |= (from == CH_0 ? 0u : from == CH_1 ? 255u : in[from - CH_C0])
                 << (8 * c);
        }
        out[i] = v;
    }
}

static Image *image_new(SgxGpu *gpu, const uint32_t word[4])
{
    Front *f = &gpu->front;
    Image *m = calloc(1, sizeof(*m));
    uint8_t *guest = NULL, *host = NULL;
    size_t texels = 0;

    if (!m || !front_texture(f, word, &m->t) || !texture_plan(f, &m->t, &m->p)) {
        goto fail;
    }
    if (m->p.format != HOST_R8 && m->p.format != HOST_RG8 &&
        m->p.format != HOST_RGBA8) {
        front_say(f, SGX_UNKNOWN, "texture %08x %08x: format is not done",
                  word[0], word[1]);
        goto fail;
    }
    for (unsigned l = 0; l < m->p.levels; l++) {
        texels += (size_t)m->p.level[l].width * m->p.level[l].height;
    }
    guest = malloc(m->p.guest_size);
    host = malloc(m->p.host_size);
    m->memory = malloc(texels * 4);
    if (!guest || !host || !m->memory) {
        goto fail;
    }
    if (!front_read(f, m->t.address, guest, m->p.guest_size)) {
        front_say(f, SGX_GUEST, "texture %08x %08x %08x is not mapped", word[0],
                  word[1], word[2]);
        goto fail;
    }
    texture_unpack(&m->t, &m->p, guest, host);
    texels = 0;
    for (unsigned l = 0; l < m->p.levels; l++) {
        size_t n = (size_t)m->p.level[l].width * m->p.level[l].height;

        m->texels[l] = m->memory + texels;
        convert(&m->p, host + m->p.level[l].host, m->texels[l], n);
        texels += n;
    }
    gpu->stats.textures++;
    gpu->stats.bytes_uploaded += m->p.guest_size;
    free(guest);
    free(host);
    return m;
fail:
    free(guest);
    free(host);
    image_free(m);
    return NULL;
}

/* Guest memory does not change while a command is drawn. */
static Image *find_image(SgxGpu *gpu, const uint32_t word[4])
{
    Image *m;

    for (unsigned i = 0; i < gpu->images; i++) {
        if (!memcmp(gpu->image[i]->t.word, word, 16)) {
            return gpu->image[i];
        }
    }
    if (gpu->images == MAX_CACHED) {
        front_say(&gpu->front, SGX_UNKNOWN, "more than %d textures",
                  MAX_CACHED);
        return NULL;
    }
    m = image_new(gpu, word);
    if (m) {
        gpu->image[gpu->images++] = m;
    }
    return m;
}

static void drop_images(SgxGpu *gpu)
{
    while (gpu->images) {
        image_free(gpu->image[--gpu->images]);
    }
}

static int wrap(int at, int size, unsigned mode)
{
    if (mode == 0) {
        at %= size;
        return at < 0 ? at + size : at;
    }
    if (mode == 1) {
        at %= 2 * size;
        at = at < 0 ? at + 2 * size : at;
        return at < size ? at : 2 * size - 1 - at;
    }
    return at < 0 ? 0 : at >= size ? size - 1 : at;
}

static uint32_t sample(const Image *m, float u, float v, float lod)
{
    int level = m->p.levels > 1 && lod > 0.5f ? (int)(lod + 0.5f) : 0;
    bool linear = lod > 0 ? m->t.min_linear : m->t.mag_linear;
    const uint32_t *texels;
    int w, h, x[2], y[2], fx, fy, ax, ay;
    uint32_t out = 0, t[4];
    double px, py;

    level = level < (int)m->p.levels ? level : (int)m->p.levels - 1;
    texels = m->texels[level];
    w = m->p.level[level].width;
    h = m->p.level[level].height;
    if (!(fabsf(u) < 1e5f && fabsf(v) < 1e5f)) {
        return 0;
    }
    px = (double)u * w;
    py = (double)v * h;
    if (!linear) {
        return texels[wrap((int)floor(py), h, m->t.wrap_t) * w +
                      wrap((int)floor(px), w, m->t.wrap_s)];
    }
    /* fractions of 8 bits */
    fx = (int)floor((px - 0.5) * 256 + 0.5);
    fy = (int)floor((py - 0.5) * 256 + 0.5);
    ax = fx & 255;
    ay = fy & 255;
    x[0] = wrap(fx >> 8, w, m->t.wrap_s);
    y[0] = wrap(fy >> 8, h, m->t.wrap_t);
    if (!(ax | ay)) {
        return texels[y[0] * w + x[0]];
    }
    x[1] = wrap((fx >> 8) + 1, w, m->t.wrap_s);
    y[1] = wrap((fy >> 8) + 1, h, m->t.wrap_t);
    for (int i = 0; i < 4; i++) {
        t[i] = texels[y[i >> 1] * w + x[i & 1]];
    }
    for (int s = 0; s < 32; s += 8) {
        int top = (t[0] >> s & 255) * (256 - ax) + (t[1] >> s & 255) * ax;
        int low = (t[2] >> s & 255) * (256 - ax) + (t[3] >> s & 255) * ax;

        out |= (uint32_t)((top * (256 - ay) + low * ay + 32768) >> 16) << s;
    }
    return out;
}

/* ---- programs ---- */

/* What the common short programs do need not be interpreted. */
static Shade classify(const Program *p)
{
    const Insn *only = NULL;

    for (int at = p->entry, n = 0; at >= 0; n++) {
        const Insn *in = &p->insn[at];

        if (in->kind != K_PHASE && in->kind != K_NOP) {
            if (only) {
                return SHADE_RUN;
            }
            only = in;
        }
        at = in->end ? in->next : at + 1;
        if (p->branches || n > 8) {
            return SHADE_RUN;
        }
    }
    if (!only) {
        return SHADE_RUN;
    }
    switch (only->code) {
    case 0x50a50009a0000000:            /* or o0, pa0, #0 */
    case 0x50850801a0000000:            /* and o0, pa0, #~0 */
        return SHADE_COPY;
    case 0x81848a1d90000000:            /* o0 = pa0 + o0 * (1 - pa0.w) */
        return SHADE_OVER;
    }
    return SHADE_RUN;
}

static bool load_constants(SgxGpu *gpu, uint32_t reference, uint32_t *sa)
{
    Front *f = &gpu->front;
    UsseError error;
    Constants c;

    if (!PDS_WORDS(reference)) {
        return true;                    /* none */
    }
    if (!front_constants(f, reference, &c)) {
        return false;
    }
    for (unsigned i = 0; i < c.copies; i++) {
        if (!front_words(f, c.copy[i].address, sa + c.copy[i].to,
                         c.copy[i].words, "constants")) {
            return false;
        }
    }
    if (c.code && !usse_run_secondary(c.code, c.code_base, read_code, f, sa,
                                      USSE_MAX_SECONDARY, &gpu->steps,
                                      &error)) {
        say_program(f, "secondary", &error);
        return false;
    }
    return true;
}

static void fragment_free(Fragment *g)
{
    if (g) {
        usse_unload(&g->code);
        free(g);
    }
}

static Fragment *fragment_new(SgxGpu *gpu, uint32_t primary, uint32_t secondary)
{
    Front *f = &gpu->front;
    Fragment *g = calloc(1, sizeof(*g));
    bool samples = false;
    UsseError error;

    if (!g || !front_pixel_program(f, primary, &g->pds) ||
        !load_constants(gpu, secondary, g->sa)) {
        fragment_free(g);
        return NULL;
    }
    if (!usse_load(g->pds.code, g->pds.code_base, read_code, f, &g->code,
                   &error)) {
        say_program(f, "fragment", &error);
        fragment_free(g);
        return NULL;
    }
    gpu->stats.programs++;
    g->shade = classify(&g->code);
    for (unsigned i = 0; i < g->pds.textures; i++) {
        g->unit[i] = find_image(gpu, g->pds.texture[i]);
        if (!g->unit[i]) {
            fragment_free(g);
            return NULL;
        }
    }
    for (unsigned i = 0; i < g->code.count; i++) {
        samples |= g->code.insn[i].kind == K_SAMPLE;
    }
    if (samples) {
        UsseReflection r;

        if (!usse_reflect(&g->code, &r, &error)) {
            say_program(f, "fragment", &error);
            fragment_free(g);
            return NULL;
        }
        for (unsigned i = 0; i < r.textures; i++) {
            Image *m = r.texture[i].bank == USSE_SECONDARY_ATTR
                       ? find_image(gpu, g->sa + r.texture[i].reg) : NULL;

            if (!m) {
                front_say(f, SGX_UNKNOWN, "fragment program 0x%08x: texture %u",
                          g->pds.code, i);
                fragment_free(g);
                return NULL;
            }
            g->texture[i].reg = r.texture[i].reg;
            g->texture[i].image = m;
            g->textures++;
        }
    }
    return g;
}

static bool sample_in_code(Cpu *cpu, int state, const float at[2], int mode,
                           float level, float texel[4])
{
    const Fragment *g = cpu->opaque;

    for (unsigned i = 0; i < g->textures; i++) {
        if (g->texture[i].reg == (unsigned)state) {
            uint32_t v = sample(g->texture[i].image, at[0], at[1],
                                mode == 2 ? level : 0);

            for (int c = 0; c < 4; c++) {
                texel[c] = (v >> (8 * c) & 255) / 255.0f;
            }
            return true;
        }
    }
    return false;
}

/* "count" components as the program finds them in its registers */
static void store(uint32_t *reg, UsseFormat format, const float v[4],
                  unsigned count)
{
    uint64_t c10 = 0;

    switch (format) {
    case USSE_F32:
        for (unsigned c = 0; c < count; c++) {
            reg[c] = bits_from_f32(v[c]);
        }
        break;
    case USSE_F16:
        reg[0] = f16_from_f32(v[0]) | f16_from_f32(v[1]) << 16;
        if (count > 2) {
            reg[1] = f16_from_f32(v[2]) | f16_from_f32(v[3]) << 16;
        }
        break;
    case USSE_U8:
        reg[0] = 0;
        for (int c = 0; c < 4; c++) {
            reg[0] |= (uint32_t)scaled_from_f32(v[c], 0, 1, 255) << (8 * c);
        }
        break;
    case USSE_C10:
        for (int c = 0; c < 4; c++) {
            c10 |= (uint64_t)(scaled_from_f32(v[c], -2, 2, 255) & 0x3ff)
                   << (10 * c);
        }
        reg[0] = c10;
        reg[1] = c10 >> 32;
        break;
    }
}

/* ---- pixels ---- */

/* The three vertices of a triangle, or of a parallelogram to fill */
typedef struct {
    Scene *s;
    const Fragment *g;                  /* NULL: no colour */
    uint32_t isp;                       /* word A */
    bool mask, allow;
    bool inside;                        /* only pixels of the triangle */
    bool affine;
    Vertex v[3];
    int64_t x[3], y[3], area;
    int left, top, right, bottom;
    float lod[USSE_MAX_INPUTS];
    UsseError error;
    bool failed;
} Fill;

typedef struct {
    Fill *f;
    int top, bottom;
    unsigned steps;
} Band;

static bool depth_passes(unsigned function, float z, float old)
{
    return (function & 1 && z < old) || (function & 2 && z == old) ||
           (function & 4 && z > old) || function == 7;
}

static void interpolate(const Fill *f, unsigned slot, const double b[3],
                        double w, float out[4])
{
    for (int c = 0; c < 4; c++) {
        out[c] = (b[0] * f->v[0].value[slot][c] + b[1] * f->v[1].value[slot][c] +
                  b[2] * f->v[2].value[slot][c]) * w;
    }
}

static void prepare(const Fill *f, uint32_t *pa, const double linear[3])
{
    const PixelProgram *p = &f->g->pds;
    double b[3] = { linear[0], linear[1], linear[2] }, w = 1;

    if (!f->affine) {
        for (int i = 0; i < 3; i++) {
            b[i] /= f->v[i].w;
        }
        w = 1 / (b[0] + b[1] + b[2]);
    }
    for (unsigned i = 0; i < p->inputs; i++) {
        const UsseInput *in = &p->input[i];
        float v[4];

        interpolate(f, in->slot, in->linear ? linear : b, in->linear ? 1 : w,
                    v);
        if (in->projected) {
            v[0] /= v[3];
            v[1] /= v[3];
        }
        if (in->sampled) {
            uint32_t t = sample(f->g->unit[in->unit], v[0], v[1], f->lod[i]);

            if (in->format == USSE_U8) {
                pa[in->reg] = t;
                continue;
            }
            for (int c = 0; c < 4; c++) {
                v[c] = (t >> (8 * c) & 255) / 255.0f;
            }
            store(pa + in->reg, in->format, v, 4);
        } else {
            store(pa + in->reg, in->format, v, in->components);
        }
    }
}

static uint32_t over(uint32_t s, uint32_t d)
{
    unsigned keep = 255 - (s >> 24);
    uint32_t out = 0;

    for (int c = 0; c < 32; c += 8) {
        unsigned v = ((s >> c & 255) * 255 + (d >> c & 255) * keep + 127) / 255;

        out |= (v > 255 ? 255 : v) << c;
    }
    return out;
}

static void *fill_rows(void *opaque)
{
    Band *band = opaque;
    Fill *f = band->f;
    Scene *s = f->s;
    uint32_t pa[USSE_MAX_REGS + 8] = { 0 };
    Cpu *cpu = calloc(1, sizeof(*cpu));
    unsigned function = ISP_DEPTH_FUNC(f->isp);
    bool keeps_depth = f->isp & ISP_NO_DEPTH_WRITE;

    if (!cpu) {
        f->failed = true;
        return NULL;
    }
    cpu->pa = pa;
    cpu->pa_words = USSE_MAX_REGS;
    cpu->sa = f->g ? (uint32_t *)f->g->sa : NULL;
    cpu->sa_words = f->g ? USSE_MAX_SECONDARY : 0;
    cpu->steps = &band->steps;
    cpu->sample = sample_in_code;
    cpu->opaque = (void *)f->g;
    for (int y = band->top; y < band->bottom; y++) {
        int64_t py = (int64_t)y * SUBPIXEL + SUBPIXEL / 2;

        for (int x = f->left; x < f->right; x++) {
            int64_t px = (int64_t)x * SUBPIXEL + SUBPIXEL / 2, e[3];
            size_t at = (size_t)y * s->width + x;
            bool outside = false;
            double b[3];
            float z;

            for (int i = 0; i < 3; i++) {
                int j = (i + 1) % 3, k = (i + 2) % 3;
                int64_t dx = f->x[k] - f->x[j], dy = f->y[k] - f->y[j];

                e[i] = dx * (py - f->y[j]) - dy * (px - f->x[j]);
                /* a pixel on an edge belongs to the left or top one */
                outside |= e[i] < 0 || (!e[i] && !(dy < 0 || (!dy && dx > 0)));
            }
            if ((f->inside && outside) || (!f->mask && !s->allowed[at])) {
                continue;
            }
            for (int i = 0; i < 3; i++) {
                b[i] = (double)e[i] / f->area;
            }
            z = b[0] * f->v[0].z + b[1] * f->v[1].z + b[2] * f->v[2].z;
            if (!depth_passes(function, z, s->depth[at])) {
                continue;
            }
            if (f->mask) {
                s->allowed[at] = f->allow;
                continue;
            }
            if (f->g) {
                prepare(f, pa, b);
                switch (f->g->shade) {
                case SHADE_COPY:
                    s->colour[at] = pa[0];
                    break;
                case SHADE_OVER:
                    s->colour[at] = over(pa[0], s->colour[at]);
                    break;
                default:
                    cpu->o[0] = s->colour[at];
                    cpu->killed = false;
                    if (!usse_run(&f->g->code, cpu, &f->error)) {
                        f->failed = true;
                        free(cpu);
                        return NULL;
                    }
                    if (cpu->killed) {
                        continue;
                    }
                    s->colour[at] = cpu->o[0];
                }
            }
            if (!keeps_depth) {
                s->depth[at] = z;
            }
        }
    }
    free(cpu);
    return NULL;
}

/* log2 of texels per pixel along a side, for the choice of the level */
static float find_lod(const Fill *f, const UsseInput *in)
{
    const Image *m = in->sampled ? f->g->unit[in->unit] : NULL;
    const Vertex *v = f->v;
    double du1, dv1, du2, dv2, texels;

    if (!m) {
        return 0;
    }
    du1 = v[1].value[in->slot][0] - v[0].value[in->slot][0];
    dv1 = v[1].value[in->slot][1] - v[0].value[in->slot][1];
    du2 = v[2].value[in->slot][0] - v[0].value[in->slot][0];
    dv2 = v[2].value[in->slot][1] - v[0].value[in->slot][1];
    texels = fabs(du1 * dv2 - du2 * dv1) * m->t.width * m->t.height;
    texels = texels * SUBPIXEL * SUBPIXEL / f->area;
    return texels > 0 ? 0.5 * log2(texels) : 0;
}

/* Rows from top to bottom, left to right, within "clip" */
static void fill(SgxGpu *gpu, Fill *f, const int clip[4])
{
    int64_t left = INT64_MAX, top = INT64_MAX, right = INT64_MIN,
            bottom = INT64_MIN;
    pthread_t thread[THREADS];
    Band band[THREADS];
    int bands = 1, started = 0;
    unsigned budget;

    for (int i = 0; i < 3; i++) {
        if (!(fabs(f->v[i].x) < 1e6 && fabs(f->v[i].y) < 1e6)) {
            gpu->stats.skipped++;
            return;
        }
        f->x[i] = llrint(f->v[i].x * SUBPIXEL);
        f->y[i] = llrint(f->v[i].y * SUBPIXEL);
    }
    f->area = (f->x[1] - f->x[0]) * (f->y[2] - f->y[0]) -
              (f->x[2] - f->x[0]) * (f->y[1] - f->y[0]);
    if (!f->area) {
        return;
    }
    if (f->area < 0) {
        Vertex v = f->v[1];
        int64_t x = f->x[1], y = f->y[1];

        f->v[1] = f->v[2];
        f->x[1] = f->x[2];
        f->y[1] = f->y[2];
        f->v[2] = v;
        f->x[2] = x;
        f->y[2] = y;
        f->area = -f->area;
    }
    for (int i = 0; i < 3; i++) {
        left = f->x[i] < left ? f->x[i] : left;
        right = f->x[i] > right ? f->x[i] : right;
        top = f->y[i] < top ? f->y[i] : top;
        bottom = f->y[i] > bottom ? f->y[i] : bottom;
    }
    left = floor((double)left / SUBPIXEL + 0.5);        /* pixel centres */
    top = floor((double)top / SUBPIXEL + 0.5);
    right = floor((double)right / SUBPIXEL + 0.5) + 1;
    bottom = floor((double)bottom / SUBPIXEL + 0.5) + 1;
    if (!f->inside) {
        right--;
        bottom--;
    }
    f->left = left > clip[0] ? left : clip[0];
    f->top = top > clip[1] ? top : clip[1];
    f->right = right < clip[2] ? right : clip[2];
    f->bottom = bottom < clip[3] ? bottom : clip[3];
    if (f->left >= f->right || f->top >= f->bottom) {
        return;
    }
    f->affine = f->v[0].w == f->v[1].w && f->v[0].w == f->v[2].w;
    for (unsigned i = 0; f->g && i < f->g->pds.inputs; i++) {
        f->lod[i] = find_lod(f, &f->g->pds.input[i]);
    }
    if ((int64_t)(f->right - f->left) * (f->bottom - f->top) >= THREAD_PIXELS &&
        f->bottom - f->top >= THREADS) {
        bands = THREADS;
    }
    if (gpu->cancel && atomic_load(gpu->cancel)) {
        gpu->incomplete = true;
        return;
    }
    budget = gpu->steps / bands;
    for (int i = 0; i < bands; i++) {
        int rows = f->bottom - f->top;

        band[i] = (Band) { f, f->top + rows * i / bands,
                           f->top + rows * (i + 1) / bands, budget };
        if (i == bands - 1 ||
            pthread_create(&thread[started], NULL, fill_rows, &band[i])) {
            fill_rows(&band[i]);
        } else {
            started++;
        }
    }
    for (int i = 0; i < started; i++) {
        pthread_join(thread[i], NULL);
    }
    for (int i = 0; i < bands; i++) {
        gpu->steps -= budget - band[i].steps;
    }
    gpu->incomplete |= f->failed;
    if (f->failed && f->error.address) {
        say_program(&gpu->front, "fragment", &f->error);
    }
}

/* ---- draws ---- */

typedef struct {
    SgxGpu *gpu;
    Scene *s;
    const Target *t;
} Render;

typedef struct {
    VertexProgram pds;
    Program code;
    Cpu *cpu;
    uint32_t sa[USSE_MAX_SECONDARY];
    unsigned varyings;
    UsseVarying varying[USSE_MAX_VARYINGS];
} Geometry;

static bool run_vertex(SgxGpu *gpu, const State *st, Geometry *m,
                       uint32_t index, Vertex *v)
{
    uint32_t pa[USSE_MAX_REGS] = { 0 };
    float p[4];
    UsseError error;
    double w;

    for (unsigned i = 0; i < m->pds.attributes; i++) {
        uint32_t at = m->pds.attribute[i].address +
                      (m->pds.attribute[i].constant ? 0 : index) *
                      m->pds.attribute[i].stride;
        uint8_t raw[MAX_PRIMARY * 4];

        if (!front_read(&gpu->front, at, raw, m->pds.attribute[i].words * 4)) {
            front_say(&gpu->front, SGX_GUEST, "vertex data at 0x%08x are not "
                      "mapped", at);
            return false;
        }
        for (unsigned n = 0; n < m->pds.attribute[i].words; n++) {
            const uint8_t *b = raw + n * 4;

            pa[m->pds.attribute[i].to + n] = b[0] | b[1] << 8 | b[2] << 16 |
                                             (uint32_t)b[3] << 24;
        }
    }
    memset(m->cpu, 0, sizeof(*m->cpu));
    m->cpu->pa = pa;
    m->cpu->pa_words = USSE_MAX_REGS;
    m->cpu->sa = m->sa;
    m->cpu->sa_words = USSE_MAX_SECONDARY;
    m->cpu->steps = &gpu->steps;
    if (!usse_run(&m->code, m->cpu, &error)) {
        say_program(&gpu->front, "vertex", &error);
        return false;
    }
    for (int c = 0; c < 4; c++) {
        p[c] = f32_from_bits(m->cpu->o[c]);
    }
    w = p[3];
    if (st->mte & MTE_SCREEN) {
        *v = (Vertex) { p[0], p[1], p[2], 1 };
    } else if (w > 0) {
        *v = (Vertex) { st->view[0] + st->view[1] * p[0] / w,
                        st->view[2] + st->view[3] * p[1] / w,
                        st->view[4] + st->view[5] * p[2] / w, w };
    } else {
        *v = (Vertex) { .w = -1 };
    }
    for (int s = 0; s < MAX_SLOTS; s++) {
        v->value[s][3] = 1;
    }
    for (unsigned i = 0; i < m->varyings; i++) {
        for (unsigned c = 0; c < m->varying[i].components; c++) {
            v->value[m->varying[i].slot][c] =
                f32_from_bits(m->cpu->o[m->varying[i].reg + c]);
        }
    }
    return true;
}

static uint32_t *read_indices(Front *f, const Draw *d)
{
    unsigned size = d->index32 ? 4 : 2;
    uint8_t *raw = malloc(d->count * 4 + 4);
    uint32_t *out = malloc(d->count * 4 + 4);

    if (!raw || !out || !front_read(f, d->index_address, raw, d->count * size)) {
        front_say(f, SGX_GUEST, "indices at 0x%08x are not mapped",
                  d->index_address);
        free(raw);
        free(out);
        return NULL;
    }
    for (unsigned i = 0; i < d->count; i++) {
        const uint8_t *b = raw + i * size;

        out[i] = b[0] | b[1] << 8;
        if (d->index32) {
            out[i] |= b[2] << 16 | (uint32_t)b[3] << 24;
        }
    }
    free(raw);
    return out;
}

static void draw_triangles(Render *r, const State *st, const Draw *d,
                           const Vertex *v, const Fragment *g)
{
    SgxGpu *gpu = r->gpu;
    const Target *t = r->t;
    unsigned step = d->primitive == PRIM_TRIANGLES ? 3 : 1;
    int clip[4] = { t->x, t->y, t->x + t->width, t->y + t->height };

    for (int i = 0; i < 2; i++) {
        clip[i] = (int)st->clip[i] > clip[i] ? (int)st->clip[i] : clip[i];
        clip[i + 2] = (int)st->clip[i + 2] < clip[i + 2] ? (int)st->clip[i + 2]
                                                         : clip[i + 2];
    }
    for (unsigned i = 0; i + 2 < d->count; i += step) {
        bool odd = d->primitive == PRIM_STRIP && (i & 1);
        Fill f = {
            .s = r->s, .g = g, .isp = st->front.a, .inside = true,
            .mask = ISP_PASS(st->front.a) == PASS_MASK,
            .allow = !(st->front.a & ISP_HAS_C) || (st->front.c & ISP_C_ALLOW),
        };
        double turn;

        f.v[0] = d->primitive == PRIM_FAN ? v[0] : v[i + odd];
        f.v[1] = v[i + 1 - odd];
        f.v[2] = v[i + 2];
        if (d->primitive == PRIM_FAN) {
            f.v[1] = v[i + 1];
        }
        if (f.v[0].w <= 0 || f.v[1].w <= 0 || f.v[2].w <= 0) {
            front_say(&gpu->front, SGX_UNKNOWN, "triangle behind the eye: "
                      "clipping is not done");
            gpu->stats.skipped++;
            continue;
        }
        turn = (f.v[1].x - f.v[0].x) * (f.v[2].y - f.v[0].y) -
               (f.v[2].x - f.v[0].x) * (f.v[1].y - f.v[0].y);
        if ((MTE_CULL(st->mte) == 1 && turn > 0) ||
            (MTE_CULL(st->mte) == 2 && turn < 0)) {
            continue;
        }
        fill(gpu, &f, clip);
    }
}

static bool draw(void *opaque, const State *st, const Draw *d)
{
    Render *r = opaque;
    SgxGpu *gpu = r->gpu;
    Front *f = &gpu->front;
    unsigned pass = ISP_PASS(st->front.a);
    bool colour = pass != PASS_MASK && !(st->front.a & ISP_NO_COLOUR);
    Geometry *m = calloc(1, sizeof(*m));
    uint32_t *index = NULL;
    Fragment *g = NULL;
    Vertex *v = NULL;
    UsseError error;
    bool ok = false;

    gpu->stats.draws++;
    if (d->primitive == PRIM_LINES || d->primitive == PRIM_POINTS ||
        d->index_offset) {
        front_say(f, SGX_UNKNOWN, "draw of kind %u, index offset %u is not done",
                  d->primitive, d->index_offset);
        goto out;
    }
    if (st->front.a & ISP_TWO_SIDED) {
        front_say(f, SGX_UNKNOWN, "two-sided state is not done");
    }
    /* the comparison is in bits 27:25: "always" tests nothing */
    if (pass != PASS_MASK && (st->front.a & ISP_HAS_C) &&
        (st->front.c >> 25 & 7) != 7) {
        front_say(f, SGX_UNKNOWN, "stencil %08x %08x is not done", st->front.a,
                  st->front.c);
    }
    if ((st->front.a & ISP_HAS_B) && ISP_COLOUR_MASK(st->front.b) != 15 &&
        colour) {
        front_say(f, SGX_UNKNOWN, "colour mask %08x is not done", st->front.b);
    }
    if (!m || !(m->cpu = calloc(1, sizeof(*m->cpu))) ||
        !front_vertex_program(f, d->vertex, d->vertex_words, &m->pds) ||
        !load_constants(gpu, st->constants, m->sa)) {
        goto out;
    }
    if (!usse_load(m->pds.code, m->pds.code_base, read_code, f, &m->code,
                   &error)) {
        say_program(f, "vertex", &error);
        goto out;
    }
    m->varyings = front_varyings(f, st, m->varying);
    if (colour) {
        if (!st->has_pixel && !st->primary) {
            front_say(f, SGX_UNKNOWN, "draw %08x without a fragment program",
                      st->front.a);
            goto out;
        }
        g = fragment_new(gpu, st->primary, st->secondary);
        if (!g) {
            goto out;
        }
    }
    index = read_indices(f, d);
    v = calloc(d->count + 1, sizeof(*v));
    if (!index || !v) {
        goto out;
    }
    for (unsigned i = 0; i < d->count; i++) {
        unsigned from = i > 8 ? i - 8 : 0;

        while (from < i && index[from] != index[i]) {
            from++;
        }
        if (from < i) {
            v[i] = v[from];
        } else if (!run_vertex(gpu, st, m, index[i], &v[i])) {
            goto out;
        }
    }
    draw_triangles(r, st, d, v, g);
    ok = true;
out:
    gpu->stats.skipped += !ok;
    free(v);
    free(index);
    fragment_free(g);
    if (m) {
        usse_unload(&m->code);
        free(m->cpu);
        free(m);
    }
    return true;
}

/* ---- scenes ---- */

static void scene_free(Scene *s)
{
    free(s->colour);
    free(s->depth);
    free(s->allowed);
    memset(s, 0, sizeof(*s));
}

static bool scene_new(Scene *s, uint32_t id, unsigned width, unsigned height,
                      float depth)
{
    size_t n = (size_t)width * height;

    scene_free(s);
    s->open = true;
    s->id = id;
    s->width = width;
    s->height = height;
    s->colour = calloc(n, 4);
    s->depth = malloc(n * sizeof(float));
    s->allowed = malloc(n);
    if (!s->colour || !s->depth || !s->allowed) {
        scene_free(s);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        s->depth[i] = depth;
    }
    memset(s->allowed, 1, n);
    return true;
}

static bool scene_write(SgxGpu *gpu, const Scene *s, const Target *t)
{
    uint8_t *row = malloc((size_t)t->width * t->bytes + 4);
    bool ok = row != NULL;

    for (unsigned y = 0; ok && y < t->height; y++) {
        const uint32_t *from = s->colour + (size_t)(t->y + y) * s->width + t->x;
        unsigned step = t->layout == 0 ? t->width : 1;

        target_pack_row(t, from, row, t->width);
        for (unsigned x = 0; ok && x < t->width; x += step) {
            uint32_t at = t->layout == 0 ? (t->y + y) * t->stride + t->x :
                          t->layout == 1 ? texture_tile(t->x + x, t->y + y,
                                                        t->stride) :
                          texture_twiddle(t->x + x, t->y + y,
                                          t->full_width, t->full_height);

            ok = gpu->host.write(gpu->host.opaque, t->address + at * t->bytes,
                                 row + x * t->bytes, step * t->bytes);
        }
        if (!ok) {
            front_say(&gpu->front, SGX_GUEST, "target 0x%08x is not mapped",
                      t->address);
        }
    }
    free(row);
    gpu->stats.bytes_written += (uint64_t)t->width * t->height * t->bytes;
    return ok;
}

/*
 * The background object fills the target before the first draw: with a colour,
 * or with what was in it, as a texture of the target's size. (seen)
 */
static bool background(SgxGpu *gpu, const SgxRender *render, Scene *s,
                       const Target *t)
{
    Fragment *g = fragment_new(gpu, render->background[2],
                               render->background[0]);
    int clip[4] = { t->x, t->y, t->x + t->width, t->y + t->height };
    Fill f = { .s = s, .g = g, .isp = 7u << 22 | ISP_NO_DEPTH_WRITE };
    float w = s->width, h = s->height;

    if (!g) {
        return false;
    }
    if (g->pds.textures) {
        w = g->unit[0]->t.width;
        h = g->unit[0]->t.height;
    }
    f.v[0] = (Vertex) { 0, 0, 0, 1 };
    f.v[1] = (Vertex) { w, 0, 0, 1 };
    f.v[2] = (Vertex) { 0, h, 0, 1 };
    for (int slot = 0; slot < MAX_SLOTS; slot++) {
        f.v[1].value[slot][0] = f.v[2].value[slot][1] = 1;
        for (int i = 0; i < 3; i++) {
            f.v[i].value[slot][3] = 1;
        }
    }
    fill(gpu, &f, clip);
    fragment_free(g);
    return true;
}

bool sgx_gpu_render(SgxGpu *gpu, const SgxRender *render)
{
    Front *f = &gpu->front;
    Render r = { .gpu = gpu };
    Scene *s = NULL;
    State state;
    Target t;
    bool ok;

    f->code_base = render->code_base;
    gpu->incomplete = false;
    gpu->steps = STEPS_PER_COMMAND;
    gpu->stats.renders++;
    if (!front_target(f, render->pixel_event, &t)) {
        return false;
    }
    for (int i = 0; i < MAX_SCENES; i++) {
        if (gpu->scene[i].open && gpu->scene[i].id == render->scene) {
            s = &gpu->scene[i];
        }
    }
    if (render->first || !s) {
        if (!render->first) {
            front_say(f, SGX_GUEST, "scene 0x%08x goes on without a start",
                      render->scene);
        }
        for (int i = 0; i < MAX_SCENES && !s; i++) {
            s = gpu->scene[i].open ? NULL : &gpu->scene[i];
        }
        s = s ? s : &gpu->scene[gpu->next_scene++ % MAX_SCENES];
        if (!scene_new(s, render->scene, t.x + t.width, t.y + t.height,
                       render->background_depth)) {
            return false;
        }
        s->context = render->context;
        ok = background(gpu, render, s, &t);
        gpu->incomplete |= !ok;
    }
    if (s->width < t.x + t.width || s->height < t.y + t.height) {
        front_say(f, SGX_GUEST, "the target of scene 0x%08x changes",
                  render->scene);
        return false;
    }
    r.s = s;
    r.t = &t;
    front_state_reset(&state);
    ok = front_stream(f, render->vdm, &state, draw, &r);
    if (render->last) {
        ok &= scene_write(gpu, s, &t);
        scene_free(s);
    }
    drop_images(gpu);
    return ok && !gpu->incomplete;
}

bool sgx_gpu_transfer(SgxGpu *gpu, const SgxTransfer *transfer)
{
    Front *f = &gpu->front;
    Scene s = { 0 };
    TransferObject o;
    Fragment *g;
    Fill fi = { .isp = 7u << 22 | ISP_NO_DEPTH_WRITE };
    Target t;
    int clip[4];
    bool ok = false;

    f->code_base = transfer->code_base;
    gpu->incomplete = false;
    gpu->steps = STEPS_PER_COMMAND;
    gpu->stats.transfers++;
    if (!front_target(f, transfer->pixel_event, &t) ||
        !front_transfer(f, transfer->stream_window, transfer->flags, &o)) {
        return false;
    }
    g = fragment_new(gpu, o.primary, o.secondary);
    if (g && scene_new(&s, 0, t.x + t.width, t.y + t.height, 0)) {
        clip[0] = t.x;
        clip[1] = t.y;
        clip[2] = t.x + t.width;
        clip[3] = t.y + t.height;
        fi.s = &s;
        fi.g = g;
        for (int i = 0; i < 3; i++) {
            fi.v[i] = (Vertex) { o.position[i][0], o.position[i][1],
                                 o.position[i][2], 1 };
            for (int slot = 0; slot < MAX_SLOTS; slot++) {
                fi.v[i].value[slot][3] = 1;
            }
            for (unsigned c = 0; c < o.coords; c++) {
                fi.v[i].value[c][0] = o.coord[i][c][0];
                fi.v[i].value[c][1] = o.coord[i][c][1];
            }
        }
        fill(gpu, &fi, clip);
        ok = !fi.failed && scene_write(gpu, &s, &t);
    }
    scene_free(&s);
    fragment_free(g);
    drop_images(gpu);
    return ok && !gpu->incomplete;
}

/* ---- the whole ---- */

SgxGpu *sgx_gpu_new(const SgxHost *host, const SgxOptions *options)
{
    SgxGpu *gpu = calloc(1, sizeof(*gpu));

    if (gpu) {
        gpu->cancel = options->cancel;
        gpu->host = *host;
        gpu->front.host = &gpu->host;
        gpu->front.said = gpu->said;
    }
    return gpu;
}

void sgx_gpu_reset(SgxGpu *gpu)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        scene_free(&gpu->scene[i]);
    }
    drop_images(gpu);
}

void sgx_gpu_drop(SgxGpu *gpu, uint32_t address)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        Scene *s = &gpu->scene[i];

        if (s->open && (s->id == address || s->context == address)) {
            front_say(&gpu->front, SGX_GUEST, "scene 0x%x ends without its "
                      "last kick", s->id);
            scene_free(s);
        }
    }
}

/* {id, context, width, height}, colour, depth, allowed of each open scene */
void *sgx_gpu_save(SgxGpu *gpu, size_t *size)
{
    uint8_t *data, *p;

    *size = 4;
    for (int i = 0; i < MAX_SCENES; i++) {
        const Scene *s = &gpu->scene[i];

        *size += s->open ? 16 + (size_t)s->width * s->height * 9 : 0;
    }
    data = p = calloc(1, *size);
    if (!data) {
        return NULL;
    }
    p += 4;
    for (int i = 0; i < MAX_SCENES; i++) {
        const Scene *s = &gpu->scene[i];
        uint32_t head[4] = { s->id, s->context, s->width, s->height };
        size_t n = (size_t)s->width * s->height;

        if (s->open) {
            data[0]++;
            memcpy(p, head, 16);
            memcpy(p + 16, s->colour, n * 4);
            memcpy(p + 16 + n * 4, s->depth, n * 4);
            memcpy(p + 16 + n * 8, s->allowed, n);
            p += 16 + n * 9;
        }
    }
    return data;
}

bool sgx_gpu_load(SgxGpu *gpu, const void *data, size_t size)
{
    const uint8_t *p = data, *end = p + size;
    unsigned scenes;

    sgx_gpu_reset(gpu);
    if (size < 4 || p[0] > MAX_SCENES) {
        return false;
    }
    scenes = p[0];
    p += 4;
    for (unsigned i = 0; i < scenes; i++) {
        Scene *s = &gpu->scene[i];
        uint32_t head[4];
        size_t n;

        if (end - p < 16) {
            return false;
        }
        memcpy(head, p, 16);
        p += 16;
        if (head[2] > MAX_SIDE || head[3] > MAX_SIDE) {
            return false;
        }
        n = (size_t)head[2] * head[3];
        if ((size_t)(end - p) < n * 9 ||
            !scene_new(s, head[0], head[2], head[3], 0)) {
            return false;
        }
        s->context = head[1];
        memcpy(s->colour, p, n * 4);
        memcpy(s->depth, p + n * 4, n * 4);
        memcpy(s->allowed, p + n * 8, n);
        p += n * 9;
    }
    return true;
}

void sgx_gpu_free(SgxGpu *gpu)
{
    if (gpu) {
        sgx_gpu_reset(gpu);
        free(gpu);
    }
}

const char *sgx_gpu_name(const SgxGpu *gpu)
{
    (void)gpu;
    return "software";
}

void sgx_gpu_stats(const SgxGpu *gpu, SgxStats *stats)
{
    *stats = gpu->stats;
}
