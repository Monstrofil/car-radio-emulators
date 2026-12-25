/*
 * The radio as a USB device: what the phone finds when it has become the host. A pipe pair for iAP2 and a network card.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The two interfaces (iAP2: FF/F0/00 with two bulk endpoints; the card: 02/0D/00 and 0A/00/01) are what others recorded from
 * real cars (../CARPLAY.md). The rest of the descriptors is as USB 2.0 (chapter 9), CDC 1.2 and NCM 1.0 of the USB-IF want it.
 * Whether an iPhone wants more than that, a name for the iAP2 interface for example, is not known: none is given.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb.h"

enum { DEVICE = 1, CONFIGURATION, STRING, INTERFACE, ENDPOINT, QUALIFIER, OTHER_SPEED, ASSOCIATION = 11, CDC = 0x24 };
enum { IAP2_IN = 0x81, IAP2_OUT = 0x01, NOTE_IN = 0x82, NET_IN = 0x83, NET_OUT = 0x03 };
enum { IF_IAP2, IF_CONTROL, IF_DATA, INTERFACES };
enum { S_LANGUAGES, S_MAKER, S_PRODUCT, S_SERIAL, S_CARD, STRINGS };

/* 1209:0001 is for tests in a private place (https://pid.codes/1209/0001/). For use in a car it needs a number of its own */
enum { VENDOR = 0x1209, PRODUCT = 0x0001 };

#define W(v) (v) & 0xff, (v) >> 8
#define D(v) W((v) & 0xffff), W((v) >> 16)
#define BULK_PAIR(in, out, size) \
    7, ENDPOINT, in, BULK, W(size), 0, \
    7, ENDPOINT, out, BULK, W(size), 0
/* 10 mA from the phone at most, since the radio feeds itself. @tick: how often the phone looks for a note */
#define ALL(size, tick) \
    9, CONFIGURATION, W(0), INTERFACES, 1, 0, 0xc0, 5, \
    9, INTERFACE, IF_IAP2, 0, 2, 0xff, 0xf0, 0, 0, \
    BULK_PAIR(IAP2_IN, IAP2_OUT, size), \
    8, ASSOCIATION, IF_CONTROL, 2, 0x02, 0x0d, 0, 0, \
    9, INTERFACE, IF_CONTROL, 0, 1, 0x02, 0x0d, 0, 0, \
    5, CDC, 0x00, W(0x0110),                                    /* header */ \
    5, CDC, 0x06, IF_CONTROL, IF_DATA,                          /* union */ \
    13, CDC, 0x0f, S_CARD, D(0), W(FRAME_MAX), W(0), 0,         /* Ethernet */ \
    6, CDC, 0x1a, W(0x0100), 0,                                 /* NCM 1.0, nothing that it leaves open */ \
    7, ENDPOINT, NOTE_IN, INTERRUPT, W(16), tick, \
    9, INTERFACE, IF_DATA, 0, 0, 0x0a, 0, 1, 0, \
    9, INTERFACE, IF_DATA, 1, 2, 0x0a, 0, 1, 0, \
    BULK_PAIR(NET_IN, NET_OUT, size)
static const uint8_t HIGH[] = { ALL(512, 9) }, FULL[] = { ALL(64, 32) };

static const uint8_t WHOLE[] = {
    18, DEVICE, W(0x0200), 0xef, 2, 1, PACKET_0, W(VENDOR), W(PRODUCT), W(0x0100), S_MAKER, S_PRODUCT, S_SERIAL, 1,
};
static const uint8_t OTHER[] = { 10, QUALIFIER, W(0x0200), 0xef, 2, 1, PACKET_0, 1, 0 };

/* What the card takes and gives (NCM 1.0, table 6-3): blocks with 16-bit numbers, everything at multiples of 4, any number of frames */
static const uint8_t BLOCKS[] = {
    W(28), W(1), D(NCM_BLOCK), W(4), W(0), W(4), W(0), D(NCM_BLOCK), W(4), W(0), W(4), W(0),
};

enum { QUEUE_MAX = 64 << 10, FRAMES_MAX = 128 << 10 };
typedef struct Piece { struct Piece *next; int size; uint8_t data[]; } Piece;
typedef struct Queue { Piece *first, **last; int bytes; } Queue;

static struct {
    int configuration;
    bool card;                                      /* the phone switched it on */
    char address[13];
    uint8_t setup[8], reply[256], request[8];
    /* iAP2 */
    Queue iap2; bool iap2_busy, wait, reading;
    uint8_t iap2_in[8192];
    /* the card */
    Queue frames; bool block_busy;
    NcmBlock block;
    int number, block_max;                          /* of our blocks; the phone may want them smaller */
    uint8_t net_in[NCM_BLOCK], note[16];
    int notes;                                      /* so many went out */
    int bad;
} g;

/* ---- queues ---- */

static bool put(Queue *q, const void *data, int size, int most)
{
    Piece *p = q->bytes + size > most ? NULL : malloc(sizeof(*p) + size);

    if (!p) {
        return false;
    }
    if (!q->first) {
        q->last = &q->first;
    }
    *p = (Piece){ .size = size };
    memcpy(p->data, data, size);
    *q->last = p;
    q->last = &p->next;
    q->bytes += size;
    return true;
}

static void drop(Queue *q)
{
    Piece *p = q->first;

    q->first = p->next;
    q->bytes -= p->size;
    free(p);
}

static void empty(Queue *q)
{
    while (q->first) {
        drop(q);
    }
}

/* ---- the two functions ---- */

static int packet(void) { return port_high() ? 512 : 64; }

static void iap2_out(void)
{
    if (g.configuration && !g.iap2_busy && g.iap2.first) {
        g.iap2_busy = true;
        port_write(IAP2_IN, g.iap2.first->data, g.iap2.first->size, true);
    }
}

static void iap2_read(void)
{
    if (g.configuration && !g.wait && !g.reading) {
        g.reading = true;
        port_read(IAP2_OUT, g.iap2_in, sizeof(g.iap2_in));
    }
}

bool gadget_iap2(const void *data, int size)
{
    bool ok = g.configuration && size > 0 && put(&g.iap2, data, size, QUEUE_MAX);

    iap2_out();
    return ok;
}

void gadget_iap2_wait(bool on)
{
    g.wait = on;
    iap2_read();
}

/* As many frames as there are and as the phone takes at once */
static void net_out(void)
{
    if (!g.card || g.block_busy || !g.frames.first) {
        return;
    }
    ncm_begin(&g.block);
    while (g.frames.first && ncm_add(&g.block, g.frames.first->data, g.frames.first->size, g.block_max)) {
        drop(&g.frames);
    }
    g.block_busy = true;
    ncm_end(&g.block, g.number++);
    port_write(NET_IN, g.block.data, g.block.size, g.block.size < g.block_max);
}

bool gadget_frame(const uint8_t *frame, int size)
{
    bool ok = g.card && size >= FRAME_MIN && size <= FRAME_MAX && put(&g.frames, frame, size, FRAMES_MAX);

    net_out();
    return ok;
}

/* CDC 1.2 and NCM 1.0, 7.1: first the speed, then "connected" */
static void note(void)
{
    uint32_t speed = port_high() ? 480000000 : 12000000;
    const uint8_t rate[16] = { 0xa1, 0x2a, 0, 0, IF_CONTROL, 0, 8, 0, D(speed), D(speed) };
    const uint8_t connected[8] = { 0xa1, 0x00, 1, 0, IF_CONTROL, 0, 0, 0 };

    if (g.notes < 2) {
        bool first = g.notes++ == 0;
        memcpy(g.note, first ? rate : connected, first ? sizeof(rate) : sizeof(connected));
        port_write(NOTE_IN, g.note, first ? sizeof(rate) : sizeof(connected), false);
    }
}

static void card_off(void)
{
    if (g.card) {
        g.card = false;
        port_close(NET_IN);
        port_close(NET_OUT);
        empty(&g.frames);
        cable_net(false);
    }
}

static void card_on(void)
{
    g.card = true;
    g.block_busy = false;
    g.number = 0;
    port_open(NET_IN, BULK, packet());
    port_open(NET_OUT, BULK, packet());
    port_read(NET_OUT, g.net_in, sizeof(g.net_in));
    port_close(NOTE_IN);                            /* a note from before may still wait there */
    port_open(NOTE_IN, INTERRUPT, 16);
    g.notes = 0;
    note();
    cable_net(true);
}

static void configure(int number)
{
    if (g.configuration) {
        card_off();
        g.configuration = 0;
        port_close(IAP2_IN);
        port_close(IAP2_OUT);
        port_close(NOTE_IN);
        empty(&g.iap2);
        cable_up(false);
    }
    if (number) {
        g.configuration = number;
        g.iap2_busy = g.reading = g.wait = false;
        g.block_max = NCM_BLOCK;
        port_open(IAP2_IN, BULK, packet());
        port_open(IAP2_OUT, BULK, packet());
        port_open(NOTE_IN, INTERRUPT, 16);
        iap2_read();
        role_configured();
        cable_up(true);
    }
}

void gadget_reset(void) { configure(0); }

void gadget_start(const uint8_t card[6])
{
    snprintf(g.address, sizeof(g.address), "%02X%02X%02X%02X%02X%02X", card[0], card[1], card[2], card[3], card[4], card[5]);
}

void gadget_done(int endpoint, int size)
{
    if (!endpoint) {                                /* the data of a request: only the size of blocks comes so */
        uint32_t most = g.request[0] | g.request[1] << 8 | g.request[2] << 16 | (uint32_t)g.request[3] << 24;
        if (size < 4 || most < NCM_BLOCK_MIN || most > NCM_BLOCK) {
            port_stall(0, true);
        } else {
            g.block_max = most;
            port_write(0, NULL, 0, true);
        }
    } else if (!g.configuration) {
        return;
    } else if (endpoint == IAP2_IN) {
        g.iap2_busy = false;
        drop(&g.iap2);
        iap2_out();
    } else if (endpoint == IAP2_OUT) {
        g.reading = false;
        if (size) {
            cable_iap2(g.iap2_in, size);
        }
        iap2_read();
    } else if (endpoint == NOTE_IN) {
        note();
    } else if (g.card && endpoint == NET_IN) {
        g.block_busy = false;
        net_out();
    } else if (g.card && endpoint == NET_OUT) {
        if (size && ncm_read(g.net_in, size, cable_frame) < 0 && !g.bad++) {
            say("network: a block makes no sense: dropped");    /* once: there may be thousands */
        }
        if (g.card) {
            port_read(NET_OUT, g.net_in, sizeof(g.net_in));
        }
    }
}

/* ---- requests ---- */

static void reply(const void *data, int size)
{
    int most = g.setup[6] | g.setup[7] << 8;

    if (size > (int)sizeof(g.reply)) {
        port_stall(0, true);
        return;
    }
    memmove(g.reply, data, size);
    port_write(0, g.reply, size < most ? size : most, size < most);
}

static void string(int which)
{
    const char *text = which == S_MAKER ? config.maker : which == S_PRODUCT ? config.name : which == S_SERIAL ? config.serial : g.address;
    uint8_t b[128];
    int n = 2;

    if (which == S_LANGUAGES) {
        b[n++] = 0x09;                              /* English (United States) */
        b[n++] = 0x04;
    } else {
        for (; *text && n < (int)sizeof(b); text++) {
            b[n++] = (*text & 0x80) ? '?' : *text;
            b[n++] = 0;
        }
    }
    b[0] = n;
    b[1] = STRING;
    reply(b, n);
}

static void descriptor(int kind, int which)
{
    bool high = port_high();

    if (kind == DEVICE && !which) {
        reply(WHOLE, sizeof(WHOLE));
    } else if (kind == QUALIFIER && !which) {
        reply(OTHER, sizeof(OTHER));
    } else if ((kind == CONFIGURATION || kind == OTHER_SPEED) && !which) {
        uint8_t b[sizeof(HIGH)];
        memcpy(b, high == (kind == CONFIGURATION) ? HIGH : FULL, sizeof(b));
        b[1] = kind;
        b[2] = sizeof(b);
        b[3] = sizeof(b) >> 8;
        reply(b, sizeof(b));
    } else if (kind == STRING && which < STRINGS) {
        string(which);
    } else {
        port_stall(0, true);
    }
}

static bool known(int endpoint)
{
    return g.configuration && (endpoint == IAP2_IN || endpoint == IAP2_OUT || endpoint == NOTE_IN ||
                               (g.card && (endpoint == NET_IN || endpoint == NET_OUT)));
}

/* Requests that every device knows (USB 2.0, 9.4) */
static bool standard(int whom, int request, int value, int index)
{
    static bool halted[2][4];                       /* by the phone */
    uint8_t b[2] = { 0, 0 };
    int endpoint = index & 0x8f;

    if (request == 6 && whom == 0) {                /* GET_DESCRIPTOR */
        descriptor(value >> 8, value & 0xff);
    } else if (request == 8 && whom == 0) {         /* GET_CONFIGURATION */
        b[0] = g.configuration;
        reply(b, 1);
    } else if (request == 9 && whom == 0 && value <= 1) {   /* SET_CONFIGURATION */
        memset(halted, 0, sizeof(halted));
        port_write(0, NULL, 0, true);
        configure(value);
    } else if (request == 0 && whom == 0) {         /* GET_STATUS */
        b[0] = 1;                                   /* with its own power */
        reply(b, 2);
    } else if (request == 0 && whom == 1 && g.configuration && index < INTERFACES) {
        reply(b, 2);
    } else if (request == 0 && whom == 2 && (!endpoint || known(endpoint))) {
        b[0] = endpoint && halted[endpoint >> 7][endpoint & 3];
        reply(b, 2);
    } else if ((request == 1 || request == 3) && whom == 2 && !value && known(endpoint)) {  /* CLEAR_FEATURE and SET_FEATURE: halt */
        halted[endpoint >> 7][endpoint & 3] = request == 3;
        port_stall(endpoint, request == 3);
        port_write(0, NULL, 0, true);
    } else if (request == 10 && whom == 1 && g.configuration && index < INTERFACES) {       /* GET_INTERFACE */
        b[0] = index == IF_DATA && g.card;
        reply(b, 1);
    } else if (request == 11 && whom == 1 && g.configuration && index < INTERFACES && value <= (index == IF_DATA)) {
        port_write(0, NULL, 0, true);               /* SET_INTERFACE */
        if (index == IF_DATA) {
            card_off();
            halted[0][3] = halted[1][3] = false;
            if (value) {
                card_on();
            }
        }
    } else {
        return false;
    }
    return true;
}

/* The network card's own requests (NCM 1.0, 6.2). What it does not offer it still answers if the phone wants no more than the usual */
static bool card(int request, int value, int length)
{
    const uint8_t zero[2] = { 0, 0 }, most[2] = { W(FRAME_MAX) }, block[4] = { D((uint32_t)g.block_max) };

    if (request == 0x80) {                          /* GET_NTB_PARAMETERS */
        reply(BLOCKS, sizeof(BLOCKS));
    } else if (request == 0x85) {                   /* GET_NTB_INPUT_SIZE */
        reply(block, 4);
    } else if (request == 0x86 && (length == 4 || length == 8)) {   /* SET_NTB_INPUT_SIZE; the longer form also limits the frames */
        port_read(0, g.request, length);
    } else if (request == 0x83 || request == 0x89) {        /* GET_NTB_FORMAT, GET_CRC_MODE */
        reply(zero, 2);
    } else if ((request == 0x84 || request == 0x8a) && !value) {    /* SET: 16 bits, no checksum */
        port_write(0, NULL, 0, true);
    } else if (request == 0x87) {                   /* GET_MAX_DATAGRAM_SIZE */
        reply(most, 2);
    } else if (request == 0x43) {                   /* SET_ETHERNET_PACKET_FILTER: all goes to the phone anyway */
        port_write(0, NULL, 0, true);
    } else {
        return false;
    }
    return true;
}

void gadget_setup(const uint8_t setup[8])
{
    int type = setup[0], request = setup[1], value = setup[2] | setup[3] << 8, index = setup[4] | setup[5] << 8;
    int length = setup[6] | setup[7] << 8;
    bool ok, to_us, in = type & 0x80;

    memcpy(g.setup, setup, 8);
    if ((type & 0x60) == 0x20) {
        /* in which direction the data goes: every other one sends or asks, and none is without data but 43, 84, 8a */
        to_us = request == 0x43 || request == 0x84 || request == 0x86 || request == 0x8a;
        ok = (type & 0x1f) == 1 && index == IF_CONTROL && g.configuration && in != to_us &&
             (request == 0x86 || !to_us || !length) && card(request, value, length);
    } else {
        bool gives = request == 0 || request == 6 || request == 8 || request == 10;
        ok = !(type & 0x60) && in == gives && (gives || !length) && standard(type & 0x1f, request, value, index);
    }
    if (!ok) {
        port_stall(0, true);
    }
}
