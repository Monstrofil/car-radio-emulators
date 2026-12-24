/*
 * TI DRA74x image processing unit: two Cortex-M4 cores that run a program of
 * the firmware.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_IPU_H
#define HW_ARM_DRA7_IPU_H

#define TYPE_DRA7_IPU "dra7.ipu"
#define DRA7_IPU_CORES 2

/*
 * MMIO region 0 is the whole subsystem as the other CPUs see it. The sysbus
 * interrupt is the one of its L2 MMU. Named GPIO inputs: the reset bits of
 * RM_IPUx_RSTCTRL (core 0, core 1, the rest; 1 holds it in reset) and the
 * interrupts by exception number.
 */
#define DRA7_IPU2_BASE 0x55000000
#define DRA7_IPU_RESET "reset"
#define DRA7_IPU_RESETS 3
#define DRA7_IPU_IRQ "irq"
#define DRA7_IPU_IRQS 80

#endif
