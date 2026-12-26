/*
 * The streams beside the control connection: the picture (TCP) and sound in both directions (UDP).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Picture: 128 bytes of header, then data. Size (4, little endian), kind (2), ...; width and height as floats at 16 and 20.
 * Kinds: 0 a picture, 1 the decoder's settings, 2 and 5 a sign of life. From the unofficial AirPlay specification, with a
 * recording from an iPad, and measured in a car by others.
 * Sound: RTP packets with samples, high byte first; behind them 16 bytes of seal and 8 of the nonce, as in AirPlay 2
 * (openairplay/airplay2-receiver).
 * Keys: from the common secret, with the stream's number in the salt. That is known from pyatv for another stream of
 * AirPlay 2. That CarPlay's picture uses it too, with its header sealed along, is a guess: receivers that say so have it from
 * projects that we do not use (../CARPLAY.md). For the microphone it is a guess of ours.
 */
#include <stdlib.h>
#include <string.h>
#include "cp.h"

enum { TAG = 16, SEAL_AND_NONCE = 24 };

/* ---- the picture ---- */

enum { HEAD = 128, PICTURE_MAX = 4 << 20, UNACKED = 4 };
enum { PICTURE, SETTINGS, ALIVE, ALIVE_WITH_NUMBERS = 5 };

struct Screen {
    Conn *listener, *c;
    uint8_t key[32], head[HEAD], *data, *clear;
    uint64_t count;
    int have, room, w, h, waiting;
    bool ready;                                     /* the settings came */
};

static uint32_t little(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int size_at(const uint8_t *p)                /* a float with a sensible number of pixels, or 0 */
{
    union { uint32_t i; float f; } v = { little(p) };
    return v.f >= 16 && v.f <= 4096 ? (int)v.f : 0;
}

static void screen_fail(Screen *s, const char *why)
{
    say("picture: %s", why);
    if (s->c) {
        conn_close(s->c);
        s->c = NULL;
    }
}

static void pass_on(Screen *s, const uint8_t *data, int size)
{
    if (++s->waiting >= UNACKED && s->c) {
        s->c->paused = true;                        /* the phone waits then, and drops pictures by itself */
    }
    video_data(data, size);
}

/* "avcC" (ISO 14496-15): profile and such, then the two sets of settings, each with its size */
static bool settings(Screen *s, const uint8_t *p, int size)
{
    static const uint8_t start[4] = { 0, 0, 0, 1 };
    uint8_t out[1024];
    int n = 0, at = 5, w = size_at(s->head + 16), h = size_at(s->head + 20);

    if (size < 7 || p[0] != 1 || (p[4] & 3) != 3) {
        return false;
    }
    for (int part = 0; part < 2; part++) {
        if (at >= size) {
            return false;
        }
        for (int count = part ? p[at++] : p[at++] & 31; count > 0; count--) {
            int length = at + 2 > size ? -1 : p[at] << 8 | p[at + 1];
            if (length < 1 || length > size - at - 2 || n + 4 + length > (int)sizeof(out)) {
                return false;
            }
            memcpy(out + n, start, 4);
            memcpy(out + n + 4, p + at + 2, length);
            n += 4 + length;
            at += 2 + length;
        }
    }
    if (!n) {
        return false;
    }
    if (w && h && (w != s->w || h != s->h)) {
        s->w = w;
        s->h = h;
        video_size(w, h);
    }
    s->ready = true;
    pass_on(s, out, n);
    return true;
}

/* Each part of a picture has its size in front, high byte first; the decoder wants start codes instead */
static bool picture(Screen *s, uint8_t *p, int size)
{
    for (int at = 0; at < size; ) {
        uint32_t n = size - at < 4 ? 0 : (uint32_t)p[at] << 24 | p[at + 1] << 16 | p[at + 2] << 8 | p[at + 3];
        if (!n || n > (uint32_t)(size - at - 4)) {
            return false;
        }
        p[at] = p[at + 1] = p[at + 2] = 0;
        p[at + 3] = 1;
        at += 4 + n;
    }
    pass_on(s, p, size);
    return true;
}

static bool block(Screen *s, int size)
{
    int kind = s->head[4];
    uint8_t nonce[12];

    if (kind == SETTINGS) {
        return settings(s, s->data, size);
    }
    if (kind == PICTURE) {
        nonce_number(nonce, s->count++);
        if (size < TAG || !unseal(s->data, s->key, nonce, s->head, HEAD, s->data, size - TAG)) {
            say("picture: not sealed with this session's key");
            return false;
        }
        return size == TAG || !s->ready || picture(s, s->data, size - TAG);
    }
    if (kind != ALIVE && kind != ALIVE_WITH_NUMBERS && config.verbose) {
        say("picture: a block of kind %d", kind);
    }
    return true;
}

static void screen_data(Conn *c, const uint8_t *data, int size)
{
    Screen *s = c->user;

    while (size > 0 && s->c) {
        int want = s->have < HEAD ? HEAD : HEAD + (int)little(s->head), n;
        n = want - s->have < size ? want - s->have : size;
        memcpy(s->have < HEAD ? s->head + s->have : s->data + s->have - HEAD, data, n);
        s->have += n;
        data += n;
        size -= n;
        if (s->have == HEAD && want == HEAD) {
            uint32_t body = little(s->head);
            if (body > PICTURE_MAX) {
                screen_fail(s, "a block is too long");
                return;
            }
            if ((int)body > s->room) {
                uint8_t *more = realloc(s->data, body);
                if (!more) {
                    screen_fail(s, "no memory");
                    return;
                }
                s->data = more;
                s->room = body;
            }
            want = HEAD + body;
        }
        if (s->have == want) {
            s->have = 0;
            if (!block(s, want - HEAD)) {
                screen_fail(s, "a block makes no sense");
            }
        }
    }
}

static void screen_closed(Conn *c)
{
    Screen *s = c->user;
    s->c = NULL;
    say("picture: the phone closed the stream");
}

static void screen_accepted(Conn *c, void *user)
{
    Screen *s = user;

    c->user = s;
    c->data = screen_data;
    c->closed = screen_closed;
    s->c = c;
    conn_close(s->listener);                        /* one is enough */
    s->listener = NULL;
}

Screen *screen_open(const uint8_t key[32], int *port)
{
    Screen *s = calloc(1, sizeof(*s));

    if (s) {
        memcpy(s->key, key, 32);
        *port = 0;
        if (!(s->listener = net_listen(port, screen_accepted, s))) {
            free(s);
            s = NULL;
        }
    }
    return s;
}

void screen_ack(Screen *s)
{
    if (s->waiting && --s->waiting < UNACKED && s->c && s->c->paused) {
        s->c->paused = false;
        net_wake();
    }
}

void screen_close(Screen *s)
{
    if (s->listener) {
        conn_close(s->listener);
    }
    if (s->c) {
        conn_close(s->c);
    }
    free(s->data);
    free(s);
    video_end();
}

/* ---- sound ---- */

enum { RTP = 12, KIND = 100, SAMPLES = 352, LOST_MAX = 16, PACKET_MAX = 4096 };

struct Stream {
    Conn *c;
    int ch, rate, voices, phone_port;
    uint8_t in[32], out[32];
    bool began;
    uint16_t next, went;
    uint32_t time;
};
static uint64_t mic_count;                          /* never begins again: the phone may name two streams, and so the key, alike */

static void sound_packet(Conn *c, const uint8_t *data, int size)
{
    Stream *s = c->user;
    uint8_t b[PACKET_MAX], nonce[12] = { 0 };
    int n = size - RTP - SEAL_AND_NONCE, lost;

    if (n < 0 || n > PACKET_MAX || (data[0] & 0xc0) != 0x80 || (data[1] & 0x7f) != KIND || n % (2 * s->voices)) {
        return;
    }
    memcpy(nonce + 4, data + size - 8, 8);
    if (!unseal(b, s->in, nonce, data + 4, 8, data + RTP, n)) {
        return;                                     /* UDP: anybody may send here. A stranger's packet ends nothing */
    }
    lost = (int16_t)((data[2] << 8 | data[3]) - s->next);
    if (s->began && lost < 0) {
        return;                                     /* late, or the same again */
    }
    s->next = (data[2] << 8 | data[3]) + 1;
    if (s->began && lost && lost <= LOST_MAX) {     /* silence keeps the rest in time */
        uint8_t zero[PACKET_MAX] = { 0 };
        for (; lost; lost--) {
            sound_data(s->ch, zero, n);
        }
    }
    s->began = true;
    for (int i = 0; i < n; i += 2) {
        uint16_t v = b[i] << 8 | b[i + 1];
        memcpy(b + i, &v, 2);
    }
    if (n) {
        if (radio_heard(s->ch, b, n)) {
            sound_data(s->ch, b, n);
        }
    }
}

static void sound_closed(Conn *c) { ((Stream *)c->user)->c = NULL; }

Stream *sound_open(int ch, const uint8_t in[32], const uint8_t out[32], int rate, int voices, int phone_port, int *port)
{
    Stream *s = calloc(1, sizeof(*s));

    if (!s) {
        return NULL;
    }
    s->ch = ch;
    s->rate = rate;
    s->voices = voices;
    s->phone_port = phone_port;
    memcpy(s->in, in, 32);
    memcpy(s->out, out, 32);
    *port = 0;
    if (!(s->c = net_udp(port))) {
        free(s);
        return NULL;
    }
    s->c->user = s;
    s->c->data = sound_packet;
    s->c->closed = sound_closed;
    return s;
}

void sound_mic(Stream *s, const int16_t *samples, int count)
{
    uint8_t b[RTP + 2 * SAMPLES + SEAL_AND_NONCE], nonce[12];

    if (!s->phone_port || !s->c) {
        return;
    }
    for (int n; count > 0; samples += n, count -= n) {
        n = count < SAMPLES ? count : SAMPLES;
        memset(b, 0, RTP);
        b[0] = 0x80;
        b[1] = KIND;
        b[2] = s->went >> 8;
        b[3] = s->went++;
        for (int i = 0; i < 4; i++) {
            b[4 + i] = s->time >> (24 - 8 * i);
        }
        s->time += n;
        for (int i = 0; i < n; i++) {
            b[RTP + 2 * i] = samples[i] >> 8;
            b[RTP + 2 * i + 1] = samples[i];
        }
        nonce_number(nonce, mic_count++);
        seal(b + RTP, s->out, nonce, b + 4, 8, b + RTP, 2 * n);
        memcpy(b + RTP + 2 * n + TAG, nonce + 4, 8);
        conn_send_to(s->c, s->phone_port, b, RTP + 2 * n + SEAL_AND_NONCE);
    }
}

void sound_close(Stream *s)
{
    if (s->c) {
        conn_close(s->c);
    }
    free(s);
}
