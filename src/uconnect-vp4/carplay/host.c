/*
 * The receiver on a PC, for tests: picture and sound go to files in the current directory, and lines on the standard input play
 * the user and the radio. The phone comes by net_sockets.c, or by net_usb.c with usb_wire.c; in the emulated radio with port_qnx.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cp.h"

enum { MOST = 32 };
static int wake[2] = { -1, -1 };

void net_wake(void)
{
    if (wake[1] >= 0 && write(wake[1], "", 1) < 0) {
        return;                                     /* it is full, so the loop wakes anyway */
    }
}

/* ---- the loop ---- */

static void line(char *text)
{
    static int16_t ramp[800];
    char what[20], why[60] = "test";
    int a, b, c;

    if (sscanf(text, "touch %d %d %d", &a, &b, &c) == 3) {
        session_touch(a, b, c);
    } else if (sscanf(text, "key %d %d", &a, &b) == 2) {
        session_key(a, b);
    } else if (sscanf(text, "transfer %19s %d %59s", what, &a, why) >= 2) {
        session_transfer(!strcmp(what, "screen"), a, why);
    } else if (!strncmp(text, "show", 4)) {
        session_show();
    } else if (!strncmp(text, "key-frame", 9)) {
        session_key_frame();
    } else if (sscanf(text, "sleep %d", &a) == 1) {     /* a radio that is busy with something else */
        usleep(a * 1000);
    } else if (!strncmp(text, "say", 3)) {
        for (int i = 0; i < 800; i++) {
            ramp[i] = i * 37;
        }
        session_mic(ramp, 800);
    } else {
        say("not known: %s", text);
    }
}

static int sooner(int a, int b) { return a < 0 ? b : b < 0 || a < b ? a : b; }

int platform_loop(const char *where)
{
    static uint8_t b[1001];
    int input = 0;

    if (pipe(wake) || fcntl(wake[0], F_SETFL, O_NONBLOCK) || fcntl(wake[1], F_SETFL, O_NONBLOCK)) {
        return 1;
    }
    session_lock(true);
    if (!net_start(where)) {
        return 1;
    }
    session_lock(false);
    for (;;) {
        struct pollfd p[MOST + 2] = { { wake[0], POLLIN, 0 }, { input, POLLIN, 0 } };
        int next, files;

        session_lock(true);
        next = sooner(net_poll(), sooner(accessory_poll(), session_poll()));
        files = net_files(p + 2, MOST);
        session_lock(false);
        if (poll(p, files + 2, next) < 0) {
            if (errno != EINTR) {
                return 1;
            }
            continue;
        }
        session_lock(true);
        if (p[0].revents) {
            while (read(wake[0], b, 1000) > 0) {
            }
        }
        if (p[1].revents) {                         /* one line at a time: a line is one write of the test */
            int n = read(input, b, 1000);
            if (n <= 0) {
                input = -1;
            } else {
                b[n] = 0;
                for (char *at = strtok((char *)b, "\n"); at; at = strtok(NULL, "\n")) {
                    line(at);
                }
            }
        }
        net_take(p + 2, files);
        session_lock(false);
    }
}

/* ---- picture, sound and radio ---- */
#ifndef CP_NO_FILES                                 /* tests/cp_radio.c has others */

static FILE *video, *sound[CH_COUNT];

bool video_init(void)
{
    if (!(video = fopen("video.h264", "wb"))) {
        perror("video.h264");
    }
    return video != NULL;
}

void video_size(int w, int h) { say("video of %dx%d", w, h); }

void video_data(const uint8_t *data, int size)
{
    fwrite(data, 1, size, video);
    fflush(video);
    session_ack(CH_VIDEO);
}

void video_show(bool on) { say("video %s", on ? "shown" : "hidden"); }
void video_end(void) { fflush(video); }

void sound_start(int ch)
{
    char name[] = "sound0.raw";

    name[5] += ch;
    if (!sound[ch]) {
        sound[ch] = fopen(name, "wb");
    }
}

void sound_data(int ch, const uint8_t *data, int size)
{
    if (sound[ch]) {
        fwrite(data, 1, size, sound[ch]);
        fflush(sound[ch]);
    }
}

void sound_stop(int ch) { say("sound %d ends", ch); }
void mic_open(bool on) { say("microphone %s, %d Hz", on ? "on" : "off", sound_rate(CH_MIC)); }
void control_sound(bool on) { say("sound is %s", on ? "the phone's" : "the radio's"); }
#endif
