/*
 * What the SGX544 is asked to draw, as far as it can be done without running
 * its programs: transfer queue copies, fills and composites, and the textured
 * rectangles of the boot splash.
 *
 * On the chip all of these are renders. A pixel event program writes the tile
 * buffer out; its target, stride and rectangle are read from the immediates it
 * loads. Sources come from the texture words in the PDS data of a transfer,
 * rectangles from the vertex data of a render. Anything else is logged and
 * left undrawn. See docs/graphics.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "exec/address-spaces.h"
#include "vp4r_sgx.h"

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
 * A render's vertex data stream (VDM). Words with this top nibble are PDS
 * references: state updates before a draw, the vertex fetch after it.
 */
#define VDM_END             0xc0000000
#define VDM_STATE_KIND      0x4         /* 0x4f......, 0x1a...... */
#define VDM_STATE_TAG       0x1a        /* top byte of the word after it */
#define VDM_UNIFORMS_TAG    0x18        /* the same, before a draw */
#define VDM_FETCH_KIND      0x9         /* 0x9f...... */
#define VDM_INDICES         0x81c00000  /* | count; the list's address next */
#define VDM_MAX_WORDS       1024
/* in a state block: the reference to the fragment program's texture data */
#define STATE_TEXTURE_KIND  0x17
#define TEXTURE_DATA_WORDS  0x10        /* {control 0, control 1, address} */

/*
 * The vertex of the one program recognised, the splash screen's: position,
 * normal, texture coordinate, colour, seven unused components. Each draw has
 * its translation in the program's constants. The translated position is mapped
 * to the screen by (3x/2, 2y): the constants' matrix layout is not recovered,
 * but with this every rectangle is exactly its texture's size.
 */
#define VERTEX_WORDS        19
#define VERTEX_X            0
#define VERTEX_Y            1
#define VERTEX_U            6
#define VERTEX_V            7
#define QUAD_INDICES        6
#define QUAD_VERTICES       4
#define NDC_PER_X           1.5f
#define NDC_PER_Y           2.0f
/* words of the constants; the second identifies the program they belong to */
#define UNIFORM_SIGNATURE_AT 2
#define UNIFORM_SIGNATURE    0x3c008081 /* 2/255 */
#define UNIFORM_TRANSLATE_X  56
#define UNIFORM_TRANSLATE_Y  57

typedef struct {
    uint32_t address, width, height;
    uint32_t stride, bytes;             /* per row, per texel */
} Surface;

static uint32_t blit_ldl(uint32_t pd, uint32_t va)
{
    uint32_t pa;

    if (!vp4r_sgx_translate(pd, va, &pa)) {
        return 0;
    }
    return address_space_ldl_le(&address_space_memory, pa,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint32_t blit_physical(uint32_t pd, uint32_t va)
{
    uint32_t pa;

    return vp4r_sgx_translate(pd, va, &pa) ? pa : 0;
}

static bool blit_access(uint32_t pd, uint32_t va, uint8_t *buf, uint32_t len,
                        bool write)
{
    while (len) {
        uint32_t pa, n = MIN(len, 4096 - (va & 0xfff));

        if (!vp4r_sgx_translate(pd, va, &pa)) {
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

void vp4r_sgx_blit(uint32_t pd, uint32_t flags, uint32_t event)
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

    if (flags & VP4R_SGX_BLIT_SOURCES) {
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
} Corner;

static float blit_float(uint32_t word)
{
    union { uint32_t i; float f; } u = { .i = word };

    return u.f;
}

/*
 * One rectangle: a texture, blended with its alpha over the target. An 8-bit
 * texture is coverage, drawn white (the colour of the vertices seen).
 */
static void draw_quad(uint32_t pd, const Target *t, const Corner c[],
                      const Surface *tex)
{
    g_autofree uint8_t *texels = g_malloc(MAX_WIDTH * 4);
    g_autofree uint8_t *row = g_malloc(MAX_WIDTH * 4);
    float x0 = c[0].x, x1 = c[0].x, y0 = c[0].y, y1 = c[0].y;
    float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
    int left, right, top, bottom;

    for (int i = 1; i < QUAD_VERTICES; i++) {
        x0 = MIN(x0, c[i].x), x1 = MAX(x1, c[i].x);
        y0 = MIN(y0, c[i].y), y1 = MAX(y1, c[i].y);
    }
    for (int i = 0; i < QUAD_VERTICES; i++) {
        if (c[i].x == x0) {
            u0 = c[i].u;
        } else {
            u1 = c[i].u;
        }
        if (c[i].y == y0) {
            v0 = c[i].v;
        } else {
            v1 = c[i].v;
        }
    }
    left = MAX((int)(x0 + 0.5f), (int)t->x);
    right = MIN((int)(x1 + 0.5f), (int)(t->x + t->width));
    top = MAX((int)(y0 + 0.5f), (int)t->y);
    bottom = MIN((int)(y1 + 0.5f), (int)(t->y + t->height));
    if (right <= left || bottom <= top || tex->width > MAX_WIDTH) {
        return;
    }
    qemu_log_mask(LOG_UNIMP, "sgx: quad %d,%d-%d,%d with 0x%08x %ux%u (%u "
                  "bytes/texel) into 0x%08x\n", left, top, right, bottom,
                  tex->address, tex->width, tex->height, tex->bytes,
                  t->address);

    for (int y = top; y < bottom; y++) {
        float v = v0 + (v1 - v0) * (y + 0.5f - y0) / (y1 - y0);
        int ty = CLAMP((int)(v * tex->height), 0, (int)tex->height - 1);
        uint32_t line = t->address + (y * t->stride + left) * 4;

        if (!blit_access(pd, tex->address + ty * tex->stride,
                         texels, tex->width * tex->bytes, false) ||
            !blit_access(pd, line, row, (right - left) * 4, false)) {
            return;
        }
        for (int x = left; x < right; x++) {
            float u = u0 + (u1 - u0) * (x + 0.5f - x0) / (x1 - x0);
            int tx = CLAMP((int)(u * tex->width), 0, (int)tex->width - 1);
            const uint8_t *s = texels + tx * tex->bytes;
            uint8_t *d = row + (x - left) * 4;
            unsigned a = tex->bytes == 4 ? s[3] : s[0];

            for (int i = 0; i < 3; i++) {
                unsigned colour = tex->bytes == 4 ? s[i] : 255;

                d[i] = (colour * a + d[i] * (255 - a) + 127) / 255;
            }
            d[3] = a + (d[3] * (255 - a) + 127) / 255;
        }
        if (!blit_access(pd, line, row, (right - left) * 4, true)) {
            return;
        }
    }
}

/* The texture a state block selects, if it selects one. */
static void draw_state(uint32_t pd, uint32_t block, Surface *tex)
{
    uint32_t at = blit_ldl(pd, block), words = blit_ldl(pd, block + 4);

    /* the second word of the block: the number of state words, minus one */
    for (uint32_t i = 0; i <= MIN(words, 31); i++) {
        uint32_t ref = blit_ldl(pd, at + i * 4);

        if (ref >> 24 != STATE_TEXTURE_KIND) {
            continue;
        }
        for (int w = 0; w < TEXTURE_DATA_WORDS - 2; w++) {
            uint32_t data = PDS_REF(ref) + w * 4;
            uint32_t c0 = blit_ldl(pd, data), c1 = blit_ldl(pd, data + 4);
            uint32_t address = blit_ldl(pd, data + 8);

            if (TEX_TYPE(c1) != TEX_TYPE_LINEAR || !address || address & 15 ||
                (TEX_FORMAT(c1) != TEX_FORMAT_U8888 &&
                 TEX_FORMAT(c1) != TEX_FORMAT_U8) || c0 >> 24 != 0x07) {
                continue;
            }
            *tex = (Surface) {
                address, TEX_WIDTH(c1), TEX_HEIGHT(c1),
                ROUND_UP(TEX_WIDTH(c1), 32) *
                (TEX_FORMAT(c1) == TEX_FORMAT_U8888 ? 4 : 1),
                TEX_FORMAT(c1) == TEX_FORMAT_U8888 ? 4 : 1,
            };
            return;
        }
    }
}

void vp4r_sgx_render(uint32_t pd, uint32_t vdm, uint32_t event)
{
    g_autofree uint32_t *w = g_new(uint32_t, VDM_MAX_WORDS);
    Surface tex = { 0 };
    uint32_t uniforms = 0;
    unsigned words = 0, skipped = 0;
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
        uint32_t indices, count;
        Corner c[QUAD_VERTICES];
        float tx, ty;
        uint32_t fetch = 0, stream, stride;

        if (w[i] >> 28 == VDM_STATE_KIND && w[i + 1] >> 24 == VDM_STATE_TAG) {
            draw_state(pd, PDS_REF(w[i]), &tex);
            continue;
        }
        if (w[i] >> 28 == VDM_STATE_KIND &&
            w[i + 1] >> 24 == VDM_UNIFORMS_TAG) {
            uniforms = blit_ldl(pd, PDS_REF(w[i]));
            continue;
        }
        if ((w[i] & 0xffff0000) != VDM_INDICES) {
            continue;
        }
        count = w[i] & 0xffff;
        indices = w[i + 1];
        for (unsigned j = i + 2; j < MIN(i + 6, words); j++) {
            if (w[j] >> 28 == VDM_FETCH_KIND) {
                fetch = PDS_REF(w[j]);
                break;
            }
        }
        stream = fetch ? blit_ldl(pd, fetch) : 0;
        stride = fetch ? blit_ldl(pd, fetch + 8) : 0;
        if (count != QUAD_INDICES || !stream || !tex.address ||
            stride != VERTEX_WORDS * 4 ||
            blit_ldl(pd, uniforms + UNIFORM_SIGNATURE_AT * 4) !=
            UNIFORM_SIGNATURE) {
            skipped++;
            continue;
        }
        /* the list is 0,1,3,3,2,0: the first four vertices, in any order */
        if (blit_ldl(pd, indices) != 0x00010000 ||
            blit_ldl(pd, indices + 4) != 0x00030003) {
            skipped++;
            continue;
        }
        tx = blit_float(blit_ldl(pd, uniforms + UNIFORM_TRANSLATE_X * 4));
        ty = blit_float(blit_ldl(pd, uniforms + UNIFORM_TRANSLATE_Y * 4));
        for (int v = 0; v < QUAD_VERTICES; v++) {
            uint32_t at = stream + v * stride;

            c[v].x = t.width / 2.0f *
                     (1 + NDC_PER_X *
                      (tx + blit_float(blit_ldl(pd, at + VERTEX_X * 4))));
            c[v].y = t.height / 2.0f *
                     (1 - NDC_PER_Y *
                      (ty + blit_float(blit_ldl(pd, at + VERTEX_Y * 4))));
            c[v].u = blit_float(blit_ldl(pd, at + VERTEX_U * 4));
            c[v].v = blit_float(blit_ldl(pd, at + VERTEX_V * 4));
        }
        draw_quad(pd, &t, c, &tex);
    }
    if (skipped) {
        qemu_log_mask(LOG_UNIMP, "sgx: render into 0x%08x: %u draws not "
                      "recognised\n", t.address, skipped);
    }
}
