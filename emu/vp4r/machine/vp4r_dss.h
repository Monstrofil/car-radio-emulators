/*
 * TI DRA74x display controller (DISPC) scanout with a QEMU console.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_DSS_H
#define HW_ARM_VP4R_DSS_H

#include "hw/sysbus.h"

#define TYPE_VP4R_DISPC   "vp4r-dispc"
#define VP4R_DISPC_BASE   0x58001000
#define VP4R_DISPC_SPI    25            /* MPU line screen attaches: 57 */

#endif
