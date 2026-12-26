/*
 * An Android Auto receiver for the Uconnect VP4: what its parts know of each other.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef AA_H
#define AA_H
#include "../platform/platform.h"

/* Channels, as the receiver announces them to the phone */
enum { CH_CONTROL, CH_INPUT = CH_VIDEO + 1, CH_SENSOR, CH_MEDIA, CH_SPEECH, CH_SYSTEM, CH_MIC,
       CH_BLUETOOTH, CH_PLAYING, CH_NAVIGATION, CH_PHONE, CH_COUNT };
/* MEDIA, SPEECH and SYSTEM are played, MIC is recorded; all with 16 bits */
#define IS_SOUND(ch) ((ch) >= CH_MEDIA && (ch) <= CH_SYSTEM)

typedef struct Config {
    const char *cert, *key;     /* PEM files of this radio */
    const char *phone_ca;       /* PEM file: whom to trust with a phone's certificate */
    bool insecure;              /* for tests: every phone is taken. main() wants this or phone_ca */
    const char *bluetooth;      /* the radio's address, or a file with it; may be NULL */
} Config;
extern Config config;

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

/* ---- status.c ---- */
bool status_message(int ch, int number, const uint8_t *data, int size);     /* false: not known */
void status_close(int ch);                          /* the phone tells no more on this channel */
/* A call of the phone, the more urgent the higher */
typedef enum { NO_CALL, HELD_CALL, ACTIVE_CALL, INCOMING_CALL } Call;
Call status_call(void);
bool status_plays(void);                            /* the music */
Handsfree status_handsfree_now(void);              /* see platform.h */

#endif
