/*
 * The receiver in the radio: who has the screen and the sound, between the phone's lists (session.c) and the radio's interface,
 * sources, buttons and camera (../platform). host.c is the same for tests.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Screen: our page of the interface is open, and the phone has the screen. The one brings the other:
 *   the user opens the page     the phone is asked to show itself, unless it has the screen
 *   the user leaves the page    the radio takes the screen
 *   the phone gives it back     the page closes: the phone has a button to the car's own screens
 *   the phone takes it while another page is open, as for a call      our page opens, and closes with it
 *   a camera                    the radio borrows the screen meanwhile. The window goes without that, see ../platform/control.c
 * Sound: the main sound for good is the radio's source "smartphone". The main sound for a while (a call, the assistant) goes
 * before the radio's source, and the second sound (a voice that shows the way) besides it.
 *
 * Everything here has session_lock().
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cp.h"

#ifndef WAITS                                       /* tests on a PC have another */
#define WAITS "/tmp/cp-waits"                       /* for ../platform/later.c: we see each phone that comes */
#endif
enum { KEY_PLAY = 126, KEY_ASSISTANT = 84 };        /* Android's numbers, as all that come from radio.lua */
enum { SILENCE_MS = 1000, PAGE_MS = 1500, SHOW_MS = 2000, LEAVE_MS = 10000, NO_CHIP = 3 };

static struct {
    const char *state;                              /* what the interface was told */
    bool page, camera, off, linked;                 /* the radio: our page is open; ...; a phone has calls over Bluetooth */
    bool screen, sound, lent;                       /* the phone has them */
    int paused;                                     /* why something of the radio goes before all sound; 0: nothing */
    bool kept;                                      /* our sound was the radio's source when that began */
    bool chosen;                                    /* the user wants our sound as the radio's source, whatever the phone does */
    bool starts;                                    /* the phone gets the key "play" when it is that */
    bool lost;                                      /* to another source: what the phone still sends would be heard beside that */
    Sound how;
    int64_t plays, beside;                          /* the main and the second sound are heard until then, or 0 */
    int64_t leaves;                                 /* the page was asked to close, and that counts until then; or 0 */
    int64_t page_due, show_due;                     /* when to look whether page and screen agree, or 0 */
} r = { .state = "none" };

/* ---- sound ---- */

static void sound_update(void)
{
    Sound how = r.paused ? r.kept ? SOUND_SOURCE : SOUND_OFF : r.sound && r.lent ? SOUND_ALONE :
                r.sound || r.chosen ? SOUND_SOURCE : r.beside ? SOUND_BESIDE : SOUND_OFF;

    if (how != r.how) {
        r.how = how;
        if (control_sound(how)) {
            session_sound_ready();                  /* there is no radio */
        }
    }
}

/* Title and time come by iAP2, in messages without a lawful source. So the interface only knows whether something is heard */
/* At the end of the session, or when the radio goes off, "paused" would count as the user's pause */
static void tell_play(void)
{
    control_tell(TELL_PLAY, "play\t%s\t0", r.off || !session_runs() ? "stopped" : r.sound && r.lent ? "lent" : r.plays ? "playing" : "paused");
}

void radio_sound(bool on, bool lent)
{
    say("sound is %s%s", on ? "the phone's" : "the radio's", lent ? " for a while" : "");
    if ((r.sound && r.lent) != (on && lent)) {      /* for a call or the assistant, whose sound comes the same way as music */
        r.plays = 0;
    }
    r.sound = on;
    r.lent = lent;
    tell_play();
    if (!on) {                                      /* the phone gives it back, or has lost it */
        r.chosen = r.starts = false;
    } else if (!r.starts) {
        r.lost = false;
    }
    sound_update();
}

bool radio_heard(int ch, const uint8_t *data, int size)
{
    if (ch == CH_MAIN) {
        bool news = !r.plays;
        if (r.lost) {
            return false;
        }
        r.plays = clock_ms() + SILENCE_MS;
        if (news) {
            tell_play();
        }
        return true;
    }
    /* The phone may keep this one open and send silence: the radio's source is not to be lowered for that */
    while (size && !*data) {
        data++;
        size--;
    }
    if (size) {
        r.beside = clock_ms() + SILENCE_MS;
        sound_update();
    }
    return true;
}

void session_sound_lost(void)
{
    session_lock(true);
    if (r.how == SOUND_SOURCE) {
        r.kept = r.chosen = r.starts = false;
        r.lost = true;
        sound_drop(CH_MAIN);
        session_transfer(false, TAKE, "source");
        sound_update();
        if (r.plays) {                              /* no longer: otherwise the next "play" would be one too many for a second */
            r.plays = 0;
            tell_play();
        }
    }
    session_lock(false);
}

static void press(int code)
{
    session_key(code, true);
    session_key(code, false);
}

/* There is only one button for play and pause */
static void play(void)
{
    if (!r.plays) {
        press(KEY_PLAY_PAUSE);
    }
}

/* The radio first: from a stick as its source to us it would be heard with the phone for a while. If the phone does not play then it is
   the radio's source all the same, and pauses, as a stick would */
static void choose(void)
{
    r.chosen = r.starts = true;
    session_transfer(false, GIVE_BACK, "source");
    sound_update();
}

/* The phone does not wait for it, only what choose() has begun */
void session_sound_ready(void)
{
    session_lock(true);
    if (r.starts && r.how == SOUND_SOURCE) {
        r.starts = r.lost = false;
        play();
    }
    session_lock(false);
}

void session_sound_chosen(void)
{
    session_lock(true);
    if (session_runs() && r.how != SOUND_SOURCE && !r.paused) {
        choose();
    }
    session_lock(false);
}

void session_sound_pause(int why, bool on)
{
    int before;

    session_lock(true);
    before = r.paused;
    r.paused = on ? before | why : before & ~why;
    if (!before != !r.paused) {
        r.kept = r.paused && r.how == SOUND_SOURCE;
        session_transfer(false, r.paused ? BORROW : BRING_BACK, "busy");
        sound_update();
    }
    session_lock(false);
}

/* ---- screen ---- */

void radio_screen(bool on, bool by_phone)
{
    say("screen is %s%s", on ? "the phone's" : "the radio's", by_phone ? "" : ", as the radio wants");
    r.screen = on;
    if (by_phone) {                                 /* the page follows, and needs a moment for it */
        r.show_due = 0;
        r.page_due = r.page_due ? clock_ms() + PAGE_MS : 0;
    }
    if (!on && by_phone && r.page && session_runs()) {
        r.leaves = clock_ms() + LEAVE_MS;           /* a radio that is busy takes some seconds */
        control_tell(TELL_VOICE, "voice\tleave");   /* not show_leave(): that one could come after the next "yes" */
    } else if (!on || (by_phone && !r.page)) {
        control_tell(TELL_VOICE, "voice\t%s", on ? "yes" : "no");
    } else if (r.page) {
        control_tell(TELL_VOICE, "voice\there");    /* instead of a "leave" that is still on its way */
    }
}

/* Page and screen agree again, some time after both could change by themselves */
static void screen_look(void)
{
    if (r.camera || !session_runs()) {
        return;
    }
    if (r.page && !r.screen) {
        session_show();
    } else if (!r.page && r.screen) {
        session_transfer(true, TAKE, "page");
    }
}

void session_page(bool on)
{
    session_lock(true);
    if (on != r.page) {
        bool asked = !on && r.leaves > clock_ms();

        r.page = on;
        r.leaves = 0;
        if (asked && r.screen && session_runs()) {  /* the phone has taken the screen again meanwhile: not the user has left */
            control_tell(TELL_VOICE, "voice\tyes");
            say("the page closes late, and opens again");
        } else if (!r.page_due) {                   /* the camera has gone, and its page only goes: see session_camera() */
            screen_look();
        }
        if (!on && !r.screen) {
            control_tell(TELL_VOICE, "voice\tno");  /* the "leave" is done, and is not to be told again */
        }
    }
    session_lock(false);
}

void session_camera(bool on)
{
    session_lock(true);
    if (on != r.camera) {
        r.camera = on;
        r.page_due = on ? 0 : clock_ms() + PAGE_MS;
        session_transfer(true, on ? BORROW : BRING_BACK, "camera");
        net_wake();
    }
    session_lock(false);
}

void video_size(int w, int h) { say("video of %dx%d", w, h); }

/* ---- buttons ---- */

void session_press(int code)
{
    session_lock(true);
    if (!session_runs()) {
        code = 0;
    }
    switch (code) {
    case KEY_PLAY:
        if (r.how != SOUND_SOURCE && !r.paused) {
            choose();
        } else if (!r.starts) {
            play();
        }
        break;
    case KEY_PLAY_PAUSE:
        press(code);
        break;
    case KEY_NEXT: case KEY_PREVIOUS:
        if (r.how == SOUND_SOURCE) {                /* otherwise they are for the radio's own source */
            press(code);
        }
        break;
    case KEY_CALL: case KEY_HANG_UP:
        press(code);
        break;
    case KEY_ASSISTANT:
        say("the button for the assistant: how to tell the phone is not known, see CARPLAY.md");
        break;
    }
    session_lock(false);
}

/* One button takes a call and ends it. A call is what has the microphone and says so; one that rings has neither */
void session_phone(PhoneButton button)
{
    session_lock(true);
    if (session_runs() && !r.linked) {
        bool call = !strcmp(session_sound_kind(CH_MAIN), "telephony");
        press(button == PHONE_END || (button == PHONE_BUTTON && call) ? KEY_HANG_UP : KEY_CALL);
    }
    session_lock(false);
}

void status_handsfree(Handsfree how)
{
    session_lock(true);
    r.linked = how == HANDSFREE_LINKED;
    session_lock(false);
}

/* How a phone is told of these has no lawful source: see CARPLAY.md, "Where the sources end" */
void session_guidance(void) { }
void session_driving(bool on) { }
void session_night(bool on) { }

/* ---- the session ---- */

void radio_state(const char *state)
{
    if (strcmp(state, "unplugged") || strcmp(r.state, "none")) {    /* an iPhone that was only an iPod until now is no news */
        r.state = state;
        show_state(state);
    }
}

bool radio_turn(void) { return turn_take(); }

void radio_free(int bus, int device)
{
    char where[16];

    snprintf(where, sizeof(where), "%02x:%02x", bus, device);
    control_run("free", where);
}

void radio_session(bool on)
{
    if (on) {
        radio_state("running");
        control_tell(TELL_TITLE, "title\t\t\t\t\t\t0");
        r.show_due = clock_ms() + SHOW_MS;          /* it takes the screen by itself, or is asked to */
    } else {
        r.plays = r.beside = r.show_due = 0;
        r.kept = r.chosen = r.starts = r.lost = false;
        sound_update();
        if (!strcmp(r.state, "running")) {
            radio_state("ended");
        }
    }
    tell_play();
}

void session_end(void) { role_end("ended"); }

void session_again(void)
{
    session_lock(true);
    if (!r.off && !session_runs()) {
        if (role_runs()) {                          /* the phone itself has ended it, and is still in our network */
            net_invite();
        } else {
            role_again();
        }
    }
    session_lock(false);
}

void session_power(bool on)
{
    session_lock(true);
    if (on == r.off) {
        r.off = !on;
        role_allow(on);
        if (on) {
            role_again();
        } else {
            role_end("ended");
        }
    }
    session_lock(false);
}

/* ---- the loop ---- */

static int left(int64_t due, int next)
{
    int ms = due ? due - clock_ms() : -1;
    return !due || (next >= 0 && next < ms) ? next : ms < 0 ? 0 : ms;
}

static bool over(int64_t *due)
{
    if (!*due || clock_ms() < *due) {
        return false;
    }
    *due = 0;
    return true;
}

static int look(void)
{
    static bool ready;

    if (!ready) {
        int f = open(WAITS, O_WRONLY | O_CREAT, 0644);
        close(f);
        ready = true;
    }
    if (over(&r.plays)) {
        tell_play();
    }
    if (over(&r.beside)) {
        sound_update();
    }
    if (over(&r.page_due) || over(&r.show_due)) {
        screen_look();
    }
    return left(r.plays, left(r.beside, left(r.page_due, left(r.show_due, -1))));
}

int platform_loop(const char *where)
{
    config.width = PICTURE_W;                       /* what the window is made for */
    config.height = PICTURE_H;
    unlink(WAITS);
    return show_init() && control_init() ? loop_run(where, -1, NULL, look) : 1;
}

int platform_no_chip(void)
{
    if (show_init()) {
        show_state("nochip");
        show_end();
    }
    return NO_CHIP;
}
