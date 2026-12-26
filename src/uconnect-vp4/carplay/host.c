/*
 * The receiver on a PC, for tests: picture and sound go to files in the current directory, and lines on the standard input play
 * the user and the radio. The phone comes by net_sockets.c, or by net_usb.c with usb_wire.c; in the emulated radio with port_qnx.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cp.h"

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
        session_picture_lost();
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

int platform_loop(const char *where) { return loop_run(where, 0, line, NULL); }
int platform_no_chip(void) { return 1; }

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

    name[5] += ch - CH_VIDEO;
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

void sound_stop(int ch) { say("sound %d ends", ch - CH_VIDEO); }
void mic_open(bool on) { say("microphone %s, %d Hz", on ? "on" : "off", mic_rate()); }
void radio_sound(bool on, bool lent) { say("sound is %s%s", on ? "the phone's" : "the radio's", lent ? " for a while" : ""); }
void radio_screen(bool on, bool by_phone) { }
bool radio_heard(int ch, const uint8_t *data, int size) { return true; }
bool radio_turn(void) { return true; }
void radio_session(bool on) { }
void radio_state(const char *state) { }
#endif
