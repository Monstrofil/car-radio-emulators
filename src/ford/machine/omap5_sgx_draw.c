/*
 * What the SGX544 is asked to draw, as far as it can be done without running
 * its programs: transfer queue copies, fills and composites, and renders whose
 * vertex and fragment programs are recognised (those of the boot splash and of
 * GtfStatic's first frames).
 *
 * On the chip all of these are renders. A pixel event program writes the tile
 * buffer out; its target, stride and rectangle are read from the immediates it
 * loads. Sources come from the texture words in the PDS data of a transfer. For
 * a render the control stream, state blocks, vertex fetch and viewport are
 * decoded, and a program identified by a hash of its code is replaced by the
 * same operation here. Anything else is logged and left undrawn. See
 * docs/graphics.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "exec/address-spaces.h"
#include "omap5.h"

/* client heaps of this DDK build */
#define USE_CODE            0xf9000000  /* pixel event programs */
#define PDS_HEAP            0xf0000000  /* base of 24-bit PDS references */
#define FRAGMENT_DATA       0xf0000000
#define FRAGMENT_DATA_PAGES 16
#define DATA_BLOCK_ALIGN    0x80
#define DATA_BLOCK_TAG      0x0a        /* second word of the block */
#define DATA_TEXTURES       0x18        /* {address, 0, control 0, control 1} */
#define MAX_SOURCES         2

/* a PDS reference: 8 bits of kind or stream opcode, address / 16 */
#define PDS_REF(x)          (PDS_HEAP + (((x) & 0xffffff) << 4))
/* first word of the pixel event's PDS data: where its USSE code is */
#define DOUTU_CODE(x)       (USE_CODE + (((x) & 0xffffff) >> 1))

/* offsets of the USSE "load immediate" instructions in the pixel event code */
#define PBE_FORMAT          0x08
#define PBE_ADDRESS         0x10
#define PBE_STRIDE          0x18        /* pixel pairs, minus one */
#define PBE_TOP_LEFT        0x28        /* y << 12 | x */
#define PBE_BOTTOM_RIGHT    0x30        /* the same, inclusive */
#define FILL_COLOUR         0x48
#define USSE_LIMM_OPCODE    0x1f        /* bits 31:27 of the second word */

/* texture control word 1 */
#define TEX_TYPE(c)         ((c) >> 29)
#define TEX_TYPE_STRIDE     6
#define TEX_TYPE_LINEAR     4           /* rows padded to 32 texels */
#define TEX_FORMAT(c)       (((c) >> 24) & 0x1f)
#define TEX_FORMAT_U8       0x00
#define TEX_FORMAT_U8888    0x0c
#define TEX_WIDTH(c)        ((((c) >> 12) & 0xfff) + 1)
#define TEX_HEIGHT(c)       (((c) & 0xfff) + 1)
/* bytes between the rows of a stride texture, from control word 0 */
#define TEX_STRIDE(c)       (((((c) >> 16) & 0xff) * 4 + \
                              (((c) >> 9) & 7) + 1) * 4)

#define MAX_WIDTH           4096

/*
 * A render's vertex data stream (VDM). A PDS reference in it is followed by a
 * word telling what it is for, except the vertex fetch of a draw.
 */
#define VDM_END             0xc0000000
#define VDM_REF_KIND        0x4         /* 0x4f......: a state reference */
#define VDM_STATE_TAG       0x1a        /* top byte of the word after it */
#define VDM_CONSTANTS_TAG   0x10        /* top nibble 1, other than 0x1a */
#define VDM_LIST            0x81c0      /* | count: a triangle list */
#define VDM_STRIP           0x91c0      /* | count: a triangle strip */
#define VDM_FETCH_AT        4           /* words from the list to its fetch */
#define VDM_MAX_WORDS       1024
#define MAX_INDICES         96

/*
 * A state block is {address of its words, their number minus one}. The first
 * word says which groups follow; only these bits are used here.
 */
#define STATE_ISP_A         0x001       /* one word each */
#define STATE_ISP_B         0x002
#define STATE_PDS           0x040       /* secondary data, size, primary data */
#define STATE_CLIP          0x080       /* two words */
#define STATE_VIEWPORT      0x100       /* x centre, x scale, y centre, ... */
#define STATE_MAX_WORDS     32
#define STATE_HEAP          0xf2

/* primary data of a textured program: {control 0, control 1, address} */
#define TEXTURE_DATA_AT     0x10
/* USE code base of vertex programs */
#define USE_VERTEX_CODE     0xfe000000
#define PROGRAM_HASH_BYTES  24

/*
 * The programs recognised, by the FNV-1a hash of their first three
 * instructions. What each does is inferred from what it was given and from the
 * picture, not from its instructions; see docs/graphics.md.
 */
#define FRAG_CLEAR          0xc23f61be  /* the vertex colour */
#define FRAG_SOLID          0x852b1689  /* a colour from the constants */
#define FRAG_COPY           0x59b803c4  /* a texture */
#define FRAG_IMAGE          0x480819a7  /* a texture, blended */
#define FRAG_TEXT           0x6836087e  /* 8-bit coverage, white */
#define VERT_SCREEN         0xd8aff790  /* {x, y, z, colour} in pixels */
#define VERT_ORTHO          0x2c55c83b  /* {x, y}, a matrix in the constants */
#define VERT_TEXTURED       0xbc659826  /* {x, y, u, v}, already projected */

/* the constants of FRAG_SOLID: four floats */
#define SOLID_COLOUR_AT     10
/* the constants of VERT_ORTHO */
#define ORTHO_SCALE_Y       11
#define ORTHO_SCALE_X       14
#define ORTHO_OFFSET_X      18
#define ORTHO_OFFSET_Y      19

/*
 * The splash screen's vertex program is recognised by its vertex instead:
 * position, normal, texture coordinate, colour, seven unused components, and a
 * translation in the constants. The translated position is mapped to the screen
 * by (3x/2, 2y): the constants' matrix layout is not recovered, but with this
 * every rectangle is exactly its texture's size.
 */
#define SPLASH_WORDS        19
#define SPLASH_U            6
#define SPLASH_NDC_PER_X    1.5f
#define SPLASH_NDC_PER_Y    2.0f
#define SPLASH_SIGNATURE_AT 2
#define SPLASH_SIGNATURE    0x3c008081  /* 2/255 */
#define SPLASH_TRANSLATE_X  56
#define SPLASH_TRANSLATE_Y  57

typedef struct {
    uint32_t address, width, height;
    uint32_t stride, bytes;             /* per row, per texel */
} Surface;

static uint32_t blit_ldl(uint32_t pd, uint32_t va)
{
    uint32_t pa;

    if (!omap5_sgx_translate(pd, va, &pa)) {
        return 0;
    }
    return address_space_ldl_le(&address_space_memory, pa,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint32_t blit_physical(uint32_t pd, uint32_t va)
{
    uint32_t pa;

    return omap5_sgx_translate(pd, va, &pa) ? pa : 0;
}

static bool blit_access(uint32_t pd, uint32_t va, uint8_t *buf, uint32_t len,
                        bool write)
{
    while (len) {
        uint32_t pa, n = MIN(len, 4096 - (va & 0xfff));

        if (!omap5_sgx_translate(pd, va, &pa)) {
            qemu_log_mask(LOG_GUEST_ERROR, "sgx: blit: unmapped 0x%08x\n", va);
            return false;
        }
        address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                         buf, n, write);
        va += n;
        buf += n;
        len -= n;
    }
    return true;
}

static bool blit_limm(uint32_t pd, uint32_t address, uint32_t *value)
{
    uint32_t lo = blit_ldl(pd, address);
    uint32_t hi = blit_ldl(pd, address + 4);

    if (hi >> 27 != USSE_LIMM_OPCODE) {
        return false;
    }
    *value = (lo & 0x1fffff) | ((hi >> 4) & 0x1f) << 21 |
             ((hi >> 12) & 0x3f) << 26;
    return true;
}

typedef struct {
    uint32_t format, address, stride;       /* stride in pixels */
    uint32_t x, y, width, height;
} Target;

/* Where the render whose pixel event data is at "event" is written to. */
static bool blit_target(uint32_t pd, uint32_t event, Target *t)
{
    uint32_t code = DOUTU_CODE(blit_ldl(pd, event));
    uint32_t top_left, bottom_right;

    if (!blit_limm(pd, code + PBE_FORMAT, &t->format) ||
        !blit_limm(pd, code + PBE_ADDRESS, &t->address) ||
        !blit_limm(pd, code + PBE_STRIDE, &t->stride) ||
        !blit_limm(pd, code + PBE_TOP_LEFT, &top_left) ||
        !blit_limm(pd, code + PBE_BOTTOM_RIGHT, &bottom_right)) {
        return false;
    }
    t->stride = (t->stride + 1) * 2;
    t->x = top_left & 0xfff;
    t->y = top_left >> 12;
    if ((bottom_right & 0xfff) < t->x || bottom_right >> 12 < t->y ||
        t->stride > MAX_WIDTH) {
        return false;
    }
    t->width = (bottom_right & 0xfff) - t->x + 1;
    t->height = (bottom_right >> 12) - t->y + 1;
    return true;
}

static int blit_sources(uint32_t pd, Surface src[MAX_SOURCES])
{
    for (uint32_t block = FRAGMENT_DATA;
         block < FRAGMENT_DATA + FRAGMENT_DATA_PAGES * 4096;
         block += DATA_BLOCK_ALIGN) {
        int n = 0;

        if (blit_ldl(pd, block + 4) != DATA_BLOCK_TAG) {
            continue;
        }
        while (n < MAX_SOURCES) {
            uint32_t at = block + DATA_TEXTURES + n * 16;
            uint32_t address = blit_ldl(pd, at), zero = blit_ldl(pd, at + 4);
            uint32_t c0 = blit_ldl(pd, at + 8), c1 = blit_ldl(pd, at + 12);

            if (!address || zero || TEX_TYPE(c1) != TEX_TYPE_STRIDE ||
                (TEX_FORMAT(c1) != TEX_FORMAT_U8888 &&
                 TEX_FORMAT(c1) != TEX_FORMAT_U8)) {
                break;
            }
            src[n++] = (Surface) {
                address, TEX_WIDTH(c1), TEX_HEIGHT(c1), TEX_STRIDE(c0),
                TEX_FORMAT(c1) == TEX_FORMAT_U8888 ? 4 : 1,
            };
        }
        if (n) {
            return n;
        }
    }
    return 0;
}

/* premultiplied "source over" of B8G8R8A8 pixels */
static void blit_over(uint8_t *dst, const uint8_t *src, uint32_t pixels)
{
    for (uint32_t i = 0; i < pixels; i++, src += 4, dst += 4) {
        unsigned keep = 255 - src[3];

        for (int c = 0; c < 4; c++) {
            dst[c] = MIN(255, src[c] + (dst[c] * keep + 127) / 255);
        }
    }
}

void omap5_sgx_blit(uint32_t pd, uint32_t flags, uint32_t event)
{
    uint32_t colour = 0, address, stride, x, y, width, height, bytes;
    g_autofree uint8_t *row = g_malloc(MAX_WIDTH * 4);
    g_autofree uint8_t *over = g_malloc(MAX_WIDTH * 4);
    Surface src[MAX_SOURCES];
    bool has_colour;
    int sources = 0;
    Target t;

    if (!blit_target(pd, event, &t)) {
        qemu_log_mask(LOG_UNIMP, "sgx: blit %08x: pixel event program not "
                      "recognised\n", flags);
        return;
    }
    address = t.address, stride = t.stride;
    x = t.x, y = t.y, width = t.width, height = t.height;
    has_colour = blit_limm(pd, DOUTU_CODE(blit_ldl(pd, event)) + FILL_COLOUR,
                           &colour);

    if (flags & OMAP5_SGX_BLIT_SOURCES) {
        sources = blit_sources(pd, src);
        if (!sources) {
            qemu_log_mask(LOG_UNIMP, "sgx: blit %08x to 0x%08x: source not "
                          "recognised\n", flags, address);
            return;
        }
        bytes = src[0].bytes;
    } else if (has_colour) {
        bytes = 4;
    } else {
        qemu_log_mask(LOG_UNIMP, "sgx: fill %08x of 0x%08x: no colour\n",
                      flags, address);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "sgx: blit %08x format %08x: %ux%u at %u,%u of "
                  "0x%08x (PA 0x%08x) stride %u, %d source(s) 0x%08x (PA "
                  "0x%08x) 0x%08x (PA 0x%08x), colour %08x\n", flags, t.format,
                  width, height, x, y, address, blit_physical(pd, address),
                  stride, sources, sources > 0 ? src[0].address : 0,
                  sources > 0 ? blit_physical(pd, src[0].address) : 0,
                  sources > 1 ? src[1].address : 0,
                  sources > 1 ? blit_physical(pd, src[1].address) : 0, colour);

    /* a composite reads its own target: that source is what is below */
    if (sources > 1 && src[1].address == address) {
        Surface layer = src[0];

        src[0] = src[1];
        src[1] = layer;
    }

    for (uint32_t line = 0; line < height; line++) {
        uint32_t count = width;

        if (!sources) {
            for (uint32_t i = 0; i < count; i++) {
                stl_le_p(row + i * 4, colour);
            }
        } else {
            count = MIN(count, src[0].width);
            if (line >= src[0].height ||
                !blit_access(pd, src[0].address +
                             line * src[0].stride,
                             row, count * bytes, false)) {
                break;
            }
            if (sources > 1 && bytes == 4 && src[1].bytes == 4 &&
                line < src[1].height) {
                uint32_t n = MIN(count, src[1].width);

                if (blit_access(pd, src[1].address + line * src[1].stride,
                                over, n * 4, false)) {
                    blit_over(row, over, n);
                }
            }
        }
        if (!blit_access(pd, address + ((y + line) * stride + x) * bytes,
                         row, count * bytes, true)) {
            break;
        }
    }
}

typedef struct {
    float x, y, u, v;
    uint32_t colour;
} Vertex;

/* What the state updates of a render have selected so far */
typedef struct {
    uint32_t secondary, primary;    /* PDS data of the fragment programs */
    uint32_t constants;             /* PDS data loading vertex constants */
    float view[4];                  /* x centre, x scale, y centre, y scale */
    bool has_view;
} DrawState;

/* What the fragment program of a draw does */
typedef struct {
    uint32_t hash;
    uint32_t colour;                /* FRAG_SOLID */
    uint32_t width, height, bytes;  /* of the texture, if any */
    uint8_t *texels;                /* rows of width * bytes */
} Shade;

static float blit_float(uint32_t word)
{
    union { uint32_t i; float f; } u = { .i = word };

    return u.f;
}

static float blit_ldf(uint32_t pd, uint32_t va)
{
    return blit_float(blit_ldl(pd, va));
}

static uint32_t program_hash(uint32_t pd, uint32_t address)
{
    uint8_t code[PROGRAM_HASH_BYTES] = { 0 };
    uint32_t hash = 0x811c9dc5;

    for (int i = 0; i < PROGRAM_HASH_BYTES; i += 4) {
        stl_le_p(code + i, blit_ldl(pd, address + i));
    }
    for (int i = 0; i < PROGRAM_HASH_BYTES; i++) {
        hash = (hash ^ code[i]) * 0x01000193;
    }
    return hash;
}

/* The code a PDS program's DOUTU word "d" starts, from the code base "base" */
static uint32_t program_address(uint32_t base, uint32_t d)
{
    return base + ((d & 0xfffff0) >> 1);
}

static void draw_state(uint32_t pd, uint32_t block, DrawState *st)
{
    uint32_t at = blit_ldl(pd, block), count = blit_ldl(pd, block + 4) + 1;
    uint32_t w[STATE_MAX_WORDS] = { 0 };
    unsigned i = 1;

    if (at >> 24 != STATE_HEAP) {
        return;                 /* not a state block of this kind */
    }
    for (unsigned n = 0; n < MIN(count, STATE_MAX_WORDS); n++) {
        w[n] = blit_ldl(pd, at + n * 4);
    }
    i += !!(w[0] & STATE_ISP_A) + !!(w[0] & STATE_ISP_B);
    if (w[0] & STATE_PDS) {
        st->secondary = PDS_REF(w[i]);
        st->primary = PDS_REF(w[i + 2]);
        i += 3;
    }
    if (w[0] & STATE_CLIP) {
        i += 2;
    }
    if (w[0] & STATE_VIEWPORT) {
        for (int n = 0; n < 4; n++) {
            st->view[n] = blit_float(w[i + n]);
        }
        st->has_view = true;
    }
}

static uint32_t colour_from_floats(uint32_t pd, uint32_t va)
{
    uint32_t c[4];

    for (int i = 0; i < 4; i++) {
        float f = blit_ldf(pd, va + i * 4);

        c[i] = f <= 0 ? 0 : f >= 1 ? 255 : (uint32_t)(f * 255 + 0.5f);
    }
    return c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
}

/* Identify the fragment program and fetch what it reads. */
static bool draw_shade(uint32_t pd, const DrawState *st, Shade *sh)
{
    uint32_t code = program_address(USE_CODE, blit_ldl(pd, st->primary));
    uint32_t c0, c1, address, stride;

    sh->hash = program_hash(pd, code);
    switch (sh->hash) {
    case FRAG_CLEAR:
        return true;
    case FRAG_SOLID:
        /* the secondary data first loads the constants from here */
        address = blit_ldl(pd, st->secondary);
        sh->colour = colour_from_floats(pd, address + SOLID_COLOUR_AT * 4);
        return true;
    case FRAG_COPY:
    case FRAG_IMAGE:
    case FRAG_TEXT:
        c0 = blit_ldl(pd, st->primary + TEXTURE_DATA_AT);
        c1 = blit_ldl(pd, st->primary + TEXTURE_DATA_AT + 4);
        address = blit_ldl(pd, st->primary + TEXTURE_DATA_AT + 8);
        sh->bytes = TEX_FORMAT(c1) == TEX_FORMAT_U8888 ? 4 : 1;
        if (TEX_TYPE(c1) != TEX_TYPE_LINEAR ||
            (sh->bytes == 1 && TEX_FORMAT(c1) != TEX_FORMAT_U8) ||
            (sh->bytes == 1) != (sh->hash == FRAG_TEXT)) {
            qemu_log_mask(LOG_UNIMP, "sgx: texture %08x %08x of program "
                          "%08x not recognised\n", c0, c1, sh->hash);
            return false;
        }
        sh->width = TEX_WIDTH(c1);
        sh->height = TEX_HEIGHT(c1);
        stride = ROUND_UP(sh->width, 32) * sh->bytes;
        if (sh->width > MAX_WIDTH) {
            return false;
        }
        sh->texels = g_malloc(sh->width * sh->height * sh->bytes);
        for (uint32_t y = 0; y < sh->height; y++) {
            if (!blit_access(pd, address + y * stride,
                             sh->texels + y * sh->width * sh->bytes,
                             sh->width * sh->bytes, false)) {
                return false;
            }
        }
        return true;
    default:
        qemu_log_mask(LOG_UNIMP, "sgx: fragment program %08x at 0x%08x not "
                      "recognised\n", sh->hash, code);
        return false;
    }
}

static void shade_pixel(const Shade *sh, uint8_t *d, float u, float v,
                        uint32_t colour)
{
    const uint8_t *s;
    int tx, ty;
    unsigned a;

    if (sh->hash == FRAG_CLEAR) {
        stl_le_p(d, colour);
        return;
    }
    if (sh->hash == FRAG_SOLID) {
        stl_le_p(d, sh->colour);
        return;
    }
    tx = CLAMP((int)(u * sh->width), 0, (int)sh->width - 1);
    ty = CLAMP((int)(v * sh->height), 0, (int)sh->height - 1);
    s = sh->texels + (ty * sh->width + tx) * sh->bytes;
    if (sh->hash == FRAG_COPY) {
        memcpy(d, s, 4);        /* no blending in this program */
        return;
    }
    a = sh->bytes == 4 ? s[3] : s[0];
    for (int i = 0; i < 3; i++) {
        unsigned c = sh->bytes == 4 ? s[i] : 255;

        d[i] = (c * a + d[i] * (255 - a) + 127) / 255;
    }
    d[3] = a + (d[3] * (255 - a) + 127) / 255;
}

static float edge(const Vertex *a, const Vertex *b, float x, float y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

/* an edge that owns the pixels centred on it, for a clockwise-on-screen face */
static bool top_left_edge(const Vertex *a, const Vertex *b)
{
    return b->y < a->y || (b->y == a->y && b->x > a->x);
}

/* One triangle, sampled at pixel centres, attributes interpolated linearly */
static void draw_triangle(uint32_t pd, const Target *t, const Vertex *a,
                          const Vertex *b, const Vertex *c, const Shade *sh)
{
    g_autofree uint8_t *row = g_malloc(MAX_WIDTH * 4);
    float area = edge(a, b, c->x, c->y);
    int left, right, top, bottom;
    bool own[3];

    if (area < 0) {
        const Vertex *swap = b;

        b = c;
        c = swap;
        area = -area;
    }
    if (!(area > 0)) {          /* also rejects NaN */
        return;
    }
    left = MAX(floorf(MIN(a->x, MIN(b->x, c->x))), (float)t->x);
    right = MIN(ceilf(MAX(a->x, MAX(b->x, c->x))), (float)(t->x + t->width));
    top = MAX(floorf(MIN(a->y, MIN(b->y, c->y))), (float)t->y);
    bottom = MIN(ceilf(MAX(a->y, MAX(b->y, c->y))),
                 (float)(t->y + t->height));
    if (right <= left || bottom <= top) {
        return;
    }
    own[0] = top_left_edge(b, c);
    own[1] = top_left_edge(c, a);
    own[2] = top_left_edge(a, b);

    for (int y = top; y < bottom; y++) {
        uint32_t line = t->address + (y * t->stride + left) * 4;
        bool drawn = false;

        if (!blit_access(pd, line, row, (right - left) * 4, false)) {
            return;
        }
        for (int x = left; x < right; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float wa = edge(b, c, px, py), wb = edge(c, a, px, py);
            float wc = edge(a, b, px, py);

            if (wa < 0 || wb < 0 || wc < 0 || (wa == 0 && !own[0]) ||
                (wb == 0 && !own[1]) || (wc == 0 && !own[2])) {
                continue;
            }
            shade_pixel(sh, row + (x - left) * 4,
                        (wa * a->u + wb * b->u + wc * c->u) / area,
                        (wa * a->v + wb * b->v + wc * c->v) / area,
                        a->colour);
            drawn = true;
        }
        if (drawn &&
            !blit_access(pd, line, row, (right - left) * 4, true)) {
            return;
        }
    }
}

/*
 * Run the vertex program on vertex "index": the result is in pixels of the
 * target. False if the program is not recognised.
 */
static bool draw_vertex(uint32_t pd, const DrawState *st, uint32_t fetch,
                        uint32_t index, Vertex *v)
{
    uint32_t stream = blit_ldl(pd, fetch), stride = blit_ldl(pd, fetch + 8);
    uint32_t at = stream + index * stride;
    uint32_t constants = blit_ldl(pd, st->constants);
    uint32_t hash;
    float x = blit_ldf(pd, at), y = blit_ldf(pd, at + 4);

    memset(v, 0, sizeof(*v));
    if (stride == SPLASH_WORDS * 4) {
        if (blit_ldl(pd, constants + SPLASH_SIGNATURE_AT * 4) !=
            SPLASH_SIGNATURE || !st->has_view) {
            return false;
        }
        x += blit_ldf(pd, constants + SPLASH_TRANSLATE_X * 4);
        y += blit_ldf(pd, constants + SPLASH_TRANSLATE_Y * 4);
        x *= SPLASH_NDC_PER_X;
        y *= SPLASH_NDC_PER_Y;
        v->u = blit_ldf(pd, at + SPLASH_U * 4);
        v->v = blit_ldf(pd, at + SPLASH_U * 4 + 4);
    } else {
        /*
         * The word that starts the program follows one fetch descriptor of
         * four words, or two (then the fifth word is the second's address).
         */
        uint32_t doutu = blit_ldl(pd, fetch + 16), code;

        if (doutu >> 24) {
            doutu = blit_ldl(pd, fetch + 32);
        }
        code = program_address(USE_VERTEX_CODE, doutu);
        hash = program_hash(pd, code);
        switch (hash) {
        case VERT_SCREEN:
            v->x = x;
            v->y = y;
            v->colour = blit_ldl(pd, at + 12);
            return true;
        case VERT_ORTHO:
            x = x * blit_ldf(pd, constants + ORTHO_SCALE_X * 4) +
                blit_ldf(pd, constants + ORTHO_OFFSET_X * 4);
            y = y * blit_ldf(pd, constants + ORTHO_SCALE_Y * 4) +
                blit_ldf(pd, constants + ORTHO_OFFSET_Y * 4);
            break;
        case VERT_TEXTURED:
            v->u = blit_ldf(pd, at + 8);
            v->v = blit_ldf(pd, at + 12);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "sgx: vertex program %08x at 0x%08x, "
                          "stride %u, not recognised\n", hash, code, stride);
            return false;
        }
        if (!st->has_view) {
            return false;
        }
    }
    v->x = st->view[0] + st->view[1] * x;
    v->y = st->view[2] + st->view[3] * y;
    return true;
}

static void draw(uint32_t pd, const Target *t, const DrawState *st,
                 bool strip, uint32_t indices, uint32_t count, uint32_t fetch)
{
    Vertex v[MAX_INDICES];
    Shade sh = { 0 };

    if (count < 3 || count > MAX_INDICES) {
        qemu_log_mask(LOG_UNIMP, "sgx: draw of %u indices not done\n", count);
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t pair = blit_ldl(pd, indices + (i & ~1u) * 2);

        if (!draw_vertex(pd, st, fetch, i & 1 ? pair >> 16 : pair & 0xffff,
                         &v[i])) {
            return;
        }
    }
    if (draw_shade(pd, st, &sh)) {
        qemu_log_mask(LOG_UNIMP, "sgx: draw %08x, %u indices, %.0f,%.0f to "
                      "%.0f,%.0f into 0x%08x (PA 0x%08x), colour %08x\n",
                      sh.hash, count, v[0].x, v[0].y, v[count - 1].x,
                      v[count - 1].y, t->address,
                      blit_physical(pd, t->address),
                      sh.hash == FRAG_CLEAR ? v[0].colour : sh.colour);
        for (uint32_t i = 0; i + 2 < count; i += strip ? 1 : 3) {
            draw_triangle(pd, t, &v[i], &v[i + 1], &v[i + 2], &sh);
        }
    }
    g_free(sh.texels);
}

void omap5_sgx_render(uint32_t pd, uint32_t vdm, uint32_t event)
{
    g_autofree uint32_t *w = g_new(uint32_t, VDM_MAX_WORDS);
    DrawState st = { 0 };
    unsigned words = 0;
    Target t;

    while (words < VDM_MAX_WORDS &&
           (w[words] = blit_ldl(pd, vdm + words * 4)) != VDM_END && w[words]) {
        words++;
    }
    if (!blit_target(pd, event, &t)) {
        qemu_log_mask(LOG_UNIMP, "sgx: render: pixel event program not "
                      "recognised\n");
        return;
    }
    for (unsigned i = 0; i + 1 < words; i++) {
        uint32_t kind = w[i] >> 16;

        if (w[i] >> 28 == VDM_REF_KIND) {
            if (w[i + 1] >> 24 == VDM_STATE_TAG) {
                draw_state(pd, PDS_REF(w[i]), &st);
            } else if ((w[i + 1] & 0xf0000000) == VDM_CONSTANTS_TAG << 24) {
                st.constants = PDS_REF(w[i]);
            }
        } else if ((kind == VDM_LIST || kind == VDM_STRIP) &&
                   i + VDM_FETCH_AT < words) {
            draw(pd, &t, &st, kind == VDM_STRIP, w[i + 1], w[i] & 0xffff,
                 PDS_REF(w[i + VDM_FETCH_AT]));
            i += VDM_FETCH_AT;
        }
    }
}
