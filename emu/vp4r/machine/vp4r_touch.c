/*
 * The head unit's touch panel: an Atmel maXTouch controller at I2C address
 * 0x4a on the fifth I2C controller, fed by QEMU's pointer.
 *
 * Modelled from what the guest's mtouch driver, libmtouch-atmel-vp4.so, does
 * (docs/touch-controller.md): it reads the
 * information block and object table, resets the chip through the command
 * processor, compares the configuration checksum with its mtouch.conf and
 * then, on every falling edge of the CHG line, reads the message count and the
 * messages. Only what that driver touches exists; configuration writes are
 * stored and have no effect.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/input.h"
#include "vp4r_touch.h"

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rTouchState, VP4R_TOUCH)

/* The sensor's own resolution, as the guest configures its mtouch driver */
#define SENSOR_WIDTH    1024
#define SENSOR_HEIGHT   768

/* Identity and configuration checksum that the unit's mtouch.conf names */
#define MXT_FAMILY      164
#define MXT_VARIANT     24
#define MXT_VERSION     16
#define MXT_BUILD       170
#define MXT_CONFIG_CRC  0x87E6CD

#define MEMORY_SIZE     4096
#define INFO_SIZE       7
#define T44_ADDRESS     0x100           /* message count, one byte */
#define T5_ADDRESS      0x101           /* message processor */
#define T5_SIZE         10              /* the last byte is a checksum */
#define MESSAGE_SIZE    (T5_SIZE - 1)   /* what the driver reads of one */
#define T6_ADDRESS      0x10b           /* command processor */
#define T6_RESET        0               /* offset of its reset command */
#define QUEUE_LENGTH    32

/* Report ids, in the order of the objects that own them */
#define T6_REPORT_ID    1
#define T100_REPORT_ID  2               /* screen status, reserved, touches */
#define T100_REPORT_IDS 12
#define FINGER_REPORT_ID (T100_REPORT_ID + 2)
#define NO_MESSAGE      0xff

#define T6_STATUS_RESET 0x80
/* T100 touch status: detect, type finger, event */
#define TOUCH_DOWN      0x94
#define TOUCH_MOVE      0x91
#define TOUCH_UP        0x15

static const struct {
    uint8_t type;
    uint16_t address;
    uint8_t size, report_ids;
} objects[] = {
    { 44,  T44_ADDRESS, 1, 0 },
    { 5,   T5_ADDRESS,  T5_SIZE, 0 },
    { 6,   T6_ADDRESS,  6, 1 },
    { 38,  1762, 64, 0 },
    { 7,   2389, 5, 0 },
    { 8,   2394, 15, 0 },
    { 18,  2431, 2, 0 },
    { 42,  2502, 13, 0 },
    { 100, 3000, 60, T100_REPORT_IDS },
};

struct Vp4rTouchState {
    I2CSlave parent_obj;
    qemu_irq chg;                       /* low while messages wait */
    uint8_t memory[MEMORY_SIZE];
    uint16_t address;
    uint8_t address_bytes;              /* of the two that start a write */
    uint8_t message[MESSAGE_SIZE];      /* the one being read */
    bool message_read;                  /* in this transfer */
    uint8_t queue[QUEUE_LENGTH][MESSAGE_SIZE];
    uint8_t head, count;
    /* the pointer, in sensor units, and what has been reported of it */
    uint32_t x, y, reported_x, reported_y;
    bool down, reported_down;
};

/* Each call is a new falling edge, even if the line was already low. */
static void touch_signal(Vp4rTouchState *s)
{
    qemu_set_irq(s->chg, 1);
    if (s->count) {
        qemu_set_irq(s->chg, 0);
    }
}

static void touch_queue(Vp4rTouchState *s, const uint8_t *message)
{
    unsigned last = (s->head + s->count - 1) % QUEUE_LENGTH;

    /* a guest that does not keep up gets the latest position only */
    if (s->count && message[1] == TOUCH_MOVE &&
        s->queue[last][0] == message[0] && s->queue[last][1] == TOUCH_MOVE) {
        memcpy(s->queue[last], message, MESSAGE_SIZE);
    } else {
        if (s->count == QUEUE_LENGTH) {             /* nobody reads */
            s->head = (s->head + 1) % QUEUE_LENGTH;
            s->count--;
        }
        memcpy(s->queue[(s->head + s->count) % QUEUE_LENGTH], message,
               MESSAGE_SIZE);
        s->count++;
    }
    touch_signal(s);
}

static void touch_queue_reset(Vp4rTouchState *s)
{
    uint8_t message[MESSAGE_SIZE] = {
        T6_REPORT_ID, T6_STATUS_RESET, MXT_CONFIG_CRC & 0xff,
        (MXT_CONFIG_CRC >> 8) & 0xff, MXT_CONFIG_CRC >> 16,
    };

    s->head = s->count = 0;
    touch_queue(s, message);
}

static void touch_queue_contact(Vp4rTouchState *s, uint8_t status)
{
    uint8_t message[MESSAGE_SIZE] = {
        FINGER_REPORT_ID, status, s->x & 0xff, s->x >> 8,
        s->y & 0xff, s->y >> 8,
    };

    s->reported_x = s->x;
    s->reported_y = s->y;
    s->reported_down = status != TOUCH_UP;
    touch_queue(s, message);
}

static uint8_t touch_read_byte(Vp4rTouchState *s)
{
    uint16_t address = s->address;
    unsigned offset = address - T5_ADDRESS;

    if (address < MEMORY_SIZE - 1) {
        s->address++;
    }
    if (address == T44_ADDRESS) {
        return s->count;
    }
    if (offset >= MESSAGE_SIZE) {
        return s->memory[address];
    }
    if (offset == 0) {
        memset(s->message, 0, sizeof(s->message));
        s->message[0] = NO_MESSAGE;
        if (s->count) {
            memcpy(s->message, s->queue[s->head], MESSAGE_SIZE);
            s->head = (s->head + 1) % QUEUE_LENGTH;
            s->count--;
            s->message_read = true;
        }
    }
    if (offset == MESSAGE_SIZE - 1) {
        s->address = T5_ADDRESS;        /* a longer read gets the next one */
    }
    return s->message[offset];
}

static uint8_t touch_recv(I2CSlave *slave)
{
    return touch_read_byte(VP4R_TOUCH(slave));
}

static int touch_send(I2CSlave *slave, uint8_t data)
{
    Vp4rTouchState *s = VP4R_TOUCH(slave);

    if (s->address_bytes < 2) {         /* little endian register address */
        s->address = s->address_bytes++ ? s->address | data << 8 : data;
        if (s->address_bytes == 2) {
            s->address %= MEMORY_SIZE;
        }
        return 0;
    }
    s->memory[s->address] = data;
    if (s->address == T6_ADDRESS + T6_RESET && data) {
        s->memory[s->address] = 0;
        touch_queue_reset(s);
    }
    if (s->address < MEMORY_SIZE - 1) {
        s->address++;
    }
    return 0;
}

static int touch_event(I2CSlave *slave, enum i2c_event event)
{
    Vp4rTouchState *s = VP4R_TOUCH(slave);

    if (event == I2C_START_SEND) {
        s->address_bytes = 0;
    } else if (event == I2C_FINISH && s->message_read) {
        s->message_read = false;
        touch_signal(s);
    }
    return 0;
}

static void touch_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    Vp4rTouchState *s = VP4R_TOUCH(dev);
    InputMoveEvent *move;

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:          /* VNC, QMP */
        move = evt->u.abs.data;
        if (move->axis == INPUT_AXIS_X) {
            s->x = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX, 0,
                                         SENSOR_WIDTH - 1);
        } else {
            s->y = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX, 0,
                                         SENSOR_HEIGHT - 1);
        }
        break;
    case INPUT_EVENT_KIND_REL:          /* the monitor's mouse_move */
        move = evt->u.rel.data;
        if (move->axis == INPUT_AXIS_X) {
            s->x = MIN(MAX((int64_t)s->x + move->value, 0), SENSOR_WIDTH - 1);
        } else {
            s->y = MIN(MAX((int64_t)s->y + move->value, 0), SENSOR_HEIGHT - 1);
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->u.btn.data->button == INPUT_BUTTON_LEFT) {
            s->down = evt->u.btn.data->down;
        }
        break;
    default:
        break;
    }
}

static void touch_input_sync(DeviceState *dev)
{
    Vp4rTouchState *s = VP4R_TOUCH(dev);

    if (s->down != s->reported_down) {
        touch_queue_contact(s, s->down ? TOUCH_DOWN : TOUCH_UP);
    } else if (s->down &&
               (s->x != s->reported_x || s->y != s->reported_y)) {
        touch_queue_contact(s, TOUCH_MOVE);
    }
}

static const QemuInputHandler touch_input_handler = {
    .name = "VP4R touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_REL,
    .event = touch_input,
    .sync = touch_input_sync,
};

static void touch_reset(DeviceState *dev)
{
    Vp4rTouchState *s = VP4R_TOUCH(dev);
    uint8_t *info = s->memory;
    uint8_t *entry = info + INFO_SIZE;

    memset(s->memory, 0, sizeof(s->memory));
    info[0] = MXT_FAMILY;
    info[1] = MXT_VARIANT;
    info[2] = MXT_VERSION;
    info[3] = MXT_BUILD;
    info[4] = 32;                       /* matrix lines; nothing reads them */
    info[5] = 19;
    info[6] = ARRAY_SIZE(objects);
    for (int i = 0; i < ARRAY_SIZE(objects); i++, entry += 6) {
        entry[0] = objects[i].type;
        stw_le_p(entry + 1, objects[i].address);
        entry[3] = objects[i].size - 1;
        entry[4] = 0;                   /* one instance */
        entry[5] = objects[i].report_ids;
    }
    s->address = 0;
    s->address_bytes = 0;
    s->message_read = false;
    s->x = s->y = s->reported_x = s->reported_y = 0;
    s->down = s->reported_down = false;
    touch_queue_reset(s);
}

static void touch_realize(DeviceState *dev, Error **errp)
{
    Vp4rTouchState *s = VP4R_TOUCH(dev);

    qdev_init_gpio_out(dev, &s->chg, 1);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &touch_input_handler));
}

static const VMStateDescription touch_vmstate = {
    .name = TYPE_VP4R_TOUCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Vp4rTouchState),
        VMSTATE_UINT8_ARRAY(memory, Vp4rTouchState, MEMORY_SIZE),
        VMSTATE_UINT16(address, Vp4rTouchState),
        VMSTATE_UINT8(address_bytes, Vp4rTouchState),
        VMSTATE_UINT8_ARRAY(message, Vp4rTouchState, MESSAGE_SIZE),
        VMSTATE_BOOL(message_read, Vp4rTouchState),
        VMSTATE_UINT8_2DARRAY(queue, Vp4rTouchState, QUEUE_LENGTH,
                              MESSAGE_SIZE),
        VMSTATE_UINT8(head, Vp4rTouchState),
        VMSTATE_UINT8(count, Vp4rTouchState),
        VMSTATE_UINT32(x, Vp4rTouchState),
        VMSTATE_UINT32(y, Vp4rTouchState),
        VMSTATE_UINT32(reported_x, Vp4rTouchState),
        VMSTATE_UINT32(reported_y, Vp4rTouchState),
        VMSTATE_BOOL(down, Vp4rTouchState),
        VMSTATE_BOOL(reported_down, Vp4rTouchState),
        VMSTATE_END_OF_LIST()
    }
};

static void touch_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->realize = touch_realize;
    device_class_set_legacy_reset(dc, touch_reset);
    dc->vmsd = &touch_vmstate;
    slave->recv = touch_recv;
    slave->send = touch_send;
    slave->event = touch_event;
}

static const TypeInfo touch_info = {
    .name = TYPE_VP4R_TOUCH,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Vp4rTouchState),
    .class_init = touch_class_init,
};

static void touch_register_types(void)
{
    type_register_static(&touch_info);
}

type_init(touch_register_types)

void vp4r_touch_create(I2CBus *bus, qemu_irq chg)
{
    DeviceState *dev = DEVICE(i2c_slave_create_simple(bus, TYPE_VP4R_TOUCH,
                                                      0x4a));

    qdev_connect_gpio_out(dev, 0, chg);
}
