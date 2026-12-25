/*
 * Checks of the cable's parts without a phone: blocks, USB requests, the change of roles, Bonjour, and lwIP behind them.
 * For test_carplay_usb.py. lwIP is built with MEMP_MEM_MALLOC here, so that the sanitizer sees each of its pieces.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   cp_cable known              blocks and packets with a known meaning
 *   cp_cable fuzz ROUNDS SEED   nonsense, and sense with mistakes in it
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../carplay/usb.h"

Config config = { .name = "Radio", .model = "m", .maker = "k", .serial = "0", .firmware = "0", .hardware = "0", .language = "en",
                  .state = "cable-state", .width = SCREEN_W, .height = SCREEN_H };

static int64_t now = 1000000;
int64_t clock_ms(void) { return now; }
void say(const char *format, ...) { }
void net_wake(void) { }
void session_lock(bool on) { }
bool session_runs(void) { return false; }
void radio_state(const char *state) { }

static int bad;
static void is(const char *what, bool ok)
{
    printf("%s  %s\n", ok ? "ok " : "BAD", what);
    bad += !ok;
}

/* A rule that no input may break */
#define must(rule) do { if (!(rule)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #rule); abort(); } } while (0)

static uint64_t seed = 1;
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

/* A few bytes changed, now and then cut */
static int spoil(uint8_t *b, int size)
{
    for (int i = rnd(4); i > 0 && size; i--) {
        b[rnd(size)] = rnd(3) ? rnd(256) : (const uint8_t[]){ 0, 1, 0x7f, 0x80, 0xff, 0xc0 }[rnd(6)];
    }
    return rnd(8) ? size : (int)rnd(size + 1);
}

/* So that the sanitizer sees the end of what is given to a part */
#define EXACT(call, data, size) do { \
        uint8_t *exact = malloc((size) ? (size) : 1); \
        memcpy(exact, data, size); \
        call; \
        free(exact); \
    } while (0)

/* ---- the port: one that keeps to the rules of usb.h, and wants them kept ---- */

static struct { bool open, busy; const uint8_t *from; uint8_t *to; int size, packet; } ends[2][16];
static bool device, pulled, high = true, request;
static uint8_t *zero_to; static int zero_size;
static int answers, stalls, asked;
static uint8_t asked_for[8], last_reply[256]; static int last_size;

static int slot(int endpoint) { must(!(endpoint & 0x70)); return endpoint & 15; }
#define END(e) ends[(e) >> 7][slot(e)]

void port_turn(bool on) { device = on; }
void port_again(void) { }
void port_pull(bool on) { pulled = on; }
bool port_high(void) { return high; }
int port_poll(void) { return -1; }

void port_ask(const uint8_t setup[8])
{
    must(!device && !asked);
    memcpy(asked_for, setup, 8);
    asked = 1;
}

void port_open(int e, int kind, int packet)
{
    memset(&END(e), 0, sizeof(END(e)));
    END(e).open = true;
    END(e).packet = packet;
}

void port_close(int e) { memset(&END(e), 0, sizeof(END(e))); }

void port_read(int e, uint8_t *to, int size)
{
    if (!e) {
        must(request && !zero_to && size <= 8);
        zero_to = to;
        zero_size = size;
        return;
    }
    must(END(e).open && !END(e).busy && !(size % END(e).packet));
    END(e).busy = true;
    END(e).to = to;
    END(e).size = size;
}

void port_write(int e, const uint8_t *data, int size, bool end)
{
    if (!e) {
        must(request && size <= (int)sizeof(last_reply));
        request = false;
        answers++;
        last_size = size;
        if (size) {
            memcpy(last_reply, data, size);
        }
        return;
    }
    must(e & 0x80 && END(e).open && !END(e).busy && size > 0);
    END(e).busy = true;
    END(e).from = data;
    END(e).size = size;
}

void port_stall(int e, bool on)
{
    if (!e) {
        must(request && on);
        request = false;
        stalls++;
        return;
    }
    must(END(e).open);
}

static void ask(int type, int code, int value, int index, int length)
{
    uint8_t setup[8] = { type, code, value, value >> 8, index, index >> 8, length, length >> 8 };

    must(!request);
    request = true;
    zero_to = NULL;
    gadget_setup(setup);
    if (request) {
        must(zero_to);                              /* it wants its data first */
        noise(zero_to, zero_size);
        if (rnd(2)) {
            memcpy(zero_to, "\0\x30\0\0", 4);
        }
        gadget_done(0, rnd(9) ? zero_size : (int)rnd(zero_size + 1));
    }
    must(!request);                                 /* each request has one answer */
}

/* What the radio sends: the phone takes it */
static void drain(int e)
{
    for (int i = 0; i < 1000 && END(e).busy; i++) {
        uint8_t *copy = malloc(END(e).size);
        memcpy(copy, END(e).from, END(e).size);
        free(copy);
        END(e).busy = false;
        gadget_done(e, END(e).size);
    }
}

/* What the phone sends */
static void deliver(int e, const uint8_t *data, int size)
{
    if (END(e).busy && size <= END(e).size) {
        memcpy(END(e).to, data, size);
        END(e).busy = false;
        gadget_done(e, size);
    }
}

/* ---- the rest of the receiver: a listener that answers what comes ---- */

static Conn *phone, *listener, *udp;
static unsigned heard;
static void take(Conn *c, const uint8_t *data, int size)
{
    for (int i = 0; i < size; i++) {
        heard += data[i];
    }
    if (rnd(3) == 0) {
        conn_send(c, data, size);
    }
    if (c != udp && rnd(30) == 0) {
        conn_close(c);
    } else if (rnd(10) == 0) {
        c->paused = !c->paused;
    }
}
static void gone(Conn *c) { heard++; }
static void accepted(Conn *c, void *user) { c->data = take; c->closed = gone; }
static void phone_gone(Conn *c) { phone = NULL; }
static void phone_data(Conn *c, const uint8_t *data, int size) { heard += data[size - 1]; if (rnd(4) == 0) { conn_send(c, data, size); } }
void accessory_run(Conn *c) { phone = c; c->data = phone_data; c->closed = phone_gone; }
bool session_expects(void) { return rnd(2); }
void session_invite(Conn *c) { c->data = take; c->closed = gone; conn_send(c, "GET", 3); }
bool random_bytes(void *data, int size) { noise(data, size); return true; }
const char *pair_device(void) { return "02:11:22:33:44:55"; }
int info_texts(char (*texts)[100], int most) { strcpy(texts[0], "a=1"); memset(texts[1], 'x', 99); texts[1][99] = 0; return 2; }

/* ---- blocks ---- */

static int frames; static uint8_t first_frame[FRAME_MAX]; static int first_size;
static void count(const uint8_t *data, int size)
{
    must(size >= FRAME_MIN && size <= FRAME_MAX);
    if (!frames++) {
        memcpy(first_frame, data, first_size = size);
    }
    heard += data[0] + data[size - 1];
}

static void put16(uint8_t *p, int v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }     /* the network's order */

/* A block as another program may make it: several tables, in any order, with mistakes */
static int make_block(uint8_t *b, int room)
{
    int at = 12, last = 10, n = rnd(4);

    memset(b, 0, room);
    memcpy(b, "NCMH", 4);
    put16(b + 4, 12);
    for (int t = 0; t <= n && at < room - 3000; t++) {
        int table = at, count = 1 + rnd(5);
        memcpy(b + table, "NCM0", 4);
        put16(b + table + 4, 8 + 4 * (count + 1));
        put16(b + last, table);
        last = table + 6;
        at += 8 + 4 * (count + 1);
        for (int i = 0; i < count && at < room - 1600; i++) {
            int size = 14 + rnd(rnd(3) ? 60 : 1501);
            put16(b + table + 8 + 4 * i, at);
            put16(b + table + 10 + 4 * i, size);
            noise(b + at, size < 60 ? size : 60);
            at = (at + size + 3) & ~3;
        }
    }
    put16(b + 8, rnd(20) ? at : 0);
    return at;
}

static void fuzz_blocks(void)
{
    static uint8_t b[NCM_BLOCK];
    static NcmBlock block;
    int size = make_block(b, 9000), n, added = 0;

    if (rnd(5)) {
        for (int i = rnd(4); i > 0; i--) {          /* mostly in the numbers */
            put16(b + 2 * rnd(rnd(2) ? 30 : size / 2), rnd(3) ? rnd(size + 8) : rnd(65536));
        }
        size = rnd(6) ? size : (int)rnd(size + 1);
    }
    frames = 0;
    EXACT(n = ncm_read(exact, size, count), b, size);
    must(n < 0 ? !frames : n == frames);

    /* and there and back */
    ncm_begin(&block);
    int room = NCM_BLOCK_MIN + rnd(NCM_BLOCK - NCM_BLOCK_MIN + 1);
    noise(b, 40);
    for (int length = 14 + rnd(1501); ncm_add(&block, b, length, room); length = 14 + rnd(rnd(2) ? 100 : 1501)) {
        added++;
    }
    if (added) {
        n = ncm_end(&block, 1);
        must(n <= room && added <= NCM_FRAMES);
        frames = 0;
        EXACT(must(ncm_read(exact, n, count) == added), block.data, n);
    }
}

/* ---- requests and transfers ---- */

static void fuzz_gadget(void)
{
    static const uint8_t TYPES[] = { 0, 0x80, 1, 0x81, 2, 0x82, 0x21, 0xa1, 0x40, 0xc0 };
    static const int CODES[] = { 0, 1, 3, 5, 6, 8, 9, 10, 11, 0x43, 0x80, 0x83, 0x84, 0x85, 0x86, 0x87, 0x8a };
    static const int ENDS[] = { 0, 1, 2, 0x81, 1, 0x82, 0x83, 3 };
    uint8_t b[2000];

    for (int i = 0; i < 20; i++) {
        switch (rnd(8)) {
        case 0:
            ask(0, 9, rnd(8) ? 1 : rnd(3), 0, 0);
            break;
        case 1:
            ask(1, 11, rnd(8) ? 1 : rnd(3), 2, 0);
            break;
        case 2:
        case 3:
            ask(TYPES[rnd(sizeof(TYPES))], CODES[rnd(sizeof(CODES) / sizeof(*CODES))], rnd(3) ? rnd(3) << (8 * rnd(2)) : rnd(65536),
                ENDS[rnd(8)], rnd(3) ? rnd(40) : rnd(65536));
            break;
        case 4:
            noise(b, sizeof(b));
            gadget_iap2(b, 1 + rnd(2000));
            break;
        case 5:
            noise(b, sizeof(b));
            deliver(1, b, rnd(2000));
            break;
        case 6:
            drain(0x81);
            drain(0x82);
            drain(0x83);
            break;
        default:
            if (rnd(5) == 0) {
                high = rnd(4);
                role_bus(rnd(4));
            }
        }
        net_poll();
    }
}

/* ---- the change of roles ---- */

static void fuzz_role(void)
{
    static const uint8_t yes[4] = { 1 };
    uint8_t b[8];

    for (int i = 0; i < 30; i++) {
        if (asked && rnd(4)) {
            asked = 0;
            noise(b, 8);
            if (rnd(4)) {
                role_answer(yes, 4);
            } else {
                role_answer(b, (int)rnd(8) - 1);
            }
        }
        switch (rnd(6)) {
        case 0:
            if (!device && !asked) {
                role_found(rnd(4) ? 0x05ac : 0x1234, 0x1200 + rnd(400));
            }
            break;
        case 1:
            if (!device) {
                asked = 0;
                role_left();
            }
            break;
        case 2:
            if (device) {
                role_bus(rnd(4));
            }
            break;
        case 3:
            if (device && pulled) {
                ask(0, 9, 1, 0, 0);
            }
            break;
        default:
            now += rnd(3000);
            role_poll();
        }
        net_poll();
    }
    /* silence for a minute: whatever it was, the port is a host again, and a new phone is asked */
    for (int i = 0; i < 30; i++) {
        if (asked) {
            asked = 0;
            role_answer(NULL, -1);
        }
        if (device) {
            role_bus(BUS_IDLE);
        }
        now += 2000;
        net_poll();
    }
    must(!device);
    role_left();
    now += 10000;
    net_poll();
    role_found(0x05ac, 0x12a8);
    must(asked && asked_for[1] == 0x53);
    asked = 0;
    role_left();
}

/* ---- packets for lwIP and Bonjour ---- */

static uint8_t theirs[6] = { 6, 0x11, 0x22, 0x33, 0x44, 0x55 }, ours[6] = { 2, 0x11, 0x22, 0x33, 0x44, 0x55 };
static uint8_t their_address[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 4, 0x11, 0x22, 0xff, 0xfe, 0x33, 0x44, 0x55 };
static uint8_t our_address[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x22, 0xff, 0xfe, 0x33, 0x44, 0x55 };
static uint8_t names_address[16] = { 0xff, 2, [15] = 0xfb };

static void checksum(uint8_t *p, int size, int at, int protocol)
{
    uint32_t s = size + protocol;

    p[40 + at] = p[41 + at] = 0;
    for (int i = 0; i < 32; i++) {
        s += p[8 + i] << (i & 1 ? 0 : 8);
    }
    for (int i = 0; i < size; i++) {
        s += p[40 + i] << (i & 1 ? 0 : 8);
    }
    s = (s & 0xffff) + (s >> 16);
    s = (s & 0xffff) + (s >> 16);
    p[40 + at] = ~s >> 8;
    p[41 + at] = ~s;
}

/* An IPv6 packet around @size bytes at p + 40, and the frame around it */
static void send_packet(uint8_t *frame, int protocol, int size, const uint8_t *to, int checksum_at)
{
    uint8_t *p = frame + 14;

    memcpy(frame, to[0] == 0xff ? (uint8_t[]){ 0x33, 0x33, to[12], to[13], to[14], to[15] } : ours, 6);
    memcpy(frame + 6, theirs, 6);
    frame[12] = 0x86;
    frame[13] = 0xdd;
    memset(p, 0, 8);
    p[0] = 0x60;
    p[4] = size >> 8;
    p[5] = size;
    p[6] = protocol;
    p[7] = 255;
    memcpy(p + 8, their_address, 16);
    memcpy(p + 24, to, 16);
    if (checksum_at >= 0 && size > checksum_at + 1 && rnd(200)) {
        checksum(p, size, checksum_at, protocol);
    }
    size += 54;
    if (rnd(25) == 0) {
        size = spoil(frame + 14, 54) == 54 ? size : (int)rnd(size + 1);
    }
    if (size >= FRAME_MIN && size <= FRAME_MAX) {
        EXACT(cable_frame(exact, size), frame, size);
    }
}

static uint32_t last_seq, last_ack; static int last_port;    /* what the radio's TCP said last */

/* The radio's own packets: learn enough from them to be taken seriously */
static void listen_in(void)
{
    static uint8_t copy[NCM_BLOCK];
    extern void watch(const uint8_t *, int);

    for (int i = 0; i < 100 && END(0x83).busy; i++) {
        int size = END(0x83).size;
        memcpy(copy, END(0x83).from, size);
        must(ncm_read(copy, size, watch) > 0);
        END(0x83).busy = false;
        gadget_done(0x83, size);
    }
}

void watch(const uint8_t *f, int size)
{
    const uint8_t *t = f + 54;

    must(size >= 54 && f[12] == 0x86 && f[13] == 0xdd && size == 54 + (f[18] << 8 | f[19]));
    if (f[20] == 6 && size >= 74 && t[13] & 0x10) {
        last_seq = (uint32_t)t[4] << 24 | t[5] << 16 | t[6] << 8 | t[7];
        last_ack = (uint32_t)t[8] << 24 | t[9] << 16 | t[10] << 8 | t[11];
        last_seq += (t[13] & 3 ? 1 : 0) + size - 54 - (t[12] >> 4) * 4;
        last_port = t[2] << 8 | t[3];
    }
}

static int put_name(uint8_t *b, const char *name)
{
    int n = 0;

    while (*name) {
        int size = strcspn(name, ".");
        b[n++] = size;
        memcpy(b + n, name, size);
        n += size;
        name += size + (name[size] == '.');
    }
    b[n++] = 0;
    return n;
}

static int make_names(uint8_t *b)
{
    static const char *const NAMES[] = { "_airplay._tcp.local", "_carplay-ctrl._tcp.local", "phone._carplay-ctrl._tcp.local", "phone.local",
                                         "radio-021122334455.local", "Radio._airplay._tcp.local", "_services._dns-sd._udp.local" };
    static const int KINDS[] = { 1, 12, 16, 28, 33, 47, 255, 12, 33, 28 };
    int n = 12, questions = rnd(3), records = rnd(5);

    memset(b, 0, 12);
    b[2] = rnd(3) ? 0x84 : 0;
    b[5] = questions;
    b[7] = records;
    for (int i = 0; i < questions + records; i++) {
        int kind = KINDS[rnd(10)], at;
        if (n > 700) {
            break;
        }
        if (i && rnd(3) == 0) {
            b[n++] = 0xc0;
            b[n] = rnd(8) ? 12 : (int)rnd(n + 2);
            n++;
        } else {
            n += put_name(b + n, NAMES[rnd(7)]);
        }
        b[n] = 0, b[n + 1] = kind, b[n + 2] = rnd(2) << 7, b[n + 3] = 1;
        n += 4;
        if (i < questions) {
            continue;
        }
        put32(b + n, rnd(5) ? 4500 : 0);
        at = n + 4;
        n += 6;
        if (kind == 12) {
            n += put_name(b + n, NAMES[rnd(7)]);
        } else if (kind == 33) {
            memcpy(b + n, "\0\0\0\0\x1b\xbc", 6);
            n += 6;
            n += put_name(b + n, NAMES[rnd(7)]);
        } else if (kind == 28) {
            memcpy(b + n, rnd(4) ? their_address : our_address, 16);
            n += 16;
        } else {
            noise(b + n, 20);
            n += rnd(20);
        }
        b[at] = (n - at - 2) >> 8;
        b[at + 1] = n - at - 2;
    }
    return rnd(3) ? n : spoil(b, n);
}

static void fuzz_names(void)
{
    uint8_t b[1500];
    int n = make_names(b);

    EXACT(mdns_input(exact, n), b, n);
    now += rnd(1500);
    mdns_poll();
}

static void fuzz_network(void)
{
    static int udp_port, round;
    uint8_t f[1600] = { 0 }, *p = f + 54;
    int n, port = 7000;

    if (!device || !END(0x83).open || round++ % 200 == 0) {
        role_start(true);
        role_bus(BUS_RESET);
        ask(0, 9, 1, 0, 0);
        ask(1, 11, 1, 2, 0);
    }
    if (!listener) {
        listener = net_listen(&port, accepted, NULL);
        net_announce(port);
        port = 0;
        udp = net_udp(&port);
        must(listener && udp);
        udp->data = take;
        udp->closed = gone;
        udp_port = port;
    }
    for (int i = 0; i < 12; i++) {
        switch (rnd(7)) {
        case 0:                                     /* neighbours, routers, groups, echoes */
            noise(p, 80);
            p[0] = (const uint8_t[]){ 133, 134, 135, 136, 137, 128, 130, 131, 1, 2, 135, 136 }[rnd(12)];
            p[1] = 0;
            memset(p + 4, 0, 4);
            if (rnd(2)) {
                memcpy(p + 8, rnd(3) ? our_address : their_address, 16);
                p[24] = 1 + rnd(5);
                p[25] = rnd(5) ? 1 : rnd(5);
                memcpy(p + 26, theirs, 6);
            }
            n = rnd(3) ? 32 : 4 + rnd(77);
            send_packet(f, 58, n, rnd(3) ? our_address : names_address, 2);
            break;
        case 1:
        case 2:                                     /* TCP: a new one, or in the middle of one */
            noise(p, 20);
            put32(p + 4, rnd(8) ? last_ack + (rnd(3) ? 0 : rnd(3000) - 1000) : rnd(1u << 31));
            put32(p + 8, rnd(8) ? last_seq : last_seq - rnd(100));
            port = rnd(4) && last_port ? last_port : 0xc000 + (int)rnd(4);
            p[0] = port >> 8, p[1] = port, p[2] = 7000 >> 8, p[3] = 7000 & 0xff;
            p[12] = 0x50;
            p[13] = (const uint8_t[]){ 0x10, 0x18, 0x18, 0x18, 0x11, 0x02, 0x02, 0x04, 0x12, 0 }[rnd(10)];
            n = 20 + (rnd(3) ? rnd(200) : rnd(1441));
            if (p[13] == 2) {
                memcpy(p + 20, "\2\4\5\xa0\1\3\3\3", 8);
                p[12] = 0x70;
                n = 28;
                if (rnd(4) == 0) {
                    noise(p + 20, 8);
                }
            }
            send_packet(f, 6, n, our_address, 16);
            break;
        case 3:
            p[0] = rnd(256), p[1] = rnd(256), p[2] = udp_port >> 8, p[3] = udp_port;
            n = 8 + rnd(300);
            p[4] = n >> 8, p[5] = rnd(9) ? n : (int)rnd(256);
            send_packet(f, 17, n, our_address, 6);
            break;
        case 4:
            p[0] = p[2] = 5353 >> 8, p[1] = p[3] = 5353 & 0xff;
            n = 8 + make_names(p + 8);
            p[4] = n >> 8, p[5] = n;
            send_packet(f, 17, n, names_address, 6);
            break;
        case 5:                                     /* headers behind the header */
            noise(p, 60);
            p[0] = (const int[]){ 6, 17, 58, 0, 43, 44, 60, 59 }[rnd(8)];
            p[1] = rnd(4) ? 0 : rnd(20);
            send_packet(f, (const int[]){ 0, 43, 44, 60 }[rnd(4)], 8 * (1 + rnd(7)), rnd(2) ? our_address : names_address, -1);
            break;
        default:
            now += rnd(400);
        }
        net_poll();
        listen_in();
        drain(0x81);
        drain(0x82);
    }
}

/* ---- */

static int sent_size; static uint8_t sent[1500]; static int found_port;
static void sent_name(const uint8_t *packet, int size) { must(size > 12 && size <= MDNS_PACKET); memcpy(sent, packet, sent_size = size); }
static void found(const char *name, const uint8_t address[16], int port)
{
    must(port > 0 && address[0] == 0xfe && (address[1] & 0xc0) == 0x80 && strlen(name) < 256);
    found_port = port;
}

static bool says(const char *what, int size)
{
    for (int i = 0; i + size <= sent_size; i++) {
        if (!memcmp(sent + i, what, size)) {
            return true;
        }
    }
    return false;
}

static bool asks(void)                              /* a phone is plugged in */
{
    asked = 0;
    role_found(0x05ac, 0x12a8);
    return asked;
}

/* A phone that says no to the change, when the port was taken for it already */
static void refuses(void)
{
    static const uint8_t yes[4] = { 1 };
    role_start(false);
    asks();
    asked = 0;
    role_answer(yes, 4);
    asked = 0;
    role_answer(yes, 0);
    asked = 0;
    role_answer(NULL, -1);
}

static void known(void)
{
    static const uint8_t block[] = {
        'N', 'C', 'M', 'H', 12, 0, 1, 0, 60, 0, 12, 0,
        'N', 'C', 'M', '0', 16, 0, 0, 0, 28, 0, 30, 0, 0, 0, 0, 0,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 0, 0,
    };
    static const struct { const char *what; int at, value; } WRONG[] = {
        { "another sign", 0, 'n' }, { "a header of 13 bytes", 4, 13 }, { "longer than the transfer", 8, 64 }, { "a table at an odd place", 10, 14 },
        { "a table in the header", 10, 8 }, { "a table at the end", 10, 48 }, { "a table with checksums", 15, '1' }, { "a table of 12 bytes", 16, 12 },
        { "a table of 18 bytes", 16, 18 }, { "a table of 244 bytes", 16, 244 }, { "a table that follows itself", 18, 12 },
        { "a frame in the header", 20, 2 }, { "a frame of 13 bytes", 22, 13 }, { "a frame that is too long", 22, 33 }, { "no end of the table", 24, 28 },
    };
    uint8_t b[sizeof(block)];
    uint8_t names[1000];
    int n;

    frames = 0;
    is("a block", ncm_read(block, sizeof(block), count) == 1 && frames == 1 && first_size == 30 && !memcmp(first_frame, block + 28, 30));
    frames = 0;
    for (unsigned i = 0; i < sizeof(WRONG) / sizeof(*WRONG); i++) {
        memcpy(b, block, sizeof(b));
        b[WRONG[i].at] = WRONG[i].value;
        if (WRONG[i].at == 24) {
            b[26] = 14;
        }
        is(WRONG[i].what, ncm_read(b, sizeof(b), count) == -1 && !frames);
    }
    memcpy(b, block, sizeof(b));
    b[8] = 0;
    is("a block that ends with the transfer", ncm_read(b, sizeof(b), count) == 1);

    /* Who is asked about CarPlay */
    refuses();
    is("a phone that said no and is found again", !asks());
    now += 60000;
    role_poll();
    is("the same a minute later", !asks());
    role_left();
    is("the next one", asks());
    refuses();
    now += 11000;
    role_poll();
    is("a phone that said no and was gone before it was found again: the next one", asks());
    asked = 0;
    role_left();

    /* Bonjour: three questions, then the service; what others ask */
    static const Mdns calls = { sent_name, found };
    static const char texts[1][100] = { "a=1" };
    mdns_offer("_airplay._tcp", "A.B", 7000, texts, 1);
    mdns_start(&calls, "radio", our_address);
    for (n = 0; n < 3; n++) {
        sent_size = 0;
        mdns_poll();
        is("a question for the names", sent_size && !(sent[2] & 0x80) && sent[5] == 2);
        now += 250;
    }
    mdns_poll();
    is("the service", sent[2] == 0x84 && sent[7] == 5 && !memcmp(sent + 12, "\5radio\5local\0\0\x1c\x80\1", 18));
    is("a dot in its name", says("\3A.B\x08_airplay\4_tcp\5local", 25));
    now += 5000;
    mdns_poll();
    mdns_poll();
    sent_size = 0;
    memset(names, 0, 12);
    names[5] = 1;
    n = 12 + put_name(names + 12, "RADIO.local");
    memcpy(names + n, "\0\1\0\1", 4);
    mdns_input(names, n + 4);
    mdns_poll();
    is("no A, but a note that there is none", sent_size && sent[7] == 1 && !memcmp(sent + 12 + 13, "\0\x2f\x80\1", 4));
    /* the phone's service in one packet, the records in the least useful order, names shortened */
    mdns_look("_carplay-ctrl._tcp");
    memset(names, 0, 12);
    names[2] = 0x84;
    names[7] = 3;
    n = 12;
    n += put_name(names + n, "phone.local");
    memcpy(names + n, "\0\x1c\x80\1\0\0\x11\x94\0\x10", 10);
    memcpy(names + n + 10, their_address, 16);
    n += 26;
    int service = n;
    n += put_name(names + n, "phone._carplay-ctrl._tcp.local");
    memcpy(names + n, "\0\x21\x80\1\0\0\x11\x94\0\x08\0\0\0\0\x1b\xbc\xc0\x0c", 18);
    n += 18;
    memcpy(names + n, (uint8_t[]){ 0xc0, service + 6, 0, 12, 0, 1, 0, 0, 0x11, 0x94, 0, 2, 0xc0, service }, 14);
    n += 14;
    mdns_input(names, n);
    is("the phone's service", found_port == 7100);
    /* another machine with our name */
    memset(names, 0, 12);
    names[2] = 0x84;
    names[7] = 1;
    n = 12 + put_name(names + 12, "radio.local");
    memcpy(names + n, "\0\x1c\x80\1\0\0\0\x78\0\x10", 10);
    memcpy(names + n + 10, our_address, 16);
    mdns_input(names, n + 26);
    sent_size = 0;
    mdns_poll();
    is("our own words are no trouble", !sent_size);
    memcpy(names + n + 10, their_address, 16);
    mdns_input(names, n + 26);
    mdns_poll();
    is("another one has our name: another name", sent_size && says("\7radio-2\5local", 14));
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "known")) {
        known();
        return bad != 0;
    }
    if (argc != 4 || strcmp(argv[1], "fuzz")) {
        return 2;
    }
    seed = strtoull(argv[3], NULL, 10) * 0x9e3779b97f4a7c15ULL + 1;
    if (!net_usb_start(false)) {
        return 1;
    }
    static const Mdns calls = { sent_name, found };
    for (int i = 0; i < atoi(argv[2]); i++) {
        fuzz_blocks();
        fuzz_gadget();
        gadget_reset();
        role_start(false);
        asked = 0;
        fuzz_role();
        for (int k = 0; k < 20; k++) {
            fuzz_network();
        }
        role_start(false);
        role_bus(BUS_GONE);
        gadget_reset();
        net_poll();
        /* the same without lwIP before it */
        mdns_offer("_airplay._tcp", "Radio", 7000, NULL, 0);
        mdns_look("_carplay-ctrl._tcp");
        mdns_start(&calls, "radio-021122334455", our_address);
        for (int k = 0; k < 30; k++) {
            fuzz_names();
        }
        mdns_stop();
        if (listener) {
            conn_close(listener);
            conn_close(udp);
            listener = udp = NULL;
        }
        net_announce(0);
        net_poll();
    }
    return 0;
}
