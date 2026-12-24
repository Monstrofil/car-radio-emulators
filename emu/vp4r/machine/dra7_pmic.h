/*
 * TPS659038 power controller of DRA74x boards.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_PMIC_H
#define HW_ARM_DRA7_PMIC_H

#include "hw/i2c/i2c.h"

#define TYPE_DRA7_PMIC "dra7-pmic"

void dra7_pmic_create(I2CBus *bus);

#endif
