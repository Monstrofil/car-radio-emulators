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

enum { FIRST = 1, LAST = 2, CONTROL = 4, ENCRYPTED = 8 };
enum {
    VERSION_REQUEST = 1, VERSION_RESPONSE, HANDSHAKE, AUTH_COMPLETE, DISCOVERY_REQUEST, DISCOVERY_RESPONSE,
    OPEN_REQUEST, OPEN_RESPONSE, PING_REQUEST = 11, PING_RESPONSE, NAVIGATION_REQUEST, NAVIGATION_RESPONSE,
    SHUTDOWN_REQUEST, SHUTDOWN_RESPONSE, VOICE_REQUEST, SOUND_FOCUS_REQUEST, SOUND_FOCUS_RESPONSE,
    MEDIA_TIMED = 0, MEDIA = 1,
    AV_SETUP_REQUEST = 0x8000, AV_START, AV_STOP, AV_SETUP_RESPONSE, AV_ACK, MIC_REQUEST, MIC_RESPONSE,
    VIDEO_FOCUS_REQUEST, VIDEO_FOCUS,
    INPUT_EVENT = 0x8001, BINDING_REQUEST, BINDING_RESPONSE,
    SENSOR_REQUEST = 0x8001, SENSOR_RESPONSE, SENSOR_EVENT,
};
enum { KEY_NEXT = 87, KEY_PREVIOUS = 88 };       /* Android's codes */
enum { SENSOR_NIGHT = 10, SENSOR_DRIVING = 13 };
/* What a driver may not have. Voice stays: 4 would forbid it */
enum { NO_VIDEO = 1, NO_KEYBOARD = 2, NO_SETTINGS = 8, SHORT_MESSAGES = 16 };
enum { FRAME_MAX = 0x4000, MESSAGE_MAX = 4 << 20, UNACKED = 4, PING_SECONDS = 5 };
enum { NEW, SHAKING, SECURED };

static struct {
    Link *link;                     /* NULL: no session */
    SSL *ssl;
    BIO *in, *out;
    int state;
    bool failed, has_sound, has_video;
    bool video_ready;           /* the phone may be told whether its picture is seen */
    bool wants_driving, wants_night;        /* the phone asked for these sensors */
    int grant;                      /* answer to the phone's wish for the sound, once the radio is ready; 0: none */
    struct { uint8_t *data; int size, room; bool open; int32_t av_session; } ch[CH_COUNT];
    uint8_t buffer[FRAME_MAX * 2];
    int at, have;
} s;
/* "sending" keeps the order of frames and guards s.link; "tls" guards the SSL object, and is never held in a link's functions */
static pthread_mutex_t sending = PTHREAD_MUTEX_INITIALIZER, tls = PTHREAD_MUTEX_INITIALIZER;

/* Is Android Auto's page open in the radio's interface? Also without a session */
static bool page;
static pthread_mutex_t seeing = PTHREAD_MUTEX_INITIALIZER;

/* The car's state, also without a session. "telling" keeps an older state from being told after a newer one */
static bool driving, night;
static pthread_mutex_t telling = PTHREAD_MUTEX_INITIALIZER;

/* ---- protobuf ---- */

typedef struct Out { uint8_t data[1024]; int size; } Out;

static void put(Out *o, const void *data, int size)
{
    if (size > (int)sizeof(o->data) - o->size) {
        abort();                                    /* only our own, short messages are made here */
    }
    memcpy(o->data + o->size, data, size);
    o->size += size;
}

static void put_varint(Out *o, uint64_t v)
{
    do {
        uint8_t b = (v & 0x7f) | (v > 0x7f ? 0x80 : 0);
        put(o, &b, 1);
    } while (v >>= 7);
}

static void put_number(Out *o, int field, uint64_t v)
{
    put_varint(o, field << 3);
    put_varint(o, v);
}

static void put_bytes(Out *o, int field, const void *data, int size)
{
    put_varint(o, field << 3 | 2);
    put_varint(o, size);
    put(o, data, size);
}

static void put_text(Out *o, int field, const char *text) { put_bytes(o, field, text, strlen(text)); }
static void put_message(Out *o, int field, const Out *m) { put_bytes(o, field, m->data, m->size); }

typedef struct In { const uint8_t *at, *end; } In;

static bool get_varint(In *in, uint64_t *v)
{
    *v = 0;
    for (int shift = 0; in->at < in->end && shift < 64; shift += 7) {
        uint8_t b = *in->at++;
        *v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            return true;
        }
    }
    return false;
}

/* The next field: its number, 0 at the end or if it makes no sense. A nested message or text goes to @part */
static int get_field(In *in, uint64_t *v, In *part)
{
    uint64_t tag;

    *v = 0;
    part->at = part->end = NULL;
    if (!get_varint(in, &tag)) {
        return 0;
    }
    switch (tag & 7) {
    case 0:
        return get_varint(in, v) ? tag >> 3 : 0;
    case 1:
    case 5: {
        int size = (tag & 7) == 1 ? 8 : 4;
        if (in->end - in->at < size) {
            return 0;
        }
        in->at += size;
        return tag >> 3;
    }
    case 2:
        if (!get_varint(in, v) || *v > (uint64_t)(in->end - in->at)) {
            return 0;
        }
        part->at = in->at;
        part->end = in->at += *v;
        return tag >> 3;
    }
    return 0;
}

static uint64_t field(In in, int number, uint64_t otherwise)
{
    uint64_t v;
    In part;

    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == number) {
            return v;
        }
    }
    return otherwise;
}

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
    if (s.link && !s.failed && (s.state == SECURED || !(flags & ENCRYPTED))) {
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

void session_press(int code)
{
    bool track = code == KEY_NEXT || code == KEY_PREVIOUS;

    if (!track || s.has_sound) {                    /* otherwise they are for the radio's own source */
        session_key(code, true);
        session_key(code, false);
    }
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

static void sound_focus(int state, bool unrequested)
{
    Out o = { .size = 0 };
    put_number(&o, 1, state);
    put_number(&o, 2, unrequested);
    send_message(CH_CONTROL, ENCRYPTED, SOUND_FOCUS_RESPONSE, o.data, o.size);
}

/* The radio takes a second to change its source: with the answer before that, the start of the sound would be lost */
void session_sound_ready(void)
{
    int state = s.grant;

    if (state) {
        s.grant = 0;
        sound_focus(state, false);
    }
}

void session_sound_lost(void)
{
    s.grant = 0;
    if (s.has_sound) {
        s.has_sound = false;
        control_sound(false);
        sound_focus(3, true);
    }
}

/* ---- what the radio offers ---- */

static void put_channel(Out *all, int ch, int kind, const Out *what)
{
    Out o = { .size = 0 };
    put_number(&o, 1, ch);
    put_message(&o, kind, what);
    put_message(all, 1, &o);
}

static void put_sound(Out *o, int number, int ch)
{
    Out c = { .size = 0 };
    put_number(&c, 1, ch == CH_MIC ? 16000 : sound_rate(ch));
    put_number(&c, 2, 16);
    put_number(&c, 3, ch == CH_MIC ? 1 : sound_voices(ch));
    put_message(o, number, &c);
}

static void send_discovery(void)
{
    /* the buttons that a phone may ask for: Android's key codes */
    static const int keys[] = { 3, 4, 5, 6, 0x13, 0x14, 0x15, 0x16, 0x17, 0x54, 0x55, 0x57, 0x58, 0x7e, 0x7f };
    Out all = { .size = 0 }, video = { .size = 0 }, mode = { .size = 0 }, input = { .size = 0 },
        size = { .size = 0 }, sensors = { .size = 0 }, mic = { .size = 0 };

    put_number(&mode, 1, 1);                        /* 800x480 */
    put_number(&mode, 2, 1);                        /* 30 a second */
    put_number(&mode, 3, PICTURE_W - SCREEN_W);     /* columns and rows that nobody sees, half on each side */
    put_number(&mode, 4, PICTURE_H - SCREEN_H);
    put_number(&mode, 5, 140);                      /* dots an inch: how large things are drawn */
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

    put_text(&all, 2, "Uconnect");
    put_text(&all, 3, "Car");
    put_text(&all, 4, "2018");
    put_text(&all, 5, "0");
    put_number(&all, 6, 1);                         /* the driver sits on the left */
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

static bool control_message(int number, In in)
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
            if (f == 4 && part.at) {
                say("the phone calls itself \"%.*s\"", (int)(part.end - part.at), part.at);
            }
        }
        send_discovery();
        show_state("running");
        break;
    }
    case PING_REQUEST: {
        Out o = { .size = 0 };
        put_number(&o, 1, field(in, 1, 0));
        send_message(CH_CONTROL, 0, PING_RESPONSE, o.data, o.size);
        break;
    }
    case PING_RESPONSE:
        break;
    case NAVIGATION_REQUEST:
        send_status(CH_CONTROL, 0, NAVIGATION_RESPONSE, 2);     /* the phone navigates */
        break;
    case SOUND_FOCUS_REQUEST:
        /* asked: 1 for long, 2 for a while, 3 for an announcement, 4 no longer */
        v = field(in, 1, 1);
        say("sound focus: %d", (int)v);
        s.has_sound = v != 4;
        s.grant = v == 4 ? 0 : v == 3 ? 7 : v == 2 ? 2 : 1;
        control_sound(v != 4);
        if (v == 4) {
            sound_focus(3, false);
        }
        break;
    case SHUTDOWN_REQUEST:
        say("the phone ends the session");
        send_message(CH_CONTROL, ENCRYPTED, SHUTDOWN_RESPONSE, "", 0);
        return false;
    case SHUTDOWN_RESPONSE:
        return false;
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
            bool away = field(in, 2, 1) == 2 || field(in, 2, 1) == 3;   /* 2: the user wants the radio's own interface */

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
        mic_open(on);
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

    if (number != SENSOR_REQUEST) {
        return;
    }
    send_status(CH_SENSOR, 0, SENSOR_RESPONSE, 0);
    pthread_mutex_lock(&telling);
    if (kind == SENSOR_DRIVING) {
        s.wants_driving = true;
        tell_driving();
    } else if (kind == SENSOR_NIGHT) {
        s.wants_night = true;
        sensor(SENSOR_NIGHT, night);
    }
    pthread_mutex_unlock(&telling);
}

static bool message(int ch, int flags, const uint8_t *data, int size)
{
    In in = { data + 2, data + size };
    int number;

    if (size < 2) {
        return false;
    }
    number = data[0] << 8 | data[1];
    if (config.verbose) {
        say("channel %d, flags %x, message %#x, %d bytes", ch, flags, number, size - 2);
    }
    if (ch == CH_CONTROL) {
        return control_message(number, in);
    }
    if (s.state != SECURED || !(flags & ENCRYPTED)) {
        say("a message on channel %d comes in the clear", ch);
        return false;
    }
    if (flags & CONTROL) {
        if (number == OPEN_REQUEST) {
            s.ch[ch].open = true;
            send_status(ch, CONTROL, OPEN_RESPONSE, 0);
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
    } else if (ch == CH_INPUT && number == BINDING_REQUEST) {
        send_status(ch, 0, BINDING_RESPONSE, 0);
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
        if (size > s.ch[ch].room - s.ch[ch].size) {
            return false;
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

static void *pinger(void *running)
{
    for (int i = 0; *(volatile bool *)running; i++) {
        if (i % (PING_SECONDS * 5) == 0 && s.state == SECURED) {
            Out o = { .size = 0 };
            put_number(&o, 1, microseconds());
            send_message(CH_CONTROL, 0, PING_REQUEST, o.data, o.size);
        }
        usleep(200000);
    }
    return NULL;
}

void session_run(Link *link)
{
    static const uint8_t version[4] = { 0, 1, 0, 3 };
    SSL_CTX *context = make_context();
    volatile bool running = true;
    pthread_t thread;
    bool pinging;

    if (!context) {
        return;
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
    pinging = !pthread_create(&thread, NULL, pinger, (void *)&running);

    send_message(CH_CONTROL, 0, VERSION_REQUEST, version, sizeof(version));
    while (!s.failed && frame()) {
    }
    say("the session is over");
    running = false;
    if (pinging) {
        pthread_join(thread, NULL);
    }
    mic_open(false);
    for (int ch = CH_MEDIA; ch <= CH_SYSTEM; ch++) {
        sound_stop(ch);
    }
    pthread_mutex_lock(&seeing);
    s.video_ready = false;
    pthread_mutex_unlock(&seeing);
    video_end();
    control_sound(false);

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
}
