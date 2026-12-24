/*
 * Bluetooth half of a Broadcom BCM4339: an HCI controller behind a UART (H4).
 *
 * It is alone in its room: an inquiry finds nobody, a page to anybody times out.
 * Nothing here reaches a radio or an adapter of the host. It has no Bluetooth LE,
 * which the real chip has, and says so in its features.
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
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "bcm4339_bt.h"

OBJECT_DECLARE_SIMPLE_TYPE(Bcm4339BtState, BCM4339_BT)

enum { H4_COMMAND = 1, H4_ACL, H4_SCO, H4_EVENT };
enum {
    EV_INQUIRY_COMPLETE = 0x01, EV_CONNECTION_COMPLETE = 0x03,
    EV_NAME_COMPLETE = 0x07, EV_COMMAND_COMPLETE = 0x0e,
    EV_COMMAND_STATUS = 0x0f,
};

#define OK                  0x00
#define ERR_UNKNOWN_COMMAND 0x01
#define ERR_NO_CONNECTION   0x02
#define ERR_PAGE_TIMEOUT    0x04
#define ERR_PARAMETERS      0x12

#define OP(group, command)  ((group) << 10 | (command))
#define OP_INQUIRY          OP(1, 0x01)
#define OP_INQUIRY_CANCEL   OP(1, 0x02)
#define OP_CONNECT          OP(1, 0x05)
#define OP_CONNECT_CANCEL   OP(1, 0x08)
#define OP_NAME             OP(1, 0x19)
#define OP_NAME_CANCEL      OP(1, 0x1a)
#define OP_RESET            OP(3, 0x03)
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

#define PAGE_TIMEOUT_MS     5120
#define OUT_BYTES           16384
#define PACKET_MAX          (1 + 4 + 65535)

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

struct Bcm4339BtState {
    Chardev parent_obj;
    bool on, cts;                       /* levels of the pins; cts: may send */
    Fifo8 out;
    uint8_t in[PACKET_MAX];
    uint32_t in_length;
    uint8_t setting[ARRAY_SIZE(bt_registers)][REGISTER_BYTES];
    uint8_t address[6];                 /* lowest byte first */
    uint32_t patched;                   /* bytes since power came */
    QEMUTimer timer;                    /* for the one below */
    uint16_t busy;                      /* the command that takes time, or 0 */
    uint8_t peer[6];                    /* whom it is for */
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

/* ---- the air ---- */

/* The time of an inquiry or a page is over; nobody has answered. */
static void bt_time(void *opaque)
{
    Bcm4339BtState *s = opaque;
    uint8_t body[255] = { ERR_PAGE_TIMEOUT };
    uint16_t op = s->busy;

    s->busy = 0;
    switch (op) {
    case OP_INQUIRY:
        body[0] = OK;
        bt_event(s, EV_INQUIRY_COMPLETE, body, 1);
        break;
    case OP_NAME:
        memcpy(body + 1, s->peer, 6);
        bt_event(s, EV_NAME_COMPLETE, body, 255);
        break;
    case OP_CONNECT:                    /* handle 0, address, ACL */
        memcpy(body + 3, s->peer, 6);
        body[9] = 1;
        bt_event(s, EV_CONNECTION_COMPLETE, body, 11);
        break;
    }
}

static void bt_start(Bcm4339BtState *s, uint16_t op, const uint8_t *peer, int ms)
{
    if (s->busy) {
        bt_status(s, op, 0x0c);         /* command disallowed */
        return;
    }
    bt_status(s, op, OK);
    s->busy = op;
    memcpy(s->peer, peer, 6);
    timer_mod(&s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

static bool bt_cancel(Bcm4339BtState *s, uint16_t op)
{
    if (s->busy != op) {
        return false;
    }
    s->busy = 0;
    timer_del(&s->timer);
    return true;
}

/* ---- commands ---- */

static void bt_restart(Bcm4339BtState *s)
{
    s->busy = 0;
    timer_del(&s->timer);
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
            return true;
        }
    }
    return false;
}

static bool bt_information(Bcm4339BtState *s, uint16_t op, const uint8_t *data)
{
    /* basic rate and EDR with eSCO, AFH, sniff, simple pairing; no LE */
    static const uint8_t features[8] = {
        0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xff, 0x59, 0x83
    };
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
        bt_complete(s, op, OK, features, sizeof(features));
        return true;
    case OP_MORE_FEATURES:
        body[0] = data[0];
        body[1] = 1;
        if (data[0] == 0) {
            memcpy(body + 2, features, sizeof(features));
        } else if (data[0] == 1) {
            body[2] = s->setting[12][0];    /* the host pairs simply */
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
        bt_broadcom(s, op, data, length)) {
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
        bt_start(s, op, data, MAX(data[3], 1) * 1280);
        return;
    case OP_NAME:
    case OP_CONNECT:
        bt_start(s, op, data, PAGE_TIMEOUT_MS);
        return;
    case OP_INQUIRY_CANCEL:
        bt_cancel(s, OP_INQUIRY);
        bt_complete(s, op, OK, NULL, 0);
        return;
    case OP_NAME_CANCEL:
    case OP_CONNECT_CANCEL:             /* the address comes back */
        bt_complete(s, op, bt_cancel(s, op == OP_NAME_CANCEL ? OP_NAME :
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
            }                           /* else: there is no connection */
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

Chardev *bcm4339_bt_create(const char *id, qemu_irq pins[BCM4339_BT_PINS])
{
    Chardev *chr = qemu_chardev_new(id, TYPE_BCM4339_BT, NULL, NULL,
                                    &error_fatal);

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
