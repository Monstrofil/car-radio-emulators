/*
 * The front end: control streams, state blocks, PDS programs, textures' and
 * targets' words. See front.h for how the meanings are known.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "front.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void front_say(Front *f, SgxLogLevel level, const char *format, ...)
{
    uint64_t hash = 0xcbf29ce484222325u;
    char text[400];
    va_list args;

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    for (const char *p = text; *p; p++) {
        hash = (hash ^ (uint8_t)*p) * 0x100000001b3u;
    }
    for (unsigned i = 0; i < f->said_count; i++) {
        if (f->said[i] == hash) {
            return;
        }
    }
    if (f->said_count == FRONT_MAX_SAID) {
        return;
    }
    f->said[f->said_count++] = hash;
    if (f->host->log) {
        f->host->log(f->host->opaque, level, text);
        if (f->said_count == FRONT_MAX_SAID) {
            f->host->log(f->host->opaque, level, "no more messages");
        }
    }
}

bool front_read(Front *f, uint32_t va, void *buf, size_t len)
{
    /* no access wraps around the address space */
    return len <= UINT32_MAX - va && f->host->read(f->host->opaque, va, buf,
                                                   len);
}

bool front_words(Front *f, uint32_t va, uint32_t *w, unsigned words,
                 const char *what)
{
    uint8_t raw[4];

    if ((va & 3) || !front_read(f, va, w, words * 4u)) {
        front_say(f, SGX_GUEST, "%s: 0x%08x is not mapped", what, va);
        return false;
    }
    for (unsigned i = 0; i < words; i++) {      /* the guest's order */
        memcpy(raw, &w[i], 4);
        w[i] = raw[0] | raw[1] << 8 | raw[2] << 16 | (uint32_t)raw[3] << 24;
    }
    return true;
}

/*
 * Bits 3:0 choose the base register, 23:4 count instructions. Bits 27:26 of
 * the register are the data master; the rest is an address / 64.
 */
uint32_t front_code(const Front *f, uint32_t doutu, uint32_t *code_base)
{
    uint32_t base = (f->code_base[doutu & 15] & 0x03ffffff) << 6;

    if (code_base) {
        *code_base = base;
    }
    return base + ((doutu >> 4) & 0xfffff) * 8;
}

/* ---- textures ---- */

/* bytes of a texel, or 0: compressed, or not supported here */
static const uint8_t texel_bytes[32] = {
    1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 4, 4, 4, 4,
    4, 4, 4, 4, 4, 4, 0, 4, 4, 4, 4, 8, 8, 8, 8, 8,
};

bool front_texture(Front *f, const uint32_t word[4], Texture *t)
{
    uint32_t t0 = word[0], t1 = word[1], t3 = word[3];
    unsigned mips = (t0 >> 17) & 15;

    *t = (Texture) {
        .word = { word[0], word[1], word[2], word[3] },
        .layout = t1 >> 29,
        .format = ((t1 >> 24) & 31) | (t0 >> 31 ? FORMAT_EXTENDED : 0),
        .swizzle = (t3 >> 28) & 7,
        .width = ((t1 >> 12) & 0xfff) + 1,
        .height = (t1 & 0xfff) + 1,
        .levels = 1, .faces = 1,
        .address = word[2] & ~3u,
        .wrap_t = (t0 >> 3) & 7,
        .wrap_s = (t0 >> 6) & 7,
        .mag_linear = (t0 >> 12) & 1,
    };
    if ((t0 >> 13) & 1 || (t0 & 0x6001c001 && t1 >> 29 != LAYOUT_STRIDED) ||
        word[2] & 3) {
        front_say(f, SGX_UNKNOWN, "texture %08x %08x %08x %08x: bits not known",
                  t0, t1, word[2], t3);
    }
    if (t->wrap_s > 2 || t->wrap_t > 2) {
        /* 0 repeat, 1 mirror, 2 clamp; the others are drawn as one of these */
        front_say(f, SGX_UNKNOWN, "texture %08x: wrap mode %u, %u is only "
                  "similar", t0, t->wrap_s, t->wrap_t);
    }
    if (t3 & 0x0fffdfff) {      /* bit 13 is mostly set, and not known (seen) */
        front_say(f, SGX_UNKNOWN, "texture's fourth word %08x: bits not known",
                  t3);
    }
    if (t3 >> 31) {
        /* once: all 8-bit textures of one channel have it, few others (seen) */
        front_say(f, SGX_UNKNOWN, "texture's fourth word: bit 31 is not "
                  "understood");
    }
    switch (t->layout) {
    case LAYOUT_STRIDED: {
        /* the minifying filter's bits are part of the stride */
        uint32_t words = ((t0 >> 9) & 7) | ((t0 >> 17) & 0x3ff) << 3 |
                         ((t0 >> 1) & 3) << 13;

        t->stride = (words + 1) * 4;
        t->min_linear = t->mag_linear;
        break;
    }
    case LAYOUT_LINEAR:
    case LAYOUT_TILED:
    case LAYOUT_TWIDDLED:
        t->min_linear = (t0 >> 10) & 1;
        t->mip_linear = (t0 >> 9) & 1;
        if ((t0 >> 11) & 1) {
            front_say(f, SGX_UNKNOWN, "texture %08x: minifying filter", t0);
        }
        t->levels = mips == 15 ? 1 : mips + 1;
        break;
    case LAYOUT_CUBE:
        /* six twiddled pictures, one after the other */
        t->min_linear = (t0 >> 10) & 1;
        t->faces = 6;
        if (mips != 15 || t->width != t->height ||
            t->width & (t->width - 1)) {
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: a cube with "
                      "mipmaps, or whose sides are no squares", t0, t1);
            return false;
        }
        break;
    default:
        front_say(f, SGX_UNKNOWN, "texture %08x %08x: layout %u is not "
                  "supported", t0, t1, t->layout);
        return false;
    }
    if (t->format == FORMAT_YUV420) {
        if (t->layout != LAYOUT_LINEAR && t->layout != LAYOUT_STRIDED) {
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: YUV, but not in rows",
                      t0, t1);
            return false;
        }
        if (t->swizzle > 1 || t->levels > 1) {  /* 2, 3: another conversion */
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: YUV of order %u, %u "
                      "levels", t0, t1, t->swizzle, t->levels);
            return false;
        }
        if (!f->yuv || !f->yuv[0]) {
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: YUV without a "
                      "conversion", t0, t1);
            return false;
        }
        memcpy(t->yuv, f->yuv, sizeof(t->yuv));
        if (t->layout == LAYOUT_LINEAR) {
            t->stride = (t->width + 7) & ~7u;
        } else if (t->stride < ((t->width + 1) & ~1u)) {
            front_say(f, SGX_GUEST, "texture %08x %08x: %u texels in rows of %u "
                      "bytes", t0, t1, t->width, t->stride);
            return false;
        }
    } else if (t->format & FORMAT_EXTENDED) {
        if ((t->format & 31) > 4) {
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: extended format %u "
                      "is not supported", t0, t1, t->format & 31);
            return false;
        }
        if (t->layout != LAYOUT_TWIDDLED && t->layout != LAYOUT_CUBE) {
            front_say(f, SGX_UNKNOWN, "texture %08x %08x: compressed, but not "
                      "twiddled", t0, t1);
            return false;
        }
    } else if (!texel_bytes[t->format]) {
        front_say(f, SGX_UNKNOWN, "texture %08x %08x: format %u", t0, t1,
                  t->format);
        return false;
    } else if (t->layout != LAYOUT_STRIDED) {
        unsigned align = t->layout == LAYOUT_TILED ? 32 :
                         t->layout == LAYOUT_LINEAR ? 8 : 1;

        t->stride = ((t->width + align - 1) & ~(align - 1)) *
                    texel_bytes[t->format];
    } else if (t->stride < t->width * texel_bytes[t->format]) {
        front_say(f, SGX_GUEST, "texture %08x %08x: %u texels in rows of %u "
                  "bytes", t0, t1, t->width, t->stride);
        return false;
    }
    return true;
}

/* ---- targets ---- */

/* USSE "load immediate"; false: another instruction */
static bool immediate(const uint32_t insn[2], uint32_t *value)
{
    if (insn[1] >> 24 != 0xfc) {
        return false;
    }
    *value = (insn[0] & 0x1fffff) | ((insn[1] >> 4) & 0x1f) << 21 |
             ((insn[1] >> 12) & 0x3f) << 26;
    return true;
}

/*
 * A pixel event program is: phase, six immediates, emit to the pixel back end.
 * (seen, and driver)
 */
bool front_target(Front *f, uint32_t pixel_event, Target *t)
{
    uint32_t doutu, code[16], w[6], last;

    if (!front_words(f, pixel_event, &doutu, 1, "pixel event") ||
        !front_words(f, front_code(f, doutu, NULL), code, 16,
                     "pixel event program")) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (!immediate(code + 2 + i * 2, &w[i])) {
            front_say(f, SGX_UNKNOWN, "pixel event program 0x%08x: instruction "
                      "%d is %08x %08x", front_code(f, doutu, NULL), i + 1,
                      code[2 + i * 2], code[3 + i * 2]);
            return false;
        }
    }
    if (code[1] >> 24 != 0xfa || code[15] >> 24 != 0xfb) {
        front_say(f, SGX_UNKNOWN, "pixel event program 0x%08x: %08x, %08x",
                  front_code(f, doutu, NULL), code[1], code[15]);
        return false;
    }
    last = w[5];
    *t = (Target) {
        .format_word = w[0],
        .format = w[0] >> 28,
        .layout = (w[0] >> 26) & 3,
        .swizzle = (w[0] >> 20) & 3,
        .address = w[1],
        .stride = (w[2] + 1) * 2,
        .x = w[4] & 0xfff,
        .y = (w[4] >> 12) & 0xfff,
    };
    /*
     * Bit 23 goes with the 8-bit formats in the driver's table, but transfers
     * leave it out. Bit 16 is always set.
     */
    if ((w[0] & 0x034effff) || !(w[0] & 0x00010000) || t->layout == 3 ||
        ((w[0] & 0x00800000) && t->format != 8)) {
        front_say(f, SGX_UNKNOWN, "target format %08x: bits not known", w[0]);
        if (t->layout == 3 || (w[0] & 0x00800000)) {
            return false;
        }
    }
    if (t->format == 3 && t->swizzle & 2) {
        front_say(f, SGX_UNKNOWN, "target format %08x: 565 has two orders",
                  w[0]);
        return false;
    }
    switch (t->format) {
    case 0:
        t->bytes = 4;
        break;
    case 3: case 4: case 5:
        t->bytes = 2;
        break;
    case 8:
        t->bytes = 1;
        break;
    default:
        front_say(f, SGX_UNKNOWN, "target format %08x is not supported", w[0]);
        return false;
    }
    if ((last & 0xfff) < t->x || ((last >> 12) & 0xfff) < t->y ||
        w[2] > 0x7ff || (last & 0xfff) >= t->stride) {
        front_say(f, SGX_GUEST, "target %08x %08x %08x %08x %08x %08x: "
                  "impossible", w[0], w[1], w[2], w[3], w[4], w[5]);
        return false;
    }
    if (w[3]) {                 /* another number in each context (seen) */
        front_say(f, SGX_UNKNOWN, "a target's fourth word is not understood");
    }
    t->width = (last & 0xfff) - t->x + 1;
    t->height = ((last >> 12) & 0xfff) - t->y + 1;
    t->full_width = t->stride;
    t->full_height = t->y + t->height;
    if (t->layout == 2) {
        /* 16 << n, height above width; seen with targets of 32 to 512 */
        unsigned columns = 16u << ((w[4] >> 24) & 15);
        unsigned rows = 16u << (w[4] >> 28);

        /*
         * Smaller ones have no number of their own: 0 as well (assumed). With
         * the whole of one written, its size is known without it.
         */
        if (columns > 16 || t->stride > 16) {
            t->full_width = columns;
        }
        if (rows > 16 || t->full_height > 16) {
            t->full_height = rows;
        }
        if (t->full_width != t->stride || t->full_width > 4096 ||
            t->full_height > 4096 || t->y + t->height > t->full_height ||
            t->full_width & (t->full_width - 1) ||
            t->full_height & (t->full_height - 1) || last >> 24) {
            front_say(f, SGX_UNKNOWN, "twiddled target %ux%u at %u,%u, stride "
                      "%u, sizes %02x %02x", t->width, t->height, t->x, t->y,
                      t->stride, w[4] >> 24, last >> 24);
            return false;
        }
    } else if ((w[4] | last) >> 24) {
        front_say(f, SGX_UNKNOWN, "target %08x: corners %08x %08x", w[0], w[4],
                  last);
    }
    return true;
}

/* ---- PDS programs ---- */

/*
 * A program is data, then code. The data are pairs of words in two banks: pair
 * n of the first is words 4n and 4n + 1, of the second 4n + 2 and 4n + 3.
 * (driver)
 */
typedef struct {
    uint32_t w[PDS_MAX_WORDS + 64];
    unsigned data, words;
    Front *front;               /* for messages */
} Pds;

#define PDS_END             0xaf000000u
#define PDS_MAX_CODE        64
/* moves to the units outside: bits 3:0 say to which */
#define PDS_IS_MOVE(x)      ((x) >> 26 == 1)            /* always */
#define PDS_IS_LAST_MOVE(x) ((x) >> 24 == 3 && ((x) & 15) == PDS_DOUTU)
enum { PDS_DOUTI = 2, PDS_DOUTD = 3, PDS_DOUTT = 4, PDS_DOUTU = 5 };

static bool pds_load(Front *f, uint32_t reference, unsigned data, Pds *p,
                     const char *what)
{
    uint32_t address = PDS_ADDRESS(reference);

    if (data > PDS_MAX_WORDS) {
        data = PDS_MAX_WORDS;
    }
    p->data = data;
    p->front = f;
    if (!front_words(f, address, p->w, data, what)) {
        return false;
    }
    /* the code may end just before the end of a page */
    for (p->words = data; p->words < data + PDS_MAX_CODE; ) {
        if (!front_words(f, address + p->words * 4, p->w + p->words, 1,
                         what)) {
            return false;
        }
        if (p->w[p->words++] == PDS_END) {
            return true;
        }
    }
    front_say(f, SGX_UNKNOWN, "%s 0x%08x: no end in %u words", what, address,
              PDS_MAX_CODE);
    return false;
}

static uint32_t pds_data(const Pds *p, unsigned word)
{
    if (word >= p->data) {
        front_say(p->front, SGX_GUEST, "a PDS program reads beyond its data");
        return 0;
    }
    return p->w[word];
}

/* operand "which", 0 to 3, of a move: a word of one of its two pairs */
static uint32_t pds_operand(const Pds *p, uint32_t insn, unsigned which)
{
    unsigned sel = (insn >> (10 - 2 * which)) & 3;
    unsigned pair = sel & 2 ? ((insn >> 12) & 0x3f) * 4 + 2 :
                              ((insn >> 18) & 0x3f) * 4;

    return pds_data(p, pair + (sel & 1));
}

static void pds_unknown(Front *f, const char *what, const Pds *p, unsigned at)
{
    front_say(f, SGX_UNKNOWN, "%s: instruction %08x (word %u after %u words "
              "of data)", what, p->w[at], at - p->data, p->data);
}

/* words of a copy, and the register they go to */
static void dma(uint32_t control, unsigned *words, unsigned *to)
{
    *words = (control & 0xff) + 1;
    *to = (control >> 8) & 0xffff;
}

static const uint8_t iterated_format[4] = {
    USSE_F32, USSE_C10, USSE_F16, USSE_F32          /* GXM; 1 and 2 seen */
};

bool front_pixel_program(Front *f, uint32_t reference, PixelProgram *p)
{
    unsigned reg = 0;
    int waiting = -1;           /* input that gets the next texture */
    bool ran = false;
    Pds pds;

    *p = (PixelProgram) { 0 };
    if (!pds_load(f, reference, PDS_WORDS(reference), &pds,
                  "fragment PDS program")) {
        return false;
    }
    for (unsigned i = pds.data; i < pds.words - 1; i++) {
        uint32_t insn = pds.w[i];
        uint32_t w = PDS_IS_MOVE(insn) || PDS_IS_LAST_MOVE(insn) ?
                     pds_operand(&pds, insn, 0) : 0;

        if (!PDS_IS_MOVE(insn)) {
            pds_unknown(f, "fragment PDS program", &pds, i);
            return false;
        }
        switch (insn & 15) {
        case PDS_DOUTU:
            p->code = front_code(f, w, &p->code_base);
            ran = true;
            continue;
        case PDS_DOUTI: {
            unsigned varying = (w >> 12) & 15, coord = w & 15;
            bool linear = !(w & 0x0c000000);

            if (w & 0x40000400 || (w & 0x80000000)) {
                front_say(f, SGX_UNKNOWN, "iterator %08x: point sprites are "
                          "not supported", w);
                return false;
            }
            /*
             * Bit 11 goes with a texture coordinate; bits 25:24 are 3 or,
             * rarely, 1 with a varying, and else 0. What they do is not known.
             * (seen)
             */
            if ((w & 0x002f0000) || (coord != 15) != ((w >> 11) & 1) ||
                (varying != 15) != ((w >> 24) & 1) ||
                (varying == 15 && w & 0x02000000)) {
                front_say(f, SGX_UNKNOWN, "iterator %08x: bits not known", w);
            }
            if (varying != 15) {
                bool colour = varying == 10 || varying == 11;
                bool position = varying == 13;
                UsseFormat format = iterated_format[(w >> 28) & 3];

                if (varying == 12 || varying == 14 ||
                    p->inputs == USSE_MAX_INPUTS) {
                    front_say(f, SGX_UNKNOWN, "iterator %08x: varying %u", w,
                              varying);
                    return false;
                }
                if (colour && !((w >> 28) & 3)) {
                    format = w & 0x00100000 ? USSE_F32 : USSE_U8;
                }
                p->input[p->inputs++] = (UsseInput) {
                    .slot = position ? 0 : varying, .reg = reg,
                    .position = position,
                    .components = ((w >> 22) & 3) + 1,
                    .format = format, .linear = linear,
                };
                reg += ((insn >> 4) & 3) + 1;
            }
            if (coord != 15) {
                unsigned kind = (w >> 8) & 3;

                if (coord > 9 || waiting >= 0 ||
                    p->inputs == USSE_MAX_INPUTS) {
                    front_say(f, SGX_UNKNOWN, "iterator %08x: texture "
                              "coordinate", w);
                    return false;
                }
                waiting = p->inputs;
                p->input[p->inputs++] = (UsseInput) {
                    .slot = coord, .reg = reg, .components = 4,
                    .projected = kind == 2, .cube = kind == 3, .linear = linear, .sampled = true,
                };
                reg += ((insn >> 6) & 3) + 1;
            }
            continue;
        }
        case PDS_DOUTT: {
            /* two pairs of words: the first is chosen by bits 11:10 */
            unsigned first = (insn >> 11) & 1;
            unsigned a = ((insn >> 18) & 0x3f) * 4;
            unsigned b = ((insn >> 12) & 0x3f) * 4 + 2;
            unsigned at0 = first ? b : a, at2 = first ? a : b;
            unsigned convert = (insn >> 4) & 3;

            if (waiting < 0 || p->textures == MAX_UNITS || convert == 1 ||
                (insn & 0x7c0)) {
                pds_unknown(f, "fragment PDS program", &pds, i);
                return false;
            }
            p->input[waiting].unit = p->textures;
            p->input[waiting].format = convert == 0 ? USSE_U8 :
                                       convert == 2 ? USSE_F16 : USSE_F32;
            p->texture[p->textures][0] = pds_data(&pds, at0);
            p->texture[p->textures][1] = pds_data(&pds, at0 + 1);
            p->texture[p->textures][2] = pds_data(&pds, at2);
            p->texture[p->textures][3] = pds_data(&pds, at2 + 1);
            p->textures++;
            waiting = -1;
            continue;
        }
        default:
            pds_unknown(f, "fragment PDS program", &pds, i);
            return false;
        }
    }
    if (!ran || waiting >= 0) {
        front_say(f, SGX_UNKNOWN, "fragment PDS program 0x%08x: %s",
                  PDS_ADDRESS(reference), ran ? "a texture is missing" :
                  "runs nothing");
        return false;
    }
    return true;
}

bool front_constants(Front *f, uint32_t reference, Constants *c)
{
    Pds pds;

    *c = (Constants) { 0 };
    if (!pds_load(f, reference, PDS_WORDS(reference), &pds,
                  "constants PDS program")) {
        return false;
    }
    for (unsigned i = pds.data; i < pds.words - 1; i++) {
        uint32_t insn = pds.w[i];
        uint32_t w = PDS_IS_MOVE(insn) || PDS_IS_LAST_MOVE(insn) ?
                     pds_operand(&pds, insn, 0) : 0;

        if (PDS_IS_MOVE(insn) && (insn & 15) == PDS_DOUTD &&
            c->copies < MAX_COPIES) {
            unsigned n = c->copies++, end;

            c->copy[n].address = w;
            dma(pds_operand(&pds, insn, 1), &c->copy[n].words,
                &c->copy[n].to);
            end = c->copy[n].to + c->copy[n].words;
            if (end > USSE_MAX_SECONDARY) {
                front_say(f, SGX_GUEST, "constants %08x go to register %u",
                          pds_operand(&pds, insn, 1), end - 1);
                return false;
            }
            if (end > c->words) {
                c->words = end;
            }
        } else if (PDS_IS_MOVE(insn) && (insn & 15) == PDS_DOUTU && !c->code) {
            c->code = front_code(f, w, &c->code_base);
        } else {
            pds_unknown(f, "constants PDS program", &pds, i);
            return false;
        }
    }
    return true;
}

/*
 * The vertex fetch, as the driver writes it: for each attribute the index (or
 * the instance, or one of them shifted right: 31 makes 0 of it) is multiplied
 * by the stride, the address is added, and the copy is started. (driver)
 */
#define FETCH_FIELD(x)      (((x) >> 8) & 0xff)
#define FETCH_IS_MUL(x)     (((x) & 0xfffd00ff) == 0x67800072)
#define FETCH_INSTANCE      0x00020000
#define FETCH_IS_SHIFT(x)   (((x) & 0xfffe00ff) == 0xff800030)
#define FETCH_SHIFT_INSTANCE 0x00010000
#define FETCH_IS_MUL_SHIFTED(x) (((x) & 0xffff00ff) == 0x67600072)
#define FETCH_IS_COPY(x)    (((x) & 0xffc3ffff) == 0x2f0191a3)

bool front_vertex_program(Front *f, uint32_t reference, unsigned data_words,
                          VertexProgram *p)
{
    uint32_t stride = 0;
    bool have = false, constant = false, shifted = false, zero = false;
    Pds pds;

    *p = (VertexProgram) { 0 };
    if (!pds_load(f, reference, data_words, &pds, "vertex PDS program")) {
        return false;
    }
    for (unsigned i = pds.data; i < pds.words - 1; i++) {
        uint32_t insn = pds.w[i];
        /* twice the number of a word of the second bank, counted through */
        unsigned n = FETCH_FIELD(insn);
        uint32_t factor = 0;

        if (FETCH_IS_MUL(insn) || FETCH_IS_MUL_SHIFTED(insn)) {
            factor = pds_data(&pds, n / 4 * 4 + 2 + n / 2 % 2);
        }
        if ((FETCH_IS_MUL(insn) || FETCH_IS_MUL_SHIFTED(insn)) && n % 2) {
            pds_unknown(f, "vertex PDS program", &pds, i);
            return false;
        }
        if (FETCH_IS_MUL(insn)) {
            stride = factor;
            constant = insn & FETCH_INSTANCE;   /* there is one instance */
            have = true;
        } else if (FETCH_IS_SHIFT(insn)) {
            shifted = true;
            zero = (insn & FETCH_SHIFT_INSTANCE) || n == 31;
            if (!zero && n) {
                pds_unknown(f, "vertex PDS program", &pds, i);
                return false;
            }
        } else if (FETCH_IS_MUL_SHIFTED(insn) && shifted) {
            stride = factor;
            constant = zero;
            have = true;
        } else if (FETCH_IS_COPY(insn) && have &&
                   p->attributes < MAX_ATTRIBUTES) {
            unsigned pair = ((insn >> 18) & 15) * 4, a = p->attributes++, end;

            p->attribute[a].address = pds_data(&pds, pair);
            p->attribute[a].stride = stride;
            p->attribute[a].constant = constant;
            dma(pds_data(&pds, pair + 1), &p->attribute[a].words,
                &p->attribute[a].to);
            end = p->attribute[a].to + p->attribute[a].words;
            if (end > MAX_PRIMARY) {
                front_say(f, SGX_GUEST, "vertex attribute %08x goes to "
                          "register %u", pds_data(&pds, pair + 1), end - 1);
                return false;
            }
            if (end > p->words) {
                p->words = end;
            }
        } else if (PDS_IS_LAST_MOVE(insn)) {
            p->code = front_code(f, pds_operand(&pds, insn, 0), &p->code_base);
        } else {
            pds_unknown(f, "vertex PDS program", &pds, i);
            return false;
        }
    }
    if (!p->code) {
        front_say(f, SGX_UNKNOWN, "vertex PDS program 0x%08x runs nothing",
                  PDS_ADDRESS(reference));
        return false;
    }
    return true;
}

/* ---- the control stream ---- */

#define STREAM_END          0xc0000000u
#define STREAM_KIND(x)      ((x) >> 30)     /* 0 link, 1 state, 2 draw, 3 end */
#define STREAM_MAX_WORDS    (1u << 20)
#define STREAM_MAX_LINKS    4096
/* the word after a reference to PDS data, without the data's size */
#define TAG_KIND(x)         (((x) & 0x07ffff00) >> 8)
#define TAG_STATE           0x20222
#define TAG_CONSTANTS       0x000e1
#define TAG_IS_TERMINATE(k) ((k) == 0x20242 || (k) == 0x20262 || \
                             (k) == 0x20282)

#define TILE                32
#define NO_CLIP             4096

/* groups of a state block, in this order */
#define HAS(n)              (header & (1u << (n)))

void front_state_reset(State *s)
{
    *s = (State) { .clip = { 0, 0, NO_CLIP, NO_CLIP } };
}

static bool state_block(Front *f, uint32_t address, unsigned words, State *s)
{
    uint32_t w[64], header;
    unsigned at = 1;

    if (words > 64) {
        front_say(f, SGX_UNKNOWN, "state block of %u words", words);
        return false;
    }
    if (!front_words(f, address, w, words, "state block")) {
        return false;
    }
    header = w[0];
    /* 13 is not known; 9 is seen as 0 */
    if (header & 0xffff2000) {
        front_say(f, SGX_UNKNOWN, "state header %08x", header);
        return false;
    }
#define TAKE(n) (at + (n) > words ? (at = 65, false) : (at += (n), true))
    if (HAS(0) && TAKE(1)) {
        s->front.a = w[at - 1];
    }
    if (HAS(1) && TAKE(1)) {
        s->front.b = w[at - 1];
    }
    if (HAS(2) && TAKE(1)) {
        s->front.c = w[at - 1];
    }
    if (HAS(3) && TAKE(1)) {
        s->back.a = w[at - 1];
    }
    if (HAS(4) && TAKE(1)) {
        s->back.b = w[at - 1];
    }
    if (HAS(5) && TAKE(1)) {
        s->back.c = w[at - 1];
    }
    if (HAS(6) && TAKE(3)) {
        s->secondary = w[at - 3];
        s->primary = w[at - 1];
        s->has_pixel = true;
    }
    if (HAS(7) && TAKE(2)) {
        uint32_t x = w[at - 2], y = w[at - 1];

        s->clip[0] = s->clip[1] = 0;
        s->clip[2] = s->clip[3] = NO_CLIP;
        if (x >> 31) {
            s->clip[0] = ((x >> 16) & 0x3ff) * TILE;
            s->clip[1] = ((y >> 16) & 0x3ff) * TILE;
            s->clip[2] = ((x & 0x3ff) + 1) * TILE;
            s->clip[3] = ((y & 0x3ff) + 1) * TILE;
        }
        if ((x & 0x7c00fc00) || (y & 0xfc00fc00)) {
            front_say(f, SGX_UNKNOWN, "tile clip %08x %08x", x, y);
        }
    }
    if (HAS(8) && TAKE(6)) {
        memcpy(s->view, &w[at - 6], sizeof(s->view));
    }
    if (HAS(9) && TAKE(1) && w[at - 1]) {
        front_say(f, SGX_UNKNOWN, "state group 9 is %08x", w[at - 1]);
    }
    if (HAS(10) && TAKE(1)) {
        s->output = w[at - 1];
    }
    /* the least w of a position; 0.00001 always, which changes nothing that
     * can be seen (seen) */
    if (HAS(11) && TAKE(1) && w[at - 1] != 0x3727c5ac) {
        front_say(f, SGX_UNKNOWN, "output clamp %08x", w[at - 1]);
    }
    if (HAS(12) && TAKE(1)) {
        s->mte = w[at - 1];
        if ((s->mte & ~0x00010003u) != 0x00088000 &&
            (s->mte & ~0x00010003u) != 0) {
            front_say(f, SGX_UNKNOWN, "MTE control %08x", s->mte);
        }
    }
    if (HAS(14) && TAKE(1)) {
        s->coord = w[at - 1];
    }
    /* which coordinates the chip keeps with 16 bits: here all have 32 */
    if (HAS(15) && TAKE(1) && w[at - 1] >> 10) {
        front_say(f, SGX_UNKNOWN, "F16 coordinates %08x", w[at - 1]);
    }
#undef TAKE
    if (HAS(0) && s->front.a & 0x000ff400) {
        front_say(f, SGX_UNKNOWN, "ISP word A %08x: bits not known",
                  s->front.a);
    }
    if (HAS(1) && s->front.b & 0xfc000fff) {
        front_say(f, SGX_UNKNOWN, "ISP word B %08x: bits not known",
                  s->front.b);
    }
    if (HAS(2) && s->front.c & 0xf0000000) {
        front_say(f, SGX_UNKNOWN, "ISP word C %08x: bits not known",
                  s->front.c);
    }
    if (at != words) {
        front_say(f, SGX_UNKNOWN, "state header %08x in a block of %u words",
                  header, words);
        return false;
    }
    return true;
}

static bool stream_state(Front *f, uint32_t reference, uint32_t tag, State *s,
                         bool *ok)
{
    uint32_t kind = TAG_KIND(tag), w[2];

    if (kind == TAG_CONSTANTS) {
        /* the sizes of a state reference: 5 bits, in the same place */
        s->constants = (tag & 0xf8000000) | (reference & 0x00ffffff);
        return true;
    }
    if (TAG_IS_TERMINATE(kind)) {
        return true;
    }
    if (kind != TAG_STATE) {
        front_say(f, SGX_UNKNOWN, "control stream: %08x %08x", reference, tag);
        *ok = false;
        return true;
    }
    if ((tag & 0xff) == 1 && reference >> 24 == 0x6f) {
        return true;            /* the size in tiles, at the end of a kick */
    }
    if (!front_words(f, PDS_ADDRESS(reference), w, 2, "state reference") ||
        !state_block(f, w[0], (w[1] & 0xff) + 1, s)) {
        *ok = false;
        s->has_pixel = false;
    }
    return true;
}

bool front_stream(Front *f, uint32_t vdm, State *state, FrontDraw draw,
                  void *opaque)
{
    uint32_t window[64], start = 1, address = vdm;
    unsigned links = 0;
    bool ok = true;

    for (unsigned done = 0; done < STREAM_MAX_WORDS; ) {
        static const uint8_t length[4] = { 1, 2, 6, 1 };
        uint32_t w[6];
        unsigned n = 1;

        for (unsigned i = 0; i < n; i++) {
            uint32_t at = address + i * 4;

            if ((at & ~255u) != start) {
                start = at & ~255u;
                if (!front_words(f, start, window, 64, "control stream")) {
                    return false;
                }
            }
            w[i] = window[(at & 255) / 4];
            n = length[STREAM_KIND(w[0])];
        }
        address += n * 4;
        done += n;
        switch (STREAM_KIND(w[0])) {
        case 0:
            if (!w[0] || ++links > STREAM_MAX_LINKS) {
                front_say(f, SGX_GUEST, "control stream: %s at 0x%08x",
                          w[0] ? "too many links" : "0", address - 4);
                return false;
            }
            address = w[0] << 2;
            break;
        case 1:
            stream_state(f, w[0], w[1], state, &ok);
            break;
        case 2: {
            unsigned primitive = (w[0] >> 26) & 15;
            Draw d = {
                .primitive = primitive, .count = w[0] & 0xffff,
                .index_address = w[1], .index32 = w[2] & 0x01000000,
                .index_offset = w[2] & 0x00ffffff,
                .vertex = w[4], .vertex_words = (w[5] & 31) * 4,
            };

            if (w[3] != 0x003fffff) {           /* always this (seen) */
                front_say(f, SGX_UNKNOWN, "draw: its fourth word is %08x",
                          w[3]);
            }

            if ((w[0] & 0x03ff0000) != 0x01c00000 ||
                primitive >= PRIM_COUNT ||
                (w[2] & 0xfe000000) != 0x70000000) {
                front_say(f, SGX_UNKNOWN, "draw %08x %08x %08x %08x %08x %08x",
                          w[0], w[1], w[2], w[3], w[4], w[5]);
                ok = false;
                break;
            }
            if (!draw(opaque, state, &d)) {
                return false;
            }
            break;
        }
        default:
            if (w[0] != STREAM_END) {
                front_say(f, SGX_UNKNOWN, "control stream: %08x", w[0]);
                return false;
            }
            return ok;
        }
    }
    front_say(f, SGX_GUEST, "control stream 0x%08x has no end", vdm);
    return false;
}

/*
 * Output registers: the position, the colours, the texture coordinates, the
 * point size. They are 32 bits wide where the "F16" mask is set, too: this says
 * how the chip keeps them. (sizes: driver and seen)
 */
unsigned front_varyings(Front *f, const State *s, UsseVarying *v)
{
    static const uint8_t sizes[8] = { 0, 2, 0, 3, 0, 3, 0, 4 };
    unsigned n = 0, reg = 4, words = s->output >> 24;

    if (s->output & 0x00ffe6ff) {
        front_say(f, SGX_UNKNOWN, "vertex outputs %08x", s->output);
    }
    if (s->output & 0x800) {
        v[n++] = (UsseVarying) { USSE_SLOT_COLOUR, reg, 4, USSE_F32 };
        reg += 4;
    }
    for (unsigned i = 0; i < 10; i++) {
        unsigned kind = (s->coord >> (3 * i)) & 7;

        if (!kind) {
            continue;
        }
        if (!sizes[kind] || kind == 5) {
            front_say(f, SGX_UNKNOWN, "texture coordinate sizes %08x",
                      s->coord);
            if (!sizes[kind]) {
                continue;
            }
        }
        v[n++] = (UsseVarying) { i, reg, sizes[kind], USSE_F32 };
        reg += sizes[kind];
    }
    if (s->output & 0x100) {
        reg++;
    }
    if (reg != words) {
        front_say(f, SGX_UNKNOWN, "vertex outputs %08x, coordinates %08x: %u "
                  "words expected", s->output, s->coord, reg);
    }
    return n;
}

/* ---- transfers ---- */

/*
 * The transfer queue has a control stream of its own: the PDS words of the
 * object, u and v of each texture for each of three corners, the number of
 * these words per corner, 0, and the corners: x and y in 1/16 pixel with an
 * offset, and the depth. (seen)
 */
#define TRANSFER_WORDS      48
#define TRANSFER_ZERO       0x4000

static float to_float(uint32_t word)
{
    float value;

    memcpy(&value, &word, 4);
    return value;
}

static bool transfer_object(Front *f, uint32_t address, TransferObject *o)
{
    uint32_t w[TRANSFER_WORDS], doutu;
    unsigned at = 0;

    if (!front_read(f, address, w, sizeof(w)) ||
        !front_words(f, address, w, TRANSFER_WORDS, "transfer") ||
        w[0] >> 24 != 0x0f || (w[1] & 0xffff) != 0xe000 ||
        PDS_WORDS(w[2]) == 0 || (w[2] & 0x07000000) != 0x07000000 ||
        !front_read(f, PDS_ADDRESS(w[2]), &doutu, 4)) {
        return false;
    }
    for (unsigned coords = 0; coords <= 4; coords++) {
        unsigned end = 3 + 6 * coords;

        if (w[end] == 2 * coords && !w[end + 1] &&
            (w[end + 2] & 0xc000c000) && w[end + 3] == w[end + 5] &&
            w[end + 3] == w[end + 7]) {
            at = end + 2;
            o->coords = coords;
            break;
        }
    }
    if (!at) {
        return false;
    }
    o->secondary = w[0];
    o->primary = w[2];
    for (unsigned v = 0; v < 3; v++) {
        uint32_t p = w[at + 2 * v];

        o->position[v][0] = ((int)(p >> 16) - TRANSFER_ZERO) / 16.0f;
        o->position[v][1] = ((int)(p & 0xffff) - TRANSFER_ZERO) / 16.0f;
        o->position[v][2] = to_float(w[at + 2 * v + 1]);
        for (unsigned c = 0; c < o->coords; c++) {
            unsigned uv = 3 + v * o->coords * 2 + c * 2;

            o->coord[v][c][0] = to_float(w[uv]);
            o->coord[v][c][1] = to_float(w[uv + 1]);
        }
    }
    return true;
}

/*
 * The streams are in a ring, 0x80 bytes each. The command's first word has the
 * place of its own in the window, in units of 16 bytes. (seen)
 */
bool front_transfer(Front *f, uint32_t window, uint32_t word, TransferObject *o)
{
    uint32_t address = window + ((word & 0xffff) << 4);

    if (transfer_object(f, address, o)) {
        return true;
    }
    front_say(f, SGX_UNKNOWN, "transfer %08x: its control stream at 0x%08x is "
              "not understood", word, address);
    return false;
}
