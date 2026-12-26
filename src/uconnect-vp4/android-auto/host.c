/*
 * The receiver on a PC, for tests of session.c: the phone is a program at a UNIX socket, video and sound go to files
 * in the current directory, and the first picture is answered with a touch and a key.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "aa.h"

static FILE *video, *sound[CH_COUNT];
static int phone;

static int host_read(Link *l, uint8_t *data, int size) { (void)l; return read(phone, data, size); }

static bool host_write(Link *l, const uint8_t *data, int size)
{
    (void)l;
    while (!access("stall", F_OK)) {                /* a phone that hangs, and takes nothing */
        usleep(10000);
    }
    for (int n; size > 0; data += n, size -= n) {
        if ((n = write(phone, data, size)) <= 0) {
            return false;
        }
    }
    return true;
}

static void host_stop(Link *l) { (void)l; shutdown(phone, SHUT_RDWR); }

static volatile bool again;
void link_again(void) { again = true; }

int link_loop(const char *where)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    struct timeval most = { .tv_sec = 2 };
    int room = 4096;                                /* a phone that takes nothing is noticed soon, as with USB */
    Link link = { host_read, host_write, host_stop };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    strncpy(a.sun_path, where ? where : "phone", sizeof(a.sun_path) - 1);
    unlink(a.sun_path);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1)) {
        perror(a.sun_path);
        return 1;
    }
    /* One session. Another one only if the radio asks for it within a second after a goodbye */
    do {
        End end;

        again = false;
        if ((phone = accept(s, NULL, NULL)) < 0) {
            return 1;
        }
        setsockopt(phone, SOL_SOCKET, SO_SNDTIMEO, &most, sizeof(most));
        setsockopt(phone, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
        show_state("connecting");
        end = session_run(&link);
        show_state(end == END_GOODBYE || show_runs() ? "ended" : "refused");
        say("the end: %s", end == END_GONE ? "gone" : end == END_GOODBYE ? "goodbye" : "broken");
        close(phone);
        for (int i = 0; i < 10 && end == END_GOODBYE && !again; i++) {
            usleep(100000);
        }
    } while (again);
    sleep(1);                                       /* for the hook */
    return 0;
}

bool video_init(void) { return (video = fopen("video.h264", "wb")) != NULL; }

void video_data(const uint8_t *data, int size)
{
    static bool touched;

    fwrite(data, 1, size, video);
    session_ack(CH_VIDEO);
    if (!touched) {
        touched = true;
        session_touch(0, 400, 240);
        session_touch(2, 410, 250);
        session_touch(1, 410, 250);
        session_key(3, true);
        session_key(3, false);
    }
}

void video_bar(bool on) { say("the bar is %s", on ? "seen" : "covered"); }
void video_show(bool on) { say("video %s", on ? "shown" : "hidden"); }
void video_allow(bool on) { say("the screen is %s", on ? "free" : "taken"); }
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
    }
    session_ack(ch);
}

void sound_stop(int ch)
{
    if (sound[ch]) {
        fflush(sound[ch]);
    }
}

void sound_drop(int ch) { say("the rest of sound %d is dropped", ch); }

void mic_open(bool on)
{
    static int16_t ramp[320];

    if (on) {
        for (int i = 0; i < 320; i++) {
            ramp[i] = i;
        }
        session_mic(ramp, 320);
    }
}
