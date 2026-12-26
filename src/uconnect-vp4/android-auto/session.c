/*
 * One Android Auto session, from the version request to the end: frames, TLS, channels.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Google does not publish this protocol. Message numbers and fields are those that open source receivers describe
 * (https://github.com/f1xpl/aasdk); no code is from there.
 *
 *   frame:   channel, flags, length (2 bytes, big endian), with FIRST and no LAST the message's length (4 bytes), data
 *   message: its number (2 bytes), then a protobuf or media data. Encrypted frames hold TLS records.
 */
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "aa.h"
#include "proto.h"

enum { FIRST = 1, LAST = 2, CONTROL = 4, ENCRYPTED = 8 };
enum {
    VERSION_REQUEST = 1, VERSION_RESPONSE, HANDSHAKE, AUTH_COMPLETE, DISCOVERY_REQUEST, DISCOVERY_RESPONSE,
    OPEN_REQUEST, OPEN_RESPONSE, CLOSE, PING_REQUEST = 11, PING_RESPONSE, NAVIGATION_REQUEST, NAVIGATION_RESPONSE,
    SHUTDOWN_REQUEST, SHUTDOWN_RESPONSE, VOICE_REQUEST, SOUND_FOCUS_REQUEST, SOUND_FOCUS_RESPONSE, BATTERY = 23,
    MEDIA_TIMED = 0, MEDIA = 1,
    AV_SETUP_REQUEST = 0x8000, AV_START, AV_STOP, AV_SETUP_RESPONSE, AV_ACK, MIC_REQUEST, MIC_RESPONSE,
    VIDEO_FOCUS_REQUEST, VIDEO_FOCUS,
    INPUT_EVENT = 0x8001, BINDING_REQUEST, BINDING_RESPONSE,
    SENSOR_REQUEST = 0x8001, SENSOR_RESPONSE, SENSOR_EVENT,
    WAY_START = 0x8001, PAIRING_REQUEST = 0x8001, PAIRING_RESPONSE,
};
enum { KEY_CALL = 5, KEY_END_CALL, KEY_NEXT = 87, KEY_PREVIOUS, KEY_PLAY = 126 };       /* Android's codes */
enum { SENSOR_NIGHT = 10, SENSOR_DRIVING = 13, NO_SUCH_SENSOR = -9 };
/* What a driver may not have. Voice stays: 4 would forbid it */
enum { NO_VIDEO = 1, NO_KEYBOARD = 2, NO_SETTINGS = 8, SHORT_MESSAGES = 16 };
enum { FRAME_MAX = 0x4000, MESSAGE_MAX = 4 << 20, UNACKED = 4 };
enum { TICK_MS = 200, PING_SECONDS = 5, PINGS = 3, GOODBYE_MS = 1000 };     /* three pings without an answer: nobody is there */
enum { NEW, SHAKING, SECURED };
enum { DENSITY = 140 };
enum { THE_RADIO = 1, THE_PHONE };                  /* who guides */

static struct {
    Link *link;                     /* NULL: no session */
    SSL *ssl;
    BIO *in, *out;
    int state;
    bool failed, has_video, voice;
    bool video_ready;               /* the phone may be told whether its picture is seen */
    bool ending;                    /* the goodbye is on its way */
    bool gone;                      /* the link has ended by itself */
    volatile bool goodbye;          /* one side has said it: nothing more is sent */
    volatile int silent;            /* ticks since the phone's last message */
    bool wants_driving, wants_night;        /* the phone asked for these sensors */
    int guide;                      /* who shows the way, 0: nobody has asked */
    struct { uint8_t *data; int size, room; bool open; int32_t av_session; } ch[CH_COUNT];
    uint8_t buffer[FRAME_MAX * 2];
    int at, have;
} s;
/* "sending" keeps the order of frames and guards s.link; "tls" guards the SSL object, and is never held in a link's functions */
static pthread_mutex_t sending = PTHREAD_MUTEX_INITIALIZER, tls = PTHREAD_MUTEX_INITIALIZER;

/* Is Android Auto's page open in the radio's interface? Also without a session */
static bool page;
static pthread_mutex_t seeing = PTHREAD_MUTEX_INITIALIZER;

/* The sound: what the radio was asked for, the answer that the phone gets when it is so (0: none), and why it has to wait.
   From several threads: "sounding" guards it, and keeps the order of what the phone is told */
static struct {
    Sound how;
    int grant, paused;              /* a set of PAUSE_... */
    bool unasked, waits;            /* the grant is no answer; the phone wants to play for long after the pause */
    volatile bool lost;             /* to another source: what the phone still sends of its music would be heard beside that */
} sound;
static pthread_mutex_t sounding = PTHREAD_MUTEX_INITIALIZER;

/* The car's state, also without a session. "telling" keeps an older state from being told after a newer one */
static bool driving, night;
static pthread_mutex_t telling = PTHREAD_MUTEX_INITIALIZER;

/* ---- sending ---- */

static void tls_error(const char *what)
{
    char text[200];
    unsigned long e = ERR_get_error();

    ERR_error_string_n(e, text, sizeof(text));
    say("%s: %s", what, e ? text : "no reason given");
}

/* With "sending" held. One frame of at most FRAME_MAX bytes of the message */
static bool send_frame(int ch, int flags, const uint8_t *data, int size, int whole)
{
    static uint8_t frame[8 + FRAME_MAX + 1024];     /* TLS adds less than 100 bytes */
    int head = (flags & (FIRST | LAST)) == FIRST ? 8 : 4, n = size;

    if (flags & ENCRYPTED) {
        pthread_mutex_lock(&tls);
        bool ok = SSL_write(s.ssl, data, size) == size;
        n = ok ? BIO_read(s.out, frame + head, sizeof(frame) - head) : -1;
        ok = ok && BIO_ctrl_pending(s.out) == 0;
        if (!ok) {
            tls_error("cannot encrypt");
        }
        pthread_mutex_unlock(&tls);
        if (!ok) {
            return false;
        }
    } else {
        memcpy(frame + head, data, size);
    }
    frame[0] = ch;
    frame[1] = flags;
    frame[2] = n >> 8;
    frame[3] = n;
    if (head == 8) {
        frame[4] = whole >> 24;
        frame[5] = whole >> 16;
        frame[6] = whole >> 8;
        frame[7] = whole;
    }
    return s.link->write(s.link, frame, head + n);
}

static void send_message(int ch, int flags, int number, const void *data, int size)
{
    uint8_t small[1200], *m = size + 2 <= (int)sizeof(small) ? small : malloc(size + 2);

    if (!m) {
        return;
    }
    m[0] = number >> 8;
    m[1] = number;
    memcpy(m + 2, data, size);
    size += 2;
    pthread_mutex_lock(&sending);
    if (s.link && !s.failed && (!s.goodbye || number == SHUTDOWN_RESPONSE) && (s.state == SECURED || !(flags & ENCRYPTED))) {
        s.goodbye = s.goodbye || (!ch && (number == SHUTDOWN_REQUEST || number == SHUTDOWN_RESPONSE));
        for (int at = 0, n; at < size; at += n) {
            n = size - at > FRAME_MAX ? FRAME_MAX : size - at;
            if (!send_frame(ch, flags | (at ? 0 : FIRST) | (at + n == size ? LAST : 0), m + at, n, size)) {
                s.failed = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&sending);
    if (m != small) {
        free(m);
    }
}

static void send_out(int ch, int number, const Out *o) { send_message(ch, ENCRYPTED, number, o->data, o->size); }

static void send_status(int ch, int flags, int number, int status)
{
    Out o = { .size = 0 };
    put_number(&o, 1, status);
    send_message(ch, flags | ENCRYPTED, number, o.data, o.size);
}

static uint64_t microseconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}

void session_ack(int ch)
{
    Out o = { .size = 0 };
    put_number(&o, 1, (int64_t)s.ch[ch].av_session);
    put_number(&o, 2, 1);
    send_out(ch, AV_ACK, &o);
}

void session_touch(int action, int x, int y)
{
    Out point = { .size = 0 }, touch = { .size = 0 }, o = { .size = 0 };

    if (!s.ch[CH_INPUT].open || x < 0 || y < 0) {
        return;
    }
    put_number(&point, 1, x);
    put_number(&point, 2, y);
    put_number(&point, 3, 0);
    put_message(&touch, 1, &point);
    put_number(&touch, 2, 0);
    put_number(&touch, 3, action);
    put_number(&o, 1, microseconds());
    put_message(&o, 3, &touch);
    send_out(CH_INPUT, INPUT_EVENT, &o);
}

void session_key(int code, bool down)
{
    Out key = { .size = 0 }, keys = { .size = 0 }, o = { .size = 0 };

    if (!s.ch[CH_INPUT].open) {
        return;
    }
    put_number(&key, 1, code);
    put_number(&key, 2, down);
    put_number(&key, 3, 0);
    put_number(&key, 4, 0);
    put_message(&keys, 1, &key);
    put_number(&o, 1, microseconds());
    put_message(&o, 4, &keys);
    send_out(CH_INPUT, INPUT_EVENT, &o);
}

void session_mic(const int16_t *samples, int count)
{
    uint8_t m[8 + 2 * 2048];
    uint64_t t = microseconds();

    if (!s.ch[CH_MIC].open || count > 2048) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        m[i] = t >> (56 - 8 * i);
    }
    memcpy(m + 8, samples, 2 * count);
    send_message(CH_MIC, ENCRYPTED, MEDIA_TIMED, m, 8 + 2 * count);
}

/* Whoever calls this holds "seeing". The picture first: a phone that hangs can hold up the message for seconds */
static void video_focus(bool on, bool unrequested)
{
    Out o = { .size = 0 };

    s.has_video = on;
    video_show(on);
    put_number(&o, 1, on ? 1 : 2);
    put_number(&o, 2, unrequested);
    send_out(CH_VIDEO, VIDEO_FOCUS, &o);
}

void session_page(bool on)
{
    pthread_mutex_lock(&seeing);
    page = on;
    if (s.video_ready && s.has_video != on) {
        video_focus(on, true);
    }
    pthread_mutex_unlock(&seeing);
}

/* The phone does not need to know of the camera, and there is no request for a whole picture */
void session_camera(bool on) { }
void session_picture_lost(void) { }

void session_press(int code)
{
    bool track = code == KEY_NEXT || code == KEY_PREVIOUS;

    if (!track || sound.how == SOUND_SOURCE) {                    /* otherwise they are for the radio's own source */
        session_key(code, true);
        session_key(code, false);
    }
}

/* One button takes a call and ends it. If the radio has the call itself, over Bluetooth, it does so without us */
void session_phone(PhoneButton button)
{
    Call call = status_call();

    if (status_handsfree_now() == HANDSFREE_LINKED || call < ACTIVE_CALL) {
        return;
    }
    if (call == INCOMING_CALL && button != PHONE_END) {
        session_press(KEY_CALL);
    } else if (button != PHONE_ACCEPT) {
        session_press(KEY_END_CALL);
    }
}

/* The phone asks for the sound with the first four, and is told one of the others */
enum { FOCUS_LONG = 1, FOCUS_SHORT, FOCUS_ANNOUNCE, FOCUS_RELEASE };
enum { HAS_ALL = 1, HAS_SHORT, HAS_NONE, HAS_PAUSE = 5, HAS_ANNOUNCE = 7 };

static void sound_focus(int state, bool unrequested)
{
    Out o = { .size = 0 };
    put_number(&o, 1, state);
    put_number(&o, 2, unrequested);
    send_message(CH_CONTROL, ENCRYPTED, SOUND_FOCUS_RESPONSE, o.data, o.size);
}

/* All of the following with "sounding" held: two threads would otherwise leave the radio with the older of two wishes */
static void sound_ready(void)
{
    if (sound.grant && !sound.paused) {
        sound_focus(sound.grant, sound.unasked);
        sound.grant = 0;
    }
}

static void sound_tell(void)
{
    if (control_sound(sound.how)) {
        sound_ready();
    }
}

static void sound_get(Sound how, int grant, bool unasked)
{
    sound.how = how;
    sound.grant = grant;
    sound.unasked = unasked;
    sound.lost = sound.lost && how == SOUND_OFF;
}

static void sound_request(int what)
{
    Sound how = what == FOCUS_LONG ? SOUND_SOURCE : what == FOCUS_SHORT ? SOUND_ALONE : SOUND_BESIDE;

    if (what == FOCUS_RELEASE) {
        sound_get(SOUND_OFF, 0, false);
        sound.waits = false;
        sound_focus(HAS_NONE, false);
    } else if (sound.paused) {
        /* A short sound would come too late afterwards. So it gets nothing, not a pause that nobody ends */
        sound.waits = sound.waits || what == FOCUS_LONG;
        sound_focus(sound.waits ? HAS_PAUSE : HAS_NONE, false);
    } else {
        /* While our sound is the source, the phone mixes a short one with it by itself */
        sound_get(sound.how == SOUND_SOURCE ? SOUND_SOURCE : how,
                  what == FOCUS_LONG ? HAS_ALL : what == FOCUS_SHORT ? HAS_SHORT : HAS_ANNOUNCE, false);
    }
}

/* The radio takes a second to change its source: with the answer before that, the start of the sound would be lost */
void session_sound_ready(void)
{
    pthread_mutex_lock(&sounding);
    sound_ready();
    pthread_mutex_unlock(&sounding);
}

void session_sound_lost(void)
{
    pthread_mutex_lock(&sounding);
    if (sound.how == SOUND_SOURCE) {
        sound_get(SOUND_OFF, 0, false);
        sound.waits = false;
        sound.lost = true;
        sound_drop(CH_MEDIA);
        sound_tell();
        sound_focus(HAS_NONE, true);
    }
    pthread_mutex_unlock(&sounding);
}

void session_sound_chosen(void)
{
    bool new;

    pthread_mutex_lock(&sounding);
    if ((new = s.state == SECURED && sound.how != SOUND_SOURCE)) {
        sound_get(SOUND_SOURCE, HAS_ALL, true);
        sound_tell();
    }
    pthread_mutex_unlock(&sounding);
    if (new && !status_plays()) {                                 /* the sound alone does not start a player that was stopped */
        session_key(KEY_PLAY, true);
        session_key(KEY_PLAY, false);
    }
}

/* The session is over: the radio gets its own sound back, and nothing waits any more */
static void sound_over(void)
{
    pthread_mutex_lock(&sounding);
    sound_get(SOUND_OFF, 0, false);
    sound.waits = sound.lost = false;
    sound_tell();
    pthread_mutex_unlock(&sounding);
}

void session_sound_pause(int why, bool on)
{
    int before;

    pthread_mutex_lock(&sounding);
    before = sound.paused;
    sound.paused = on ? before | why : before & ~why;
    if (!before == !sound.paused || s.state != SECURED) {
        pthread_mutex_unlock(&sounding);
        return;
    }
    if (on) {
        if (sound.how != SOUND_OFF) {
            sound.waits = sound.how == SOUND_SOURCE;
            sound_focus(sound.waits ? HAS_PAUSE : HAS_NONE, true);
        }
        sound_get(sound.how == SOUND_SOURCE ? SOUND_SOURCE : SOUND_OFF, 0, false);
    } else if (sound.waits) {
        sound.waits = false;
        sound_get(SOUND_SOURCE, HAS_ALL, true);
    }
    sound_tell();
    pthread_mutex_unlock(&sounding);
}

/* ---- Bluetooth: only so far that the phone knows whom to pair with ---- */

/* The radio's address as AA:BB:CC:DD:EE:FF. A file has the digits without colons, and there is always one: then the radio's
   Bluetooth has to run too */
static bool bluetooth_address(char to[18])
{
    char digits[13] = "", *at = to;
    FILE *f;

    if (!config.bluetooth) {
        return false;
    }
    if (config.bluetooth[0] != '/') {
        snprintf(to, 18, "%s", config.bluetooth);
        return true;
    }
    if (status_handsfree_now() == HANDSFREE_NONE || !(f = fopen(config.bluetooth, "r"))) {
        return false;
    }
    if (!fgets(digits, sizeof(digits), f)) {
        digits[0] = 0;
    }
    fclose(f);
    if (strspn(digits, "0123456789abcdefABCDEF") != 12) {
        return false;
    }
    for (int i = 0; i < 12; i++) {
        *at++ = digits[i];
        *at++ = ':';
        at -= !(i & 1);
    }
    to[17] = 0;
    return true;
}

static void pairing_message(int number)
{
    enum { NOT_NOW = -10, NONE_HERE = -11 };
    Handsfree how = status_handsfree_now();
    Out o = { .size = 0 };

    if (number != PAIRING_REQUEST) {
        return;                                     /* we send no numbers to compare: the phone has nothing to say to them */
    }
    say("the phone wants to pair over Bluetooth: %s", how == HANDSFREE_LINKED ? "it is" : how ? "not now" : "there is none");
    put_number(&o, 1, how == HANDSFREE_LINKED ? 0 : (uint64_t)(int64_t)(how ? NOT_NOW : NONE_HERE));
    put_number(&o, 2, how == HANDSFREE_LINKED);
    send_out(CH_BLUETOOTH, PAIRING_RESPONSE, &o);
}

/* ---- what the radio offers ---- */

static void put_channel(Out *all, int ch, int kind, const Out *what)
{
    Out o = { .size = 0 };
    put_number(&o, 1, ch);
    put_message(&o, kind, what);
    put_message(all, 1, &o);
}

int sound_rate(int ch) { return ch == CH_MEDIA ? 48000 : 16000; }
int sound_voices(int ch) { return ch == CH_MEDIA ? 2 : 1; }
int mic_rate(void) { return 16000; }

static void put_sound(Out *o, int number, int ch)
{
    Out c = { .size = 0 };
    put_number(&c, 1, ch == CH_MIC ? mic_rate() : sound_rate(ch));
    put_number(&c, 2, 16);
    put_number(&c, 3, ch == CH_MIC ? 1 : sound_voices(ch));
    put_message(o, number, &c);
}

static void send_discovery(void)
{
    /* the buttons that a phone may ask for: Android's key codes */
    static const int keys[] = { 3, 4, 5, 6, 0x13, 0x14, 0x15, 0x16, 0x17, 0x54, 0x55, 0x57, 0x58, 0x7e, 0x7f };
    Out all = { .size = 0 }, video = { .size = 0 }, mode = { .size = 0 }, input = { .size = 0 },
        size = { .size = 0 }, sensors = { .size = 0 }, mic = { .size = 0 }, way = { .size = 0 };
    char address[18];

    put_number(&mode, 1, 1);                        /* 800x480 */
    put_number(&mode, 2, 2);                        /* 30 a second; 1 would be 60 */
    /* Columns and rows that nobody sees, half on each side. And dots an inch, which say how large things are drawn: more of
       them if the picture is made smaller, so that things are as large as before */
    put_number(&mode, 3, platform.cropped ? PICTURE_W - WINDOW_W : 0);
    put_number(&mode, 4, platform.cropped ? PICTURE_H - WINDOW_H : 0);
    put_number(&mode, 5, platform.cropped ? DENSITY : DENSITY * PICTURE_W / WINDOW_W);
    put_number(&video, 1, 3);                       /* video */
    put_message(&video, 4, &mode);
    put_number(&video, 5, 1);                       /* also during a call */
    put_channel(&all, CH_VIDEO, 3, &video);

    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
        put_number(&input, 1, keys[i]);
    }
    put_number(&size, 1, PICTURE_W);
    put_number(&size, 2, PICTURE_H);
    put_message(&input, 2, &size);
    put_channel(&all, CH_INPUT, 4, &input);

    for (int i = 0; i < 2; i++) {
        Out sensor = { .size = 0 };
        put_number(&sensor, 1, i ? SENSOR_NIGHT : SENSOR_DRIVING);
        put_message(&sensors, 1, &sensor);
    }
    put_channel(&all, CH_SENSOR, 2, &sensors);

    for (int ch = CH_MEDIA; ch <= CH_SYSTEM; ch++) {
        Out sound = { .size = 0 };
        put_number(&sound, 1, 1);                   /* sound */
        put_number(&sound, 2, ch == CH_MEDIA ? 3 : ch == CH_SPEECH ? 1 : 2);
        put_sound(&sound, 3, ch);
        put_number(&sound, 5, 1);
        put_channel(&all, ch, 3, &sound);
    }
    put_number(&mic, 1, 1);
    put_sound(&mic, 2, CH_MIC);
    put_channel(&all, CH_MIC, 5, &mic);

    if (bluetooth_address(address)) {
        Out bluetooth = { .size = 0 };
        put_text(&bluetooth, 1, address);
        put_bytes(&bluetooth, 2, "\2\4", 2);        /* to pair by comparing a number, or by a PIN */
        put_channel(&all, CH_BLUETOOTH, 6, &bluetooth);
    }
    put_channel(&all, CH_PLAYING, 9, &(Out){ .size = 0 });
    put_number(&way, 1, 1000);                      /* ms between two messages at least */
    put_number(&way, 2, 2);                         /* the kind of a turn, no picture of it */
    put_channel(&all, CH_NAVIGATION, 8, &way);
    put_channel(&all, CH_PHONE, 10, &(Out){ .size = 0 });
    put_text(&all, 2, "Uconnect");
    put_text(&all, 3, "Car");
    put_text(&all, 4, "2018");
    put_text(&all, 5, "0");
    put_number(&all, 6, 0);                         /* the driver sits on the left; 1 would be the right */
    put_text(&all, 7, "car-radio-emulator");
    put_text(&all, 8, "aa-receiver");
    put_text(&all, 9, "1");
    put_text(&all, 10, "1");
    put_number(&all, 11, 0);
    send_out(CH_CONTROL, DISCOVERY_RESPONSE, &all);
}

/* ---- the start of a session ---- */

static bool shake(const uint8_t *data, int size)
{
    uint8_t answer[FRAME_MAX];
    int r, e, n;

    pthread_mutex_lock(&tls);
    BIO_write(s.in, data, size);
    r = SSL_do_handshake(s.ssl);
    e = r == 1 ? SSL_ERROR_NONE : SSL_get_error(s.ssl, r);
    if (e != SSL_ERROR_NONE && e != SSL_ERROR_WANT_READ) {
        tls_error("the TLS handshake failed");
    }
    n = BIO_read(s.out, answer, sizeof(answer));
    pthread_mutex_unlock(&tls);
    if (n > 0) {
        send_message(CH_CONTROL, 0, HANDSHAKE, answer, n);
    }
    if (e == SSL_ERROR_NONE) {
        Out ok = { .size = 0 };
        say("TLS handshake done: %s, %s%s", SSL_get_version(s.ssl), SSL_get_cipher_name(s.ssl),
            config.insecure ? ", the phone's certificate was not checked" : ", the phone's certificate is trusted");
        put_number(&ok, 1, 0);
        send_message(CH_CONTROL, 0, AUTH_COMPLETE, ok.data, ok.size);
        s.state = SECURED;
    }
    return e == SSL_ERROR_NONE || e == SSL_ERROR_WANT_READ;
}

static SSL_CTX *make_context(void)
{
    /* TLS 1.2: OpenSSL 1.0.1 of the radio has nothing newer, and later versions still know this name */
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    SSL_CTX *c = SSL_CTX_new(TLS_client_method());
    if (c) {
        SSL_CTX_set_max_proto_version(c, TLS1_2_VERSION);
    }
#else
    SSL_library_init();
    SSL_load_error_strings();
    SSL_CTX *c = SSL_CTX_new(TLSv1_2_client_method());
#endif
    if (!c || SSL_CTX_use_certificate_chain_file(c, config.cert) != 1 ||
        SSL_CTX_use_PrivateKey_file(c, config.key, SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(c) != 1) {
        tls_error("certificate and key of the radio");
        SSL_CTX_free(c);
        return NULL;
    }
    if (config.insecure) {
        SSL_CTX_set_verify(c, SSL_VERIFY_NONE, NULL);
    } else {
        if (SSL_CTX_load_verify_locations(c, config.phone_ca, NULL) != 1) {
            tls_error(config.phone_ca);
            SSL_CTX_free(c);
            return NULL;
        }
        SSL_CTX_set_verify(c, SSL_VERIFY_PEER, NULL);
    }
    return c;
}

/* ---- receiving ---- */

/* Who shows the way? Only one of the two speaks: car.lua ends the guidance of the radio's own navigation, if there is one */
static void guides(int who)
{
    s.guide = who;
    control_tell(TELL_FOCUS, "focus\t%s", who == THE_PHONE ? "phone" : "radio");
    send_status(CH_CONTROL, 0, NAVIGATION_RESPONSE, who);
}

void session_guidance(void)
{
    if (s.guide == THE_PHONE) {
        guides(THE_RADIO);                          /* the phone should end its route now */
    }
}

static void close_channel(int ch);

static void close_all(void)
{
    for (int ch = CH_VIDEO; ch < CH_COUNT; ch++) {
        close_channel(ch);
    }
}

static bool control_message(int flags, int number, In in)
{
    uint64_t v;

    switch (number) {
    case VERSION_RESPONSE:
        if (s.state != NEW || in.end - in.at < 6) {
            return false;
        }
        say("the phone's version is %d.%d, status %d", in.at[0] << 8 | in.at[1], in.at[2] << 8 | in.at[3], in.at[4] << 8 | in.at[5]);
        if (in.at[4] | in.at[5]) {
            return false;
        }
        s.state = SHAKING;
        return shake(NULL, 0);
    case HANDSHAKE:
        return s.state == SHAKING && shake(in.at, in.end - in.at);
    }
    if (s.state != SECURED) {
        say("message %d comes too early", number);
        return false;
    }
    switch (number) {
    case DISCOVERY_REQUEST: {
        In part;
        for (int f; (f = get_field(&in, &v, &part)); ) {
            if (f == 4) {
                char name[80];
                get_text(part, name, sizeof(name));
                say("the phone calls itself \"%s\"", name);
            }
        }
        send_discovery();
        show_state("running");
        break;
    }
    case PING_REQUEST: {
        Out o = { .size = 0 };
        put_number(&o, 1, field(in, 1, 0));
        send_message(CH_CONTROL, flags & ENCRYPTED, PING_RESPONSE, o.data, o.size);      /* as it was asked */
        break;
    }
    case PING_RESPONSE:
        break;
    case NAVIGATION_REQUEST:
        guides(field(in, 1, THE_PHONE) == THE_RADIO ? THE_RADIO : THE_PHONE);   /* whoever began last */
        break;
    case SOUND_FOCUS_REQUEST:
        v = field(in, 1, FOCUS_LONG);
        say("sound focus: %d", (int)v);
        if (v >= FOCUS_LONG && v <= FOCUS_RELEASE) {
            pthread_mutex_lock(&sounding);
            sound_request(v);
            sound_tell();
            pthread_mutex_unlock(&sounding);
        }
        break;
    case VOICE_REQUEST:
        s.voice = field(in, 1, 0) == 1;
        control_tell(TELL_VOICE, "voice\t%s", s.voice ? "yes" : "no");
        break;
    case BATTERY:
        v = field(in, 1, 0);
        control_tell(TELL_BATTERY, "battery\t%d", v > 100 ? 100 : (int)v);
        break;
    case SHUTDOWN_REQUEST:
        say("the phone ends the session, reason %d", (int)field(in, 1, 0));
        sound_over();                               /* before the call goes, whose end would bring the music back */
        close_all();
        send_message(CH_CONTROL, ENCRYPTED, SHUTDOWN_RESPONSE, "", 0);
        usleep(200000);                             /* so that the answer arrives before the link goes */
        return false;
    case SHUTDOWN_RESPONSE:
        say("the phone says goodbye too");
        return !s.goodbye;
    default:
        say("control message %d, %d bytes: ignored", number, (int)(in.end - in.at));
    }
    return true;
}

static void av_message(int ch, int number, In in)
{
    switch (number) {
    case MEDIA_TIMED:
        if (in.end - in.at < 8) {
            return;
        }
        in.at += 8;
        /* fall through */
    case MEDIA:
        if (ch == CH_VIDEO) {
            video_data(in.at, in.end - in.at);
        } else if (ch == CH_MEDIA && sound.lost) {
            session_ack(ch);
        } else {
            sound_data(ch, in.at, in.end - in.at);
        }
        break;
    case AV_SETUP_REQUEST: {
        Out o = { .size = 0 };
        put_number(&o, 1, 2);                       /* yes */
        put_number(&o, 2, UNACKED);
        put_number(&o, 3, 0);                       /* the first and only configuration */
        send_out(ch, AV_SETUP_RESPONSE, &o);
        if (ch == CH_VIDEO) {
            pthread_mutex_lock(&seeing);
            s.video_ready = true;
            video_focus(page, false);
            pthread_mutex_unlock(&seeing);
        }
        break;
    }
    case AV_START:
        s.ch[ch].av_session = field(in, 1, 0);
        say("channel %d starts", ch);
        if (ch != CH_VIDEO) {
            sound_start(ch);
        }
        break;
    case AV_STOP:
        say("channel %d stops", ch);
        if (ch != CH_VIDEO) {
            sound_stop(ch);
        }
        break;
    case VIDEO_FOCUS_REQUEST:
        if (ch == CH_VIDEO) {
            int mode = field(in, 2, 1);
            bool away = mode == 2 || mode == 3;     /* the radio's own screen, for good or for a while */

            say("the phone wants the screen: mode %d, reason %d", mode, (int)field(in, 3, 0));
            pthread_mutex_lock(&seeing);
            video_focus(page && !away, false);      /* the page is the user's choice: the phone cannot open it */
            pthread_mutex_unlock(&seeing);
            if (away) {
                show_leave();
            }
        }
        break;
    default:
        say("channel %d, message %#x, %d bytes: ignored", ch, number, (int)(in.end - in.at));
    }
}

static void mic_message(int number, In in)
{
    if (number == AV_SETUP_REQUEST) {
        av_message(CH_MIC, number, in);
    } else if (number == MIC_REQUEST) {
        Out o = { .size = 0 };
        bool on = field(in, 1, 0);
        put_number(&o, 1, 0);
        put_number(&o, 2, 0);
        send_out(CH_MIC, MIC_RESPONSE, &o);
        mic_open(on && status_call() < ACTIVE_CALL);
    }                                               /* AV_ACK: nobody waits for it */
}

static void sensor(int kind, int value)
{
    Out o = { .size = 0 }, event = { .size = 0 };
    put_number(&event, 1, value);
    put_message(&o, kind, &event);
    send_out(CH_SENSOR, SENSOR_EVENT, &o);
}

static void tell_driving(void)
{
    sensor(SENSOR_DRIVING, driving ? NO_VIDEO | NO_KEYBOARD | NO_SETTINGS | SHORT_MESSAGES : 0);
}

void session_driving(bool on)
{
    bool news;

    pthread_mutex_lock(&telling);
    news = driving != on;
    driving = on;
    if (news && s.wants_driving) {
        tell_driving();
    }
    pthread_mutex_unlock(&telling);
}

void session_night(bool on)
{
    bool news;

    pthread_mutex_lock(&telling);
    news = night != on;
    night = on;
    if (news && s.wants_night) {
        sensor(SENSOR_NIGHT, night);
    }
    pthread_mutex_unlock(&telling);
}

static void sensor_message(int number, In in)
{
    int kind = field(in, 1, 0);
    bool on = field(in, 2, 0) != ~0ull;             /* -1: no more */

    if (number != SENSOR_REQUEST) {
        return;
    }
    if (kind != SENSOR_DRIVING && kind != SENSOR_NIGHT) {
        send_status(CH_SENSOR, 0, SENSOR_RESPONSE, NO_SUCH_SENSOR);
        return;
    }
    send_status(CH_SENSOR, 0, SENSOR_RESPONSE, 0);
    pthread_mutex_lock(&telling);
    if (kind == SENSOR_DRIVING) {
        s.wants_driving = on;
        if (on) {
            tell_driving();
        }
    } else {
        s.wants_night = on;
        if (on) {
            sensor(SENSOR_NIGHT, night);
        }
    }
    pthread_mutex_unlock(&telling);
}

static void close_channel(int ch)
{
    s.ch[ch].open = false;
    if (IS_SOUND(ch)) {
        sound_stop(ch);
    } else if (ch == CH_MIC) {
        mic_open(false);
    } else if (ch == CH_VIDEO) {
        pthread_mutex_lock(&seeing);
        s.has_video = s.video_ready = false;
        video_show(false);
        pthread_mutex_unlock(&seeing);
    }
    status_close(ch);
}

static bool message(int ch, int flags, const uint8_t *data, int size)
{
    In in = { data + 2, data + size };
    int number;

    if (size < 2) {
        return false;
    }
    number = data[0] << 8 | data[1];
    if (platform.verbose) {
        say("channel %d, flags %x, message %#x, %d bytes", ch, flags, number, size - 2);
    }
    if (ch == CH_CONTROL) {
        return control_message(flags, number, in);
    }
    if (s.state != SECURED || !(flags & ENCRYPTED)) {
        say("a message on channel %d comes in the clear", ch);
        return false;
    }
    if (flags & CONTROL) {
        if (number == OPEN_REQUEST) {
            s.ch[ch].open = true;
            send_status(ch, CONTROL, OPEN_RESPONSE, 0);
            if (ch == CH_NAVIGATION) {
                send_message(ch, ENCRYPTED, WAY_START, "", 0);
            }
        } else if (number == CLOSE) {
            say("channel %d is closed", ch);
            close_channel(ch);
        }
        return true;
    }
    if (!s.ch[ch].open) {
        return true;
    }
    if (ch == CH_VIDEO || IS_SOUND(ch)) {
        av_message(ch, number, in);
    } else if (ch == CH_MIC) {
        mic_message(number, in);
    } else if (ch == CH_SENSOR) {
        sensor_message(number, in);
    } else if (ch == CH_BLUETOOTH) {
        pairing_message(number);
    } else if (ch == CH_INPUT && number == BINDING_REQUEST) {
        send_status(ch, 0, BINDING_RESPONSE, 0);
    } else if (s.goodbye || s.ending) {
        return true;                                /* that the music pauses now is not the user's wish */
    } else if (!status_message(ch, number, in.at, in.end - in.at)) {
        say("channel %d, message %#x, %d bytes: ignored", ch, number, size - 2);
    }
    return true;
}

static bool take(uint8_t *to, int size)
{
    while (size > 0) {
        int n = s.have - s.at;
        if (!n) {
            s.at = 0;
            s.have = s.link->read(s.link, s.buffer, sizeof(s.buffer));
            if (s.have <= 0) {
                s.have = 0;
                s.gone = !s.failed;                 /* nobody has stopped it */
                return false;
            }
            continue;
        }
        n = n < size ? n : size;
        memcpy(to, s.buffer + s.at, n);
        s.at += n;
        to += n;
        size -= n;
    }
    return true;
}

/* Adds a frame's data to the message of its channel. False: the link makes no sense any more */
static bool add(int ch, int flags, uint8_t *data, int size)
{
    if (!(flags & ENCRYPTED)) {
        if (!size || size > s.ch[ch].room - s.ch[ch].size) {    /* no message is empty */
            return !size;
        }
        memcpy(s.ch[ch].data + s.ch[ch].size, data, size);
        s.ch[ch].size += size;
        return true;
    }
    if (s.state != SECURED) {
        return false;
    }
    bool ok = true;
    pthread_mutex_lock(&tls);
    BIO_write(s.in, data, size);
    for (;;) {
        int room = s.ch[ch].room - s.ch[ch].size, n;
        if (room <= 0) {
            ok = !SSL_pending(s.ssl) && !BIO_ctrl_pending(s.in);
            break;
        }
        n = SSL_read(s.ssl, s.ch[ch].data + s.ch[ch].size, room);
        if (n <= 0) {
            ok = SSL_get_error(s.ssl, n) == SSL_ERROR_WANT_READ;
            if (!ok) {
                tls_error("cannot decrypt");
            }
            break;
        }
        s.ch[ch].size += n;
    }
    pthread_mutex_unlock(&tls);
    return ok;
}

static bool frame(void)
{
    static uint8_t data[0x10000];
    uint8_t head[4], more[4];
    int ch, flags, size, whole;

    if (!take(head, 4)) {
        return false;
    }
    ch = head[0];
    flags = head[1];
    size = head[2] << 8 | head[3];
    whole = size;
    if ((flags & (FIRST | LAST)) == FIRST) {
        if (!take(more, 4)) {
            return false;
        }
        whole = more[0] & 0x80 ? -1 : more[0] << 24 | more[1] << 16 | more[2] << 8 | more[3];
    }
    if (!take(data, size)) {
        return false;
    }
    s.silent = 0;
    if (ch >= CH_COUNT) {
        say("a frame on channel %d, which was not offered", ch);
        return s.state != SECURED || !(flags & ENCRYPTED);  /* without decrypting it the next one cannot be read */
    }
    if (flags & FIRST) {
        if (whole < 0 || whole > MESSAGE_MAX) {
            say("a message of %d bytes", whole);
            return false;
        }
        if (whole > s.ch[ch].room) {
            free(s.ch[ch].data);
            s.ch[ch].data = malloc(whole);
            s.ch[ch].room = s.ch[ch].data ? whole : 0;
        }
        s.ch[ch].size = 0;
    }
    if (!add(ch, flags, data, size)) {
        say("a frame on channel %d makes no sense", ch);
        return false;
    }
    return !(flags & LAST) || message(ch, flags, s.ch[ch].data, s.ch[ch].size);
}

/* Asks the phone now and then whether it is still there, and ends the reading when the session has to end */
static void *pinger(void *running)
{
    int goodbye = 0;

    for (int i = 1; *(volatile bool *)running; i++) {
        usleep(TICK_MS * 1000);
        if (s.goodbye && ++goodbye * TICK_MS > GOODBYE_MS) {
            break;                                  /* no answer to our goodbye */
        }
        if (s.failed) {
            say("the phone takes nothing any more");
            break;
        }
        /* Before the handshake a person may have to unlock the phone first */
        if (s.state != NEW && ++s.silent * TICK_MS > PINGS * PING_SECONDS * 1000) {
            say("nothing from the phone for %d s", PINGS * PING_SECONDS);
            s.failed = true;
            break;
        }
        if (i % (PING_SECONDS * 1000 / TICK_MS) == 0 && s.state == SECURED) {
            Out o = { .size = 0 };
            put_number(&o, 1, microseconds());
            send_message(CH_CONTROL, 0, PING_REQUEST, o.data, o.size);
        }
    }
    for (; *(volatile bool *)running; usleep(TICK_MS * 1000)) {
        s.link->stop(s.link);                       /* again, if it came between two transfers */
    }
    return NULL;
}

/* The radio's power, and a goodbye that came between two sessions */
static volatile bool power_off;

void session_end(void)
{
    Out o = { .size = 0 };
    bool now;

    pthread_mutex_lock(&sending);
    now = s.link && s.state == SECURED && !s.goodbye && !s.ending;
    s.ending = s.ending || now;                     /* two threads may want it */
    pthread_mutex_unlock(&sending);
    if (now) {
        say("goodbye to the phone");
        put_number(&o, 1, 1);                       /* the user wants it so */
        send_message(CH_CONTROL, ENCRYPTED, SHUTDOWN_REQUEST, o.data, o.size);
    }
}

void session_again(void)
{
    bool runs;

    pthread_mutex_lock(&sending);
    runs = s.link && !s.failed && !s.goodbye && !s.ending;
    pthread_mutex_unlock(&sending);
    if (!runs) {
        link_again();
    }
}

void session_power(bool on)
{
    if (on == !power_off) {
        return;
    }
    power_off = !on;
    if (on) {
        session_again();
    } else {
        session_end();
    }
}

End session_run(Link *link)
{
    static const uint8_t version[4] = { 0, 1, 0, 3 };
    volatile bool running = true;
    SSL_CTX *context;
    pthread_t thread;
    End end;

    if (power_off) {
        say("no session while the radio is off");
        return END_GOODBYE;
    }
    if (!(context = make_context())) {
        return END_GOODBYE;
    }
    pthread_mutex_lock(&sending);
    memset(&s, 0, sizeof(s));
    s.ssl = SSL_new(context);
    s.in = BIO_new(BIO_s_mem());
    s.out = BIO_new(BIO_s_mem());
    SSL_set_bio(s.ssl, s.in, s.out);
    SSL_set_connect_state(s.ssl);
    s.link = link;
    pthread_mutex_unlock(&sending);
    if (pthread_create(&thread, NULL, pinger, (void *)&running)) {
        running = false;
    }

    send_message(CH_CONTROL, 0, VERSION_REQUEST, version, sizeof(version));
    while (!s.failed && frame()) {
        if (power_off) {
            session_end();                          /* it went off during the handshake */
        }
    }
    end = s.goodbye ? END_GOODBYE : s.gone ? END_GONE : END_BROKEN;
    say("the session is over");
    if (running) {
        running = false;
        pthread_join(thread, NULL);
    }
    sound_over();
    close_all();
    if (s.guide) {
        s.guide = 0;
        control_tell(TELL_FOCUS, "focus\tnobody");
    }
    if (s.voice) {
        control_tell(TELL_VOICE, "voice\tno");
    }
    video_end();

    pthread_mutex_lock(&sending);
    s.link = NULL;
    s.state = NEW;
    pthread_mutex_unlock(&sending);
    SSL_free(s.ssl);
    s.ssl = NULL;
    SSL_CTX_free(context);
    for (int ch = 0; ch < CH_COUNT; ch++) {
        free(s.ch[ch].data);
        s.ch[ch].data = NULL;
        s.ch[ch].room = 0;
        s.ch[ch].open = false;
    }
    return end;
}
