/*
 * A virtual PowerVR SGX544: takes the renders and transfers that the guest's
 * driver kicks, and draws them with Vulkan on the host. The guest's own shader
 * programs run, translated by ../usse. Vulkan itself is in another process,
 * which is killed when it hangs and started again.
 *
 * Plain C11 without a dependency on QEMU. One thread at a time.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_GPU_H
#define SGX_GPU_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../usse/usse.h"

typedef struct SgxGpu SgxGpu;

typedef enum {
    SGX_INFO,       /* once, at the start: device chosen */
    SGX_UNKNOWN,    /* state that is not understood, with its words */
    SGX_GUEST,      /* the guest gave something impossible, or unmapped */
    SGX_HOST,       /* Vulkan failed */
} SgxLogLevel;

/*
 * The world outside. Addresses are the client's device virtual addresses; an
 * access may cross pages. False: some of it is not mapped, nothing else is
 * promised about the buffer then.
 */
typedef struct {
    void *opaque;
    bool (*read)(void *opaque, uint32_t va, void *buf, size_t len);
    bool (*write)(void *opaque, uint32_t va, const void *buf, size_t len);
    void (*log)(void *opaque, SgxLogLevel level, const char *text);
} SgxHost;

/* The compiler of ../usse; tests put their own in its place. */
typedef struct {
    void *opaque;
    bool (*translate)(void *opaque, const UsseConfig *config, uint32_t **words,
                      size_t *count, UsseReflection *reflection,
                      UsseError *error);
    bool (*run_secondary)(void *opaque, uint32_t address, uint32_t code_base,
                          UsseRead read, void *read_opaque, uint32_t *sa,
                          unsigned words, unsigned *steps, UsseError *error);
    /* one vertex: "out" gets the output registers */
    bool (*run_vertex)(void *opaque, uint32_t address, uint32_t code_base,
                       UsseRead read, void *read_opaque, uint32_t *pa,
                       unsigned pa_words, uint32_t *sa, unsigned sa_words,
                       unsigned *steps, uint32_t *out, UsseError *error);
} SgxCompiler;

typedef enum {
    SGX_DEVICE_CPU,         /* lavapipe; what options without a device get */
    SGX_DEVICE_GPU,         /* others may be working on it: only if asked for */
} SgxDevice;

typedef struct {
    SgxDevice device;
    bool validation;            /* the Khronos layer, if it is installed */
    const char *cache_file;     /* pipeline cache; NULL: none */
    const SgxCompiler *compiler;        /* NULL: ../usse */
    size_t memory;              /* most device memory; 0: 400 MiB */
    size_t texture_memory;      /* of this for textures; 0: 192 MiB */
    const char *server;         /* the program "sgx-vulkan"; NULL: beside the
                                 * one that runs */
    /* set by another thread: be done soon, whatever is left out; or NULL */
    const atomic_bool *cancel;
} SgxOptions;

/* NULL: no usable device; the log says why. */
SgxGpu *sgx_gpu_new(const SgxHost *host, const SgxOptions *options);
void sgx_gpu_free(SgxGpu *gpu);
const char *sgx_gpu_name(const SgxGpu *gpu);

#define SGX_CODE_BASES      16      /* EUR_CR_USE_CODE_BASE_n */
/* The conversion of YUV texels: 3D registers + 0xb8 to 0xc4, 0xd8, 0xe0 */
#define SGX_YUV_WORDS       6

/* A render kick (SGXMKIF_CMDTA). */
typedef struct {
    uint32_t scene;             /* what its kicks have in common: the address
                                 * of the block of 3D registers */
    uint32_t context;           /* the hardware render context, for
                                 * sgx_gpu_drop() */
    bool first, last;           /* flags bits 0 and 1 */
    uint32_t vdm;               /* control stream */
    uint32_t pixel_event;       /* PDS data of the pixel event */
    uint32_t background[3];     /* PDS words of the background object: command
                                 * words 2 to 4 */
    float background_depth;     /* 3D registers + 0x68 */
    uint32_t yuv[SGX_YUV_WORDS];
    uint32_t code_base[SGX_CODE_BASES];         /* the registers */
} SgxRender;

/* A transfer queue command (SGXMKIF_TRANSFERCMD). */
typedef struct {
    uint32_t flags;             /* word 0; the lower half is where in the
                                 * window its control stream is, over 16 */
    uint32_t stream_window;     /* word 6 */
    uint32_t pixel_event;       /* word 9 */
    uint32_t first_tile, last_tile;     /* words 12 and 13: x << 16 | y, both
                                 * included, tiles of 32 pixels */
    uint32_t code_base[SGX_CODE_BASES];
} SgxTransfer;

/*
 * When these return, guest memory that the command reads is no longer needed,
 * and that it writes has been written: the last kick of a scene writes the
 * target, earlier ones nothing. So the guest may be told of the completion.
 * False: something was left out or failed; the log says what.
 */
bool sgx_gpu_render(SgxGpu *gpu, const SgxRender *render);
bool sgx_gpu_transfer(SgxGpu *gpu, const SgxTransfer *transfer);

/* The guest was reset: forget scenes, keep caches. */
void sgx_gpu_reset(SgxGpu *gpu);
/* The guest frees something: scenes of this number or context will not go on. */
void sgx_gpu_drop(SgxGpu *gpu, uint32_t address);

/*
 * For snapshots: what the scenes under way hand on from kick to kick, their
 * pixels too. The scenes go on after both. Saving returns a block to free()
 * and its size, 0 with NULL if it failed; loading replaces what is there, and
 * returns false if the block is not one of this build's.
 */
void *sgx_gpu_save(SgxGpu *gpu, size_t *size);
bool sgx_gpu_load(SgxGpu *gpu, const void *data, size_t size);

typedef struct {
    unsigned renders, transfers, draws, skipped;    /* skipped: draws left out */
    unsigned pipelines;         /* there are */
    unsigned programs, textures;        /* made */
    unsigned programs_kept;
    size_t texture_bytes;       /* kept */
    unsigned losses;            /* of the device, since it last went well */
    uint64_t bytes_uploaded, bytes_written;
    double seconds_front, seconds_gpu, seconds_write;
    double longest_submission;  /* to the device, seconds */
} SgxStats;
void sgx_gpu_stats(const SgxGpu *gpu, SgxStats *stats);

#endif
