/*
 * What the phone tells about itself for the car's displays: the title that plays.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each message becomes a line for the hook, see control.c. Only what changed is told, and a text only after get_text().
 */
#include <stdio.h>
#include <string.h>
#include "aa.h"
#include "proto.h"

enum { PLAY_STATUS = 0x8001, PLAY_TITLE = 0x8003 };
enum { STOPPED = 1, PLAYING, PAUSED };
enum { TEXT = 160 };            /* bytes of a text with its end */

static struct {
    int state, seconds;
    char app[TEXT], title[TEXT], artist[TEXT], album[TEXT], list[TEXT];
    unsigned length;
} play;

/* Seconds and the like, for a person: what is beyond that is nonsense */
static int number(uint64_t v) { return v > 999999 ? 0 : (int)v; }

static void tell_title(void)
{
    control_tell(TELL_TITLE, "title\t%s\t%s\t%s\t%s\t%s\t%u", play.title, play.artist, play.album, play.app, play.list, play.length);
}

static void play_status(In in)
{
    char app[TEXT];
    uint64_t v;
    In part;
    int state = play.state;

    memcpy(app, play.app, sizeof(app));
    for (int f; (f = get_field(&in, &v, &part)); ) {    /* a field that is missing is as before */
        if (f == 1) {
            state = v;
        } else if (f == 2) {
            get_text(part, app, sizeof(app));
        } else if (f == 3) {
            play.seconds = number(v);
        }
    }
    if (state < STOPPED || state > PAUSED) {
        return;
    }
    play.state = state;
    if (state == STOPPED) {
        play.title[0] = play.artist[0] = play.album[0] = play.list[0] = 0;
        play.length = play.seconds = 0;
    }
    if (state == STOPPED || strcmp(app, play.app)) {
        memcpy(play.app, app, sizeof(app));
        tell_title();
    }
    control_tell(TELL_PLAY, "play\t%s\t%d", state == PLAYING ? "playing" : state == PAUSED ? "paused" : "stopped", play.seconds);
}

static void play_title(In in)
{
    uint64_t v;
    In part;

    play.title[0] = play.artist[0] = play.album[0] = play.list[0] = 0;
    play.length = 0;
    for (int f; (f = get_field(&in, &v, &part)); ) {    /* the cover, 4, is not used */
        switch (f) {
        case 1: get_text(part, play.title, TEXT); break;
        case 2: get_text(part, play.artist, TEXT); break;
        case 3: get_text(part, play.album, TEXT); break;
        case 5: get_text(part, play.list, TEXT); break;
        case 6: play.length = number(v); break;
        }
    }
    tell_title();
}

bool status_message(int ch, int number, const uint8_t *data, int size)
{
    In in = { data, data + size };

    if (ch == CH_PLAYING && number == PLAY_STATUS) {
        play_status(in);
    } else if (ch == CH_PLAYING && number == PLAY_TITLE) {
        play_title(in);
    } else {
        return false;
    }
    return true;
}

void status_close(int ch)
{
    if (ch == CH_PLAYING && play.state) {
        memset(&play, 0, sizeof(play));
        tell_title();
        control_tell(TELL_PLAY, "play\tstopped\t0");
    }
}
