/*
 * A guest for tests: its memory, and the commands, control streams, PDS
 * programs and vertices that its driver would make.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_TEST_GUEST_H
#define SGX_TEST_GUEST_H

#include "../sgx_gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* fragment programs: number n is at CODE + n * 0x100 */
enum { SOLID = 1, BLEND, TEXTURED, COPY, CUBE, PLACE };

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
    if (program == PLACE) {     /* two F32: the pixel's position */
        return PDS_PROGRAM(4, doutu, 6, 0, 0x0d40d00f, 0x07000195, 0x07040c12,
                           0xaf000000);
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

static unsigned event_left, event_top;  /* the first pixel of the target */

static uint32_t size_number(unsigned size)
{
    uint32_t n = 0;

    while (16u << n < size) {
        n++;
    }
    return n;
}

static uint32_t pixel_event(const Surface *t, unsigned slot)
{
    uint32_t sizes = (t->format >> 26 & 3) != 2 ? 0 :
                     size_number(t->height) << 28 | size_number(t->width) << 24;
    uint32_t w[6] = {
        t->format, t->address, t->stride / 2 - 1, 0,
        sizes | event_top << 12 | event_left,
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

static SgxRender render_of(const Surface *t, uint32_t scene, Stream *s,
                           bool first, bool last)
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
    return r;
}

static bool kick(const Surface *t, uint32_t scene, Stream *s, bool first,
                 bool last)
{
    SgxRender r = render_of(t, scene, s, first, last);

    return sgx_gpu_render(gpu, &r);
}

static void begin(void)
{
    heap_at = HEAP + (4 << 20);
    pds_at = PDS;
    unexpected = 0;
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

/* The commands' streams are in a ring, as the driver's are. */
static SgxTransfer transfer_of(const Surface *to, const Surface *from,
                               unsigned program, float x0, float y0, float x1,
                               float y1)
{
    static unsigned ring;
    unsigned entry = ring++ % 4;
    uint32_t w[48] = { 0 }, words[4], n = 3;
    const float at[3][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 } };
    const float uv[3][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 } }, one = 1;
    SgxTransfer t = {
        .flags = 0x02000000 | (0x5000 + entry * 0x100) >> 4,
        .stream_window = HEAP + 0x300000, .last_tile = 0x001f001f
    };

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
    guest_write(NULL, t.stream_window + 0x5000 + entry * 0x100, w, sizeof(w));
    t.pixel_event = pixel_event(to, 9 + entry);
    memcpy(t.code_base, bases, sizeof(bases));
    return t;
}

static bool transfer(const Surface *to, const Surface *from, unsigned program,
                     float x0, float y0, float x1, float y1)
{
    SgxTransfer t = transfer_of(to, from, program, x0, y0, x1, y1);

    return sgx_gpu_transfer(gpu, &t);
}

#endif
