/*
 * TI OMAP5432 device models for the Ford SYNC 3 machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_SYNC3_OMAP5_H
#define HW_ARM_SYNC3_OMAP5_H

#include "chardev/char.h"
#include "exec/address-spaces.h"
#include "hw/sysbus.h"
#include "qemu/bitops.h"
#include "qemu/error-report.h"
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

/*
 * For registers that software may access in parts: the word that a write of
 * "size" bytes at "offset" leaves, if "old" is what it does not touch (0 for a
 * register whose ones do something).
 */
static inline uint32_t omap5_merge(uint32_t old, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    return deposit32(old, (offset & 3) * 8, size * 8, value);
}

static inline uint32_t omap5_part(uint32_t word, hwaddr offset, unsigned size)
{
    return extract32(word, (offset & 3) * 8, size * 8);
}

/* No model's timer comes more often, whatever rate the guest sets. */
#define OMAP5_TIMER_MIN_NS 50000

/*
 * What the DMA masters of the SoC see: memory, also through the DMM's views, and
 * no registers. (What the interconnect of the real one lets each of them reach
 * is in its manual, which we do not have.)
 */
extern AddressSpace omap5_dma_space;
/*
 * The sDMA sees data registers besides, those that it moves data for, and the
 * registers of the DMM.
 */
void omap5_sdma_add_port(DeviceState *sdma, MemoryRegion *memory, hwaddr addr);
void omap5_sdma_add_window(DeviceState *sdma, MemoryRegion *memory, hwaddr addr,
                           uint64_t size);

/*
 * Said once, whatever is logged: the guest has met a limit that is ours and not
 * the chip's. (The README lists them.)
 */
#define OMAP5_LIMIT(...) \
    warn_report_once("limit of the model: " __VA_ARGS__)

#define OMAP5_REGS_BASE   0x40000000u
#define OMAP5_REGS_SIZE   0x20000000u

/* Value that a register of the register file has after reset. */
void omap5_regs_preset(DeviceState *dev, uint32_t addr, uint32_t value);

/*
 * Causes of a reset, as in PRM_RSTST and in what the boot ROM hands over. A
 * warm reset is one bit more there; here it resets the whole SoC all the same,
 * though the real one spares parts of the PRCM and the memory controller.
 */
#define OMAP5_RESET_COLD      0x1
#define OMAP5_RESET_WARM_SW   0x2

/* Ford: the SoC or the VMCU, which switches its supply, starts it again. */
void sync3_reboot(uint32_t cause);
/* What PRM_RSTCTRL does: the machine's way to such a reset */
void omap5_regs_set_reboot(DeviceState *dev, void (*reboot)(uint32_t cause));
/* After the reset: "bits" are the causes of this one. */
void omap5_regs_add_reset(DeviceState *dev, uint32_t bits);

/* These two are no devices: the machine resets them. */
void sync3_vmcu_reset(Chardev *chr, bool rebooted);
void sync3_bluetooth_reset(Chardev *chr);

/* The PRM voltage controller writes PMIC registers over its own I2C bus. */
void omap5_regs_set_pmic(DeviceState *dev, DeviceState *pmic);
void palmas_dvs_write(DeviceState *dev, uint8_t reg, uint8_t value);

/* Memory regions: registers, page view (128 MiB), tiled views (384 MiB) */
#define TYPE_OMAP5_DMM    "omap5-dmm"
#define OMAP5_DMM_BASE    0x4e000000
#define OMAP5_DMM_REGS_SIZE 0x800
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
void sync3_usb_create(MemoryRegion *memory, MemoryRegion *dma, hwaddr base,
                      qemu_irq irq);

/* A serial port whose clock pins are driven by another one. */
void omap5_mcbsp_set_clock(DeviceState *mcbsp, DeviceState *clock);

#endif
