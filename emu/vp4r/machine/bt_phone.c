/*
 * The host of the invented telephone in the virtual room of
 * bcm4339_bt.c: L2CAP and a service discovery (SDP) server.
 *
 * It offers one service, hands-free (bt_handsfree.c): the stock software
 * does not pair with a telephone without it. No music, no messages, no names. It
 * says so in the way of the specification: a search for them finds nothing, and
 * each other protocol is refused as "not supported".
 *
 * Once it is connected it looks, as telephones do, which services the car has,
 * and asks for the one that starts Android Auto without a cable. The answers
 * are in the log.
 *
 * Facts: Bluetooth Core Specification, volume 3, part A (L2CAP) and B (SDP).
 *
 * From the Ford Sync 3 machine of this project.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "bt_phone.h"

#define CID_SIGNALLING      1
#define CID_FIRST           0x40            /* of the channels made on demand */

enum {                                      /* signalling */
    L2_REJECT = 1, L2_CONNECT, L2_CONNECTED, L2_CONFIGURE, L2_CONFIGURED,
    L2_DISCONNECT, L2_DISCONNECTED, L2_ECHO, L2_ECHOED, L2_INFORMATION,
    L2_INFORMED,
};
#define REJECT_UNKNOWN      0
#define REJECT_CHANNEL      2
#define CONNECT_PSM         2               /* result: not supported */
#define CONNECT_RESOURCES   4
#define INFORMATION_UNKNOWN 1
#define FEATURE_FIXED_CHANNELS 0x80

enum {                                      /* SDP */
    SDP_ERROR = 1, SDP_SEARCH, SDP_SEARCHED, SDP_ATTRIBUTES, SDP_ATTRIBUTED,
    SDP_SEARCH_ATTRIBUTES, SDP_SEARCHED_ATTRIBUTES,
};
#define SDP_NO_RECORD       2               /* invalid record handle */
#define SDP_BAD_SYNTAX      3
#define SDP_BAD_CONTINUATION 5
#define SDP_ANSWER          512

/* The one record: attributes in order, each with its value */
#define RECORD              0x00010001
static const struct {
    uint16_t id;
    uint8_t len, value[14];
} record[] = {
    { 0x0000, 5, { 0x0a, 0x00, 0x01, 0x00, 0x01 } },        /* its number */
    /* classes: hands-free audio gateway, telephony in general */
    { 0x0001, 8, { 0x35, 0x06, 0x19, 0x11, 0x1f, 0x19, 0x12, 0x03 } },
    /* reached by L2CAP and a channel of RFCOMM */
    { 0x0004, 14, { 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19,
                    0x00, 0x03, 0x08, HANDSFREE_CHANNEL } },
    { 0x0005, 5, { 0x35, 0x03, 0x19, 0x10, 0x02 } },        /* for browsing */
    /* profile hands-free 1.7 */
    { 0x0009, 10, { 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x1e, 0x09, 0x01,
                    0x07 } },
    { 0x0301, 2, { 0x08, 0x01 } },          /* can refuse a call */
    { 0x0311, 3, { 0x09, 0x00, 0x00 } },    /* none of the optional features */
};
static const uint16_t record_uuids[] = {
    0x111f, 0x1203, 0x0100, 0x0003, 0x1002, 0x111e,
};

/* The telephone's own channel to the car's SDP: not a number of the standard */
#define PSM_LOOK            0xffff

static void phone_send(BtPhone *p, uint16_t cid, const void *data, int len)
{
    g_autofree uint8_t *packet = g_malloc(4 + len);

    stw_le_p(packet, len);
    stw_le_p(packet + 2, cid);
    memcpy(packet + 4, data, len);
    p->send(p->opaque, packet, 4 + len);
}

void bt_phone_send(BtPhone *p, uint16_t psm, const void *data, int len)
{
    for (int n = 0; n < PHONE_CHANNELS; n++) {
        if (p->channel[n].psm == psm) {
            phone_send(p, p->channel[n].peer, data, len);
            return;
        }
    }
}

static void phone_signal(BtPhone *p, uint8_t code, uint8_t id,
                         const void *data, int len)
{
    uint8_t packet[64] = { code, id };

    assert(len <= sizeof(packet) - 4);
    stw_le_p(packet + 2, len);
    memcpy(packet + 4, data, len);
    phone_send(p, CID_SIGNALLING, packet, 4 + len);
}

static void phone_words(BtPhone *p, uint8_t code, uint8_t id, int count,
                        uint16_t a, uint16_t b, uint16_t c, uint16_t d)
{
    uint8_t data[8];

    stw_le_p(data, a);
    stw_le_p(data + 2, b);
    stw_le_p(data + 4, c);
    stw_le_p(data + 6, d);
    phone_signal(p, code, id, data, 2 * count);
}

static void phone_answered(BtPhone *p, uint8_t code, const uint8_t *data,
                           int len);
static void phone_agree(BtPhone *p, int n);

/* The channel with this number on the phone's side, or -1 */
static int phone_channel(BtPhone *p, uint16_t cid)
{
    int n = cid - CID_FIRST;

    return n >= 0 && n < PHONE_CHANNELS && p->channel[n].psm ? n : -1;
}

/* ---- signalling ---- */

static void phone_connect(BtPhone *p, uint8_t id, uint16_t psm,
                          uint16_t peer)
{
    int n = 0;

    qemu_log_mask(LOG_UNIMP, "phone: the car asks for protocol 0x%04x\n", psm);
    if (psm != PSM_SDP && psm != PSM_RFCOMM) {
        phone_words(p, L2_CONNECTED, id, 4, 0, peer, CONNECT_PSM, 0);
        return;
    }
    while (n < PHONE_CHANNELS && p->channel[n].psm) {
        n++;
    }
    if (n == PHONE_CHANNELS) {
        phone_words(p, L2_CONNECTED, id, 4, 0, peer, CONNECT_RESOURCES, 0);
        return;
    }
    p->channel[n].psm = psm;
    p->channel[n].agreed = 0;
    p->channel[n].peer = peer;
    if (psm == PSM_RFCOMM) {
        bt_handsfree_connected(p);
    }
    phone_words(p, L2_CONNECTED, id, 4, CID_FIRST + n, peer, 0, 0);
    /* our own settings: no options, all as the specification has them */
    p->identifier = p->identifier % 255 + 1;
    phone_words(p, L2_CONFIGURE, p->identifier, 2, peer, 0, 0, 0);
}

static void phone_information(BtPhone *p, uint8_t id, uint16_t type)
{
    uint8_t data[12] = { 0 };
    int len = 4;

    stw_le_p(data, type);
    switch (type) {
    case 2:                                 /* extended features */
        stl_le_p(data + 4, FEATURE_FIXED_CHANNELS);
        len = 8;
        break;
    case 3:                                 /* fixed channels */
        data[4] = 1 << CID_SIGNALLING;
        len = 12;
        break;
    default:
        stw_le_p(data + 2, INFORMATION_UNKNOWN);
        break;
    }
    phone_signal(p, L2_INFORMED, id, data, len);
}

static void phone_signalling(BtPhone *p, uint8_t code, uint8_t id,
                             const uint8_t *data, int len)
{
    /* the shortest that each request can be */
    static const uint8_t least[] = {
        [L2_CONNECT] = 4, [L2_CONFIGURE] = 4, [L2_DISCONNECT] = 4,
        [L2_INFORMATION] = 2,
    };
    int n;

    if (code < ARRAY_SIZE(least) && len < least[code]) {
        phone_words(p, L2_REJECT, id, 1, REJECT_UNKNOWN, 0, 0, 0);
        return;
    }
    switch (code) {
    case L2_CONNECT:
        phone_connect(p, id, lduw_le_p(data), lduw_le_p(data + 2));
        break;
    case L2_CONFIGURE:
        n = phone_channel(p, lduw_le_p(data));
        if (n < 0) {
            phone_words(p, L2_REJECT, id, 3, REJECT_CHANNEL, 0,
                        lduw_le_p(data), 0);
        } else {
            /* any packet size will do; "to be continued" comes back */
            phone_words(p, L2_CONFIGURED, id, 3, p->channel[n].peer,
                        lduw_le_p(data + 2) & 1, 0, 0);
            if (!(lduw_le_p(data + 2) & 1)) {
                phone_agree(p, n);
            }
        }
        break;
    case L2_DISCONNECT:
        n = phone_channel(p, lduw_le_p(data));
        if (n < 0) {
            phone_words(p, L2_REJECT, id, 3, REJECT_CHANNEL,
                        lduw_le_p(data), lduw_le_p(data + 2), 0);
        } else {
            p->channel[n].psm = 0;
            phone_signal(p, L2_DISCONNECTED, id, data, 4);
        }
        break;
    case L2_ECHO:
        phone_signal(p, L2_ECHOED, id, data, 0);
        break;
    case L2_INFORMATION:
        phone_information(p, id, lduw_le_p(data));
        break;
    case L2_REJECT:
    case L2_CONNECTED:
    case L2_CONFIGURED:
    case L2_DISCONNECTED:
    case L2_ECHOED:
    case L2_INFORMED:
        phone_answered(p, code, data, len);
        break;
    default:
        phone_words(p, L2_REJECT, id, 1, REJECT_UNKNOWN, 0, 0, 0);
        break;
    }
}

/* ---- service discovery ---- */

/* The value behind a list's header; its size is in `len`. NULL: not a list */
static const uint8_t *sdp_list(const uint8_t *at, const uint8_t *end, int *len)
{
    if (end - at >= 2 && at[0] == 0x35 && end - at - 2 >= at[1]) {
        *len = at[1];
        return at + 2;
    }
    if (end - at >= 3 && at[0] == 0x36 &&
        end - at - 3 >= lduw_be_p(at + 1)) {
        *len = lduw_be_p(at + 1);
        return at + 3;
    }
    return NULL;
}

/* Does the record hold each of the UUIDs in this list? -1: bad syntax */
static int sdp_matches(const uint8_t *at, int len)
{
    static const uint8_t base[] = {         /* of the short numbers */
        0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
    };
    const uint8_t *end = at + len;
    int found = 1;

    while (at < end) {
        int size = at[0] == 0x19 ? 2 : at[0] == 0x1a ? 4 : 16, i = 0;
        uint32_t uuid;

        if (at[0] < 0x19 || at[0] > 0x1c || at[0] == 0x1b ||
            end - at < 1 + size) {
            return -1;
        }
        uuid = size == 2 ? lduw_be_p(at + 1) : ldl_be_p(at + 1);
        while (i < ARRAY_SIZE(record_uuids) && record_uuids[i] != uuid) {
            i++;
        }
        if (i == ARRAY_SIZE(record_uuids) ||
            (size == 16 && memcmp(at + 5, base, 12))) {
            found = 0;
        }
        at += 1 + size;
    }
    return found;
}

/* The wanted attributes as one list; returns its size, -1 for bad syntax. */
static int sdp_attributes(const uint8_t *wanted, int len, uint8_t *out)
{
    int n = 2;

    for (int i = 0; i < ARRAY_SIZE(record); i++) {
        for (const uint8_t *at = wanted; at < wanted + len;) {
            bool range = at[0] == 0x0a;
            uint16_t first, last;

            if ((!range && at[0] != 0x09) ||
                at + (range ? 5 : 3) > wanted + len) {
                return -1;
            }
            first = lduw_be_p(at + 1);
            last = range ? lduw_be_p(at + 3) : first;
            at += range ? 5 : 3;
            if (record[i].id >= first && record[i].id <= last) {
                out[n++] = 0x09;
                stw_be_p(out + n, record[i].id);
                memcpy(out + n + 2, record[i].value, record[i].len);
                n += 2 + record[i].len;
                break;
            }
        }
    }
    out[0] = 0x35;
    out[1] = n - 2;
    return n;
}

static void phone_sdp(BtPhone *p, uint16_t cid, const uint8_t *data,
                      int len)
{
    const uint8_t *at = data + 5, *end = data + len, *list = NULL;
    uint8_t all[SDP_ANSWER], answer[SDP_ANSWER + 16] = { SDP_ERROR };
    int error = SDP_BAD_SYNTAX, found = 1, total = 0, most, size, from = 0, n;

    if (len < 5 || lduw_be_p(data + 3) > len - 5) {
        return;
    }
    end = at + lduw_be_p(data + 3);
    memcpy(answer + 1, data + 1, 2);        /* transaction */

    /* what is looked for: UUIDs, or the record's number */
    if (data[0] == SDP_SEARCH || data[0] == SDP_SEARCH_ATTRIBUTES) {
        list = sdp_list(at, end, &size);
        found = list ? sdp_matches(list, size) : -1;
        if (found < 0) {
            goto refuse;
        }
        at = list + size;
    } else if (data[0] == SDP_ATTRIBUTES && end - at >= 4) {
        if (ldl_be_p(at) != RECORD) {
            error = SDP_NO_RECORD;
            goto refuse;
        }
        at += 4;
    } else {
        goto refuse;
    }
    if (end - at < 3) {
        goto refuse;
    }
    most = lduw_be_p(at);
    at += 2;
    if (data[0] == SDP_SEARCH) {
        answer[0] = SDP_SEARCHED;
        stw_be_p(answer + 5, found);
        stw_be_p(answer + 7, found);
        stl_be_p(answer + 9, RECORD);
        n = 9 + 4 * found;
        answer[n++] = 0;                    /* that is all */
        goto send;
    }

    /* the attributes; a long answer comes in parts */
    list = sdp_list(at, end, &size);
    if (!list || most < 7) {
        goto refuse;
    }
    at = list + size;
    if (data[0] == SDP_ATTRIBUTES) {
        answer[0] = SDP_ATTRIBUTED;
        total = sdp_attributes(list, size, all);
    } else {
        answer[0] = SDP_SEARCHED_ATTRIBUTES;
        total = found ? sdp_attributes(list, size, all + 2) : 0;
        all[0] = 0x35;
        all[1] = MAX(total, 0);
        total = total < 0 ? -1 : total + 2;
    }
    if (total < 0 || at >= end) {
        goto refuse;
    }
    if (at[0] == 2 && end - at >= 3) {
        from = lduw_be_p(at + 1);
    }
    if ((at[0] && at[0] != 2) || from >= total) {
        error = SDP_BAD_CONTINUATION;
        goto refuse;
    }
    size = MIN(total - from, most);
    stw_be_p(answer + 5, size);
    memcpy(answer + 7, all + from, size);
    n = 7 + size;
    if (from + size < total) {
        answer[n++] = 2;
        stw_be_p(answer + n, from + size);
        n += 2;
    } else {
        answer[n++] = 0;
    }
    goto send;

refuse:
    answer[0] = SDP_ERROR;
    stw_be_p(answer + 5, error);
    n = 7;
send:
    stw_be_p(answer + 3, n - 5);
    phone_send(p, cid, answer, n);
}

/* ---- the car's services ---- */

static const uint8_t look_all[] = {         /* all that is reached by L2CAP: */
    0x35, 0x03, 0x19, 0x01, 0x00, 0x02, 0x90, /* classes and names */
    0x35, 0x06, 0x09, 0x00, 0x01, 0x09, 0x01, 0x00,
};
/* 4de17a00-52cb-11e6-bdf4-0800200c9a66: "Android Auto Wireless" */
static const uint8_t look_wireless[] = {
    0x35, 0x11, 0x1c, 0x4d, 0xe1, 0x7a, 0x00, 0x52, 0xcb, 0x11, 0xe6, 0xbd,
    0xf4, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66, 0x02, 0x90,
    0x35, 0x05, 0x0a, 0x00, 0x00, 0xff, 0xff,
};

/* `next`: the car's mark for the rest of a long answer, with its length */
static void phone_ask(BtPhone *p, int n, const uint8_t *next)
{
    static const uint8_t begin[] = { 0 };
    const uint8_t *question = p->look ? look_wireless : look_all;
    int len = p->look ? sizeof(look_wireless) : sizeof(look_all);
    uint8_t packet[64] = { SDP_SEARCH_ATTRIBUTES, 0, p->look + 1 };

    next = next ?: begin;
    if (5 + len + 1 + next[0] > sizeof(packet)) {
        return;
    }
    memcpy(packet + 5, question, len);
    memcpy(packet + 5 + len, next, 1 + next[0]);
    len += 1 + next[0];
    stw_be_p(packet + 3, len);
    phone_send(p, p->channel[n].peer, packet, 5 + len);
}

/* Names each class and each name in a list of records; returns the classes. */
static int phone_tell(const uint8_t *at, const uint8_t *end)
{
    static const uint8_t size[] = { 1, 2, 4, 8, 16 };
    int classes = 0;

    while (at < end) {
        int type = at[0] >> 3, len, head = 1;

        if (!at[0]) {
            len = 0;
        } else if ((at[0] & 7) < 5) {
            len = size[at[0] & 7];
        } else if ((at[0] & 7) == 5 && end - at >= 2) {
            head = 2;
            len = at[1];
        } else if ((at[0] & 7) == 6 && end - at >= 3) {
            head = 3;
            len = lduw_be_p(at + 1);
        } else {
            break;
        }
        at += head;
        if (len > end - at) {
            break;
        }
        if (type == 3) {
            g_autoptr(GString) text = g_string_new(NULL);

            classes++;
            for (int i = 0; i < len; i++) {
                g_string_append_printf(text, "%02x", at[i]);
            }
            qemu_log_mask(LOG_UNIMP, "phone: the car has service class %s\n",
                          text->str);
        } else if (type == 4) {
            qemu_log_mask(LOG_UNIMP, "phone:   named \"%.*s\"\n", len, at);
        }
        at += type == 6 || type == 7 ? 0 : len;     /* into lists */
    }
    return classes;
}

static void phone_seen(BtPhone *p, int n, const uint8_t *data, int len)
{
    int size = len >= 7 ? lduw_be_p(data + 5) : 0, taken;

    if (len < 8 || data[0] != SDP_SEARCHED_ATTRIBUTES || 7 + size >= len) {
        qemu_log_mask(LOG_UNIMP, "phone: the car refuses the question\n");
        return;
    }
    taken = MIN(size, sizeof(p->found) - p->found_len);
    memcpy(p->found + p->found_len, data + 7, taken);
    p->found_len += taken;
    data += 7 + size;
    /* a mark for the rest, whose length comes first */
    if (data[0] && p->found_len < sizeof(p->found) &&
        8 + size + data[0] <= len) {
        phone_ask(p, n, data);
        return;
    }
    if (!p->look) {
        phone_tell(p->found, p->found + p->found_len);
        p->look++;
        p->found_len = 0;
        phone_ask(p, n, NULL);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "phone: Android Auto without a cable: %s\n",
                  phone_tell(p->found, p->found + p->found_len)
                  ? "the car has the service" : "no such service in the car");
    p->identifier = p->identifier % 255 + 1;
    phone_words(p, L2_DISCONNECT, p->identifier, 2, p->channel[n].peer,
                CID_FIRST + n, 0, 0);
}

void bt_phone_look(BtPhone *p)
{
    int n = 0;

    while (n < PHONE_CHANNELS && p->channel[n].psm) {
        n++;
    }
    if (n == PHONE_CHANNELS) {
        return;
    }
    p->channel[n].psm = PSM_LOOK;
    p->channel[n].peer = p->channel[n].agreed = 0;
    p->look = p->found_len = 0;
    p->identifier = p->identifier % 255 + 1;
    phone_words(p, L2_CONNECT, p->identifier, 2, PSM_SDP, CID_FIRST + n, 0, 0);
}

static void phone_agree(BtPhone *p, int n)
{
    if (++p->channel[n].agreed == 2 && p->channel[n].psm == PSM_LOOK) {
        phone_ask(p, n, NULL);
    }
}

/* Answers of the car to the telephone's requests */
static void phone_answered(BtPhone *p, uint8_t code, const uint8_t *data,
                           int len)
{
    int n;

    if (code == L2_CONNECTED && len >= 8) {
        n = phone_channel(p, lduw_le_p(data + 2));
        if (n < 0 || p->channel[n].psm != PSM_LOOK) {
            return;
        }
        if (!lduw_le_p(data + 4)) {
            p->channel[n].peer = lduw_le_p(data);
            p->identifier = p->identifier % 255 + 1;
            phone_words(p, L2_CONFIGURE, p->identifier, 2, p->channel[n].peer,
                        0, 0, 0);
        } else if (lduw_le_p(data + 4) != 1) {      /* 1: wait */
            p->channel[n].psm = 0;
        }
    } else if (code == L2_CONFIGURED && len >= 6) {
        n = phone_channel(p, lduw_le_p(data));
        if (n >= 0) {
            phone_agree(p, n);
        }
    } else if (code == L2_DISCONNECTED && len >= 4) {
        n = phone_channel(p, lduw_le_p(data + 2));
        if (n >= 0) {
            p->channel[n].psm = 0;
        }
    }
}

void bt_phone_continue(BtPhone *p, int step)
{
    if (step == STEP_LOOK) {
        bt_phone_look(p);
    } else {
        bt_handsfree_continue(p, step);
    }
}

/* ---- from the car ---- */

void bt_phone_connected(BtPhone *p)
{
    memset(p->channel, 0, sizeof(p->channel));
    p->identifier = 0;
}

void bt_phone_receive(BtPhone *p, const uint8_t *packet, int len)
{
    uint16_t cid = lduw_le_p(packet + 2);
    int n = phone_channel(p, cid);

    packet += 4;
    len -= 4;
    if (cid == CID_SIGNALLING) {
        /* one packet may hold several requests */
        while (len >= 4) {
            int size = lduw_le_p(packet + 2);

            if (size > len - 4) {
                break;
            }
            phone_signalling(p, packet[0], packet[1], packet + 4, size);
            packet += 4 + size;
            len -= 4 + size;
        }
    } else if (n >= 0 && p->channel[n].psm == PSM_RFCOMM) {
        bt_handsfree_receive(p, packet, len);
    } else if (n >= 0 && p->channel[n].psm == PSM_LOOK) {
        phone_seen(p, n, packet, len);
    } else if (n >= 0) {
        phone_sdp(p, p->channel[n].peer, packet, len);
    } else {
        qemu_log_mask(LOG_UNIMP, "phone: channel 0x%04x is not open\n", cid);
    }
}
