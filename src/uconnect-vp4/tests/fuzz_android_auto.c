/*
 * aa-receiver's reader against a phone that means harm: frames that are nearly right, by chance. "fuzz SEED SECONDS"
 * TLS is taken out, so that every byte reaches the code behind it; that code is what is tested, with gcc's sanitizers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <time.h>
#include <unistd.h>

static struct { uint8_t data[1 << 17]; int from, to; } pipes[2];

static int pipe_in(BIO *b, const void *data, int size)
{
    int n = b != NULL;

    if (pipes[n].from == pipes[n].to) {
        pipes[n].from = pipes[n].to = 0;
    }
    if (size > (int)sizeof(pipes[n].data) - pipes[n].to) {
        abort();
    }
    if (size) {
        memcpy(pipes[n].data + pipes[n].to, data, size);
    }
    pipes[n].to += size;
    return size;
}

static int pipe_out(int n, void *data, int size)
{
    int there = pipes[n].to - pipes[n].from;

    size = size < there ? size : there;
    memcpy(data, pipes[n].data + pipes[n].from, size);
    pipes[n].from += size;
    return size;
}

/* The two BIOs: s.in is NULL here, s.out is not */
#define BIO_write(b, data, size) pipe_in(b, data, size)
#define BIO_read(b, data, size) ((void)(b), pipe_out(1, data, size))
#undef BIO_ctrl_pending
#define BIO_ctrl_pending(b) (pipes[(b) != NULL].to - pipes[(b) != NULL].from)
#define SSL_read(ssl, data, size) pipe_out(0, data, size)
#define SSL_write(ssl, data, size) pipe_in(s.out, data, size)
#define SSL_pending(ssl) 0
#define SSL_get_error(ssl, r) ((r) < 0 ? SSL_ERROR_SSL : SSL_ERROR_WANT_READ)
#define SSL_do_handshake(ssl) ((int)(chance(3)) - 1)
#define SSL_get_version(ssl) "none"
#undef SSL_get_cipher_name
#define SSL_get_cipher_name(ssl) "none"
#define usleep(us) ((void)(us))
static unsigned chance(unsigned below);
#include "../android-auto/session.c"
#undef usleep

Config config = { .bluetooth = "00:00:5E:00:53:01" };
Platform platform;
static unsigned long long state;
static long frames, messages, sessions, told, sent;
static uint8_t touched;

static unsigned chance(unsigned below)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (state >> 20) % below;
}

/* ---- the rest of the receiver: looks at all that it gets ---- */

void say(const char *format, ...)
{
    char line[4096];
    va_list args;

    va_start(args, format);
    if (vsnprintf(line, sizeof(line), format, args) >= (int)sizeof(line)) {
        abort();
    }
    va_end(args);
}

void control_tell(int kind, const char *format, ...)
{
    char line[1024];
    va_list args;

    va_start(args, format);
    if (vsnprintf(line, sizeof(line), format, args) >= (int)sizeof(line) || kind < 0 || kind >= TELL_COUNT) {
        abort();
    }
    va_end(args);
    for (const char *p = line; *p; p++) {
        if ((unsigned char)*p < ' ' && *p != '\t') {
            fprintf(stderr, "a control character in a line for the car\n");
            abort();
        }
    }
    told++;
}

static void look(const uint8_t *data, int size)
{
    if (size < 0) {
        abort();
    }
    for (int i = 0; i < size; i++) {
        touched ^= data[i];
    }
}

void video_data(const uint8_t *data, int size) { look(data, size); session_ack(CH_VIDEO); messages++; }
void video_show(bool on) { }
void video_allow(bool on) { }
void video_end(void) { }
void sound_start(int ch) { }
void sound_data(int ch, const uint8_t *data, int size) { look(data, size); session_ack(ch); messages++; }
void sound_stop(int ch) { }
void sound_drop(int ch) { }
void mic_open(bool on) { }
bool control_sound(Sound how) { return how != SOUND_OFF; }
void link_again(void) { }
void show_state(const char *state) { }
void show_leave(void) { }

/* ---- the phone ---- */

static uint8_t bytes[1 << 20];
static int size, at;

static void put_byte(int b) { if (size < (int)sizeof(bytes)) bytes[size++] = b; }

static void add_varint(unsigned long long v)
{
    for (; v > 0x7f; v >>= 7) {
        put_byte(v | 0x80);
    }
    put_byte(v);
}

static unsigned long long some_number(void)
{
    static const unsigned long long edges[] = { 0x7f, 0x80, 0x7fffffff, 0x80000000, 0xffffffff, 1ull << 32, ~0ull >> 1, 1ull << 63, ~0ull,
                                                 ~0ull - 8, 1000000 };
    return chance(3) ? chance(chance(2) ? 4 : 26) : edges[chance(sizeof(edges) / sizeof(edges[0]))];
}

/* Fields as the protocol has them, now and then with a wrong length or type */
static void put_fields(int deep)
{
    static uint8_t inner[8][1 << 14];

    for (int n = chance(8); n-- > 0; ) {
        int field = chance(20) ? 1 + (int)chance(chance(3) ? 4 : 17) : (int)chance(5000), start, length;

        switch (chance(20)) {
        case 0:
            add_varint(field << 3 | chance(8));
            break;
        case 1 ... 9:
            add_varint(field << 3);
            add_varint(some_number());
            break;
        default:
            add_varint(field << 3 | 2);
            start = size;
            if (deep && chance(2)) {
                put_fields(deep - 1);
            } else {
                int digits = chance(3);

                for (int i = chance(20) ? chance(40) : chance(900); i-- > 0; ) {
                    put_byte(!digits ? (unsigned)"0123456789.,"[chance(12)] : chance(4) ? 'a' + chance(26) : chance(256));
                }
            }
            length = size - start;
            if (length > (int)sizeof(inner[0])) {
                length = sizeof(inner[0]);
            }
            memcpy(inner[deep], bytes + start, length);
            size = start;
            add_varint(chance(40) ? (unsigned long long)length : some_number());
            for (int i = 0; i < length; i++) {
                put_byte(inner[deep][i]);
            }
        }
    }
}

static void put_frame(void)
{
    static const int control[] = { 5, 11, 12, 13, 17, 18, 23, 2, 3, 15, 16 };        /* the last four may end it */
    static uint8_t copy[1 << 16];
    int channel = s.state == NEW || s.state == SHAKING ? 0 : chance(3000) ? chance(CH_COUNT) : chance(256), flags = FIRST | LAST | ENCRYPTED, number, start, length, whole;

    number = chance(30) == 0 ? (int)chance(0x10000) : channel ? (chance(4) ? 0x8000 + (int)chance(10) : (int)chance(2)) :
        control[chance(chance(15) ? 7 : 11)];
    flags |= channel && (number == OPEN_REQUEST || number == CLOSE) ? CONTROL : 0;
    if (channel && chance(12) == 0) {
        flags |= CONTROL;
        number = chance(3) ? OPEN_REQUEST : CLOSE;
    }
    if (s.state != SECURED && chance(10)) {         /* the start is in the clear */
        flags = FIRST | LAST;
        number = s.state == NEW ? VERSION_RESPONSE : HANDSHAKE;
    }
    if (chance(3000) == 0) {
        flags = chance(16);
    }
    start = size;
    put_byte(number >> 8);
    put_byte(number);
    if (number == VERSION_RESPONSE && !channel) {
        for (int i = 0; i < 6; i++) {
            put_byte(i < 4 ? chance(256) : 0);
        }
    }
    put_fields(3);
    for (int i = chance(12) ? 0 : chance(4); i-- > 0; ) {
        bytes[start + chance(size - start)] ^= 1 << chance(8);
    }
    if (chance(60) == 0) {
        size = start + 2 + chance(size - start - 1);
    }
    length = whole = size - start;
    length = whole = length > (int)sizeof(copy) - 1 ? (int)sizeof(copy) - 1 : length;
    memcpy(copy, bytes + start, length);
    size = start;
    for (int done = 0; done < whole || !whole; done += length) {
        bool split = whole - done > 1 && !chance(6);

        length = split ? 1 + (int)chance(whole - done - 1) : whole - done;
        if ((flags & 3) == 3) {
            put_byte(channel);
            put_byte((flags & ~3) | (done ? 0 : FIRST) | (split ? 0 : LAST));
        } else {
            put_byte(channel);
            put_byte(flags);
        }
        put_byte(length >> 8);
        put_byte(length);
        if (!done && split && (flags & 3) == 3) {
            unsigned long long v = chance(1000) ? (unsigned)whole : some_number();
            put_byte(v >> 24);
            put_byte(v >> 16);
            put_byte(v >> 8);
            put_byte(v);
        }
        for (int i = 0; i < length; i++) {
            put_byte(copy[done + i]);
        }
        frames++;
        if (!whole) {
            break;
        }
    }
}

static int phone_read(Link *link, uint8_t *data, int room)
{
    int n;

    if (at == size) {
        at = size = 0;
        while (size < (s.state == SECURED ? 2000 : 1)) {
            put_frame();
        }
    }
    n = 1 + chance(room);
    n = n < size - at ? n : size - at;
    memcpy(data, bytes + at, n);
    at += n;
    return n;
}

static bool phone_write(Link *link, const uint8_t *data, int count) { look(data, count); sent++; return chance(20000); }

int main(int argc, char **argv)
{
    Link link = { phone_read, phone_write, NULL };
    static const int16_t samples[3000];
    time_t end = time(NULL) + (argc > 2 ? atoi(argv[2]) : 5);

    state = argc > 1 ? strtoull(argv[1], NULL, 0) * 2 + 1 : 1;
    for (; time(NULL) < end; sessions++) {
        memset(&s, 0, sizeof(s));
        pipes[0].from = pipes[0].to = pipes[1].from = pipes[1].to = 0;
        at = size = 0;
        s.out = (BIO *)&pipes[1];
        s.link = &link;
        s.state = chance(4) ? SECURED : NEW;
        status_handsfree(chance(3));
        for (int ch = 1; s.state == SECURED && ch < CH_COUNT; ch++) {
            s.ch[ch].open = chance(10);
        }
        while (!s.failed && frame()) {
            switch (chance(400)) {                  /* the radio does something meanwhile */
            case 0: session_driving(chance(2)); break;
            case 1: session_night(chance(2)); break;
            case 2: session_sound_lost(); break;
            case 3: session_sound_chosen(); break;
            case 4: session_sound_pause(PAUSE_RADIO, chance(2)); break;
            case 5: session_phone(chance(3)); break;
            case 6: session_guidance(); break;
            case 7: session_page(chance(2)); break;
            case 8: session_touch(chance(3), (int)chance(900) - 50, chance(480)); break;
            case 9: session_press(KEY_NEXT); break;
            case 10: session_mic(samples, chance(3000)); break;
            case 11: chance(20) ? (void)0 : session_end(); break;
            }
        }
        close_all();
        for (int ch = 0; ch < CH_COUNT; ch++) {
            free(s.ch[ch].data);
        }
    }
    printf("%ld sessions, %ld frames, %ld with media, %ld answers, %ld lines for the car (%d)\n", sessions, frames, messages, sent, told,
           touched);
    return !told || !messages;
}
