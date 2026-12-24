/*
 * The hands-free service of the invented telephone: RFCOMM and, on its server
 * channel 1, the "audio gateway" of the Hands-Free Profile.
 *
 * The telephone is in an invented mobile network with the best signal, in which
 * every number that the car dials rings and is answered. It has no number of its
 * own, nobody calls it, and a call has no sound: there is no synchronous
 * connection for speech. Commands of functions that it did not announce are
 * answered with ERROR.
 *
 * Facts: Bluetooth RFCOMM with TS 07.10, which is 3GPP TS 27.010; Hands-Free
 * Profile 1.7.
 *
 * From the Ford Sync 3 machine of this project.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "bt_phone.h"

/* frames: address (with C/R), control, length, data, check */
#define SABM                0x2f
#define UA                  0x63
#define DM                  0x0f
#define DISC                0x43
#define UIH                 0xef
#define POLL                0x10            /* in UIH: a credit count follows */
#define DLCI                (HANDSFREE_CHANNEL << 1)

/* messages on channel 0, with EA; 2: a command */
#define MSG_COMMAND         0x02
#define MSG_PARAMETERS      0x81
#define MSG_TEST            0x21
#define MSG_FLOW_ON         0xa1
#define MSG_FLOW_OFF        0x61
#define MSG_MODEM           0xe1
#define MSG_NOT_KNOWN       0x11
#define MSG_PORT            0x91
#define MSG_LINE            0x51

#define OVERHEAD            6               /* the most around a frame's data */
#define FRAME_DATA          127             /* chosen: one byte of length */
#define FRAME_DATA_LEAST    23              /* RFCOMM, table 5.1 */
#define CREDITS_MAX         255
#define CREDITS             7

#define FEATURES            "96"    /* can refuse a call; lists calls */

static uint8_t rfcomm_check(const uint8_t *data, int len)
{
    uint8_t crc = 0xff;

    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = crc & 1 ? crc >> 1 ^ 0xe0 : crc >> 1;
        }
    }
    return 0xff - crc;
}

/* credits < 0: the frame has no such byte */
static void rfcomm_send(BtPhone *p, int dlci, uint8_t control, int credits,
                        const void *data, int len)
{
    uint8_t frame[OVERHEAD + FRAME_DATA];
    /* the car opened the session: C/R is 1 in answers, 0 in what we begin */
    bool answer = (control & 0xef) != UIH;
    int n = 0;

    assert(len <= FRAME_DATA);
    frame[n++] = dlci << 2 | answer << 1 | 1;
    frame[n++] = control | (credits >= 0 ? POLL : 0);
    frame[n++] = len << 1 | 1;
    if (credits >= 0) {
        frame[n++] = credits;
    }
    if (len) {
        memcpy(frame + n, data, len);
    }
    frame[n + len] = rfcomm_check(frame, answer ? 3 : 2);
    bt_phone_send(p, PSM_RFCOMM, frame, n + len + 1);
}

static void rfcomm_message(BtPhone *p, uint8_t type, const uint8_t *data,
                           int len)
{
    uint8_t message[FRAME_DATA] = { type };

    len = MIN(len, FRAME_DATA - 2);
    message[1] = len << 1 | 1;
    memcpy(message + 2, data, len);
    rfcomm_send(p, 0, UIH, -1, message, 2 + len);
}

/* Sends what waits, as far as the car's credits go. */
static void rfcomm_flush(BtPhone *p)
{
    while (p->text_len && (!p->with_credits || p->credits)) {
        int len = MIN(p->text_len, MIN(p->frame_data, FRAME_DATA));

        rfcomm_send(p, DLCI, UIH, -1, p->text, len);
        p->credits -= p->with_credits;
        p->text_len -= len;
        memmove(p->text, p->text + len, p->text_len);
    }
}

/* ---- commands of the car ---- */

static void say(BtPhone *p, const char *line)
{
    int room = sizeof(p->text) - p->text_len;

    if (strlen(line) + 5 > room) {          /* with the final zero */
        qemu_log_mask(LOG_UNIMP, "%d bytes of answers wait in the virtual telephone, others "
                      "are lost\n", p->text_len);
        return;
    }
    p->text_len += snprintf(p->text + p->text_len, room, "\r\n%s\r\n", line);
}

/* The indicators in the order of the answer to AT+CIND=? */
static void tell(BtPhone *p, int indicator, int value)
{
    char line[32];

    if (p->tells) {
        snprintf(line, sizeof(line), "+CIEV: %d,%d", indicator, value);
        say(p, line);
    }
}

#define IND_CALL        2
#define IND_CALL_SETUP  3
#define SETUP_DIALS     2
#define SETUP_RINGS     3
#define RINGS_MS        2000                /* chosen, like the next */
#define ANSWERED_MS     5000

/* AT+D<number>; or the number of before */
static bool handsfree_dial(BtPhone *p, const char *number)
{
    size_t len = strspn(number, "0123456789*#+ABCD");

    if (p->call || !len || len >= sizeof(p->number) || number[len] != ';') {
        return false;
    }
    memmove(p->number, number, len);
    p->number[len] = 0;
    p->call = DIALS;
    say(p, "OK");
    tell(p, IND_CALL_SETUP, SETUP_DIALS);
    p->wait(p->opaque, RINGS_MS, STEP_RINGS);
    return true;
}

static bool handsfree_hang_up(BtPhone *p)
{
    if (!p->call) {
        return false;
    }
    say(p, "OK");
    tell(p, p->call == TALKS ? IND_CALL : IND_CALL_SETUP, 0);
    p->call = NO_CALL;
    return true;
}

void bt_handsfree_continue(BtPhone *p, int step)
{
    if (step == STEP_RINGS && p->call == DIALS) {
        p->call = RINGS;
        tell(p, IND_CALL_SETUP, SETUP_RINGS);
        p->wait(p->opaque, ANSWERED_MS, STEP_ANSWERED);
    } else if (step == STEP_ANSWERED && p->call == RINGS) {
        p->call = TALKS;
        tell(p, IND_CALL, 1);
        tell(p, IND_CALL_SETUP, 0);
    }
    rfcomm_flush(p);
}

/* What depends on the call; false: not such a command, or not possible now */
static bool handsfree_call(BtPhone *p, const char *line)
{
    static const int listed[] = { [DIALS] = 2, [RINGS] = 3, [TALKS] = 0 };
    static const int setup[] = { 0, SETUP_DIALS, SETUP_RINGS, 0 };
    char text[80];

    if (!g_ascii_strncasecmp(line, "ATD", 3)) {
        return handsfree_dial(p, line + 3);
    }
    if (!g_ascii_strcasecmp(line, "AT+BLDN")) {
        pstrcpy(text, sizeof(p->number), p->number);
        pstrcat(text, sizeof(text), ";");
        return handsfree_dial(p, text);
    }
    if (!g_ascii_strcasecmp(line, "AT+CHUP")) {
        return handsfree_hang_up(p);
    }
    if (!g_ascii_strncasecmp(line, "AT+CMER=", 8)) {
        p->tells = g_str_has_prefix(line + 8, "3,") && g_str_has_suffix(line, "1");
    } else if (!g_ascii_strcasecmp(line, "AT+CIND?")) {
        snprintf(text, sizeof(text), "+CIND: 1,%d,%d,0,5,0,5",
                 p->call == TALKS, setup[p->call]);
        say(p, text);
    } else if (!g_ascii_strcasecmp(line, "AT+CLCC")) {
        if (p->call) {
            snprintf(text, sizeof(text), "+CLCC: 1,0,%d,0,0,\"%s\",129",
                     listed[p->call], p->number);
            say(p, text);
        }
    } else {
        return false;
    }
    say(p, "OK");
    return true;
}

static void handsfree_command(BtPhone *p, const char *line)
{
    /* a command's begin; what is said before OK */
    static const struct {
        const char *command, *answer;
    } known[] = {
        { "AT+BRSF=", "+BRSF: " FEATURES },
        { "AT+CIND=?", "+CIND: (\"service\",(0,1)),(\"call\",(0,1)),"
                       "(\"callsetup\",(0-3)),(\"callheld\",(0-2)),"
                       "(\"signal\",(0-5)),(\"roam\",(0,1)),"
                       "(\"battchg\",(0-5))" },
        { "AT+CLIP=", NULL },
        { "AT+COPS=3,0", NULL },
        { "AT+COPS?", "+COPS: 0,0,\"Virtual\"" },
        { "AT+CNUM", NULL },
        { "AT+BIA=", NULL },
        { "AT+VGS=", NULL },
        { "AT+VGM=", NULL },
        { "AT+VTS=", NULL },
    };

    if (handsfree_call(p, line)) {
        qemu_log_mask(LOG_UNIMP, "phone: %s: yes\n", line);
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(known); i++) {
        if (g_ascii_strncasecmp(line, known[i].command,
                                strlen(known[i].command))) {
            continue;
        }
        qemu_log_mask(LOG_UNIMP, "phone: %s: yes\n", line);
        if (known[i].answer) {
            say(p, known[i].answer);
        }
        say(p, "OK");
        return;
    }
    qemu_log_mask(LOG_UNIMP, "phone: %s: no\n", line);
    say(p, "ERROR");
}

static void handsfree_receive(BtPhone *p, const uint8_t *data, int len)
{
    for (int i = 0; i < len; i++) {
        if (data[i] == '\r') {
            p->line[p->line_len] = 0;
            if (p->line_len) {
                handsfree_command(p, p->line);
            }
            p->line_len = 0;
        } else if (g_ascii_isprint(data[i]) &&
                   p->line_len < sizeof(p->line) - 1) {
            p->line[p->line_len++] = data[i];
        }
    }
}

/* ---- the link ---- */

static void rfcomm_control(BtPhone *p, const uint8_t *data, int len)
{
    uint8_t answer[8];
    uint8_t type;

    if (len < 2 || len - 2 < data[1] >> 1) {
        return;
    }
    type = data[0];
    len = data[1] >> 1;
    data += 2;
    if (!(type & MSG_COMMAND)) {
        return;                             /* an answer */
    }
    switch (type & ~MSG_COMMAND) {
    case MSG_PARAMETERS:
        if (len != 8) {
            return;
        }
        if (lduw_le_p(data + 4) < FRAME_DATA_LEAST) {
            qemu_log_mask(LOG_GUEST_ERROR, "phone: frames of %d bytes are not "
                          "allowed\n", lduw_le_p(data + 4));
            rfcomm_send(p, data[0] & 0x3f, DM, -1, NULL, 0);
            return;
        }
        memcpy(answer, data, 8);
        p->with_credits = data[1] >> 4 == 0xf;
        p->credits = data[7] & 7;
        p->frame_data = MIN(lduw_le_p(data + 4), FRAME_DATA);
        answer[1] = p->with_credits ? 0xe0 : 0;
        stw_le_p(answer + 4, p->frame_data);
        answer[7] = p->with_credits ? CREDITS : 0;
        rfcomm_message(p, MSG_PARAMETERS, answer, 8);
        break;
    case MSG_MODEM:
        rfcomm_message(p, MSG_MODEM, data, len);
        if (len >= 2 && data[0] >> 2 == DLCI && !p->ready) {
            p->ready = true;
            answer[0] = DLCI << 2 | 3;
            answer[1] = 0x8d;               /* ready to receive and to send */
            rfcomm_message(p, MSG_MODEM | MSG_COMMAND, answer, 2);
        }
        break;
    case MSG_PORT:                          /* speed and the like: any */
    case MSG_LINE:
    case MSG_TEST:
    case MSG_FLOW_ON:
    case MSG_FLOW_OFF:
        rfcomm_message(p, type & ~MSG_COMMAND, data, len);
        break;
    default:
        rfcomm_message(p, MSG_NOT_KNOWN, &type, 1);
        break;
    }
}

void bt_handsfree_receive(BtPhone *p, const uint8_t *frame, int len)
{
    int dlci, size, credits, at = 3;
    uint8_t control;

    if (len < 4) {
        return;
    }
    dlci = frame[0] >> 2;
    control = frame[1] & ~POLL;
    size = frame[2] >> 1;
    if (!(frame[2] & 1)) {
        size |= frame[at++] << 7;
    }
    if (frame[len - 1] != rfcomm_check(frame, control == UIH ? 2 : at)) {
        qemu_log_mask(LOG_UNIMP, "phone: frame with a wrong check\n");
        return;
    }
    switch (control) {
    case SABM:
        if (dlci == DLCI || !dlci) {
            if (dlci) {
                qemu_log_mask(LOG_UNIMP, "phone: hands-free is opened\n");
                p->text_len = p->line_len = 0;
            }
            p->open[!!dlci] = true;
            rfcomm_send(p, dlci, UA | POLL, -1, NULL, 0);
            if (dlci) {
                bt_phone_look(p);
            }
            return;
        }
        rfcomm_send(p, dlci, DM | POLL, -1, NULL, 0);
        return;
    case DISC:
        if (dlci && dlci != DLCI) {
            rfcomm_send(p, dlci, DM | POLL, -1, NULL, 0);
            return;
        }
        rfcomm_send(p, dlci, UA | POLL, -1, NULL, 0);
        p->open[!!dlci] = p->ready = false;
        return;
    case UIH:
        break;
    default:
        return;
    }
    if ((dlci && dlci != DLCI) || !p->open[!!dlci]) {
        rfcomm_send(p, dlci, DM | POLL, -1, NULL, 0);
        return;
    }
    credits = dlci && p->with_credits && frame[1] & POLL;
    if (at + credits + size + 1 > len) {
        return;
    }
    if (credits) {
        p->credits = MIN(p->credits + frame[at++], CREDITS_MAX);
    }
    if (!dlci) {
        rfcomm_control(p, frame + at, size);
        return;
    }
    if (size && p->with_credits) {          /* its place is free again */
        rfcomm_send(p, DLCI, UIH, 1, NULL, 0);
    }
    handsfree_receive(p, frame + at, size);
    rfcomm_flush(p);
}

void bt_handsfree_connected(BtPhone *p)
{
    p->open[0] = p->open[1] = p->ready = p->with_credits = false;
    p->frame_data = FRAME_DATA;
    p->credits = p->text_len = p->line_len = 0;
    p->call = NO_CALL;
    p->tells = false;
}
