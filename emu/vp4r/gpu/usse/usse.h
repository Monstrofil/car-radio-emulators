/*
 * USSE: the shader code of the PowerVR SGX544, decoded, interpreted and
 * translated to SPIR-V. Plain C11, no dependency on QEMU or on Vulkan.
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
 * and x is byte 0 of the word in memory. This header never says "red": which
 * component is red is decided by the texture's and the target's format words,
 * which the program does not see. The renderer therefore must not swizzle by
 * guess: it gives texels in memory byte order (a view of R8G8B8A8_UNORM on the
 * bytes as they are, unless the texture word asks for something else) and
 * takes the colour output as the raw word that goes to memory.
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

#define USSE_MAX_REGS       128     /* of a bank */
#define USSE_MAX_VARYINGS   12
#define USSE_MAX_INPUTS     16
#define USSE_MAX_TEXTURES   16
#define USSE_MAX_CODE       4096    /* instructions */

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
 */
typedef struct {
    uint8_t slot;           /* the varying, or the texture coordinate */
    uint8_t reg;            /* first primary attribute written */
    uint8_t components;
    UsseFormat format;      /* as written to the register */
    bool projected;         /* divide by w first */
    bool flat;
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
} UsseConfig;

/*
 * The fixed interface of a module, entry point "main":
 *
 * set 0 binding 0  readonly buffer { uint sa[]; }  secondary attributes
 * set 0 binding 1  readonly buffer { uint pa[]; }  vertex: vertex i has its
 *                  words at i * primary_words, i = gl_VertexIndex
 * set 1 binding u  sampler2D of unit u, see UsseTexture
 * set 2 binding 0  the pixel, see UssePixel
 * push constants   vertex: { vec4 scale; vec4 offset; }
 *
 * gl_Position = vec4(o0.xyz * scale.xyz + offset.xyz * o0.w, o0.w), o0 being
 * the position that the program emits. The renderer uses this for the viewport
 * and for programs that emit pixels instead of clip coordinates.
 */
#define USSE_SET_REGISTERS  0
#define USSE_SET_TEXTURES   1
#define USSE_SET_PIXEL      2

/* A texture that the code itself samples: where its state words are */
typedef struct {
    uint8_t unit;
    UsseBank bank;          /* USSE_SECONDARY_ATTR or USSE_PRIMARY */
    uint8_t reg;            /* first of four registers */
} UsseTexture;

typedef struct {
    uint64_t primary[2];    /* bit n of word n / 64: register is read */
    uint64_t secondary[2];
    uint64_t output[2];     /* register is written */
    unsigned temps;         /* number of temporaries used */
    bool reads_pixel;       /* output 0 is read before it is written */
    bool discards;
    bool writes_depth;
    unsigned textures;
    UsseTexture texture[USSE_MAX_TEXTURES];
    unsigned length;        /* instructions decoded */
} UsseReflection;

typedef struct {
    uint32_t address;       /* of the instruction */
    uint64_t code;          /* its two words, the second one in the top half */
    char reason[160];
} UsseError;

/*
 * Translate a vertex or fragment program. True: *words (from malloc) holds
 * *count SPIR-V words. False: *error says which instruction and why; nothing
 * unknown is ever skipped. "reflection" may be NULL.
 */
bool usse_translate(const UsseConfig *config, uint32_t **words, size_t *count,
                    UsseReflection *reflection, UsseError *error);

#endif
