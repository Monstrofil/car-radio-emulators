/*
 * A WAV file of samples as they come. Its header is right at any time but for
 * the last second, so a killed emulator leaves a file that can be played.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_WAV_FILE_H
#define HW_ARM_WAV_FILE_H

#include "qemu/units.h"

#define WAV_FILE_LIMIT  (1 * GiB)
/* Of all files together: the guest decides when a new one begins */
#define WAV_TOTAL_LIMIT (4ull * GiB)
#define WAV_FILES_LIMIT 200

typedef struct WavFile {
    FILE *f;                    /* NULL: not open, nothing is written */
    int bits, channels;         /* 16 or 32 bits */
    uint32_t rate, size;
    bool full;                  /* or it cannot be written: no further ones */
} WavFile;

void wav_file_open(WavFile *w, const char *name, int bits, int channels,
                   uint32_t rate);
/* @sample: the next channel's, from bit 31 down */
void wav_file_write(WavFile *w, uint32_t sample);
void wav_file_close(WavFile *w);

#endif
