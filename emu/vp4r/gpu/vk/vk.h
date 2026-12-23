/*
 * What the renderer needs of Vulkan: one device, textures, and scenes that are
 * drawn offscreen into an image of raw 32-bit pixels.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_VK_H
#define SGX_VK_H

#include "sgx_gpu.h"
#include "texture.h"

typedef struct Vk Vk;
typedef struct Canvas Canvas;           /* a scene being drawn */
typedef struct GpuTexture GpuTexture;
typedef struct GpuModule GpuModule;     /* a shader */

typedef struct {
    void *opaque;
    void (*log)(void *opaque, SgxLogLevel level, const char *text);
} VkLog;

Vk *vk_new(SgxDevice device, bool validation, const char *cache_file,
           const VkLog *log);
void vk_free(Vk *vk);
const char *vk_name(const Vk *vk);
/* The device was lost, or its memory is used up: only vk_free() is left. */
bool vk_lost(const Vk *vk);

/*
 * A module as ../usse/usse.h describes it, with the fragment stage's secondary
 * attributes in binding 2 of set 0. "words" NULL: the vertex shader for
 * transfers and backgrounds.
 */
GpuModule *vk_module(Vk *vk, const uint32_t *words, size_t count);
void vk_module_free(Vk *vk, GpuModule *m);

/*
 * A texture whose texels are to be written to *texels (host_size bytes) before
 * the next call of any function here. No scene that is open may be using a
 * texture when it is freed.
 */
GpuTexture *vk_texture(Vk *vk, const TexturePlan *plan, uint8_t **texels);
void vk_texture_free(Vk *vk, GpuTexture *t);

typedef struct {
    uint8_t wrap_s, wrap_t;             /* as in Texture */
    bool min_linear, mag_linear, mip_linear;
} SamplerKey;

/* Pixels are undefined at first, depth is "depth" and the stencil 0. */
Canvas *vk_canvas(Vk *vk, unsigned width, unsigned height, float depth);
/*
 * Draw what is recorded and give the contents, for vk_canvas_load(): pixels,
 * depths as floats, and stencils, all rows without gaps. The canvas is gone.
 */
#define CANVAS_BYTES        9           /* per pixel */
bool vk_canvas_save(Vk *vk, Canvas *c, uint8_t *contents);
Canvas *vk_canvas_load(Vk *vk, unsigned width, unsigned height,
                       const uint8_t *contents);
void vk_canvas_drop(Vk *vk, Canvas *c);

/* Memory that a draw reads. words NULL: there is none left. */
typedef struct {
    uint32_t handle;
    uint32_t *words;
} Data;
Data vk_data(Vk *vk, Canvas *c, size_t words);

typedef struct {
    uint8_t function;           /* never, less, equal, less or equal, greater,
                                 * not equal, greater or equal, always */
    uint8_t fail, depth_fail, pass;     /* keep, zero, replace, incr, decr,
                                         * invert, incr_wrap, decr_wrap */
    uint8_t compare, write, reference;
} StencilFace;

typedef struct { int left, top, right, bottom; } Rectangle;

typedef struct {
    GpuModule *vertex, *fragment;       /* fragment NULL: depth, stencil only */
    Primitive primitive;
    /* handles of Data */
    uint32_t vertex_secondary, primary, fragment_secondary, indices;
    unsigned index_count;               /* 32 bits each */
    float scale[4], offset[4];
    unsigned textures;
    GpuTexture *texture[USSE_MAX_TEXTURES];
    SamplerKey sampler[USSE_MAX_TEXTURES];
    /* where pixels may change: rectangles that do not overlap */
    unsigned rectangles;
    const Rectangle *rectangle;
    unsigned cull;              /* 0 none, 1 clockwise on the screen, 2 the
                                 * other ones */
    uint8_t depth_function;     /* as in StencilFace */
    bool depth_write;
    bool stencil;
    StencilFace clockwise, counter;
    float bias_constant, bias_slope, line_width;
} DrawCall;
bool vk_draw(Vk *vk, Canvas *c, const DrawCall *d);

/*
 * End a scene: draw what is recorded and wait for it. The rows of "area" are at
 * the pointer returned, one after the other, until the next call. NULL: failed.
 * The canvas is gone in both cases.
 */
const uint32_t *vk_canvas_finish(Vk *vk, Canvas *c, Rectangle area);

unsigned vk_pipelines(const Vk *vk);

#endif
