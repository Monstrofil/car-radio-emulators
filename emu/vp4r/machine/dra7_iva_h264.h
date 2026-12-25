/*
 * The way of a macroblock through IVA-HD's accelerators, in one piece.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_DRA7_IVA_H264_H
#define HW_ARM_DRA7_IVA_H264_H

#include "h264_mb.h"

typedef struct IvaH264 IvaH264;
extern const VMStateDescription iva_h264_vmstate;

/* What the program has set in the accelerators' registers for a slice */
typedef struct IvaH264Setup {
    uint32_t width, height, first;      /* in macroblocks */
    uint32_t buffer, position;          /* of the bitstream, see ECD3_POSITION */
    uint32_t weights;                   /* MC3's configuration */
} IvaH264Setup;

IvaH264 *iva_h264_new(void);
void iva_h264_free(IvaH264 *h);
void iva_h264_reset(IvaH264 *h);
/* sl2 is the shared memory of 256 KiB. False if the slice cannot be decoded */
bool iva_h264_start(IvaH264 *h, const uint8_t *sl2, const IvaH264Setup *setup);
/* H264_x; the bitstream position and the number of the next macroblock */
int iva_h264_macroblock(IvaH264 *h, const uint8_t *sl2, uint32_t *position,
                        uint32_t *next);
/* Is this address in the macroblock information that is written here? */
bool iva_h264_owns(const IvaH264 *h, uint32_t address);
/* Finished pixels to the output buffer */
void iva_h264_flush(IvaH264 *h);

#endif
