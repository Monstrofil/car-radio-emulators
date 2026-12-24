/*
 * USSE: the shader code of the PowerVR SGX544, decoded, interpreted and
 * translated to SPIR-V. Plain C11, no dependency on QEMU or on Vulkan. Of the
 * older SGX530 the integer part is known, see UsseCore.
 *
 * What the translator must be told, and what it promises to the renderer.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_H
#define USSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * COMPONENT ORDER. A register is 32 bits. Where it holds a U8x4 colour,
 *
 *     x = bits 7:0,  y = bits 15:8,  z = bits 23:16,  w = bits 31:24
 *
 * and the colour output of a fragment program is such a register. The programs
 * in the captures do not reorder components (measured: every select, swizzle
 * and pack in them is the identity): what the application calls red is x
 * from the vertex colour or constant to the output. Red and blue change places
 * outside of the program, by the swizzles in the texture word and in the
 * format word of the pixel back end (bits 21:20: 1 in the renders, 0 in the
 * transfers). So the renderer
 *
 * - applies the texture word's swizzle in the image view, and
 * - keeps the colour attachment in the order above. It applies the back end's
 *   swizzle when it writes the attachment to guest memory, and the inverse
 *   when it loads the attachment from there. A program that reads the pixel
 *   must get exactly the word that a program before it has put out.
 */

typedef enum {
    USSE_VERTEX,
    USSE_FRAGMENT,
    USSE_PIXEL_EVENT,       /* end of tile: interpreted, never translated */
    USSE_SECONDARY,         /* fills secondary attributes: interpreted */
} UsseStage;

typedef enum {
    USSE_TEMP, USSE_OUTPUT, USSE_PRIMARY, USSE_SECONDARY_ATTR,
    USSE_INTERNAL, USSE_CONSTANT, USSE_GLOBAL, USSE_IMMEDIATE, USSE_INDEX,
    USSE_INDEXED_1, USSE_INDEXED_2, USSE_PREDICATE, USSE_BANKS
} UsseBank;

#define USSE_MAX_REGS       128     /* of a bank, except: */
#define USSE_MAX_SECONDARY  1024
#define USSE_MAX_VARYINGS   12
#define USSE_MAX_INPUTS     16
#define USSE_MAX_TEXTURES   16

/*
 * Limits on what the guest can ask for. The largest program of the captures has
 * 75 instructions, its module 14502 words.
 */
#define USSE_MAX_CODE       1024    /* instructions of a program */
#define USSE_MAX_WORDS      131072  /* SPIR-V words of a module, with what it
                                     * calls counted at every call */
#define USSE_TURNS          1024    /* see UsseConfig.turns */

/*
 * Whose instructions they are. Everything here is about the SGX544 (USSE2),
 * except where a core is asked for. Of the SGX530 (USSE1) what its driver's
 * programs for 2D use is known, and nothing else is accepted.
 */
typedef enum { USSE_SGX544, USSE_SGX530 } UsseCore;

/* Read one word of code at a GPU address. False: not mapped. */
typedef bool (*UsseRead)(void *opaque, uint32_t address, uint32_t *word);

/*
 * Values between the stages. A slot is also the SPIR-V location, in both
 * stages: 0 to 9 the texture coordinate sets, 10 and 11 the two colours.
 * Every one is a vec4 of floats; a U8x4 colour is given as word / 255.
 */
#define USSE_SLOT_COLOUR    10

typedef enum {
    USSE_F32,               /* one register per component */
    USSE_F16,               /* two components per register */
    USSE_U8,                /* x, y, z, w in one register, 0 to 255 */
    /*
     * 40 bits in two registers: x = bits 9:0, y = 19:10, z = 29:20, w = 39:30,
     * that is, w has its low two bits in the first register. Signed; 1.0 is
     * 255. Measured: the driver stores opaque white as cff3fcff, ......3f.
     */
    USSE_C10,
} UsseFormat;

/* Vertex: output registers that make a varying (from the MTE state) */
typedef struct {
    uint8_t slot;
    uint8_t reg;            /* first output register */
    uint8_t components;     /* missing ones are 0, 0, 0, 1 */
    UsseFormat format;
} UsseVarying;

/*
 * Fragment: what the PDS program puts into primary attributes before the code
 * starts: an iterated varying, or a texture sampled at one.
 *
 * In the captures an iterator word has the format in bits 29:28 (0 F32, but U8
 * for the colours; 1 C10; 2 F16), the slot in 15:12 (15: none), and in 3:0 the
 * slot of the texture coordinate (15: none). Of these only C10, F16 and the U8
 * colour are captured; F32 is from Vita3K. Slot 13 is the pixel's position
 * (captured with two F32; the meaning is from Vita3K). The iterated value comes first, then
 * the texel. The PDS program's DOUTI word (0x7040c..) has their registers minus
 * one in bits 5:4 and 7:6; its DOUTT word (0x70410..) says in bits 5:4 whether
 * the texel is as in the texture (0) or F16x4 (2).
 */
typedef struct {
    uint8_t slot;           /* the varying, or the texture coordinate */
    uint8_t reg;            /* first primary attribute written */
    uint8_t components;
    UsseFormat format;      /* as written to the register */
    bool projected;         /* divide by w first */
    bool cube;              /* a cube: three coordinates, not divided */
    bool linear;            /* not corrected for perspective */
    bool flat;
    bool position;          /* the pixel's place in the target, x and y of its
                             * centre, instead of a varying; no slot */
    bool sampled;           /* the value is that of texture "unit" */
    uint8_t unit;           /* set 1, binding "unit" */
} UsseInput;

/* How the fragment program reads and writes the pixel. Set 2, binding 0. */
typedef enum {
    /* colour attachment of R32_UINT, location 0; reading it is an error */
    USSE_PIXEL_WRITE_ONLY,
    /* the same, and read as a usubpassInput (input attachment index 0) */
    USSE_PIXEL_INPUT_ATTACHMENT,
    /* a storage image r32ui, read and written under
     * VK_EXT_fragment_shader_interlock (pixel, ordered); no colour output */
    USSE_PIXEL_INTERLOCK,
} UssePixel;

typedef struct {
    UsseStage stage;
    uint32_t address;       /* of the first instruction */
    uint32_t code_base;     /* 0xf9000000 fragment, 0xfe000000 vertex: phases
                             * are given relative to it */
    UsseRead read;
    void *opaque;

    /* vertex: words per vertex in binding 1; its attributes are PA 0... */
    unsigned primary_words;
    unsigned varyings;
    UsseVarying varying[USSE_MAX_VARYINGS];

    /* fragment */
    unsigned inputs;
    UsseInput input[USSE_MAX_INPUTS];
    UssePixel pixel;
    /*
     * Fragment modules ask for early depth and stencil tests, since a store to
     * the pixel happens even if a later test fails. But then a fragment that
     * the program discards has already written depth and stencil. This leaves
     * the tests to the end: right only for draws whose tests always pass.
     */
    bool late_tests;
    /* Bits of the pixel that stay as they are: a colour mask. With
     * USSE_PIXEL_INTERLOCK only; the interpreter does not look at it. */
    uint32_t keep;
    /*
     * The most blocks of a program with loops that one vertex or pixel may run;
     * 0 is USSE_TURNS. Beyond it the module gives up: it stores 1 to the status
     * word, and a pixel stays as it was. The interpreter always has USSE_TURNS.
     */
    unsigned turns;
} UsseConfig;

/*
 * The fixed interface of a module, entry point "main":
 *
 * set 0 binding 0  readonly buffer { uint sa[]; }  vertex: secondary attributes
 * set 0 binding 1  readonly buffer { uint pa[]; }  vertex: vertex i has its
 *                  words at i * primary_words, i = gl_VertexIndex
 * set 0 binding 2  readonly buffer { uint sa[]; }  fragment: its secondary
 *                  attributes, which are others than the vertex program's
 *                  (both: up to the last register in UsseReflection.secondary)
 * set 0 binding 3  buffer { uint status; }  only if UsseReflection.loops: set
 *                  to 1 if a vertex or pixel had too many turns. Needs
 *                  vertexPipelineStoresAndAtomics, fragmentStoresAndAtomics.
 * set 1 binding u  sampler2D of unit u, see UsseTexture; samplerCube if it is
 *                  that of an input with "cube"
 * set 2 binding 0  the pixel, see UssePixel
 * push constants   vertex: { vec4 scale; vec4 offset; }
 *
 * gl_Position = vec4(o0.xyz * scale.xyz + offset.xyz * o0.w, o0.w), o0 being
 * the position that the program emits. The renderer uses this for the viewport
 * and for programs that emit pixels instead of clip coordinates.
 */
#define USSE_SET_REGISTERS  0
#define USSE_BINDING_VERTEX_SECONDARY   0
#define USSE_BINDING_VERTEX_PRIMARY     1
#define USSE_BINDING_FRAGMENT_SECONDARY 2
#define USSE_BINDING_STATUS             3
#define USSE_SET_TEXTURES   1
#define USSE_SET_PIXEL      2

/* A texture that the code itself samples: where its state words are */
typedef struct {
    uint8_t unit;
    UsseBank bank;          /* USSE_SECONDARY_ATTR or USSE_PRIMARY */
    uint16_t reg;           /* first of four registers */
    bool raw;               /* the code takes texels "as in the texture" and
                             * gets U8x4: the caller has to refuse textures of
                             * other than unsigned channels of up to 8 bits */
} UsseTexture;

/*
 * Bits of an instruction that are set and whose effect, if any, is not known.
 * Not among them are those that Vita3K names as hints for the scheduler and
 * that most instructions of the captures have ("skipinv", "nosched").
 */
typedef struct {
    const char *format;
    uint32_t address;       /* of the first instruction that has any */
    uint64_t code;          /* the same instruction */
    uint64_t bits;          /* from all instructions of the format */
} UsseNote;
#define USSE_MAX_NOTES      24

typedef struct {
    /* bit n of word n / 64: register is read before the program writes it */
    uint64_t primary[2];
    uint64_t primary_unsure[2];     /* of them, those that it also writes: with
                                     * branches the order is not known */
    uint64_t secondary[USSE_MAX_SECONDARY / 64];
    bool secondary_indexed; /* reads others too, by an index register */
    uint64_t output[2];     /* register is written */
    unsigned temps;         /* number of temporaries used */
    bool reads_pixel;       /* output 0 is read before it is written */
    bool discards;
    bool writes_depth;
    unsigned textures;
    UsseTexture texture[USSE_MAX_TEXTURES];
    unsigned length;        /* instructions decoded */
    unsigned instructions;  /* the same with their repeats: the most that run
                             * if nothing runs twice */
    bool loops;             /* may run some of them again: see turns */
    unsigned notes;         /* one for each format */
    UsseNote note[USSE_MAX_NOTES];
} UsseReflection;

typedef struct {
    uint32_t address;       /* of the instruction */
    uint64_t code;          /* its two words, the second one in the top half */
    char reason[160];       /* empty: no memory, nothing wrong with the code */
    bool unmapped;          /* code could not be read: says nothing about the
                             * program, which may be there the next time */
} UsseError;

/*
 * Translate a vertex or fragment program. True: *words (from malloc) holds
 * *count SPIR-V words. False: *error says which instruction and why; nothing
 * unknown is ever skipped. "reflection" may be NULL.
 */
bool usse_translate(const UsseConfig *config, uint32_t **words, size_t *count,
                    UsseReflection *reflection, UsseError *error);

/*
 * Before the first draw with new constants the chip runs a "secondary" program
 * on the secondary attributes that the PDS program has loaded (it computes
 * products of matrices, packs colours). Run it on "sa", in place.
 *
 * "steps" is a budget for as many calls as the caller likes: every instruction
 * decoded or run takes one from it. At 0 the call fails. NULL: no budget; a call
 * is then bounded by USSE_MAX_CODE and USSE_TURNS only.
 */
bool usse_run_secondary(uint32_t address, uint32_t code_base, UsseRead read,
                        void *opaque, uint32_t *sa, unsigned words,
                        unsigned *steps, UsseError *error);

/*
 * Run a vertex program for one vertex, for its output registers. It fails for
 * the programs that usse_translate refuses.
 */
bool usse_run_vertex(uint32_t address, uint32_t code_base, UsseRead read,
                     void *opaque, const uint32_t *pa, unsigned pa_words,
                     uint32_t *sa, unsigned sa_words, unsigned *steps,
                     uint32_t out[USSE_MAX_REGS], UsseError *error);

/*
 * What a pixel event program tells the pixel back end: six words (format,
 * address, stride, one not known, first and last pixel) and flags.
 */
typedef struct {
    uint32_t word[6];
    uint32_t flags;
} UssePixelEvent;
bool usse_run_pixel_event(uint32_t address, uint32_t code_base, UsseRead read,
                          void *opaque, UssePixelEvent *event,
                          UsseError *error);

#endif
