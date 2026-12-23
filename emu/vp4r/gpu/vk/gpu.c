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
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint32_t address, word;
} CodeWord;

typedef struct Program Program;
struct Program {
    Program *next;
    UsseConfig config;
    CodeWord *code;             /* all that the compiler has read */
    unsigned code_words;
    GpuModule *module;          /* NULL: cannot be translated */
    UsseReflection reflection;
    uint64_t checked;           /* command in which "code" was last compared */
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
};

#define MAX_SCENES          16
#define MAX_RECTANGLES      64
typedef struct {
    bool open;
    uint32_t id;
    uint64_t started;           /* command */
    Target target;
    Canvas *canvas;             /* its pixel 0, 0 is the target's */
    unsigned width, height;     /* of the canvas */
    State state;
    /* where drawing is allowed: rectangles that do not overlap */
    Rectangle mask[MAX_RECTANGLES];
    unsigned masks;
    bool complete;              /* nothing was left out */
} Scene;

#define MAX_LOSSES          3
struct SgxGpu {
    SgxHost host;
    SgxCompiler compiler;
    SgxOptions options;
    char *cache_file;
    Front front;
    uint64_t said[FRONT_MAX_SAID];
    Vk *vk;
    unsigned losses;
    GpuModule *quad;            /* vertex stage of transfers, backgrounds */
    Program *programs;
    CachedTexture *textures;
    size_t texture_bytes;
    Scene scene[MAX_SCENES];
    uint64_t command;
    uint32_t transfer_offset;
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
            v->flat != w->flat || v->sampled != w->sampled ||
            v->cube != w->cube || v->unit != w->unit) {
            return false;
        }
    }
    return true;
}

static void program_free(SgxGpu *g, Program *p)
{
    vk_module_free(g->vk, p->module);
    free(p->code);
    free(p);
}

/* NULL: it cannot be translated; the log says so */
static Program *find_program(SgxGpu *g, UsseConfig *config)
{
    CodeReader reader = { .gpu = g, .size = 256 };
    UsseError error = { 0 };
    uint32_t *words = NULL;
    size_t count = 0;
    Program *p;

    config->pixel = USSE_PIXEL_INTERLOCK;
    config->read = read_code;
    for (Program **link = &g->programs; (p = *link); link = &p->next) {
        if (same_config(&p->config, config)) {
            if (program_valid(g, p)) {
                return p->module ? p : NULL;
            }
            /* the guest has put other code there */
            *link = p->next;
            program_free(g, p);
            break;
        }
    }
    p = calloc(1, sizeof(*p));
    reader.code = malloc(reader.size * sizeof(*reader.code));
    if (!p || !reader.code) {
        free(p);
        free(reader.code);
        return NULL;
    }
    config->opaque = &reader;
    if (g->compiler.translate(g->compiler.opaque, config, &words, &count,
                              &p->reflection, &error)) {
        p->module = vk_module(g->vk, words, count);
        g->stats.programs++;
    } else {
        front_say(&g->front, SGX_UNKNOWN, "%s program 0x%08x: 0x%08x: "
                  "%08x %08x: %s", config->stage == USSE_VERTEX ? "vertex" :
                  "fragment", config->address, error.address,
                  (uint32_t)error.code, (uint32_t)(error.code >> 32),
                  error.reason);
    }
    free(words);
    /* a program that failed is kept as well, so that it is not tried again */
    p->config = *config;
    p->config.opaque = NULL;
    p->code = reader.code;
    p->code_words = reader.words;
    p->checked = g->command;
    p->next = g->programs;
    g->programs = p;
    return p->module ? p : NULL;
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
                                             sa, USSE_MAX_SECONDARY, &error)) {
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

/* Bring the cache below its limit, but keep what open scenes draw with. */
static void trim_textures(SgxGpu *g)
{
    uint64_t oldest = g->command;

    for (int i = 0; i < MAX_SCENES; i++) {
        if (g->scene[i].open && g->scene[i].started < oldest) {
            oldest = g->scene[i].started;
        }
    }
    while (g->texture_bytes > g->options.texture_memory) {
        CachedTexture **worst = NULL;

        for (CachedTexture **l = &g->textures; *l; l = &(*l)->next) {
            if ((*l)->used < oldest && (!worst || (*l)->used <
                                                  (*worst)->used)) {
                worst = l;
            }
        }
        if (!worst) {
            return;
        }
        texture_drop(g, worst);
    }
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
            return c->texture;
        }
    }
    if (!texture_plan(&g->front, &t, &plan)) {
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
    for (c = g->textures; c; c = c->next) {
        if (c->hash == hash && c->word[1] == word[1] &&
            c->word[3] == word[3] && !((c->word[0] ^ word[0]) & mask)) {
            /* the same picture, maybe in another place now */
            c->word[2] = word[2];
            c->checked = c->used = g->command;
            return c->texture;
        }
    }
    trim_textures(g);
    c = calloc(1, sizeof(*c));
    if (!c || !(c->texture = vk_texture(g->vk, &plan, &texels))) {
        free(c);
        return NULL;
    }
    texture_unpack(&t, &plan, guest, texels);
    memcpy(c->word, word, sizeof(c->word));
    c->hash = hash;
    c->bytes = plan.host_size;
    c->checked = c->used = g->command;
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

/* Keep the part of a polygon on one side of a line across "axis" (0: x). */
static unsigned cut_polygon(float (*in)[2], unsigned n, float (*out)[2],
                            int axis, float at, int keep)
{
    unsigned m = 0;

    for (unsigned i = 0; i < n; i++) {
        const float *a = in[i], *b = in[(i + 1) % n];
        float da = keep * (a[axis] - at), db = keep * (b[axis] - at);

        if (da >= 0) {
            memcpy(out[m++], a, 8);
        }
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            float t = da / (da - db);

            out[m][0] = a[0] + (b[0] - a[0]) * t;
            out[m][1] = a[1] + (b[1] - a[1]) * t;
            out[m][axis] = at;
            m++;
        }
    }
    return m;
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
        float a[8][2], b[8][2], twice = 0;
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

static uint32_t *read_indices(SgxGpu *g, const Draw *d, uint32_t *first,
                              uint32_t *last)
{
    unsigned size = d->index32 ? 4 : 2;
    uint32_t *index = malloc((d->count + 1) * sizeof(*index));
    uint8_t *raw = guest_buffer(g, d->count * size + 1);

    if (!index || !raw || !front_read(&g->front, d->index_address, raw,
                                      d->count * size)) {
        front_say(&g->front, SGX_GUEST, "%u indices at 0x%08x are not mapped",
                  d->count, d->index_address);
        free(index);
        return NULL;
    }
    *first = d->count ? UINT32_MAX : 0;
    *last = 0;
    for (unsigned i = 0; i < d->count; i++) {
        uint32_t v = raw[i * size] | raw[i * size + 1] << 8;

        if (d->index32) {
            v |= raw[i * 4 + 2] << 16 | (uint32_t)raw[i * 4 + 3] << 24;
        }
        v += d->index_offset;
        index[i] = v;
        *first = v < *first ? v : *first;
        *last = v > *last ? v : *last;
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
                 span <= (256u << 20) && (raw = guest_buffer(g, span)) &&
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
#define MAX_MASK_VERTICES   256
static bool draw_mask(DrawContext *c, const State *s, const Draw *d,
                      const VertexProgram *p, const uint32_t *index,
                      const uint32_t *sa)
{
    SgxGpu *g = c->gpu;
    unsigned words = p->words ? p->words : 1, triangles;
    CodeReader reader = { .gpu = g };
    float at[MAX_MASK_VERTICES][2], scale[2], offset[2];
    Triangle triangle[MAX_MASK_VERTICES];
    uint32_t *pa, secondary[USSE_MAX_SECONDARY];
    bool ok, allow = !(s->front.a & ISP_HAS_C) || (s->front.c & ISP_C_ALLOW);
    Rectangle in, r;

    if ((d->primitive != PRIM_TRIANGLES && d->primitive != PRIM_STRIP &&
         d->primitive != PRIM_FAN) || d->count > MAX_MASK_VERTICES) {
        front_say(&g->front, SGX_UNKNOWN, "mask of primitive %u, %u indices",
                  d->primitive, d->count);
        return false;
    }
    if (d->count < 3) {
        return true;
    }
    pa = malloc((size_t)words * d->count * 4);
    ok = pa && read_vertices(g, p, words, index, 0, d->count, pa);
    viewport(s, scale, offset);
    for (unsigned i = 0; ok && i < d->count; i++) {
        UsseError error = { 0 };
        uint32_t out[USSE_MAX_REGS] = { 0 };
        float o[4];

        memcpy(secondary, sa, sizeof(secondary));
        ok = g->compiler.run_vertex(g->compiler.opaque, p->code, p->code_base,
                                    read_code, &reader, pa + i * words, words,
                                    secondary, USSE_MAX_SECONDARY, out,
                                    &error);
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
    triangles = d->primitive == PRIM_TRIANGLES ? d->count / 3 : d->count - 2;
    for (unsigned t = 0; t < triangles; t++) {
        unsigned first = d->primitive == PRIM_TRIANGLES ? t * 3 :
                         d->primitive == PRIM_STRIP ? t : 0;
        unsigned next = d->primitive == PRIM_FAN ? t + 1 : first + 1;

        memcpy(triangle[t].at[0], at[first], 8);
        memcpy(triangle[t].at[1], at[next], 8);
        memcpy(triangle[t].at[2], at[next + 1], 8);
    }
    in = intersect((Rectangle) { 0, 0, c->scene->width, c->scene->height },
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
    const Target *t = &scene->target;
    Rectangle limit = intersect(
        (Rectangle) { s->clip[0], s->clip[1], s->clip[2], s->clip[3] },
        (Rectangle) { t->x, t->y, t->x + t->width, t->y + t->height });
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
        bool cube = false;

        if (i < pixel->textures) {
            word = pixel->texture[i];
            for (unsigned n = 0; n < pixel->inputs; n++) {
                const UsseInput *in = &pixel->input[n];

                cube |= in->sampled && in->unit == i && in->cube;
            }
        } else {
            const UsseTexture *t = &r->texture[i - pixel->textures];

            unit = t->unit;
            word = sa + t->reg;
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
    DrawCall call = { .primitive = d->primitive, .index_count = d->count };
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
        !(index = read_indices(g, d, &first, &last))) {
        return false;
    }
    if (pass == PASS_MASK) {
        ok = draw_mask(c, s, d, &vertex, index, sa);
        free(index);
        return ok;
    }
    call.rectangle = rectangles;
    call.rectangles = visible(scene, s, rectangles);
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
    static const uint32_t order[4] = { 0, 1, 2, 3 };
    /* how much of each corner is in the four: the last is opposite of 0 */
    static const float share[4][3] = {
        { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { -1, 1, 1 },
    };
    DrawCall call = {
        .vertex = g->quad, .primitive = PRIM_STRIP, .index_count = 4,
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
        !upload(g, scene->canvas, order, 4, &call.indices) ||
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

static bool scene_open(SgxGpu *g, Scene *s, uint32_t id, uint32_t pixel_event,
                       float depth)
{
    *s = (Scene) { .id = id, .started = g->command, .complete = true };
    if (!front_target(&g->front, pixel_event, &s->target)) {
        return false;
    }
    s->width = round_up(s->target.x + s->target.width);
    s->height = round_up(s->target.y + s->target.height);
    s->mask[0] = (Rectangle) { 0, 0, s->width, s->height };
    s->masks = 1;
    front_state_reset(&s->state);
    s->canvas = vk_canvas(g->vk, s->width, s->height, depth);
    s->open = s->canvas != NULL;
    return s->open;
}

static void scene_drop(SgxGpu *g, Scene *s)
{
    if (s->open) {
        vk_canvas_drop(g->vk, s->canvas);
        s->open = false;
    }
}

static Rectangle target_area(const Target *t)
{
    return (Rectangle) { t->x, t->y, t->x + t->width, t->y + t->height };
}

/* pixels of the canvas to the guest, in the target's format and layout */
static bool write_target(SgxGpu *g, const Target *t, Rectangle area,
                         const uint32_t *pixels)
{
    unsigned width = area.right - area.left, size = t->bytes;
    unsigned height = area.bottom - area.top;
    uint8_t row[4096 * 4], tile[32 * 32 * 4];
    bool ok = true;

    if (t->layout == 2) {
        /* front_target() lets only whole ones pass */
        size_t bytes = (size_t)width * height * size;
        uint8_t *out = guest_buffer(g, bytes);

        if (!out || width != t->width || height != t->height) {
            front_say(&g->front, SGX_UNKNOWN, "a part of a twiddled target");
            return false;
        }
        for (unsigned y = 0; y < height; y++) {
            target_pack_row(t, pixels + (size_t)y * width, row, width);
            for (unsigned x = 0; x < width; x++) {
                memcpy(out + (size_t)size * texture_twiddle(x, y, width,
                                                            height),
                       row + x * size, size);
            }
        }
        ok = g->host.write(g->host.opaque, t->address, out, bytes);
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

static bool scene_finish(SgxGpu *g, Scene *s, Rectangle area)
{
    double start = now(), drawn;
    const uint32_t *pixels = vk_canvas_finish(g->vk, s->canvas, area);
    bool ok;

    s->open = false;
    drawn = now();
    g->stats.seconds_gpu += drawn - start;
    ok = pixels && write_target(g, &s->target, area, pixels);
    g->stats.seconds_write += now() - drawn;
    return ok;
}

/* ---- the device ---- */

static void forget_device(SgxGpu *g)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        scene_drop(g, &g->scene[i]);
    }
    while (g->textures) {
        texture_drop(g, &g->textures);
    }
    while (g->programs) {
        Program *p = g->programs;

        g->programs = p->next;
        program_free(g, p);
    }
    vk_module_free(g->vk, g->quad);
    g->quad = NULL;
    vk_free(g->vk);
    g->vk = NULL;
}

static bool open_device(SgxGpu *g)
{
    VkLog log = { g->host.opaque, g->host.log };

    g->vk = vk_new(g->options.device, g->options.validation, g->cache_file,
                   &log);
    if (!g->vk) {
        return false;
    }
    g->quad = vk_module(g->vk, NULL, 0);
    if (!g->quad) {
        forget_device(g);
        return false;
    }
    return true;
}

/*
 * A new command. After the loss of the device: go on with a new one, a few
 * times at most. Scenes under way are lost with it.
 */
static bool begin_command(SgxGpu *g, const uint32_t *code_base)
{
    g->command++;
    g->front.code_base = code_base;
    if (g->vk && !vk_lost(g->vk)) {
        return true;
    }
    if (g->vk) {
        forget_device(g);
    }
    if (g->losses == MAX_LOSSES) {
        return false;
    }
    g->losses++;
    if (g->host.log) {
        g->host.log(g->host.opaque, SGX_HOST, "Vulkan: starting again");
    }
    return open_device(g);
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
                           unsigned words, UsseError *error)
{
    (void)opaque;
    return usse_run_secondary(address, code_base, read, read_opaque, sa, words,
                              error);
}

static bool vertex_hook(void *opaque, uint32_t address, uint32_t code_base,
                        UsseRead read, void *read_opaque, uint32_t *pa,
                        unsigned pa_words, uint32_t *sa, unsigned sa_words,
                        uint32_t *out, UsseError *error)
{
    (void)opaque;
    return usse_run_vertex(address, code_base, read, read_opaque, pa, pa_words,
                           sa, sa_words, out, error);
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
        g->options.texture_memory = 192u << 20;
    }
    if (options->cache_file) {
        g->cache_file = strdup(options->cache_file);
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
            forget_device(g);
        }
        free(g->cache_file);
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
}

void sgx_gpu_reset(SgxGpu *g)
{
    for (int i = 0; i < MAX_SCENES; i++) {
        scene_drop(g, &g->scene[i]);
    }
    g->transfer_offset = 0;
}

typedef struct {
    uint32_t magic, scene_bytes;        /* another build has another Scene */
    uint32_t scenes, transfer_offset;
} SavedHeader;                          /* then: Scene, contents, Scene, ... */
#define SAVED_MAGIC         0x53475831

static size_t canvas_bytes(const Scene *s)
{
    return (size_t)s->width * s->height * CANVAS_BYTES;
}

void *sgx_gpu_save(SgxGpu *g, size_t *size)
{
    SavedHeader h = { SAVED_MAGIC, sizeof(Scene), 0, g->transfer_offset };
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

        if (!s->open) {
            continue;
        }
        saved.canvas = NULL;
        memcpy(p, &saved, sizeof(saved));
        p += sizeof(saved);
        s->open = false;
        if (!vk_canvas_save(g->vk, s->canvas, p)) {
            goto failed;
        }
        s->canvas = vk_canvas_load(g->vk, s->width, s->height, p);
        s->open = s->canvas != NULL;
        if (!s->open) {
            goto failed;
        }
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
    g->transfer_offset = h.transfer_offset;
    for (unsigned i = 0; i < h.scenes; i++) {
        Scene *s = &g->scene[i];

        if ((size_t)(end - p) < sizeof(*s)) {
            return false;
        }
        memcpy(s, p, sizeof(*s));
        p += sizeof(*s);
        s->open = false;
        s->started = g->command;
        if (!s->width || !s->height || s->width > 8192 || s->height > 8192 ||
            s->masks > MAX_RECTANGLES || (size_t)(end - p) < canvas_bytes(s)) {
            return false;
        }
        s->canvas = vk_canvas_load(g->vk, s->width, s->height, p);
        s->open = s->canvas != NULL;
        if (!s->open) {
            return false;
        }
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
    if (!scene_open(g, s, r->scene, r->pixel_event, r->background_depth)) {
        return NULL;
    }
    s->complete = r->first;
    s->complete &= draw_background(g, s, r->background);
    return s;
}

bool sgx_gpu_render(SgxGpu *g, const SgxRender *r)
{
    double start = now();
    DrawContext c = { g, NULL };
    bool ok;

    g->stats.renders++;
    if (!begin_command(g, r->code_base) || !(c.scene = find_scene(g, r))) {
        return false;
    }
    if (!front_stream(&g->front, r->vdm, &c.scene->state, draw, &c)) {
        c.scene->complete = false;
    }
    ok = c.scene->complete;
    g->stats.seconds_front += now() - start;
    if (vk_lost(g->vk)) {
        return false;           /* the next command cleans up */
    }
    if (r->last) {
        ok &= scene_finish(g, c.scene, target_area(&c.scene->target));
    }
    return ok;
}

bool sgx_gpu_transfer(SgxGpu *g, const SgxTransfer *t)
{
    double start = now();
    TransferObject o;
    Rectangle area;
    Scene s;
    const float (*p)[3] = (const float (*)[3])o.position;

    g->stats.transfers++;
    if (!begin_command(g, t->code_base) ||
        !front_transfer(&g->front, t->stream_window, &g->transfer_offset,
                        &o)) {
        return false;
    }
    /* upright: the first corner shares a coordinate with each other one */
    if (!(p[0][0] == p[1][0] && p[0][1] == p[2][1]) &&
        !(p[0][0] == p[2][0] && p[0][1] == p[1][1])) {
        front_say(&g->front, SGX_UNKNOWN, "transfer %08x is not upright",
                  t->flags);
        return false;
    }
    if (!scene_open(g, &s, 0, t->pixel_event, 1)) {
        return false;
    }
    /* what the object does not cover stays as it is */
    area = intersect(target_area(&s.target), (Rectangle) {
        ceilf(fminf(p[1][0], p[2][0]) - 0.5f),
        ceilf(fminf(p[1][1], p[2][1]) - 0.5f),
        ceilf(fmaxf(p[1][0], p[2][0]) - 0.5f),
        ceilf(fmaxf(p[1][1], p[2][1]) - 0.5f),
    });
    if (empty(area)) {
        front_say(&g->front, SGX_GUEST, "transfer %08x covers nothing",
                  t->flags);
        scene_drop(g, &s);
        return false;
    }
    g->stats.draws++;
    if (!draw_quad(g, &s, o.secondary, o.primary, &o, &area)) {
        g->stats.skipped++;
        scene_drop(g, &s);
        return false;
    }
    g->stats.seconds_front += now() - start;
    return scene_finish(g, &s, area);
}
