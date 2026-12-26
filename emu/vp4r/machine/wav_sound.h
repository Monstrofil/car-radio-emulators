/*
 * A sound from a WAV file, at the rate of whoever plays it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_WAV_SOUND_H
#define HW_ARM_WAV_SOUND_H

#include "qemu/units.h"

/* The whole file is kept in memory */
#define WAV_SOUND_LIMIT (64 * MiB)

typedef struct WavSound WavSound;

/*
 * PCM of 8, 16, 24 or 32 bits, or float. The file may be cut off anywhere: what is
 * there is played. NULL and @errp for all else.
 */
WavSound *wav_sound_load(const char *name, uint32_t rate, Error **errp);
void wav_sound_free(WavSound *w);
/*
 * Frame @frame of @rate, from bit 31 down; silence after the end. At the file's own
 * rate its exact samples, else interpolated. A file with one channel plays on all.
 */
int32_t wav_sound_sample(const WavSound *w, uint64_t frame, unsigned channel);

#endif
