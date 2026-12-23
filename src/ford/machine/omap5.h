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
#define TYPE_SYNC3_CPLD   "sync3-cpld"
#define TYPE_SYNC3_DISPLAY "sync3-display"
#define TYPE_SYNC3_VMCU   "chardev-sync3-vmcu"

#define OMAP5_REGS_BASE   0x40000000u
#define OMAP5_REGS_SIZE   0x20000000u

/* Value that a register of the register file has after reset. */
void omap5_regs_preset(DeviceState *dev, uint32_t addr, uint32_t value);

/* The PRM voltage controller writes PMIC registers over its own I2C bus. */
void omap5_regs_set_pmic(DeviceState *dev, DeviceState *pmic);
void palmas_dvs_write(DeviceState *dev, uint8_t reg, uint8_t value);

/* Memory regions: registers, page view (128 MiB), tiled views (384 MiB) */
#define TYPE_OMAP5_DMM    "omap5-dmm"
/* Display controller with a QEMU console */
#define TYPE_OMAP5_DISPC  "omap5-dispc"
#define TYPE_OMAP5_SGX    "omap5-sgx"

/* bits of a transfer command's first word, as seen in captures */
#define OMAP5_SGX_BLIT_SOURCES 0x06000000   /* a copy or a composite */

/* Physical address of a device virtual address in the page directory pd. */
bool omap5_sgx_translate(uint32_t pd, uint32_t va, uint32_t *pa);

/*
 * A transfer command and a render, in the client's directory. "event" is the
 * address of the pixel event's PDS data, "vdm" of the vertex data stream.
 */
void omap5_sgx_blit(uint32_t pd, uint32_t flags, uint32_t event);
void omap5_sgx_render(uint32_t pd, uint32_t vdm, uint32_t event);

#endif
