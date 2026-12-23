/*
 * TI OMAP3730 as used on the Harman CMC board (Uconnect VP4). Shared declarations.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef OMAP3_CMC_H
#define OMAP3_CMC_H

#include "hw/sysbus.h"
#include "hw/irq.h"
#include "qom/object.h"

#define OMAP3_SYS_CLK   26000000
#define OMAP3_32K_CLK   32768
#define OMAP3_NUM_IRQ   96
#define OMAP3_NUM_DREQ  96      /* request number = value in the CCR sync field */

#define TYPE_OMAP3_INTC   "omap3-intc"
#define TYPE_OMAP3_TIMER  "omap3-gptimer"
#define TYPE_OMAP3_UART   "omap3-uart"
#define TYPE_OMAP3_PRCM   "omap3-prcm"
#define TYPE_OMAP3_GPIO   "omap3-gpio"
#define TYPE_OMAP3_I2C    "omap3-i2c"
#define TYPE_OMAP3_SDMA   "omap3-sdma"
#define TYPE_OMAP3_GPMC   "omap3-gpmc"
#define TYPE_OMAP3_HSMMC  "omap3-hsmmc"
#define TYPE_OMAP3_MCSPI  "omap3-mcspi"
#define TYPE_OMAP3_DSS    "omap3-dss"
#define TYPE_OMAP3_STUB   "omap3-stub"
#define TYPE_OMAP3_USB    "omap3-usb"
#define TYPE_OMAP3_SGX    "omap3-sgx"
#define TYPE_OMAP3_MCBSP  "omap3-mcbsp"

/* I2C chip that only stores registers (8-bit address) */
#define TYPE_CMC_I2C_REGS "cmc-i2c-regs"

/* Silicon Labs AM/FM tuner */
#define TYPE_SI476X "si476x"

/* V850 companion controller on SPI3 */
#define TYPE_CMC_IOC "cmc-ioc"

/* Clock of a general purpose timer, from the PRCM clock selectors. */
uint32_t omap3_prcm_timer_clk(DeviceState *prcm, int timer);

#endif
