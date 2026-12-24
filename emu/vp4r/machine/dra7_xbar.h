/*
 * TI DRA74x interrupt crossbar.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_XBAR_H
#define HW_ARM_DRA7_XBAR_H

#define TYPE_DRA7_XBAR "dra7.crossbar"

#define DRA7_XBAR_INPUTS 420            /* unnamed GPIO inputs */
/* Named GPIO outputs: shared interrupts of the GIC, exceptions of IPU2 */
#define DRA7_XBAR_MPU "mpu"
#define DRA7_XBAR_MPU_LINES 160
#define DRA7_XBAR_IPU2 "ipu2"
#define DRA7_XBAR_IPU2_LINES 80

/* sysbus MMIO regions and where they belong */
#define DRA7_XBAR_IPU2_BASE 0x4a002854
#define DRA7_XBAR_MPU_BASE  0x4a002a48

#endif
