/*
 * Mazda CMU: control channel of the display link (UART1)
 *
 * Three parties listen on UART1. The first two are Maxim GMSL chips:
 *   0x80  serializer, on the CMU board
 *   0x90  deserializer, in the display unit
 * They take "79 <address | read> <register> <count> [data]" and answer with
 * 0xc3, followed by the data in a read. The third is the controller of the
 * display unit; it takes "79 04 00 <len> 01 01 <command> <parameters> <sum>".
 *
 * All of this was read from the host's side, /jci/lvds/lvds_service and the
 * module com.jci.cpp.drivers.lvds_drv, and compared with the bytes that the
 * service sends. The registers of the Maxim chips are plain storage. Only
 * values that the service itself decodes, and a few quoted from the MAX9260
 * data sheet, are preset; a read of any other register that was not written
 * before is logged.
 *
 * GUESSED:
 *  - the type of the deserializer. The service knows an HDCP type (0x06) and
 *    treats all others as "without HDCP". HDCP needs secret device keys, so
 *    this is a display without it;
 *  - that the display unit starts in sleep mode;
 *  - the status byte of a touch, except 0x20 for a release;
 *  - that line 0 of the touch panel is at the top;
 *  - the period of the touch interrupt, 50 ms, each time with a new edge.
 *    That the unit repeats it without a touch while it is on, and in less
 *    than 100 ms, follows from lvds_service: after 5 polls of 20 ms without
 *    an interrupt it switches the display on again, in sleep mode it takes
 *    the silence as confirmation, and it drops a touch message that is equal
 *    to the one before.
 *
 * Not answered, but logged: version requests.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "ui/input.h"
#include "cmu_display.h"

OBJECT_DECLARE_SIMPLE_TYPE(CmuDisplayState, CMU_DISPLAY)

#define SYNC        0x79
#define ACK         0xc3
#define ADDR_SER    0x80
#define ADDR_DES    0x90
#define ADDR_UNIT   0x04

#define DES_LOCK_REG    0x04
#define DES_LOCKED      0x80
#define DES_INT_REG     0x06
#define DES_INT_OFF     0x20

enum { CMD_STATUS, CMD_MODE, CMD_BRIGHTNESS, CMD_TOUCH, CMD_TP_VERSION,
       CMD_UNIT_VERSION };
enum { MODE_DIAGNOSTIC, MODE_SLEEP, MODE_NORMAL, MODE_EXTENDED };

typedef struct GmslChip {
    const char *name;
    uint8_t reg[256];
    bool known[256];
} GmslChip;

typedef struct CmuDisplayChardev {
    Chardev parent_obj;
    CmuDisplayState *unit;
} CmuDisplayChardev;

#define BEAT_MS     50

#define TYPE_CMU_DISPLAY_CHARDEV "chardev-cmu-display"
DECLARE_INSTANCE_CHECKER(CmuDisplayChardev, CMU_DISPLAY_CHARDEV,
                         TYPE_CMU_DISPLAY_CHARDEV)

struct CmuDisplayState {
    SysBusDevice parent_obj;

    Chardev *chr;
    QEMUTimer *retry;
    QEMUTimer *beat;
    qemu_irq irq;
    Fifo8 out;
    GmslChip ser, des;
    bool off;                   /* power-down line of the serializer */

    uint8_t in[260];
    unsigned pos;
    int64_t last;

    uint8_t mode, level[2];

    int x, y;
    bool down, was_down;        /* now, and in the last message */
    bool report;                /* a change to tell */
    bool repeat;                /* the periodic interrupt */
    uint8_t touch[8];           /* the last message */
    unsigned touch_len;
};

static void unit_flush(CmuDisplayState *s)
{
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

static void unit_retry(void *opaque)
{
    unit_flush(opaque);
}

static void unit_send(CmuDisplayState *s, const uint8_t *p, unsigned n)
{
    if (fifo8_num_free(&s->out) < n) {
        qemu_log_mask(LOG_GUEST_ERROR, "display: answer not collected\n");
        return;
    }
    fifo8_push_all(&s->out, p, n);
    unit_flush(s);
}

static void unit_update_irq(CmuDisplayState *s)
{
    bool active = (s->report || s->repeat) && !s->off &&
                  !(s->des.reg[DES_INT_REG] & DES_INT_OFF);

    qemu_set_irq(s->irq, !active);
}

static void chip_preset(GmslChip *c, uint8_t reg, uint8_t value)
{
    c->reg[reg] = value;
    c->known[reg] = true;
}

static void ser_reset(CmuDisplayState *s)
{
    memset(&s->ser, 0, sizeof(s->ser));
    s->ser.name = "serializer";
    chip_preset(&s->ser, 0x00, ADDR_SER);
    chip_preset(&s->ser, 0x01, ADDR_DES);
    chip_preset(&s->ser, 0x08, 0x0a);       /* no fault on either line */
}

static void des_reset(CmuDisplayState *s)
{
    memset(&s->des, 0, sizeof(s->des));
    s->des.name = "deserializer";
    chip_preset(&s->des, 0x00, ADDR_SER);
    chip_preset(&s->des, 0x01, ADDR_DES);
    chip_preset(&s->des, 0x02, 0x1f);
    chip_preset(&s->des, DES_LOCK_REG, DES_LOCKED);
    chip_preset(&s->des, DES_INT_REG, 0x0f);
    chip_preset(&s->des, 0x07, 0x54);
    chip_preset(&s->des, 0x0d, 0);          /* no decoding errors */
    chip_preset(&s->des, 0x1e, 0x02);       /* a type without HDCP */
    chip_preset(&s->des, 0x1f, 0);
}

static void chip_access(CmuDisplayState *s, GmslChip *c)
{
    uint8_t reg = s->in[2], n = s->in[3], out[257] = { ACK };

    if (!(s->in[1] & 1)) {
        for (int i = 0; i < n; i++) {
            uint8_t r = reg + i;

            chip_preset(c, r, s->in[4 + i]);
            if (c == &s->des && r == DES_LOCK_REG) {
                c->reg[r] |= DES_LOCKED;
            }
        }
        unit_send(s, out, 1);
        unit_update_irq(s);
        return;
    }
    for (int i = 0; i < n; i++) {
        uint8_t r = reg + i;

        if (!c->known[r]) {
            qemu_log_mask(LOG_UNIMP, "display: %s register 0x%02x is not "
                          "known, reads as 0\n", c->name, r);
        }
        out[1 + i] = c->reg[r];
    }
    unit_send(s, out, 1 + n);
}

static void unit_answer(CmuDisplayState *s, const uint8_t *data, unsigned n)
{
    uint8_t f[64] = { SYNC, 0x02, 0x00, n };
    uint8_t sum = 0;

    memcpy(f + 4, data, n);
    for (int i = 0; i < 4 + n; i++) {
        sum += f[i];
    }
    f[4 + n] = sum;
    unit_send(s, f, 5 + n);
}

static void unit_beat(void *opaque)
{
    CmuDisplayState *s = opaque;

    s->repeat = s->mode >= MODE_NORMAL;
    /* a new edge, also when nobody has read the message of the last one */
    qemu_set_irq(s->irq, 1);
    unit_update_irq(s);
    timer_mod(s->beat, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BEAT_MS);
}

static void unit_touch(CmuDisplayState *s)
{
    if (s->report) {
        /* a touch that ended before it was told is told as two messages */
        bool missed = !s->down && !s->was_down;
        bool down = s->down || missed;
        /* one message of the touch controller: finger 0 is number 2 */
        uint8_t d[8] = {
            3, 2, down ? (s->was_down ? 0x90 : 0xc0) : 0x20,
            s->x >> 2, s->y >> 2, (s->x & 3) << 6 | (s->y & 3) << 2,
            down, down ? 0x20 : 0,
        };

        memcpy(s->touch, d, sizeof(d));
        s->touch_len = sizeof(d);
        s->was_down = down;
        s->report = missed;
    }
    s->repeat = false;
    /* high in between, so that the next message makes an edge again */
    qemu_set_irq(s->irq, 1);
    unit_update_irq(s);
    unit_answer(s, s->touch, s->touch_len);
}

static void unit_command(CmuDisplayState *s)
{
    unsigned n = 4 + s->in[3];
    uint8_t cmd = s->in[6], sum = 0;
    uint8_t d[12] = { 2, cmd };

    for (int i = 0; i < n; i++) {
        sum += s->in[i];
    }
    if (sum != s->in[n] || s->in[3] != 6) {
        qemu_log_mask(LOG_GUEST_ERROR, "display: bad message\n");
        return;
    }
    switch (cmd) {
    case CMD_STATUS:
        break;
    case CMD_MODE:
        if (s->in[7] > MODE_EXTENDED) {
            qemu_log_mask(LOG_UNIMP, "display: mode %u\n", s->in[7]);
            return;
        }
        s->mode = s->in[7];
        break;
    case CMD_BRIGHTNESS:
        s->level[0] = s->in[8];
        s->level[1] = s->in[9];
        break;
    case CMD_TOUCH:
        unit_touch(s);
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "display: command %u: no answer\n", cmd);
        return;
    }
    d[2] = s->mode;
    /* 4 to 9: faults of the display unit, none */
    d[10] = s->level[0];
    d[11] = s->level[1];
    unit_answer(s, d, sizeof(d));
}

/* length of the message in s->in as far as it can be told, 0: not ours */
static unsigned message_length(CmuDisplayState *s)
{
    if (s->pos < 4) {
        return 4;
    }
    switch (s->in[1]) {
    case ADDR_SER:
    case ADDR_DES:
        return 4 + s->in[3];
    case ADDR_SER | 1:
    case ADDR_DES | 1:
        return 4;
    case ADDR_UNIT:
        return 5 + s->in[3];
    }
    qemu_log_mask(LOG_UNIMP, "display: nobody at address 0x%02x\n", s->in[1]);
    return 0;
}

static int unit_receive(Chardev *chr, const uint8_t *buf, int len)
{
    CmuDisplayState *s = CMU_DISPLAY_CHARDEV(chr)->unit;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (now - s->last > 20) {
        s->pos = 0;             /* the rest of an old message never came */
    }
    s->last = now;
    if (s->off) {
        return len;
    }
    for (int i = 0; i < len; i++) {
        unsigned want;

        if (s->pos == 0 && buf[i] != SYNC) {
            continue;
        }
        s->in[s->pos++] = buf[i];
        want = message_length(s);
        if (s->pos < want) {
            continue;
        }
        if (want) {
            switch (s->in[1] & ~1) {
            case ADDR_SER:
                chip_access(s, &s->ser);
                break;
            case ADDR_DES:
                chip_access(s, &s->des);
                break;
            default:
                unit_command(s);
            }
        }
        s->pos = 0;
    }
    return len;
}

static void unit_power(void *opaque, int n, int level)
{
    CmuDisplayState *s = opaque;

    if (s->off && level) {
        ser_reset(s);
    }
    s->off = !level;
    unit_update_irq(s);
}

static void unit_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    CmuDisplayState *s = CMU_DISPLAY(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        InputMoveEvent *move = evt->u.abs.data;

        if (move->axis == INPUT_AXIS_X) {
            s->x = qemu_input_scale_axis(move->value, 0, INPUT_EVENT_ABS_MAX,
                                         0, 799);
        } else if (move->axis == INPUT_AXIS_Y) {
            /* counts from the bottom; the kernel's driver turns it round */
            s->y = qemu_input_scale_axis(move->value, 0, INPUT_EVENT_ABS_MAX,
                                         479, 0);
        }
        s->report |= s->down;
    } else if (evt->type == INPUT_EVENT_KIND_BTN &&
               evt->u.btn.data->button == INPUT_BUTTON_LEFT &&
               evt->u.btn.data->down != s->down) {
        s->down = evt->u.btn.data->down;
        s->report = true;
    }
}

static void unit_input_sync(DeviceState *dev)
{
    unit_update_irq(CMU_DISPLAY(dev));
}

static const QemuInputHandler unit_input_handler = {
    .name = "CMU touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = unit_input,
    .sync = unit_input_sync,
};

Chardev *cmu_display_chardev(DeviceState *dev)
{
    return CMU_DISPLAY(dev)->chr;
}

static void unit_reset(DeviceState *dev)
{
    CmuDisplayState *s = CMU_DISPLAY(dev);

    timer_del(s->retry);
    fifo8_reset(&s->out);
    ser_reset(s);
    des_reset(s);
    s->off = false;
    s->pos = 0;
    s->mode = MODE_SLEEP;
    s->level[0] = s->level[1] = 0;
    s->down = s->was_down = s->report = s->repeat = false;
    s->touch[0] = 3;                    /* no finger yet */
    s->touch_len = 1;
    timer_mod(s->beat, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + BEAT_MS);
    unit_update_irq(s);
}

static void unit_init(Object *obj)
{
    CmuDisplayState *s = CMU_DISPLAY(obj);

    s->chr = qemu_chardev_new("display-link", TYPE_CMU_DISPLAY_CHARDEV, NULL,
                              NULL, &error_abort);
    CMU_DISPLAY_CHARDEV(s->chr)->unit = s;
    fifo8_create(&s->out, 512);
}

static void unit_realize(DeviceState *dev, Error **errp)
{
    CmuDisplayState *s = CMU_DISPLAY(dev);

    s->retry = timer_new_ms(QEMU_CLOCK_VIRTUAL, unit_retry, s);
    s->beat = timer_new_ms(QEMU_CLOCK_VIRTUAL, unit_beat, s);
    qdev_init_gpio_out(dev, &s->irq, 1);
    qdev_init_gpio_in(dev, unit_power, 1);
    qemu_input_handler_register(dev, &unit_input_handler);
}

static void unit_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = unit_realize;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, unit_reset);
}

static void unit_chardev_class_init(ObjectClass *oc, void *data)
{
    CHARDEV_CLASS(oc)->chr_write = unit_receive;
}

static const TypeInfo unit_types[] = {
    {
        .name = TYPE_CMU_DISPLAY,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(CmuDisplayState),
        .instance_init = unit_init,
        .class_init = unit_class_init,
    }, {
        .name = TYPE_CMU_DISPLAY_CHARDEV,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(CmuDisplayChardev),
        .class_init = unit_chardev_class_init,
    },
};

DEFINE_TYPES(unit_types)
