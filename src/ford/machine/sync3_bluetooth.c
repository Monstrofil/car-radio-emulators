/*
 * The Bluetooth half of the WL18xx radio chip: an HCI controller on UART5.
 *
 * It is a virtual controller in a virtual room. Nothing here reaches a real
 * radio, a host adapter or a network: the only other device is an invented
 * telephone, which can be found and tells its name, but does not connect: it
 * has no L2CAP, no services and no pairing. A page to it times out, like one
 * to a telephone that was carried away.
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
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3BtState, SYNC3_BLUETOOTH)

/* packet types before each packet on the UART (H4) */
enum { H4_COMMAND = 1, H4_ACL, H4_SCO, H4_EVENT, H4_FM = 8, H4_GPS };

enum {
    EV_INQUIRY_COMPLETE = 0x01, EV_INQUIRY_RESULT = 0x02,
    EV_CONNECTION_COMPLETE = 0x03, EV_NAME_COMPLETE = 0x07,
    EV_COMMAND_COMPLETE = 0x0e, EV_COMMAND_STATUS = 0x0f,
    EV_INQUIRY_RSSI = 0x22, EV_INQUIRY_EXTENDED = 0x2f,
};

#define OK                  0x00
#define ERR_UNKNOWN_COMMAND 0x01
#define ERR_NO_CONNECTION   0x02
#define ERR_PAGE_TIMEOUT    0x04

#define OP(group, command)  ((group) << 10 | (command))
#define OP_INQUIRY          OP(1, 0x01)
#define OP_INQUIRY_CANCEL   OP(1, 0x02)
#define OP_CONNECT          OP(1, 0x05)
#define OP_CONNECT_CANCEL   OP(1, 0x08)
#define OP_NAME             OP(1, 0x19)
#define OP_NAME_CANCEL      OP(1, 0x1a)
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

#define MAX_LATER   8

struct Sync3BtState {
    Chardev parent_obj;
    Fifo8 out;
    uint8_t in[1 + 4 + 65536];
    int in_len;
    /* settings that can be read back, by command: see bt_registers */
    uint8_t *setting[16];
    QEMUTimer timer;
    struct {
        int64_t when;               /* 0: free */
        uint16_t op;                /* that it belongs to */
        int len;
        uint8_t data[258];
    } later[MAX_LATER];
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
        qemu_log_mask(LOG_UNIMP, "bluetooth: nobody reads the events\n");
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
static bool bt_forget(Sync3BtState *s, uint16_t op)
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
    Sync3BtState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    for (int i = 0; i < MAX_LATER; i++) {
        if (s->later[i].when && s->later[i].when <= now) {
            s->later[i].when = 0;
            bt_event(s, s->later[i].data[0], s->later[i].data + 1,
                     s->later[i].len);
        }
    }
    bt_set_timer(s);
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
    { OP(3, 0x1b), OP(3, 0x1c), 4, { 0x00, 0x08, 0x12, 0x00 } }, /* page scan */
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
#define SET_INQUIRY_MODE    8           /* its place in the table */

static void bt_reset(Sync3BtState *s)
{
    bt_forget(s, 0);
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

    memcpy(body + 3, data, 6);
    body[9] = 1;                        /* ACL */
    bt_later(s, 5120, OP_CONNECT, EV_CONNECTION_COMPLETE, body, 11);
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
        /* chosen: basic rate and EDR with eSCO, AFH, sniff, simple pairing,
         * extended inquiry response; no LE, for there is no such peer */
        static const uint8_t features[] = {
            0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xff, 0x59, 0x83
        };
        uint8_t page[10] = { data[0], 1 };

        if (op == OP(4, 0x03)) {
            bt_complete(s, op, OK, features, 8);
            return true;
        }
        if (page[0] == 0) {
            memcpy(page + 2, features, 8);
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
    if (bt_register(s, op, data, len) || bt_information(s, op, data)) {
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
        bt_status(s, op, OK);
        bt_connect(s, data);
        return;
    case OP_NAME_CANCEL:
    case OP_CONNECT_CANCEL:
        /* the peer's address comes back */
        bt_complete(s, op, bt_forget(s, op == OP_NAME_CANCEL ? OP_NAME :
                                     OP_CONNECT) ? OK : ERR_NO_CONNECTION,
                    data, 6);
        return;
    }
    if (op == OP(1, 0x06) || (op >= OP(1, 0x1b) && op <= OP(1, 0x1f))) {
        /* for a connection, and there is none */
        bt_status(s, op, ERR_NO_CONNECTION);
        return;
    }
    if (op >> 10 == 0x3f) {
        /* the driver's script: patches and settings of the radio, which the
         * script itself expects to be answered like this */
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
            } else {
                qemu_log_mask(LOG_UNIMP, "bluetooth: packet of type %d, %d "
                              "bytes, is not used\n", s->in[0], need);
            }
            s->in_len = 0;
        }
    }
    return len;
}

static void bt_accept_input(Chardev *chr)
{
    bt_flush(SYNC3_BLUETOOTH(chr));
}

static void bt_init(Object *obj)
{
    Sync3BtState *s = SYNC3_BLUETOOTH(obj);

    fifo8_create(&s->out, 4096);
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
