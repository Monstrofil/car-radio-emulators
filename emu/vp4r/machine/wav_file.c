/*
 * WAV files, PCM only.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "wav_file.h"

static void write_header(WavFile *w)
{
    uint8_t h[44] = "RIFF....WAVEfmt ";
    int frame = w->bits / 8 * w->channels;

    memcpy(h + 36, "data", 4);
    stl_le_p(h + 4, w->size + 36);
    stl_le_p(h + 16, 16);
    stw_le_p(h + 20, 1);                        /* PCM */
    stw_le_p(h + 22, w->channels);
    stl_le_p(h + 24, w->rate);
    stl_le_p(h + 28, w->rate * frame);
    stw_le_p(h + 32, frame);
    stw_le_p(h + 34, w->bits);
    stl_le_p(h + 40, w->size);
    rewind(w->f);
    fwrite(h, sizeof(h), 1, w->f);
    fseek(w->f, 0, SEEK_END);
}

void wav_file_open(WavFile *w, const char *name, int bits, int channels,
                   uint32_t rate)
{
    wav_file_close(w);
    if (w->full) {
        return;
    }
    w->f = fopen(name, "wb");
    if (!w->f) {
        warn_report("cannot write %s: %s", name, strerror(errno));
        w->full = true;
        return;
    }
    w->bits = bits;
    w->channels = channels;
    w->rate = rate;
    w->size = 0;
    write_header(w);
}

void wav_file_write(WavFile *w, uint32_t sample)
{
    uint8_t bytes[4];

    if (!w->f) {
        return;
    }
    if (w->bits == 16) {
        stw_le_p(bytes, sample >> 16);
    } else {
        stl_le_p(bytes, sample);
    }
    fwrite(bytes, w->bits / 8, 1, w->f);
    w->size += w->bits / 8;
    if (w->size % (w->rate * w->channels * w->bits / 8) == 0) {
        write_header(w);
        if (w->size >= WAV_FILE_LIMIT) {
            warn_report("a WAV file of the sound is full");
            w->full = true;
            wav_file_close(w);
        }
    }
}

void wav_file_close(WavFile *w)
{
    if (w->f) {
        write_header(w);
        fclose(w->f);
        w->f = NULL;
    }
}
