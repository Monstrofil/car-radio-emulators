/*
 * The touch controller in the car's separate displays (DCSD).
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DCSD_TOUCH_H
#define HW_ARM_DCSD_TOUCH_H

#include "hw/i2c/i2c.h"

#define TYPE_DCSD_TOUCH "dcsd-touch"

/* The driver's touch_version */
#define DCSD_MOBIS  1                   /* 1024 x 768 */
#define DCSD_MELCO  2                   /* 800 x 1280 */

/* The controller at address 0x70 of the bus; irq is its line, active low. */
void dcsd_touch_create(I2CBus *bus, uint32_t version, qemu_irq irq);

#endif
