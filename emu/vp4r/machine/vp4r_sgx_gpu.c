/*
 * The SGX544's drawing on the host: opens the renderer of gpu/vk, whose thread
 * lets the main loop and with it the guest's devices go on, and gives it the
 * guest's memory. See docs/gpu-renderer.md.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "exec/address-spaces.h"
#include "system/system.h"
#include "vp4r_sgx.h"

struct Vp4rSgxGpu {
    SgxWorker *worker;
    QEMUBH *done;               /* scheduled when a command is over */
    uint32_t pd;                /* the client's; changed between commands */
};

/*
 * Only RAM: a device's registers would need the main loop's lock, and who has
 * that may be waiting for this thread.
 */
static const MemTxAttrs ram_only = { .memory = 1 };

static bool read_word(uint32_t address, uint32_t *value)
{
    if (address_space_read(&address_space_memory, address, ram_only, value,
                           4) != MEMTX_OK) {
        return false;
    }
    *value = le32_to_cpu(*value);
    return true;
}

bool vp4r_sgx_translate(uint32_t pd, uint32_t va, uint32_t *pa)
{
    uint32_t pde, pte;

    if (!read_word(pd + (va >> 22) * 4, &pde) || !(pde & 1) ||
        !read_word((pde & ~0xfffu) + ((va >> 12) & 1023) * 4, &pte) ||
        !(pte & 1)) {
        return false;
    }
    *pa = (pte & ~0xfffu) | (va & 0xfff);
    return true;
}

static bool gpu_access(void *opaque, uint32_t va, uint8_t *buf, size_t len,
                       bool write)
{
    Vp4rSgxGpu *g = opaque;

    while (len) {
        size_t n = MIN(len, 4096 - (va & 0xfff));
        uint32_t pa;

        if (!vp4r_sgx_translate(g->pd, va, &pa) ||
            address_space_rw(&address_space_memory, pa, ram_only, buf, n,
                             write) != MEMTX_OK) {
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

static void thread_begins(void *opaque)
{
    rcu_register_thread();
}

static void thread_ends(void *opaque)
{
    rcu_unregister_thread();
}

static void command_done(void *opaque)
{
    Vp4rSgxGpu *g = opaque;

    qemu_bh_schedule(g->done);
}

void vp4r_sgx_gpu_start(Vp4rSgxGpu *g, uint32_t pd, const SgxWork *work)
{
    g->pd = pd;
    sgx_worker_start(g->worker, work);
}

SgxWorker *vp4r_sgx_gpu_worker(Vp4rSgxGpu *g)
{
    return g->worker;
}

static Vp4rSgxGpu *opened;

/* Compiled pipelines are kept for the next run, in VP4R_GPU_CACHE */
static void gpu_exit(Notifier *n, void *data)
{
    sgx_worker_free(opened->worker);
    opened->worker = NULL;
}

Vp4rSgxGpu *vp4r_sgx_gpu_open(QEMUBH *done)
{
    static Notifier notifier = { .notify = gpu_exit };
    const char *wanted = getenv("VP4R_GPU");
    Vp4rSgxGpu *g = g_new0(Vp4rSgxGpu, 1);
    SgxHost host = {
        .opaque = g, .read = gpu_read, .write = gpu_write, .log = gpu_log,
    };
    SgxWorkerHooks hooks = {
        .opaque = g, .begin = thread_begins, .done = command_done,
        .end = thread_ends,
    };
    SgxOptions options = {
        /*
         * "auto" is to be a GPU if there is one. Until the limits on what the
         * guest's programs can do to it have been reviewed it is the CPU.
         */
        .device = SGX_DEVICE_CPU,
        .validation = getenv("VP4R_GPU_VALIDATION") != NULL,
        .server = getenv("VP4R_GPU_SERVER"),
        .cache_file = getenv("VP4R_GPU_CACHE"),
    };

    if (!wanted || !*wanted || !strcmp(wanted, "auto")) {
        /* as above */
    } else if (!strcmp(wanted, "gpu")) {
        options.device = SGX_DEVICE_GPU;
    } else if (!strcmp(wanted, "cpu")) {
        options.device = SGX_DEVICE_CPU;
    } else {
        error_report("VP4R_GPU is \"%s\", not auto, gpu or cpu", wanted);
        exit(1);
    }
    g->done = done;
    g->worker = sgx_worker_new(&host, &options, &hooks);
    if (!g->worker) {
        warn_report("sgx: NOTHING WILL BE DRAWN, the screen stays black: no "
                    "usable Vulkan device%s, see above. Install Mesa's Vulkan "
                    "drivers (with lavapipe, which draws on the CPU): "
                    "docs/gpu-renderer.md",
                    options.device == SGX_DEVICE_GPU ? " that is a GPU" : "");
        g_free(g);
        return NULL;
    }
    opened = g;
    qemu_add_exit_notifier(&notifier);
    return g;
}
