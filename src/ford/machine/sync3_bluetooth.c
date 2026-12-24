/*
 * The Bluetooth half of the WL18xx radio chip: an HCI controller on UART5.
 *
 * It is a virtual controller in a virtual room. Nothing here reaches a real
 * radio, a host adapter or a network: the only other device is an invented
 * telephone, which can be found, tells its name, accepts one connection and
 * pairs by secure simple pairing; the person who holds it always says yes. Its
 * host is in sync3_phone.c. A page to anybody else times out.
 *
 * The pairing's keys and the six digits are results of an exchange between two
 * controllers. Both are in here, so they are random numbers.
 *
 * What the driver (devc-seromap_hci-pasa) needs is read from it and from its
 * script files WL1873_*.bts, which hold the answer to each of their commands.
 * Commands, events and their parameters are those of the Bluetooth Core
 * Specification, volume 4, part E. Values that a real chip has and we do not
 * know are marked as chosen.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/fifo8.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "omap5.h"
#include "sync3_phone.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3BtState, SYNC3_BLUETOOTH)

/* packet types before each packet on the UART (H4) */
enum { H4_COMMAND = 1, H4_ACL, H4_SCO, H4_EVENT, H4_FM = 8, H4_GPS };

enum {
    EV_INQUIRY_COMPLETE = 0x01, EV_INQUIRY_RESULT = 0x02,
    EV_CONNECTION_COMPLETE = 0x03, EV_DISCONNECTED = 0x05,
    EV_AUTHENTICATED = 0x06, EV_NAME_COMPLETE = 0x07, EV_ENCRYPTION = 0x08,
    EV_FEATURES = 0x0b, EV_VERSION = 0x0c, EV_QOS = 0x0d,
    EV_COMMAND_COMPLETE = 0x0e, EV_COMMAND_STATUS = 0x0f,
    EV_ROLE_CHANGE = 0x12, EV_PACKETS_COMPLETED = 0x13, EV_MODE_CHANGE = 0x14,
    EV_LINK_KEY_REQUEST = 0x17, EV_LINK_KEY = 0x18, EV_CLOCK_OFFSET = 0x1c,
    EV_PACKET_TYPE = 0x1d, EV_INQUIRY_RSSI = 0x22, EV_EXTENDED_FEATURES = 0x23,
    EV_INQUIRY_EXTENDED = 0x2f, EV_IO_CAPABILITY_REQUEST = 0x31,
    EV_IO_CAPABILITY = 0x32, EV_CONFIRMATION_REQUEST = 0x33,
    EV_PAIRED = 0x36,
};

#define OK                  0x00
#define ERR_UNKNOWN_COMMAND 0x01
#define ERR_NO_CONNECTION   0x02
#define ERR_PAGE_TIMEOUT    0x04
#define ERR_AUTHENTICATION  0x05
#define ERR_KEY_MISSING     0x06
#define ERR_EXISTS          0x0b
#define ERR_PARAMETER       0x12
#define ERR_DISCONNECTED    0x16            /* by this side */
#define ERR_ROLE_SWITCH     0x21            /* not allowed */
#define ERR_NO_PAIRING      0x18            /* not allowed */

#define OP(group, command)  ((group) << 10 | (command))
#define OP_INQUIRY          OP(1, 0x01)
#define OP_INQUIRY_CANCEL   OP(1, 0x02)
#define OP_CONNECT          OP(1, 0x05)
#define OP_DISCONNECT       OP(1, 0x06)
#define OP_CONNECT_CANCEL   OP(1, 0x08)
#define OP_KEY              OP(1, 0x0b)
#define OP_NO_KEY           OP(1, 0x0c)
#define OP_PACKET_TYPE      OP(1, 0x0f)
#define OP_AUTHENTICATE     OP(1, 0x11)
#define OP_ENCRYPT          OP(1, 0x13)
#define OP_NAME             OP(1, 0x19)
#define OP_NAME_CANCEL      OP(1, 0x1a)
#define OP_FEATURES         OP(1, 0x1b)
#define OP_EXTENDED_FEATURES OP(1, 0x1c)
#define OP_VERSION          OP(1, 0x1d)
#define OP_CLOCK_OFFSET     OP(1, 0x1f)
#define OP_IO_CAPABILITY    OP(1, 0x2b)
#define OP_CONFIRM          OP(1, 0x2c)
#define OP_CONFIRM_NOT      OP(1, 0x2d)
#define OP_IO_CAPABILITY_NOT OP(1, 0x34)
#define OP_HOLD             OP(2, 0x01)
#define OP_SNIFF            OP(2, 0x03)
#define OP_SNIFF_END        OP(2, 0x04)
#define OP_QOS              OP(2, 0x07)
#define OP_ROLE             OP(2, 0x09)
#define OP_ROLE_SWITCH      OP(2, 0x0b)
#define OP_POLICY           OP(2, 0x0c)
#define OP_SET_POLICY       OP(2, 0x0d)
#define OP_SNIFF_RATE       OP(2, 0x11)
#define OP_TX_POWER         OP(3, 0x2d)
#define OP_FLUSH_TIME       OP(3, 0x28)
#define OP_SUPERVISION      OP(3, 0x36)
#define OP_SET_SUPERVISION  OP(3, 0x37)
#define OP_LINK_QUALITY     OP(5, 0x03)
#define OP_RSSI             OP(5, 0x05)
#define OP_KEY_SIZE         OP(5, 0x08)
#define OP_RESET            OP(3, 0x03)
#define OP_VENDOR_STATUS    OP(0x3f, 0x21f) /* TI: get system status */

/* Chosen: the ROM that WL1873_10_0_28*.bts are for. */
static const uint8_t rom_version[2] = { 10, 28 };

/* Chosen, from the range for local use: the real one is in the chip's fuses. */
static const uint8_t own_address[6] = { 0x01, 0x00, 0x00, 0x53, 0x59, 0x02 };

/* The invented telephone; lowest byte of the address first */
static const uint8_t peer_address[6] = { 0x01, 0x00, 0x00, 0x4e, 0x45, 0x02 };
static const uint8_t peer_class[3] = { 0x0c, 0x02, 0x5a };  /* smartphone */
static const char peer_name[] = "Virtual Phone";

#define HANDLE              1               /* chosen */
#define DISPLAY_YES_NO      1               /* what a telephone can do */
#define NO_INPUT_NO_OUTPUT  3
#define KEY_UNPROVEN        4               /* kinds of a link key */
#define KEY_PROVEN          5               /* the six digits were compared */
#define PERSON_MS           2000            /* chosen: until "yes" is tapped */

#define MAX_LATER   16
#define VENDOR_LOG_MAX 1000

/* places in the table bt_registers */
#define SET_INQUIRY_MODE    8
#define SET_SIMPLE_PAIRING  12
#define SET_LINK_POLICY     14

struct Sync3BtState {
    Chardev parent_obj;
    Fifo8 out;
    uint8_t in[1 + 4 + 65536];
    int in_len;
    unsigned vendor_logged;
    /* settings that can be read back, by command: see bt_registers */
    uint8_t *setting[16];
    QEMUTimer timer;
    struct {
        int64_t when;               /* 0: free */
        uint16_t op;                /* that it belongs to */
        int len;
        uint8_t data[258];
    } later[MAX_LATER];

    /* the connection */
    bool connected, encrypted, paired;
    uint8_t key[16];                /* of the pairing, if paired */
    uint8_t io_capability;          /* of the car */
    uint16_t policy, supervision;
    uint8_t acl[4 + 65536];         /* an L2CAP packet that is put together */
    int acl_len;
    Sync3Phone phone;
};

/* ---- to the driver ---- */

static void bt_flush(Sync3BtState *s)
{
    int room = qemu_chr_be_can_write(CHARDEV(s));

    while (room > 0 && !fifo8_is_empty(&s->out)) {
        uint32_t n;
        const uint8_t *p = fifo8_pop_bufptr(
            &s->out, MIN(room, fifo8_num_used(&s->out)), &n);

        qemu_chr_be_write(CHARDEV(s), (uint8_t *)p, n);
        room = qemu_chr_be_can_write(CHARDEV(s));
    }
}

static void bt_event(Sync3BtState *s, uint8_t code, const uint8_t *data,
                     int len)
{
    if (fifo8_num_free(&s->out) < 3 + len) {
        OMAP5_LIMIT("%u bytes wait in the Bluetooth controller, others are "
                    "lost", fifo8_num_used(&s->out));
        return;
    }
    fifo8_push(&s->out, H4_EVENT);
    fifo8_push(&s->out, code);
    fifo8_push(&s->out, len);
    fifo8_push_all(&s->out, data, len);
    bt_flush(s);
}

static void bt_complete(Sync3BtState *s, uint16_t op, uint8_t status,
                        const void *data, int len)
{
    uint8_t body[255] = { 1, op & 0xff, op >> 8, status };

    if (len) {
        memcpy(body + 4, data, len);
    }
    bt_event(s, EV_COMMAND_COMPLETE, body, 4 + len);
}

static void bt_status(Sync3BtState *s, uint16_t op, uint8_t status)
{
    uint8_t body[4] = { status, 1, op & 0xff, op >> 8 };

    bt_event(s, EV_COMMAND_STATUS, body, 4);
}

/* ---- things that take time on the air ---- */

static void bt_set_timer(Sync3BtState *s)
{
    int64_t next = INT64_MAX;

    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].when) {
            next = MIN(next, s->later[i].when);
        }
    }
    if (next == INT64_MAX) {
        timer_del(&s->timer);
    } else {
        timer_mod(&s->timer, next);
    }
}

static void bt_later(Sync3BtState *s, int ms, uint16_t op, uint8_t code,
                     const uint8_t *data, int len)
{
    for (int i = 0; i < MAX_LATER; i++) {
        if (!s->later[i].when) {
            s->later[i].when = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms;
            s->later[i].op = op;
            s->later[i].len = len;
            s->later[i].data[0] = code;
            memcpy(s->later[i].data + 1, data, len);
            bt_set_timer(s);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "bluetooth: too much at a time\n");
}

/* op 0: all */
static void bt_forget(Sync3BtState *s, uint16_t op)
{
    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].when && (!op || s->later[i].op == op)) {
            s->later[i].when = 0;
        }
    }
    bt_set_timer(s);
}

/* What belongs to the connection, not to a search or to another device */
static void bt_forget_link(Sync3BtState *s)
{
    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].op != OP_INQUIRY && s->later[i].op != OP_NAME &&
            s->later[i].op != OP_CONNECT) {
            s->later[i].when = 0;
        }
    }
    bt_set_timer(s);
}

/* The place in later[] of a name or connection request to a device, or -1 */
static int bt_under_way(Sync3BtState *s, uint16_t op, const uint8_t *address)
{
    /* the event's code, its status, for a connection the handle */
    int at = op == OP_NAME ? 2 : 4;

    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].when && s->later[i].op == op &&
            !memcmp(s->later[i].data + at, address, 6)) {
            return i;
        }
    }
    return -1;
}

/* The request ends with its own event, after the answer to this command. */
static void bt_cancel(Sync3BtState *s, uint16_t op, uint16_t request,
                      const uint8_t *address, uint8_t error)
{
    int i = bt_under_way(s, request, address);

    bt_complete(s, op, i < 0 ? error : OK, address, 6);
    if (i >= 0) {
        s->later[i].data[1] = ERR_NO_CONNECTION;
        s->later[i].when = 0;
        bt_event(s, s->later[i].data[0], s->later[i].data + 1,
                 s->later[i].len);
        bt_set_timer(s);
    }
}

static void bt_connected(Sync3BtState *s)
{
    qemu_log_mask(LOG_UNIMP, "bluetooth: connected\n");
    s->connected = true;
    s->encrypted = false;
    s->policy = lduw_le_p(s->setting[SET_LINK_POLICY]);
    s->supervision = 0x7d00;
    s->acl_len = 0;
    sync3_phone_connected(&s->phone);
}

static void bt_time(void *opaque)
{
    Sync3BtState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    while (true) {
        int next = -1;

        /* after a stall there are several: the earliest first */
        for (int i = 0; i < MAX_LATER; i++) {
            if (s->later[i].when && s->later[i].when <= now &&
                (next < 0 || s->later[i].when < s->later[next].when)) {
                next = i;
            }
        }
        if (next < 0) {
            break;
        }
        s->later[next].when = 0;
        if (s->later[next].op == OP_CONNECT && s->later[next].data[1] == OK) {
            bt_connected(s);
        }
        bt_event(s, s->later[next].data[0], s->later[next].data + 1,
                 s->later[next].len);
    }
    bt_set_timer(s);
}

/* ---- the connection ---- */

/* The telephone's host sends an L2CAP packet; it fits into one ACL packet. */
static void bt_send_acl(void *opaque, const uint8_t *packet, int len)
{
    Sync3BtState *s = opaque;
    uint8_t head[5] = { H4_ACL };

    if (fifo8_num_free(&s->out) < 5 + len) {
        OMAP5_LIMIT("%u bytes wait in the Bluetooth controller, packets are "
                    "lost", fifo8_num_used(&s->out));
        return;
    }
    stw_le_p(head + 1, HANDLE | 2 << 12);   /* the first part */
    stw_le_p(head + 3, len);
    fifo8_push_all(&s->out, head, 5);
    fifo8_push_all(&s->out, packet, len);
    bt_flush(s);
}

static void bt_receive_acl(Sync3BtState *s, const uint8_t *data, int len)
{
    uint16_t head = lduw_le_p(data);
    uint8_t done[5] = { 1, HANDLE, 0, 1, 0 };

    if (!s->connected || (head & 0xfff) != HANDLE) {
        qemu_log_mask(LOG_UNIMP, "bluetooth: packet for no connection\n");
        return;
    }
    bt_event(s, EV_PACKETS_COMPLETED, done, 5);
    data += 4;
    len -= 4;
    if ((head >> 12 & 3) != 1) {            /* 1: goes on */
        s->acl_len = 0;
    } else if (!s->acl_len) {
        return;                             /* its begin is missing */
    }
    if (s->acl_len + len > sizeof(s->acl)) {
        s->acl_len = 0;
        return;
    }
    memcpy(s->acl + s->acl_len, data, len);
    s->acl_len += len;
    if (s->acl_len >= 4 && s->acl_len >= 4 + lduw_le_p(s->acl)) {
        sync3_phone_receive(&s->phone, s->acl, 4 + lduw_le_p(s->acl));
        s->acl_len = 0;
    }
}

/* Events that begin with status and handle */
static void bt_link_event(Sync3BtState *s, int ms, uint16_t op, uint8_t code,
                          uint8_t status, const void *data, int len)
{
    uint8_t body[255] = { status, HANDLE & 0xff, HANDLE >> 8 };

    if (len) {
        memcpy(body + 3, data, len);
    }
    bt_later(s, ms, op, code, body, 3 + len);
}

/* Events that begin with the telephone's address, status before it or not */
static void bt_peer_event(Sync3BtState *s, int ms, uint8_t code, int status,
                          const void *data, int len)
{
    uint8_t body[255] = { status };
    int at = status >= 0;

    memcpy(body + at, peer_address, 6);
    if (len) {
        memcpy(body + at + 6, data, len);
    }
    bt_later(s, ms, OP_AUTHENTICATE, code, body, at + 6 + len);
}

static void bt_authenticated(Sync3BtState *s, int ms, uint8_t status)
{
    bt_link_event(s, ms, OP_AUTHENTICATE, EV_AUTHENTICATED, status, NULL, 0);
}

static void bt_pair_end(Sync3BtState *s, bool yes)
{
    uint8_t key[17];

    qemu_log_mask(LOG_UNIMP, "bluetooth: %s\n", yes ? "paired" :
                  "the car refuses to pair");
    if (!yes) {
        bt_peer_event(s, 10, EV_PAIRED, ERR_AUTHENTICATION, NULL, 0);
        bt_authenticated(s, 20, ERR_AUTHENTICATION);
        return;
    }
    qemu_guest_getrandom_nofail(s->key, sizeof(s->key));
    s->paired = true;
    memcpy(key, s->key, 16);
    key[16] = s->io_capability == NO_INPUT_NO_OUTPUT ? KEY_UNPROVEN
                                                     : KEY_PROVEN;
    bt_peer_event(s, PERSON_MS, EV_PAIRED, OK, NULL, 0);
    bt_peer_event(s, PERSON_MS + 10, EV_LINK_KEY, -1, key, 17);
    bt_authenticated(s, PERSON_MS + 20, OK);
}

/* Answers of the car's host in a pairing: each is for the one telephone. */
static bool bt_pairing(Sync3BtState *s, uint16_t op, const uint8_t *data)
{
    static const uint16_t known[] = {
        OP_KEY, OP_NO_KEY, OP_IO_CAPABILITY, OP_IO_CAPABILITY_NOT, OP_CONFIRM,
        OP_CONFIRM_NOT,
    };
    bool peer = s->connected && !memcmp(data, peer_address, 6);
    uint8_t body[4];
    int i = 0;

    while (i < ARRAY_SIZE(known) && known[i] != op) {
        i++;
    }
    if (i == ARRAY_SIZE(known)) {
        return false;
    }
    bt_complete(s, op, peer ? OK : ERR_NO_CONNECTION, data, 6);
    if (!peer) {
        return true;
    }
    switch (op) {
    case OP_KEY:
        bt_authenticated(s, 50, !s->paired ? ERR_KEY_MISSING :
                         memcmp(data + 6, s->key, 16) ? ERR_AUTHENTICATION
                                                      : OK);
        break;
    case OP_NO_KEY:
        if (s->setting[SET_SIMPLE_PAIRING][0]) {
            bt_peer_event(s, 20, EV_IO_CAPABILITY_REQUEST, -1, NULL, 0);
        } else {
            qemu_log_mask(LOG_UNIMP, "bluetooth: pairing with a PIN is not "
                          "done\n");
            bt_authenticated(s, 20, ERR_NO_PAIRING);
        }
        break;
    case OP_IO_CAPABILITY:
        s->io_capability = data[6];
        /* no data by another way; wants a bond, with proof */
        body[0] = DISPLAY_YES_NO;
        body[1] = 0;
        body[2] = 5;
        bt_peer_event(s, 50, EV_IO_CAPABILITY, -1, body, 3);
        qemu_guest_getrandom_nofail(body, 4);
        stl_le_p(body, (uint32_t)ldl_le_p(body) % 1000000);
        bt_peer_event(s, 300, EV_CONFIRMATION_REQUEST, -1, body, 4);
        break;
    case OP_CONFIRM:
        bt_pair_end(s, true);
        break;
    case OP_IO_CAPABILITY_NOT:
    case OP_CONFIRM_NOT:
        bt_pair_end(s, false);
        break;
    }
    return true;
}

/* ---- settings ---- */

/*
 * What is written with one command and read back with another. "size" without
 * the status; the values at reset are those of the specification.
 */
static const struct {
    uint16_t read, write;
    uint8_t size;
    uint8_t reset[4];
} bt_registers[] = {
    { OP(3, 0x14), OP(3, 0x13), 248 },                  /* local name */
    { OP(3, 0x15), OP(3, 0x16), 2, { 0x00, 0x7d } },    /* accept timeout */
    { OP(3, 0x17), OP(3, 0x18), 2, { 0x00, 0x20 } },    /* page timeout */
    { OP(3, 0x19), OP(3, 0x1a), 1 },                    /* scan enable */
    { OP(3, 0x1b), OP(3, 0x1c), 4, { 0x00, 0x08, 0x12, 0x00 } }, /* page .. */
    { OP(3, 0x1d), OP(3, 0x1e), 4, { 0x00, 0x10, 0x12, 0x00 } }, /* inquiry .. */
    { OP(3, 0x23), OP(3, 0x24), 3 },                    /* class of device */
    { OP(3, 0x25), OP(3, 0x26), 2 },                    /* voice setting */
    { OP(3, 0x44), OP(3, 0x45), 1 },                    /* inquiry mode */
    { OP(3, 0x46), OP(3, 0x47), 1 },                    /* page scan type */
    { OP(3, 0x48), OP(3, 0x49), 1, { 1 } },             /* AFH assessment */
    { OP(3, 0x51), OP(3, 0x52), 241 },                  /* extended response */
    { OP(3, 0x55), OP(3, 0x56), 1 },                    /* simple pairing */
    { OP(3, 0x5a), OP(3, 0x5b), 1 },                    /* erroneous data */
    { OP(2, 0x0e), OP(2, 0x0f), 2 },                    /* link policy */
};
QEMU_BUILD_BUG_ON(ARRAY_SIZE(bt_registers) >
                  ARRAY_SIZE(((Sync3BtState *)0)->setting));

static void bt_reset(Sync3BtState *s)
{
    bt_forget(s, 0);
    s->connected = s->encrypted = false;
    s->acl_len = 0;
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        memset(s->setting[i], 0, bt_registers[i].size);
        memcpy(s->setting[i], bt_registers[i].reset,
               MIN(bt_registers[i].size, 4));
    }
}

static bool bt_register(Sync3BtState *s, uint16_t op, const uint8_t *data,
                        int len)
{
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        if (op == bt_registers[i].read) {
            bt_complete(s, op, OK, s->setting[i], bt_registers[i].size);
            return true;
        }
        if (op == bt_registers[i].write) {
            memcpy(s->setting[i], data, MIN(len, bt_registers[i].size));
            bt_complete(s, op, OK, NULL, 0);
            return true;
        }
    }
    return false;
}

/* ---- commands ---- */

static void bt_inquiry(Sync3BtState *s, const uint8_t *data)
{
    /* one response: address, page scan mode, reserved, class, clock */
    uint8_t body[255] = { 1 };
    uint8_t mode = s->setting[SET_INQUIRY_MODE][0];
    int name = strlen(peer_name);

    memcpy(body + 1, peer_address, 6);
    body[7] = 1;
    if (!mode) {
        memcpy(body + 10, peer_class, 3);
        bt_later(s, 1500, OP_INQUIRY, EV_INQUIRY_RESULT, body, 15);
    } else {
        memcpy(body + 9, peer_class, 3);
        body[14] = (uint8_t)-50;        /* dBm */
        if (mode == 2) {
            body[15] = name + 1;
            body[16] = 9;               /* complete local name */
            memcpy(body + 17, peer_name, name);
        }
        bt_later(s, 1500, OP_INQUIRY,
                 mode == 2 ? EV_INQUIRY_EXTENDED : EV_INQUIRY_RSSI, body,
                 mode == 2 ? 255 : 15);
    }
    body[0] = OK;
    bt_later(s, MAX(data[3], 2) * 1280, OP_INQUIRY, EV_INQUIRY_COMPLETE,
             body, 1);
}

static void bt_name(Sync3BtState *s, const uint8_t *data)
{
    uint8_t body[255] = { OK };

    memcpy(body + 1, data, 6);
    if (!memcmp(data, peer_address, 6)) {
        pstrcpy((char *)body + 7, 248, peer_name);
        bt_later(s, 300, OP_NAME, EV_NAME_COMPLETE, body, 255);
    } else {
        body[0] = ERR_PAGE_TIMEOUT;
        bt_later(s, 5120, OP_NAME, EV_NAME_COMPLETE, body, 255);
    }
}

static void bt_connect(Sync3BtState *s, const uint8_t *data)
{
    uint8_t body[11] = { ERR_PAGE_TIMEOUT, 0, 0 };
    bool peer = !memcmp(data, peer_address, 6);

    memcpy(body + 3, data, 6);
    body[9] = 1;                        /* ACL */
    if (peer) {
        body[0] = OK;
        stw_le_p(body + 1, HANDLE);
    }
    bt_later(s, peer ? 300 : 5120, OP_CONNECT, EV_CONNECTION_COMPLETE, body,
             11);
}

/* chosen: basic rate and EDR with eSCO, AFH, sniff, simple pairing, extended
 * inquiry response; no LE. For the car's controller and for the telephone. */
static const uint8_t bt_features[8] = {
    0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xff, 0x59, 0x83
};

/* Commands for a connection: they begin with its handle. */
static bool bt_link(Sync3BtState *s, uint16_t op, const uint8_t *data)
{
    /* those that are answered at once, the others with a status first */
    static const uint16_t at_once[] = {
        OP_ROLE, OP_POLICY, OP_SET_POLICY, OP_SNIFF_RATE, OP_TX_POWER,
        OP_FLUSH_TIME, OP_SUPERVISION, OP_SET_SUPERVISION, OP_LINK_QUALITY,
        OP_RSSI, OP_KEY_SIZE,
    };
    static const uint16_t with_status[] = {
        OP_DISCONNECT, OP_PACKET_TYPE, OP_AUTHENTICATE, OP_ENCRYPT,
        OP_FEATURES, OP_EXTENDED_FEATURES, OP_VERSION, OP_CLOCK_OFFSET,
        OP_HOLD, OP_SNIFF, OP_SNIFF_END, OP_QOS,
    };
    bool good = s->connected && lduw_le_p(data) == HANDLE;
    uint8_t body[20] = { data[0], data[1] };
    int len = 2;

    for (int i = 0; i < ARRAY_SIZE(at_once); i++) {
        if (op != at_once[i]) {
            continue;
        }
        switch (op) {
        case OP_ROLE:                       /* 0: the car leads */
        case OP_RSSI:                       /* 0: in the best range */
            len = 3;
            break;
        case OP_POLICY:
            stw_le_p(body + 2, s->policy);
            len = 4;
            break;
        case OP_SET_POLICY:
            s->policy = good ? lduw_le_p(data + 2) : s->policy;
            break;
        case OP_FLUSH_TIME:                 /* 0: never */
            len = 4;
            break;
        case OP_SUPERVISION:
            stw_le_p(body + 2, s->supervision);
            len = 4;
            break;
        case OP_SET_SUPERVISION:
            s->supervision = good ? lduw_le_p(data + 2) : s->supervision;
            break;
        case OP_TX_POWER:                   /* chosen: 4 dBm */
            body[2] = 4;
            len = 3;
            break;
        case OP_LINK_QUALITY:
            body[2] = 255;
            len = 3;
            break;
        case OP_KEY_SIZE:
            body[2] = 16;
            len = 3;
            break;
        }
        bt_complete(s, op, good ? OK : ERR_NO_CONNECTION, body, len);
        return true;
    }
    for (int i = 0; i < ARRAY_SIZE(with_status); i++) {
        if (op == with_status[i]) {
            break;
        }
        if (i == ARRAY_SIZE(with_status) - 1) {
            return false;
        }
    }
    bt_status(s, op, good ? OK : ERR_NO_CONNECTION);
    if (!good) {
        return true;
    }
    switch (op) {
    case OP_DISCONNECT:
        qemu_log_mask(LOG_UNIMP, "bluetooth: the car disconnects\n");
        bt_forget_link(s);
        s->connected = s->encrypted = false;
        body[0] = ERR_DISCONNECTED;
        bt_link_event(s, 50, op, EV_DISCONNECTED, OK, body, 1);
        break;
    case OP_PACKET_TYPE:
        bt_link_event(s, 20, op, EV_PACKET_TYPE, OK, data + 2, 2);
        break;
    case OP_AUTHENTICATE:
        bt_peer_event(s, 20, EV_LINK_KEY_REQUEST, -1, NULL, 0);
        break;
    case OP_ENCRYPT:
        s->encrypted = data[2];
        bt_link_event(s, 30, op, EV_ENCRYPTION, OK, data + 2, 1);
        break;
    case OP_FEATURES:
        bt_link_event(s, 20, op, EV_FEATURES, OK, bt_features, 8);
        break;
    case OP_EXTENDED_FEATURES:
        body[0] = data[2];
        body[1] = 1;
        memset(body + 2, 0, 8);
        if (data[2] == 0) {
            memcpy(body + 2, bt_features, 8);
        } else if (data[2] == 1) {
            body[2] = 1;                    /* its host pairs simply, too */
        }
        bt_link_event(s, 20, op, EV_EXTENDED_FEATURES, OK, body, 10);
        break;
    case OP_VERSION: {
        /* 4.2; the maker is chosen: 0xffff, "for tests" */
        static const uint8_t version[] = { 8, 0xff, 0xff, 0, 0 };

        bt_link_event(s, 20, op, EV_VERSION, OK, version, 5);
        break;
    }
    case OP_CLOCK_OFFSET:
        memset(body, 0, 2);
        bt_link_event(s, 20, op, EV_CLOCK_OFFSET, OK, body, 2);
        break;
    case OP_HOLD:
    case OP_SNIFF:
    case OP_SNIFF_END:
        body[0] = op == OP_HOLD ? 1 : op == OP_SNIFF ? 2 : 0;
        memcpy(body + 1, data + 2, 2);      /* the longest interval */
        if (!body[0]) {
            memset(body + 1, 0, 2);
        }
        bt_link_event(s, 50, op, EV_MODE_CHANGE, OK, body, 3);
        break;
    case OP_QOS:
        bt_link_event(s, 20, op, EV_QOS, OK, data + 2, 18);
        break;
    }
    return true;
}

static bool bt_information(Sync3BtState *s, uint16_t op, const uint8_t *data)
{
    switch (op) {
    case OP(4, 0x01): {
        /* version 4.2 (data sheet of the WL18xx modules), maker TI; the
         * revisions are chosen */
        static const uint8_t version[] = { 8, 0, 0, 8, 0x0d, 0, 0, 0 };

        bt_complete(s, op, OK, version, sizeof(version));
        return true;
    }
    case OP(4, 0x02): {
        uint8_t commands[64];

        memset(commands, 0xff, 32);     /* chosen: all of the older ones */
        memset(commands + 32, 0, 32);
        bt_complete(s, op, OK, commands, sizeof(commands));
        return true;
    }
    case OP(4, 0x03):
    case OP(4, 0x04): {
        uint8_t page[10] = { data[0], 1 };

        if (op == OP(4, 0x03)) {
            bt_complete(s, op, OK, bt_features, 8);
            return true;
        }
        if (page[0] == 0) {
            memcpy(page + 2, bt_features, 8);
        } else if (page[0] == 1) {
            page[2] = 1;                /* simple pairing on the host's side */
        }
        bt_complete(s, op, OK, page, sizeof(page));
        return true;
    }
    case OP(4, 0x05): {
        /* chosen: ACL 1021 bytes, SCO 180 bytes, 4 packets each */
        static const uint8_t buffers[] = { 0xfd, 0x03, 180, 4, 0, 4, 0 };

        bt_complete(s, op, OK, buffers, sizeof(buffers));
        return true;
    }
    case OP(4, 0x09):
        bt_complete(s, op, OK, own_address, 6);
        return true;
    case OP(3, 0x58): {
        static const uint8_t power[] = { 0 };

        bt_complete(s, op, OK, power, 1);
        return true;
    }
    case OP(3, 0x38): {
        static const uint8_t access_codes[] = { 2 };

        bt_complete(s, op, OK, access_codes, 1);
        return true;
    }
    case OP(3, 0x12):                   /* delete stored link keys: none */
        bt_complete(s, op, OK, (uint8_t[]) { 0, 0 }, 2);
        return true;
    }
    return false;
}

static void bt_command(Sync3BtState *s, uint16_t op, const uint8_t *data,
                       int len)
{
    static const uint16_t accepted[] = {
        /* event mask and filter, flow control, buffer sizes, access codes,
         * AFH channels, transmit power, event mask 2, link supervision */
        OP(3, 0x01), OP(3, 0x05), OP(3, 0x31), OP(3, 0x33), OP(3, 0x3a),
        OP(3, 0x3f), OP(3, 0x59), OP(3, 0x63),
    };
    uint8_t zero[256] = { 0 };

    memcpy(zero, data, len);            /* short commands read as zero */
    data = zero;
    if (op != OP_RESET && op >> 10 != 0x3f) {
        qemu_log_mask(LOG_UNIMP, "bluetooth: command %04x, %d bytes\n", op,
                      len);
    }
    if (bt_register(s, op, data, len) || bt_information(s, op, data) ||
        bt_link(s, op, data) || bt_pairing(s, op, data)) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(accepted); i++) {
        if (op == accepted[i]) {
            bt_complete(s, op, OK, NULL, 0);
            return;
        }
    }
    switch (op) {
    case OP_RESET:
        qemu_log_mask(LOG_UNIMP, "bluetooth: reset\n");
        bt_reset(s);
        bt_complete(s, op, OK, NULL, 0);
        return;
    case OP_VENDOR_STATUS:
        bt_complete(s, op, OK, rom_version, sizeof(rom_version));
        return;
    case OP_INQUIRY:
        bt_status(s, op, OK);
        bt_inquiry(s, data);
        return;
    case OP_INQUIRY_CANCEL:
        bt_forget(s, OP_INQUIRY);
        bt_complete(s, op, OK, NULL, 0);
        return;
    case OP_NAME:
        bt_status(s, op, OK);
        bt_name(s, data);
        return;
    case OP_CONNECT:
        if ((s->connected && !memcmp(data, peer_address, 6)) ||
            bt_under_way(s, OP_CONNECT, data) >= 0) {
            bt_status(s, op, ERR_EXISTS);
            return;
        }
        bt_status(s, op, OK);
        bt_connect(s, data);
        return;
    case OP_ROLE_SWITCH:                /* the telephone wants to stay */
        bt_status(s, op, ERR_ROLE_SWITCH);
        return;
    case OP_NAME_CANCEL:
        bt_cancel(s, op, OP_NAME, data, ERR_PARAMETER);
        return;
    case OP_CONNECT_CANCEL:
        bt_cancel(s, op, OP_CONNECT, data,
                  s->connected && !memcmp(data, peer_address, 6) ?
                  ERR_EXISTS : ERR_NO_CONNECTION);
        return;
    }
    if (op >> 10 == 0x3f) {
        /* the driver's script: patches and settings of the radio, which the
         * script itself expects to be answered like this. A script has some
         * hundred of them. */
        if (s->vendor_logged < VENDOR_LOG_MAX) {
            qemu_log_mask(LOG_UNIMP, "bluetooth: vendor command %04x, %d "
                          "bytes, answered but not done%s\n", op, len,
                          ++s->vendor_logged < VENDOR_LOG_MAX ? "" :
                          "; no more of these are logged");
        }
        bt_complete(s, op, OK, NULL, 0);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "bluetooth: command %04x is not known\n", op);
    if (op >> 10 == 1 || op >> 10 == 2) {
        bt_status(s, op, ERR_UNKNOWN_COMMAND);
    } else {
        bt_complete(s, op, ERR_UNKNOWN_COMMAND, NULL, 0);
    }
}

/* ---- from the driver ---- */

/* Length of the packet that begins in s->in, 0: more bytes needed, -1: none */
static int bt_packet_length(Sync3BtState *s)
{
    switch (s->in[0]) {
    case H4_COMMAND:
    case H4_SCO:
        return s->in_len < 4 ? 0 : 4 + s->in[3];
    case H4_ACL:
        return s->in_len < 5 ? 0 : 5 + lduw_le_p(s->in + 3);
    case H4_FM:
        return s->in_len < 2 ? 0 : 2 + s->in[1];
    case H4_GPS:
        return s->in_len < 4 ? 0 : 4 + lduw_le_p(s->in + 2);
    }
    return -1;
}

static int bt_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    Sync3BtState *s = SYNC3_BLUETOOTH(chr);

    for (int i = 0; i < len; i++) {
        int need;

        s->in[s->in_len++] = buf[i];
        need = bt_packet_length(s);
        if (need < 0) {
            qemu_log_mask(LOG_UNIMP, "bluetooth: byte %02x is no packet\n",
                          s->in[0]);
            s->in_len = 0;
        } else if (need && s->in_len >= need) {
            if (s->in[0] == H4_COMMAND) {
                bt_command(s, lduw_le_p(s->in + 1), s->in + 4, s->in[3]);
            } else if (s->in[0] == H4_ACL) {
                bt_receive_acl(s, s->in + 1, need - 1);
            } else {
                qemu_log_mask(LOG_UNIMP, "bluetooth: packet of type %d, %d "
                              "bytes, is not used\n", s->in[0], need);
            }
            s->in_len = 0;
        }
    }
    return len;
}

/* The unit's supply goes off and on: the chip's too, but not the telephone's */
void sync3_bluetooth_reset(Chardev *chr)
{
    Sync3BtState *s = SYNC3_BLUETOOTH(chr);

    bt_reset(s);
    s->in_len = 0;
    s->vendor_logged = 0;
    fifo8_reset(&s->out);
}

static void bt_accept_input(Chardev *chr)
{
    bt_flush(SYNC3_BLUETOOTH(chr));
}

static void bt_init(Object *obj)
{
    Sync3BtState *s = SYNC3_BLUETOOTH(obj);

    fifo8_create(&s->out, 16384);
    s->phone.send = bt_send_acl;
    s->phone.opaque = s;
    timer_init_ms(&s->timer, QEMU_CLOCK_VIRTUAL, bt_time, s);
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        s->setting[i] = g_malloc0(bt_registers[i].size);
    }
    bt_reset(s);
}

static void bt_finalize(Object *obj)
{
    Sync3BtState *s = SYNC3_BLUETOOTH(obj);

    timer_del(&s->timer);
    fifo8_destroy(&s->out);
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        g_free(s->setting[i]);
    }
}

static void bt_class_init(ObjectClass *oc, void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = bt_chr_write;
    cc->chr_accept_input = bt_accept_input;
}

static const TypeInfo bt_info = {
    .name = TYPE_SYNC3_BLUETOOTH,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(Sync3BtState),
    .instance_init = bt_init,
    .instance_finalize = bt_finalize,
    .class_init = bt_class_init,
};

static void bt_register_types(void)
{
    type_register_static(&bt_info);
}

type_init(bt_register_types)
