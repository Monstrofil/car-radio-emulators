/*
 * The renderer in a thread of its own, one command at a time. Everything that
 * touches it, its start and its end too, happens in that thread: the Vulkan
 * process ends with the thread that has started it.
 *
 * All functions are for one other thread, the machine's.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_WORKER_H
#define SGX_WORKER_H

#include "sgx_gpu.h"

typedef struct SgxWorker SgxWorker;

typedef struct {
    void *opaque;
    /* in the thread; each may be NULL */
    void (*begin)(void *opaque);        /* first of all */
    void (*done)(void *opaque);         /* a command is over */
    void (*end)(void *opaque);          /* last of all */
} SgxWorkerHooks;

typedef struct {
    bool transfer;
    union {
        SgxRender render;
        SgxTransfer copy;
    };
    /* results */
    bool complete;                      /* as sgx_gpu_render() returns it */
    unsigned draws, left_out;
    double started, seconds;            /* CLOCK_MONOTONIC */
} SgxWork;

/* NULL: no usable device; the log says why. "cancel" of the options is not
 * used. */
SgxWorker *sgx_worker_new(const SgxHost *host, const SgxOptions *options,
                          const SgxWorkerHooks *hooks);
/* What is still being done is given up after a second. Ends the Vulkan
 * process. */
void sgx_worker_free(SgxWorker *w);
const char *sgx_worker_name(const SgxWorker *w);

/* Only if it is not working. */
void sgx_worker_start(SgxWorker *w, const SgxWork *work);
bool sgx_worker_working(SgxWorker *w);
/* The last command, when it is over. "limit": seconds after which it is given
 * up, or 0. */
const SgxWork *sgx_worker_wait(SgxWorker *w, double limit);

/*
 * As the functions of sgx_gpu.h, after the command that is being done. Reset
 * gives that up after a second.
 */
void sgx_worker_reset(SgxWorker *w);
void sgx_worker_drop(SgxWorker *w, uint32_t scene);
void *sgx_worker_save(SgxWorker *w, size_t *size);
bool sgx_worker_load(SgxWorker *w, const void *data, size_t size);

#endif
