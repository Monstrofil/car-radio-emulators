/*
 * Bluetooth half of a Broadcom BCM4339: an HCI controller behind a UART (H4).
 *
 * It is in a virtual room, alone or with one invented telephone, whose host is in
 * bt_phone.c. That one can be found, tells its name, accepts one connection and
 * pairs by secure simple pairing; the person who holds it always says yes, and
 * taps the car in the telephone's list whenever the car lets itself be found. Its
 * link keys and the six digits are results of an exchange between two controllers.
 * Both are in here, so they are random numbers. A page to anybody else times out.
 * Nothing here reaches a radio or an adapter of the host. The controller has no
 * Bluetooth LE, which the real chip has, and says so in its features.
 *
 * Commands, events and values at reset are those of the Bluetooth Core
 * Specification, volume 4, part E; most of this comes from the controller of the
 * Ford Sync 3 machine (sync3_bluetooth.c). Broadcom's own commands are those that
 * Linux (drivers/bluetooth/btbcm.c, hci_bcm.c) and Wireshark
 * (packet-bthci_vendor_broadcom.c) know; the file with the chip's
 * patches consists of two of them, fc4c and fc4e. The patches themselves are
 * taken and not looked at. A command that is not known fails, and is logged.
 *
 * Chosen, as no chip was read: its features, buffers and supported commands, and
 * its version, which is that of the BCM4335C0 in Linux' table, a sister chip.
 *
 * Copyright (c) 2026 vp4r project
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
#include "qapi/error.h"
#include "hw/irq.h"
#include "bcm4339_bt.h"
#include "bt_phone.h"

OBJECT_DECLARE_SIMPLE_TYPE(Bcm4339BtState, BCM4339_BT)

enum { H4_COMMAND = 1, H4_ACL, H4_SCO, H4_EVENT };
enum {
    EV_INQUIRY_COMPLETE = 0x01, EV_INQUIRY_RESULT = 0x02,
    EV_CONNECTION_COMPLETE = 0x03, EV_CONNECTION_REQUEST = 0x04,
    EV_DISCONNECTED = 0x05,
    EV_AUTHENTICATED = 0x06, EV_NAME_COMPLETE = 0x07, EV_ENCRYPTION = 0x08,
    EV_FEATURES = 0x0b, EV_VERSION = 0x0c, EV_QOS = 0x0d,
    EV_COMMAND_COMPLETE = 0x0e, EV_COMMAND_STATUS = 0x0f,
    EV_PACKETS_COMPLETED = 0x13, EV_MODE_CHANGE = 0x14,
    EV_LINK_KEY_REQUEST = 0x17, EV_LINK_KEY = 0x18, EV_CLOCK_OFFSET = 0x1c,
    EV_PACKET_TYPE = 0x1d, EV_INQUIRY_RSSI = 0x22, EV_EXTENDED_FEATURES = 0x23,
    EV_INQUIRY_EXTENDED = 0x2f, EV_IO_CAPABILITY_REQUEST = 0x31,
    EV_IO_CAPABILITY = 0x32, EV_CONFIRMATION_REQUEST = 0x33, EV_PAIRED = 0x36,
};

#define OK                  0x00
#define ERR_UNKNOWN_COMMAND 0x01
#define ERR_NO_CONNECTION   0x02
#define ERR_PAGE_TIMEOUT    0x04
#define ERR_AUTHENTICATION  0x05
#define ERR_KEY_MISSING     0x06
#define ERR_EXISTS          0x0b
#define ERR_PARAMETERS      0x12
#define ERR_DISCONNECTED    0x16            /* by this side */
#define ERR_NO_PAIRING      0x18            /* not allowed */
#define ERR_ROLE_SWITCH     0x21            /* not allowed */

#define OP(group, command)  ((group) << 10 | (command))
#define OP_INQUIRY          OP(1, 0x01)
#define OP_INQUIRY_CANCEL   OP(1, 0x02)
#define OP_CONNECT          OP(1, 0x05)
#define OP_CONNECT_CANCEL   OP(1, 0x08)
#define OP_NAME             OP(1, 0x19)
#define OP_NAME_CANCEL      OP(1, 0x1a)
#define OP_DISCONNECT       OP(1, 0x06)
#define OP_ACCEPT           OP(1, 0x09)
#define OP_REJECT           OP(1, 0x0a)
#define OP_KEY              OP(1, 0x0b)
#define OP_NO_KEY           OP(1, 0x0c)
#define OP_PACKET_TYPE      OP(1, 0x0f)
#define OP_AUTHENTICATE     OP(1, 0x11)
#define OP_ENCRYPT          OP(1, 0x13)
#define OP_PEER_FEATURES    OP(1, 0x1b)
#define OP_EXTENDED_FEATURES OP(1, 0x1c)
#define OP_PEER_VERSION     OP(1, 0x1d)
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
#define OP_RESET            OP(3, 0x03)
#define OP_SCANS            OP(3, 0x1a)
#define SCAN_INQUIRY        1               /* the car can be found */
#define SCAN_PAGE           2               /* and connected */
#define OP_TX_POWER         OP(3, 0x2d)
#define OP_FLUSH_TIME       OP(3, 0x28)
#define OP_SUPERVISION      OP(3, 0x36)
#define OP_SET_SUPERVISION  OP(3, 0x37)
#define OP_LINK_QUALITY     OP(5, 0x03)
#define OP_RSSI             OP(5, 0x05)
#define OP_KEY_SIZE         OP(5, 0x08)
#define OP_DELETE_KEYS      OP(3, 0x12)
#define OP_ACCESS_CODES     OP(3, 0x38)
#define OP_INQUIRY_POWER    OP(3, 0x58)
#define OP_VERSION          OP(4, 0x01)
#define OP_COMMANDS         OP(4, 0x02)
#define OP_FEATURES         OP(4, 0x03)
#define OP_MORE_FEATURES    OP(4, 0x04)
#define OP_BUFFERS          OP(4, 0x05)
#define OP_ADDRESS          OP(4, 0x09)

/* Broadcom's */
#define OP_SET_ADDRESS      OP(0x3f, 0x01)
#define OP_SET_BAUD_RATE    OP(0x3f, 0x18)
#define OP_SCO_PCM          OP(0x3f, 0x1c)
#define OP_PCM_FORMAT       OP(0x3f, 0x1e)
#define OP_SLEEP_MODE       OP(0x3f, 0x27)
#define OP_MINIDRIVER       OP(0x3f, 0x2e)
#define OP_UART_CLOCK       OP(0x3f, 0x45)
#define OP_WRITE_RAM        OP(0x3f, 0x4c)
#define OP_LAUNCH_RAM       OP(0x3f, 0x4e)
#define OP_ACL_PRIORITY     OP(0x3f, 0x57)
#define OP_I2S_PCM          OP(0x3f, 0x6d)
#define OP_WIDE_BAND_SPEECH OP(0x3f, 0x7e)

#define OUT_BYTES           16384
#define PACKET_MAX          (1 + 4 + 65535)
#define MAX_LATER           16              /* events that wait for their time */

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
#define FIND_MS             5000            /* chosen: until the car is found */
#define TELEPHONE           0               /* no event: the telephone's host goes on */

/*
 * Chosen: basic rate and EDR with eSCO, AFH, sniff, simple pairing, extended
 * inquiry response; no LE. For the car's controller and for the telephone.
 */
static const uint8_t bt_features[8] = {
    0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xff, 0x59, 0x83
};

/*
 * What is written with one command and read back with another; "size" without
 * the status, "reset" its first bytes
 */
static const struct {
    uint16_t read, write;
    uint8_t size, reset[4];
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
#define REGISTER_BYTES 248
/* places in this table */
#define SET_INQUIRY_MODE    8
#define SET_SIMPLE_PAIRING  12
#define SET_LINK_POLICY     14

struct Bcm4339BtState {
    Chardev parent_obj;
    bool on, cts;                       /* levels of the pins; cts: may send */
    Fifo8 out;
    uint8_t in[PACKET_MAX];
    uint32_t in_length;
    uint8_t setting[ARRAY_SIZE(bt_registers)][REGISTER_BYTES];
    uint8_t address[6];                 /* lowest byte first */
    uint32_t patched;                   /* bytes since power came */
    QEMUTimer timer;
    struct {
        int64_t when;                   /* 0: free */
        uint16_t op;                    /* that it belongs to */
        int len;
        uint8_t data[256];              /* code and parameters */
    } later[MAX_LATER];

    bool company;                       /* the telephone is in the room */
    bool calls;                         /* it asks for a connection */
    bool leads;                         /* it began the connection */
    bool pairs;                         /* it began the pairing */
    bool connected, encrypted, paired;
    uint8_t key[16];                    /* of the pairing, if paired */
    uint8_t io_capability;              /* of the car */
    uint16_t policy, supervision;
    uint8_t acl[4 + 65536];             /* an L2CAP packet that is put together */
    int acl_len;
    BtPhone phone;
};

/* ---- to the UART ---- */

static void bt_flush(Bcm4339BtState *s)
{
    while (s->cts && !fifo8_is_empty(&s->out)) {
        int room = qemu_chr_be_can_write(CHARDEV(s));
        const uint8_t *data;
        uint32_t n;

        if (room <= 0) {
            return;
        }
        data = fifo8_pop_bufptr(&s->out, MIN(room, fifo8_num_used(&s->out)),
                                &n);
        qemu_chr_be_write(CHARDEV(s), (uint8_t *)data, n);
    }
}

static void bt_event(Bcm4339BtState *s, uint8_t code, const void *data,
                     uint8_t length)
{
    if (fifo8_num_free(&s->out) < 3 + length) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm4339: nobody takes its events, one "
                      "is lost\n");
        return;
    }
    fifo8_push(&s->out, H4_EVENT);
    fifo8_push(&s->out, code);
    fifo8_push(&s->out, length);
    fifo8_push_all(&s->out, data, length);
    bt_flush(s);
}

static void bt_complete(Bcm4339BtState *s, uint16_t op, uint8_t status,
                        const void *data, int length)
{
    uint8_t body[255] = { 1, op, op >> 8, status };

    assert(length <= sizeof(body) - 4);
    if (length) {
        memcpy(body + 4, data, length);
    }
    bt_event(s, EV_COMMAND_COMPLETE, body, 4 + length);
}

static void bt_status(Bcm4339BtState *s, uint16_t op, uint8_t status)
{
    uint8_t body[4] = { status, 1, op, op >> 8 };

    bt_event(s, EV_COMMAND_STATUS, body, sizeof(body));
}

/* ---- things that take time on the air ---- */

static void bt_set_timer(Bcm4339BtState *s)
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

static void bt_later(Bcm4339BtState *s, int ms, uint16_t op, uint8_t code,
                     const uint8_t *data, int len)
{
    for (int i = 0; i < MAX_LATER; i++) {
        if (!s->later[i].when) {
            s->later[i].when = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms;
            s->later[i].op = op;
            s->later[i].len = len;
            s->later[i].data[0] = code;
            if (len) {
                memcpy(s->later[i].data + 1, data, len);
            }
            bt_set_timer(s);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "bcm4339: too much at a time\n");
}

/* op 0: all */
static bool bt_forget(Bcm4339BtState *s, uint16_t op)
{
    bool any = false;

    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].when && (!op || s->later[i].op == op)) {
            s->later[i].when = 0;
            any = true;
        }
    }
    bt_set_timer(s);
    return any;
}

static void bt_time(void *opaque)
{
    Bcm4339BtState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    for (;;) {
        int first = -1;

        for (int i = 0; i < MAX_LATER; i++) {
            if (s->later[i].when && s->later[i].when <= now &&
                (first < 0 || s->later[i].when < s->later[first].when)) {
                first = i;
            }
        }
        if (first < 0) {
            break;
        }
        s->later[first].when = 0;
        if (s->later[first].data[0] == TELEPHONE) {
            bt_phone_continue(&s->phone, s->later[first].data[1]);
        } else {
            bt_event(s, s->later[first].data[0], s->later[first].data + 1,
                     s->later[first].len);
        }
    }
    bt_set_timer(s);
}

static void bt_phone_wait(void *opaque, int ms, int step)
{
    uint8_t body = step;

    bt_later(opaque, ms, OP_ENCRYPT, TELEPHONE, &body, 1);
}

/* ---- the connection ---- */

/* The telephone's host sends an L2CAP packet; it fits into one ACL packet. */
static void bt_send_acl(void *opaque, const uint8_t *packet, int len)
{
    Bcm4339BtState *s = opaque;
    uint8_t head[5] = { H4_ACL };

    if (fifo8_num_free(&s->out) < 5 + len) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm4339: nobody takes its packets, "
                      "one is lost\n");
        return;
    }
    stw_le_p(head + 1, HANDLE | 2 << 12);   /* the first part */
    stw_le_p(head + 3, len);
    fifo8_push_all(&s->out, head, 5);
    fifo8_push_all(&s->out, packet, len);
    bt_flush(s);
}

static void bt_receive_acl(Bcm4339BtState *s, const uint8_t *data, int len)
{
    uint16_t head = lduw_le_p(data);
    uint8_t done[5] = { 1, HANDLE, 0, 1, 0 };

    if (!s->connected || (head & 0xfff) != HANDLE) {
        qemu_log_mask(LOG_UNIMP, "bcm4339: packet for no connection\n");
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
        bt_phone_receive(&s->phone, s->acl, 4 + lduw_le_p(s->acl));
        s->acl_len = 0;
    }
}

/* Events that begin with status and handle */
static void bt_link_event(Bcm4339BtState *s, int ms, uint16_t op, uint8_t code,
                          uint8_t status, const void *data, int len)
{
    uint8_t body[255] = { status, HANDLE & 0xff, HANDLE >> 8 };

    if (len) {
        memcpy(body + 3, data, len);
    }
    bt_later(s, ms, op, code, body, 3 + len);
}

/* Events that begin with the telephone's address, status before it or not */
static void bt_peer_event(Bcm4339BtState *s, int ms, uint8_t code, int status,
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

/* Only the side that began is told. */
static void bt_authenticated(Bcm4339BtState *s, int ms, uint8_t status)
{
    if (s->pairs) {
        return;
    }
    bt_link_event(s, ms, OP_AUTHENTICATE, EV_AUTHENTICATED, status, NULL, 0);
}

static void bt_pair_end(Bcm4339BtState *s, bool yes)
{
    uint8_t key[17];

    qemu_log_mask(LOG_UNIMP, "bcm4339: %s\n", yes ? "paired" :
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
    if (s->pairs) {
        s->encrypted = true;                /* the telephone goes on */
        bt_link_event(s, PERSON_MS + 40, OP_ENCRYPT, EV_ENCRYPTION, OK, "\1", 1);
        bt_phone_wait(s, PERSON_MS + 1000, STEP_LOOK);
        s->pairs = false;
    }
}

/* What the telephone can do: no data by another way; wants a bond, with proof */
static void bt_peer_capability(Bcm4339BtState *s, int ms)
{
    static const uint8_t body[3] = { DISPLAY_YES_NO, 0, 5 };

    bt_peer_event(s, ms, EV_IO_CAPABILITY, -1, body, 3);
}

/* Answers of the car's host in a pairing: each is for the one telephone. */
static bool bt_pairing(Bcm4339BtState *s, uint16_t op, const uint8_t *data)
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
            qemu_log_mask(LOG_UNIMP, "bcm4339: pairing with a PIN is not "
                          "done\n");
            bt_authenticated(s, 20, ERR_NO_PAIRING);
        }
        break;
    case OP_IO_CAPABILITY:
        s->io_capability = data[6];
        if (!s->pairs) {
            bt_peer_capability(s, 50);
        }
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

static void bt_inquiry(Bcm4339BtState *s, const uint8_t *data)
{
    /* one response: address, page scan mode, reserved, class, clock */
    uint8_t body[255] = { 1 };
    uint8_t mode = s->setting[SET_INQUIRY_MODE][0];
    int name = strlen(peer_name);

    memcpy(body + 1, peer_address, 6);
    body[7] = 1;
    if (!s->company) {
        ;                               /* nobody answers */
    } else if (!mode) {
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

static void bt_name(Bcm4339BtState *s, const uint8_t *data)
{
    uint8_t body[255] = { OK };

    memcpy(body + 1, data, 6);
    if (s->company && !memcmp(data, peer_address, 6)) {
        pstrcpy((char *)body + 7, 248, peer_name);
        bt_later(s, 300, OP_NAME, EV_NAME_COMPLETE, body, 255);
    } else {
        body[0] = ERR_PAGE_TIMEOUT;
        bt_later(s, 5120, OP_NAME, EV_NAME_COMPLETE, body, 255);
    }
}

static void bt_connected(Bcm4339BtState *s, bool by_telephone)
{
    qemu_log_mask(LOG_UNIMP, "bcm4339: connected%s\n",
                  by_telephone ? " by the telephone" : "");
    s->connected = true;
    s->leads = s->pairs = by_telephone;
    s->calls = s->encrypted = false;
    s->policy = lduw_le_p(s->setting[SET_LINK_POLICY]);
    s->supervision = 0x7d00;
    s->acl_len = 0;
    bt_phone_connected(&s->phone);
}

/* Somebody with the telephone in hand looks for the car, and taps its name. */
static void bt_scans(Bcm4339BtState *s, uint8_t scans)
{
    uint8_t body[10];

    qemu_log_mask(LOG_UNIMP, "bcm4339: the car can%s be found and can%s be "
                  "connected\n", scans & SCAN_INQUIRY ? "" : "not",
                  scans & SCAN_PAGE ? "" : "not");
    if ((scans & (SCAN_INQUIRY | SCAN_PAGE)) != (SCAN_INQUIRY | SCAN_PAGE)) {
        s->calls = s->calls && !bt_forget(s, OP_SCANS);
    } else if (s->company && !s->connected && !s->calls) {
        s->calls = true;
        memcpy(body, peer_address, 6);
        memcpy(body + 6, peer_class, 3);
        body[9] = 1;                        /* ACL */
        bt_later(s, FIND_MS, OP_SCANS, EV_CONNECTION_REQUEST, body, 10);
    }
}

/* The car's host about the telephone's call */
static bool bt_called(Bcm4339BtState *s, uint16_t op, const uint8_t *data)
{
    uint8_t body[11] = { OK, HANDLE & 0xff, HANDLE >> 8 };

    if (op != OP_ACCEPT && op != OP_REJECT) {
        return false;
    }
    if (!s->calls || memcmp(data, peer_address, 6)) {
        bt_status(s, op, ERR_NO_CONNECTION);
        return true;
    }
    bt_status(s, op, OK);
    memcpy(body + 3, data, 6);
    body[9] = 1;                            /* ACL */
    if (op == OP_REJECT) {
        qemu_log_mask(LOG_UNIMP, "bcm4339: the car rejects the telephone\n");
        s->calls = false;
        body[0] = data[6];
        stw_le_p(body + 1, 0);
        bt_later(s, 50, OP_CONNECT, EV_CONNECTION_COMPLETE, body, 11);
        return true;
    }
    bt_connected(s, true);
    bt_later(s, 300, OP_CONNECT, EV_CONNECTION_COMPLETE, body, 11);
    if (s->setting[SET_SIMPLE_PAIRING][0]) {
        bt_peer_capability(s, 800);
        bt_peer_event(s, 801, EV_IO_CAPABILITY_REQUEST, -1, NULL, 0);
    } else {
        qemu_log_mask(LOG_UNIMP, "bcm4339: pairing with a PIN is not done\n");
    }
    return true;
}

static void bt_connect(Bcm4339BtState *s, const uint8_t *data)
{
    uint8_t body[11] = { ERR_PAGE_TIMEOUT, 0, 0 };
    bool peer = s->company && !memcmp(data, peer_address, 6);

    memcpy(body + 3, data, 6);
    body[9] = 1;                        /* ACL */
    if (peer) {
        bt_connected(s, false);
        body[0] = OK;
        stw_le_p(body + 1, HANDLE);
    }
    bt_later(s, peer ? 300 : 5120, OP_CONNECT, EV_CONNECTION_COMPLETE, body,
             11);
}

/* Commands for a connection: they begin with its handle. */
static bool bt_link(Bcm4339BtState *s, uint16_t op, const uint8_t *data)
{
    /* those that are answered at once, the others with a status first */
    static const uint16_t at_once[] = {
        OP_ROLE, OP_POLICY, OP_SET_POLICY, OP_SNIFF_RATE, OP_TX_POWER,
        OP_FLUSH_TIME, OP_SUPERVISION, OP_SET_SUPERVISION, OP_LINK_QUALITY,
        OP_RSSI, OP_KEY_SIZE,
    };
    static const uint16_t with_status[] = {
        OP_DISCONNECT, OP_PACKET_TYPE, OP_AUTHENTICATE, OP_ENCRYPT,
        OP_PEER_FEATURES, OP_EXTENDED_FEATURES, OP_PEER_VERSION, OP_CLOCK_OFFSET,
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
            body[2] = s->leads;
            len = 3;
            break;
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
        qemu_log_mask(LOG_UNIMP, "bcm4339: the car disconnects\n");
        bt_forget(s, 0);
        s->connected = s->encrypted = false;
        body[0] = ERR_DISCONNECTED;
        bt_link_event(s, 50, op, EV_DISCONNECTED, OK, body, 1);
        break;
    case OP_PACKET_TYPE:
        bt_link_event(s, 20, op, EV_PACKET_TYPE, OK, data + 2, 2);
        break;
    case OP_AUTHENTICATE:
        s->pairs = false;
        bt_peer_event(s, 20, EV_LINK_KEY_REQUEST, -1, NULL, 0);
        break;
    case OP_ENCRYPT:
        s->encrypted = data[2];
        bt_link_event(s, 30, op, EV_ENCRYPTION, OK, data + 2, 1);
        break;
    case OP_PEER_FEATURES:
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
    case OP_PEER_VERSION: {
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

/* ---- commands ---- */

static void bt_restart(Bcm4339BtState *s)
{
    bt_forget(s, 0);
    s->calls = s->connected = s->encrypted = false;
    s->acl_len = 0;
    memset(s->setting, 0, sizeof(s->setting));
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        memcpy(s->setting[i], bt_registers[i].reset,
               MIN(bt_registers[i].size, sizeof(bt_registers[i].reset)));
    }
}

static bool bt_register(Bcm4339BtState *s, uint16_t op, const uint8_t *data,
                        int length)
{
    for (int i = 0; i < ARRAY_SIZE(bt_registers); i++) {
        if (op == bt_registers[i].read) {
            bt_complete(s, op, OK, s->setting[i], bt_registers[i].size);
            return true;
        }
        if (op == bt_registers[i].write) {
            memcpy(s->setting[i], data, MIN(length, bt_registers[i].size));
            bt_complete(s, op, OK, NULL, 0);
            if (op == OP_SCANS) {
                bt_scans(s, data[0]);
            }
            return true;
        }
    }
    return false;
}

static bool bt_information(Bcm4339BtState *s, uint16_t op, const uint8_t *data)
{
    /* 4.0, maker 15 (Broadcom), subversion 6109 */
    static const uint8_t version[] = { 6, 0, 0, 6, 15, 0, 0x09, 0x61 };
    /* ACL 1021 bytes, SCO 64 bytes; packets of each */
    static const uint8_t buffers[] = { 0xfd, 0x03, 64, 8, 0, 1, 0 };
    uint8_t body[64] = { 0 };

    switch (op) {
    case OP_VERSION:
        bt_complete(s, op, OK, version, sizeof(version));
        return true;
    case OP_COMMANDS:
        memset(body, 0xff, 24);         /* those before LE came */
        bt_complete(s, op, OK, body, 64);
        return true;
    case OP_FEATURES:
        bt_complete(s, op, OK, bt_features, sizeof(bt_features));
        return true;
    case OP_MORE_FEATURES:
        body[0] = data[0];
        body[1] = 1;
        if (data[0] == 0) {
            memcpy(body + 2, bt_features, sizeof(bt_features));
        } else if (data[0] == 1) {
            body[2] = s->setting[SET_SIMPLE_PAIRING][0];    /* the host pairs simply */
        }
        bt_complete(s, op, OK, body, 10);
        return true;
    case OP_BUFFERS:
        bt_complete(s, op, OK, buffers, sizeof(buffers));
        return true;
    case OP_ADDRESS:
        bt_complete(s, op, OK, s->address, 6);
        return true;
    case OP_INQUIRY_POWER:
        bt_complete(s, op, OK, body, 1);
        return true;
    case OP_ACCESS_CODES:
        body[0] = 1;
        bt_complete(s, op, OK, body, 1);
        return true;
    case OP_DELETE_KEYS:                /* it has none */
        bt_complete(s, op, OK, body, 2);
        return true;
    }
    return false;
}

static bool bt_broadcom(Bcm4339BtState *s, uint16_t op, const uint8_t *data,
                        int length)
{
    switch (op) {
    case OP_SET_ADDRESS:
        if (length < 6) {
            bt_complete(s, op, ERR_PARAMETERS, NULL, 0);
            return true;
        }
        memcpy(s->address, data, 6);
        break;
    case OP_WRITE_RAM:
        s->patched += length;
        break;
    case OP_LAUNCH_RAM:                 /* it starts anew, with the patches */
        qemu_log_mask(LOG_UNIMP, "bcm4339: patches of %u bytes taken\n",
                      s->patched);
        bt_restart(s);
        break;
    case OP_SET_BAUD_RATE:              /* taken; a rate has no effect here */
    case OP_SCO_PCM:
    case OP_PCM_FORMAT:
    case OP_SLEEP_MODE:
    case OP_MINIDRIVER:
    case OP_UART_CLOCK:
    case OP_ACL_PRIORITY:
    case OP_I2S_PCM:
    case OP_WIDE_BAND_SPEECH:
        break;
    default:
        return false;
    }
    bt_complete(s, op, OK, NULL, 0);
    return true;
}

static void bt_command(Bcm4339BtState *s, uint16_t op, const uint8_t *in,
                       int length)
{
    static const uint16_t accepted[] = {
        /* event mask and filter, flow control, buffer sizes, access codes, AFH
         * channels, transmit power, event mask 2 */
        OP(3, 0x01), OP(3, 0x05), OP(3, 0x31), OP(3, 0x33), OP(3, 0x3a),
        OP(3, 0x3f), OP(3, 0x59), OP(3, 0x63),
    };
    uint8_t data[256] = { 0 };          /* short commands read as zero */

    memcpy(data, in, length);
    if (op != OP_WRITE_RAM) {
        qemu_log_mask(LOG_UNIMP, "bcm4339: command %04x, %d bytes\n", op,
                      length);
    }
    if (bt_register(s, op, data, length) || bt_information(s, op, data) ||
        bt_broadcom(s, op, data, length) || bt_link(s, op, data) ||
        bt_pairing(s, op, data) || bt_called(s, op, data)) {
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
        bt_restart(s);
        bt_complete(s, op, OK, NULL, 0);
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
        if (s->connected && !memcmp(data, peer_address, 6)) {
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
    case OP_CONNECT_CANCEL:             /* the address comes back */
        bt_complete(s, op, bt_forget(s, op == OP_NAME_CANCEL ? OP_NAME :
                                     OP_CONNECT) ? OK : ERR_NO_CONNECTION,
                    data, 6);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "bcm4339: command %04x is not known\n", op);
    if (op >> 10 == 1 || op >> 10 == 2) {
        bt_status(s, op, ERR_UNKNOWN_COMMAND);
    } else {
        bt_complete(s, op, ERR_UNKNOWN_COMMAND, NULL, 0);
    }
}

/* ---- from the UART ---- */

/* Length of the packet that begins in s->in; 0: not known yet, -1: none */
static int bt_packet_length(Bcm4339BtState *s)
{
    switch (s->in[0]) {
    case H4_COMMAND:
    case H4_SCO:
        return s->in_length < 4 ? 0 : 4 + s->in[3];
    case H4_ACL:
        return s->in_length < 5 ? 0 : 5 + lduw_le_p(s->in + 3);
    }
    return -1;
}

static int bt_chr_write(Chardev *chr, const uint8_t *buf, int length)
{
    Bcm4339BtState *s = BCM4339_BT(chr);

    for (int i = 0; i < length && s->on; i++) {
        int need;

        s->in[s->in_length++] = buf[i];
        need = bt_packet_length(s);
        if (need < 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "bcm4339: byte %02x is no packet\n",
                          s->in[0]);
            s->in_length = 0;
        } else if (need && s->in_length >= need) {
            s->in_length = 0;
            if (s->in[0] == H4_COMMAND) {
                bt_command(s, lduw_le_p(s->in + 1), s->in + 4, s->in[3]);
            } else if (s->in[0] == H4_ACL) {
                bt_receive_acl(s, s->in + 1, need - 1);
            }                           /* there is no channel for speech */
        }
    }
    return length;                      /* without power it is lost */
}

static void bt_accept_input(Chardev *chr)
{
    bt_flush(BCM4339_BT(chr));
}

static void bt_power(Bcm4339BtState *s, bool on)
{
    if (s->on == on) {
        return;
    }
    s->on = on;
    qemu_log_mask(LOG_UNIMP, "bcm4339: %s\n", on ? "on" : "off");
    s->in_length = s->patched = 0;
    memset(s->address, 0, sizeof(s->address));  /* its own is not known */
    fifo8_reset(&s->out);
    bt_restart(s);
}

static void bt_pin(void *opaque, int pin, int level)
{
    Bcm4339BtState *s = opaque;

    if (pin == BCM4339_BT_ON) {
        bt_power(s, level);
    } else {
        s->cts = !level;
        bt_flush(s);
    }
}

void bcm4339_bt_reset(Chardev *chr)
{
    bt_power(BCM4339_BT(chr), false);
}

Chardev *bcm4339_bt_create(const char *id, bool telephone,
                           qemu_irq pins[BCM4339_BT_PINS])
{
    Chardev *chr = qemu_chardev_new(id, TYPE_BCM4339_BT, NULL, NULL,
                                    &error_fatal);

    BCM4339_BT(chr)->company = telephone;
    for (int i = 0; i < BCM4339_BT_PINS; i++) {
        pins[i] = qemu_allocate_irq(bt_pin, BCM4339_BT(chr), i);
    }
    return chr;
}

static void bt_init(Object *obj)
{
    Bcm4339BtState *s = BCM4339_BT(obj);

    s->cts = true;
    fifo8_create(&s->out, OUT_BYTES);
    s->phone.send = bt_send_acl;
    s->phone.wait = bt_phone_wait;
    s->phone.opaque = s;
    timer_init_ms(&s->timer, QEMU_CLOCK_VIRTUAL, bt_time, s);
}

static void bt_finalize(Object *obj)
{
    Bcm4339BtState *s = BCM4339_BT(obj);

    timer_del(&s->timer);
    fifo8_destroy(&s->out);
}

static void bt_class_init(ObjectClass *oc, void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_write = bt_chr_write;
    cc->chr_accept_input = bt_accept_input;
}

static const TypeInfo bt_type = {
    .name = TYPE_BCM4339_BT,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(Bcm4339BtState),
    .instance_init = bt_init,
    .instance_finalize = bt_finalize,
    .class_init = bt_class_init,
};

static void bt_register_types(void)
{
    type_register_static(&bt_type);
}

type_init(bt_register_types)
