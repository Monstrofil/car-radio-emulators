/*
 * PowerVR SGX544 as the VP4R graphics driver sees it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_SGX_H
#define HW_ARM_VP4R_SGX_H

#include "hw/sysbus.h"

#define TYPE_VP4R_SGX     "vp4r-sgx"
#define VP4R_SGX_BASE     0x56000000
#define VP4R_SGX_SPI      21            /* MPU line screen attaches: 53 */

/* bits of a transfer command's first word, as seen in captures */
#define VP4R_SGX_BLIT_SOURCES 0x06000000    /* a copy or a composite */

/* Physical address of a device virtual address in the page directory pd. */
bool vp4r_sgx_translate(uint32_t pd, uint32_t va, uint32_t *pa);

/*
 * A transfer command and a render, in the client's directory. "event" is the
 * address of the pixel event's PDS data, "vdm" of the vertex data stream.
 */
void vp4r_sgx_blit(uint32_t pd, uint32_t flags, uint32_t event);
void vp4r_sgx_render(uint32_t pd, uint32_t vdm, uint32_t event);

#endif
