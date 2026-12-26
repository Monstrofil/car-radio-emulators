/*
 * The front end: what the guest's words mean. No Vulkan here.
 *
 * Where a meaning is known from: "driver" is the guest driver's own code that
 * makes the word, "seen" are commands captured from it, "GXM" is the public
 * knowledge about the similar chip of the PS Vita (Vita3K). docs/graphics.md
 * has the details.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_FRONT_H
#define SGX_FRONT_H

#include "sgx_gpu.h"

typedef struct {
    const SgxHost *host;
    const uint32_t *code_base;      /* registers EUR_CR_USE_CODE_BASE_n */
    const uint32_t *yuv;            /* SGX_YUV_WORDS; NULL: not known */
    uint64_t *said;                 /* hashes of messages given before */
    unsigned said_count;
} Front;

#define FRONT_MAX_SAID      512

/* Give a message, once for each text. */
void front_say(Front *f, SgxLogLevel level, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
bool front_read(Front *f, uint32_t va, void *buf, size_t len);
/* "words" 32-bit words; says it if they are not mapped */
bool front_words(Front *f, uint32_t va, uint32_t *w, unsigned words,
                 const char *what);

/* a 24-bit reference to PDS data */
#define PDS_ADDRESS(x)      (0xf0000000u + (((x) & 0xffffffu) << 4))
/* and its size in words, in the top bits */
#define PDS_WORDS(x)        ((unsigned)((x) >> 27) << 2)
#define PDS_MAX_WORDS       124

/* Where the code of a "do USE task" word starts */
uint32_t front_code(const Front *f, uint32_t doutu, uint32_t *code_base);

/* ---- textures and targets ---- */

typedef enum {
    LAYOUT_TWIDDLED = 0, LAYOUT_CUBE = 2, LAYOUT_LINEAR = 3, LAYOUT_TILED = 4,
    LAYOUT_STRIDED = 6,         /* bits 31:29 of the second word */
} Layout;

typedef struct {
    uint32_t word[4];           /* as given */
    Layout layout;
    unsigned format;            /* T1 bits 28:24; 0x20 | for the others */
    unsigned swizzle;
    unsigned width, height, levels, faces;
    uint32_t stride;            /* bytes per row of the first level */
    uint32_t address;
    uint8_t wrap_s, wrap_t;     /* GXM's numbers */
    bool min_linear, mag_linear, mip_linear;
    uint32_t yuv[SGX_YUV_WORDS];        /* for FORMAT_YUV420 */
} Texture;

#define FORMAT_EXTENDED     0x20
/* A plane with Y, then one of half the size with a pair of U and V */
#define FORMAT_YUV420       (FORMAT_EXTENDED | 16)

/* False: not possible; says so. */
bool front_texture(Front *f, const uint32_t word[4], Texture *t);

typedef struct {
    uint32_t format_word;
    unsigned format, layout, swizzle;   /* layout 0 rows, 1 tiles, 2 twiddled */
    unsigned bytes;             /* per pixel */
    uint32_t address, stride;   /* stride in pixels */
    unsigned x, y, width, height;       /* the rectangle that is written */
    unsigned full_width, full_height;   /* of a twiddled one, the whole */
} Target;

bool front_target(Front *f, uint32_t pixel_event, Target *t);

/* ---- fragment programs ---- */

#define MAX_UNITS           8

typedef struct {
    uint32_t code, code_base;
    unsigned inputs;
    UsseInput input[USSE_MAX_INPUTS];
    unsigned textures;                  /* sampled for the program */
    uint32_t texture[MAX_UNITS][4];
} PixelProgram;

bool front_pixel_program(Front *f, uint32_t reference, PixelProgram *p);

/*
 * Constants: blocks to copy to secondary attributes, then a program to run on
 * them.
 */
#define MAX_COPIES          8
typedef struct {
    unsigned copies;
    struct { uint32_t address; unsigned words, to; } copy[MAX_COPIES];
    unsigned words;             /* secondary attributes needed */
    uint32_t code, code_base;   /* 0: nothing to run */
} Constants;

bool front_constants(Front *f, uint32_t reference, Constants *c);

/* ---- vertices ---- */

#define MAX_ATTRIBUTES      32
#define MAX_PRIMARY         128
typedef struct {
    uint32_t code, code_base;
    unsigned attributes;
    struct {
        uint32_t address, stride;
        unsigned words, to;
        bool constant;          /* the same for every vertex */
    } attribute[MAX_ATTRIBUTES];
    unsigned words;             /* per vertex */
} VertexProgram;

bool front_vertex_program(Front *f, uint32_t reference, unsigned data_words,
                          VertexProgram *p);

typedef enum {
    PRIM_TRIANGLES, PRIM_LINES, PRIM_POINTS, PRIM_STRIP, PRIM_FAN, PRIM_COUNT
} Primitive;

/* ---- state, kept from one draw to the next ---- */

typedef struct {
    uint32_t a, b, c;           /* ISP words of a face */
} Isp;

enum { PASS_OPAQUE, PASS_BLEND, PASS_BLEND_DISCARD, PASS_MASK, PASS_DISCARD };

typedef struct {
    Isp front, back;            /* back: valid if two-sided */
    uint32_t secondary, primary;
    bool has_pixel;             /* a block has selected a program */
    unsigned clip[4];           /* pixels: left, top, right, bottom; the last
                                 * two not included */
    float view[6];
    uint32_t output, mte, coord;
    uint32_t constants;         /* PDS reference of the vertex constants */
} State;

#define ISP_HAS_B           0x00000200
#define ISP_HAS_C           0x00000100
#define ISP_TWO_SIDED       0x00000800
#define ISP_NO_COLOUR       0x00200000
#define ISP_NO_DEPTH_WRITE  0x00100000
#define ISP_PASS(a)         (((a) >> 25) & 7)
#define ISP_DEPTH_FUNC(a)   (((a) >> 22) & 7)
#define ISP_OBJECT(a)       (((a) >> 15) & 7)
#define ISP_LINE_WIDTH(a)   (((a) >> 28) + 1)
#define ISP_STENCIL_REF(a)  ((a) & 0xff)
#define ISP_COLOUR_MASK(b)  (((b) >> 12) & 15)      /* 1 A, 2 R, 4 G, 8 B */
#define ISP_BIAS_FACTOR(b)  ((int32_t)((b) << 6) >> 27)
#define ISP_BIAS_UNITS(b)   ((int32_t)((b) << 11) >> 27)
#define ISP_C_ALLOW         0x02000000      /* mask passes */
#define MTE_CULL(m)         ((m) & 3)       /* 1 clockwise, 2 the other */
#define MTE_SCREEN          0x00010000      /* positions are in pixels */

void front_state_reset(State *s);

/* outputs of the vertex program, from "output" and "coord" */
unsigned front_varyings(Front *f, const State *s, UsseVarying *v);

typedef struct {
    Primitive primitive;
    unsigned count;
    uint32_t index_address, index_offset;
    bool index32;
    uint32_t vertex, vertex_words;      /* PDS reference, its data words */
} Draw;

/* Walk a control stream. "draw" returns false to stop. */
typedef bool (*FrontDraw)(void *opaque, const State *state, const Draw *draw);
bool front_stream(Front *f, uint32_t vdm, State *state, FrontDraw draw,
                  void *opaque);

/* ---- transfers ---- */

/* The object of a transfer: a parallelogram given by three corners. */
typedef struct {
    uint32_t secondary, primary;
    unsigned coords;            /* texture coordinate sets */
    float position[3][3];       /* pixels, depth */
    float coord[3][4][2];
} TransferObject;
/* "word" is the command's first one */
bool front_transfer(Front *f, uint32_t window, uint32_t word,
                    TransferObject *o);

#endif
