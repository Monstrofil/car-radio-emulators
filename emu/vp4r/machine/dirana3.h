/*
 * NXP Dirana3 (SAF775x): AM/FM tuner and audio DSP.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef VP4R_DIRANA3_H
#define VP4R_DIRANA3_H

#define TYPE_DIRANA3 "saf775x"

/*
 * Named GPIO outputs. The events are low until they are read; ready would be
 * low while the chip cannot take commands, which the model never is.
 */
#define DIRANA3_LINES "line"
enum {
    DIRANA3_RDS1, DIRANA3_RDS2, DIRANA3_QUALITY, DIRANA3_READY,
    DIRANA3_NUM_LINES
};

/*
 * The sound at the chip's input TDM1: word @slot of a frame, from bit 31 down, at
 * 48000 frames a second. @opaque is the chip. See "The way of the sound" in
 * dirana3.c for what becomes of it.
 */
void dirana3_tdm1(void *opaque, unsigned slot, uint32_t sample);

#endif
