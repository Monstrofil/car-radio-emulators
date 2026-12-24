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
#define TYPE_SYNC3_TOUCH "sync3-touch"
#define TYPE_SYNC3_VMCU   "chardev-sync3-vmcu"
#define TYPE_SYNC3_BLUETOOTH "chardev-sync3-bluetooth"
#define TYPE_SYNC3_WLAN   "sync3-wlan"
#define TYPE_OMAP5_MCBSP  "omap5-mcbsp"
#define TYPE_SYNC3_CODEC  "sync3-codec"
#define TYPE_SYNC3_APPLEIC "sync3-appleic"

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

/* An SDIO card, which QEMU's SD bus does not know. */
typedef struct Omap5SdioOps {
    /* length of the response; 0: none */
    size_t (*command)(void *opaque, uint8_t cmd, uint32_t arg,
                      uint8_t *response);
    void (*read)(void *opaque, uint8_t *buf, size_t len);
    void (*write)(void *opaque, const uint8_t *buf, size_t len);
} Omap5SdioOps;

void omap5_mmchs_set_sdio(DeviceState *mmchs, const Omap5SdioOps *ops,
                          void *opaque);
void sync3_wlan_attach(DeviceState *dev, DeviceState *mmchs);

/* The USB host port */
void sync3_usb_create(MemoryRegion *memory, hwaddr base, qemu_irq irq);

/* A serial port whose clock pins are driven by another one. */
void omap5_mcbsp_set_clock(DeviceState *mcbsp, DeviceState *clock);

#endif
