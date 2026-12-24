/*
 * Mazda CMU: the Bluetooth controller on UART4, a TI WL128x.
 *
 * A controller with nobody around: it answers the host's commands (Bluetooth
 * core specification, volume 2 part E, over the UART transport of volume 4
 * part A), an inquiry finds no device and a connection attempt ends with a
 * page timeout. There is no radio, no link and no SCO audio. The host loads
 * patches into the chip with vendor commands; each is acknowledged, as the
 * scripts in the stock software expect, and otherwise ignored. Commands that
 * are not known here get the status "unknown command" and are logged.
 *
 * Which chip: the stock software has the init scripts "TI128x" and
 * "TIInit_10.6.15"; the number in the second name is how TI's drivers write
 * the LMP subversion (Linux, drivers/misc/ti-st/st_kim.c). The buffer sizes
 * and the address are choices of this model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/sysbus.h"
#include "cmu_bt.h"

OBJECT_DECLARE_SIMPLE_TYPE(CmuBtState, CMU_BT)

typedef struct CmuBtChardev {
    Chardev parent_obj;
    CmuBtState *unit;
} CmuBtChardev;

#define TYPE_CMU_BT_CHARDEV "chardev-cmu-bt"
DECLARE_INSTANCE_CHECKER(CmuBtChardev, CMU_BT_CHARDEV, TYPE_CMU_BT_CHARDEV)

/* packets of the UART transport */
enum { H4_COMMAND = 1, H4_ACL = 2, H4_SCO = 3, H4_EVENT = 4 };
/* TI's sleep protocol, single bytes between packets */
enum { LL_SLEEP = 0x30, LL_SLEEP_ACK = 0x31, LL_WAKE = 0x32, LL_WAKE_ACK = 0x33 };

enum {
    EV_INQUIRY_COMPLETE = 0x01, EV_CONNECTION_COMPLETE = 0x03,
    EV_COMMAND_COMPLETE = 0x0e, EV_COMMAND_STATUS = 0x0f,
};

#define ERR_UNKNOWN_COMMAND 0x01
#define ERR_NO_CONNECTION   0x02
#define ERR_PAGE_TIMEOUT    0x04

#define PAGE_MS         5120            /* the default page timeout */
#define LMP_SUBVERSION  (10 << 10 | 6 << 7 | 15)
#define MAX_UNKNOWN     64              /* log lines */

struct CmuBtState {
    SysBusDevice parent_obj;
    Chardev *chr;
    QEMUTimer *retry;
    QEMUTimer *radio;                   /* end of an inquiry or a page */
    Fifo8 out;
    uint8_t in[4 + 255];                /* a command */
    unsigned pos;
    uint32_t skip;                      /* rest of a data packet */
    uint8_t pending;                    /* the event that is due */
    uint8_t peer[6];
    uint8_t name[248];
    uint8_t address[6];
    uint8_t setting[128][3];            /* host controller settings */
    unsigned told;
};

/* Commands 0x0c00 + write and 0x0c00 + read for a setting, its length and its
 * value after a reset */
static const struct { uint8_t write, read, bytes, value[3]; } settings[] = {
    { 0x16, 0x15, 2, { 0xa0, 0x1f } },          /* connection timeout */
    { 0x18, 0x17, 2, { 0x00, 0x20 } },          /* page timeout */
    { 0x1a, 0x19, 1 },                          /* scan enable */
    { 0x20, 0x1f, 1 },                          /* authentication */
    { 0x24, 0x23, 3 },                          /* class of device */
    { 0x26, 0x25, 2, { 0x60, 0x00 } },          /* voice setting */
    { 0x2a, 0x29, 1 },                          /* broadcast repeats */
    { 0x2f, 0x2e, 1 },                          /* SCO flow control */
    { 0x43, 0x42, 1 },                          /* inquiry scan type */
    { 0x45, 0x44, 1 },                          /* inquiry mode */
    { 0x47, 0x46, 1 },                          /* page scan type */
    { 0x56, 0x55, 1 },                          /* simple pairing */
    { 0x5b, 0x5a, 1 },                          /* erroneous data */
};

static void bt_flush(void *opaque)
{
    CmuBtState *s = opaque;

    while (!fifo8_is_empty(&s->out)) {
        uint32_t n = MIN(qemu_chr_be_can_write(s->chr),
                         fifo8_num_used(&s->out));
        const uint8_t *p;

        if (!n) {
            timer_mod(s->retry, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
            return;
        }
        p = fifo8_pop_bufptr(&s->out, n, &n);
        qemu_chr_be_write(s->chr, p, n);
    }
}

static void bt_send(CmuBtState *s, const uint8_t *p, unsigned n)
{
    if (fifo8_num_free(&s->out) < n) {
        qemu_log_mask(LOG_GUEST_ERROR, "bluetooth: answer not collected\n");
        return;
    }
    fifo8_push_all(&s->out, p, n);
}

static void bt_event(CmuBtState *s, uint8_t code, const uint8_t *p, uint8_t n)
{
    uint8_t head[3] = { H4_EVENT, code, n };

    if (fifo8_num_free(&s->out) < 3u + n) {
        qemu_log_mask(LOG_GUEST_ERROR, "bluetooth: event not collected\n");
        return;
    }
    bt_send(s, head, sizeof(head));
    bt_send(s, p, n);
}

/* Command complete: status, then n bytes of p */
static void bt_done(CmuBtState *s, uint16_t op, uint8_t status,
                    const void *p, unsigned n)
{
    uint8_t b[255] = { 1, op & 0xff, op >> 8, status };

    assert(n <= sizeof(b) - 4);
    if (n) {
        memcpy(b + 4, p, n);
    }
    bt_event(s, EV_COMMAND_COMPLETE, b, 4 + n);
}

static void bt_status(CmuBtState *s, uint16_t op, uint8_t status)
{
    uint8_t b[4] = { status, 1, op & 0xff, op >> 8 };

    bt_event(s, EV_COMMAND_STATUS, b, sizeof(b));
}

static void bt_radio(void *opaque)
{
    CmuBtState *s = opaque;
    uint8_t b[11] = { 0 };

    if (s->pending == EV_INQUIRY_COMPLETE) {
        bt_event(s, EV_INQUIRY_COMPLETE, b, 1);
    } else if (s->pending == EV_CONNECTION_COMPLETE) {
        b[0] = ERR_PAGE_TIMEOUT;
        memcpy(b + 3, s->peer, 6);
        b[9] = 1;                       /* ACL */
        bt_event(s, EV_CONNECTION_COMPLETE, b, sizeof(b));
    }
    s->pending = 0;
    bt_flush(s);
}

static void bt_later(CmuBtState *s, uint8_t event, int64_t ms)
{
    s->pending = event;
    timer_mod(s->radio, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

static void bt_defaults(CmuBtState *s)
{
    timer_del(s->radio);
    s->pending = 0;
    memset(s->name, 0, sizeof(s->name));
    memset(s->setting, 0, sizeof(s->setting));
    for (int i = 0; i < ARRAY_SIZE(settings); i++) {
        memcpy(s->setting[settings[i].read], settings[i].value, 3);
    }
}

static void bt_command(CmuBtState *s, uint16_t op, const uint8_t *p, uint8_t n)
{
    /* version 4.0, manufacturer 13: Texas Instruments */
    static const uint8_t version[8] = {
        6, 0, 0, 6, 13, 0, LMP_SUBVERSION & 0xff, LMP_SUBVERSION >> 8
    };
    /* ACL 1021 bytes, 4 packets; SCO 180 bytes, 4 packets */
    static const uint8_t buffers[7] = { 0xfd, 3, 180, 4, 0, 4, 0 };
    static const uint8_t features[8] = {
        0xff, 0xfe, 0x2d, 0xfe, 0xdb, 0xff, 0x7b, 0x87
    };
    uint8_t b[64] = { 0 };

    for (int i = 0; op >> 7 == 0x0c00 >> 7 && i < ARRAY_SIZE(settings); i++) {
        uint8_t *v = s->setting[settings[i].read];

        if ((op & 0x7f) == settings[i].write) {
            memcpy(v, p, MIN(n, settings[i].bytes));
            bt_done(s, op, 0, NULL, 0);
            return;
        }
        if ((op & 0x7f) == settings[i].read) {
            bt_done(s, op, 0, v, settings[i].bytes);
            return;
        }
    }
    switch (op) {
    case 0x0401:                                /* inquiry */
        bt_status(s, op, 0);
        bt_later(s, EV_INQUIRY_COMPLETE, n > 3 ? 1280 * MIN(p[3], 0x30) : 0);
        return;
    case 0x0402:                                /* cancel it */
        if (s->pending == EV_INQUIRY_COMPLETE) {
            s->pending = 0;
            timer_del(s->radio);
        }
        bt_done(s, op, 0, NULL, 0);
        return;
    case 0x0405:                                /* create connection */
        if (n < 6) {
            break;
        }
        memcpy(s->peer, p, 6);
        bt_status(s, op, 0);
        bt_later(s, EV_CONNECTION_COMPLETE, PAGE_MS);
        return;
    case 0x0403:                                /* periodic inquiry */
    case 0x0404:
    case 0x0c01:                                /* event mask */
    case 0x0c05:                                /* event filter */
    case 0x0c0a:                                /* PIN type, scan activity, */
    case 0x0c1c:
    case 0x0c1e:                                /* flow control, LE host */
    case 0x0c22:
    case 0x0c31:
    case 0x0c33:
    case 0x0c3a:
    case 0x0c52:
    case 0x0c59:
    case 0x0c63:
    case 0x0c6d:
    case 0x080f:                                /* default link policy */
    case 0x2001:                                /* LE event mask */
        bt_done(s, op, 0, NULL, 0);
        return;
    case 0x0c03:                                /* reset */
        bt_defaults(s);
        bt_done(s, op, 0, NULL, 0);
        return;
    case 0x0c12:                                /* delete stored link key */
        bt_done(s, op, 0, b, 2);
        return;
    case 0x0c0d:                                /* read stored link keys */
        b[0] = 16;
        bt_done(s, op, 0, b, 4);
        return;
    case 0x0c13:                                /* write and read the name */
        memset(s->name, 0, sizeof(s->name));
        memcpy(s->name, p, MIN(n, sizeof(s->name)));
        bt_done(s, op, 0, NULL, 0);
        return;
    case 0x0c14:
        bt_done(s, op, 0, s->name, sizeof(s->name));
        return;
    case 0x0c38:                                /* number of access codes */
        b[0] = 1;
        bt_done(s, op, 0, b, 1);
        return;
    case 0x0c58:                                /* inquiry power */
        bt_done(s, op, 0, b, 1);
        return;
    case 0x1001:
        bt_done(s, op, 0, version, sizeof(version));
        return;
    case 0x1002:                                /* supported commands: none */
        bt_done(s, op, 0, b, 64);
        return;
    case 0x1003:
        bt_done(s, op, 0, features, sizeof(features));
        return;
    case 0x1004:
        b[0] = n ? p[0] : 0;
        if (b[0] == 0) {
            memcpy(b + 2, features, sizeof(features));
        }
        bt_done(s, op, 0, b, 10);
        return;
    case 0x1005:
        bt_done(s, op, 0, buffers, sizeof(buffers));
        return;
    case 0x1009:
        bt_done(s, op, 0, s->address, sizeof(s->address));
        return;
    case 0x2002:                                /* LE: 27 bytes, 4 packets */
        b[0] = 27;
        b[2] = 4;
        bt_done(s, op, 0, b, 3);
        return;
    case 0x2003:
        bt_done(s, op, 0, b, 8);
        return;
    case 0xfc06:                                /* TI: write the address */
        for (int i = 0; n >= 6 && i < 6; i++) {
            s->address[i] = p[5 - i];
        }
        bt_done(s, op, 0, NULL, 0);
        return;
    default:
        if (op >> 10 == 0x3f) {                 /* patches and settings */
            bt_done(s, op, 0, NULL, 0);
            return;
        }
        if (op >> 10 == 1 || op >> 10 == 2) {   /* about a connection */
            bt_status(s, op, ERR_NO_CONNECTION);
            return;
        }
    }
    if (s->told < MAX_UNKNOWN) {
        s->told++;
        qemu_log_mask(LOG_UNIMP, "bluetooth: command 0x%04x is not "
                      "modelled\n", op);
    }
    bt_done(s, op, ERR_UNKNOWN_COMMAND, NULL, 0);
}

static int bt_receive(Chardev *chr, const uint8_t *buf, int len)
{
    CmuBtState *s = CMU_BT_CHARDEV(chr)->unit;

    for (int i = 0; i < len; i++) {
        if (s->skip) {                          /* data for no connection */
            uint32_t n = MIN(s->skip, len - i);

            s->skip -= n;
            i += n - 1;
            continue;
        }
        s->in[s->pos++] = buf[i];
        switch (s->in[0]) {
        case H4_COMMAND:
            if (s->pos >= 4 && s->pos == 4u + s->in[3]) {
                bt_command(s, lduw_le_p(s->in + 1), s->in + 4, s->in[3]);
                s->pos = 0;
            }
            break;
        case H4_ACL:
            if (s->pos == 5) {
                s->skip = lduw_le_p(s->in + 3);
                s->pos = 0;
            }
            break;
        case H4_SCO:
            if (s->pos == 4) {
                s->skip = s->in[3];
                s->pos = 0;
            }
            break;
        case LL_SLEEP:
            bt_send(s, &(uint8_t) { LL_SLEEP_ACK }, 1);
            s->pos = 0;
            break;
        case LL_WAKE:
            bt_send(s, &(uint8_t) { LL_WAKE_ACK }, 1);
            s->pos = 0;
            break;
        default:
            s->pos = 0;
        }
    }
    bt_flush(s);
    return len;
}

Chardev *cmu_bt_chardev(DeviceState *dev)
{
    return CMU_BT(dev)->chr;
}

static void bt_reset(DeviceState *dev)
{
    CmuBtState *s = CMU_BT(dev);

    timer_del(s->retry);
    bt_defaults(s);
    fifo8_reset(&s->out);
    s->pos = 0;
    s->skip = 0;
    s->told = 0;
    memset(s->address, 0, sizeof(s->address));
    s->address[0] = 1;
    s->address[5] = 0x02;               /* locally administered */
}

static void bt_init(Object *obj)
{
    CmuBtState *s = CMU_BT(obj);

    s->chr = qemu_chardev_new("bluetooth-link", TYPE_CMU_BT_CHARDEV, NULL,
                              NULL, &error_abort);
    CMU_BT_CHARDEV(s->chr)->unit = s;
    fifo8_create(&s->out, 4096);
}

static void bt_realize(DeviceState *dev, Error **errp)
{
    CmuBtState *s = CMU_BT(dev);

    s->retry = timer_new_ms(QEMU_CLOCK_VIRTUAL, bt_flush, s);
    s->radio = timer_new_ms(QEMU_CLOCK_VIRTUAL, bt_radio, s);
}

static void bt_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "TI WL128x Bluetooth controller with nobody around";
    dc->realize = bt_realize;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, bt_reset);
}

static void bt_chardev_class_init(ObjectClass *oc, void *data)
{
    CHARDEV_CLASS(oc)->chr_write = bt_receive;
}

static const TypeInfo bt_types[] = {
    {
        .name = TYPE_CMU_BT,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(CmuBtState),
        .instance_init = bt_init,
        .class_init = bt_class_init,
    }, {
        .name = TYPE_CMU_BT_CHARDEV,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(CmuBtChardev),
        .class_init = bt_chardev_class_init,
    },
};

DEFINE_TYPES(bt_types)
