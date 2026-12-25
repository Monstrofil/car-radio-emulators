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

/* What hangs on the port's output; @word counts from the start of the frame */
typedef void McaspListener(void *opaque, unsigned word, uint32_t sample);
void dra7_mcasp_listen(DeviceState *mcasp, McaspListener *listener, void *opaque);

/*
 * What the port receives from now on: the WAV file @name (see wav_sound.h), its first
 * channel in slot 0 and so on, one that is mono in all slots; "" for silence.
 */
bool dra7_mcasp_hear(DeviceState *mcasp, const char *name, Error **errp);
/* Whether software lets it receive */
bool dra7_mcasp_listens(DeviceState *mcasp);

#endif
