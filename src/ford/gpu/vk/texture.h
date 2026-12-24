/*
 * Textures: from the guest's layouts and formats to rows that Vulkan takes.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_TEXTURE_H
#define SGX_TEXTURE_H

#include "front.h"

/* What the host gets: components are in the order of the guest's memory */
typedef enum {
    HOST_R8, HOST_R8S, HOST_RG8, HOST_RG8S, HOST_RGBA8, HOST_RGBA8S,
    HOST_R16, HOST_R16S, HOST_R16F, HOST_RG16, HOST_RG16S, HOST_RG16F,
    HOST_RGBA16, HOST_RGBA16S, HOST_RGBA16F, HOST_R32F, HOST_RG32F,
    HOST_RGB10A2, HOST_RGB9E5, HOST_RG11B10F, HOST_FORMATS,
} HostFormat;

/* one channel of a sample: a component of the memory, or a constant */
enum { CH_0, CH_1, CH_C0, CH_C1, CH_C2, CH_C3 };

#define TEXTURE_MAX_LEVELS  13

typedef struct {
    HostFormat format;
    unsigned host_bytes;        /* per texel */
    uint8_t channel[4];         /* for r, g, b, a of the sample */
    unsigned levels;
    struct {
        unsigned width, height;
        size_t guest, host;     /* offsets */
        uint32_t stride;        /* guest: bytes per row, for rows and tiles */
    } level[TEXTURE_MAX_LEVELS];
    unsigned faces;             /* 6: a cube */
    size_t guest_size, host_size;       /* of all faces */
} TexturePlan;

/* False: the format is not supported; says so. */
bool texture_plan(Front *f, const Texture *t, TexturePlan *p);
/*
 * Does a texel "as in the texture" fit four unsigned bytes? That is how such
 * texels are given to programs; what the chip gives of wider or signed channels
 * is not known.
 */
bool texture_in_bytes(const uint32_t word[4]);
/* "guest" has guest_size bytes, "host" gets host_size bytes */
/* False: no memory */
bool texture_unpack(const Texture *t, const TexturePlan *p,
                    const uint8_t *guest, uint8_t *host);

/* index of a texel in a twiddled surface with sides that are powers of two */
uint32_t texture_twiddle(uint32_t x, uint32_t y, uint32_t width,
                         uint32_t height);
/* index in tiles of 32 x 32, "stride" being a multiple of 32 */
static inline uint32_t texture_tile(uint32_t x, uint32_t y, uint32_t stride)
{
    return (y & ~31u) * stride + (x & ~31u) * 32 + (y & 31) * 32 + (x & 31);
}

/*
 * A row of a finished target: "word" are the shader's outputs, x in the lowest
 * byte. The pixel back end puts them into the target's format and order.
 */
void target_pack_row(const Target *t, const uint32_t *word, uint8_t *out,
                     unsigned count);
/* The other way round; channels that the target does not have are 0, alpha 1 */
void target_unpack_row(const Target *t, const uint8_t *in, uint32_t *word,
                       unsigned count);

#endif
