/*
 * The renderer behind the PowerVR SGX544.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_OMAP5_SGX_H
#define HW_ARM_OMAP5_SGX_H

#include "../sync3-gpu/vk/worker.h"

/*
 * Physical address of a device virtual address in the page directory pd. Needs
 * no lock of QEMU's.
 */
bool omap5_sgx_translate(uint32_t pd, uint32_t va, uint32_t *pa);

/*
 * The renderer that runs the guest's shaders, in a thread: see gpu/vk/worker.h.
 * When a command is over, guest memory is as it leaves it, and "done" is
 * scheduled.
 */
typedef struct Omap5SgxGpu Omap5SgxGpu;
Omap5SgxGpu *omap5_sgx_gpu_open(QEMUBH *done);
/* "pd": the client's page directory */
void omap5_sgx_gpu_start(Omap5SgxGpu *g, uint32_t pd, const SgxWork *work);
/* for everything else */
SgxWorker *omap5_sgx_gpu_worker(Omap5SgxGpu *g);

#endif
