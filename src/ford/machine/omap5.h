/*
 * TI OMAP5432 device models for the Ford SYNC 3 machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_SYNC3_OMAP5_H
#define HW_ARM_SYNC3_OMAP5_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_OMAP5_REGS   "omap5-regs"
#define TYPE_OMAP5_UART   "omap5-uart"
#define TYPE_OMAP5_GPIO   "omap5-gpio"
#define TYPE_OMAP5_I2C    "omap5-i2c"
#define TYPE_OMAP5_TIMER  "omap5-timer"
#define TYPE_OMAP5_MMCHS  "omap5-mmchs"
#define TYPE_OMAP5_SDMA   "omap5-sdma"
#define TYPE_PALMAS       "sync3-palmas"

#define OMAP5_REGS_BASE   0x40000000u
#define OMAP5_REGS_SIZE   0x20000000u

/* Value that a register of the register file has after reset. */
void omap5_regs_preset(DeviceState *dev, uint32_t addr, uint32_t value);

/* The PRM voltage controller writes PMIC registers over its own I2C bus. */
void omap5_regs_set_pmic(DeviceState *dev, DeviceState *pmic);
void palmas_dvs_write(DeviceState *dev, uint8_t reg, uint8_t value);

#endif
