/*
 * The SGX544's drawing on the host's GPU: opens the renderer of gpu/vk and
 * gives it the guest's memory. See docs/graphics.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "exec/address-spaces.h"
#include "system/system.h"
#include "vp4r_sgx.h"

/* "opaque" is where the page directory of the command's client is kept */
static bool gpu_access(void *opaque, uint32_t va, uint8_t *buf, size_t len,
                       bool write)
{
    uint32_t pd = *(const uint32_t *)opaque;

    while (len) {
        size_t n = MIN(len, 4096 - (va & 0xfff));
        uint32_t pa;

        if (!vp4r_sgx_translate(pd, va, &pa) ||
            address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                             buf, n, write) != MEMTX_OK) {
            return false;
        }
        va += n;
        buf += n;
        len -= n;
    }
    return true;
}

static bool gpu_read(void *opaque, uint32_t va, void *buf, size_t len)
{
    return gpu_access(opaque, va, buf, len, false);
}

static bool gpu_write(void *opaque, uint32_t va, const void *buf, size_t len)
{
    return gpu_access(opaque, va, (uint8_t *)buf, len, true);
}

static void gpu_log(void *opaque, SgxLogLevel level, const char *text)
{
    switch (level) {
    case SGX_INFO:
        info_report("sgx: %s", text);
        break;
    case SGX_HOST:
        warn_report("sgx: %s", text);
        break;
    case SGX_UNKNOWN:
        qemu_log_mask(LOG_UNIMP, "sgx: not supported: %s\n", text);
        break;
    case SGX_GUEST:
        qemu_log_mask(LOG_GUEST_ERROR, "sgx: %s\n", text);
        break;
    }
}

static SgxGpu *opened;

/* Compiled pipelines are kept for the next run, in VP4R_GPU_CACHE */
static void gpu_exit(Notifier *n, void *data)
{
    sgx_gpu_free(opened);
    opened = NULL;
}

SgxGpu *vp4r_sgx_gpu_open(uint32_t *client_pd)
{
    const char *wanted = getenv("VP4R_GPU");
    SgxHost host = {
        .opaque = client_pd, .read = gpu_read, .write = gpu_write,
        .log = gpu_log,
    };
    SgxOptions options = {
        .device = SGX_DEVICE_AUTO,
        .validation = getenv("VP4R_GPU_VALIDATION") != NULL,
        .cache_file = getenv("VP4R_GPU_CACHE"),
    };
    SgxGpu *gpu;

    if (!wanted || !*wanted || !strcmp(wanted, "auto")) {
        /* a GPU, else the CPU */
    } else if (!strcmp(wanted, "gpu")) {
        options.device = SGX_DEVICE_GPU;
    } else if (!strcmp(wanted, "cpu")) {
        options.device = SGX_DEVICE_CPU;
    } else if (!strcmp(wanted, "old")) {
        info_report("sgx: VP4R_GPU=old: known shader programs are imitated, "
                    "others are not drawn");
        return NULL;
    } else {
        error_report("VP4R_GPU is \"%s\", not auto, gpu, cpu or old", wanted);
        exit(1);
    }
    gpu = sgx_gpu_new(&host, &options);
    if (gpu) {
        static Notifier notifier = { .notify = gpu_exit };

        opened = gpu;
        qemu_add_exit_notifier(&notifier);
    } else {
        warn_report("sgx: no Vulkan: known shader programs are imitated, others "
                    "are not drawn");
    }
    return gpu;
}
