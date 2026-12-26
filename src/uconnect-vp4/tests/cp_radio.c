/*
 * What becomes of picture and sound when the CarPlay receiver runs in the emulated radio for a test: the picture is decoded as the
 * Android Auto receiver does it (../platform/video_qnx.c), but goes to no window; everything is summed up, so that cp_bench.py can
 * compare it with what the phone sent. The loop is that of ../carplay/host.c, its lines come from a file that grows.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * CP_LINES=FILE    lines of host.c's kind; besides "sums", which prints them
 * CP_DECODE=no     the picture is thrown away
 * CP_PIXELS=no     the decoded pictures are not summed up, to measure the decoder alone
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <openssl/sha.h>
#include <libavcodec/avcodec.h>
#include "../carplay/cp.h"

enum { QUEUE = 16, REPORT_S = 10 };
typedef struct Part { uint8_t *data; int size; } Part;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news, idle;
    Part queue[QUEUE];
    int first, count;
    bool busy, restart, decode, pixels;
    SHA_CTX stream, picture;
    long long bytes;
    int pictures, parts;
} v = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER };
static struct { SHA_CTX sum; long long bytes; bool used; } sound[CH_COUNT];

static double seconds(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static const char *hex(SHA_CTX sum)                 /* a copy: it goes on */
{
    static char text[2 * SHA_DIGEST_LENGTH + 1];
    uint8_t d[SHA_DIGEST_LENGTH];

    SHA1_Final(d, &sum);
    for (int i = 0; i < SHA_DIGEST_LENGTH; i++) {
        sprintf(text + 2 * i, "%02x", d[i]);
    }
    return text;
}

/* cp_profile.c counts from one call of this to the next: it must stay a function */
static void __attribute__((noinline)) sums(void)
{
    pthread_mutex_lock(&v.lock);
    while (v.count || v.busy) {
        pthread_cond_wait(&v.idle, &v.lock);
    }
    if (v.parts) {
        say("sum of the stream: %lld bytes %s", v.bytes, hex(v.stream));
        say("sum of the pictures: %d %s", v.pictures, hex(v.picture));
    }
    pthread_mutex_unlock(&v.lock);
    for (int i = 0; i < CH_COUNT; i++) {
        if (sound[i].used) {
            say("sum of sound %d: %lld bytes %s", i - CH_VIDEO, sound[i].bytes, hex(sound[i].sum));
        }
    }
}

/* ---- picture ---- */

void video_data(const uint8_t *data, int size)
{
    uint8_t *copy = malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);

    pthread_mutex_lock(&v.lock);
    SHA1_Update(&v.stream, data, size);
    v.bytes += size;
    v.parts++;
    if (!copy || v.count == QUEUE || !v.decode) {
        pthread_mutex_unlock(&v.lock);
        free(copy);
        if (v.decode) {
            say("a part of the video is lost");
        }
        session_ack(CH_VIDEO);
        return;
    }
    memcpy(copy, data, size);
    memset(copy + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    v.queue[(v.first + v.count++) % QUEUE] = (Part){ copy, size };
    pthread_cond_signal(&v.news);
    pthread_mutex_unlock(&v.lock);
}

static void add_pixels(const AVFrame *f)
{
    for (int plane = 0; plane < 3; plane++) {
        for (int y = 0; y < f->height >> !!plane; y++) {
            SHA1_Update(&v.picture, f->data[plane] + y * f->linesize[plane], f->width >> !!plane);
        }
    }
}

static void *decode(void *unused)
{
    AVCodecContext *decoder = NULL;
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    double since = seconds(CLOCK_MONOTONIC), used = seconds(CLOCK_THREAD_CPUTIME_ID), all = seconds(CLOCK_PROCESS_CPUTIME_ID);
    int before = 0;

    for (;;) {
        Part part;
        bool restart;

        pthread_mutex_lock(&v.lock);
        v.busy = false;
        pthread_cond_broadcast(&v.idle);
        while (!v.count) {
            pthread_cond_wait(&v.news, &v.lock);
        }
        part = v.queue[v.first];
        v.first = (v.first + 1) % QUEUE;
        v.count--;
        v.busy = true;
        restart = v.restart;
        v.restart = false;
        pthread_mutex_unlock(&v.lock);
        if (restart) {
            avcodec_free_context(&decoder);
            decoder = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
            decoder->thread_count = 1;
            decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (avcodec_open2(decoder, NULL, NULL)) {
                say("the H.264 decoder does not start");
            }
            before = 0;
        }
        packet->data = part.data;
        packet->size = part.size;
        /* The decoder's settings come alone, and the decoder keeps them but calls a packet without a picture an error */
        if (avcodec_send_packet(decoder, packet) && (part.size < 5 || (part.data[4] & 31) != 7)) {
            say("a part of the video that is no H.264");
        }
        while (!avcodec_receive_frame(decoder, frame)) {
            if (!v.pictures++) {
                say("the first picture, %dx%d, profile %d", frame->width, frame->height, decoder->profile);
            }
            if (v.pixels) {
                add_pixels(frame);
            }
        }
        free(part.data);
        session_ack(CH_VIDEO);
        if (seconds(CLOCK_MONOTONIC) - since >= REPORT_S) {
            double now = seconds(CLOCK_MONOTONIC), cpu = seconds(CLOCK_THREAD_CPUTIME_ID), sum = seconds(CLOCK_PROCESS_CPUTIME_ID);
            say("video: %.1f pictures a second, %.0f %% processor time for the decoder, %.0f %% for the rest", (v.pictures - before) / (now - since),
                100 * (cpu - used) / (now - since), 100 * (sum - all - cpu + used) / (now - since));
            since = now;
            used = cpu;
            all = sum;
            before = v.pictures;
        }
    }
    return NULL;
}

/* A file that grows becomes the standard input. A new line may not be whole yet */
static void *lines(void *name)
{
    int pipes[2], f = -1, n;
    off_t at = 0;
    char b[500];

    if (pipe(pipes) || dup2(pipes[0], 0) < 0) {
        return NULL;
    }
    for (;; usleep(50000)) {
        f = f < 0 ? open(name, O_RDONLY) : f;
        while (f >= 0 && (n = pread(f, b, sizeof(b) - 1, at)) > 0 && b[n - 1] == '\n' && !memchr(b, 0, n)) {
            b[n] = 0;
            at += n;
            if (strstr(b, "sums\n")) {              /* alone */
                sums();
            } else if (write(pipes[1], b, n) < 0) {
                return NULL;
            }
        }
    }
}

bool video_init(void)
{
    const char *decoding = getenv("CP_DECODE"), *pixels = getenv("CP_PIXELS"), *name = getenv("CP_LINES");
    pthread_t t;

    v.decode = !decoding || strcmp(decoding, "no");
    v.pixels = !pixels || strcmp(pixels, "no");
    v.restart = true;
    av_log_set_level(AV_LOG_FATAL);
    SHA1_Init(&v.stream);
    SHA1_Init(&v.picture);
    if (name) {
        int f = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        close(f);
        if (pthread_create(&t, NULL, lines, (void *)name)) {
            return false;
        }
        usleep(100000);                             /* the loop shall see the new standard input */
    }
    return !pthread_create(&t, NULL, decode, NULL);
}

void video_size(int w, int h) { say("video of %dx%d", w, h); }
void video_show(bool on) { say("video %s", on ? "shown" : "hidden"); }

void video_end(void)                                /* the next session begins with new sums. The old one's rest does not matter */
{
    pthread_mutex_lock(&v.lock);
    while (v.count) {
        free(v.queue[v.first].data);
        v.first = (v.first + 1) % QUEUE;
        v.count--;
    }
    v.restart = true;
    say("video ends: %d pictures, %lld bytes", v.pictures, v.bytes);
    v.pictures = v.parts = 0;
    v.bytes = 0;
    SHA1_Init(&v.stream);
    SHA1_Init(&v.picture);
    pthread_mutex_unlock(&v.lock);
}

/* ---- sound and radio ---- */

void sound_start(int ch)
{
    say("sound %d begins, %d Hz", ch - CH_VIDEO, sound_rate(ch));
    sound[ch].used = true;
    sound[ch].bytes = 0;
    SHA1_Init(&sound[ch].sum);
}

void sound_data(int ch, const uint8_t *data, int size)
{
    SHA1_Update(&sound[ch].sum, data, size);
    sound[ch].bytes += size;
}

void sound_stop(int ch) { say("sound %d ends", ch - CH_VIDEO); }
void mic_open(bool on) { say("microphone %s, %d Hz", on ? "on" : "off", mic_rate()); }
void radio_sound(bool on, bool lent) { say("sound is %s%s", on ? "the phone's" : "the radio's", lent ? " for a while" : ""); }
void radio_screen(bool on, bool by_phone) { }
bool radio_heard(int ch, const uint8_t *data, int size) { return true; }
bool radio_turn(void) { return true; }
void radio_free(int bus, int device) { }
void radio_session(bool on) { }
void radio_state(const char *state) { }
