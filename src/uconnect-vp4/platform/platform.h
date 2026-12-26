/*
 * What an Android Auto receiver and a CarPlay receiver have in common in the VP4: the window with the picture, touch, sound, the
 * microphone, the car's buttons, the camera, and the messages to the radio's interface.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each receiver is a program of its own that is built with these files (../android-auto, ../carplay). It brings the functions
 * "from the platform" below; the others are here.
 */
#ifndef PLATFORM_H
#define PLATFORM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Platform {
    const char *name;           /* of the window */
    const char *phone;          /* whose phones it is for, "android" or "apple": the hook finds it in PHONE */
    const char *hook;           /* the program between this one and the radio, see control.c; may be NULL */
    const char *turns;          /* folder where the two receivers see whose turn it is, see turn.c; NULL: there is only one */
    bool cropped;               /* only the middle of the picture is seen, dot by dot; otherwise all of it, scaled */
    bool verbose;
} Platform;
extern Platform platform;       /* set by main() */

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* The picture of the phone, and the window for it: above the radio's bar with the buttons to its own pages */
enum { PICTURE_W = 800, PICTURE_H = 480, WINDOW_W = 640, WINDOW_H = 396 };

/* Channels of video and sound. The sounds have the numbers from CH_VIDEO + 1 on that the receiver gives them */
enum { CH_VIDEO = 1, CHANNELS = 16 };

/* ---- from the platform to the receiver's session ---- */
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
void session_page(bool on);                         /* the user has the phone's page before him, or another one */
void session_sound_ready(void);                     /* the radio plays our sound now */
void session_sound_lost(void);                      /* the user chose another source of sound */
void session_sound_chosen(void);                    /* the user chose ours */
void session_sound_pause(int why, bool on);         /* something of the radio goes before all other sound */
enum { PAUSE_RADIO = 1, PAUSE_CALL = 2 };
void session_guidance(void);                        /* the radio's own navigation begins to guide */
void session_driving(bool on);                      /* the phone limits what a driver could be distracted by */
void session_night(bool on);
void session_camera(bool on);                       /* a camera of the car has the screen. The window is hidden without this */
void session_picture_lost(void);                    /* the decoder could not use a part of the video */
typedef enum { HANDSFREE_NONE, HANDSFREE_HERE, HANDSFREE_LINKED } Handsfree;
void status_handsfree(Handsfree how);               /* can a call be spoken over the radio's own Bluetooth, hands-free? */
int sound_rate(int ch);                             /* asked when the sound begins; all with 16 bits */
int sound_voices(int ch);
int mic_rate(void);

/* ---- what the platform does with it: none of these may wait for long ---- */
bool video_init(void);
void video_data(const uint8_t *data, int size);     /* answer with session_ack(CH_VIDEO) when it is decoded */
void video_show(bool on);                           /* the phone has something to show */
void video_allow(bool on);                          /* the radio does not need the screen: at first it does */
void video_bar(bool on);                            /* leave the radio's bar at the top free */
void video_end(void);                               /* the session is over */
void sound_start(int ch);
void sound_data(int ch, const uint8_t *data, int size);     /* also with session_ack(ch), and in this machine's order */
void sound_stop(int ch);
void sound_drop(int ch);                            /* it is not to be heard any more, also not what is still waiting */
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
void show_end(void);                                /* waits until the interface knows the last state */
void show_state(const char *state);                 /* one of the words there */
bool show_runs(void);                               /* did the last one get as far as "running"? */
void show_leave(void);

/* ---- turn.c ---- */
bool turn_take(void);                               /* before a phone is asked for anything; false: the other receiver has one. Again
                                                       and again is no harm. Takes 0.2 s at most */
void turn_leave(void);                              /* show_state() does it with each state in which a phone needs us no more */

#endif
