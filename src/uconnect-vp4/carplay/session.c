/*
 * The network half of a session: the phone's control connection, our commands to it, and who has screen and sound.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The phone connects to the radio and asks (RTSP, with property lists). It pairs or shows that it is paired; from then on
 * both directions are sealed. A second connection carries our commands to the phone, in the same form with the roles
 * turned round. How sure each part is stands in ../CARPLAY.md. There is no FairPlay here: a phone that asks for it
 * gets "not found".
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cp.h"

enum { HEAD_MAX = 8192, BODY_MAX = 256 << 10, CONTROLS = 4 };
#define PLIST "application/x-apple-binary-plist"
#define BYTES "application/octet-stream"
#define TLV "application/pairing+tlv8"

/* A connection with requests or answers: text of lines, an empty line, a body */
typedef struct Text {
    Conn *c;
    Sealed sealed;
    uint8_t *in;
    int have, room;
    /* the head of what is being read */
    char head[HEAD_MAX + 1];
} Text;

typedef struct Control {
    Text t; Pair pair; int number;
    bool commanded;
    bool waits; Exchange exchange;                  /* for the chip: its answer comes first, then the next request */
} Control;

static struct {
    Conn *listener;
    Conn *invite;                                   /* to the phone's own service */
    Control *control[CONTROLS];
    Control *active;                                /* the one that is paired */
    Conn *event_listener, *timing;
    Text *event; bool event_broken;
    int controls;                                   /* so many came so far */
    int event_port, timing_port, phone_timing, cseq;
    int64_t timing_due; int asked, answered;
    uint64_t asked_at;
    Screen *screen;
    Stream *sound[2];                               /* CH_MAIN and CH_ALTERNATE */
    char kind[2][20];                               /* "media", "telephony" and such */
    int rate[2], voices[2], mic;                    /* which of them also takes the microphone; -1: none */
    /* Screen and main sound: what the phone's list says, what the radio borrowed, and what follows from both */
    struct { bool phone, lent, borrowed, on, was_lent; } has[2];     /* @lent: by the radio to the phone */
    bool hidden;                                    /* the last stream has ended */
    bool finger;                                    /* the phone knows of a finger on the screen */
} s = { .mic = -1 };
enum { THE_SCREEN, THE_SOUND };
int64_t clock_offset;

static pthread_mutex_t lock;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void make_lock(void)                         /* the platform may call back from inside its functions */
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&lock, &a);
}

void session_lock(bool on)
{
    pthread_once(&once, make_lock);
    if (on) {
        pthread_mutex_lock(&lock);
    } else {
        pthread_mutex_unlock(&lock);
    }
}

/* ---- text connections ---- */

/* The value of a line "@name: value" in the head, or "" */
static const char *line_of(const char *head, const char *name, char *value, int room)
{
    int n = strlen(name), size;

    *value = 0;
    for (const char *at = strstr(head, "\r\n"); at; at = strstr(at, "\r\n")) {
        at += 2;
        if (!strncasecmp(at, name, n) && at[n] == ':') {
            at += n + 1;
            at += strspn(at, " ");
            size = strcspn(at, "\r");
            snprintf(value, room, "%.*s", size, at);
            break;
        }
    }
    return value;
}

/*
 * One whole piece at the start of @t->in: its size, 0 if more is needed, -1 if it makes no sense. The head is copied to
 * t->head without its body
 */
static int whole(Text *t, int *head_size, int *body_size)
{
    char value[32], *end;
    int n = 0;

    while (n + 4 <= t->have && memcmp(t->in + n, "\r\n\r\n", 4)) {
        n++;
    }
    if (n > HEAD_MAX || (n + 4 > t->have && t->have > HEAD_MAX)) {
        return -1;
    }
    if (n + 4 > t->have) {
        return 0;
    }
    memcpy(t->head, t->in, n);
    t->head[n] = 0;
    if ((int)strlen(t->head) != n) {
        return -1;
    }
    *head_size = n + 4;
    *body_size = 0;
    if (*line_of(t->head, "Content-Length", value, sizeof(value))) {
        long v = strtol(value, &end, 10);
        if (*end || v < 0 || v > BODY_MAX) {
            return -1;
        }
        *body_size = v;
    }
    return *head_size + *body_size <= t->have ? *head_size + *body_size : 0;
}

static bool keep(Text *t, const uint8_t *data, int size)
{
    if (t->have + size > t->room) {
        int room = 2 * (t->have + size);
        uint8_t *more = realloc(t->in, room);
        if (!more) {
            return false;
        }
        t->in = more;
        t->room = room;
    }
    memcpy(t->in + t->have, data, size);
    t->have += size;
    return true;
}

static void drop(Text *t, int size) { memmove(t->in, t->in + size, t->have -= size); }

static void text_free(Text *t)
{
    if (t->c) {
        conn_close(t->c);
    }
    sealed_free(&t->sealed);
    free(t->in);
}

static bool text_send(Text *t, const uint8_t *body, int size, const char *format, ...)
{
    char head[600];
    uint8_t *b;
    va_list args;
    int n;
    bool ok;

    va_start(args, format);
    n = vsnprintf(head, sizeof(head), format, args);
    va_end(args);
    if (!t->c || n < 0 || n >= (int)sizeof(head) || !(b = malloc(n + size))) {
        return false;
    }
    memcpy(b, head, n);
    if (size) {
        memcpy(b + n, body, size);
    }
    ok = sealed_send(&t->sealed, t->c, b, n + size);
    free(b);
    return ok;
}

/* ---- our commands to the phone ---- */

static void take_modes(const Plist *modes);

/* The phone's answers. That to a wish for screen or sound holds the new state */
static bool event_plain(void *user, const uint8_t *data, int size)
{
    Text *t = user;
    int head, body, n, status;

    if (!keep(t, data, size)) {
        return false;
    }
    while ((n = whole(t, &head, &body)) > 0) {
        if (sscanf(t->head, "%*s %d", &status) != 1 || status != 200) {
            say("the phone answers a command with: %.40s", t->head);
        } else if (body) {
            Plist *p = plist_read(t->in + head, body);
            if (plist_get_int(p, "status", 0)) {
                say("the phone does not want that: %d", (int)plist_get_int(p, "status", 0));
            }
            take_modes(plist_get(p, "params"));
            plist_free(p);
        }
        drop(t, n);
    }
    return n == 0;
}

static void event_end(void)
{
    s.event_broken = s.finger = false;
    if (s.event) {
        text_free(s.event);
        free(s.event);
        s.event = NULL;
    }
}

static void event_data(Conn *c, const uint8_t *data, int size)
{
    if (!sealed_input(&s.event->sealed, data, size, event_plain, s.event)) {
        say("the connection for commands is broken");
        event_end();
    }
}

static void event_closed(Conn *c)
{
    s.event->c = NULL;
    event_end();
}

static void ask(int thing, int how, const char *why);

static void event_accepted(Conn *c, void *user)
{
    /* One only for each pairing: a second one would use the same keys and nonces for other commands */
    if (s.event || !s.active || s.active->commanded || !(s.event = calloc(1, sizeof(*s.event)))) {
        conn_close(c);
        return;
    }
    s.active->commanded = true;
    s.event->c = c;
    c->data = event_data;
    c->closed = event_closed;
    /* The names are from the radio's side: it writes with "Write" (pyatv has them turned round, as the phone's part) */
    hkdf(s.event->sealed.out, s.active->pair.shared, 32, "Events-Salt", "Events-Write-Encryption-Key");
    hkdf(s.event->sealed.in, s.active->pair.shared, 32, "Events-Salt", "Events-Read-Encryption-Key");
    s.event->sealed.on = true;
    for (int i = 0; i < 2; i++) {
        if (s.has[i].borrowed) {                    /* before this phone came, or before it could be told */
            ask(i, BORROW, "busy");
        }
    }
}

static bool command(Plist *p)
{
    uint8_t *body;
    int size = plist_write(p, &body);
    bool ok = false;

    plist_free(p);
    if (size && s.event && !s.event_broken) {
        ok = text_send(s.event, body, size, "POST /command RTSP/1.0\r\nCSeq: %d\r\nContent-Type: " PLIST
                       "\r\nContent-Length: %d\r\n\r\n", ++s.cseq, size);
        if (!ok) {                                  /* half a block may be out. session_poll() ends it: event_plain() may be at work */
            s.event_broken = true;
            net_wake();
        }
    }
    if (size) {
        free(body);
    }
    return ok;
}

static Plist *named(const char *type)
{
    Plist *p = plist_dict();
    plist_text(p, "type", type);
    return p;
}

static void hid(const char *device, const uint8_t *report, int size)
{
    Plist *p = named("hidSendReport");
    plist_text(p, "uuid", device);
    plist_data(p, "hidReport", report, size);
    command(p);
}

void session_touch(int action, int x, int y)
{
    uint8_t report[5];

    session_lock(true);
    if (s.event && (s.has[THE_SCREEN].on || (s.finger && action == 1))) {     /* a finger does not stay on a lost screen */
        s.finger = action != 1;
        hid(HID_TOUCH, report, hid_touch(report, action != 1, x, y));
    }
    session_lock(false);
}

void session_key(int code, bool down)
{
    uint8_t report[1];
    const char *device;
    int n = hid_key(report, code, down, &device);

    session_lock(true);
    if (s.event && n) {
        hid(device, report, n);
    }
    session_lock(false);
}

void session_show(void)
{
    session_lock(true);
    if (s.event) {
        command(named("requestUI"));
    }
    session_lock(false);
}

void session_picture_lost(void)
{
    session_lock(true);
    if (s.event) {
        command(named("forceKeyFrame"));
    }
    session_lock(false);
}

/* ---- who has what ---- */

/* What the radio borrowed stays with it, whatever the phone's list says: that may be older than the phone's knowledge of it */
static void settle(int thing, bool by_phone)
{
    bool on = s.has[thing].phone && !s.has[thing].borrowed, lent = on && s.has[thing].lent;

    if (on != s.has[thing].on || lent != s.has[thing].was_lent) {
        bool other = on != s.has[thing].on;
        s.has[thing].on = on;
        s.has[thing].was_lent = lent;
        if (thing == THE_SOUND) {
            radio_sound(on, lent);
        } else if (other) {
            video_show(on);
            radio_screen(on, by_phone);
        }
    }
}

static void ask(int thing, int how, const char *why)
{
    Plist *p = named("changeModes"), *params = plist_add(p, "params", plist_dict()), *r;

    /* Names and numbers as a real car sent them: 500 for "the user wants it", 100 for "at any time" */
    plist_text(params, "reasonStr", why);
    r = plist_add(plist_add(params, "resources", plist_array()), NULL, plist_dict());
    plist_int(r, "resourceID", thing == THE_SCREEN ? 1 : 2);
    plist_int(r, "transferType", how);
    if (how == TAKE || how == BORROW) {
        plist_int(r, "transferPriority", 500);
        plist_int(r, how == TAKE ? "takeConstraint" : "unborrowConstraint", 500);
    }
    if (!command(p)) {
        say("no connection for commands: the phone was not asked");
    }
}

void session_transfer(bool screen, int how, const char *why)
{
    int thing = screen ? THE_SCREEN : THE_SOUND;

    session_lock(true);
    if (how == TAKE) {                              /* the reversing camera does not wait for a phone */
        s.has[thing].phone = false;
    } else if (how == BORROW || how == BRING_BACK) {
        s.has[thing].borrowed = how == BORROW;      /* also without a phone */
    }
    settle(thing, false);
    if (s.active) {
        ask(thing, how, why);
    }
    session_lock(false);
}

/* The phone's list: for each thing who has it, 1 the phone, 2 the radio; and who has it for good */
static void take_modes(const Plist *modes)
{
    const Plist *list = plist_get(modes, "resources");

    for (const Plist *r = list && list->kind == P_ARRAY ? list->first : NULL; r; r = r->next) {
        int id = plist_get_int(r, "resourceID", 0), who = plist_get_int(r, "entity", -1);
        if (who >= 0 && (id == 1 || id == 2)) {
            s.has[id - 1].phone = who == 1;
            s.has[id - 1].lent = plist_get_int(r, "permanentEntity", who) != who;
            settle(id - 1, true);
        }
    }
}

/* ---- streams ---- */

static void sound_end(int i)
{
    if (s.sound[i]) {
        if (s.mic == i) {
            s.mic = -1;
            mic_open(false);
        }
        sound_close(s.sound[i]);
        s.sound[i] = NULL;
        sound_stop(CH_MAIN + i);
    }
}

static void screen_end(void)
{
    if (s.screen) {
        screen_close(s.screen);
        s.screen = NULL;
        s.hidden = true;                            /* by video_end() */
    }
}

int sound_rate(int ch) { return s.rate[ch - CH_MAIN]; }
int sound_voices(int ch) { return s.voices[ch - CH_MAIN]; }
int mic_rate(void) { return s.mic < 0 ? 16000 : s.rate[s.mic]; }

enum { MAIN = 100, ALTERNATE = 101, SCREEN = 110 };

/* One stream that the phone wants: the answer's entry goes to @to. False if the request makes no sense */
static bool open_stream(const Plist *p, Plist *to)
{
    int type = plist_get_int(p, "type", -1), port = 0, i = type - MAIN;
    uint8_t in[32], out[32];
    char salt[50];

    if (type != SCREEN && type != MAIN && type != ALTERNATE) {
        say("a stream of type %d is not known: left out", type);
        return true;
    }
    if (!plist_get(p, "streamConnectionID")) {
        say("a stream of type %d without number", type);
        return false;
    }
    snprintf(salt, sizeof(salt), "DataStream-Salt%llu", (unsigned long long)plist_get_int(p, "streamConnectionID", 0));
    hkdf(in, s.active->pair.shared, 32, salt, "DataStream-Output-Encryption-Key");
    hkdf(out, s.active->pair.shared, 32, salt, "DataStream-Input-Encryption-Key");
    if (type == SCREEN) {
        screen_end();
        if (!(s.screen = screen_open(in, &port))) {
            return false;
        }
        say("picture: the phone gets port %d", port);
        if (s.hidden && s.has[THE_SCREEN].on) {
            video_show(true);
        }
        s.hidden = false;
    } else {
        int64_t format = plist_get_int(p, "audioFormat", 0);
        bool input = plist_get_int(p, "input", 0);
        int rate, voices, phone_port = plist_get_int(p, "dataPort", 0);
        if (!format_known(format, &rate, &voices) || !(format & info_sound(CH_MAIN + i, type)) ||
            (input && (voices != 1 || !(format & info_sound(CH_MIC, type)) || phone_port < 1 || phone_port > 65535))) {
            say("sound: format %llx, %s microphone: was not offered", (unsigned long long)format, input ? "with" : "without");
            return false;
        }
        sound_end(i);
        if (!(s.sound[i] = sound_open(CH_MAIN + i, in, out, rate, voices, input ? phone_port : 0, &port))) {
            return false;
        }
        snprintf(s.kind[i], sizeof(s.kind[i]), "%s", plist_get_text(p, "audioType"));
        s.rate[i] = rate;
        s.voices[i] = voices;
        say("sound %d (%.20s): %d Hz, %d voices%s", type, plist_get_text(p, "audioType"), rate, voices, input ? ", microphone" : "");
        sound_start(CH_MAIN + i);
        if (input) {
            if (s.mic >= 0) {
                mic_open(false);
            }
            s.mic = i;
            mic_open(true);
        }
    }
    to = plist_add(to, NULL, plist_dict());
    plist_int(to, "type", type);
    plist_int(to, "dataPort", port);
    return true;
}

void session_mic(const int16_t *samples, int count)
{
    session_lock(true);
    if (s.mic >= 0) {
        sound_mic(s.sound[s.mic], samples, count);
    }
    session_lock(false);
}

void session_ack(int ch)
{
    session_lock(true);
    if (ch == CH_VIDEO && s.screen) {
        screen_ack(s.screen);
    }
    session_lock(false);
}

/* ---- the clock: the radio asks, the phone answers; the packets are in the unofficial AirPlay specification ---- */

enum { FIRST_ASKS = 5, FIRST_MS = 100, ASK_MS = 3000 };

static uint64_t ntp_now(void)
{
    int64_t t = clock_ms();
    return (uint64_t)(t / 1000 + 2208988800LL) << 32 | (uint64_t)(t % 1000) * 0x100000000ULL / 1000;
}

static uint64_t big(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

static void timing_data(Conn *c, const uint8_t *data, int size)
{
    int64_t there, back;

    if (size != 32 || data[0] != 0x80 || data[1] != 0xd3 || !s.asked_at || big(data + 8) != s.asked_at) {
        return;
    }
    there = big(data + 16) - s.asked_at;
    back = big(data + 24) - ntp_now();
    clock_offset = there / 2 + back / 2;
    s.asked_at = 0;
    if (!s.answered++) {
        say("the phone's clock answers");
    }
}

static void timing_closed(Conn *c) { s.timing = NULL; }

static void timing_ask(void)
{
    uint8_t b[32] = { 0x80, 0xd2, 0, 7 };

    s.asked_at = ntp_now();
    for (int i = 0; i < 8; i++) {
        b[24 + i] = s.asked_at >> (56 - 8 * i);
    }
    conn_send_to(s.timing, s.phone_timing, b, sizeof(b));
    s.timing_due = clock_ms() + (++s.asked < FIRST_ASKS ? FIRST_MS : ASK_MS);
}

/* ---- the control connection ---- */

/* The session ends, the phone may begin another one */
static void end_session(void)
{
    bool ran = s.timing != NULL;

    screen_end();
    for (int i = 0; i < 2; i++) {
        sound_end(i);
    }
    event_end();
    if (s.event_listener) {
        conn_close(s.event_listener);
        s.event_listener = NULL;
    }
    if (s.timing) {
        conn_close(s.timing);
        s.timing = NULL;
    }
    s.active = NULL;
    for (int i = 0; i < 2; i++) {
        s.has[i].phone = false;
        settle(i, true);
    }
    if (ran) {
        radio_session(false);
    }
}

const char *session_sound_kind(int ch) { return s.sound[ch - CH_MAIN] ? s.kind[ch - CH_MAIN] : ""; }
bool session_runs(void) { return s.timing != NULL; }

static void control_over(Control *k)
{
    if (k == s.active) {
        say("the session is over");
        end_session();
    }
    for (int i = 0; i < CONTROLS; i++) {
        if (s.control[i] == k) {
            s.control[i] = NULL;
        }
    }
    chip_forget(k);
    text_free(&k->t);
    pair_free(&k->pair);
    free(k);
}

static bool answer(Control *k, int status, const char *type, const uint8_t *body, int size)
{
    char cseq[32], kind[80] = "", line[50] = "";
    bool http = strstr(k->t.head, " HTTP/1.1") != NULL;

    if (*line_of(k->t.head, "CSeq", cseq, sizeof(cseq))) {
        snprintf(line, sizeof(line), "CSeq: %s\r\n", cseq);
    }
    if (size) {
        snprintf(kind, sizeof(kind), "Content-Type: %s\r\n", type);
    }
    return text_send(&k->t, body, size, "%s %d %s\r\n%sServer: AirTunes/" SOURCE_VERSION "\r\n%sContent-Length: %d\r\n\r\n",
                     http ? "HTTP/1.1" : "RTSP/1.0", status, status == 200 ? "OK" : status == 404 ? "Not Found" :
                     status == 470 ? "Connection Authorization Required" : "Bad Request", line, kind, size);
}

static bool answer_plist(Control *k, Plist *p)
{
    uint8_t *body = NULL;
    int size = plist_write(p, &body);
    bool ok = size && answer(k, 200, PLIST, body, size);

    free(body);
    plist_free(p);
    return ok;
}

static bool setup(Control *k, const Plist *p)
{
    const Plist *streams = plist_get(p, "streams");
    Plist *out;

    if (!p || p->kind != P_DICT) {
        return answer(k, 400, NULL, NULL, 0);
    }
    if (!streams && k->commanded) {                 /* its keys for commands are used up: it shall come again and get new ones */
        say("a second session on the same connection: closed");
        return false;
    }
    out = plist_dict();
    if (!streams && !session_runs() && !radio_turn()) {     /* it may stay in our network after a session, and try again */
        say("a session, but the other phone has the screen: closed");
        plist_free(out);
        return false;
    }
    if (!streams) {                                 /* the session itself */
        end_session();
        s.active = k;
        s.event_port = s.timing_port = 0;
        s.phone_timing = plist_get_int(p, "timingPort", 0);
        s.event_listener = net_listen(&s.event_port, event_accepted, NULL);
        s.timing = net_udp(&s.timing_port);
        if (!s.event_listener || !s.timing) {
            plist_free(out);
            return false;
        }
        s.timing->data = timing_data;
        s.timing->closed = timing_closed;
        s.asked = s.answered = 0;
        s.asked_at = 0;
        s.timing_due = clock_ms();
        say("a session with \"%.60s\", iOS %.20s", plist_get_text(p, "name"), plist_get_text(p, "osVersion"));
        radio_session(true);
        plist_int(out, "eventPort", s.event_port);
        plist_int(out, "timingPort", s.timing_port);
        return answer_plist(k, out);
    }
    if (streams->kind != P_ARRAY || !s.event_listener) {
        plist_free(out);
        return answer(k, 400, NULL, NULL, 0);
    }
    Plist *list = plist_add(out, "streams", plist_array());
    int count = 0;
    for (const Plist *m = streams->first; m; m = m->next) {
        if (++count > 8 || !open_stream(m, list)) {
            plist_free(out);
            return answer(k, 400, NULL, NULL, 0);
        }
    }
    return answer_plist(k, out);
}

static bool teardown(Control *k, const Plist *p)
{
    const Plist *streams = plist_get(p, "streams");

    if (!streams) {
        end_session();
        s.active = k;                               /* still paired */
    }
    for (const Plist *m = streams && streams->kind == P_ARRAY ? streams->first : NULL; m; m = m->next) {
        int type = plist_get_int(m, "type", -1);
        if (type == SCREEN) {
            screen_end();
        } else if (type == MAIN || type == ALTERNATE) {
            sound_end(type - MAIN);
        }
    }
    return answer(k, 200, NULL, NULL, 0);
}

static bool from_phone(Control *k, const Plist *p)
{
    const char *type = plist_get_text(p, "type");

    if (!strcmp(type, "modesChanged")) {
        take_modes(plist_get(p, "params"));
    } else {
        say("command \"%.40s\" from the phone: not known, nothing done", type);
    }
    return answer(k, 200, NULL, NULL, 0);
}

static bool control_plain(void *user, const uint8_t *data, int size);

/* The chip has signed, or not. What the phone sent meanwhile is next */
static void signed_by_chip(void *user, const uint8_t *signature, int length)
{
    Control *k = user;
    uint8_t out[32 + 8 + sizeof(chip.certificate) + 128];
    int n = auth_finish(&k->exchange, signature, length, out, sizeof(out));

    k->waits = k->t.c->paused = false;
    if (!(n < 0 ? answer(k, 400, NULL, NULL, 0) : answer(k, 200, BYTES, out, n)) || !control_plain(k, NULL, 0)) {
        control_over(k);
    }
}

static bool request(Control *k, const uint8_t *body, int size)
{
    static uint8_t out[2048];
    char method[20], url[200];
    const char *path;
    Plist *p;
    bool ok;
    int n;

    if (sscanf(k->t.head, "%19s %199s", method, url) != 2) {
        return false;
    }
    path = strncmp(url, "rtsp://", 7) ? url : strchr(url + 7, '/');
    if (config.verbose && strcmp(url, "/feedback")) {
        say("%s %s, %d bytes", method, url, size);
    }
    if (!path) {
        path = "";
    }
    if (!strcmp(method, "GET") && !strcmp(path, "/info")) {
        return answer_plist(k, info_make());
    }
    if (!strcmp(method, "POST") && (!strcmp(path, "/pair-setup") || !strcmp(path, "/pair-verify"))) {
        char type[60];
        if (k->t.sealed.on) {
            return answer(k, 400, NULL, NULL, 0);
        }
        n = path[6] == 's' ? pair_setup(&k->pair, body, size, out, sizeof(out)) : pair_verify(&k->pair, body, size, out, sizeof(out));
        ok = n < 0 ? answer(k, 400, NULL, NULL, 0) : answer(k, 200, *line_of(k->t.head, "Content-Type", type, sizeof(type)) ? type : TLV, out, n);
        if (k->pair.verified && ok) {               /* this answer was the last one in clear */
            hkdf(k->t.sealed.in, k->pair.shared, 32, "Control-Salt", "Control-Write-Encryption-Key");
            hkdf(k->t.sealed.out, k->pair.shared, 32, "Control-Salt", "Control-Read-Encryption-Key");
            k->t.sealed.on = true;
            say("the phone is a known one: sealed from here on");
            if (s.active) {                         /* the phone came again without a goodbye */
                control_over(s.active);
            }
            s.active = k;
        }
        return ok;
    }
    if (!k->t.sealed.on) {
        return answer(k, 470, NULL, NULL, 0);
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/auth-setup")) {
        n = auth_begin(&k->exchange, body, size, out);
        if (n < 0 || !chip_ask(&chip, out, n, signed_by_chip, k)) {
            return answer(k, 400, NULL, NULL, 0);
        }
        k->waits = k->t.c->paused = true;           /* its answer takes the CSeq from t.head, which stays until then */
        return true;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/feedback")) {
        return answer(k, 200, NULL, NULL, 0);
    }
    if (!strcmp(method, "RECORD")) {
        return answer(k, s.event_listener ? 200 : 400, NULL, NULL, 0);
    }
    p = size ? plist_read(body, size) : NULL;
    if (!strcmp(method, "SETUP")) {
        ok = setup(k, p);
    } else if (!strcmp(method, "TEARDOWN")) {
        ok = teardown(k, p);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/command")) {
        ok = from_phone(k, p);
    } else {
        say("%s %s is not known", method, url);
        ok = answer(k, 404, NULL, NULL, 0);
    }
    plist_free(p);
    return ok;
}

static bool control_plain(void *user, const uint8_t *data, int size)
{
    Control *k = user;
    int head, body, n = 0;
    bool sealed = k->t.sealed.on;

    if (size && !keep(&k->t, data, size)) {
        return false;
    }
    while (!k->waits && sealed == k->t.sealed.on && (n = whole(&k->t, &head, &body)) > 0) {
        if (!request(k, k->t.in + head, body)) {
            return false;
        }
        drop(&k->t, n);
    }
    if (sealed != k->t.sealed.on && k->t.have) {    /* what came right behind the last clear request */
        uint8_t *rest = malloc(size = k->t.have);
        bool ok = rest != NULL;
        if (ok) {
            memcpy(rest, k->t.in, size);
            k->t.have = 0;
            ok = sealed_input(&k->t.sealed, rest, size, control_plain, k);
            free(rest);
        }
        return ok;
    }
    return n >= 0;
}

static void control_data(Conn *c, const uint8_t *data, int size)
{
    Control *k = c->user;

    if (k->t.sealed.on ? !sealed_input(&k->t.sealed, data, size, control_plain, k) : !control_plain(k, data, size)) {
        say("the control connection makes no sense: closed");
        control_over(k);
    }
}

static void control_closed(Conn *c)
{
    Control *k = c->user;
    k->t.c = NULL;
    control_over(k);
}

static void control_accepted(Conn *c, void *user)
{
    Control *k, *old = NULL;
    int count = 0;

    for (int i = 0; i < CONTROLS; i++) {
        if ((k = s.control[i])) {
            count++;
            old = k != s.active && (!old || k->number < old->number) ? k : old;
        }
    }
    if (count == CONTROLS) {                        /* idle ones do not keep the phone out */
        say("too many control connections: the oldest without a session goes");
        control_over(old);
    }
    for (int i = 0; i < CONTROLS; i++) {
        if (!s.control[i] && (k = calloc(1, sizeof(*k)))) {
            s.control[i] = k;
            k->number = ++s.controls;
            k->t.c = c;
            c->user = k;
            c->data = control_data;
            c->closed = control_closed;
            return;
        }
    }
    conn_close(c);
}

/* ---- the invitation ---- */

bool session_expects(void) { return s.listener && !s.active; }

static void invite_data(Conn *c, const uint8_t *data, int size)
{
    char text[40];
    int status = 0;

    snprintf(text, sizeof(text), "%.*s", size, (const char *)data);     /* the first bytes are enough */
    if (sscanf(text, "HTTP/1.%*d %d", &status) != 1 || status != 200) {
        say("the phone answers our invitation with %d", status);
    }
    s.invite = NULL;
    conn_close(c);
}

static void invite_closed(Conn *c)
{
    say("the phone does not answer our invitation");
    s.invite = NULL;
}

/* Path and header as others recorded them. The header's form was in no recording that we may use: that it is the name of the radio's
 * Bonjour text is a guess */
void session_invite(Conn *c)
{
    char b[200];
    int n = snprintf(b, sizeof(b), "GET /ctrl-int/1/connect HTTP/1.1\r\nHost: phone.local\r\nAirPlay-Receiver-Device-ID: %s\r\n"
                     "Connection: close\r\n\r\n", pair_device());

    if (s.invite) {
        conn_close(s.invite);
    }
    s.invite = c;
    c->data = invite_data;
    c->closed = invite_closed;
    say("the phone is invited");
    conn_send(c, b, n);
}

int session_open(void)
{
    int port = config.port;

    session_close();
    if (!(s.listener = net_listen(&port, control_accepted, NULL))) {
        return -1;
    }
    say("the phone is expected at port %d", port);
    net_announce(port);
    return port;
}

void session_close(void)
{
    if (s.active) {
        control_over(s.active);
    }
    for (int i = 0; i < CONTROLS; i++) {
        if (s.control[i]) {
            control_over(s.control[i]);
        }
    }
    if (s.invite) {
        conn_close(s.invite);
        s.invite = NULL;
    }
    if (s.listener) {
        conn_close(s.listener);
        s.listener = NULL;
        net_announce(0);
    }
}

int session_poll(void)
{
    int64_t left;

    if (s.event_broken) {
        say("the phone does not take commands any more");
        event_end();
    }
    if (!s.timing || s.phone_timing < 1 || s.phone_timing > 65535) {
        return -1;
    }
    if ((left = s.timing_due - clock_ms()) <= 0) {
        timing_ask();
        left = s.timing_due - clock_ms();
    }
    return left < 0 ? 0 : left;
}
