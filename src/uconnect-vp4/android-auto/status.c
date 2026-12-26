/*
 * What the phone tells about itself for the car's displays: the title that plays, the way, and calls.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each message becomes a line for the hook, see control.c. Only what changed is told, and a text only after get_text().
 */
#include <stdio.h>
#include <string.h>
#include "aa.h"
#include "proto.h"

enum { PLAY_STATUS = 0x8001, PLAY_TITLE = 0x8003 };
enum { PHONE_STATUS = 0x8001 };
enum { STOPPED = 1, PLAYING, PAUSED };
enum { START = 0x8001, STOP, WAY_STATUS, OLD_TURN, OLD_DISTANCE, NEW_TURN, NEW_POSITION };
enum { NO_WAY, GUIDING, NO_WAY_EITHER, REROUTING };
enum { TEXT = 160 };            /* bytes of a text with its end */

static struct {
    int state, seconds;
    char app[TEXT], title[TEXT], artist[TEXT], album[TEXT], list[TEXT];
    unsigned length;
    bool told;                  /* the car knows something of it */
} play;

bool status_plays(void) { return play.state == PLAYING; }

/* Android Auto has two forms for the way, and which one comes is not known before. The latest counts, and its parts are not
   mixed with those of the other */
static struct {
    int state;
    bool new_form;
    char kind[16], side[8], road[TEXT], address[TEXT], at[TEXT], arrival[TEXT];
    int angle, exit;
    struct { unsigned thousandths; const char *unit; int seconds; } turn, goal;
} way = { .turn.unit = "", .goal.unit = "" };

/* Seconds and the like, for a person: what is beyond that is nonsense */
static int number(uint64_t v) { return v > 999999 ? 0 : (int)v; }

static void tell_title(void)
{
    play.told = true;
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

/* ---- the way ---- */

static const char *const units[] = { "", "m", "km", "km", "mi", "mi", "ft", "yd" };

static void tell_way(void)
{
    static const char *const states[] = { "off", "on", "off", "rerouting" };

    control_tell(TELL_GUIDE, "guide\t%s", states[way.state]);
    control_tell(TELL_TURN, "turn\t%s\t%s\t%d\t%d\t%s", way.kind, way.side, way.angle, way.exit, way.road);
    control_tell(TELL_DISTANCE, "distance\t%u\t%s\t%d", way.turn.thousandths, way.turn.unit, way.turn.seconds);
    control_tell(TELL_GOAL, "goal\t%u\t%s\t%d\t%s\t%s\t%s", way.goal.thousandths, way.goal.unit, way.goal.seconds,
                 way.arrival, way.address, way.at);
}

static void forget_way(int state, bool new_form)
{
    memset(&way, 0, sizeof(way));
    way.turn.unit = way.goal.unit = "";
    way.state = state;
    way.new_form = new_form;
}

static void set_turn(const char *kind, const char *side)
{
    strcpy(way.kind, kind);
    strcpy(way.side, side);
}

static int degrees(uint64_t v) { return v > 360 ? 0 : (int)v; }

static void old_turn(In in)
{
    static const char *const kinds[] = {
        "", "depart", "name", "slight", "turn", "sharp", "uturn", "onramp", "offramp", "fork", "merge",
        "roundabout", "roundabout", "roundabout", "straight", "", "ferry", "ferry", "", "destination"
    };
    unsigned side = 0, event = 0;
    uint64_t v;
    In part;

    way.road[0] = way.angle = way.exit = 0;
    for (int f; (f = get_field(&in, &v, &part)); ) {
        switch (f) {
        case 1: get_text(part, way.road, TEXT); break;
        case 2: side = v > 3 ? 0 : v; break;
        case 3: event = v > 19 ? 0 : v; break;
        case 5: way.exit = v > 99 ? 0 : (int)v; break;
        case 6: way.angle = degrees(v); break;
        }
    }
    set_turn(kinds[event][0] ? kinds[event] : "unknown", side == 1 ? "left" : side == 2 ? "right" : "");
}

/* What is shown, and if the phone did not say how, by the metres */
static void show_distance(uint64_t metres, uint64_t thousandths, unsigned unit, uint64_t seconds, bool goal)
{
    unsigned m = metres > 40000000 ? 0 : metres;

    if (!unit || unit > 7 || thousandths > 99999999) {
        unit = m < 1000 ? 1 : 2;
        thousandths = m < 1000 ? m * 1000 : (m + 50) / 100 * 100;
    }
    if (goal) {
        way.goal.thousandths = thousandths;
        way.goal.unit = units[unit];
        way.goal.seconds = number(seconds);
    } else {
        way.turn.thousandths = thousandths;
        way.turn.unit = units[unit];
        way.turn.seconds = number(seconds);
    }
}

static void old_distance(In in)
{
    show_distance(field(in, 1, 0), field(in, 3, 0), field(in, 4, 0), field(in, 2, 0), false);
}

static void new_maneuver(In in)
{
    static const struct { char kind[12], side[6]; } types[] = {
        { "unknown", "" }, { "depart", "" }, { "name", "" }, { "keep", "left" }, { "keep", "right" }, { "slight", "left" },
        { "slight", "right" }, { "turn", "left" }, { "turn", "right" }, { "sharp", "left" }, { "sharp", "right" },
        { "uturn", "left" }, { "uturn", "right" },
        /* ramps to a big road are turns like any other */
        { "slight", "left" }, { "slight", "right" }, { "turn", "left" }, { "turn", "right" }, { "sharp", "left" },
        { "sharp", "right" }, { "uturn", "left" }, { "uturn", "right" },
        { "offramp", "left" }, { "offramp", "right" }, { "offramp", "left" }, { "offramp", "right" }, { "fork", "left" },
        { "fork", "right" }, { "merge", "left" }, { "merge", "right" }, { "merge", "" }, { "roundabout", "" },
        { "roundabout", "" }, { "roundabout", "cw" }, { "roundabout", "cw" }, { "roundabout", "ccw" }, { "roundabout", "ccw" },
        { "straight", "" }, { "ferry", "" }, { "ferry", "" }, { "destination", "" }, { "destination", "" },
        { "destination", "left" }, { "destination", "right" }
    };
    uint64_t type = field(in, 1, 0), exit = field(in, 2, 0);

    type = type < sizeof(types) / sizeof(types[0]) ? type : 0;
    set_turn(types[type].kind, types[type].side);
    way.exit = exit > 99 ? 0 : exit;
    way.angle = degrees(field(in, 3, 0));
}

/* The first text of field @number */
static void text_in(In in, int number, char *to)
{
    uint64_t v;
    In part;

    to[0] = 0;
    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == number) {
            get_text(part, to, TEXT);
            return;
        }
    }
}

static void new_turn(In in)
{
    bool step = false, goal = false;
    uint64_t v;
    In part, inner;

    way.kind[0] = way.side[0] = way.road[0] = way.address[0] = way.angle = way.exit = 0;
    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == 1 && !step) {                          /* the first step is the next turn */
            step = true;
            set_turn("unknown", "");
            for (int g; (g = get_field(&part, &v, &inner)); ) {
                if (g == 1) {
                    new_maneuver(inner);
                } else if (g == 2) {
                    text_in(inner, 1, way.road);
                }
            }
        } else if (f == 2 && !goal) {
            goal = true;
            text_in(part, 1, way.address);
        }
    }
}

/* "1.2" as 1200. A mark before three digits at the end parts thousands. 0: no number */
static unsigned thousandths(const char *text)
{
    unsigned whole = 0, part = 0, digits = 0;
    const char *mark = strpbrk(text, ".,");

    if (mark && strspn(mark + 1, "0123456789") == 3 && !mark[4]) {
        mark = NULL;
    }
    for (; *text; text++) {
        if (*text >= '0' && *text <= '9') {
            if (mark && text > mark) {
                if (digits < 3) {
                    part = part * 10 + *text - '0';
                    digits++;
                }
            } else if (whole < 100000) {
                whole = whole * 10 + *text - '0';
            }
        } else if (*text != '.' && *text != ',') {
            return 0;
        }
    }
    for (; digits < 3; digits++) {
        part *= 10;
    }
    return whole * 1000 + part;
}

/* A step's or a destination's distance: field 1 with the distance, 2 or 3 with the time */
static void new_distance(In in, bool goal)
{
    uint64_t v, metres = 0, unit = 0, seconds = 0;
    char text[TEXT] = "";
    In part;

    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == 1) {
            metres = field(part, 1, 0);
            unit = field(part, 3, 0);
            text_in(part, 2, text);
        } else if (goal && f == 2) {
            get_text(part, way.arrival, TEXT);
        } else if (f == (goal ? 3 : 2)) {
            seconds = v;
        }
    }
    show_distance(metres, thousandths(text), thousandths(text) || !strcmp(text, "0") ? unit : 0, seconds, goal);
}

static void new_position(In in)
{
    bool goal = false;
    uint64_t v;
    In part;

    way.turn.thousandths = way.turn.seconds = way.goal.thousandths = way.goal.seconds = way.arrival[0] = way.at[0] = 0;
    way.turn.unit = way.goal.unit = "";
    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == 1) {
            new_distance(part, false);
        } else if (f == 2 && !goal) {
            goal = true;
            new_distance(part, true);
        } else if (f == 3) {
            text_in(part, 1, way.at);
        }
    }
}

static bool way_message(int message, In in)
{
    bool new_form = message >= NEW_TURN;

    if (message == WAY_STATUS) {
        uint64_t state = field(in, 1, NO_WAY);

        if (state <= REROUTING && (int)state != way.state) {
            forget_way(state, way.new_form);                    /* the old turn is no longer true */
        }
    } else if (message == STOP) {
        forget_way(NO_WAY, false);
    } else if (message < OLD_TURN || message > NEW_POSITION) {
        return message == START;
    } else if (way.state != GUIDING) {
        return true;
    } else {
        if (new_form != way.new_form) {
            forget_way(GUIDING, new_form);
        }
        (message == OLD_TURN ? old_turn : message == OLD_DISTANCE ? old_distance : message == NEW_TURN ? new_turn : new_position)(in);
    }
    tell_way();
    return true;
}

/* ---- calls ---- */

static struct { Call state; bool told; } call;
static volatile Handsfree handsfree;

void status_handsfree(Handsfree how) { handsfree = how; }
Handsfree status_handsfree_now(void) { return handsfree; }
Call status_call(void) { return call.state; }

/* All calls that there are, each time. Of several the one that somebody has to answer counts, then the one that is spoken */
static void phone_status(In in)
{
    static const Call meaning[] = { NO_CALL, ACTIVE_CALL, HELD_CALL, NO_CALL, INCOMING_CALL, ACTIVE_CALL, ACTIVE_CALL };
    static const char *const words[] = { "none", "hold", "active", "incoming" };
    char name[TEXT] = "", caller[TEXT] = "", type[TEXT] = "";
    int seconds = 0;
    Call state = NO_CALL;
    uint64_t v;
    In part;

    for (int f; (f = get_field(&in, &v, &part)); ) {
        uint64_t kind = f == 1 ? field(part, 1, 0) : 0;

        if (kind < sizeof(meaning) / sizeof(meaning[0]) && meaning[kind] > state) {
            state = meaning[kind];
            seconds = number(field(part, 2, 0));
            text_in(part, 3, caller);
            text_in(part, 4, name);
            text_in(part, 5, type);
        }
    }
    if (!state && !call.state && call.told) {
        return;
    }
    if (state != call.state) {
        say("call: %s", words[state]);              /* the caller is nobody's business */
    }
    call.state = state;
    call.told = true;
    control_tell(TELL_CALL, "call\t%s\t%s\t%s\t%s\t%d\t%s", words[state], name, caller, type, seconds,
                 handsfree == HANDSFREE_LINKED ? "radio" : "phone");
    session_sound_pause(PAUSE_CALL, state >= ACTIVE_CALL);
    if (state >= ACTIVE_CALL) {
        mic_open(false);                            /* it is for the assistant, not for calls */
    }
}

bool status_message(int ch, int number, const uint8_t *data, int size)
{
    In in = { data, data + size };

    if (ch == CH_PLAYING && number == PLAY_STATUS) {
        play_status(in);
    } else if (ch == CH_PLAYING && number == PLAY_TITLE) {
        play_title(in);
    } else if (ch == CH_PHONE && number == PHONE_STATUS) {
        phone_status(in);
    } else {
        return ch == CH_NAVIGATION && way_message(number, in);
    }
    return true;
}

void status_close(int ch)
{
    if (ch == CH_PLAYING && (play.state || play.told)) {
        memset(&play, 0, sizeof(play));
        tell_title();
        control_tell(TELL_PLAY, "play\tstopped\t0");
        play.told = false;
    }
    if (ch == CH_PHONE && call.state) {
        phone_status((In) { 0 });
        call.told = false;
    }
    if (ch == CH_NAVIGATION && way.state) {
        forget_way(NO_WAY, false);
        tell_way();
    }
}
