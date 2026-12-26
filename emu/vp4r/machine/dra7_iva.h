/*
 * TI DRA74x video accelerator (IVA-HD).
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_IVA_H
#define HW_ARM_DRA7_IVA_H

#define TYPE_DRA7_IVA "dra7.iva"
#define DRA7_IVA_CORES 2                /* ICONT1 and ICONT2 */

/*
 * MMIO region 0 is the configuration space, region 1 the shared memory SL2, as
 * the other CPUs see them. The sysbus interrupts are those of the mailbox for
 * its users 0 to 2. Named GPIO inputs: the reset bits of RM_IVA_RSTCTRL (ICONT1,
 * ICONT2, the rest; 1 holds it in reset).
 */
#define DRA7_IVA_BASE     0x5a000000
#define DRA7_IVA_SL2_BASE 0x5b000000
#define DRA7_IVA_RESET    "reset"
#define DRA7_IVA_RESETS   3
#define DRA7_IVA_IRQS     3

/* Both ICONTs wait for an interrupt, and nothing is being decoded */
bool dra7_iva_standby(DeviceState *dev);

#endif
