/*
 * The whole renderer with a guest of its own: control streams, PDS programs
 * and vertices made here, and shaders of ours in place of the translator's.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../sgx_gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t pass_vert[] = {
#include "pass.vert.inc"
}, solid_frag[] = {
#include "solid.frag.inc"
}, blend_frag[] = {
#include "blend.frag.inc"
}, texture_frag[] = {
#include "texture.frag.inc"
}, copy_frag[] = {
#include "copy.frag.inc"
}, cube_frag[] = {
#include "cube.frag.inc"
};

static unsigned failures, unexpected;
static bool quiet;

#define CHECK(ok, ...) \
    ((ok) ? (void)0 : (failures++, printf("line %d: ", __LINE__), \
                       printf(__VA_ARGS__), (void)putchar('\n')))

/* ---- the guest's memory ---- */

#define HEAP                0x10000000u
#define PDS                 0xf0000000u
#define CODE                0xf9000000u
#define VERTEX_CODE         0xfe000000u

static struct {
    uint32_t start, size;
    uint8_t *data;
} regions[] = {
    { HEAP, 8 << 20 }, { PDS, 1 << 20 }, { CODE, 1 << 16 },
    { VERTEX_CODE, 1 << 16 },
};
#define REGIONS             4

static uint8_t *place(uint32_t va, size_t len)
{
    for (int i = 0; i < REGIONS; i++) {
        uint32_t at = va - regions[i].start;

        if (at < regions[i].size && len <= regions[i].size - at) {
            return regions[i].data + at;
        }
    }
    return NULL;
}

static bool guest_read(void *opaque, uint32_t va, void *buf, size_t len)
{
    const uint8_t *p = place(va, len);

    (void)opaque;
    if (p) {
        memcpy(buf, p, len);
    }
    return p;
}

static bool guest_write(void *opaque, uint32_t va, const void *buf, size_t len)
{
    uint8_t *p = place(va, len);

    (void)opaque;
    if (p) {
        memcpy(p, buf, len);
    }
    return p;
}

static void message(void *opaque, SgxLogLevel level, const char *text)
{
    (void)opaque;
    unexpected += level != SGX_INFO;
    if (!quiet || !strncmp(text, "validation", 10)) {
        printf("  %s\n", text);
        failures += !strncmp(text, "validation", 10);
    }
}

/* ---- the compiler: programs are known by their number ---- */

enum { SOLID = 1, BLEND, TEXTURED, COPY, CUBE };

/* the colour masks of the programs translated since begin(), or-ed */
static uint32_t kept;

static bool translate(void *opaque, const UsseConfig *config, uint32_t **words,
                      size_t *count, UsseReflection *reflection,
                      UsseError *error)
{
    static const struct { const uint32_t *words; size_t size; } modules[] = {
        { pass_vert, sizeof(pass_vert) }, { solid_frag, sizeof(solid_frag) },
        { blend_frag, sizeof(blend_frag) },
        { texture_frag, sizeof(texture_frag) },
        { copy_frag, sizeof(copy_frag) }, { cube_frag, sizeof(cube_frag) },
    };
    unsigned n = config->stage == USSE_VERTEX ? 0 :
                 (config->address - CODE) / 0x100;
    bool textured = false, coloured = false, cube = false;

    /* as the translator: a module reads only what it is given */
    for (unsigned i = 0; i < config->inputs; i++) {
        textured |= config->input[i].sampled && !config->input[i].unit;
        coloured |= !config->input[i].sampled;
        cube |= config->input[i].cube;
    }
    (void)opaque;
    memset(reflection, 0, sizeof(*reflection));
    if (config->stage == USSE_VERTEX ? config->address != VERTEX_CODE + 0x100 :
        n < SOLID || n > CUBE || config->address % 0x100 ||
        (n >= TEXTURED && !textured) || (n < COPY && !coloured) ||
        (n == CUBE) != cube) {
        snprintf(error->reason, sizeof(error->reason), "not a program");
        return false;
    }
    kept |= config->keep;
    *words = malloc(modules[n].size);
    memcpy(*words, modules[n].words, modules[n].size);
    *count = modules[n].size / 4;
    return true;
}

static bool run_secondary(void *opaque, uint32_t address, uint32_t code_base,
                          UsseRead read, void *read_opaque, uint32_t *sa,
                          unsigned words, UsseError *error)
{
    (void)opaque; (void)address; (void)code_base; (void)read;
    (void)read_opaque; (void)sa; (void)words; (void)error;
    return true;
}

static bool run_vertex(void *opaque, uint32_t address, uint32_t code_base,
                       UsseRead read, void *read_opaque, uint32_t *pa,
                       unsigned pa_words, uint32_t *sa, unsigned sa_words,
                       uint32_t *out, UsseError *error)
{
    (void)opaque; (void)address; (void)code_base; (void)read;
    (void)read_opaque; (void)sa; (void)sa_words; (void)error;
    memcpy(out, pa, (pa_words < 10 ? pa_words : 10) * 4);
    return true;
}

static SgxGpu *gpu;

/* ---- building commands ---- */

static uint32_t heap_at, pds_at;

static uint32_t put(uint32_t *at, uint32_t align, const void *data, size_t size)
{
    uint32_t va = (*at + align - 1) & ~(align - 1);
    uint8_t *p = place(va, size);

    if (!p) {
        printf("the test's guest has no memory left\n");
        exit(2);
    }
    memcpy(p, data, size);
    *at = va + size;
    return va;
}

/* PDS data and code; the reference has their size */
static uint32_t pds(const uint32_t *words, unsigned data, unsigned code)
{
    uint32_t va = put(&pds_at, 16, words, (data + code) * 4);

    return (va - PDS) >> 4 | (data / 4) << 27;
}
#define PDS_PROGRAM(data, ...) \
    pds((uint32_t[]) { __VA_ARGS__ }, data, \
        sizeof((uint32_t[]) { __VA_ARGS__ }) / 4 - (data))

typedef struct {
    uint32_t w[4096];
    unsigned n;
} Stream;

static void emit(Stream *s, uint32_t word)
{
    s->w[s->n++] = word;
}

typedef struct {
    unsigned program;
    uint32_t texture[4];
    uint32_t isp_a, isp_b, isp_c;       /* flags for B and C are added */
    uint32_t back_a, back_b, back_c;
    uint32_t mte;
    int clip[4];                /* tiles, inclusive; used if clip[2] >= 0 */
    const float *view;          /* NULL: positions are pixels */
} Look;

#define DEPTH(f)            ((uint32_t)(f) << 22)
#define PASS(p)             ((uint32_t)(p) << 25)
#define NO_COLOUR           0x00200000u
#define NO_DEPTH_WRITE      0x00100000u
#define TWO_SIDED           0x00000800u
#define LOOK(...) \
    (Look) { .isp_a = PASS(1) | DEPTH(7) | NO_DEPTH_WRITE, \
             .isp_b = 0xf000, .clip = { 0, 0, -1, 0 }, __VA_ARGS__ }

static uint32_t pixel_program(unsigned program, const uint32_t texture[4])
{
    uint32_t doutu = program * 0x20 << 4;

    if (program == TEXTURED) {
        return PDS_PROGRAM(8, doutu, 0xe, 0, 0x2fc00901, texture[0],
                           texture[1], texture[2], texture[3], 0x070001b5,
                           0x07040c12, 0x07041004, 0xaf000000);
    }
    if (program == COPY || program == CUBE) {
        return PDS_PROGRAM(8, doutu, 0xa, 0,
                           program == CUBE ? 0x0c00fb00 : 0x0c00f900, texture[0],
                           texture[1], texture[2], texture[3], 0x070001b5,
                           0x07040c02, 0x07041004, 0xaf000000);
    }
    return PDS_PROGRAM(4, doutu, 6, 0, 0x2fc0000f, 0x070001b5, 0x07040c12,
                       0xaf000000);
}

static uint32_t no_constants(void)
{
    return PDS_PROGRAM(4, 0x100 << 4, 0, 0, 0, 0x070001a5, 0xaf000000);
}

static void look(Stream *s, const Look *l)
{
    uint32_t w[32] = { 0 }, n = 1, header = 0x3, ref, address;
    bool stencil = l->isp_c, two = l->isp_a & TWO_SIDED;

    w[n++] = l->isp_a | 0x200 | (stencil ? 0x100 : 0);
    w[n++] = l->isp_b;
    if (stencil) {
        w[n++] = l->isp_c;
        header |= 4;
    }
    if (two) {
        w[n++] = l->back_a | 0x200 | (l->back_c ? 0x100 : 0);
        w[n++] = l->isp_b;
        header |= 0x18;
        if (l->back_c) {
            w[n++] = l->back_c;
            header |= 0x20;
        }
    }
    if (l->program) {
        w[n++] = no_constants();
        w[n++] = 0x0801e000;
        w[n++] = pixel_program(l->program, l->texture);
        header |= 0x40;
    }
    header |= 0x80;
    if (l->clip[2] >= 0) {
        w[n++] = 0x80000000 | l->clip[0] << 16 | l->clip[2];
        w[n++] = l->clip[1] << 16 | l->clip[3];
    } else {
        n += 2;
    }
    if (l->view) {
        memcpy(&w[n], l->view, 24);
        n += 6;
        header |= 0x100;
    }
    w[n++] = 0x0a001000;                /* 10 words */
    header |= 0x400;
    w[n++] = l->mte | (l->view ? 0x88000 : 0x10000);
    header |= 0x1000;
    w[n++] = 0xf;                       /* 4 components, then 2 */
    header |= 0x4000;
    w[0] = header;
    address = put(&heap_at, 4, w, n * 4);
    ref = PDS_PROGRAM(4, address, n - 1, 0, 0);
    emit(s, 0x48000000 | (ref & 0xffffff));
    emit(s, 0x1a022201);
    /* tag 1 with 0x6f would be the end of a kick */
    ref = no_constants();
    emit(s, 0x48000000 | (ref & 0xffffff));
    emit(s, 0x0800e100);
}

typedef struct {
    float x, y, z, w, c[4], u, v;
} Vertex;

enum { LIST, LINES, POINTS, STRIP, FAN };

static uint32_t index_offset;

static void draw(Stream *s, unsigned primitive, const Vertex *v,
                 unsigned vertices, const void *index, unsigned count,
                 bool wide)
{
    uint32_t data = put(&heap_at, 4, v, vertices * sizeof(*v));
    uint32_t at = put(&heap_at, 4, index, count * (wide ? 4 : 2));
    uint32_t ref = PDS_PROGRAM(8, data, 9, 40, 0, 0x20 << 4 | 10, 0, 0, 0,
                               0x67800072, 0x2f0191a3, 0x030401f5,
                               0xaf000000);

    emit(s, 0x81c00000 | primitive << 26 | count);
    emit(s, at);
    emit(s, 0x70000000 | (wide ? 0x01000000 : 0) | index_offset);
    emit(s, 0x003fffff);
    emit(s, 0x78000000 | (ref & 0xffffff));
    emit(s, 0x05800002);
}

#define RED     { 1, 0, 0, 1 }
#define GREEN   { 0, 1, 0, 1 }
#define BLUE    { 0, 0, 1, 1 }
#define WHITE   { 1, 1, 1, 1 }

/* two triangles; clockwise on the screen, the other way round if "turned" */
static void quad(Stream *s, float x0, float y0, float x1, float y1, float z,
                 const float c[4], bool turned)
{
    static const uint16_t index[2][6] = {
        { 0, 1, 2, 2, 1, 3 }, { 0, 2, 1, 1, 2, 3 },
    };
    Vertex v[4];

    for (int i = 0; i < 4; i++) {
        v[i] = (Vertex) { i & 1 ? x1 : x0, i & 2 ? y1 : y0, z, 1,
                          { c[0], c[1], c[2], c[3] }, i & 1, i >> 1 };
    }
    draw(s, LIST, v, 4, index[turned], 6, false);
}
#define QUAD(s, x0, y0, x1, y1, z, ...) \
    quad(s, x0, y0, x1, y1, z, (float[4]) __VA_ARGS__, false)

typedef struct {
    uint32_t address, format, width, height, stride;    /* pixels */
} Surface;

static uint32_t limm_low(uint32_t v)
{
    return v & 0x1fffff;
}

static uint32_t limm_high(uint32_t v)
{
    return 0xfca00000 | (v >> 21 & 0x1f) << 4 | (v >> 26) << 12;
}

static uint32_t pixel_event(const Surface *t, unsigned slot)
{
    uint32_t w[6] = {
        t->format, t->address, t->stride / 2 - 1, 0x00600000, 0,
        (t->height - 1) << 12 | (t->width - 1)
    }, code[16] = { 0, 0xfa440700 }, address = CODE + 0x4000 + slot * 0x40;
    uint32_t ref;

    for (int i = 0; i < 6; i++) {
        code[2 + i * 2] = limm_low(w[i]);
        code[3 + i * 2] = limm_high(w[i]);
    }
    code[14] = 0x03200082;
    code[15] = 0xfb240000;
    guest_write(NULL, address, code, sizeof(code));
    ref = PDS_PROGRAM(4, (address - CODE) / 8 << 4, 0, 0, 0, 0xaf000000);
    return PDS + ((ref & 0xffffff) << 4);
}

/* texture words of a surface: U8x4 or a 16-bit format, one level, nearest */
static void texture_of(const Surface *t, uint32_t w[4])
{
    static const uint8_t formats[16] = { [0] = 12, [3] = 5, [4] = 4, [5] = 2 };
    unsigned layout = t->format >> 26 & 3, bytes = t->format >> 28 ? 2 : 4;

    w[0] = 0x001e0000 | 2 << 3 | 2 << 6;
    w[1] = (layout == 0 ? 6u : layout == 1 ? 4u : 0u) << 29 |
           formats[t->format >> 28] << 24 | (t->width - 1) << 12 |
           (t->height - 1);
    if (!layout) {
        uint32_t words = t->stride * bytes / 4 - 1;

        w[0] = 2 << 3 | 2 << 6 | (words & 7) << 9 | (words >> 3 & 0x3ff) << 17 |
               (words >> 13 & 3) << 1;
    }
    w[2] = t->address;
    w[3] = 0x2000 | (t->format >> 20 & 3) << 28;
}

static const uint32_t bases[SGX_CODE_BASES] = {
    0x07e40000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03f80000
};

static bool kick(const Surface *t, uint32_t scene, Stream *s, bool first,
                 bool last)
{
    SgxRender r = { .scene = scene, .first = first, .last = last,
                    .background_depth = 1 };
    uint32_t words[4];

    emit(s, 0xc0000000);
    texture_of(t, words);
    r.vdm = put(&heap_at, 4, s->w, s->n * 4);
    r.pixel_event = pixel_event(t, scene & 15);
    r.background[0] = no_constants();
    r.background[1] = 0x0801e000;
    r.background[2] = pixel_program(COPY, words);
    memcpy(r.code_base, bases, sizeof(bases));
    s->n = 0;
    return sgx_gpu_render(gpu, &r);
}

static void begin(void)
{
    heap_at = HEAP + (4 << 20);
    pds_at = PDS;
    unexpected = 0;
    kept = 0;
}

/* the first MiBs are for surfaces */
static Surface surface(unsigned slot, uint32_t format, unsigned width,
                       unsigned height)
{
    Surface t = { HEAP + slot * 0x80000, format | 0x00010000, width, height,
                  width };

    memset(place(t.address, 0x80000), 0, 0x80000);
    return t;
}

static uint32_t pixel(const Surface *t, unsigned x, unsigned y)
{
    uint32_t v = 0;

    guest_read(NULL, t->address + (y * t->stride + x) * 4, &v, 4);
    return v;
}

#define EXPECT(t, x, y, want) do { \
    uint32_t got = pixel(t, x, y); \
    CHECK(got == (want), "pixel %d,%d is %08x, not %08x", x, y, got, want); \
} while (0)

/* ---- tests ---- */

static void test_orders(void)
{
    static const uint8_t bytes[4][4] = {
        { 0x11, 0x22, 0x33, 0x44 }, { 0x33, 0x22, 0x11, 0x44 },
        { 0x44, 0x33, 0x22, 0x11 }, { 0x44, 0x11, 0x22, 0x33 },
    };
    static const float colour[4] = {
        0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 0x44 / 255.0f
    };

    for (unsigned order = 0; order < 4; order++) {
        static Stream s;
        Surface t = surface(0, order << 20, 64, 64);
        Surface u = surface(1, (3 - order) << 20, 64, 64);
        uint32_t want, other;

        begin();
        memcpy(&want, bytes[order], 4);
        memcpy(&other, bytes[3 - order], 4);
        look(&s, &LOOK(.program = SOLID));
        quad(&s, 0, 0, 32, 64, 0.5, colour, false);
        CHECK(kick(&t, 1, &s, true, true), "render");
        EXPECT(&t, 3, 3, want);
        EXPECT(&t, 40, 3, 0u);
        /* a scene that draws nothing at 3, 3 loads and stores it unchanged,
         * and blending with alpha 0 sees the right pixel */
        look(&s, &LOOK(.program = BLEND));
        QUAD(&s, 0, 32, 64, 64, 0.5, { 1, 1, 1, 0 });
        CHECK(kick(&t, 1, &s, true, true), "render");
        EXPECT(&t, 3, 3, want);
        EXPECT(&t, 3, 40, want);
        /* render to texture: it is drawn into a target of another order */
        {
            Look l = LOOK(.program = TEXTURED);

            texture_of(&t, l.texture);
            look(&s, &l);
            QUAD(&s, 0, 0, 64, 64, 0.5, WHITE);
            CHECK(kick(&u, 2, &s, true, true), "render");
            EXPECT(&u, 3, 40, other);
        }
        CHECK(!unexpected, "%u messages", unexpected);
    }
}

static void test_layouts(void)
{
    static const uint32_t formats[] = { 0x00100000, 0x04000000, 0x08000000,
                                        0x30000000, 0x54100000 };

    for (unsigned i = 0; i < 5; i++) {
        static Stream s;
        Surface t = surface(0, formats[i], 128, 128);
        Surface back = surface(1, 0, 128, 128);
        Look l = LOOK(.program = TEXTURED);

        begin();
        look(&s, &LOOK(.program = SOLID));
        QUAD(&s, 0, 0, 128, 128, 0.5, BLUE);
        QUAD(&s, 5, 33, 71, 34, 0.5, RED);
        CHECK(kick(&t, 1, &s, true, true), "render");
        texture_of(&t, l.texture);
        look(&s, &l);
        QUAD(&s, 0, 0, 128, 128, 0.5, WHITE);
        CHECK(kick(&back, 2, &s, true, true), "render");
        EXPECT(&back, 4, 33, 0xffff0000);
        EXPECT(&back, 5, 33, 0xff0000ff);
        EXPECT(&back, 70, 33, 0xff0000ff);
        EXPECT(&back, 71, 33, 0xffff0000);
        EXPECT(&back, 40, 32, 0xffff0000);
        EXPECT(&back, 40, 34, 0xffff0000);
        CHECK(!unexpected, "format %08x: %u messages", formats[i], unexpected);
    }
    {
        /* tiles of 32 x 32: pixel 33, 0 is number 1 of the second tile */
        static Stream s;
        Surface t = surface(0, 0x04000000, 64, 64);
        uint32_t v;

        begin();
        look(&s, &LOOK(.program = SOLID));
        QUAD(&s, 33, 0, 34, 1, 0.5, GREEN);
        kick(&t, 1, &s, true, true);
        guest_read(NULL, t.address + (32 * 32 + 1) * 4, &v, 4);
        CHECK(v == 0xff00ff00, "tiled pixel: %08x", v);
    }
}

static void test_order_of_blending(void)
{
    static Stream s;
    static const uint16_t index[] = { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7,
                                      8, 9, 10, 10, 9, 11 };
    static const float c[3][4] = {
        { 1, 0, 0, 1 }, { 0, 1, 0, 0.5 }, { 0, 0, 1, 0.5 }
    };
    Surface t = surface(0, 0, 256, 256);
    Vertex v[12];
    bool same = true;

    begin();
    for (int i = 0; i < 12; i++) {
        v[i] = (Vertex) { i & 1 ? 256 : 0, i & 2 ? 256 : 0, 0.5, 1 };
        memcpy(v[i].c, c[i / 4], 16);
    }
    look(&s, &LOOK(.program = BLEND));
    draw(&s, LIST, v, 12, index, 18, false);
    CHECK(kick(&t, 1, &s, true, true), "render");
    /* red, half green over it, half blue over that: 0x80, 0x80 -> 0x40,
     * 0x40, 0x80, rounded somehow */
    for (int y = 0; y < 256; y++) {
        for (int x = 0; x < 256; x++) {
            same &= pixel(&t, x, y) == pixel(&t, 0, 0);
        }
    }
    CHECK(same, "overlapping triangles were not blended in order");
    CHECK(abs((int)(pixel(&t, 9, 9) & 255) - 0x40) < 2 &&
          abs((int)(pixel(&t, 9, 9) >> 8 & 255) - 0x40) < 2 &&
          abs((int)(pixel(&t, 9, 9) >> 16 & 255) - 0x80) < 2, "blended: %08x",
          pixel(&t, 9, 9));
}

static void test_depth_and_stencil(void)
{
    static Stream s;
    Surface t = surface(0, 0, 64, 64);

    begin();
    /* depth: functions in GL's order; the background is at 1 */
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(1)));
    QUAD(&s, 0, 0, 32, 8, 0.5, RED);
    QUAD(&s, 0, 0, 64, 8, 0.75, GREEN);         /* behind it on the left */
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(4) |
                                               NO_DEPTH_WRITE));
    QUAD(&s, 0, 0, 64, 4, 0.6, BLUE);           /* "greater": left only */
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(2)));
    QUAD(&s, 16, 0, 64, 2, 0.5, WHITE);         /* equal where red was */
    /* depth only */
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(7) | NO_COLOUR));
    QUAD(&s, 0, 8, 32, 16, 0.1, WHITE);
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(3)));
    QUAD(&s, 0, 8, 64, 16, 0.2, RED);
    /* stencil: write 5, then draw where it is 5 */
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(7) | NO_COLOUR | NO_DEPTH_WRITE | 5,
                   .isp_c = 7 << 25 | 2 << 16 | 0xffff));
    QUAD(&s, 0, 16, 32, 24, 0.5, WHITE);
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7) |
                                              NO_DEPTH_WRITE | 5,
                   .isp_c = 2 << 25 | 0xff00));
    QUAD(&s, 0, 16, 64, 24, 0.5, GREEN);
    /* two-sided: clockwise ones increment, the others decrement and wrap */
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(7) | NO_COLOUR | NO_DEPTH_WRITE |
                            TWO_SIDED, .isp_c = 7 << 25 | 6 << 16 | 0xffff,
                   .back_a = PASS(0) | DEPTH(7) | NO_COLOUR | NO_DEPTH_WRITE,
                   .back_c = 7 << 25 | 7 << 16 | 0xffff));
    quad(&s, 0, 24, 32, 32, 0.5, (float[4]) WHITE, false);
    quad(&s, 32, 24, 64, 32, 0.5, (float[4]) WHITE, true);
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7) |
                                              NO_DEPTH_WRITE | 1,
                   .isp_c = 2 << 25 | 0xff00));
    QUAD(&s, 0, 24, 64, 32, 0.5, RED);
    look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7) |
                                              NO_DEPTH_WRITE | 0xff,
                   .isp_c = 2 << 25 | 0xff00));
    QUAD(&s, 0, 24, 64, 32, 0.5, BLUE);
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 8, 6, 0xff0000ff);
    EXPECT(&t, 40, 6, 0xff00ff00);
    EXPECT(&t, 8, 3, 0xffff0000);
    EXPECT(&t, 40, 3, 0xff00ff00);
    EXPECT(&t, 20, 1, 0xffffffff);
    EXPECT(&t, 40, 1, 0xff00ff00);
    EXPECT(&t, 8, 12, 0u);
    EXPECT(&t, 40, 12, 0xff0000ff);
    EXPECT(&t, 8, 20, 0xff00ff00);
    EXPECT(&t, 40, 20, 0u);
    EXPECT(&t, 8, 28, 0xff0000ff);
    EXPECT(&t, 40, 28, 0xffff0000);
    CHECK(!unexpected, "%u messages", unexpected);
}

/* What happens to the stencil when its test or the depth test fails */
static void test_stencil_operations(void)
{
    static Stream s;
    Surface t = surface(0, 0, 64, 64);

    begin();
    /* depth 0.1 in the right half */
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(7) | NO_COLOUR));
    QUAD(&s, 32, 0, 64, 64, 0.1, WHITE);
    /* top: the stencil test fails: 3 by "invert" (5) is 0xff; bottom: it
     * passes, and the depth test fails in the right half: "replace" (2) by 3,
     * "increment" (3) in the left half */
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(1) | NO_COLOUR | NO_DEPTH_WRITE | 3,
                   .isp_c = 2 << 25 | 5 << 22 | 2 << 19 | 3 << 16 | 0xffff));
    QUAD(&s, 0, 0, 64, 32, 0.5, WHITE);
    look(&s, &LOOK(.isp_a = PASS(0) | DEPTH(1) | NO_COLOUR | NO_DEPTH_WRITE | 3,
                   .isp_c = 7 << 25 | 5 << 22 | 2 << 19 | 3 << 16 | 0xffff));
    QUAD(&s, 0, 32, 64, 64, 0.5, WHITE);
    for (int i = 0; i < 3; i++) {
        static const uint32_t value[3] = { 0xff, 1, 3 };
        static const float colour[3][4] = { RED, GREEN, BLUE };

        look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7) |
                                                  NO_DEPTH_WRITE | value[i],
                       .isp_c = 2 << 25 | 0xff00));
        quad(&s, 0, 0, 64, 64, 0.5, colour[i], false);
    }
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 8, 8, 0xff0000ff);
    EXPECT(&t, 40, 8, 0xff0000ff);
    EXPECT(&t, 8, 40, 0xff00ff00);
    EXPECT(&t, 40, 40, 0xffff0000);
    CHECK(!unexpected, "%u messages", unexpected);
}

static void test_culling_and_viewport(void)
{
    /* as GL has it: y points up in clip coordinates */
    static const float view[6] = { 32, 32, 32, -32, 0.5, 0.5 };
    static Stream s;

    for (unsigned cull = 0; cull < 3; cull++) {
        Surface t = surface(0, 0, 64, 64);

        begin();
        look(&s, &LOOK(.program = SOLID, .mte = cull));
        quad(&s, 0, 0, 32, 32, 0.5, (float[4]) RED, false);
        quad(&s, 32, 0, 64, 32, 0.5, (float[4]) RED, true);
        /* turned round on the screen by the viewport */
        look(&s, &LOOK(.program = SOLID, .mte = cull, .view = view));
        quad(&s, -1, -1, 0, 0, 0.5, (float[4]) GREEN, false);
        CHECK(kick(&t, 1, &s, true, true), "render");
        EXPECT(&t, 9, 9, cull == 1 ? 0u : 0xff0000ff);
        EXPECT(&t, 40, 9, cull == 2 ? 0u : 0xff0000ff);
        EXPECT(&t, 9, 40, cull == 2 ? 0u : 0xff00ff00);
        EXPECT(&t, 40, 40, 0u);
        CHECK(!unexpected, "%u messages", unexpected);
    }
}

#define MASK(allow) \
    LOOK(.isp_a = PASS(3) | DEPTH(7) | NO_COLOUR | NO_DEPTH_WRITE, \
         .isp_c = (allow) ? 0x02000000 : 0x00000001)

static void test_masks(void)
{
    static Stream s;
    Surface t = surface(0, 0, 128, 128);

    begin();
    look(&s, &MASK(false));
    QUAD(&s, 0, 0, 128, 128, 0, WHITE);
    look(&s, &MASK(true));
    QUAD(&s, 10, 10, 50, 50, 0, WHITE);
    QUAD(&s, 40, 40, 90, 90, 0, WHITE);         /* overlaps it */
    look(&s, &LOOK(.program = SOLID));
    QUAD(&s, 0, 0, 128, 64, 0.5, RED);
    kick(&t, 1, &s, true, false);
    /* the next kick goes on with it */
    look(&s, &LOOK(.program = BLEND));
    QUAD(&s, 0, 0, 128, 64, 0.5, { 0, 1, 0, 0.5 });
    look(&s, &MASK(false));
    QUAD(&s, 60, 0, 70, 128, 0, WHITE);
    look(&s, &LOOK(.program = SOLID));
    QUAD(&s, 0, 64, 128, 128, 0.5, BLUE);
    CHECK(kick(&t, 1, &s, false, true), "render");
    EXPECT(&t, 9, 20, 0u);
    CHECK((pixel(&t, 10, 10) & 0xffff) == (pixel(&t, 45, 45) & 0xffff) &&
          pixel(&t, 10, 10), "the overlap was drawn twice or not: %08x %08x",
          pixel(&t, 10, 10), pixel(&t, 45, 45));
    EXPECT(&t, 60, 20, 0u);
    EXPECT(&t, 59, 80, 0xffff0000);
    EXPECT(&t, 60, 80, 0u);
    EXPECT(&t, 70, 80, 0xffff0000);
    EXPECT(&t, 89, 89, 0xffff0000);
    EXPECT(&t, 90, 80, 0u);
    /* tile clip: the second tile of the second row; a new scene is free */
    look(&s, &LOOK(.program = SOLID, .clip = { 1, 1, 1, 1 }));
    QUAD(&s, 0, 0, 128, 128, 0.5, WHITE);
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 31, 40, pixel(&t, 30, 40));
    EXPECT(&t, 32, 32, 0xffffffff);
    EXPECT(&t, 63, 63, 0xffffffff);
    EXPECT(&t, 64, 20, 0u);
    EXPECT(&t, 32, 64, 0u);
    /* one triangle that is bigger than the tiles it is clipped to; then one
     * whose edge crosses them, which is refused */
    for (unsigned i = 0; i < 2; i++) {
        static const uint16_t index[] = { 0, 1, 2 };
        Vertex v[3] = { { 0, 0, 0, 1 }, { i ? 60 : 128, 0, 0, 1 },
                        { 0, 128, 0, 1 } };
        Look l = MASK(true);

        t = surface(0, 0, 128, 128);
        look(&s, &MASK(false));
        QUAD(&s, 0, 0, 128, 128, 0, WHITE);
        l.clip[2] = l.clip[3] = 1;
        look(&s, &l);
        draw(&s, LIST, v, 3, index, 3, false);
        look(&s, &LOOK(.program = SOLID, .clip = { 0, 0, 3, 3 }));
        QUAD(&s, 0, 0, 128, 128, 0.5, WHITE);
        quiet = i;
        CHECK(kick(&t, 1, &s, true, true) == !i, "render");
        quiet = false;
        EXPECT(&t, 63, 63, i ? 0u : 0xffffffff);
        EXPECT(&t, 64, 0, 0u);
        EXPECT(&t, 0, 64, 0u);
        CHECK(unexpected == i, "%u messages", unexpected);
    }
}

/* The colour mask reaches the compiler, which has to keep the bits */
static void test_colour_mask(void)
{
    static const uint32_t bits[4] = {
        0xff000000, 0x000000ff, 0x0000ff00, 0x00ff0000
    };
    static Stream s;
    Surface t = surface(0, 0, 64, 64);

    for (int i = 0; i < 4; i++) {
        begin();
        look(&s, &LOOK(.program = SOLID, .isp_b = 0xf000 & ~(0x1000 << i)));
        QUAD(&s, 0, 0, 64, 64, 0.5, WHITE);
        CHECK(kick(&t, 1, &s, true, true), "render");
        CHECK(kept == bits[i], "mask %d keeps %08x", i, kept);
        CHECK(!unexpected, "%u messages", unexpected);
    }
}

static void test_cube(void)
{
    static const uint32_t face[6] = {
        0xff0000ff, 0xff00ff00, 0xffff0000, 0xff00ffff, 0xffffff00, 0xffff00ff
    };
    static const float way[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
    static const uint16_t index[] = { 0, 1, 2, 2, 1, 3 };
    static Stream s;
    Surface t = surface(0, 0, 64, 64), texels = surface(1, 0, 64, 64);
    Look l = LOOK(.program = CUBE, .texture = {
        0x07fe0090, 0x4c003003, texels.address, 0x2000
    });

    begin();
    for (unsigned i = 0; i < 6 * 16; i++) {
        guest_write(NULL, texels.address + i * 4, &face[i / 16], 4);
    }
    look(&s, &l);
    for (int i = 0; i < 4; i++) {
        Vertex v[4];

        for (int n = 0; n < 4; n++) {
            v[n] = (Vertex) { i * 16 + (n & 1) * 16, n / 2 * 64, 0.5, 1,
                              { way[i][0], way[i][1], 0, 1 } };
        }
        draw(&s, LIST, v, 4, index, 6, false);
    }
    CHECK(kick(&t, 1, &s, true, true), "render");
    for (int i = 0; i < 4; i++) {
        EXPECT(&t, i * 16 + 8, 30, face[i]);
    }
    CHECK(!unexpected, "%u messages", unexpected);
}

/* The offset of a draw is added to each index of the list */
static void test_index_offset(void)
{
    static const uint16_t index[] = { 0, 1, 2, 2, 1, 3 };
    static Stream s;
    Surface t = surface(0, 0, 64, 64);
    Vertex v[8];

    begin();
    for (int i = 0; i < 8; i++) {
        v[i] = (Vertex) { (i & 1) * 32 + i / 4 * 32, (i >> 1 & 1) * 64, 0.5, 1,
                          WHITE };
    }
    look(&s, &LOOK(.program = SOLID));
    index_offset = 4;
    draw(&s, LIST, v, 8, index, 6, false);
    index_offset = 0;
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 8, 8, 0u);
    EXPECT(&t, 40, 8, 0xffffffff);
    CHECK(!unexpected, "%u messages", unexpected);
}

static void test_scenes(void)
{
    static Stream s;
    Surface a = surface(0, 0, 64, 64), b = surface(1, 0x00100000, 64, 64);

    begin();
    look(&s, &LOOK(.program = SOLID));
    QUAD(&s, 0, 0, 32, 64, 0.5, RED);
    kick(&a, 1, &s, true, false);
    EXPECT(&a, 3, 3, 0u);               /* nothing before the end */
    look(&s, &LOOK(.program = SOLID));
    QUAD(&s, 0, 0, 32, 64, 0.5, GREEN);
    kick(&b, 2, &s, true, false);
    /* the state goes on from the kick before of the same scene */
    QUAD(&s, 32, 0, 64, 64, 0.5, RED);
    CHECK(kick(&a, 1, &s, false, true), "render");
    QUAD(&s, 32, 0, 64, 64, 0.5, RED);
    CHECK(kick(&b, 2, &s, false, true), "render");
    EXPECT(&a, 3, 3, 0xff0000ff);
    EXPECT(&a, 40, 3, 0xff0000ff);
    EXPECT(&b, 3, 3, 0xff00ff00);
    EXPECT(&b, 40, 3, 0xffff0000);
    CHECK(!unexpected, "%u messages", unexpected);
}

/* A scene that goes on after a snapshot: pixels, depth, stencil and state */
static void test_snapshot(void)
{
    static Stream s;
    Surface t = surface(0, 0, 64, 64);

    for (int load = 0; load < 2; load++) {
        size_t size;
        void *saved;

        begin();
        look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7) | 5,
                       .isp_c = 7 << 25 | 2 << 16 | 0xffff));
        QUAD(&s, 0, 0, 32, 64, 0.25, RED);
        CHECK(kick(&t, 1, &s, true, false), "render");
        saved = sgx_gpu_save(gpu, &size);
        CHECK(saved && size > 64 * 64 * 9, "%zu bytes saved", size);
        if (load) {
            sgx_gpu_reset(gpu);
            /* something else in between */
            look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(7)));
            QUAD(&s, 0, 0, 64, 64, 0.1, WHITE);
            CHECK(kick(&t, 1, &s, true, false), "render");
            CHECK(!sgx_gpu_load(gpu, saved, size - 1), "a cut block loaded");
            CHECK(sgx_gpu_load(gpu, saved, size), "load");
        }
        free(saved);
        /* the state goes on: stencil 5 over the right half's upper part */
        QUAD(&s, 32, 0, 64, 32, 0.75, BLUE);
        look(&s, &LOOK(.program = SOLID, .isp_a = PASS(0) | DEPTH(1) |
                                                  NO_DEPTH_WRITE | 5,
                       .isp_c = 2 << 25 | 0xff00));
        QUAD(&s, 0, 0, 64, 64, 0.5, GREEN);
        CHECK(kick(&t, 1, &s, false, true), "render");
        EXPECT(&t, 8, 8, 0xff0000ff);
        EXPECT(&t, 8, 40, 0xff0000ff);
        EXPECT(&t, 40, 8, 0xff00ff00);
        EXPECT(&t, 40, 40, 0u);
        CHECK(!unexpected, "%u messages", unexpected);
    }
}

static void test_primitives(void)
{
    static Stream s;
    static const uint16_t strip[] = { 0, 1, 2, 3 }, fan[] = { 0, 1, 3, 2 };
    static const uint32_t far[] = { 100000, 100001, 7, 7, 100001, 9 };
    static const uint16_t line[] = { 0, 1 };
    Surface t = surface(0, 0, 128, 64);
    Vertex v[4];
    uint32_t link, at, ref, data;

    begin();
    look(&s, &LOOK(.program = SOLID));
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 4; i++) {
            v[i] = (Vertex) { k * 32 + (i & 1) * 32, (i >> 1) * 32, 0.5, 1,
                              { 1, 0, 0, 1 } };
        }
        draw(&s, k ? FAN : STRIP, v, 4, k ? fan : strip, 4, false);
    }
    /* 32-bit indices far from each other */
    memset(place(HEAP + 0x200000, 40 * 10), 0, 400);
    data = HEAP + 0x200000;
    for (int i = 0; i < 4; i++) {
        static const uint32_t number[4] = { 100000, 100001, 7, 9 };

        v[i] = (Vertex) { 64 + (i & 1) * 32, (i >> 1) * 32, 0.5, 1,
                          { 0, 1, 0, 1 } };
        /* 100000 * 40 would be beyond the heap: the stride is 16 there */
        memcpy(place(data + number[i] * 16, 40), &v[i], 40);
    }
    at = put(&heap_at, 4, far, sizeof(far));
    ref = PDS_PROGRAM(8, data, 9, 16, 0, 0x20 << 4 | 10, 0, 0, 0, 0x67800072,
                      0x2f0191a3, 0x030401f5, 0xaf000000);
    emit(&s, 0x81c00006);
    emit(&s, at);
    emit(&s, 0x71000000);
    emit(&s, 0x003fffff);
    emit(&s, 0x78000000 | (ref & 0xffffff));
    emit(&s, 0x05800002);
    /* a link to the rest */
    {
        static Stream rest;

        rest.n = 0;
        look(&rest, &LOOK(.program = SOLID,
                          .isp_a = PASS(1) | DEPTH(7) | NO_DEPTH_WRITE |
                                   3u << 28));
        v[0] = (Vertex) { 0, 48, 0.5, 1, { 0, 0, 1, 1 } };
        v[1] = (Vertex) { 128, 48, 0.5, 1, { 0, 0, 1, 1 } };
        draw(&rest, LINES, v, 2, line, 2, false);
        emit(&rest, 0xc0000000);
        link = put(&heap_at, 4, rest.w, rest.n * 4);
        emit(&s, link >> 2);
    }
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 1, 30, 0xff0000ff);
    EXPECT(&t, 30, 30, 0xff0000ff);
    EXPECT(&t, 33, 30, 0xff0000ff);
    EXPECT(&t, 62, 30, 0xff0000ff);
    EXPECT(&t, 34, 16, 0xff0000ff);
    EXPECT(&t, 65, 30, 0xff00ff00);
    EXPECT(&t, 94, 30, 0xff00ff00);
    EXPECT(&t, 100, 30, 0u);
    EXPECT(&t, 60, 48, 0xffff0000);
    EXPECT(&t, 60, 46, 0xffff0000);
    EXPECT(&t, 60, 43, 0u);
    CHECK(!unexpected, "%u messages", unexpected);
}

static void test_changed_texture(void)
{
    static Stream s;
    Surface t = surface(0, 0, 64, 64), image = surface(1, 0, 64, 64);
    Look l = LOOK(.program = TEXTURED);
    SgxStats before, after;

    begin();
    texture_of(&image, l.texture);
    for (unsigned n = 0; n < 4; n++) {
        uint32_t colour = n == 1 ? 0xff112233 : 0xff445566;

        memset(place(image.address, 64 * 64 * 4), 0xff, 64 * 64 * 4);
        guest_write(NULL, image.address + (63 * 64 + 63) * 4, &colour, 4);
        look(&s, &l);
        QUAD(&s, 0, 0, 64, 64, 0.5, WHITE);
        sgx_gpu_stats(gpu, &before);
        CHECK(kick(&t, 1, &s, true, true), "render");
        sgx_gpu_stats(gpu, &after);
        EXPECT(&t, 63, 63, colour);
        EXPECT(&t, 62, 63, 0xffffffff);
    }
}

static void test_filters(void)
{
    static Stream s;
    Surface t = surface(0, 0, 64, 64), image = surface(1, 0, 32, 32);
    Look l = LOOK(.program = TEXTURED);
    uint32_t words[4], white = 0xffffffff;

    begin();
    for (int y = 0; y < 32; y++) {              /* a white right half */
        for (int x = 16; x < 32; x++) {
            guest_write(NULL, image.address + (y * 32 + x) * 4, &white, 4);
        }
    }
    texture_of(&image, words);
    memcpy(l.texture, words, 16);
    look(&s, &l);
    QUAD(&s, 0, 0, 64, 32, 0.5, WHITE);         /* twice the size: nearest */
    l.texture[0] |= 0x1000;                     /* linear */
    look(&s, &l);
    QUAD(&s, 0, 32, 64, 64, 0.5, WHITE);
    CHECK(kick(&t, 1, &s, true, true), "render");
    EXPECT(&t, 31, 9, 0u);
    EXPECT(&t, 32, 9, 0xffffffff);
    CHECK(abs((int)(pixel(&t, 31, 40) & 255) - 64) < 3 &&
          abs((int)(pixel(&t, 32, 40) & 255) - 191) < 3,
          "linear filter: %08x %08x", pixel(&t, 31, 40), pixel(&t, 32, 40));
    EXPECT(&t, 0, 40, 0u);                      /* the edge does not repeat */
    CHECK(!unexpected, "%u messages", unexpected);
}

/* ---- transfers ---- */

static bool transfer(const Surface *to, const Surface *from, unsigned program,
                     float x0, float y0, float x1, float y1)
{
    uint32_t w[48] = { 0 }, words[4], n = 3;
    const float at[3][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 } };
    const float uv[3][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 } }, one = 1;
    SgxTransfer t = { .flags = 0x02008100, .stream_window = HEAP + 0x300000 };

    texture_of(from, words);
    w[0] = 0x0f000000 | (no_constants() & 0xffffff);
    w[1] = 0x0801e000;
    w[2] = 0x07000000 | pixel_program(program, words);
    for (int i = 0; i < 3; i++) {
        memcpy(&w[n], uv[i], 8);
        n += 2;
    }
    w[n++] = 2;
    n++;
    for (int i = 0; i < 3; i++) {
        w[n++] = (uint32_t)(at[i][0] * 16 + 0x4000) << 16 |
                 (uint32_t)(at[i][1] * 16 + 0x4000);
        memcpy(&w[n++], &one, 4);
    }
    guest_write(NULL, t.stream_window + 0x5000, w, sizeof(w));
    t.pixel_event = pixel_event(to, 9);
    memcpy(t.code_base, bases, sizeof(bases));
    return sgx_gpu_transfer(gpu, &t);
}

static void test_transfers(void)
{
    static Stream s;
    Surface from = surface(0, 0x00100000, 40, 40);
    Surface to = surface(1, 0x04000000, 64, 64);
    Surface back = surface(2, 0x00000000, 64, 64);
    uint32_t mark = 0x44332211;

    begin();
    look(&s, &LOOK(.program = SOLID));
    QUAD(&s, 0, 0, 40, 40, 0.5, RED);
    QUAD(&s, 39, 39, 40, 40, 0.5, GREEN);
    kick(&from, 1, &s, true, true);
    /* only a part of the target; the rest stays */
    guest_write(NULL, to.address, &mark, 4);
    CHECK(transfer(&to, &from, COPY, 10, 10, 50, 50), "transfer");
    CHECK(transfer(&back, &to, COPY, 0, 0, 64, 64), "transfer");
    EXPECT(&back, 0, 0, mark);
    EXPECT(&back, 9, 10, 0u);
    EXPECT(&back, 10, 10, 0xff0000ff);
    EXPECT(&back, 49, 49, 0xff00ff00);
    EXPECT(&back, 48, 49, 0xff0000ff);
    EXPECT(&back, 50, 49, 0u);
    CHECK(!unexpected, "%u messages", unexpected);
}

/* ---- a guest that errs ---- */

static uint32_t state = 1;

static uint32_t random32(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

/* Commands with words changed at random must neither crash nor hang. */
static void test_broken_guest(unsigned rounds)
{
    static const uint32_t values[] = {
        0, 1, 0xffffffff, 0x7fffffff, 0x80000000, 0xc0000000, HEAP, PDS,
        0x7fc00000, 0x7f800000, 0xf0000fff, 0x10000004
    };
    SgxStats stats;

    quiet = true;
    for (unsigned round = 0; round < rounds; round++) {
        static Stream s;
        Surface t = surface(0, round & 1 ? 0x04100000 : 0, 64, 64);
        Look l = LOOK(.program = 1 + round % 3);
        SgxRender r = { .scene = round % 20, .first = random32() % 4,
                        .last = random32() % 4, .background_depth = 1 };
        uint32_t words[4], start;

        begin();
        s.n = 0;
        texture_of(&t, l.texture);
        texture_of(&t, words);
        look(&s, &MASK(true));
        QUAD(&s, 0, 0, 60, 60, 0, WHITE);
        look(&s, &l);
        QUAD(&s, 0, 0, 64, 64, 0.5, WHITE);
        emit(&s, 0xc0000000);
        r.vdm = put(&heap_at, 4, s.w, s.n * 4);
        r.pixel_event = pixel_event(&t, 1);
        r.background[0] = no_constants();
        r.background[2] = pixel_program(COPY, words);
        memcpy(r.code_base, bases, sizeof(bases));
        start = HEAP + (4 << 20);
        for (unsigned n = random32() % 4 + 1; n--; ) {
            bool heap = random32() % 3;
            uint32_t from = heap ? start : PDS;
            uint32_t size = heap ? heap_at - start : pds_at - PDS;
            uint32_t at = from + random32() % (size / 4) * 4, v = 0;

            guest_read(NULL, at, &v, 4);
            v = random32() % 2 ? v ^ 1u << random32() % 32 :
                random32() % 2 ? values[random32() % 12] : random32();
            guest_write(NULL, at, &v, 4);
        }
        sgx_gpu_render(gpu, &r);
        if (round % 7 == 0) {
            Surface u = surface(2, random32() & 0xfff10000, 64, 64);

            transfer(&u, &t, COPY, 0, 0, random32() % 70, random32() % 70);
        }
    }
    quiet = false;
    sgx_gpu_reset(gpu);
    sgx_gpu_stats(gpu, &stats);
    printf("  %u broken renders: %u draws, %u left out\n", rounds, stats.draws,
           stats.skipped);
}

int main(int argc, char **argv)
{
    SgxHost host = { NULL, guest_read, guest_write, message };
    SgxCompiler compiler = { NULL, translate, run_secondary, run_vertex };
    SgxOptions options = {
        .device = argc > 1 && !strcmp(argv[1], "gpu") ? SGX_DEVICE_GPU :
                  SGX_DEVICE_CPU,
        .validation = true, .compiler = &compiler, .texture_memory = 1 << 20,
    };
    unsigned rounds = argc > 2 ? atoi(argv[2]) : 2000;

    for (int i = 0; i < REGIONS; i++) {
        regions[i].data = calloc(1, regions[i].size);
    }
    gpu = sgx_gpu_new(&host, &options);
    if (!gpu) {
        return 77;
    }
    test_orders();
    test_layouts();
    test_order_of_blending();
    test_depth_and_stencil();
    test_stencil_operations();
    test_culling_and_viewport();
    test_masks();
    test_colour_mask();
    test_cube();
    test_index_offset();
    test_scenes();
    test_snapshot();
    test_primitives();
    test_changed_texture();
    test_filters();
    test_transfers();
    test_broken_guest(rounds);
    test_orders();                      /* it still works */
    printf("renderer on %s: %s\n", sgx_gpu_name(gpu),
           failures ? "FAILED" : "ok");
    sgx_gpu_free(gpu);
    for (int i = 0; i < REGIONS; i++) {
        free(regions[i].data);
    }
    return failures != 0;
}
