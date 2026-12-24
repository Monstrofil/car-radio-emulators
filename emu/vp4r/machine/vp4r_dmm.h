/*
 * TI DRA74x DMM/TILER: PAT refill engine and the TILER page-mode view.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_DMM_H
#define HW_ARM_VP4R_DMM_H

#include "hw/sysbus.h"

#define TYPE_VP4R_DMM "vp4r-dmm"

/* MMIO regions of the device */
#define VP4R_DMM_MMIO_REGS      0
#define VP4R_DMM_MMIO_PAGE_VIEW 1

#define VP4R_DMM_REGS_BASE      0x4e000000
#define VP4R_TILER_PAGE_BASE    0x78000000
#define VP4R_TILER_PAGE_SIZE    0x08000000

#endif
