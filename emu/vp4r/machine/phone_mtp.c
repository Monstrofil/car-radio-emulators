/*
 * The Media Transfer Protocol as a locked Android telephone answers it: it says
 * who it is, opens a session, and has no storage until its owner allows it.
 *
 * A car wants to see that much: a telephone without a function that it knows is
 * an unsupported device, whatever it says about the accessory protocol.
 *
 * Numbers and layouts: the MTP 1.1 specification of the USB-IF. Which answers a
 * telephone without storage gives: MtpServer.cpp in the Android sources.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "migration/vmstate.h"
#include "phone_mtp.h"

#define HEADER          12          /* length, type, code, transaction */
#define COMMAND_MAX     (HEADER + 5 * 4)

enum { TYPE_COMMAND = 1, TYPE_DATA, TYPE_RESPONSE };
enum {
    GET_DEVICE_INFO = 0x1001, OPEN_SESSION, CLOSE_SESSION, GET_STORAGE_IDS,
    GET_STORAGE_INFO, GET_NUM_OBJECTS, GET_OBJECT_HANDLES,
};
enum {
    OK = 0x2001, SESSION_NOT_OPEN = 0x2003, OPERATION_NOT_SUPPORTED = 0x2005,
    INVALID_STORAGE_ID = 0x2008, SESSION_ALREADY_OPEN = 0x201e,
};

static void put(PhoneMtp *m, uint32_t value, int size)
{
    assert(m->length + size <= sizeof(m->reply));
    stn_le_p(m->reply + m->length, size, value);
    m->length += size;
}

static void put_string(PhoneMtp *m, const char *text)
{
    put(m, strlen(text) + 1, 1);
    do {
        put(m, *text, 2);
    } while (*text++);
}

static uint32_t begin(PhoneMtp *m, int type, int code, uint32_t transaction)
{
    uint32_t start = m->length;

    put(m, 0, 4);                           /* finish() knows it */
    put(m, type, 2);
    put(m, code, 2);
    put(m, transaction, 4);
    return start;
}

static void finish(PhoneMtp *m, uint32_t start)
{
    stl_le_p(m->reply + start, m->length - start);
}

static void put_device_info(PhoneMtp *m)
{
    static const uint16_t operations[] = {
        GET_DEVICE_INFO, OPEN_SESSION, CLOSE_SESSION, GET_STORAGE_IDS,
        GET_STORAGE_INFO, GET_NUM_OBJECTS, GET_OBJECT_HANDLES,
    };

    put(m, 100, 2);                         /* of the standard */
    put(m, 6, 4);                           /* extension: Microsoft's */
    put(m, 100, 2);
    put_string(m, "microsoft.com: 1.0; android.com: 1.0;");
    put(m, 0, 2);                           /* mode */
    put(m, ARRAY_SIZE(operations), 4);
    for (int i = 0; i < ARRAY_SIZE(operations); i++) {
        put(m, operations[i], 2);
    }
    for (int i = 0; i < 4; i++) {           /* events, properties, formats */
        put(m, 0, 4);
    }
    put_string(m, "Virtual");
    put_string(m, "Virtual Phone");
    put_string(m, "1.0");
    put_string(m, "0000000000000001");
}

void phone_mtp_reset(PhoneMtp *m)
{
    memset(m, 0, sizeof(*m));
}

bool phone_mtp_ready(const PhoneMtp *m)
{
    return m->at == m->length;
}

bool phone_mtp_command(PhoneMtp *m, const uint8_t *data, size_t size)
{
    uint32_t transaction, start;
    int code, answer = OK;

    if (size < HEADER) {
        return false;
    }
    if (lduw_le_p(data + 4) == TYPE_DATA) {
        return true;                        /* of an operation refused before */
    }
    if (lduw_le_p(data + 4) != TYPE_COMMAND || size > COMMAND_MAX) {
        return false;
    }
    code = lduw_le_p(data + 6);
    transaction = ldl_le_p(data + 8);
    m->length = m->at = 0;
    if (code > OPEN_SESSION && !m->session) {
        answer = SESSION_NOT_OPEN;
    } else {
        switch (code) {
        case GET_DEVICE_INFO:
            start = begin(m, TYPE_DATA, code, transaction);
            put_device_info(m);
            finish(m, start);
            break;
        case OPEN_SESSION:
            answer = m->session ? SESSION_ALREADY_OPEN : OK;
            m->session = true;
            break;
        case CLOSE_SESSION:
            m->session = false;
            break;
        case GET_STORAGE_IDS:
            start = begin(m, TYPE_DATA, code, transaction);
            put(m, 0, 4);                   /* none */
            finish(m, start);
            break;
        case GET_STORAGE_INFO:
        case GET_NUM_OBJECTS:
        case GET_OBJECT_HANDLES:
            answer = INVALID_STORAGE_ID;
            break;
        default:
            answer = OPERATION_NOT_SUPPORTED;
            break;
        }
    }
    start = begin(m, TYPE_RESPONSE, answer, transaction);
    finish(m, start);
    return true;
}

size_t phone_mtp_read(PhoneMtp *m, const uint8_t **data, size_t size)
{
    uint32_t end = 0;

    while (end <= m->at) {                  /* the end of this container */
        end += ldl_le_p(m->reply + end);
    }
    *data = m->reply + m->at;
    size = MIN(size, end - m->at);
    m->at += size;
    return size;
}

static int phone_mtp_post_load(void *opaque, int version_id)
{
    PhoneMtp *m = opaque;
    uint32_t end = 0;

    /* phone_mtp_read() relies on it */
    while (end < m->length) {
        if (m->length > sizeof(m->reply) || m->length - end < HEADER ||
            ldl_le_p(m->reply + end) < HEADER ||
            ldl_le_p(m->reply + end) > m->length - end) {
            return -EINVAL;
        }
        end += ldl_le_p(m->reply + end);
    }
    return m->at <= m->length ? 0 : -EINVAL;
}

const VMStateDescription vmstate_phone_mtp = {
    .name = "accessory-phone/mtp",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = phone_mtp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(session, PhoneMtp),
        VMSTATE_UINT8_ARRAY(reply, PhoneMtp, PHONE_MTP_REPLY_MAX),
        VMSTATE_UINT32(length, PhoneMtp),
        VMSTATE_UINT32(at, PhoneMtp),
        VMSTATE_END_OF_LIST()
    }
};
