/*
 * A sound from a WAV file, at the rate of whoever plays it.
 *
 * Nothing in the file is trusted: every size is checked against what was read.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include <math.h>
#include "wav_sound.h"

#define FORMAT_PCM        1
#define FORMAT_FLOAT      3
#define FORMAT_EXTENSIBLE 0xfffe    /* the format is further down */
#define CHANNELS_MAX      16
#define RATE_MIN          4000
#define RATE_MAX          192000

/* The interpolation filter: a sinc with a Blackman window */
#define FILTER_ZEROS      16        /* on each side */
#define FILTER_STEPS      256       /* between two of them */
#define FILTER_PASS       0.95      /* of the lower of the two bandwidths */

struct WavSound {
    uint8_t *file;
    const uint8_t *data;
    uint64_t frames;
    uint32_t rate, wanted;          /* of the file, and of the player */
    unsigned channels, bits;
    bool is_float;
    double filter[FILTER_ZEROS * FILTER_STEPS + 2];
};

static uint8_t *read_file(const char *name, size_t *size, Error **errp)
{
    int fd = qemu_open(name, O_RDONLY | O_NONBLOCK, errp);
    g_autofree uint8_t *file = NULL;
    struct stat st;
    ssize_t got;

    if (fd < 0) {
        return NULL;
    }
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > WAV_SOUND_LIMIT) {
        error_setg(errp, "%s: not a file of at most %d MiB", name,
                   (int)(WAV_SOUND_LIMIT / MiB));
        close(fd);
        return NULL;
    }
    file = g_malloc(st.st_size + 1);
    for (*size = 0; *size < st.st_size; *size += got) {
        got = RETRY_ON_EINTR(read(fd, file + *size, st.st_size - *size));
        if (got <= 0) {                 /* it became shorter meanwhile */
            break;
        }
    }
    close(fd);
    return g_steal_pointer(&file);
}

static bool parse_format(WavSound *w, const uint8_t *chunk, uint32_t size,
                         Error **errp)
{
    unsigned format, frame;

    if (size < 16) {
        error_setg(errp, "its format chunk is too short");
        return false;
    }
    format = lduw_le_p(chunk);
    if (format == FORMAT_EXTENSIBLE && size >= 26) {
        format = lduw_le_p(chunk + 24);
    }
    w->channels = lduw_le_p(chunk + 2);
    w->rate = ldl_le_p(chunk + 4);
    frame = lduw_le_p(chunk + 12);
    w->bits = lduw_le_p(chunk + 14);
    w->is_float = format == FORMAT_FLOAT;
    if (!(format == FORMAT_PCM && (w->bits == 8 || w->bits == 16 ||
                                   w->bits == 24 || w->bits == 32)) &&
        !(w->is_float && w->bits == 32)) {
        error_setg(errp, "format %u with %u bits is not supported", format,
                   w->bits);
        return false;
    }
    if (!w->channels || w->channels > CHANNELS_MAX ||
        frame != w->channels * w->bits / 8) {
        error_setg(errp, "%u channels in %u bytes make no sense or are too many",
                   w->channels, frame);
        return false;
    }
    if (w->rate < RATE_MIN || w->rate > RATE_MAX) {
        error_setg(errp, "a rate of %u Hz is not supported", w->rate);
        return false;
    }
    return true;
}

static bool parse(WavSound *w, size_t size, Error **errp)
{
    if (size < 12 || memcmp(w->file, "RIFF", 4) || memcmp(w->file + 8, "WAVE", 4)) {
        error_setg(errp, "not a WAV file");
        return false;
    }
    for (uint64_t at = 12; at + 8 <= size; ) {
        const uint8_t *chunk = w->file + at + 8;
        uint32_t said = ldl_le_p(w->file + at + 4);
        uint32_t there = MIN(said, size - at - 8);

        if (!memcmp(w->file + at, "fmt ", 4)) {
            if (!parse_format(w, chunk, there, errp)) {
                return false;
            }
        } else if (!memcmp(w->file + at, "data", 4)) {
            if (!w->channels) {
                error_setg(errp, "its samples come before their format");
                return false;
            }
            w->data = chunk;
            w->frames = there / (w->channels * w->bits / 8);
            if (there < said) {
                warn_report("microphone: the WAV file is cut off");
            }
            break;
        }
        at += 8 + (uint64_t)said + (said & 1);
    }
    if (!w->frames) {
        error_setg(errp, "no samples in it");
        return false;
    }
    return true;
}

/* A sample of the file, from bit 31 down */
static int32_t stored(const WavSound *w, uint64_t frame, unsigned channel)
{
    const uint8_t *p = w->data + (frame * w->channels + channel) * (w->bits / 8);

    switch (w->bits) {
    case 8:
        return (uint32_t)(*p ^ 0x80) << 24;             /* these are unsigned */
    case 16:
        return (uint32_t)lduw_le_p(p) << 16;
    case 24:
        return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16) << 8;
    }
    if (w->is_float) {
        uint32_t word = ldl_le_p(p);
        float value;

        memcpy(&value, &word, sizeof(value));
        /* also false if it is not a number */
        return value > -1 && value < 1 ? value * 2147483648.0 :
               value >= 1 ? INT32_MAX : value <= -1 ? INT32_MIN : 0;
    }
    return ldl_le_p(p);
}

static double filter(const WavSound *w, double zeros)
{
    double at = fabs(zeros) * FILTER_STEPS;
    int i = at;

    if (i >= FILTER_ZEROS * FILTER_STEPS) {
        return 0;
    }
    return w->filter[i] + (w->filter[i + 1] - w->filter[i]) * (at - i);
}

int32_t wav_sound_sample(const WavSound *w, uint64_t frame, unsigned channel)
{
    double width = FILTER_PASS * MIN(1, (double)w->wanted / w->rate);
    double sum = 0, part;
    int64_t middle, reach;

    if (frame >= w->frames * w->wanted / w->rate) {
        return 0;
    }
    if (w->channels == 1) {
        channel = 0;
    } else if (channel >= w->channels) {
        return 0;
    }
    if (w->rate == w->wanted) {
        return stored(w, frame, channel);
    }
    middle = frame * w->rate / w->wanted;
    part = (double)(frame * w->rate % w->wanted) / w->wanted;
    reach = FILTER_ZEROS / width + 1;
    for (int64_t i = MAX(middle - reach, 0);
         i <= MIN(middle + reach, (int64_t)w->frames - 1); i++) {
        sum += stored(w, i, channel) * filter(w, (i - middle - part) * width);
    }
    sum *= width;
    return sum >= INT32_MAX ? INT32_MAX : sum <= INT32_MIN ? INT32_MIN :
           (int32_t)sum;
}

static void prepare_filter(WavSound *w)
{
    for (int i = 0; i < FILTER_ZEROS * FILTER_STEPS; i++) {
        double x = M_PI * i / FILTER_STEPS, y = x / FILTER_ZEROS;

        w->filter[i] = (i ? sin(x) / x : 1) *
                       (0.42 + 0.5 * cos(y) + 0.08 * cos(2 * y));
    }
}

WavSound *wav_sound_load(const char *name, uint32_t rate, Error **errp)
{
    ERRP_GUARD();
    WavSound *w = g_new0(WavSound, 1);
    double peak = 0;
    size_t size;

    w->wanted = rate;
    w->file = read_file(name, &size, errp);
    if (!w->file) {
        wav_sound_free(w);
        return NULL;
    }
    if (!parse(w, size, errp)) {
        error_prepend(errp, "%s: ", name);
        wav_sound_free(w);
        return NULL;
    }
    prepare_filter(w);
    for (uint64_t i = 0; i < w->frames; i++) {
        for (int channel = 0; channel < w->channels; channel++) {
            peak = MAX(peak, fabs((double)stored(w, i, channel)));
        }
    }
    info_report("microphone: %.1f s, %u Hz, %u bits, channels: %u, peak %.1f dB",
                (double)w->frames / w->rate, w->rate, w->bits, w->channels,
                20 * log10(MAX(peak, 1) / 2147483648.0));
    return w;
}

void wav_sound_free(WavSound *w)
{
    if (w) {
        g_free(w->file);
        g_free(w);
    }
}
