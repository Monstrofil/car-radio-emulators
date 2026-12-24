/*
 * What the renderer needs of Vulkan: one device, textures, and scenes that are
 * drawn offscreen into an image of raw 32-bit pixels.
 *
 * Two files have these functions. vk.c calls Vulkan and is only in the process
 * sgx-vulkan. client.c passes the calls on to that process, which it starts,
 * watches and if need be kills; it is what gpu.c is linked with.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_VK_H
#define SGX_VK_H

#include <stdatomic.h>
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

typedef struct {
    SgxDevice device;
    bool validation;
    size_t memory;              /* most device memory, bytes */
    const char *server;         /* client: the program; NULL: "sgx-vulkan"
                                 * beside the one that runs */
    /* pipeline cache of an earlier run, or NULL */
    const void *cache;
    size_t cache_size;
    const atomic_bool *cancel;  /* client: give up waiting when it is true */
    /* vk.c: something is over (false), or a pipeline is going to be compiled */
    void (*watch)(void *opaque, bool compiling);
    void *opaque;
} VkSettings;

Vk *vk_new(const VkSettings *settings, const VkLog *log);
void vk_free(Vk *vk);
const char *vk_name(const Vk *vk);
/* The device or its process is gone: only vk_free() is left. */
bool vk_lost(const Vk *vk);
/* client.c: because it took too long, rather than ending by itself */
bool vk_timed_out(const Vk *vk);
/* The pipeline cache, for a later run; to be freed. NULL: there is none. */
void *vk_cache(Vk *vk, size_t *size);

/*
 * A module as ../usse/usse.h describes it, with the fragment stage's secondary
 * attributes in binding 2 of set 0. "words" NULL: the vertex shader for
 * transfers and backgrounds.
 */
GpuModule *vk_module(Vk *vk, const uint32_t *words, size_t count);
void vk_module_free(Vk *vk, GpuModule *m);
/* client.c, after a loss: was the process compiling a pipeline with this
 * module? */
bool vk_module_blamed(const Vk *vk, const GpuModule *m);

/*
 * A texture whose texels are to be written to *texels (host_size bytes) before
 * the next call of any function here. No scene that is open may be using a
 * texture or module when it is freed.
 */
GpuTexture *vk_texture(Vk *vk, const TexturePlan *plan, uint8_t **texels);
void vk_texture_free(Vk *vk, GpuTexture *t);

typedef struct {
    uint8_t wrap_s, wrap_t;             /* as in Texture */
    bool min_linear, mag_linear, mip_linear;
} SamplerKey;

/*
 * What a canvas starts with. Pixels are 0, or the caller writes them to
 * *contents before the next call, all rows without gaps. Depth is "depth" and
 * the stencil 0, unless the contents are those that vk_canvas_save() gave.
 */
typedef enum { CANVAS_CLEAR, CANVAS_PIXELS, CANVAS_SAVED } CanvasInit;
#define CANVAS_BYTES        9           /* per pixel, of a saved one */
Canvas *vk_canvas(Vk *vk, unsigned width, unsigned height, float depth,
                  CanvasInit init, uint8_t **contents);
void vk_canvas_drop(Vk *vk, Canvas *c);

/* Memory that a draw reads. words NULL: there is none left. */
typedef struct {
    uint32_t handle;
    uint32_t *words;            /* to be filled before the next call */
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
    bool lines;                         /* a list of lines, not triangles */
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
    /* most instructions that a program can execute, per vertex and pixel */
    float vertex_work, pixel_work;
} DrawCall;
/* False: it is left out. A draw can also fail later, see CanvasResult. */
bool vk_draw(Vk *vk, Canvas *c, const DrawCall *d);

/* What went wrong since the last result */
typedef struct {
    unsigned left_out;          /* draws */
    bool no_memory;             /* some of them for lack of it */
    bool turns;                 /* a program was stopped in a loop */
    bool blank;                 /* the canvas's first draw is one of them */
    float longest;              /* seconds, of a single submission */
} CanvasResult;

/*
 * End a scene: draw what is recorded and wait for it. The rows of "area" are at
 * the pointer returned, one after the other, until the next call. NULL: failed.
 * The canvas is gone in both cases.
 */
const uint32_t *vk_canvas_finish(Vk *vk, Canvas *c, Rectangle area,
                                 CanvasResult *result);
/*
 * The same for the whole contents, as CANVAS_SAVED takes them: pixels, depths
 * as floats, and stencils.
 */
const uint8_t *vk_canvas_save(Vk *vk, Canvas *c, CanvasResult *result);

unsigned vk_pipelines(const Vk *vk);

#endif
