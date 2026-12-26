/*
 * The window and the sound of ../platform for a PC: they only write down what they are told. With them test_carplay_side.py runs the
 * radio's side of the CarPlay receiver (../carplay/radio_qnx.c, ../platform/control.c, show.c) without a radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <pthread.h>
#include <string.h>
#include "../carplay/cp.h"

static struct { pthread_mutex_t lock; bool wanted, allowed, seen; } v = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void change(bool *what, bool on)
{
    pthread_mutex_lock(&v.lock);
    *what = on;
    if (v.seen != (v.wanted && v.allowed)) {
        v.seen = !v.seen;
        say("the window is %s", v.seen ? "seen" : "hidden");
    }
    pthread_mutex_unlock(&v.lock);
}

bool video_init(void) { return true; }
void video_data(const uint8_t *data, int size) { session_ack(CH_VIDEO); }
void video_show(bool on) { change(&v.wanted, on); }
void video_allow(bool on) { change(&v.allowed, on); }
void video_bar(bool on) { }
void video_end(void) { change(&v.wanted, false); }
void sound_start(int ch) { }
void sound_data(int ch, const uint8_t *data, int size) { }
void sound_stop(int ch) { }
void sound_drop(int ch) { }
void mic_open(bool on) { say("microphone %s", on ? "on" : "off"); }
