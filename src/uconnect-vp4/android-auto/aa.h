/*
 * An Android Auto receiver for the Uconnect VP4: what its parts know of each other.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef AA_H
#define AA_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The picture of Android Auto, and the part of it that is seen: as wide as the 4:3 screen, and above the radio's bar with
 * the buttons to its own pages. BAR_H: the radio's bar at the top, which the picture covers most of the time.
 */
enum { PICTURE_W = 800, PICTURE_H = 480, SCREEN_W = 640, SCREEN_H = 396, BAR_H = 42 };

/* Channels, as the receiver announces them to the phone */
enum { CH_CONTROL, CH_VIDEO, CH_INPUT, CH_SENSOR, CH_MEDIA, CH_SPEECH, CH_SYSTEM, CH_MIC, CH_COUNT };
/* The first three are played, the last is recorded; all with 16 bits */
#define IS_SOUND(ch) ((ch) >= CH_MEDIA && (ch) <= CH_SYSTEM)
static inline int sound_rate(int ch) { return ch == CH_MEDIA ? 48000 : 16000; }
static inline int sound_voices(int ch) { return ch == CH_MEDIA ? 2 : 1; }

typedef struct Config {
    const char *cert, *key;     /* PEM files of this radio */
    const char *phone_ca;       /* PEM file: whom to trust with a phone's certificate */
    bool insecure;              /* for tests: every phone is taken. main() wants this or phone_ca */
    const char *hook;           /* the program between this one and the radio, see control.c; may be NULL */
    bool verbose;
} Config;
extern Config config;

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* ---- a phone's two pipes: usb_qnx.c, or a socket for tests ---- */
typedef struct Link Link;
struct Link {
    int (*read)(Link *, uint8_t *, int);            /* what there is, at least one byte; 0 or less: the end */
    bool (*write)(Link *, const uint8_t *, int);    /* all of it */
};

int link_loop(const char *where);                   /* a session with each phone that comes; returns on errors only */

/* ---- session.c ---- */
void session_run(Link *link);                       /* until the phone goes */
/* From any thread, also without a session */
void session_ack(int ch);                           /* one message of video or sound is used up */
void session_touch(int action, int x, int y);       /* 0 down, 1 up, 2 moved; in the picture's coordinates */
void session_key(int code, bool down);
void session_mic(const int16_t *samples, int count);
void session_press(int code);                       /* a button of the car, pressed and released */
void session_page(bool on);                         /* the user has Android Auto's page before him, or another one */
void session_sound_ready(void);                     /* the radio plays our sound now */
void session_sound_lost(void);                      /* the user chose another source of sound */
void session_driving(bool on);                      /* the phone limits what a driver could be distracted by */
void session_night(bool on);

/* ---- what the platform does with it: none of these may wait for long ---- */
bool video_init(void);
void video_data(const uint8_t *data, int size);     /* answer with session_ack(CH_VIDEO) when it is decoded */
void video_show(bool on);                           /* Android Auto has something to show */
void video_allow(bool on);                          /* the radio does not need the screen: at first it does */
void video_bar(bool on);                            /* leave the radio's bar at the top free */
void video_end(void);                               /* the session is over */
void sound_start(int ch);
void sound_data(int ch, const uint8_t *data, int size);     /* also with session_ack(ch) */
void sound_stop(int ch);
void mic_open(bool on);

/* ---- control.c ---- */
bool control_init(void);
void control_end(void);
void control_sound(bool on);                        /* on: answers with session_sound_ready() */
void control_run(const char *what, const char *how);    /* the hook with these arguments, until it has ended */

/* ---- show.c: from any thread, at once ---- */
bool show_init(void);
void show_state(const char *state);                 /* one of the constants there */
void show_over(bool gone);                          /* the session is; @gone: the phone is unplugged */
void show_leave(void);

#endif
