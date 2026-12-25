/*
 * An Android Auto receiver for the Uconnect VP4: what its parts know of each other.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef AA_H
#define AA_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The picture of Android Auto, and the window for it: above the radio's bar with the buttons to its own pages */
enum { PICTURE_W = 800, PICTURE_H = 480, WINDOW_W = 640, WINDOW_H = 396 };

/* Channels, as the receiver announces them to the phone */
enum { CH_CONTROL, CH_VIDEO, CH_INPUT, CH_SENSOR, CH_MEDIA, CH_SPEECH, CH_SYSTEM, CH_MIC,
       CH_BLUETOOTH, CH_PLAYING, CH_NAVIGATION, CH_PHONE, CH_COUNT };
/* MEDIA, SPEECH and SYSTEM are played, MIC is recorded; all with 16 bits */
#define IS_SOUND(ch) ((ch) >= CH_MEDIA && (ch) <= CH_SYSTEM)
static inline int sound_rate(int ch) { return ch == CH_MEDIA ? 48000 : 16000; }
static inline int sound_voices(int ch) { return ch == CH_MEDIA ? 2 : 1; }

typedef struct Config {
    const char *cert, *key;     /* PEM files of this radio */
    const char *phone_ca;       /* PEM file: whom to trust with a phone's certificate */
    bool insecure;              /* for tests: every phone is taken. main() wants this or phone_ca */
    const char *bluetooth;      /* the radio's address, or a file with it; may be NULL */
    const char *hook;           /* the program between this one and the radio, see control.c; may be NULL */
    bool cropped;               /* only the middle of the picture is seen, dot by dot; otherwise all of it, scaled */
    bool verbose;
} Config;
extern Config config;

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* ---- a phone's two pipes: usb_qnx.c, or a socket for tests ---- */
typedef struct Link Link;
struct Link {
    int (*read)(Link *, uint8_t *, int);            /* what there is, at least one byte; 0 or less: the end */
    bool (*write)(Link *, const uint8_t *, int);    /* all of it, or false after some seconds */
    void (*stop)(Link *);                           /* from another thread: read ends now */
};

int link_loop(const char *where);                   /* a session with each phone that comes; returns on errors only */
void link_again(void);                              /* from any thread: another session with the phone that is still there, also if
                                                       the last one is just ending */

/* ---- session.c ---- */
/* Until the phone goes, one of both sides says goodbye, or the phone does not answer or makes no sense */
typedef enum { END_GONE, END_GOODBYE, END_BROKEN } End;
End session_run(Link *link);
/* From any thread, also without a session */
void session_end(void);                             /* say goodbye to the phone */
void session_again(void);                           /* the user wants a session, if there is none */
void session_power(bool on);                        /* off: goodbye, and no session until the radio is on again */
void session_ack(int ch);                           /* one message of video or sound is used up */
void session_touch(int action, int x, int y);       /* 0 down, 1 up, 2 moved; in the picture's coordinates */
void session_key(int code, bool down);
void session_mic(const int16_t *samples, int count);
void session_press(int code);                       /* a button of the car, pressed and released */
typedef enum { PHONE_BUTTON, PHONE_ACCEPT, PHONE_END } PhoneButton;
void session_phone(PhoneButton button);             /* for a call */
void session_page(bool on);                         /* the user has Android Auto's page before him, or another one */
void session_sound_ready(void);                     /* the radio plays our sound now */
void session_sound_lost(void);                      /* the user chose another source of sound */
void session_sound_chosen(void);                    /* the user chose ours */
void session_sound_pause(int why, bool on);         /* something of the radio goes before all other sound */
enum { PAUSE_RADIO = 1, PAUSE_CALL = 2 };
void session_guidance(void);                        /* the radio's own navigation begins to guide */
void session_driving(bool on);                      /* the phone limits what a driver could be distracted by */
void session_night(bool on);

/* ---- status.c ---- */
bool status_message(int ch, int number, const uint8_t *data, int size);     /* false: not known */
void status_close(int ch);                          /* the phone tells no more on this channel */
/* A call of the phone, the more urgent the higher; and can one be spoken over the radio's own Bluetooth, hands-free? */
typedef enum { NO_CALL, HELD_CALL, ACTIVE_CALL, INCOMING_CALL } Call;
typedef enum { HANDSFREE_NONE, HANDSFREE_HERE, HANDSFREE_LINKED } Handsfree;
Call status_call(void);
void status_handsfree(Handsfree how);
Handsfree status_handsfree_now(void);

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
/* What the radio plays: its own source; our sound as its source; ours for a short while instead of its source, or besides it.
   When it does, all but the first answer with session_sound_ready(), or true at once. This one calls nothing of session.c */
typedef enum { SOUND_OFF, SOUND_SOURCE, SOUND_ALONE, SOUND_BESIDE } Sound;
bool control_sound(Sound how);
void control_run(const char *what, const char *how);    /* the hook with these arguments, until it has ended */
/* One line for the car's displays. Of each kind only the latest counts, and they are told in this order */
enum { TELL_FOCUS, TELL_GUIDE, TELL_TURN, TELL_DISTANCE, TELL_GOAL, TELL_CALL, TELL_VOICE, TELL_BATTERY, TELL_TITLE, TELL_PLAY, TELL_COUNT };
void control_tell(int kind, const char *format, ...) __attribute__((format(printf, 2, 3)));

/* ---- show.c: from any thread, at once ---- */
bool show_init(void);
void show_state(const char *state);                 /* one of the words there */
bool show_runs(void);                               /* did the last one get as far as "running"? */
void show_leave(void);

#endif
