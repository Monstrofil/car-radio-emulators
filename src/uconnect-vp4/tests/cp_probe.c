/*
 * Checks of the CarPlay receiver's parts without a phone and without a network; for test_carplay.py, also on the radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   cp_probe vectors           ciphers and signatures against the RFCs' numbers
 *   cp_probe recorded          bytes of real iPhones and of an iPad, as others published them
 *   cp_probe speed             how fast this machine opens sealed pictures
 *   cp_probe fuzz ROUNDS SEED  nonsense, and sense with mistakes in it, for every part that reads what a phone sends
 */
#include <sched.h>
#include "../carplay/session.c"
#include "../carplay/monocypher/monocypher.h"
#include "../carplay/monocypher/monocypher-ed25519.h"

/* ---- a platform that keeps everything here ---- */

enum { FAKES = 64 };
typedef struct Fake { Conn c; void (*accepted)(Conn *, void *); void *user; bool dead; } Fake;
static Fake *fakes[FAKES];
static uint8_t sent[70000], shown[70000];
static int sent_size, shown_size, shown_w, shown_h;
static unsigned heard;
static unsigned refuse_sends;                       /* one of so many fails; 0: none */

Config config = { .name = "n", .model = "m", .maker = "k", .serial = "0", .firmware = "0", .hardware = "0", .language = "en",
                  .state = "probe-state", .width = SCREEN_W, .height = SCREEN_H };
static bool loud = true;

void say(const char *format, ...)
{
    va_list args;
    char text[400];

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (loud) {
        puts(text);
    }
}

static int64_t skipped;                             /* time that passes only here */
int64_t clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000 + skipped;
}

static Conn *fake(void)
{
    for (int i = 0; i < FAKES; i++) {
        if (!fakes[i]) {
            fakes[i] = calloc(1, sizeof(Fake));
            return &fakes[i]->c;
        }
    }
    puts("connections are never closed");
    abort();
}

/* Is @c open and @user's? Not by its address alone: another one may have come to the same place */
static bool alive(Conn *c, void *user)
{
    for (int i = 0; i < FAKES; i++) {
        if (fakes[i] && &fakes[i]->c == c) {
            return !fakes[i]->dead && c->user == user;
        }
    }
    return false;
}

static void sweep(void)
{
    for (int i = 0; i < FAKES; i++) {
        if (fakes[i] && fakes[i]->dead) {
            free(fakes[i]);
            fakes[i] = NULL;
        }
    }
}

static unsigned rnd(unsigned below);
bool conn_send(Conn *c, const void *data, int size)
{
    if (refuse_sends && !rnd(refuse_sends)) {
        return false;
    }
    sent_size = size < (int)sizeof(sent) ? size : 0;
    memcpy(sent, data, sent_size);
    return true;
}
bool conn_send_to(Conn *c, int port, const void *data, int size) { return conn_send(c, data, size); }
void conn_close(Conn *c) { ((Fake *)c)->dead = true; }
Conn *net_listen(int *port, void (*accepted)(Conn *, void *), void *user)
{
    Fake *f = (Fake *)fake();
    *port = 1;
    f->accepted = accepted;
    f->user = user;
    return &f->c;
}
Conn *net_udp(int *port) { *port = 1; return fake(); }
void net_wake(void) { }
void net_announce(int port) { }

/* A bus with anything on it */
static uint64_t seed;
static bool deny;                                   /* somebody else has it */
static int transfers;
static bool odd_write(Bus *b, const uint8_t *data, int size) { transfers++; heard += data[size - 1]; return rnd(40); }
static bool odd_read(Bus *b, uint8_t *data, int size)
{
    transfers++;
    for (int i = 0; i < size; i++) {
        data[i] = rnd(3) ? (const uint8_t[]){ 0, 2, 3, 0x10, 64, 128 }[rnd(6)] : rnd(256);
    }
    return rnd(40);
}
static bool odd_lock(Bus *b, bool on) { return !deny; }
static void odd_wait(Bus *b, int milliseconds) { }
Bus *bus_open(void)
{
    static Bus b = { odd_write, odd_read, odd_lock, odd_wait };
    return &b;
}
void video_size(int w, int h) { shown_w = w; shown_h = h; }
void video_data(const uint8_t *data, int size)
{
    shown_size = size < (int)sizeof(shown) ? size : 0;
    memcpy(shown, data, shown_size);
    session_ack(CH_VIDEO);
}
void video_show(bool on) { }
void video_end(void) { }
void sound_start(int ch) { }
void sound_data(int ch, const uint8_t *data, int size)
{
    for (int i = 0; i < size; i++) {
        heard += data[i];                           /* touch them all, for the sanitizer */
    }
}
void sound_stop(int ch) { }
void mic_open(bool on) { }
void radio_sound(bool on, bool lent) { }
void radio_screen(bool on, bool by_phone) { }
bool radio_heard(int ch, const uint8_t *data, int size) { return true; }
bool radio_turn(void) { return true; }
void radio_session(bool on) { }
void role_end(const char *state) { }

static int hex(uint8_t *out, const char *text)       /* spaces anywhere */
{
    int digits = 0;

    for (; *text; text++) {
        const char *at = strchr("0123456789abcdef", *text);
        if (*text != ' ' && at) {
            int v = at - "0123456789abcdef";
            out[digits / 2] = digits & 1 ? out[digits / 2] << 4 | v : v;
            digits++;
        }
    }
    return digits / 2;
}

static void feed_conn(Conn *c, const char *text)
{
    uint8_t b[100];
    int n = hex(b, text);
    c->data(c, b, n);
}

static int bad;
static void same(const char *what, const uint8_t *got, int size, const char *want)
{
    uint8_t b[1024];
    int n = hex(b, want);

    if (n == size && !memcmp(got, b, n)) {
        printf("ok   %s\n", what);
        return;
    }
    printf("BAD  %s: ", what);
    for (int i = 0; i < size; i++) {
        printf("%02x", got[i]);
    }
    puts("");
    bad++;
}

static void is(const char *what, bool ok)
{
    printf("%s %s\n", ok ? "ok  " : "BAD ", what);
    bad += !ok;
}

/* ---- */

static void vectors(void)
{
    uint8_t a[128], b[128], out[256], key[32], nonce[12], more[12];
    static const char text[] = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen "
                               "would be it.";
    int n = sizeof(text) - 1;

    hex(a, "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
    hex(b, "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
    crypto_x25519(out, a, b);
    same("RFC 7748, 5.2", out, 32, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");

    hex(a, "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb");
    crypto_ed25519_key_pair(out, b, a);
    same("RFC 8032, 7.1, public key", b, 32, "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c");
    crypto_ed25519_sign(a, out, (const uint8_t *)"\x72", 1);
    same("RFC 8032, 7.1, signature", a, 64, "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                                            "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    is("RFC 8032, 7.1, check", !crypto_ed25519_check(a, b, (const uint8_t *)"\x72", 1) &&
       crypto_ed25519_check(a, b, (const uint8_t *)"\x73", 1));

    hex(key, "808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    hex(nonce, "070000004041424344454647");
    hex(more, "50515253c0c1c2c3c4c5c6c7");
    seal(out, key, nonce, more, 12, (const uint8_t *)text, n);
    same("RFC 8439, 2.8.2", out, n + 16,
         "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67e"
         "cd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116"
         "1ae10b594f09e26a7e902ecbd0600691");
    is("RFC 8439, opened", unseal(out, key, nonce, more, 12, out, n) && !memcmp(out, text, n));
}

/* An iPhone and a car, from "Won et al., USENIX VehicleSec 2025", tables 4 and 5: the parts without serial numbers */
/* A bus that belongs to somebody else at this moment stays untouched */
static void denied(void)
{
    static const uint8_t challenge[20];
    uint8_t signature[128];
    Chip c = { .size = 900, .protocol = 2, .bus = bus_open() };

    seed = 1;
    deny = true;
    is("no signature without the bus's lock", chip_sign(&c, challenge, 20, signature) == 0 && transfers == 0);
    is("no look at the chip without the bus's lock", !chip_open(&c, bus_open()) && transfers == 0);
    deny = false;
    c.size = 900;
    chip_sign(&c, challenge, 20, signature);
    is("with it there is", transfers > 0);
}

static int numbers[8], number_count, challenge_size;
static bool to_nobody(Iap2 *l, const uint8_t *data, int size) { return conn_send(NULL, data, size); }
static void nothing(Iap2 *l) { }
static void ended(Iap2 *l, const char *why) { printf("link: %s\n", why); }
static void noted(Iap2 *l, int number, const uint8_t *data, int size)
{
    Parameter p;
    Message m;

    if (number_count < 8) {
        numbers[number_count++] = number;
    }
    if (number == 0xaa02 && message_next(&data, data + size, &p) && !p.number) {
        challenge_size = p.size;
    }
    if (number == 0x1d00 || number == 0xaa02) {     /* any answer, so that the numbers go on */
        message_start(&m, number + 1);
        iap2_send(l, &m);
    }
}

static void feed(Iap2 *l, const char *text)
{
    uint8_t b[256];
    int n = hex(b, text);
    iap2_input(l, b, n);
}

static void recorded(void)
{
    static Iap2 l = { .send = to_nobody, .up = nothing, .message = noted, .down = ended };
    Screen *screen;
    uint8_t b[256] = { 0 }, key[32] = { 0 };
    int port;

    iap2_start(&l);
    same("the marker", sent, sent_size, "ff550200ee10");
    l.first = 0xe8;
    feed(&l, "ff550200ee10");
    same("our SYN: the car's, but for the offer", sent, 9, "ff5a001780e80000 28");
    feed(&l, "ff5a001ac01de800c8 017fffff03e80032 1e14010002020101 2c");
    same("the first acknowledgement", sent, sent_size, "ff5a000940e81d005 9");
    feed(&l, "ff5a0010401ee80150 404000061d00 5d");
    same("the answer has the car's numbers", sent, 8, "ff5a001040e91e01");
    feed(&l, "ff5a0010401fe9014e 404000061d02 5b");
    feed(&l, "ff5a00104020e9014d 40400006aa00 d0");
    skipped += 100;
    iap2_poll(&l);
    same("the car's acknowledgement", sent, sent_size, "ff5a000940e9200055");
    feed(&l, "ff5a00284021ea0133 4040001eaa020018000079704ed5f2dc9c7d43f354ec44a4c75b014cdeb7 49");
    is("no answer from us yet to aa00: ack ea is of a packet we did not send", l.sent == 1);
    feed(&l, "ff5a00104022eb0149 40400006aa05 cb");
    is("its messages in order", number_count == 5 && numbers[0] == 0x1d00 && numbers[1] == 0x1d02 && numbers[2] == 0xaa00 &&
       numbers[3] == 0xaa02 && numbers[4] == 0xaa05 && !l.dropped);
    is("its challenge has 20 bytes", challenge_size == 20);

    /* Another iPhone: github.com/cfraz89/slipstream (MIT or Apache-2.0). Its other packets do not have right checksums */
    number_count = 0;
    l.ack = 0x43;
    feed(&l, "ff5a00344044770276 4040002aaa0200240000295edc4346f01a343d579fdff9562f18662a4ad76eeb0059ee81b10f16c68266 5e");
    is("its packet is whole, and left out: we did not offer a session 2", !number_count && !l.dropped && l.ack == 0x44);
    iap2_stop(&l);

    /* An iPad's settings for the decoder: the unofficial AirPlay specification, "screen mirroring" */
    screen = screen_open(key, &port);
    for (int i = 0; i < FAKES; i++) {
        if (fakes[i] && fakes[i]->accepted) {
            Conn *c = fake();
            fakes[i]->accepted(c, fakes[i]->user);
            hex(b, "1f00000001000600 1d9a9f59efde0000 0000584400002244");
            hex(b + 128, "0164c028ffe100106764c028ac56200d814fe59b81010101010004 28ee3cb0");
            c->data(c, b, 128 + 31);
            break;
        }
    }
    is("size of the picture", shown_w == 864 && shown_h == 648);
    same("settings with start codes", shown, shown_size, "000000016764c028ac56200d814fe59b81010101 0000000128ee3cb0");
    screen_close(screen);
    sweep();
}

static void speed(void)
{
    enum { SIZE = 20000 };
    static uint8_t b[SIZE + 16], key[32], nonce[12];
    int64_t begin = clock_ms(), n = 0;

    seal(b, key, nonce, NULL, 0, b, SIZE);
    for (begin = clock_ms(); clock_ms() - begin < 1000; n++) {
        static uint8_t out[SIZE];
        if (!unseal(out, key, nonce, NULL, 0, b, SIZE)) {
            abort();
        }
    }
    printf("sealed pictures: %.1f MB a second\n", n * SIZE / 1e6 * 1000 / (clock_ms() - begin));
    Srp s;
    begin = clock_ms();
    srp_start(&s, "Pair-Setup", "3939");
    printf("first pairing: %d ms for the radio's number\n", (int)(clock_ms() - begin));
    begin = clock_ms();
    crypto_x25519_public_key(key, b);
    crypto_x25519(key, b, key);
    uint8_t pair[64];
    crypto_ed25519_key_pair(pair, key, b);
    crypto_ed25519_sign(b, pair, key, 32);
    crypto_ed25519_check(b, key, key, 32);
    printf("each pairing: about %d ms\n", (int)(clock_ms() - begin));
}

/* ---- nonsense ---- */

static unsigned rnd(unsigned below)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (seed >> 20) % below;
}

static void noise(uint8_t *b, int size)
{
    while (size-- > 0) {
        *b++ = rnd(256);
    }
}

/* Some mistakes, sometimes none */
static int spoil(uint8_t *b, int size, int room)
{
    for (int n = rnd(5); n > 0 && size > 0; n--) {
        int at = rnd(size), length = 1 + rnd(8);
        switch (rnd(4)) {
        case 0:
            b[at] ^= 1 << rnd(8);
            break;
        case 1:
            b[at] = rnd(2) ? 0xff : rnd(256);
            break;
        case 2:
            if (at + length < size) {
                memmove(b + at, b + at + length, size - at - length);
                size -= length;
            }
            break;
        default:
            if (size + length < room) {
                memmove(b + at + length, b + at, size - at);
                size += length;
            }
        }
    }
    return size;
}

static void take_two(Iap2 *l, int number, const uint8_t *data, int size)
{
    const uint8_t *at = data;
    Parameter p;
    Message m;

    while (message_next(&at, data + size, &p)) {
        noise(m.data, 1);
        for (int i = 0; i < p.size; i++) {
            heard += p.data[i];
        }
    }
    if (rnd(4) == 0) {
        message_start(&m, 0x1d01);
        message_add(&m, 1, l->whole, rnd(3000));
        iap2_send(l, &m);
    }
}

static void fuzz_link(void)
{
    static Iap2 l = { .send = to_nobody, .up = nothing, .message = take_two, .down = ended };
    uint8_t b[600];

    if (l.state == LINK_DOWN || rnd(50) == 0) {
        iap2_start(&l);
    }
    for (int i = 0; i < 40 && l.state != LINK_DOWN; i++) {
        int size = rnd(3) ? 0 : 1 + rnd(200), n = 9 + (size ? size + 1 : 0), s1 = 0, s2 = 0;
        if (l.state == LINK_MARKER) {
            feed(&l, "ff550200ee10");
            continue;
        }
        noise(b, sizeof(b));
        b[0] = 0xff;
        b[1] = 0x5a;
        b[2] = n >> 8;
        b[3] = n;
        b[4] = l.state == LINK_SYN ? 0xc0 : rnd(30) ? 0x40 : rnd(256);
        b[5] = rnd(4) ? l.ack + 1 : l.ack + (int)rnd(5) - 2;
        b[6] = l.state == LINK_SYN ? l.first : rnd(4) ? l.first + rnd(3) - 1 : rnd(256);
        b[7] = size ? 1 : 0;
        if (l.state == LINK_SYN) {
            size = 13;
            b[3] = n = 23;
            b[2] = b[7] = 0;
            hex(b + 9, "0105 1000 03e80032 1e14 010002");
        } else if (size > 6 && !l.whole_have && rnd(5)) {
            b[9] = b[10] = 0x40;
            b[11] = rnd(3) ? 0 : 2;
            b[12] = size;
            b[15] = b[17] = 0;
            b[16] = 4 + rnd(20);
        }
        for (int k = 0; k < 8; k++) {
            s1 += b[k];
        }
        b[8] = -s1;
        for (int k = 0; k < size; k++) {
            s2 += b[9 + k];
        }
        if (size) {
            b[9 + size] = -s2;
        }
        if (rnd(8) == 0) {
            n = spoil(b, n, sizeof(b));
        }
        iap2_input(&l, b, n);
        if (rnd(3) == 0) {
            skipped += rnd(400);
            iap2_poll(&l);
        }
    }
    if (rnd(100) == 0) {
        iap2_stop(&l);
    }
}

static void look(const Plist *p)                    /* all of it, for the sanitizer */
{
    for (; p; p = p->next) {
        heard += p->text ? strlen(p->text) : 0;
        for (int i = 0; i < p->size; i++) {
            heard += p->text[i];
        }
        look(p->first);
    }
}

static int plist_with_mistakes(uint8_t *out, int room, const char *type)
{
    Plist *p = plist_dict(), *streams, *m;
    uint8_t *b;
    int n;

    if (type) {
        plist_text(p, "type", type);
        streams = plist_add(plist_add(p, "params", plist_dict()), "resources", plist_array());
        for (int i = 0; i < 3; i++) {
            m = plist_add(streams, NULL, plist_dict());
            plist_int(m, "resourceID", 1 + rnd(3));
            plist_int(m, "entity", rnd(4));
        }
    } else if (rnd(4) == 0) {
        plist_int(p, "timingPort", rnd(3) ? 9 : (int)rnd(1000000) - 1000);
        plist_text(p, "name", "\xc3\xa4 x");
    } else {
        streams = plist_add(p, "streams", plist_array());
        for (int i = rnd(5); i >= 0; i--) {
            m = plist_add(streams, NULL, plist_dict());
            plist_int(m, "type", (int[]){ 100, 101, 110, 96 }[rnd(4)]);
            plist_int(m, "streamConnectionID", rnd(3) ? 7 : -5);
            plist_int(m, "audioFormat", 1LL << (rnd(3) ? 4 : rnd(40)));
            plist_text(m, "audioType", "telephony");
            if (rnd(2)) {
                plist_bool(m, "input", true);
                plist_int(m, "dataPort", rnd(100000));
            }
        }
    }
    n = plist_write(p, &b);
    plist_free(p);
    if (n > room) {
        abort();
    }
    memcpy(out, b, n);
    free(b);
    return rnd(3) ? spoil(out, n, room) : n;
}

static void fuzz_plist(void)
{
    uint8_t b[4096], *again;
    Plist *p = info_make(), *q;
    int n = plist_write(p, &again), m;

    plist_free(p);
    if (n > (int)sizeof(b)) {
        abort();
    }
    memcpy(b, again, n);
    free(again);
    n = rnd(20) ? spoil(b, n, sizeof(b)) : (int)rnd(sizeof(b));
    if ((p = plist_read(b, n))) {
        look(p);
    }
    plist_free(p);
    /* What was written is read as the same */
    p = info_make();
    m = plist_write(p, &again);
    q = plist_read(again, m);
    if (!q || strcmp(plist_get_text(q, "sourceVersion"), SOURCE_VERSION) || plist_get_int(q, "features", 0) != plist_get_int(p, "features", 1)) {
        abort();
    }
    plist_free(p);
    plist_free(q);
    free(again);
}

static void fuzz_pair(void)
{
    static Pair p;
    uint8_t b[700], out[2048];
    int n;

    noise(b, sizeof(b));
    b[0] = 6;
    b[1] = 1;
    b[2] = rnd(12) ? 3 + 2 * rnd(2) : rnd(64) ? 5 : 1;      /* the first message costs much time */
    n = 3;
    b[n] = 3;
    b[n + 1] = 32;
    n += 34;
    b[n] = 4;
    b[n + 1] = 64;
    n += 66;
    b[n] = 5;
    b[n + 1] = rnd(256);
    n += 2 + b[n + 1];
    n = spoil(b, rnd(4) ? n : (int)rnd(sizeof(b)), sizeof(b));
    if (rnd(8)) {
        p.step = 3;                                 /* else it refuses at once */
    }
    if (rnd(4)) {
        b[2] = rnd(4) ? 3 : 1;
        pair_verify(&p, b, n, out, sizeof(out));
        if (p.verified) {
            fputs("a phone out of nowhere is paired\n", stderr);
            exit(1);
        }
    } else {
        pair_setup(&p, b, n, out, sizeof(out));
    }
    if (rnd(500) == 0) {
        pair_free(&p);
    }
}

static int item(uint8_t *out, int kind, const void *data, int size)
{
    out[0] = kind;
    out[1] = size;
    memcpy(out + 2, data, size);
    return 2 + size;
}

static bool within(const uint8_t *in, int n, const uint8_t *what, int size)
{
    for (; n >= size; in++, n--) {
        if (!memcmp(in, what, size)) {
            return true;
        }
    }
    return false;
}

/* A phone with the right keys: what is under its seal has mistakes, or none */
static void fuzz_pair_inside(void)
{
    static uint8_t secret[64], public[32];
    static bool have;
    Pair p = { 0 };
    uint8_t name[60], x[32], key[32], nonce[12], text[200], sign[64], in[400], b[600], out[2048], own[32];
    int size = 1 + rnd(sizeof(name)), n = 0, clean, before;
    bool again = rnd(3);

    noise(name, sizeof(name));
    if (!have || rnd(50) == 0) {
        noise(own, 32);
        crypto_ed25519_key_pair(secret, public, own);
        have = false;
    }
    if (!have) {                                    /* the first pairing, as if the number was right */
        memset(name, 7, size = 36);
        p.srp = calloc(1, sizeof(*p.srp));
        noise(p.srp->key, 64);
        hkdf(x, p.srp->key, 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info");
        hkdf(key, p.srp->key, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info");
        nonce_text(nonce, "PS-Msg05");
        memcpy(text + 32 + size, public, 32);
        p.step = 2;
    } else {
        noise(own, 32);
        b[0] = 6, b[1] = 1, b[2] = 1, b[3] = 3, b[4] = 32;
        crypto_x25519_public_key(b + 5, own);
        memcpy(x, b + 5, 32);
        if (pair_verify(&p, b, 37, out, sizeof(out)) < 100) {
            abort();
        }
        if (again) {
            memset(name, 7, size = 36);
        }
        hkdf(key, p.shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");
        nonce_text(nonce, "PV-Msg03");
        memcpy(text + 32 + size, p.ours, 32);
    }
    memcpy(text, x, 32);
    memcpy(text + 32, name, size);
    crypto_ed25519_sign(sign, secret, text, 64 + size);
    n += item(in + n, 1, name, size);
    if (!have) {
        n += item(in + n, 3, public, 32);
    }
    n += item(in + n, 10, sign, 64);
    memcpy(b + 300, in, before = n);
    n = have ? spoil(in, n, 220) : n;
    clean = n == before && !memcmp(in, b + 300, n);
    b[0] = 6, b[1] = 1, b[2] = have ? 3 : 5, b[3] = 5, b[4] = n + 16;
    seal(b + 5, key, nonce, NULL, 0, in, n);
    if (have) {
        pair_verify(&p, b, n + 21, out, sizeof(out));
        /* A mistake may also sit where nobody looks: then the name and the signature are still whole */
        if (clean ? p.verified != again : p.verified && (!again || !within(in, n, sign, 64) || !within(in, n, name, size))) {
            fputs("the wrong phone is let in, or the right one is not\n", stderr);
            exit(1);
        }
    } else {
        have = pair_setup(&p, b, n + 21, out, sizeof(out)) > 100;
        if (!have) {
            fputs("the first pairing fails\n", stderr);
            exit(1);
        }
    }
    pair_free(&p);
}

/* The chip's thread has its turn */
static void let_chip(void)
{
    session_lock(false);
    while (chip_waiting()) {
        sched_yield();
    }
    session_lock(true);
}

/* The phone's messages up to the chip, through the link */
static void fuzz_accessory(void)
{
    static const int KINDS[] = { 0x1d00, 0x1d02, 0x1d03, 0xaa00, 0xaa02, 0xaa02, 0xaa04, 0xaa05, 0x4300, 0x5000 };
    static uint8_t number;
    uint8_t b[600], challenge[40];
    Message m;
    Conn *c = fake();
    int n;

    if (!accessory_init()) {                        /* mostly a chip that is none; then one that is sensible enough */
        chip.size = rnd(2) ? 0 : 900;
        chip.protocol = 2 + rnd(2);
    }
    accessory_run(c);
    for (int i = rnd(12); i >= 0 && c->data; i--) {
        uint8_t ack = sent[5];                      /* what the radio sent last */
        if (sent_size == 6) {
            feed_conn(c, "ff550200ee10");
            ack = sent[5];
            hex(b + 9, "017fffff03e800321e14010002");
            n = 13;
            b[4] = 0xc0;
            b[7] = 0;
        } else {
            noise(challenge, sizeof(challenge));
            message_start(&m, KINDS[rnd(10)]);
            for (int k = rnd(4); k > 0; k--) {
                message_add(&m, rnd(3), challenge, (int[]){ 20, 32, 0, 19, 40 }[rnd(5)]);
            }
            n = rnd(4) ? m.size : spoil(m.data, m.size, 300);
            memcpy(b + 9, m.data, n);
            b[4] = 0x40;
            b[7] = 1;
        }
        number++;
        b[0] = 0xff, b[1] = 0x5a, b[2] = (n + 10) >> 8, b[3] = n + 10, b[5] = number, b[6] = ack, b[8] = b[9 + n] = 0;
        for (int k = 0; k < 8; k++) {
            b[8] -= b[k];
        }
        for (int k = 0; k < n; k++) {
            b[9 + n] -= b[9 + k];
        }
        c->data(c, b, n + 10);
        skipped += rnd(200);
        if (rnd(3)) {                               /* else its answer comes when nobody waits for it any more */
            let_chip();
        }
        accessory_poll();
    }
    c->closed(c);
    conn_close(c);
    session_close();
    sweep();
}

static Fake *listener(void (*accepted)(Conn *, void *))
{
    for (int i = 0; i < FAKES; i++) {
        if (fakes[i] && !fakes[i]->dead && fakes[i]->accepted && (!accepted || fakes[i]->accepted == accepted)) {
            return fakes[i];
        }
    }
    return NULL;
}

/* The control connection as a paired phone has it, but without its seal: that is only in the way here */
static void fuzz_session(void)
{
    static const char *const LINES[] = {
        "SETUP /setup RTSP/1.0", "SETUP rtsp://1/2 RTSP/1.0", "TEARDOWN /setup RTSP/1.0", "POST /command RTSP/1.0", "RECORD x RTSP/1.0",
        "GET /info RTSP/1.0", "POST /feedback RTSP/1.0", "POST /pair-verify RTSP/1.0", "POST /pair-setup HTTP/1.1", "GET / RTSP/1.0",
        "SETUP /setup RTSP/1.0", "SETUP /setup RTSP/1.0", "POST /command RTSP/1.0", "POST /auth-setup RTSP/1.0",
    };
    static const char *const TYPES[] = { "modesChanged", "duckAudio", "disableBluetooth", "\xe2\x82\xac" };
    uint8_t b[6000], body[4096];
    Control *k = NULL;
    Fake *f = listener(control_accepted);
    int n, line, size;

    if (!f) {
        session_open();
        f = listener(control_accepted);
    }
    for (int i = 0; i < CONTROLS; i++) {
        k = s.control[i] ? s.control[i] : k;
    }
    if (!k) {
        Conn *c = fake();
        control_accepted(c, NULL);
        k = c->user;
    }
    if (rnd(10)) {
        k->t.sealed.on = true;                      /* control_plain() is asked below, behind the seal */
        s.active = k;
        k->commanded = k->commanded && rnd(3);      /* else there would be few streams */
    }
    line = rnd(sizeof(LINES) / sizeof(*LINES));
    size = rnd(8) ? plist_with_mistakes(body, sizeof(body), strstr(LINES[line], "command") ? TYPES[rnd(4)] : NULL) : 0;
    if (strstr(LINES[line], "auth") && rnd(4)) {
        noise(body, size = 33);
        body[0] = 1;
    }
    n = snprintf((char *)b, 1000, "%s\r\nCSeq: %d\r\nContent-Length: %d\r\n\r\n", LINES[line], rnd(100), size);
    if (rnd(10) == 0) {
        n = spoil(b, n, 1000);
    }
    memcpy(b + n, body, size);
    n += size;
    Conn *c = k->t.c;
    if (rnd(20)) {
        if (!control_plain(k, b, n)) {
            control_over(k);
        }
    } else {
        c->data(c, b, n);
    }
    /* The other connections of the session */
    if ((f = listener(event_accepted)) && rnd(3) == 0) {
        f->accepted(fake(), f->user);
    }
    if (s.event) {
        n = snprintf((char *)b, 1000, "RTSP/1.0 %d OK\r\nContent-Length: %d\r\n\r\n", rnd(5) ? 200 : 400, size);
        memcpy(b + n, body, size);
        n = spoil(b, n + size, sizeof(b));
        if (rnd(20) == 0) {
            s.event->c->data(s.event->c, b, n);
        } else if (!event_plain(s.event, b, n)) {
            event_end();
        }
    }
    session_touch(rnd(3), rnd(1000) - 100, rnd(1000) - 100);
    session_key(85 + rnd(5), rnd(2));
    session_transfer(rnd(2), rnd(5), "test");
    if (rnd(9) == 0) {
        session_show();
        session_picture_lost();
    }
    int16_t samples[1000] = { 0 };
    session_mic(samples, rnd(1000));
    skipped += rnd(1000);
    session_poll();
    if (s.timing && rnd(4)) {
        noise(b, 40);
        b[0] = 0x80;
        b[1] = 0xd3;
        for (int i = 0; i < 8 && rnd(9); i++) {
            b[8 + i] = s.asked_at >> (56 - 8 * i);
        }
        s.timing->data(s.timing, b, rnd(4) ? 32 : rnd(40));
    }
    if (rnd(60) == 0) {
        session_close();
    }
    if (rnd(3)) {
        let_chip();
    }
    sweep();
}

static void fuzz_screen(void)
{
    static const uint8_t key[32];
    static Screen *screen;
    static Conn *c;
    static uint64_t count;
    uint8_t b[128 + 700], nonce[12];
    int size = rnd(600), port, n;

    if (!screen || rnd(20) == 0 || !alive(c, screen)) {
        if (screen) {
            screen_close(screen);
            sweep();
        }
        screen = screen_open(key, &port);
        Fake *f = NULL;
        for (int i = 0; i < FAKES; i++) {
            f = fakes[i] && !fakes[i]->dead && fakes[i]->user == screen ? fakes[i] : f;
        }
        c = fake();
        f->accepted(c, screen);
        count = 0;
    }
    memset(b, 0, 128);
    noise(b + 128, size);
    b[4] = rnd(3) ? 0 : rnd(6);
    hex(b + 16, "0000584400002244");
    if (b[4] == 1) {
        size = hex(b + 128, "0164c028ffe100106764c028ac56200d814fe59b81010101010004 28ee3cb0");
        if (rnd(2)) {
            size = spoil(b + 128, size, 600);
        }
    }
    b[0] = size;
    b[1] = size >> 8;
    if (b[4] == 0 && size >= 16) {
        for (int at = 0, k; at + 4 < size - 16; at += 4 + k) {      /* sizes in front of the parts, mostly right */
            k = rnd(size - 16 - at - 4) + 1;
            k = rnd(30) ? k : (int)rnd(1 << 30);
            b[128 + at] = k >> 24;
            b[129 + at] = k >> 16;
            b[130 + at] = k >> 8;
            b[131 + at] = k;
            if (k > 700) {
                break;
            }
        }
        if (rnd(30)) {
            nonce_number(nonce, count++);
            seal(b + 128, key, nonce, b, 128, b + 128, size - 16);
        }
    }
    n = rnd(100) ? 128 + size : spoil(b, 128 + size, sizeof(b));
    for (int at = 0, k; at < n && alive(c, screen); at += k) {
        k = 1 + rnd(n - at);
        c->data(c, b + at, k);
    }
}

static void fuzz_sound(void)
{
    static const uint8_t key[32];
    static Stream *sound;
    static uint16_t number;
    uint8_t b[600], nonce[12];
    int size = 4 * rnd(100), port;

    if (!sound) {
        sound = sound_open(CH_MAIN, key, key, 48000, 2, 0, &port);
    }
    number += rnd(5) ? 1 : rnd(40) - 20;
    noise(b, sizeof(b));
    b[0] = 0x80;
    b[1] = 100;
    b[2] = number >> 8;
    b[3] = number;
    nonce_number(nonce, rnd(1000));
    seal(b + 12, key, nonce, b + 4, 8, b + 12, size);
    memcpy(b + 12 + size + 16, nonce + 4, 8);
    for (int i = 0; i < FAKES; i++) {
        if (fakes[i] && fakes[i]->c.user == sound) {
            fakes[i]->c.data(&fakes[i]->c, b, rnd(5) ? size + 36 : spoil(b, size + 36, sizeof(b)));
        }
    }
    if (rnd(200) == 0) {
        sound_close(sound);
        sound = NULL;
        sweep();
    }
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";

    if (!strcmp(what, "vectors")) {
        vectors();
        denied();
    } else if (!strcmp(what, "recorded")) {
        recorded();
    } else if (!strcmp(what, "speed")) {
        speed();
    } else if (!strcmp(what, "fuzz") && argc == 4) {
        session_lock(true);                         /* as the platform does it: the chip's thread takes it for its answers */
        loud = false;
        refuse_sends = 300;
        seed = strtoull(argv[3], NULL, 10) * 0x9e3779b97f4a7c15ULL + 1;
        if (!freopen("/dev/null", "w", stdout) || !pair_init()) {
            fputs("no state folder\n", stderr);
            return 1;
        }
        for (int i = atoi(argv[2]); i > 0; i--) {
            fuzz_link();
            fuzz_plist();
            fuzz_pair();
            fuzz_pair_inside();
            if (rnd(10) == 0) {                     /* it ends the session of the others */
                fuzz_accessory();
            }
            fuzz_session();
            fuzz_screen();
            fuzz_sound();
        }
    } else {
        return 2;
    }
    return bad != 0;
}
