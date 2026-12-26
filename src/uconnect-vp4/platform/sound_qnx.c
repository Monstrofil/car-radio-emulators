/*
 * Sound of the phone to the radio's mixer, and its microphone to the phone.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * All kinds of sound go to the input of the media player, where io-audio mixes them. Which input the radio plays is
 * decided over D-Bus: see control.c.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/asoundlib.h>
#include "platform.h"

/* The queue holds 0.2 s of the smallest pieces that a phone sends, 352 samples */
enum { QUEUE = 32, MOST_SECONDS = 2, FRAMES = 768, IDLE_MS = 500, MIC_MS = 20 };

typedef struct Part { uint8_t *data; int size, rate, voices; } Part;

typedef struct Player {
    int ch;
    pthread_mutex_t lock;
    pthread_cond_t news;
    Part queue[QUEUE];
    int first, count, bytes;
    bool running, stop, drop;
} Player;

static Player players[CHANNELS];
static struct { pthread_mutex_t lock; pthread_cond_t news; bool running, on; } mic = {
    .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER,
};

/* NULL: no sound, and the reason is in the log. @fragment: bytes to write or read at a time */
static snd_pcm_t *open_pcm(int channel, int rate, int voices, int frames, int *fragment)
{
    bool play = channel == SND_PCM_CHANNEL_PLAYBACK;
    snd_pcm_channel_params_t p = { .channel = channel, .mode = SND_PCM_MODE_BLOCK };
    snd_pcm_channel_setup_t setup = { .channel = channel };
    snd_pcm_t *pcm;
    int card, device, e;

    e = snd_pcm_open_preferred(&pcm, &card, &device, play ? SND_PCM_OPEN_PLAYBACK : SND_PCM_OPEN_CAPTURE);
    if (e < 0) {
        say("no sound device: %s", snd_strerror(e));
        return NULL;
    }
    snd_pcm_plugin_set_disable(pcm, PLUGIN_DISABLE_MMAP);
    p.start_mode = play ? SND_PCM_START_FULL : SND_PCM_START_DATA;
    p.stop_mode = SND_PCM_STOP_STOP;
    p.format.interleave = 1;
    p.format.format = SND_PCM_SFMT_S16_LE;
    p.format.rate = rate;
    p.format.voices = voices;
    p.buf.block.frag_size = frames * voices * 2;
    p.buf.block.frags_min = 1;
    p.buf.block.frags_max = play ? 8 : 4;           /* 128 ms; playing begins when all are full */
    if ((e = snd_pcm_plugin_params(pcm, &p)) < 0 || (e = snd_pcm_plugin_setup(pcm, &setup)) < 0 ||
        (e = snd_pcm_plugin_prepare(pcm, channel)) < 0) {
        say("sound device: %s, reason %d", snd_strerror(e), p.why_failed);
        snd_pcm_close(pcm);
        return NULL;
    }
    *fragment = setup.buf.block.frag_size;
    return pcm;
}

static void write_fragment(snd_pcm_t *pcm, const uint8_t *data, int size, int ch)
{
    snd_pcm_channel_status_t status = { .channel = SND_PCM_CHANNEL_PLAYBACK };

    if (snd_pcm_plugin_write(pcm, data, size) == size) {
        return;
    }
    snd_pcm_plugin_status(pcm, &status);
    if (status.status == SND_PCM_STATUS_UNDERRUN) {
        say("channel %d: the sound came too late", ch);
    }
    snd_pcm_plugin_prepare(pcm, SND_PCM_CHANNEL_PLAYBACK);
    snd_pcm_plugin_write(pcm, data, size);
}

/* Plays what is left */
static void finish(snd_pcm_t *pcm, uint8_t *block, int size, int have, int ch)
{
    if (block && have) {
        memset(block + have, 0, size - have);
        write_fragment(pcm, block, size, ch);
    }
    snd_pcm_plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
    snd_pcm_close(pcm);
}

/* Before the video, which takes what is left of the processor, and before the interface: both have priority 10 */
static bool start_urgent(void *(*run)(void *), void *what)
{
    struct sched_param priority = { .sched_priority = 20 };
    pthread_attr_t a;
    pthread_t thread;
    bool ok;

    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_RR);
    pthread_attr_setschedparam(&a, &priority);
    ok = !pthread_create(&thread, &a, run, what);
    pthread_attr_destroy(&a);
    return ok;
}

static void *play(void *player)
{
    Player *p = player;
    uint8_t *block = NULL;
    snd_pcm_t *pcm = NULL;
    int size = 0, have = 0, rate = 0, voices = 0;

    for (;;) {
        Part part = { NULL };
        struct timespec until;

        pthread_mutex_lock(&p->lock);
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_nsec += IDLE_MS * 1000000;
        until.tv_sec += until.tv_nsec / 1000000000;
        until.tv_nsec %= 1000000000;
        while (!p->count && !p->stop && !p->drop) {
            if (!pcm) {
                pthread_cond_wait(&p->news, &p->lock);
            } else if (pthread_cond_timedwait(&p->news, &p->lock, &until)) {
                break;
            }
        }
        if (p->drop) {                              /* what plays now has no time for our rest */
            int parts = p->count;

            for (; p->count; p->count--) {
                free(p->queue[p->first].data);
                p->first = (p->first + 1) % QUEUE;
            }
            p->bytes = 0;
            p->drop = p->stop = false;
            pthread_mutex_unlock(&p->lock);
            if (pcm) {
                snd_pcm_plugin_playback_drain(pcm);
                snd_pcm_close(pcm);
                pcm = NULL;
            }
            have = 0;
            while (parts--) {
                session_ack(p->ch);
            }
            continue;
        }
        if (p->count) {
            part = p->queue[p->first];
            p->first = (p->first + 1) % QUEUE;
            p->count--;
            p->bytes -= part.size;
        } else {
            p->stop = false;
        }
        pthread_mutex_unlock(&p->lock);

        if (!part.data) {                           /* the end of the sound, or a pause: play what is left */
            if (pcm) {
                finish(pcm, block, size, have, p->ch);
                pcm = NULL;
            }
            have = 0;
            continue;
        }
        if (pcm && (part.rate != rate || part.voices != voices)) {      /* another sound right behind the last one */
            finish(pcm, block, size, have, p->ch);
            pcm = NULL;
        }
        if (!pcm) {
            rate = part.rate;
            voices = part.voices;
            pcm = open_pcm(SND_PCM_CHANNEL_PLAYBACK, rate, voices, FRAMES * rate / 48000, &size);
            free(block);
            block = pcm ? malloc(size) : NULL;
            have = 0;
        }
        for (int at = 0, n; block && at < part.size; at += n) {
            n = part.size - at < size - have ? part.size - at : size - have;
            memcpy(block + have, part.data + at, n);
            if ((have += n) == size) {
                write_fragment(pcm, block, size, p->ch);
                have = 0;
            }
        }
        free(part.data);
        session_ack(p->ch);                         /* so the phone never sends more than UNACKED parts ahead */
    }
    return NULL;
}

void sound_start(int ch)
{
    Player *p = &players[ch];

    if (!p->running) {
        pthread_condattr_t a;

        p->ch = ch;
        pthread_mutex_init(&p->lock, NULL);
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);     /* the radio sets the other one now and then */
        pthread_cond_init(&p->news, &a);
        p->running = start_urgent(play, p);
    }
}

void sound_data(int ch, const uint8_t *data, int size)
{
    Player *p = &players[ch];
    uint8_t *copy = p->running ? malloc(size + 1) : NULL;

    if (copy) {
        pthread_mutex_lock(&p->lock);
        if (p->count < QUEUE && (!p->count || p->bytes + size <= MOST_SECONDS * sound_rate(ch) * sound_voices(ch) * 2)) {
            memcpy(copy, data, size);
            p->queue[(p->first + p->count++) % QUEUE] = (Part) { copy, size, sound_rate(ch), sound_voices(ch) };
            p->bytes += size;
            copy = NULL;
            pthread_cond_signal(&p->news);
        }
        pthread_mutex_unlock(&p->lock);
        if (!copy) {
            return;
        }
        free(copy);
    }
    session_ack(ch);
}

void sound_stop(int ch)
{
    Player *p = &players[ch];

    if (p->running) {
        pthread_mutex_lock(&p->lock);
        p->stop = true;
        pthread_cond_signal(&p->news);
        pthread_mutex_unlock(&p->lock);
    }
}

void sound_drop(int ch)
{
    Player *p = &players[ch];

    if (p->running) {
        pthread_mutex_lock(&p->lock);
        p->drop = true;
        pthread_cond_signal(&p->news);
        pthread_mutex_unlock(&p->lock);
    }
}

static void *listen_mic(void *unused)
{
    for (;;) {
        int size;
        snd_pcm_t *pcm;

        pthread_mutex_lock(&mic.lock);
        while (!mic.on) {
            pthread_cond_wait(&mic.news, &mic.lock);
        }
        pthread_mutex_unlock(&mic.lock);
        pcm = open_pcm(SND_PCM_CHANNEL_CAPTURE, mic_rate(), 1, mic_rate() * MIC_MS / 1000, &size);
        if (pcm) {
            int16_t *block = malloc(size);
            say("the microphone is open");
            while (block && mic.on) {
                if (snd_pcm_plugin_read(pcm, block, size) == size) {
                    session_mic(block, size / 2);
                } else if (snd_pcm_plugin_prepare(pcm, SND_PCM_CHANNEL_CAPTURE) < 0) {
                    break;
                }
            }
            free(block);
            snd_pcm_close(pcm);
            say("the microphone is closed");
        }
        pthread_mutex_lock(&mic.lock);
        if (!pcm) {
            mic.on = false;                         /* not again and again */
        }
        pthread_mutex_unlock(&mic.lock);
    }
    return NULL;
}

void mic_open(bool on)
{
    pthread_mutex_lock(&mic.lock);
    mic.on = on;
    if (on && !mic.running) {
        mic.running = start_urgent(listen_mic, NULL);
    }
    pthread_cond_signal(&mic.news);
    pthread_mutex_unlock(&mic.lock);
}
