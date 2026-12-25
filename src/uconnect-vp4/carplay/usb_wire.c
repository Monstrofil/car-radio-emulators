/*
 * A USB port for tests on a PC: the cable is a UNIX socket, and the phone at its other end is iphone_usb.py. The same socket and the
 * same messages as those that QEMU offers for the port of the emulated radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   u32 length of the rest, u8 kind, u8 endpoint, u16 tag, data. Little endian. For what the kinds mean see the enum
 *
 * It keeps to a real bus where the two ends can tell the difference: a transfer ends with a short packet or when it is full, not
 * where a message ends; requests are asked again until there is an answer, so nothing is said of a device that is not ready.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "usb.h"

/* The phone is the host. With SWAPPED: the radio is, and each message comes from the other end */
enum { ATTACH = 1, DETACH, RESET, SETUP, OUT, IN, CANCEL, SUSPEND, RESUME, PULL = 0x81, DID_SETUP, DID_OUT, DID_IN, SWAPPED = 0x10 };
enum { DONE, STALLED, GONE, CANCELLED };
enum { LONGEST = 65536, LONGEST_IN = LONGEST - 5, HEAD = 4, BACKLOG_MAX = 4 << 20, UNDER_WAY = 16, ANSWER_MS = 1000 };

typedef struct Ask { int tag, size, at; uint8_t *data; } Ask;       /* what the phone wants: OUT its data, IN what we have so far */
typedef struct End {                                /* an endpoint in one direction */
    bool open, stalled;
    int packet;
    Ask asks[UNDER_WAY]; int count;
    bool busy, end;                                 /* our transfer */
    uint8_t *to; const uint8_t *from; int size, at;
} End;
static End ends[2][16];

static int listener = -1, phone = -1;
static bool plugged;                                /* a phone was there, and not all know yet that it is gone */
static uint8_t *in, *out; static int have, waiting, room;
static bool device, pulled, attached, high;
static int agreed = -1;                             /* what the phone was told last of our pull-up */
/* As device: a request to endpoint 0 */
static struct { bool busy, reading; uint8_t setup[8]; int tag; uint8_t data[4096]; int size; } zero;
/* As host */
static bool theirs;                                 /* the phone's pull-up: it is a device on the bus */
static struct { bool there, asked; int step, tag; int64_t due; } peer;

static void drop_phone(const char *why);

static void report(int kind, int endpoint, int tag, int status, const void *data, int size)
{
    uint8_t h[9];
    int n = HEAD + (status >= 0) + size;

    if (phone < 0) {
        return;
    }
    if (waiting + n + 4 > room) {
        uint8_t *more = waiting > BACKLOG_MAX ? NULL : realloc(out, 2 * (waiting + n + 4));
        if (!more) {
            drop_phone("it does not read");
            return;
        }
        out = more;
        room = 2 * (waiting + n + 4);
    }
    h[0] = n, h[1] = n >> 8, h[2] = n >> 16, h[3] = n >> 24;
    h[4] = kind, h[5] = endpoint, h[6] = tag, h[7] = tag >> 8, h[8] = status;
    memcpy(out + waiting, h, 8 + (status >= 0));
    if (size) {
        memcpy(out + waiting + 8 + (status >= 0), data, size);
    }
    waiting += n + 4;
    net_wake();
}

/* ---- as device ---- */

static End *end_of(int endpoint) { return &ends[endpoint >> 7 & 1][endpoint & 15]; }

static void answer(int endpoint, int status)        /* the oldest one */
{
    End *e = end_of(endpoint);
    Ask a = e->asks[0];

    memmove(e->asks, e->asks + 1, --e->count * sizeof(a));
    report(endpoint & 0x80 ? DID_IN : DID_OUT, endpoint, a.tag, status, a.data, endpoint & 0x80 && status == DONE ? a.at : 0);
    free(a.data);
}

static void refuse(int endpoint, int status)
{
    while (end_of(endpoint)->count) {
        answer(endpoint, status);
    }
}

/* Moves what can be moved at one endpoint. True: our transfer is over, @size bytes */
static bool move(int endpoint, int *size)
{
    End *e = end_of(endpoint);

    while (e->busy && e->count && !e->stalled) {
        Ask *a = &e->asks[0];
        int n = a->size - a->at < e->size - e->at ? a->size - a->at : e->size - e->at;
        if (endpoint & 0x80) {
            if (n) {
                memcpy(a->data + a->at, e->from + e->at, n);
            }
            a->at += n;
            e->at += n;
            if (e->at < e->size) {
                answer(endpoint, DONE);             /* the phone asked for less: the rest goes with its next one */
                continue;
            }
            if (e->size % e->packet || (e->end && a->at < a->size)) {
                answer(endpoint, DONE);             /* a short packet, or an empty one */
            } else {
                if (a->at == a->size) {
                    answer(endpoint, DONE);
                }
                if (e->end) {                       /* still owed: the empty packet */
                    e->from = NULL;
                    e->size = e->at = 0;
                    continue;
                }
            }
            e->busy = false;
            *size = e->size;
            return true;
        }
        if (n) {
            memcpy(e->to + e->at, a->data + a->at, n);
        }
        a->at += n;
        e->at += n;
        if (a->at == a->size) {
            bool shorter = a->size % e->packet || !a->size;
            answer(endpoint, DONE);
            if (!shorter && e->at < e->size) {
                continue;
            }
        }
        e->busy = false;
        *size = e->at;
        return true;
    }
    return false;
}

void port_open(int endpoint, int kind, int packet)
{
    End *e = end_of(endpoint);
    e->open = true;
    e->stalled = e->busy = false;
    e->packet = packet;
}

void port_close(int endpoint)
{
    End *e = end_of(endpoint);
    e->open = e->busy = false;
    refuse(endpoint, GONE);
}

void port_read(int endpoint, uint8_t *to, int size)
{
    End *e = end_of(endpoint);

    if (!endpoint) {
        int n = zero.size < size ? zero.size : size;
        memcpy(to, zero.data, n);
        zero.size = n;
        zero.reading = true;                        /* gadget_done() comes from run() */
    } else {
        e->to = to;
        e->size = size;
        e->at = 0;
        e->busy = true;
    }
    net_wake();
}

void port_write(int endpoint, const uint8_t *data, int size, bool end)
{
    End *e = end_of(endpoint);

    if (!endpoint) {
        if (zero.busy) {
            zero.busy = false;
            report(DID_SETUP, 0, zero.tag, DONE, data, size);
        }
        return;
    }
    e->from = data;
    e->size = size;
    e->at = 0;
    e->end = end;
    e->busy = true;
    net_wake();
}

void port_stall(int endpoint, bool on)
{
    if (!endpoint) {
        if (zero.busy) {
            zero.busy = false;
            report(DID_SETUP, 0, zero.tag, STALLED, NULL, 0);
        }
        return;
    }
    end_of(endpoint)->stalled = on;
    if (on) {
        refuse(endpoint, STALLED);
    }
}

bool port_high(void) { return high; }

static void quiet(int status)                       /* nothing is under way any more */
{
    for (int i = 1; i < 16; i++) {
        for (int d = 0; d < 2; d++) {
            refuse(d << 7 | i, status);
            memset(&ends[d][i], 0, sizeof(End));
        }
    }
    zero.busy = zero.reading = false;
}

static void tell_pull(void)
{
    int now = device && pulled && attached;

    if (now != agreed) {
        agreed = now;
        report(PULL, 0, 0, -1, (uint8_t[]){ now, high }, 2);
        if (!now) {
            quiet(GONE);
        }
    }
}

void port_pull(bool on)
{
    pulled = on;
    tell_pull();
}

static void host_look(void);

void port_again(void)
{
    peer.there = false;
    host_look();
}

void port_turn(bool on)
{
    if (device == on) {
        return;
    }
    device = on;
    memset(&peer, 0, sizeof(peer));
    tell_pull();
    if (!on) {
        report(SWAPPED | ATTACH, 0, 0, -1, (uint8_t[]){ 1 }, 1);
        host_look();
    }
}

static void from_host(int kind, int endpoint, int tag, uint8_t *data, int size)
{
    End *e = end_of(endpoint);

    if (kind == ATTACH) {
        attached = true;
        high = size && data[0];
        agreed = -1;
        tell_pull();
    } else if (kind == DETACH) {
        if (attached) {
            attached = false;
            agreed = 0;
            quiet(GONE);
            role_bus(BUS_GONE);
        }
    } else if (kind == RESET) {
        if (agreed == 1) {
            quiet(CANCELLED);
            role_bus(BUS_RESET);
        }
    } else if (kind == SUSPEND || kind == RESUME) {
        if (agreed == 1) {
            role_bus(kind == SUSPEND ? BUS_IDLE : BUS_AWAKE);
        }
    } else if (kind == CANCEL) {
        for (int i = 0; i < e->count; i++) {
            if (e->asks[i].tag == tag) {
                Ask a = e->asks[i];
                memmove(e->asks + i, e->asks + i + 1, (--e->count - i) * sizeof(a));
                report(endpoint & 0x80 ? DID_IN : DID_OUT, endpoint, tag, CANCELLED, NULL, 0);
                free(a.data);
                break;
            }
        }
    } else if (kind == SETUP && agreed == 1) {
        if (size < 8 || size - 8 > (int)sizeof(zero.data)) {
            report(DID_SETUP, 0, tag, STALLED, NULL, 0);
            return;
        }
        if (zero.busy) {                            /* a new one ends the old one */
            report(DID_SETUP, 0, zero.tag, CANCELLED, NULL, 0);
        }
        zero.busy = true;
        zero.reading = false;
        zero.tag = tag;
        zero.size = size - 8;
        memcpy(zero.data, data + 8, zero.size);
        if (data[0] == 0 && data[1] == 5) {
            port_write(0, NULL, 0, true);           /* SET_ADDRESS: this cable has no addresses */
        } else {
            gadget_setup(data);
        }
    } else if (kind == SETUP) {
        report(DID_SETUP, 0, tag, GONE, NULL, 0);
    } else if (kind == OUT || kind == IN) {
        int most = kind == IN && size == 4 ? data[0] | data[1] << 8 | data[2] << 16 | data[3] << 24 : -1;
        int answer = kind == IN ? DID_IN : DID_OUT;
        if ((kind == IN) != endpoint >> 7 || agreed != 1 || !e->open) {
            report(answer, endpoint, tag, GONE, NULL, 0);
        } else if (e->stalled || e->count == UNDER_WAY || (kind == IN && (most < 0 || most > LONGEST_IN))) {
            report(answer, endpoint, tag, STALLED, NULL, 0);
        } else {
            Ask *a = &e->asks[e->count];
            *a = (Ask){ .tag = tag, .size = kind == IN ? most : size };
            if (!(a->data = calloc(1, a->size + 1))) {
                report(answer, endpoint, tag, STALLED, NULL, 0);
                return;
            }
            if (kind == OUT) {
                memcpy(a->data, data, size);
            }
            e->count++;
        }
    }
}

/* ---- as host: as much of finding a device as the radio's own USB program does ---- */

enum { READ_DEVICE, SET_ADDRESS, FREE };

static void host_ask(const uint8_t setup[8])
{
    peer.due = clock_ms() + ANSWER_MS;
    report(SWAPPED | SETUP, 0, ++peer.tag & 0xffff, -1, setup, 8);
}

void port_ask(const uint8_t setup[8])
{
    peer.asked = true;
    host_ask(setup);
}

static void host_answer(int status, const uint8_t *data, int size)
{
    static int vendor, product;

    peer.due = 0;
    if (peer.step == READ_DEVICE && !status && size == 18) {
        vendor = data[8] | data[9] << 8;
        product = data[10] | data[11] << 8;
        peer.step = SET_ADDRESS;
        host_ask((uint8_t[]){ 0, 5, 1, 0, 0, 0, 0, 0 });
    } else if (peer.step == SET_ADDRESS && !status) {
        peer.step = FREE;
        role_found(vendor, product);
    } else if (peer.step == FREE && peer.asked) {
        peer.asked = false;
        role_answer(data, status ? -1 : size);
    }
}

/* A device came or went */
static void host_look(void)
{
    if (device || theirs == peer.there) {
        return;
    }
    memset(&peer, 0, sizeof(peer));
    peer.there = theirs;
    if (theirs) {
        report(SWAPPED | RESET, 0, 0, -1, NULL, 0);
        host_ask((uint8_t[]){ 0x80, 6, 0, 1, 0, 0, 18, 0 });
    } else {
        role_left();
    }
}

static void from_device(int kind, int tag, const uint8_t *data, int size)
{
    if (kind == PULL && size) {
        theirs = data[0];
        host_look();
    } else if (kind == DID_SETUP && size && peer.due && tag == (peer.tag & 0xffff)) {
        host_answer(data[0], data + 1, size - 1);
    }
}

/* ---- the socket ---- */

static void drop_phone(const char *why)
{
    if (phone < 0) {
        return;
    }
    close(phone);
    phone = -1;
    have = waiting = 0;
    if (why) {
        say("USB cable: %s", why);
    }
}

/* The socket's end is the cable's: told from net_poll(), not from the middle of something */
static void unplugged(void)
{
    bool was = attached;

    attached = theirs = false;
    agreed = -1;
    quiet(GONE);
    if (was) {
        role_bus(BUS_GONE);
    }
    host_look();
}

static void take_phone(void)
{
    int n = plugged ? -1 : accept(listener, NULL, NULL);     /* one cable, one phone: the next one waits */

    if (n < 0) {
        return;
    }
    fcntl(n, F_SETFL, O_NONBLOCK);
    phone = n;
    plugged = true;
    report(SWAPPED | ATTACH, 0, 0, -1, (uint8_t[]){ 1 }, 1);
}

static void read_phone(void)
{
    int n = read(phone, in + have, LONGEST + 4 - have), at = 0;

    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
            drop_phone(NULL);
        }
        return;
    }
    have += n;
    while (phone >= 0 && have - at >= 4) {
        uint32_t size = in[at] | in[at + 1] << 8 | in[at + 2] << 16 | (uint32_t)in[at + 3] << 24;
        uint8_t *p = in + at + 4;
        if (size < HEAD || size > LONGEST) {
            drop_phone("nonsense");
            return;
        }
        if (have - at - 4 < (int)size) {
            break;
        }
        if (p[0] & SWAPPED) {
            from_device(p[0] & ~SWAPPED, p[2] | p[3] << 8, p + HEAD, size - HEAD);
        } else {
            from_host(p[0], p[1] & 0x8f, p[2] | p[3] << 8, p + HEAD, size - HEAD);
        }
        at += 4 + size;
    }
    if (phone >= 0) {
        memmove(in, in + at, have -= at);
    }
}

static void write_phone(void)
{
    int n = phone >= 0 && waiting ? write(phone, out, waiting) : 0;

    if (n > 0) {
        memmove(out, out + n, waiting -= n);
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
        drop_phone(NULL);
    }
}

bool net_start(const char *where)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };

    in = malloc(LONGEST + 4);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    strncpy(a.sun_path, where ? where : "phone", sizeof(a.sun_path) - 1);
    unlink(a.sun_path);
    if (!in || bind(listener, (struct sockaddr *)&a, sizeof(a)) || listen(listener, 1)) {
        perror(a.sun_path);
        return false;
    }
    return net_usb_start(config.only_device);
}

/* The transfers of all endpoints, one step each */
static bool run(void)
{
    bool some = false;
    int size;

    if (zero.reading) {
        zero.reading = false;
        gadget_done(0, zero.size);
        some = true;
    }
    for (int i = 1; i < 16; i++) {
        for (int d = 0; d < 2; d++) {
            if (move(d << 7 | i, &size)) {
                gadget_done(d << 7 | i, size);
                some = true;
            }
        }
    }
    return some;
}

int port_poll(void)
{
    int64_t left;

    if (plugged && phone < 0) {
        plugged = false;
        unplugged();
    }
    while (run()) {
    }
    write_phone();
    if (!peer.due) {
        return -1;
    }
    if ((left = peer.due - clock_ms()) <= 0) {
        host_answer(STALLED, NULL, 0);
        return peer.due ? ANSWER_MS : -1;
    }
    return left;
}

int net_files(struct pollfd *p, int most)
{
    p[0] = (struct pollfd){ plugged ? -1 : listener, POLLIN, 0 };
    p[1] = (struct pollfd){ phone, waiting ? POLLIN | POLLOUT : POLLIN, 0 };
    return 2;
}

void net_take(const struct pollfd *p, int count)
{
    if (p[1].fd == phone && p[1].revents) {
        read_phone();
    }
    if (p[0].revents) {
        take_phone();
    }
}
