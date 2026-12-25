/*
 * iAP2, the accessory's side: the link (packets that are numbered, acknowledged and repeated) and its control messages.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Apple does not publish iAP2. This follows recordings of real iPhones and cars that others published: tables 4 and 5 of
 * "Won et al., USENIX VehicleSec 2025", H. Noettgen's slides at TROOPERS 24, and notes on recordings (see ../CARPLAY.md).
 *
 *   marker:  FF 55 02 00 EE 10, from both ends before the first packet
 *   packet:  FF 5A, length (2), control, number, acknowledged number, session, checksum; then data and its checksum
 *   message: 40 40, length (2), number (2), then parameters: length (2, with these 4 bytes), number (2), data
 *
 * All numbers are big endian; bytes and checksum add up to 0. Lost packets: only the oldest one is sent again, and
 * whatever comes out of order is dropped, so the phone repeats it. What the extended acknowledgement (EAK) holds was
 * found in no recording: we send none, and take one from the phone as a plain acknowledgement.
 */
#include <stdlib.h>
#include <string.h>
#include "cp.h"

enum { SYN = 0x80, ACK = 0x40, EAK = 0x20, RST = 0x10 };
enum { HEAD = 9, SESSION = 1 };
enum { MARKER_MS = 1000, SYN_MS = 1000, ACK_MS = 50, TRIES = 30, UNACKED = 4 };
static const uint8_t MARKER[6] = { 0xff, 0x55, 0x02, 0x00, 0xee, 0x10 };

static int get16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static void put16(uint8_t *p, int v) { p[0] = v >> 8; p[1] = v; }

static uint8_t sum(const uint8_t *p, int n)
{
    uint8_t s = 0;
    while (n-- > 0) {
        s += *p++;
    }
    return s;
}

/* ---- messages ---- */

void message_start(Message *m, int number)
{
    m->size = 6;
    m->data[0] = m->data[1] = 0x40;
    put16(m->data + 2, 6);
    put16(m->data + 4, number);
}

void message_add(Message *m, int parameter, const void *data, int size)
{
    if (size < 0 || size > (int)sizeof(m->data) - m->size - 4) {
        abort();                                    /* only our own, short messages are made here */
    }
    put16(m->data + m->size, size + 4);
    put16(m->data + m->size + 2, parameter);
    if (size) {
        memcpy(m->data + m->size + 4, data, size);
    }
    m->size += size + 4;
    put16(m->data + 2, m->size);
}

void message_text(Message *m, int parameter, const char *text) { message_add(m, parameter, text, strlen(text) + 1); }

void message_number(Message *m, int parameter, int value, int size)
{
    uint8_t b[4] = { value >> 24, value >> 16, value >> 8, value };
    message_add(m, parameter, b + 4 - size, size);
}

bool message_next(const uint8_t **at, const uint8_t *end, Parameter *p)
{
    int size = end - *at < 4 ? 0 : get16(*at);

    if (size < 4 || size > end - *at) {
        return false;
    }
    p->number = get16(*at + 2);
    p->size = size - 4;
    p->data = *at + 4;
    *at += size;
    return true;
}

/* ---- sending ---- */

static void fail(Iap2 *l, const char *why)
{
    if (l->state != LINK_DOWN) {
        iap2_stop(l);
        l->down(l, why);
    }
}

/* Fills in the 9 bytes, and the checksum behind the data */
static int finish(uint8_t *p, int control, int number, int ack, int session, int size)
{
    int n = HEAD + (size ? size + 1 : 0);

    p[0] = 0xff;
    p[1] = 0x5a;
    put16(p + 2, n);
    p[4] = control;
    p[5] = number;
    p[6] = ack;
    p[7] = session;
    p[8] = -sum(p, 8);
    if (size) {
        p[n - 1] = -sum(p + HEAD, size);
    }
    return n;
}

/* The number of the last packet with data; an acknowledgement alone carries it and uses up none */
static uint8_t last_number(Iap2 *l) { return l->first + l->sent - 1; }

static void send_packet(Iap2 *l, int i)
{
    uint8_t *p = l->queue[i].data;

    finish(p, ACK, (uint8_t)(l->first + i), l->ack, SESSION, l->queue[i].size);
    l->unacked = 0;
    l->ack_due = -1;
    if (!l->send(l, p, HEAD + l->queue[i].size + 1)) {
        fail(l, "the phone is gone");
    }
}

static void send_ack(Iap2 *l)
{
    uint8_t p[HEAD];

    l->unacked = 0;
    l->ack_due = -1;
    if (!l->send(l, p, finish(p, ACK, last_number(l), l->ack, 0, 0))) {
        fail(l, "the phone is gone");
    }
}

static void send_waiting(Iap2 *l)
{
    while (l->state == LINK_UP && l->sent < l->queued && l->sent < l->window) {
        if (!l->sent) {
            l->tried = 0;
            l->due = clock_ms() + l->retransmit;
        }
        send_packet(l, l->sent++);
    }
}

bool iap2_send(Iap2 *l, const Message *m)
{
    int most = l->packet - HEAD - 1;

    if (l->state != LINK_UP || l->queued + (m->size + most - 1) / most > IAP2_WAITING) {
        return false;
    }
    for (int at = 0, n; at < m->size; at += n) {
        n = m->size - at > most ? most : m->size - at;
        uint8_t *p = malloc(HEAD + n + 1);
        if (!p) {
            return false;
        }
        memcpy(p + HEAD, m->data + at, n);
        l->queue[l->queued].data = p;
        l->queue[l->queued++].size = n;
    }
    send_waiting(l);
    return l->state == LINK_UP;
}

/* What we can take, and the one session that we use: number 1, control messages, version 2 */
static void send_syn(Iap2 *l)
{
    static const uint8_t offer[] = { 1, UNACKED + 1, IAP2_PACKET >> 8, IAP2_PACKET & 0xff, SYN_MS >> 8, SYN_MS & 0xff,
                                     0, ACK_MS, TRIES, UNACKED, SESSION, 0, 2 };
    uint8_t p[HEAD + sizeof(offer) + 1];

    memcpy(p + HEAD, offer, sizeof(offer));
    l->due = clock_ms() + SYN_MS;
    if (!l->send(l, p, finish(p, SYN, l->first, 0, 0, sizeof(offer)))) {
        fail(l, "the phone is gone");
    }
}

static void send_marker(Iap2 *l)
{
    l->due = clock_ms() + MARKER_MS;
    if (!l->send(l, MARKER, sizeof(MARKER))) {
        fail(l, "the phone is gone");
    }
}

/* ---- receiving ---- */

static bool take_syn(Iap2 *l, const uint8_t *p, int size)
{
    if (size < 10 || p[0] != 1 || !p[1] || get16(p + 2) < 128 || (size - 10) % 3) {
        return false;
    }
    l->window = p[1] < IAP2_WAITING ? p[1] : IAP2_WAITING;
    l->packet = get16(p + 2) < IAP2_PACKET ? get16(p + 2) : IAP2_PACKET;
    l->retransmit = get16(p + 4);
    if (l->retransmit < 100 || l->retransmit > 10000) {
        l->retransmit = SYN_MS;
    }
    l->tries = p[8] ? p[8] : TRIES;
    for (int i = 10; i < size; i += 3) {
        if (p[i] == SESSION && p[i + 1] == 0) {
            return true;
        }
    }
    return false;                                   /* the phone does not want our session */
}

static void acknowledged(Iap2 *l, uint8_t number)
{
    int n = (uint8_t)(number - l->first + 1);       /* so many of the queue are done */

    if (!n || n > l->sent) {
        return;                                     /* an old one, or nonsense */
    }
    for (int i = 0; i < n; i++) {
        free(l->queue[i].data);
    }
    memmove(l->queue, l->queue + n, (l->queued - n) * sizeof(*l->queue));
    l->queued -= n;
    l->sent -= n;
    l->first += n;
    l->tried = 0;
    l->due = clock_ms() + l->retransmit;
}

static void take_data(Iap2 *l, const uint8_t *data, int size)
{
    if (size > (int)sizeof(l->whole) - l->whole_have) {
        fail(l, "a message is too long");
        return;
    }
    memcpy(l->whole + l->whole_have, data, size);
    l->whole_have += size;
    while (l->state == LINK_UP && l->whole_have >= 6) {
        int n = get16(l->whole + 2);
        if (l->whole[0] != 0x40 || l->whole[1] != 0x40 || n < 6 || n > (int)sizeof(l->whole)) {
            fail(l, "a message makes no sense");
            return;
        }
        if (n > l->whole_have) {
            return;
        }
        l->message(l, get16(l->whole + 4), l->whole + 6, n - 6);
        if (l->state != LINK_UP) {
            return;
        }
        memmove(l->whole, l->whole + n, l->whole_have -= n);
    }
}

/* A whole packet with good checksums */
static void take_packet(Iap2 *l, const uint8_t *p, int size)
{
    int control = p[4], data = size > HEAD ? size - HEAD - 1 : 0;

    if (control & RST) {
        fail(l, "the phone ended the link");
        return;
    }
    if (l->state != LINK_UP) {
        if (l->state == LINK_SYN && (control & (SYN | ACK)) == (SYN | ACK) && p[6] == l->first) {
            if (!take_syn(l, p + HEAD, data)) {
                fail(l, "the phone's offer for the link does not suit");
                return;
            }
            l->ack = p[5];
            l->first++;                             /* the SYN used one */
            l->state = LINK_UP;
            l->due = -1;
            send_ack(l);
            if (l->state == LINK_UP) {
                l->up(l);
            }
        }
        return;
    }
    if (control & SYN) {
        if (p[5] == l->ack && p[6] == (uint8_t)(l->first - 1)) {
            send_ack(l);                            /* it did not hear our answer to its SYN */
        }
        return;
    }
    if (control & (ACK | EAK)) {
        acknowledged(l, p[6]);
        send_waiting(l);
    }
    if (!data || l->state != LINK_UP) {
        return;
    }
    if (p[5] != (uint8_t)(l->ack + 1)) {
        *((int8_t)(p[5] - l->ack) <= 0 ? &l->repeated : &l->dropped) += 1;
        send_ack(l);
        return;
    }
    l->ack++;
    l->unacked++;
    if (l->ack_due < 0) {
        l->ack_due = clock_ms() + ACK_MS;
    }
    if (p[7] == SESSION) {
        take_data(l, p + HEAD, data);
    }
    if (l->state == LINK_UP && l->unacked >= UNACKED) {
        send_ack(l);
    }
}

/* What the start of the buffer is: so many bytes are done with, 0 if more is needed */
static int take(Iap2 *l)
{
    const uint8_t *p = l->in;
    int n;

    if (p[0] != 0xff || (l->have > 1 && p[1] != 0x5a && p[1] != 0x55)) {
        return 1;                                   /* look for the next packet */
    }
    if (l->have > 1 && p[1] == 0x55) {
        if (memcmp(p, MARKER, l->have < 6 ? l->have : 6)) {
            return 1;
        }
        if (l->have >= 6) {
            if (l->state == LINK_MARKER) {
                l->state = LINK_SYN;
                l->tried = 0;
                send_syn(l);
            } else if (l->state == LINK_UP) {
                fail(l, "the phone began anew");
            }
            return 6;
        }
        return 0;
    }
    if (l->have < HEAD) {
        return 0;
    }
    n = get16(p + 2);
    if (sum(p, HEAD) || n < HEAD || n == HEAD + 1 || n > IAP2_PACKET) {
        l->dropped++;
        return 1;
    }
    if (l->have < n) {
        return 0;
    }
    if (sum(p + HEAD, n - HEAD)) {
        l->dropped++;                               /* the phone sends it again */
    } else {
        take_packet(l, p, n);
    }
    return n;
}

void iap2_input(Iap2 *l, const uint8_t *data, int size)
{
    while (size > 0 && l->state != LINK_DOWN) {
        int n = (int)sizeof(l->in) - l->have, at = 0;
        n = size < n ? size : n;
        memcpy(l->in + l->have, data, n);
        l->have += n;
        data += n;
        size -= n;
        while (l->have && l->state != LINK_DOWN && (n = take(l))) {
            if (l->state == LINK_DOWN) {
                return;
            }
            at = n;
            memmove(l->in, l->in + at, l->have -= at);
        }
    }
}

int iap2_poll(Iap2 *l)
{
    int64_t now = clock_ms(), next = -1;

    if (l->state == LINK_MARKER && now >= l->due) {
        send_marker(l);
    } else if (l->state == LINK_SYN && now >= l->due) {
        if (++l->tried >= TRIES) {
            fail(l, "no answer to our offer for the link");
        } else {
            send_syn(l);
        }
    } else if (l->state == LINK_UP) {
        if (l->sent && now >= l->due) {
            if (++l->tried > l->tries) {
                fail(l, "the phone does not acknowledge");
                return -1;
            }
            l->resent++;
            l->due = now + l->retransmit;
            send_packet(l, 0);
        }
        if (l->state == LINK_UP && l->ack_due >= 0 && now >= l->ack_due) {
            send_ack(l);
        }
    }
    if (l->state == LINK_DOWN) {
        return -1;
    }
    if (l->state != LINK_UP || l->sent) {
        next = l->due;
    }
    if (l->state == LINK_UP && l->ack_due >= 0 && (next < 0 || l->ack_due < next)) {
        next = l->ack_due;
    }
    now = clock_ms();
    return next < 0 ? -1 : next <= now ? 0 : next - now;
}

void iap2_start(Iap2 *l)
{
    iap2_stop(l);
    l->state = LINK_MARKER;
    l->have = l->whole_have = l->unacked = l->tried = 0;
    l->resent = l->dropped = l->repeated = 0;
    l->ack_due = -1;
    if (!random_bytes(&l->first, 1)) {
        l->first = 1;
    }
    send_marker(l);
}

void iap2_stop(Iap2 *l)
{
    l->state = LINK_DOWN;
    for (int i = 0; i < l->queued; i++) {
        free(l->queue[i].data);
    }
    l->queued = l->sent = 0;
}
