/*
 * TI DRA74x peripherals as used by the VP4R firmware.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_DEVICES_H
#define HW_ARM_DRA7_DEVICES_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_DRA7_REGFILE "dra7-regfile"
#define TYPE_DRA7_UART    "dra7-uart"
#define TYPE_DRA7_GPIO    "dra7-gpio"
#define DRA7_GPIO_PINS    "pins"         /* its outputs, one per pin */
#define TYPE_DRA7_I2C     "dra7-i2c"
#define TYPE_DRA7_HSMMC   "dra7-hsmmc"
#define TYPE_DRA7_TIMER   "dra7-timer"

/* Preset the value a register of the regfile returns after reset. */
void dra7_regfile_preset(DeviceState *dev, hwaddr addr, uint32_t value);
/* Its GPIO outputs of this name: IPU2's bits in RM_IPU2_RSTCTRL */
#define DRA7_REGFILE_IPU2_RESET "ipu2-reset"
#define DRA7_REGFILE_IPU2_RESETS 3
/* The same for IVA, in RM_IVA_RSTCTRL */
#define DRA7_REGFILE_IVA_RESET "iva-reset"
#define DRA7_REGFILE_IVA_RESETS 3
/*
 * With an IVA the regfile's CM_IVA_x_CLKCTRL tell its state; "standby" says
 * whether it does nothing now.
 */
void dra7_regfile_set_iva(DeviceState *dev, bool (*standby)(DeviceState *iva),
                          DeviceState *iva);

#endif
