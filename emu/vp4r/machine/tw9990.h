/*
 * TW9990 video decoder for the rear view camera: see tw9990.c.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TW9990_H
#define HW_ARM_TW9990_H

#include "hw/i2c/i2c.h"

/* The GPIO input is the reset pin, active low. */
DeviceState *tw9990_create(I2CBus *bus, uint8_t address);

#endif
