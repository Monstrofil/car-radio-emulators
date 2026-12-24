/*
 * The touch controller in the car's separate displays (DCSD), at I2C address
 * 0x70 behind the video link (fpdlink.c), fed by QEMU's pointer.
 *
 * Modelled from what the guest's mtouch driver, libmtouch-dcsd-vp4.so, and
 * libwfdcfg-Mobis.so do; there is no public document. The host writes one byte,
 * the number of a message, and reads the message: 5 is the version, 1 a single
 * touch. After a falling edge of the interrupt line it asks for a touch. The
 * driver also knows two messages with two touches each; a panel says in its
 * version message which kind it has, and this one, with one pointer, has the
 * single kind. Docs: docs/displays.md
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "dcsd_touch.h"
#include "touch_pointer.h"

OBJECT_DECLARE_SIMPLE_TYPE(DcsdTouchState, DCSD_TOUCH)

#define DCSD_ADDRESS        0x70

#define MESSAGE_TOUCH       1
#define MESSAGE_VERSION     5
#define TOUCH_DATA          6           /* bytes before the checksum */
#define VERSION_DATA        8
#define MESSAGE_MAX         (VERSION_DATA + 2)

struct DcsdTouchState {
    I2CSlave parent_obj;
    qemu_irq irq;                       /* low while touches wait */
    uint32_t version;
    TouchPointer pointer;
    TouchContact shown;                 /* the last one that the guest got */
    uint8_t sequence;
    uint8_t request;                    /* the message that was asked for */
    uint8_t message[MESSAGE_MAX];
    uint8_t length, position;
    bool touch_read;                    /* in this transfer */
};

/* Each call is a new falling edge, even if the line was already low. */
static void dcsd_signal(DcsdTouchState *s)
{
    qemu_set_irq(s->irq, 1);
    if (s->pointer.count) {
        qemu_set_irq(s->irq, 0);
    }
}

/* CRC-16, polynomial 0x1021, start value 0xffff; the high byte goes first */
static void dcsd_finish(DcsdTouchState *s, unsigned length)
{
    uint16_t crc = 0xffff;

    for (int i = 0; i < length; i++) {
        crc ^= s->message[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0);
        }
    }
    stw_be_p(s->message + length, crc);
    s->length = length + 2;
}

static void dcsd_touch_message(DcsdTouchState *s)
{
    unsigned x, y;

    if (touch_pointer_next(&s->pointer, &s->shown)) {
        s->sequence++;
        s->touch_read = true;
    }
    x = s->shown.x;
    y = s->shown.y;
    s->message[0] = s->sequence;
    s->message[1] = 0;                  /* no error */
    if (s->version == DCSD_MOBIS) {     /* ten bits each */
        s->message[3] = x >> 6 << 4;
        s->message[4] = (y >> 8 & 0x03) << 6 | (x & 0x3f);
    } else {                            /* eleven bits */
        s->message[3] = x >> 5 << 2;
        s->message[4] = (y >> 8 & 0x07) << 5 | (x & 0x1f);
    }
    s->message[3] |= s->shown.down;
    s->message[5] = y & 0xff;
    dcsd_finish(s, TOUCH_DATA);
}

static void dcsd_version_message(DcsdTouchState *s)
{
    s->message[0] = 0;                  /* no error */
    s->message[1] = 1;                  /* software version 1.0.0; made up */
    s->message[4] = MESSAGE_TOUCH;      /* the kind of touch message */
    s->message[5] = 1;                  /* touches in one message */
    dcsd_finish(s, VERSION_DATA);
    /* a driver that starts wants no touches from before */
    s->pointer.count = 0;
    s->touch_read = true;
}

static int dcsd_event(I2CSlave *slave, enum i2c_event event)
{
    DcsdTouchState *s = DCSD_TOUCH(slave);

    switch (event) {
    case I2C_START_RECV:
        memset(s->message, 0, sizeof(s->message));
        s->length = s->position = 0;
        if (s->request == MESSAGE_TOUCH) {
            dcsd_touch_message(s);
        } else if (s->request == MESSAGE_VERSION) {
            dcsd_version_message(s);
        }
        break;
    case I2C_FINISH:
        if (s->touch_read) {
            s->touch_read = false;
            dcsd_signal(s);
        }
        break;
    default:
        break;
    }
    return 0;
}

static uint8_t dcsd_recv(I2CSlave *slave)
{
    DcsdTouchState *s = DCSD_TOUCH(slave);

    return s->position < s->length ? s->message[s->position++] : 0xff;
}

static int dcsd_send(I2CSlave *slave, uint8_t data)
{
    DcsdTouchState *s = DCSD_TOUCH(slave);

    if (data != MESSAGE_TOUCH && data != MESSAGE_VERSION) {
        qemu_log_mask(LOG_UNIMP, "dcsd-touch: message %d\n", data);
    }
    s->request = data;
    return 0;
}

static void dcsd_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    touch_pointer_event(&DCSD_TOUCH(dev)->pointer, evt);
}

static void dcsd_input_sync(DeviceState *dev)
{
    DcsdTouchState *s = DCSD_TOUCH(dev);

    if (touch_pointer_sync(&s->pointer)) {
        dcsd_signal(s);
    }
}

static const QemuInputHandler dcsd_input_handler = {
    .name = "DCSD touch panel",
    .mask = TOUCH_POINTER_EVENTS,
    .event = dcsd_input,
    .sync = dcsd_input_sync,
};

static void dcsd_reset(DeviceState *dev)
{
    DcsdTouchState *s = DCSD_TOUCH(dev);

    touch_pointer_reset(&s->pointer);
    memset(&s->shown, 0, sizeof(s->shown));
    memset(s->message, 0, sizeof(s->message));
    s->sequence = s->request = s->length = s->position = 0;
    s->touch_read = false;
    dcsd_signal(s);
}

static void dcsd_realize(DeviceState *dev, Error **errp)
{
    DcsdTouchState *s = DCSD_TOUCH(dev);

    if (s->version != DCSD_MOBIS && s->version != DCSD_MELCO) {
        error_setg(errp, "version is %d or %d", DCSD_MOBIS, DCSD_MELCO);
        return;
    }
    s->pointer.width = s->version == DCSD_MOBIS ? 1024 : 800;
    s->pointer.height = s->version == DCSD_MOBIS ? 768 : 1280;
    qdev_init_gpio_out(dev, &s->irq, 1);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &dcsd_input_handler));
}

static int dcsd_post_load(void *opaque, int version_id)
{
    DcsdTouchState *s = opaque;

    return s->length <= MESSAGE_MAX ? 0 : -EINVAL;
}

static const VMStateDescription dcsd_vmstate = {
    .name = TYPE_DCSD_TOUCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = dcsd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, DcsdTouchState),
        VMSTATE_STRUCT(pointer, DcsdTouchState, 1, vmstate_touch_pointer,
                       TouchPointer),
        VMSTATE_UINT16(shown.x, DcsdTouchState),
        VMSTATE_UINT16(shown.y, DcsdTouchState),
        VMSTATE_BOOL(shown.down, DcsdTouchState),
        VMSTATE_UINT8(sequence, DcsdTouchState),
        VMSTATE_UINT8(request, DcsdTouchState),
        VMSTATE_UINT8_ARRAY(message, DcsdTouchState, MESSAGE_MAX),
        VMSTATE_UINT8(length, DcsdTouchState),
        VMSTATE_UINT8(position, DcsdTouchState),
        VMSTATE_BOOL(touch_read, DcsdTouchState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property dcsd_properties[] = {
    DEFINE_PROP_UINT32("version", DcsdTouchState, version, DCSD_MOBIS),
};

static void dcsd_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->realize = dcsd_realize;
    dc->vmsd = &dcsd_vmstate;
    dc->user_creatable = false;         /* its interrupt line needs wiring */
    device_class_set_legacy_reset(dc, dcsd_reset);
    device_class_set_props(dc, dcsd_properties);
    slave->event = dcsd_event;
    slave->recv = dcsd_recv;
    slave->send = dcsd_send;
}

static const TypeInfo dcsd_types[] = {
    {
        .name = TYPE_DCSD_TOUCH,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(DcsdTouchState),
        .class_init = dcsd_class_init,
    },
};

DEFINE_TYPES(dcsd_types)

void dcsd_touch_create(I2CBus *bus, uint32_t version, qemu_irq irq)
{
    DeviceState *dev = DEVICE(i2c_slave_new(TYPE_DCSD_TOUCH, DCSD_ADDRESS));

    qdev_prop_set_uint32(dev, "version", version);
    i2c_slave_realize_and_unref(I2C_SLAVE(dev), bus, &error_fatal);
    qdev_connect_gpio_out(dev, 0, irq);
}
