/*
 * Renders and transfers: takes the front end's draws apart, keeps scenes over
 * several kicks, programs and textures, and hands draws to Vulkan.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sgx_gpu.h"
#include "front.h"
#include "texture.h"
#include "vk.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t address, word;
} CodeWord;

/*
 * What the guest can use up. Everything that is kept has a limit, and so has
 * the work for one command: whoever waits for it is the guest's own driver.
 */
#define MAX_PROGRAMS        256
#define MAX_SCENES          16
#define MAX_RECTANGLES      64
#define DEVICE_MEMORY       ((size_t)400 << 20)
#define TEXTURE_MEMORY      ((size_t)192 << 20)
#define CANVAS_MEMORY       ((size_t)128 << 20)
#define MAX_VERTEX_SPAN     (64u << 20)
#define COMMAND_STEPS       (16u << 20)         /* of the interpreter */
#define COMMAND_SECONDS     10.0                /* outside of Vulkan */

typedef struct Program Program;
struct Program {
    Program *next;
    UsseConfig config;
    CodeWord *code;             /* all that the compiler has read */
    unsigned code_words;
    GpuModule *module;          /* NULL: not with this device yet */
    UsseReflection reflection;
    bool refused;               /* cannot be translated, or must not be */
    unsigned crashes;           /* while a pipeline with it was compiled */
    uint32_t scenes;            /* open ones that draw with it, a bit each */
    uint64_t checked;           /* command in which "code" was last compared */
    uint64_t used;
};

typedef struct CachedTexture CachedTexture;
struct CachedTexture {
    CachedTexture *next;
    uint32_t word[4];
    uint64_t hash;              /* of the contents */
    size_t bytes;
    GpuTexture *texture;
    uint64_t checked;           /* command that last compared the contents */
    uint64_t used;              /* command that last drew with it */
    uint32_t scenes;            /* as above */
};

typedef struct {
    bool open;
    unsigned slot;              /* its bit in "scenes" */
    uint32_t id, context;
    uint64_t started;           /* command */
    Target target;
    Canvas *canvas;             /* its pixel 0, 0 is the target's */
    unsigned width, height;     /* of the canvas */
    State state;
    /* where drawing is allowed: rectangles that do not overlap */
    Rectangle mask[MAX_RECTANGLES];
    unsigned masks;
    bool complete;              /* nothing was left out */
    bool unknown;               /* what the target had is not in the canvas:
                                 * it must not be written */
} Scene;

struct SgxGpu {
    SgxHost host;
    SgxCompiler compiler;
    SgxOptions options;
    char *cache_file, *server;
    Front front;
    uint64_t said[FRONT_MAX_SAID];
    Vk *vk;                     /* NULL: lost, until "retry_at" */
    unsigned losses;            /* since it last went well */
    double lost_at, retry_at;
    unsigned refused;           /* commands without a device */
    GpuModule *quad;            /* vertex stage of transfers, backgrounds */
    Program *programs;
    unsigned program_count;
    CachedTexture *textures;
    size_t texture_bytes;
    Scene scene[MAX_SCENES];
    unsigned slot;              /* of the scene that is drawn */
    uint64_t command;
    double started;
    unsigned steps;             /* left for this command */
    uint8_t *guest;             /* a buffer for guest data */
    size_t guest_size;
    SgxStats stats;
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void *guest_buffer(SgxGpu *g, size_t size)
{
    if (size > g->guest_size) {
        uint8_t *p = realloc(g->guest, size);

        if (!p) {
            return NULL;
        }
        g->guest = p;
        g->guest_size = size;
    }
    return g->guest;
}

static uint64_t hash_bytes(const uint8_t *p, size_t size)
{
    /* four lanes, so that the compiler can use the CPU's width */
    uint64_t lane[4] = { 0x9e3779b97f4a7c15u, 0xbf58476d1ce4e5b9u,
                         0x94d049bb133111ebu, 0x2545f4914f6cdd1du };
    uint64_t v[4], hash = size;

    for (; size >= 32; size -= 32, p += 32) {
        memcpy(v, p, 32);
        for (int i = 0; i < 4; i++) {
            lane[i] = (lane[i] ^ v[i]) * 0x100000001b3u;
            lane[i] ^= lane[i] >> 29;
        }
    }
    memset(v, 0, sizeof(v));
    memcpy(v, p, size);
    for (int i = 0; i < 4; i++) {
        hash = (hash ^ lane[i] ^ v[i]) * 0x9e3779b97f4a7c15u;
        hash ^= hash >> 32;
    }
    return hash;
}

static bool cancelled(const SgxGpu *g)
{
    return g->options.cancel && atomic_load(g->options.cancel);
}

/* ---- programs ---- */

typedef struct {
    SgxGpu *gpu;
    CodeWord *code;             /* what was read, if size is not 0 */
    unsigned words, size;
} CodeReader;

static bool read_code(void *opaque, uint32_t address, uint32_t *word)
{
    CodeReader *r = opaque;
    uint8_t raw[4];

    if (!front_read(&r->gpu->front, address, raw, 4)) {
        return false;
    }
    *word = raw[0] | raw[1] << 8 | raw[2] << 16 | (uint32_t)raw[3] << 24;
    if (r->size) {
        if (r->words == r->size) {
            CodeWord *p = realloc(r->code, r->size * 2 * sizeof(*p));

            if (!p) {
                return false;
            }
            r->code = p;
            r->size *= 2;
        }
        r->code[r->words++] = (CodeWord) { address, *word };
    }
    return true;
}

/* Is what the program was made from still there? */
static bool program_valid(SgxGpu *g, Program *p)
{
    CodeReader reader = { .gpu = g };

    if (p->checked == g->command) {
        return true;
    }
    for (unsigned i = 0; i < p->code_words; i++) {
        uint32_t word;

        if (!read_code(&reader, p->code[i].address, &word) ||
            word != p->code[i].word) {
            return false;
        }
    }
    p->checked = g->command;
    return true;
}

static bool same_config(const UsseConfig *a, const UsseConfig *b)
{
    if (a->stage != b->stage || a->address != b->address ||
        a->code_base != b->code_base ||
        a->primary_words != b->primary_words || a->varyings != b->varyings ||
        a->inputs != b->inputs || a->late_tests != b->late_tests ||
        a->keep != b->keep) {
        return false;
    }
    for (unsigned i = 0; i < a->varyings; i++) {
        const UsseVarying *v = &a->varying[i], *w = &b->varying[i];

        if (v->slot != w->slot || v->reg != w->reg ||
            v->components != w->components || v->format != w->format) {
            return false;
        }
    }
    for (unsigned i = 0; i < a->inputs; i++) {
        const UsseInput *v = &a->input[i], *w = &b->input[i];

        if (v->slot != w->slot || v->reg != w->reg ||
            v->components != w->components || v->format != w->format ||
            v->projected != w->projected || v->linear != w->linear ||
            v->flat != w->flat || v->position != w->position ||
            v->sampled != w->sampled ||
            v->cube != w->cube || v->unit != w->unit) {
            return false;
        }
    }
    return true;
}

static void program_drop(SgxGpu *g, Program **link)
{
    Program *p = *link;

    *link = p->next;
    g->program_count--;
    vk_module_free(g->vk, p->module);
    free(p->code);
    free(p);
}

/* Room for one more: without the one that was not used for longest */
static bool trim_programs(SgxGpu *g)
{
    while (g->program_count >= MAX_PROGRAMS) {
        Program **worst = NULL;

        for (Program **l = &g->programs; *l; l = &(*l)->next) {
            if (!(*l)->scenes && (!worst || (*l)->used < (*worst)->used)) {
                worst = l;
            }
        }
        if (!worst) {
            front_say(&g->front, SGX_GUEST, "more than %d programs in the "
                      "scenes under way", MAX_PROGRAMS);
            return false;
        }
        program_drop(g, worst);
    }
    return true;
}

static void say_program(SgxGpu *g, const UsseConfig *config,
                        const UsseError *error)
{
    front_say(&g->front, error->unmapped ? SGX_GUEST : SGX_UNKNOWN,
              "%s program 0x%08x: 0x%08x: %08x %08x: %s",
              config->stage == USSE_VERTEX ? "vertex" : "fragment",
              config->address, error->address, (uint32_t)error->code,
              (uint32_t)(error->code >> 32), error->reason);
}

static bool translate(SgxGpu *g, Program *p, UsseError *error)
{
    CodeReader reader = { .gpu = g, .size = 256 };
    UsseConfig config = p->config;
    uint32_t *words = NULL;
    size_t count = 0;
    bool ok;

    reader.code = malloc(reader.size * sizeof(*reader.code));
    if (!reader.code) {
        return false;
    }
    config.read = read_code;
    config.opaque = &reader;
    memset(&p->reflection, 0, sizeof(p->reflection));
    ok = g->compiler.translate(g->compiler.opaque, &config, &words, &count,
                               &p->reflection, error);
    if (ok) {
        p->module = vk_module(g->vk, words, count);
        g->stats.programs++;
    }
    free(words);
    free(p->code);
    p->code = reader.code;
    p->code_words = reader.words;
    p->checked = g->command;
    for (unsigned i = 0; ok && i < p->reflection.notes; i++) {
        const UsseNote *n = &p->reflection.note[i];

        /* once for all programs: the first one is not in the message */
        front_say(&g->front, SGX_UNKNOWN, "%s instructions have bits that are "
                  "not understood: %08x %08x", n->format, (uint32_t)n->bits,
                  (uint32_t)(n->bits >> 32));
    }
    return ok;
}

/* NULL: it cannot be translated; the log says so */
static Program *find_program(SgxGpu *g, UsseConfig *config)
{
    UsseError error = { 0 };
    Program *p;

    config->pixel = USSE_PIXEL_INTERLOCK;
    /* there may be several: the guest puts other code in the same place */
    for (p = g->programs; p; p = p->next) {
        if (same_config(&p->config, config) && program_valid(g, p)) {
            break;
        }
    }
    if (!p) {
        if (!trim_programs(g) || !(p = calloc(1, sizeof(*p)))) {
            return NULL;
        }
        p->config = *config;
        p->next = g->programs;
        g->programs = p;
        g->program_count++;
    }
    p->used = g->command;
    if (!p->module && !p->refused && !translate(g, p, &error)) {
        say_program(g, config, &error);
        if (error.unmapped || !error.reason[0]) {
            /* that says nothing about the program: it may be there later */
            program_drop(g, &g->programs);
            return NULL;
        }
        /* kept as well, so that it is not tried again */
        p->refused = true;
    }
    if (p->refused || !p->module) {
        return NULL;
    }
    p->scenes |= 1u << g->slot;
    return p;
}

/* the most instructions that one vertex or pixel can execute */
static float program_work(const Program *p)
{
    const UsseReflection *r = &p->reflection;

    return (r->instructions + 8.0f) * (r->loops ? USSE_TURNS : 1);
}

/* The secondary attributes, after their program has run */
static bool load_constants(SgxGpu *g, uint32_t reference,
                           uint32_t sa[USSE_MAX_SECONDARY])
{
    CodeReader reader = { .gpu = g };
    UsseError error = { 0 };
    Constants c;

    memset(sa, 0, USSE_MAX_SECONDARY * 4);
    if (!PDS_WORDS(reference)) {
        return true;                    /* the program needs none */
    }
    if (!front_constants(&g->front, reference, &c)) {
        return false;
    }
    for (unsigned i = 0; i < c.copies; i++) {
        if (!front_words(&g->front, c.copy[i].address, sa + c.copy[i].to,
                         c.copy[i].words, "constants")) {
            return false;
        }
    }
    if (c.code && !g->compiler.run_secondary(g->compiler.opaque, c.code,
                                             c.code_base, read_code, &reader,
                                             sa, USSE_MAX_SECONDARY, &g->steps,
                                             &error)) {
        front_say(&g->front, SGX_UNKNOWN, "constants program 0x%08x: 0x%08x: "
                  "%08x %08x: %s", c.code, error.address, (uint32_t)error.code,
                  (uint32_t)(error.code >> 32), error.reason);
        return false;
    }
    return true;
}

/* ---- textures ---- */

static void texture_drop(SgxGpu *g, CachedTexture **link)
{
    CachedTexture *t = *link;

    *link = t->next;
    g->texture_bytes -= t->bytes;
    vk_texture_free(g->vk, t->texture);
    free(t);
}

/*
 * Room for "bytes" more, without what open scenes draw with. False: they need
 * too much.
 */
static bool trim_textures(SgxGpu *g, size_t bytes)
{
    while (g->textures && g->texture_bytes + bytes >
                          g->options.texture_memory) {
        CachedTexture **worst = NULL;

        for (CachedTexture **l = &g->textures; *l; l = &(*l)->next) {
            if (!(*l)->scenes && (!worst || (*l)->used < (*worst)->used)) {
                worst = l;
            }
        }
        if (!worst) {
            break;
        }
        texture_drop(g, worst);
    }
    return g->texture_bytes + bytes <= g->options.texture_memory;
}

/* the bits of the first word that change the picture itself */
static uint32_t picture_bits(const Texture *t)
{
    return t->layout == LAYOUT_STRIDED ? ~0x000011f8u : 0x801e0000u;
}

static GpuTexture *find_texture(SgxGpu *g, const uint32_t word[4],
                                SamplerKey *sampler)
{
    Texture t;
    TexturePlan plan;
    uint32_t mask;
    uint8_t *guest, *texels;
    uint64_t hash;
    CachedTexture *c;

    if (!front_texture(&g->front, word, &t)) {
        return NULL;
    }
    *sampler = (SamplerKey) {
        t.wrap_s, t.wrap_t, t.min_linear, t.mag_linear, t.mip_linear
    };
    mask = picture_bits(&t);
    for (c = g->textures; c; c = c->next) {
        if (c->checked == g->command && c->word[2] == word[2] &&
            c->word[1] == word[1] && c->word[3] == word[3] &&
            !((c->word[0] ^ word[0]) & mask)) {
            c->used = g->command;
            c->scenes |= 1u << g->slot;
            return c->texture;
        }
    }
    if (!texture_plan(&g->front, &t, &plan)) {
        return NULL;
    }
    if (plan.host_size > g->options.texture_memory ||
        plan.guest_size > g->options.texture_memory) {
        front_say(&g->front, SGX_GUEST, "texture %08x %08x %08x %08x: its %zu "
                  "bytes are too many", word[0], word[1], word[2], word[3],
                  plan.host_size);
        return NULL;
    }
    guest = guest_buffer(g, plan.guest_size);
    if (!guest || !front_read(&g->front, t.address, guest, plan.guest_size)) {
        front_say(&g->front, SGX_GUEST, "texture %08x %08x %08x %08x: its %zu "
                  "bytes are not mapped", word[0], word[1], word[2], word[3],
                  plan.guest_size);
        return NULL;
    }
    hash = hash_bytes(guest, plan.guest_size);
    if (t.format == FORMAT_YUV420) {
        hash ^= hash_bytes((const uint8_t *)t.yuv, sizeof(t.yuv));
    }
    for (c = g->textures; c; c = c->next) {
        if (c->hash == hash && c->word[1] == word[1] &&
            c->word[3] == word[3] && !((c->word[0] ^ word[0]) & mask)) {
            /* the same picture, maybe in another place now */
            c->word[2] = word[2];
            c->checked = c->used = g->command;
            c->scenes |= 1u << g->slot;
            return c->texture;
        }
    }
    if (!trim_textures(g, plan.host_size)) {
        front_say(&g->front, SGX_GUEST, "the textures of the scenes under way "
                  "need more than %zu bytes", g->options.texture_memory);
        return NULL;
    }
    c = calloc(1, sizeof(*c));
    if (!c || !(c->texture = vk_texture(g->vk, &plan, &texels))) {
        free(c);
        return NULL;
    }
    if (!texture_unpack(&t, &plan, guest, texels)) {
        front_say(&g->front, SGX_HOST, "no memory to unpack a texture");
        memset(texels, 0, plan.host_size);
    }
    memcpy(c->word, word, sizeof(c->word));
    c->hash = hash;
    c->bytes = plan.host_size;
    c->checked = c->used = g->command;
    c->scenes = 1u << g->slot;
    c->next = g->textures;
    g->textures = c;
    g->texture_bytes += c->bytes;
    g->stats.textures++;
    g->stats.bytes_uploaded += plan.host_size;
    return c->texture;
}

/* ---- regions ---- */

static bool empty(Rectangle r)
{
    return r.left >= r.right || r.top >= r.bottom;
}

static Rectangle intersect(Rectangle a, Rectangle b)
{
    return (Rectangle) {
        a.left > b.left ? a.left : b.left, a.top > b.top ? a.top : b.top,
        a.right < b.right ? a.right : b.right,
        a.bottom < b.bottom ? a.bottom : b.bottom,
    };
}

/* Take "cut" away from the region, then add it if it is allowed. */
static bool change_mask(Scene *s, Rectangle cut, bool allow)
{
    Rectangle out[MAX_RECTANGLES];
    unsigned n = 0;

    if (empty(cut)) {
        return true;
    }
    for (unsigned i = 0; i < s->masks; i++) {
        Rectangle r = s->mask[i], c = intersect(r, cut);
        Rectangle part[4] = {
            { r.left, r.top, r.right, c.top },
            { r.left, c.bottom, r.right, r.bottom },
            { r.left, c.top, c.left, c.bottom },
            { c.right, c.top, r.right, c.bottom },
        };

        if (empty(c)) {
            part[0] = r;
            part[1] = part[2] = part[3] = c;
        }
        for (int k = 0; k < 4; k++) {
            if (!empty(part[k])) {
                if (n == MAX_RECTANGLES) {
                    return false;
                }
                out[n++] = part[k];
            }
        }
    }
    if (allow) {
        if (n == MAX_RECTANGLES) {
            return false;
        }
        out[n++] = cut;
    }
    memcpy(s->mask, out, n * sizeof(out[0]));
    s->masks = n;
    return true;
}

#define CORNERS             8

/* Keep the part of a polygon on one side of a line across "axis" (0: x). */
static unsigned cut_polygon(float (*in)[2], unsigned n, float (*out)[2],
                            int axis, float at, int keep)
{
    unsigned m = 0;

    for (unsigned i = 0; i < n; i++) {
        const float *a = in[i], *b = in[(i + 1) % n];
        float da = keep * (a[axis] - at), db = keep * (b[axis] - at);

        /* a triangle cut four times has 7 corners at most, but rounding can
         * make more of a thin one */
        if (da >= 0 && m < CORNERS) {
            memcpy(out[m++], a, 8);
        }
        if (m < CORNERS && ((da < 0 && db > 0) || (da > 0 && db < 0))) {
            float t = da / (da - db);

            out[m][0] = a[0] + (b[0] - a[0]) * t;
            out[m][1] = a[1] + (b[1] - a[1]) * t;
            out[m][axis] = at;
            m++;
        }
    }
    return m;
}

static Rectangle target_area(const Target *t)
{
    return (Rectangle) { t->x, t->y, t->x + t->width, t->y + t->height };
}

typedef struct {
    float at[3][2];
} Triangle;

/*
 * The part of the canvas that triangles cover, if it is a rectangle: their
 * area, each cut to the canvas, is then that of the box around them.
 */
static bool covered_rectangle(const Triangle *triangle, unsigned triangles,
                              Rectangle in, Rectangle *r)
{
    float box[4] = { in.right, in.bottom, in.left, in.top }, area = 0;

    for (unsigned t = 0; t < triangles; t++) {
        float a[CORNERS][2], b[CORNERS][2], twice = 0;
        unsigned n = 3;

        memcpy(a, triangle[t].at, sizeof(triangle[t].at));
        n = cut_polygon(a, n, b, 0, in.left, 1);
        n = cut_polygon(b, n, a, 0, in.right, -1);
        n = cut_polygon(a, n, b, 1, in.top, 1);
        n = cut_polygon(b, n, a, 1, in.bottom, -1);
        for (unsigned i = 0; i < n; i++) {
            const float *q = a[(i + 1) % n];

            twice += a[i][0] * q[1] - a[i][1] * q[0];
        }
        if (twice == 0) {
            continue;
        }
        area += fabsf(twice) / 2;
        for (unsigned i = 0; i < n; i++) {
            box[0] = fminf(box[0], a[i][0]);
            box[1] = fminf(box[1], a[i][1]);
            box[2] = fmaxf(box[2], a[i][0]);
            box[3] = fmaxf(box[3], a[i][1]);
        }
    }
    if (area == 0) {
        *r = (Rectangle) { 0 };
        return true;
    }
    /* pixels whose centres are inside, or on the left or top edge */
    *r = (Rectangle) {
        ceilf(box[0] - 0.5f), ceilf(box[1] - 0.5f),
        ceilf(box[2] - 0.5f), ceilf(box[3] - 0.5f),
    };
    return fabsf(area - (box[2] - box[0]) * (box[3] - box[1])) <
           0.001f * area + 0.01f;
}

/* ---- draws ---- */

typedef struct {
    SgxGpu *gpu;
    Scene *scene;
} DrawContext;

/* from the program's output to pixels of the canvas */
static void viewport(const State *s, float scale[2], float offset[2])
{
    if (s->mte & MTE_SCREEN) {
        scale[0] = scale[1] = 1;
        offset[0] = offset[1] = 0;
    } else {
        offset[0] = s->view[0];
        scale[0] = s->view[1];
        offset[1] = s->view[2];
        scale[1] = s->view[3];
    }
}

/*
 * The indices, strips and fans as lists of triangles, in Vulkan's order: so
 * that a draw can be cut into parts. "count": how many there are then.
 */
static uint32_t *read_indices(SgxGpu *g, const Draw *d, unsigned *count,
                              uint32_t *first, uint32_t *last)
{
    unsigned size = d->index32 ? 4 : 2, n = d->count;
    bool strip = d->primitive == PRIM_STRIP, fan = d->primitive == PRIM_FAN;
    size_t room = strip || fan ? (size_t)n * 3 : n;
    uint32_t *index = malloc((room + 1) * sizeof(*index));
    uint32_t *read = index + room - n;          /* what is read goes last */
    uint8_t *raw = guest_buffer(g, (size_t)n * size + 1);

    if (!index || !raw || !front_read(&g->front, d->index_address, raw,
                                      (size_t)n * size)) {
        front_say(&g->front, SGX_GUEST, "%u indices at 0x%08x are not mapped",
                  n, d->index_address);
        free(index);
        return NULL;
    }
    *first = n ? UINT32_MAX : 0;
    *last = 0;
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = raw[i * size] | raw[i * size + 1] << 8;

        if (d->index32) {
            v |= raw[i * 4 + 2] << 16 | (uint32_t)raw[i * 4 + 3] << 24;
        }
        v += d->index_offset;
        read[i] = v;
        *first = v < *first ? v : *first;
        *last = v > *last ? v : *last;
    }
    *count = d->primitive == PRIM_LINES ? n & ~1u : n - n % 3;
    if (strip || fan) {
        uint32_t *out = index, hub = n ? read[0] : 0;

        for (unsigned i = 0; i + 2 < n; i++) {
            uint32_t a = read[i], b = read[i + 1], c = read[i + 2];

            *out++ = fan ? b : a;
            *out++ = fan ? c : i % 2 ? c : b;
            *out++ = fan ? hub : i % 2 ? b : c;
        }
        *count = out - index;
    }
    return index;
}

/*
 * Copy the attributes of "vertices" vertices to "out", "words" each. "which":
 * the guest's numbers of the vertices; NULL: they count from "first".
 */
static bool read_vertices(SgxGpu *g, const VertexProgram *p, unsigned words,
                          const uint32_t *which, uint32_t first,
                          unsigned vertices, uint32_t *out)
{
    memset(out, 0, (size_t)vertices * words * 4);
    for (unsigned a = 0; a < p->attributes; a++) {
        unsigned bytes = p->attribute[a].words * 4;
        uint32_t *to = out + p->attribute[a].to;
        uint32_t stride = p->attribute[a].constant ? 0 :
                          p->attribute[a].stride;
        uint64_t start = p->attribute[a].address +
                         (uint64_t)stride * (which ? 0 : first);
        uint64_t span = (uint64_t)stride * (vertices - 1) + bytes;
        bool ok = true;

        if (which && stride) {          /* scattered */
            for (unsigned i = 0; ok && i < vertices; i++) {
                uint64_t at = start + (uint64_t)stride * which[i];

                ok = at <= UINT32_MAX &&
                     front_read(&g->front, at, to + i * words, bytes);
            }
        } else {
            uint8_t *raw = NULL;

            ok = start <= UINT32_MAX && span <= UINT32_MAX - start &&
                 span <= MAX_VERTEX_SPAN && (raw = guest_buffer(g, span)) &&
                 front_read(&g->front, start, raw, span);
            for (unsigned i = 0; ok && i < vertices; i++) {
                memcpy(to + i * words, raw + (size_t)i * stride, bytes);
            }
        }
        if (!ok) {
            front_say(&g->front, SGX_GUEST, "attribute %u of vertex program "
                      "0x%08x is not mapped", a, p->code);
            return false;
        }
    }
    return true;
}

/* A draw that changes where the next ones may draw */
#define MAX_MASK_VERTICES   768
static bool draw_mask(DrawContext *c, const State *s, const Draw *d,
                      unsigned count,
                      const VertexProgram *p, const uint32_t *index,
                      const uint32_t *sa)
{
    SgxGpu *g = c->gpu;
    unsigned words = p->words ? p->words : 1, triangles = count / 3;
    CodeReader reader = { .gpu = g };
    float at[MAX_MASK_VERTICES][2], scale[2], offset[2];
    Triangle triangle[MAX_MASK_VERTICES];
    uint32_t *pa, secondary[USSE_MAX_SECONDARY];
    bool ok, allow = !(s->front.a & ISP_HAS_C) || (s->front.c & ISP_C_ALLOW);
    Rectangle in, r;

    if (d->primitive == PRIM_LINES || count > MAX_MASK_VERTICES) {
        front_say(&g->front, SGX_UNKNOWN, "mask of primitive %u, %u indices",
                  d->primitive, d->count);
        return false;
    }
    if (!count) {
        return true;
    }
    pa = malloc((size_t)words * count * 4);
    ok = pa && read_vertices(g, p, words, index, 0, count, pa);
    viewport(s, scale, offset);
    for (unsigned i = 0; ok && i < count; i++) {
        UsseError error = { 0 };
        uint32_t out[USSE_MAX_REGS] = { 0 };
        float o[4];

        memcpy(secondary, sa, sizeof(secondary));
        ok = g->compiler.run_vertex(g->compiler.opaque, p->code, p->code_base,
                                    read_code, &reader, pa + i * words, words,
                                    secondary, USSE_MAX_SECONDARY, &g->steps,
                                    out, &error);
        if (!ok) {
            front_say(&g->front, SGX_UNKNOWN, "mask's vertex program 0x%08x: "
                      "0x%08x: %08x %08x: %s", p->code, error.address,
                      (uint32_t)error.code, (uint32_t)(error.code >> 32),
                      error.reason);
            break;
        }
        memcpy(o, out, 16);
        at[i][0] = o[0] / o[3] * scale[0] + offset[0];
        at[i][1] = o[1] / o[3] * scale[1] + offset[1];
        if (!(o[3] > 0) || !isfinite(at[i][0]) || !isfinite(at[i][1])) {
            front_say(&g->front, SGX_UNKNOWN, "mask vertex %g,%g,%g,%g", o[0],
                      o[1], o[2], o[3]);
            ok = false;
        }
    }
    free(pa);
    if (!ok) {
        return false;
    }
    for (unsigned t = 0; t < triangles; t++) {
        memcpy(triangle[t].at, at[t * 3], sizeof(triangle[t].at));
    }
    in = intersect(target_area(&c->scene->target),
                   (Rectangle) { s->clip[0], s->clip[1], s->clip[2],
                                 s->clip[3] });
    if (empty(in)) {
        return true;
    }
    if (!covered_rectangle(triangle, triangles, in, &r)) {
        front_say(&g->front, SGX_UNKNOWN, "mask of %u triangles that is not a "
                  "rectangle, around %d,%d to %d,%d", triangles, r.left, r.top,
                  r.right, r.bottom);
        return false;
    }
    if (!change_mask(c->scene, r, allow)) {
        front_say(&g->front, SGX_UNKNOWN, "mask of more than %u rectangles",
                  MAX_RECTANGLES);
        return false;
    }
    return true;
}

/* where a draw may change pixels */
static unsigned visible(const Scene *scene, const State *s,
                        Rectangle out[MAX_RECTANGLES])
{
    Rectangle limit = intersect(
        (Rectangle) { s->clip[0], s->clip[1], s->clip[2], s->clip[3] },
        target_area(&scene->target));
    unsigned n = 0;

    for (unsigned i = 0; i < scene->masks; i++) {
        Rectangle r = intersect(scene->mask[i], limit);

        if (!empty(r)) {
            out[n++] = r;
        }
    }
    return n;
}

static void stencil_face(const Isp *w, StencilFace *f)
{
    if (w->a & ISP_HAS_C) {
        *f = (StencilFace) {
            .function = (w->c >> 25) & 7, .fail = (w->c >> 22) & 7,
            .depth_fail = (w->c >> 19) & 7, .pass = (w->c >> 16) & 7,
            .compare = w->c >> 8, .write = w->c,
            .reference = ISP_STENCIL_REF(w->a),
        };
    } else {
        *f = (StencilFace) { .function = 7 };
    }
}

static bool writes_stencil(const StencilFace *f)
{
    return f->write && (f->fail || f->depth_fail || f->pass);
}

static bool depth_state(SgxGpu *g, const State *s, DrawCall *call)
{
    const Isp *f = &s->front, *b = f->a & ISP_TWO_SIDED ? &s->back : f;

    call->depth_function = ISP_DEPTH_FUNC(f->a);
    call->depth_write = !(f->a & ISP_NO_DEPTH_WRITE);
    call->line_width = ISP_LINE_WIDTH(f->a);
    call->cull = MTE_CULL(s->mte);
    if (f->a & ISP_HAS_B) {
        call->bias_slope = ISP_BIAS_FACTOR(f->b);
        call->bias_constant = ISP_BIAS_UNITS(f->b);
    }
    stencil_face(f, &call->clockwise);
    stencil_face(b, &call->counter);
    call->stencil = (f->a | b->a) & ISP_HAS_C;
    if ((f->a ^ b->a) & 0x0ff00000) {
        front_say(&g->front, SGX_UNKNOWN, "faces of different depth state: "
                  "%08x %08x", f->a, b->a);
        return false;
    }
    if (call->cull == 3) {
        front_say(&g->front, SGX_UNKNOWN, "MTE control %08x: culling", s->mte);
        return false;
    }
    return true;
}

/* The textures of a draw: those of its PDS program, those of its code */
static bool draw_textures(SgxGpu *g, const PixelProgram *pixel,
                          const Program *program, const uint32_t *sa,
                          DrawCall *call)
{
    const UsseReflection *r = &program->reflection;
    uint32_t used = 0;

    for (unsigned i = 0; i < pixel->textures + r->textures; i++) {
        const uint32_t *word;
        unsigned unit = i;
        bool cube = false, raw = false;

        if (i < pixel->textures) {
            word = pixel->texture[i];
            for (unsigned n = 0; n < pixel->inputs; n++) {
                const UsseInput *in = &pixel->input[n];

                cube |= in->sampled && in->unit == i && in->cube;
                raw |= in->sampled && in->unit == i && in->format == USSE_U8;
            }
        } else {
            const UsseTexture *t = &r->texture[i - pixel->textures];

            unit = t->unit;
            word = sa + t->reg;
            raw = t->raw;
            if (t->bank != USSE_SECONDARY_ATTR ||
                t->reg + 4 > USSE_MAX_SECONDARY || unit >= USSE_MAX_TEXTURES) {
                front_say(&g->front, SGX_UNKNOWN, "program 0x%08x: texture "
                          "state in bank %d, register %u",
                          program->config.address, t->bank, t->reg);
                return false;
            }
        }
        if ((word[1] >> 29 == LAYOUT_CUBE) != cube) {
            front_say(&g->front, SGX_UNKNOWN, "program 0x%08x: texture %08x "
                      "%08x is %s cube", program->config.address, word[0],
                      word[1], cube ? "no" : "a");
            return false;
        }
        if (raw && !texture_in_bytes(word)) {
            front_say(&g->front, SGX_UNKNOWN, "program 0x%08x: takes texels of "
                      "%08x %08x as they are, and they are not of bytes",
                      program->config.address, word[0], word[1]);
            return false;
        }
        call->texture[unit] = find_texture(g, word, &call->sampler[unit]);
        if (!call->texture[unit]) {
            return false;
        }
        used |= 1u << unit;
        if (unit >= call->textures) {
            call->textures = unit + 1;
        }
    }
    if (used != (1u << call->textures) - 1) {
        front_say(&g->front, SGX_UNKNOWN, "program 0x%08x: texture units %x",
                  program->config.address, used);
        return false;
    }
    return true;
}

static bool upload(SgxGpu *g, Canvas *canvas, const void *words, size_t count,
                   uint32_t *handle)
{
    Data d = vk_data(g->vk, canvas, count);

    if (!d.words) {
        front_say(&g->front, SGX_HOST, "no memory for a draw");
        return false;
    }
    memcpy(d.words, words, count * 4);
    *handle = d.handle;
    return true;
}

/* The bits of a pixel, in the shader's order, that a colour mask protects */
static uint32_t kept_bits(const Isp *isp)
{
    static const uint32_t bits[4] = {
        0xff000000, 0x000000ff, 0x0000ff00, 0x00ff0000
    };
    uint32_t keep = 0;

    for (int i = 0; i < 4 && (isp->a & ISP_HAS_B); i++) {
        if (!(ISP_COLOUR_MASK(isp->b) >> i & 1)) {
            keep |= bits[i];
        }
    }
    return keep;
}

/* The fragment stage of a draw: program, constants, textures */
static bool draw_fragment(SgxGpu *g, Canvas *canvas, uint32_t secondary,
                          uint32_t primary, uint32_t keep, DrawCall *call)
{
    uint32_t sa[USSE_MAX_SECONDARY];
    PixelProgram pixel;
    UsseConfig config = { .stage = USSE_FRAGMENT, .keep = keep };
    Program *p;

    if (!front_pixel_program(&g->front, primary, &pixel) ||
        !load_constants(g, secondary, sa)) {
        return false;
    }
    config.address = pixel.code;
    config.code_base = pixel.code_base;
    config.inputs = pixel.inputs;
    memcpy(config.input, pixel.input, sizeof(config.input));
    p = find_program(g, &config);
    if (p && (p->reflection.discards || p->reflection.writes_depth) &&
        (call->depth_write || (call->stencil &&
                               (writes_stencil(&call->clockwise) ||
                                writes_stencil(&call->counter))))) {
        /*
         * What is discarded must not change them either. Tests after the
         * program do that, but come after its write to the pixel as well: so
         * only if they cannot fail.
         */
        if (call->depth_function != 7 ||
            (call->stencil && (call->clockwise.function != 7 ||
                               call->counter.function != 7))) {
            front_say(&g->front, SGX_UNKNOWN, "program 0x%08x discards pixels "
                      "or sets their depth, while depth or stencil are tested "
                      "and written", pixel.code);
            return false;
        }
        config.late_tests = true;
        p = find_program(g, &config);
    }
    if (!p || !draw_textures(g, &pixel, p, sa, call)) {
        return false;
    }
    call->fragment = p->module;
    call->pixel_work = program_work(p);
    return upload(g, canvas, sa, USSE_MAX_SECONDARY,
                  &call->fragment_secondary);
}

/* The vertex stage; "index" is changed */
static bool draw_vertices(SgxGpu *g, Canvas *canvas, const State *s,
                          const VertexProgram *vertex, uint32_t *index,
                          uint32_t first, uint32_t last, const uint32_t *sa,
                          DrawCall *call)
{
    UsseConfig config = {
        .stage = USSE_VERTEX, .address = vertex->code,
        .code_base = vertex->code_base,
        .primary_words = vertex->words ? vertex->words : 1,
    };
    unsigned count = call->index_count;
    /* few vertices between the first and the last index: take them all */
    bool scattered = last - first > count * 4u + 64;
    unsigned vertices = scattered ? count : last - first + 1;
    Program *p;
    Data data;

    config.varyings = front_varyings(&g->front, s, config.varying);
    p = find_program(g, &config);
    if (!p) {
        return false;
    }
    if (p->reflection.textures) {
        front_say(&g->front, SGX_UNKNOWN, "vertex program 0x%08x reads "
                  "textures", vertex->code);
        return false;
    }
    call->vertex = p->module;
    call->vertex_work = program_work(p);
    data = vk_data(g->vk, canvas, (size_t)vertices * config.primary_words);
    if (!data.words) {
        front_say(&g->front, SGX_HOST, "no memory for a draw");
        return false;
    }
    call->primary = data.handle;
    if (!read_vertices(g, vertex, config.primary_words,
                       scattered ? index : NULL, first, vertices,
                       data.words)) {
        return false;
    }
    for (unsigned i = 0; i < count; i++) {
        index[i] = scattered ? i : index[i] - first;
    }
    return upload(g, canvas, index, count, &call->indices) &&
           upload(g, canvas, sa, USSE_MAX_SECONDARY, &call->vertex_secondary);
}

static bool draw_geometry(DrawContext *c, const State *s, const Draw *d)
{
    SgxGpu *g = c->gpu;
    Scene *scene = c->scene;
    DrawCall call = { .lines = d->primitive == PRIM_LINES, .pixel_work = 1 };
    Rectangle rectangles[MAX_RECTANGLES];
    VertexProgram vertex;
    uint32_t sa[USSE_MAX_SECONDARY], first, last, *index;
    float scale[2], offset[2];
    unsigned pass = ISP_PASS(s->front.a);
    bool ok;

    if (!d->count) {
        return true;
    }
    if (pass > PASS_DISCARD || d->primitive == PRIM_POINTS) {
        front_say(&g->front, SGX_UNKNOWN, "ISP word %08x, primitive %u: %s",
                  s->front.a, d->primitive, pass > PASS_DISCARD ? "pass type" :
                  "points are not supported");
        return false;
    }
    if (!front_vertex_program(&g->front, d->vertex, d->vertex_words,
                              &vertex) ||
        !load_constants(g, s->constants, sa) ||
        !(index = read_indices(g, d, &call.index_count, &first, &last))) {
        return false;
    }
    if (pass == PASS_MASK) {
        ok = draw_mask(c, s, d, call.index_count, &vertex, index, sa);
        free(index);
        return ok;
    }
    call.rectangle = rectangles;
    call.rectangles = call.index_count ? visible(scene, s, rectangles) : 0;
    ok = !call.rectangles || draw_vertices(g, scene->canvas, s, &vertex, index,
                                           first, last, sa, &call);
    free(index);
    if (!ok || !call.rectangles) {
        return ok;
    }
    if (!depth_state(g, s, &call)) {
        return false;
    }
    viewport(s, scale, offset);
    call.scale[0] = 2 * scale[0] / scene->width;
    call.offset[0] = 2 * offset[0] / scene->width - 1;
    call.scale[1] = 2 * scale[1] / scene->height;
    call.offset[1] = 2 * offset[1] / scene->height - 1;
    call.scale[2] = s->mte & MTE_SCREEN ? 1 : s->view[5];
    call.offset[2] = s->mte & MTE_SCREEN ? 0 : s->view[4];
    if ((s->front.a & ISP_NO_COLOUR) ||
        ((s->front.a & ISP_HAS_B) && !ISP_COLOUR_MASK(s->front.b))) {
        call.fragment_secondary = call.vertex_secondary;
    } else if (!s->has_pixel) {
        front_say(&g->front, SGX_UNKNOWN, "ISP word %08x: a draw without a "
                  "fragment program", s->front.a);
        return false;
    } else if (!draw_fragment(g, scene->canvas, s->secondary, s->primary,
                              kept_bits(&s->front), &call)) {
        return false;
    }
    return vk_draw(g->vk, scene->canvas, &call);
}

static bool draw(void *opaque, const State *state, const Draw *d)
{
    DrawContext *c = opaque;

    if (cancelled(c->gpu)) {
        c->scene->complete = false;
        return false;
    }
    if (now() - c->gpu->started > COMMAND_SECONDS) {
        front_say(&c->gpu->front, SGX_GUEST, "a render is given up after %.0f "
                  "s: the rest of it is left out", COMMAND_SECONDS);
        c->scene->complete = false;
        return false;
    }
    c->gpu->stats.draws++;
    if (!draw_geometry(c, state, d)) {
        c->gpu->stats.skipped++;
        c->scene->complete = false;
    }
    return !vk_lost(c->gpu->vk);
}

/*
 * A parallelogram with a fragment program: transfers and backgrounds. Depth is
 * neither tested nor written.
 */
static bool draw_quad(SgxGpu *g, Scene *scene, uint32_t secondary,
                      uint32_t primary, const TransferObject *o,
                      const Rectangle *area)
{
    static const uint32_t order[6] = { 0, 1, 2, 1, 3, 2 };
    /* how much of each corner is in the four: the last is opposite of 0 */
    static const float share[4][3] = {
        { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { -1, 1, 1 },
    };
    DrawCall call = {
        .vertex = g->quad, .index_count = 6, .vertex_work = 16,
        .rectangles = 1, .rectangle = area, .depth_function = 7,
        .scale = { 2.0f / scene->width, 2.0f / scene->height, 1 },
        .offset = { -1, -1, 0 }, .line_width = 1,
    };
    float v[4][12] = { { 0 } };

    for (int i = 0; i < 4; i++) {
        for (int c = 0; c < 3; c++) {
            for (int k = 0; k < 2; k++) {
                v[i][k] += share[i][c] * o->position[c][k];
                for (unsigned t = 0; t < o->coords; t++) {
                    v[i][4 + t * 2 + k] += share[i][c] * o->coord[c][t][k];
                }
            }
        }
        v[i][3] = 1;
    }
    if (!upload(g, scene->canvas, v, 48, &call.primary) ||
        !upload(g, scene->canvas, order, 6, &call.indices) ||
        !draw_fragment(g, scene->canvas, secondary, primary, 0, &call)) {
        return false;
    }
    call.vertex_secondary = call.fragment_secondary;
    return vk_draw(g->vk, scene->canvas, &call);
}

/* ---- scenes ---- */

static unsigned round_up(unsigned n)
{
    return (n + 127) & ~127u;   /* few sizes: canvases are used again */
}

/* What a scene drew with is no longer needed. */
static void scene_release(SgxGpu *g, Scene *s)
{
    s->open = false;
    s->canvas = NULL;
    for (CachedTexture *t = g->textures; t; t = t->next) {
        t->scenes &= ~(1u << s->slot);
    }
    for (Program *p = g->programs; p; p = p->next) {
        p->scenes &= ~(1u << s->slot);
    }
}

static void scene_drop(SgxGpu *g, Scene *s)
{
    if (s->open) {
        vk_canvas_drop(g->vk, s->canvas);
        scene_release(g, s);
    }
}

static size_t canvas_bytes(const Scene *s)
{
    return (size_t)s->width * s->height * CANVAS_BYTES;
}

/* Scenes that the guest never ends must not take all memory. */
static void trim_scenes(SgxGpu *g, size_t bytes)
{
    for (;;) {
        Scene *oldest = NULL;
        size_t sum = bytes;

        for (int i = 0; i < MAX_SCENES; i++) {
            Scene *s = &g->scene[i];

            if (s->open) {
                sum += canvas_bytes(s);
                oldest = !oldest || s->started < oldest->started ? s : oldest;
            }
        }
        if (!oldest || sum <= CANVAS_MEMORY) {
            return;
        }
        front_say(&g->front, SGX_GUEST, "the scenes under way need more than "
                  "%zu bytes: scene 0x%x is dropped", CANVAS_MEMORY,
                  oldest->id);
        scene_drop(g, oldest);
    }
}

static bool read_target(SgxGpu *g, const Scene *s, uint32_t *pixels);

/*
 * A canvas for a scene whose target is known: black, or with what the target
 * has now.
 */
static bool scene_canvas(SgxGpu *g, Scene *s, float depth, bool load)
{
    uint8_t *contents;

    trim_scenes(g, canvas_bytes(s));
    s->canvas = vk_canvas(g->vk, s->width, s->height, depth,
                          load ? CANVAS_PIXELS : CANVAS_CLEAR, &contents);
    s->open = s->canvas != NULL;
    if (s->open && load && !read_target(g, s, (uint32_t *)contents)) {
        scene_drop(g, s);
    }
    return s->open;
}

static bool scene_open(SgxGpu *g, Scene *s, unsigned slot, uint32_t id,
                       uint32_t pixel_event)
{
    *s = (Scene) {
        .slot = slot, .id = id, .started = g->command, .complete = true
    };
    g->slot = slot;
    if (!front_target(&g->front, pixel_event, &s->target)) {
        return false;
    }
    s->width = round_up(s->target.x + s->target.width);
    s->height = round_up(s->target.y + s->target.height);
    s->mask[0] = target_area(&s->target);
    s->masks = 1;
    front_state_reset(&s->state);
    return true;
}

/* The pixels that a target has, in the shader's order */
static bool read_target(SgxGpu *g, const Scene *s, uint32_t *pixels)
{
    const Target *t = &s->target;
    unsigned size = t->bytes, stride = t->layout == 1 ? (t->stride + 31) & ~31u :
                                                       t->stride;
    unsigned rows = t->layout == 2 ? t->full_height : t->y + t->height;
    size_t bytes = (size_t)stride * (t->layout == 1 ? (rows + 31) & ~31u :
                                                      rows) * size;
    /* from the first row that is needed; in a buffer: single tiles or rows may
     * not be mapped, but then the target is not either */
    unsigned skip = t->layout == 2 ? 0 : t->layout == 1 ? t->y & ~31u : t->y;
    size_t before = (size_t)skip * stride * size;
    /* the end of the last row need not be there */
    size_t beyond = t->layout ? 0 : (size_t)(stride - t->x - t->width) * size;
    uint8_t *raw = guest_buffer(g, bytes), line[4096 * 4];

    memset(pixels, 0, (size_t)s->width * s->height * 4);
    if (!raw || bytes - before - beyond > UINT32_MAX ||
        !front_read(&g->front, t->address + before, raw + before,
                    bytes - before - beyond)) {
        front_say(&g->front, SGX_GUEST, "target 0x%08x, %ux%u, is not mapped",
                  t->address, t->width, t->height);
        return false;
    }
    for (unsigned y = t->y; y < t->y + t->height; y++) {
        for (unsigned x = t->x, n; x < t->x + t->width; x += n) {
            size_t at;

            if (t->layout == 2) {
                at = texture_twiddle(x, y, t->full_width, t->full_height);
                n = 1;
            } else if (t->layout == 1) {
                at = texture_tile(x, y, stride);
                n = 32 - x % 32;
            } else {
                at = (size_t)y * stride + x;
                n = t->width;
            }
            if (n > t->x + t->width - x) {
                n = t->x + t->width - x;
            }
            memcpy(line + (x - t->x) * size, raw + at * size, n * size);
        }
        target_unpack_row(t, line, pixels + (size_t)y * s->width + t->x,
                          t->width);
    }
    return true;
}

/* pixels of the canvas to the guest, in the target's format and layout */
static bool write_target(SgxGpu *g, const Target *t, Rectangle area,
                         const uint32_t *pixels)
{
    unsigned width = area.right - area.left, size = t->bytes;
    unsigned height = area.bottom - area.top;
    uint8_t row[4096 * 4], tile[32 * 32 * 4];
    bool ok = true;

    /*
     * The pixels are in memory that the Vulkan process can still write. They
     * are only pixels, and are packed into buffers of this process.
     */

    if (t->layout == 2) {
        /* the texels, and which of them there are */
        size_t texels = (size_t)t->full_width * t->full_height;
        uint8_t *out = guest_buffer(g, texels * (size + 1)), *there;

        if (!out) {
            return false;
        }
        there = out + texels * size;
        memset(there, 0, texels);
        for (unsigned y = 0; y < height; y++) {
            target_pack_row(t, pixels + (size_t)y * width, row, width);
            for (unsigned x = 0; x < width; x++) {
                size_t at = texture_twiddle(area.left + x, area.top + y,
                                            t->full_width, t->full_height);

                memcpy(out + at * size, row + x * size, size);
                there[at] = 1;
            }
        }
        /* only what was drawn: the rest can be anyone's */
        for (size_t at = 0, end; at < texels; at = end) {
            for (end = at + 1; end < texels && there[end] == there[at]; end++) {
            }
            if (there[at]) {
                ok &= g->host.write(g->host.opaque, t->address + at * size,
                                    out + at * size, (end - at) * size);
            }
        }
    } else if (t->layout == 1) {
        unsigned stride = (t->stride + 31) & ~31u;

        for (int ty = area.top & ~31; ty < area.bottom; ty += 32) {
            for (int tx = area.left & ~31; tx < area.right; tx += 32) {
                Rectangle part = intersect(area, (Rectangle) {
                    tx, ty, tx + 32, ty + 32
                });
                uint32_t at = t->address + texture_tile(tx, ty, stride) * size;
                unsigned n = part.right - part.left;
                bool whole = n == 32 && part.bottom - part.top == 32;

                for (int y = part.top; y < part.bottom; y++) {
                    unsigned in = ((y - ty) * 32 + part.left - tx) * size;

                    target_pack_row(t, pixels + (size_t)(y - area.top) *
                                    width + part.left - area.left, tile + in,
                                    n);
                    if (!whole) {
                        ok &= g->host.write(g->host.opaque, at + in, tile + in,
                                            n * size);
                    }
                }
                if (whole) {
                    ok &= g->host.write(g->host.opaque, at, tile,
                                        32 * 32 * size);
                }
            }
        }
    } else {
        for (int y = area.top; y < area.bottom; y++) {
            target_pack_row(t, pixels + (size_t)(y - area.top) * width, row,
                            width);
            ok &= g->host.write(g->host.opaque, t->address +
                                (y * t->stride + area.left) * size, row,
                                width * size);
        }
    }
    g->stats.bytes_written += (uint64_t)width * height * size;
    if (!ok) {
        front_say(&g->front, SGX_GUEST, "target 0x%08x, %ux%u, is not mapped",
                  t->address, t->width, t->height);
    }
    return ok;
}

typedef enum { DONE, FAILED, NO_MEMORY } Outcome;

/* "again": the caller can start over, so do not write what has gaps */
static Outcome scene_finish(SgxGpu *g, Scene *s, Rectangle area, bool again)
{
    double start = now(), drawn;
    CanvasResult result;
    const uint32_t *pixels = vk_canvas_finish(g->vk, s->canvas, area, &result);
    bool ok;

    scene_release(g, s);
    drawn = now();
    g->stats.seconds_gpu += drawn - start;
    g->stats.skipped += result.left_out;
    if (result.longest > g->stats.longest_submission) {
        g->stats.longest_submission = result.longest;
    }
    if (result.turns) {
        front_say(&g->front, SGX_GUEST, "a program of scene 0x%x was stopped "
                  "after %u turns of a loop", s->id, USSE_TURNS);
    }
    if (result.no_memory && again) {
        return NO_MEMORY;
    }
    if (result.left_out && !vk_lost(g->vk)) {
        char text[120];

        /* each time, it is not the guest's state */
        snprintf(text, sizeof(text), "%u draws are left out%s",
                 result.left_out, result.no_memory ?
                 ": there is no more device memory" : "");
        if (g->host.log) {
            g->host.log(g->host.opaque, SGX_HOST, text);
        }
    }
    ok = pixels && !s->unknown && !result.blank &&
         write_target(g, &s->target, area, pixels);
    g->stats.seconds_write += now() - drawn;
    return ok && !result.left_out && !result.turns ? DONE : FAILED;
}

/* ---- the device ---- */

static void __attribute__((format(printf, 2, 3)))
say_host(SgxGpu *g, const char *format, ...)
{
    char text[300];
    va_list args;

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (g->host.log) {
        g->host.log(g->host.opaque, SGX_HOST, text);
    }
}

/*
 * The file of compiled pipelines: this header, then what the driver gave. Only
 * the driver knows whether it can use it; here is checked that it is what was
 * written.
 */
typedef struct {
    uint32_t magic, size;
    uint64_t hash;
} CacheHeader;
#define CACHE_MAGIC         0x53475843
#define MAX_CACHE           ((size_t)16 << 20)

static void *load_cache(SgxGpu *g, size_t *size)
{
    FILE *f = g->cache_file ? fopen(g->cache_file, "rb") : NULL;
    CacheHeader h;
    void *data = NULL;

    if (f && fread(&h, sizeof(h), 1, f) == 1 && h.magic == CACHE_MAGIC &&
        h.size && h.size <= MAX_CACHE && (data = malloc(h.size)) &&
        (fread(data, h.size, 1, f) != 1 || fgetc(f) != EOF ||
         hash_bytes(data, h.size) != h.hash)) {
        free(data);
        data = NULL;
    }
    if (f) {
        fclose(f);
    }
    *size = data ? h.size : 0;
    return data;
}

static void save_cache(SgxGpu *g)
{
    CacheHeader h = { .magic = CACHE_MAGIC };
    size_t size;
    void *data;
    char *part;
    FILE *f;
    bool ok;

    if (!g->cache_file || !g->vk || vk_lost(g->vk) || cancelled(g) ||
        !(data = vk_cache(g->vk, &size))) {
        return;
    }
    part = malloc(strlen(g->cache_file) + 6);
    if (size <= MAX_CACHE && part) {
        h.size = size;
        h.hash = hash_bytes(data, size);
        sprintf(part, "%s.part", g->cache_file);
        f = fopen(part, "wb");
        ok = f && fwrite(&h, sizeof(h), 1, f) == 1 &&
             fwrite(data, size, 1, f) == 1;
        ok = f && !fclose(f) && ok;
        if (!ok || rename(part, g->cache_file)) {
            say_host(g, "cannot write %s", g->cache_file);
            remove(part);
        }
    }
    free(part);
    free(data);
}

/* Without the device, but with what is known about the guest's programs */
static void close_device(SgxGpu *g)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        scene_drop(g, &g->scene[i]);
    }
    while (g->textures) {
        texture_drop(g, &g->textures);
    }
    for (Program *p = g->programs; p; p = p->next) {
        vk_module_free(g->vk, p->module);
        p->module = NULL;
        p->scenes = 0;
    }
    vk_module_free(g->vk, g->quad);
    g->quad = NULL;
    vk_free(g->vk);
    g->vk = NULL;
}

static bool open_device(SgxGpu *g)
{
    VkLog log = { g->host.opaque, g->host.log };
    VkSettings settings = {
        .device = g->options.device, .validation = g->options.validation,
        .memory = g->options.memory, .server = g->server,
        .cancel = g->options.cancel,
    };
    void *cache = load_cache(g, &settings.cache_size);

    settings.cache = cache;
    g->vk = vk_new(&settings, &log);
    free(cache);
    if (g->vk && !(g->quad = vk_module(g->vk, NULL, 0))) {
        close_device(g);
    }
    return g->vk != NULL;
}

/* When to try again: at once the first time, then later and later */
#define MAX_PAUSE           30.0
static void set_pause(SgxGpu *g)
{
    double pause = 0;

    g->lost_at = now();
    if (cancelled(g)) {
        g->retry_at = 0;        /* it was not the device's fault */
        return;
    }
    if (g->losses) {
        pause = 0.25 * (1u << (g->losses < 8 ? g->losses : 8));
        pause = pause > MAX_PAUSE ? MAX_PAUSE : pause;
        say_host(g, "nothing is drawn for %.1f s, then Vulkan is started again",
                 pause);
    }
    g->losses++;
    g->retry_at = g->lost_at + pause;
}

/*
 * The device is lost, and the scenes under way with it. If a pipeline was
 * being compiled: one of its two programs is not tried again, at once if it
 * took too long, or when that happens for the second time.
 */
static void device_lost(SgxGpu *g)
{
    unsigned scenes = 0;
    Program *worst = NULL;

    for (int i = 0; i < MAX_SCENES; i++) {
        scenes += g->scene[i].open;
    }
    for (Program *p = g->programs; p; p = p->next) {
        if (vk_module_blamed(g->vk, p->module) &&
            (!worst || p->reflection.instructions >
                       worst->reflection.instructions)) {
            worst = p;
        }
    }
    if (worst && !cancelled(g) &&
        (++worst->crashes > 1 || vk_timed_out(g->vk))) {
        worst->refused = true;
        say_host(g, "the driver cannot compile %s program 0x%08x: what it "
                 "draws is left out from now on",
                 worst->config.stage == USSE_VERTEX ? "vertex" : "fragment",
                 worst->config.address);
    }
    if (scenes) {
        say_host(g, "%u scenes under way are dropped", scenes);
    }
    close_device(g);
    set_pause(g);
}

/* A new command. False: there is no device now. */
static bool begin_command(SgxGpu *g, const uint32_t *code_base)
{
    g->command++;
    g->started = now();
    g->steps = COMMAND_STEPS;
    g->front.code_base = code_base;
    if (g->vk && vk_lost(g->vk)) {
        device_lost(g);
    }
    if (!g->vk) {
        if (g->started < g->retry_at || cancelled(g)) {
            g->refused++;
            return false;
        }
        if (!open_device(g)) {
            set_pause(g);
            g->refused++;
            return false;
        }
        say_host(g, "Vulkan is started again; %u commands were not drawn",
                 g->refused);
        g->refused = 0;
    }
    return true;
}

/* It went well for a while: the next loss is a first one again */
static void device_good(SgxGpu *g)
{
    if (g->losses && now() - g->lost_at > 10) {
        g->losses = 0;
    }
}

/* ---- the interface ---- */

static bool translate_hook(void *opaque, const UsseConfig *config,
                           uint32_t **words, size_t *count,
                           UsseReflection *reflection, UsseError *error)
{
    (void)opaque;
    return usse_translate(config, words, count, reflection, error);
}

static bool secondary_hook(void *opaque, uint32_t address, uint32_t code_base,
                           UsseRead read, void *read_opaque, uint32_t *sa,
                           unsigned words, unsigned *steps, UsseError *error)
{
    (void)opaque;
    return usse_run_secondary(address, code_base, read, read_opaque, sa, words,
                              steps, error);
}

static bool vertex_hook(void *opaque, uint32_t address, uint32_t code_base,
                        UsseRead read, void *read_opaque, uint32_t *pa,
                        unsigned pa_words, uint32_t *sa, unsigned sa_words,
                        unsigned *steps, uint32_t *out, UsseError *error)
{
    (void)opaque;
    return usse_run_vertex(address, code_base, read, read_opaque, pa, pa_words,
                           sa, sa_words, steps, out, error);
}

SgxGpu *sgx_gpu_new(const SgxHost *host, const SgxOptions *options)
{
    SgxGpu *g = calloc(1, sizeof(*g));

    if (!g) {
        return NULL;
    }
    g->host = *host;
    g->options = *options;
    if (!g->options.texture_memory) {
        g->options.texture_memory = TEXTURE_MEMORY;
    }
    if (!g->options.memory) {
        g->options.memory = DEVICE_MEMORY;
    }
    if (options->cache_file) {
        g->cache_file = strdup(options->cache_file);
    }
    if (options->server) {
        g->server = strdup(options->server);
    }
    g->compiler = options->compiler ? *options->compiler : (SgxCompiler) {
        NULL, translate_hook, secondary_hook, vertex_hook
    };
    g->front.host = &g->host;
    g->front.said = g->said;
    if (!open_device(g)) {
        sgx_gpu_free(g);
        return NULL;
    }
    return g;
}

void sgx_gpu_free(SgxGpu *g)
{
    if (g) {
        if (g->vk) {
            save_cache(g);
            close_device(g);
        }
        while (g->programs) {
            program_drop(g, &g->programs);
        }
        free(g->cache_file);
        free(g->server);
        free(g->guest);
        free(g);
    }
}

const char *sgx_gpu_name(const SgxGpu *g)
{
    return g->vk ? vk_name(g->vk) : "none";
}

void sgx_gpu_stats(const SgxGpu *g, SgxStats *stats)
{
    *stats = g->stats;
    stats->pipelines = g->vk ? vk_pipelines(g->vk) : 0;
    stats->programs_kept = g->program_count;
    stats->texture_bytes = g->texture_bytes;
    stats->losses = g->losses;
}

void sgx_gpu_reset(SgxGpu *g)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        scene_drop(g, &g->scene[i]);
    }
}

void sgx_gpu_drop(SgxGpu *g, uint32_t address)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        Scene *s = &g->scene[i];

        if (s->open && (s->id == address || s->context == address)) {
            front_say(&g->front, SGX_GUEST, "scene 0x%x ends without its last "
                      "kick", s->id);
            scene_drop(g, s);
        }
    }
}

typedef struct {
    uint32_t magic, scene_bytes;        /* another build has another Scene */
    uint32_t scenes, reserved;
} SavedHeader;                          /* then: Scene, contents, Scene, ... */
#define SAVED_MAGIC         0x53475833

void *sgx_gpu_save(SgxGpu *g, size_t *size)
{
    SavedHeader h = { SAVED_MAGIC, sizeof(Scene), 0, 0 };
    uint8_t *data, *p;

    *size = sizeof(h);
    for (int i = 0; i < MAX_SCENES; i++) {
        if (g->scene[i].open) {
            h.scenes++;
            *size += sizeof(Scene) + canvas_bytes(&g->scene[i]);
        }
    }
    data = malloc(*size);
    if (!data || (h.scenes && (!g->vk || vk_lost(g->vk)))) {
        goto failed;
    }
    memcpy(data, &h, sizeof(h));
    p = data + sizeof(h);
    for (int i = 0; i < MAX_SCENES; i++) {
        Scene *s = &g->scene[i], saved = *s;
        const uint8_t *contents;
        uint8_t *again;
        CanvasResult result;

        if (!s->open) {
            continue;
        }
        saved.canvas = NULL;
        memcpy(p, &saved, sizeof(saved));
        p += sizeof(saved);
        contents = vk_canvas_save(g->vk, s->canvas, &result);
        scene_release(g, s);
        if (!contents) {
            goto failed;
        }
        memcpy(p, contents, canvas_bytes(s));
        s->canvas = vk_canvas(g->vk, s->width, s->height, 1, CANVAS_SAVED,
                              &again);
        if (!s->canvas) {
            goto failed;
        }
        s->open = true;
        s->complete &= !result.left_out;
        memcpy(again, p, canvas_bytes(s));
        p += canvas_bytes(s);
    }
    return data;

failed:
    free(data);
    *size = 0;
    return NULL;
}

bool sgx_gpu_load(SgxGpu *g, const void *data, size_t size)
{
    const uint8_t *p = data, *end = p + size;
    SavedHeader h;

    sgx_gpu_reset(g);
    if (size < sizeof(h)) {
        return false;
    }
    memcpy(&h, p, sizeof(h));
    p += sizeof(h);
    if (h.magic != SAVED_MAGIC || h.scene_bytes != sizeof(Scene) ||
        h.scenes > MAX_SCENES || !g->vk || vk_lost(g->vk)) {
        return false;
    }
    for (unsigned i = 0; i < h.scenes; i++) {
        Scene *s = &g->scene[i];
        const Target *t = &s->target;
        uint8_t *contents;

        if ((size_t)(end - p) < sizeof(*s)) {
            return false;
        }
        memcpy(s, p, sizeof(*s));
        p += sizeof(*s);
        s->open = false;
        s->slot = i;
        s->started = g->command;
        if (t->x > 4095 || t->y > 4095 || !t->width || !t->height ||
            t->width > 4096 || t->height > 4096 || t->bytes > 4 ||
            s->width != round_up(t->x + t->width) ||
            s->height != round_up(t->y + t->height) ||
            s->masks > MAX_RECTANGLES || (size_t)(end - p) < canvas_bytes(s)) {
            return false;
        }
        s->canvas = vk_canvas(g->vk, s->width, s->height, 1, CANVAS_SAVED,
                              &contents);
        s->open = s->canvas != NULL;
        if (!s->open) {
            return false;
        }
        memcpy(contents, p, canvas_bytes(s));
        p += canvas_bytes(s);
    }
    return p == end;
}

/*
 * The background object fills the target before the first draw. The driver has
 * it sample the target itself, so that what is there stays: the texture's
 * order of channels undoes that of the pixel back end. (seen)
 */
static bool draw_background(SgxGpu *g, Scene *s, const uint32_t word[3])
{
    Rectangle all = target_area(&s->target);
    TransferObject o = {
        .position = { { 0, 0 }, { all.right, 0 }, { 0, all.bottom } },
    };
    PixelProgram pixel;

    if (!PDS_WORDS(word[2])) {
        front_say(&g->front, SGX_UNKNOWN, "background object %08x %08x %08x",
                  word[0], word[1], word[2]);
        return false;
    }
    if (!front_pixel_program(&g->front, word[2], &pixel)) {
        return false;
    }
    for (unsigned i = 0; i < pixel.inputs; i++) {
        const UsseInput *in = &pixel.input[i];
        Texture t;

        /* the coordinates go from 0 to 1 over the texture */
        if (!in->sampled || in->slot >= 4 ||
            !front_texture(&g->front, pixel.texture[in->unit], &t)) {
            front_say(&g->front, SGX_UNKNOWN, "background object: input %u is "
                      "varying %u", i, in->slot);
            return false;
        }
        o.coord[1][in->slot][0] = (float)all.right / t.width;
        o.coord[2][in->slot][1] = (float)all.bottom / t.height;
        if (in->slot >= o.coords) {
            o.coords = in->slot + 1;
        }
    }
    return draw_quad(g, s, word[0], word[2], &o, &all);
}

static Scene *find_scene(SgxGpu *g, const SgxRender *r)
{
    Scene *s = NULL, *oldest = &g->scene[0];

    for (int i = 0; i < MAX_SCENES; i++) {
        if (g->scene[i].open && g->scene[i].id == r->scene) {
            s = &g->scene[i];
        }
    }
    if (s && !r->first) {
        return s;
    }
    if (s) {
        front_say(&g->front, SGX_GUEST, "a scene starts before the one before "
                  "it has ended");
        scene_drop(g, s);
    } else if (!r->first) {
        front_say(&g->front, SGX_GUEST, "a scene goes on whose start was not "
                  "seen");
    }
    for (int i = 0; i < MAX_SCENES && !s; i++) {
        if (!g->scene[i].open) {
            s = &g->scene[i];
        } else if (g->scene[i].started < oldest->started) {
            oldest = &g->scene[i];
        }
    }
    if (!s) {
        front_say(&g->front, SGX_GUEST, "more than %d scenes under way",
                  MAX_SCENES);
        s = oldest;
        scene_drop(g, s);
    }
    if (!scene_open(g, s, s - g->scene, r->scene, r->pixel_event) ||
        !scene_canvas(g, s, r->background_depth, false)) {
        return NULL;
    }
    s->context = r->context;
    s->complete = r->first;
    if (!draw_background(g, s, r->background)) {
        /* then the target's pixels, which it mostly is, or none at all */
        s->complete = false;
        scene_drop(g, s);
        if (!scene_canvas(g, s, r->background_depth, true)) {
            s->unknown = true;
            if (!scene_canvas(g, s, r->background_depth, false)) {
                return NULL;
            }
        }
    }
    return s;
}

static Outcome render(SgxGpu *g, const SgxRender *r, bool again)
{
    DrawContext c = { g, NULL };
    Outcome outcome;

    g->front.yuv = r->yuv;
    if (!begin_command(g, r->code_base) || !(c.scene = find_scene(g, r))) {
        return FAILED;
    }
    g->slot = c.scene->slot;
    if (!front_stream(&g->front, r->vdm, &c.scene->state, draw, &c)) {
        c.scene->complete = false;
    }
    outcome = c.scene->complete ? DONE : FAILED;
    g->stats.seconds_front += now() - g->started;
    if (r->last && !vk_lost(g->vk)) {
        Outcome end = scene_finish(g, c.scene, target_area(&c.scene->target),
                                   again);

        outcome = end != DONE ? end : outcome;
    }
    return outcome;
}

/* What is drawn for a transfer: does its result depend on what is there? */
static bool needs_target(SgxGpu *g, uint32_t primary)
{
    PixelProgram pixel;
    UsseConfig config = { .stage = USSE_FRAGMENT };
    const Program *p;

    if (!front_pixel_program(&g->front, primary, &pixel)) {
        return false;           /* it will not be drawn either */
    }
    config.address = pixel.code;
    config.code_base = pixel.code_base;
    config.inputs = pixel.inputs;
    memcpy(config.input, pixel.input, sizeof(config.input));
    p = find_program(g, &config);
    return p && (p->reflection.reads_pixel || p->reflection.discards);
}

static Outcome transfer(SgxGpu *g, const SgxTransfer *t, bool again)
{
    TransferObject o;
    Rectangle area;
    Scene s;
    const float (*p)[3] = (const float (*)[3])o.position;

    g->front.yuv = NULL;                /* not seen in transfers */
    if (!begin_command(g, t->code_base) ||
        !front_transfer(&g->front, t->stream_window, t->flags, &o)) {
        return FAILED;
    }
    /* upright: the first corner shares a coordinate with each other one */
    if (!(p[0][0] == p[1][0] && p[0][1] == p[2][1]) &&
        !(p[0][0] == p[2][0] && p[0][1] == p[1][1])) {
        front_say(&g->front, SGX_UNKNOWN, "transfer %08x is not upright",
                  t->flags);
        return FAILED;
    }
    if (!scene_open(g, &s, MAX_SCENES, 0, t->pixel_event)) {
        return FAILED;
    }
    /* what the object does not cover stays as it is */
    area = intersect(target_area(&s.target), (Rectangle) {
        ceilf(fminf(p[1][0], p[2][0]) - 0.5f),
        ceilf(fminf(p[1][1], p[2][1]) - 0.5f),
        ceilf(fmaxf(p[1][0], p[2][0]) - 0.5f),
        ceilf(fmaxf(p[1][1], p[2][1]) - 0.5f),
    });
    area = intersect(area, (Rectangle) {
        (t->first_tile >> 16) * 32, (t->first_tile & 0xffff) * 32,
        ((t->last_tile >> 16) + 1) * 32, ((t->last_tile & 0xffff) + 1) * 32,
    });
    if (empty(area)) {
        front_say(&g->front, SGX_GUEST, "transfer %08x covers nothing",
                  t->flags);
        return FAILED;
    }
    g->stats.draws++;
    if (!scene_canvas(g, &s, 1, needs_target(g, o.primary)) ||
        !draw_quad(g, &s, o.secondary, o.primary, &o, &area)) {
        g->stats.skipped++;
        scene_drop(g, &s);
        scene_release(g, &s);
        return FAILED;
    }
    g->stats.seconds_front += now() - g->started;
    return scene_finish(g, &s, area, again);
}

/*
 * Render or transfer. The guest's memory is as it was as long as the guest has
 * not been told and the target is not written. So if the device has just gone,
 * or its memory was full of what other scenes needed, it can be done again.
 */
static bool command(SgxGpu *g, const SgxRender *r, const SgxTransfer *t)
{
    bool whole = !r || (r->first && r->last);
    SgxStats before = g->stats;

    for (bool again = whole; ; again = false) {
        Outcome outcome = r ? render(g, r, again) : transfer(g, t, again);
        bool lost = g->vk && vk_lost(g->vk);

        if (lost && again) {
            /* not if it was this command that took too long */
            again = !vk_timed_out(g->vk) && !g->losses && !cancelled(g);
        }
        if (lost) {
            device_lost(g);     /* now, for the messages to be in order */
        } else if (outcome == DONE) {
            device_good(g);
        }
        if (!again || !(lost || outcome == NO_MEMORY)) {
            return outcome == DONE && !lost;
        }
        if (!lost) {
            size_t most = g->options.texture_memory;

            g->options.texture_memory = 0;
            trim_textures(g, 0);
            g->options.texture_memory = most;
        }
        g->stats = before;
    }
}

bool sgx_gpu_render(SgxGpu *g, const SgxRender *r)
{
    g->stats.renders++;
    return command(g, r, NULL);
}

bool sgx_gpu_transfer(SgxGpu *g, const SgxTransfer *t)
{
    g->stats.transfers++;
    return command(g, NULL, t);
}
