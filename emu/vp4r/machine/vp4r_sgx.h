/*
 * PowerVR SGX544 as the VP4R graphics driver sees it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_SGX_H
#define HW_ARM_VP4R_SGX_H

#include "hw/sysbus.h"
#include "gpu/vk/worker.h"

#define TYPE_VP4R_SGX     "vp4r-sgx"
#define VP4R_SGX_BASE     0x56000000
#define VP4R_SGX_SPI      21            /* MPU line screen attaches: 53 */

/*
 * Physical address of a device virtual address in the page directory pd. Needs
 * no lock of QEMU's.
 */
bool vp4r_sgx_translate(uint32_t pd, uint32_t va, uint32_t *pa);

/*
 * The renderer that runs the guest's shaders with Vulkan, see gpu/vk/worker.h.
 * When a command is over, guest memory is as it leaves it, and "done" is
 * scheduled. NULL: there is no Vulkan; it says so.
 */
typedef struct Vp4rSgxGpu Vp4rSgxGpu;
Vp4rSgxGpu *vp4r_sgx_gpu_open(QEMUBH *done);
/* "pd": the client's page directory */
void vp4r_sgx_gpu_start(Vp4rSgxGpu *g, uint32_t pd, const SgxWork *work);
/* for everything else */
SgxWorker *vp4r_sgx_gpu_worker(Vp4rSgxGpu *g);

#endif
