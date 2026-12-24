/*
 * McASP, the serial audio ports of the DRA74x.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_MCASP_H
#define HW_ARM_DRA7_MCASP_H

#include "hw/qdev-core.h"

#define TYPE_DRA7_MCASP "dra7.mcasp"
#define DRA7_MCASPS     8

/*
 * Port @number is McASP<number + 1>. @edma takes its requests, @xbar its
 * interrupts. @frame_rate is the board's: whatever clocks the port from outside.
 * @directory, if any, gets what the port sends, as WAV files.
 */
DeviceState *dra7_mcasp_create(int number, DeviceState *edma, DeviceState *xbar,
                               uint32_t frame_rate, const char *directory);

#endif
