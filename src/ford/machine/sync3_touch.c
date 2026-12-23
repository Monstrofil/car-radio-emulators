/*
 * The touch controller of the 8 inch SYNC 3 display modules: an Atmel
 * mXT641T, firmware 1.1.AA, at I2C address 0x4b behind the FPD-Link, fed by
 * QEMU's pointer.
 *
 * Sources:
 *   protocol       the firmware's devi-atmel-mxt, mxt-app and libmaxtouch.so;
 *                  the Linux driver atmel_mxt_ts.c
 *   object table   addresses, sizes and instances are in the module's
 *                  configuration files, which the firmware carries. The report
 *                  IDs are not. They were solved for from the checksum of the
 *                  information block, which those files name too, for this chip
 *                  and for the mXT641TD: with the counts below the checksum
 *                  comes out as 0xa25a63. That is a consistent table, not
 *                  proof that each count is the real one.
 *   configuration  the chip starts blank, as from the chip factory. The firmware
 *                  sees the wrong checksum and loads its file into the chip.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "omap5.h"

OBJECT_DECLARE_SIMPLE_TYPE(Sync3TouchState, SYNC3_TOUCH)

#define MEMORY_SIZE     4096
#define INFO_SIZE       7
#define T117_ADDRESS    250
#define T37_ADDRESS     1540            /* diagnostic data, read only */
#define T44_ADDRESS     1670            /* message count */
#define T5_ADDRESS      1671            /* message processor */
#define T5_SIZE         11              /* the last byte is a checksum */
#define MESSAGE_SIZE    (T5_SIZE - 1)
#define T6_ADDRESS      1682            /* command processor */
#define   T6_RESET      0
#define   T6_BACKUP     1
#define   T6_CALIBRATE  2
#define   T6_REPORT_ALL 3
#define CONFIG_START    1826            /* what the configuration CRC covers */
#define CONFIG_END      3314
#define T7_ADDRESS      2389            /* power: idle and active interval */
#define T25_ADDRESS     2468            /* self test */
#define   T25_RUN       0x03            /* of byte 0: enable, report */
#define   T25_COMMAND   1
#define   T25_PASS      0xfe
#define T100_ADDRESS    3035            /* touch screen */
#define   T100_REPORT   0x03            /* of byte 0: enable, report */
#define   T100_XRANGE   13
#define   T100_YRANGE   24
#define QUEUE_LENGTH    32
#define NO_MESSAGE      0xff

#define T6_STATUS_RESET 0x80
/* T100 touch status: detect, type finger, event */
#define TOUCH_DOWN      0x94
#define TOUCH_MOVE      0x91
#define TOUCH_UP        0x15

static const struct {
    uint8_t type;
    uint16_t address;
    uint8_t size, instances, report_ids;
} objects[] = {
    { 117, T117_ADDRESS, 215, 6, 0 },    { 37, T37_ADDRESS, 130, 1, 0 },
    { 44, T44_ADDRESS, 1, 1, 0 }, { 5, T5_ADDRESS, T5_SIZE, 1, 0 },
    { 6, T6_ADDRESS, 7, 1, 1 }, { 68, 1689, 73, 1, 1 },
    { 38, 1762, 64, 1, 0 },     { 71, CONFIG_START, 200, 1, 0 },
    { 110, 2026, 40, 9, 0 },    { 118, 2386, 3, 1, 1 },
    { 7, T7_ADDRESS, 5, 1, 0 }, { 8, 2394, 15, 1, 0 },
    { 15, 2409, 11, 2, 1 },     { 18, 2431, 2, 1, 0 },
    { 19, 2433, 16, 1, 1 },     { 24, 2449, 19, 1, 4 },
    { 25, T25_ADDRESS, 22, 1, 1 }, { 27, 2490, 7, 1, 1 },
    { 40, 2497, 5, 1, 0 },      { 42, 2502, 13, 1, 0 },
    { 46, 2515, 12, 1, 1 },     { 47, 2527, 46, 1, 0 },
    { 56, 2573, 36, 1, 1 },     { 61, 2609, 5, 6, 1 },
    { 65, 2639, 23, 3, 1 },     { 70, 2708, 10, 20, 1 },
    { 72, 2908, 85, 1, 1 },     { 77, 2993, 2, 1, 0 },
    { 78, 2995, 12, 1, 0 },     { 79, 3007, 4, 3, 0 },
    { 80, 3019, 12, 1, 1 },     { 84, 3031, 4, 1, 1 },
    { 100, T100_ADDRESS, 60, 1, 18 }, { 101, 3095, 30, 1, 0 },
    { 104, 3125, 11, 1, 0 },    { 108, 3136, 75, 1, 1 },
    { 109, 3211, 9, 1, 1 },     { 111, 3220, 27, 3, 0 },
    { 112, 3301, 5, 2, 1 },     { 113, 3311, 3, 1, 0 },
};

struct Sync3TouchState {
    I2CSlave parent_obj;
    qemu_irq chg;                       /* low while messages wait */
    bool power;
    uint8_t memory[MEMORY_SIZE];
    uint8_t nvram[CONFIG_END - CONFIG_START];
    uint32_t checksum;                  /* of the configuration */
    uint16_t address;
    uint8_t address_bytes;              /* of the two that start a write */
    uint8_t message[MESSAGE_SIZE];      /* the one being read */
    uint8_t queue[QUEUE_LENGTH][MESSAGE_SIZE];
    uint8_t head, count;
    uint32_t x, y;                      /* pointer, 0..INPUT_EVENT_ABS_MAX */
    uint32_t reported_x, reported_y;
    bool down, reported_down;
};

static uint32_t mxt_crc24(const uint8_t *data, size_t size)
{
    uint32_t crc = 0;

    for (size_t i = 0; i < size; i += 2) {
        crc = crc << 1 ^ (data[i] | (i + 1 < size ? data[i + 1] : 0) << 8);
        if (crc & 0x1000000) {
            crc ^= 0x80001b;
        }
    }
    return crc & 0xffffff;
}

/* The first report ID of an object: they are counted through the table. */
static uint8_t touch_report_id(uint8_t type)
{
    uint8_t id = 1;

    for (int i = 0; objects[i].type != type; i++) {
        id += objects[i].instances * objects[i].report_ids;
    }
    return id;
}

static void touch_queue(Sync3TouchState *s, const uint8_t *message)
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
    qemu_set_irq(s->chg, 0);
}

static void touch_queue_status(Sync3TouchState *s, uint8_t status)
{
    uint8_t message[MESSAGE_SIZE] = { touch_report_id(6), status };

    message[2] = s->checksum;
    message[3] = s->checksum >> 8;
    message[4] = s->checksum >> 16;
    touch_queue(s, message);
}

static void touch_chip_reset(Sync3TouchState *s)
{
    uint8_t *info = s->memory, *entry = info + INFO_SIZE;
    static const uint8_t id[INFO_SIZE] = {
        0xa4, 0x18, 0x11, 0xaa,         /* family, variant, version, build */
        0x20, 0x14, ARRAY_SIZE(objects),
    };

    memset(s->memory, 0, sizeof(s->memory));
    memcpy(info, id, INFO_SIZE);
    for (int i = 0; i < ARRAY_SIZE(objects); i++, entry += 6) {
        entry[0] = objects[i].type;
        stw_le_p(entry + 1, objects[i].address);
        entry[3] = objects[i].size - 1;
        entry[4] = objects[i].instances - 1;
        entry[5] = objects[i].report_ids;
    }
    st24_le_p(entry, mxt_crc24(info, entry - info));

    memcpy(s->memory + CONFIG_START, s->nvram, sizeof(s->nvram));
    s->checksum = mxt_crc24(s->nvram, sizeof(s->nvram));
    s->head = s->count = 0;
    s->reported_down = false;
    if (s->power) {
        touch_queue_status(s, T6_STATUS_RESET);
        touch_queue_status(s, 0);
    } else {
        qemu_set_irq(s->chg, 1);
    }
}

static uint8_t touch_recv(I2CSlave *slave)
{
    Sync3TouchState *s = SYNC3_TOUCH(slave);
    uint16_t address = s->address;
    unsigned offset = address - T5_ADDRESS;

    s->address = MIN(address + 1, MEMORY_SIZE - 1);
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
            if (--s->count == 0) {
                qemu_set_irq(s->chg, 1);
            }
        }
    }
    if (offset == MESSAGE_SIZE - 1) {
        s->address = T5_ADDRESS;        /* a longer read gets the next one */
    }
    return s->message[offset];
}

static void touch_command(Sync3TouchState *s, unsigned command, uint8_t data)
{
    switch (command) {
    case T6_RESET:
        if (data == 0xa5) {
            qemu_log_mask(LOG_UNIMP, "touch: no bootloader\n");
        }
        touch_chip_reset(s);
        break;
    case T6_BACKUP:
        memcpy(s->nvram, s->memory + CONFIG_START, sizeof(s->nvram));
        s->checksum = mxt_crc24(s->nvram, sizeof(s->nvram));
        touch_queue_status(s, 0);
        break;
    case T6_CALIBRATE:
        break;
    case T6_REPORT_ALL:
        touch_queue_status(s, 0);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "touch: command %u <- 0x%02x\n", command,
                      data);
    }
}

static void touch_write(Sync3TouchState *s, uint16_t address, uint8_t data)
{
    if (address - T6_ADDRESS < 7u) {
        if (data) {
            touch_command(s, address - T6_ADDRESS, data);
        }
        return;                         /* reads 0: done */
    }
    if (address >= T37_ADDRESS && address < T6_ADDRESS) {
        return;                         /* the configuration file has T37 too */
    }
    if (address < T117_ADDRESS) {
        qemu_log_mask(LOG_GUEST_ERROR, "touch: write to %u\n", address);
        return;
    }
    s->memory[address] = data;
    if (address == T25_ADDRESS + T25_COMMAND && data &&
        (s->memory[T25_ADDRESS] & T25_RUN) == T25_RUN) {
        uint8_t message[MESSAGE_SIZE] = { touch_report_id(25), T25_PASS };

        s->memory[address] = 0;
        touch_queue(s, message);
    }
}

static int touch_send(I2CSlave *slave, uint8_t data)
{
    Sync3TouchState *s = SYNC3_TOUCH(slave);

    if (s->address_bytes < 2) {         /* little endian register address */
        s->address = s->address_bytes++ ? s->address | data << 8 : data;
        s->address %= MEMORY_SIZE;
    } else {
        uint16_t address = s->address;

        s->address = MIN(address + 1, MEMORY_SIZE - 1);
        touch_write(s, address, data);
    }
    return 0;
}

static int touch_event(I2CSlave *slave, enum i2c_event event)
{
    Sync3TouchState *s = SYNC3_TOUCH(slave);

    if (!s->power) {
        return -1;
    }
    if (event == I2C_START_SEND) {
        s->address_bytes = 0;
    }
    return 0;
}

static void touch_input(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    Sync3TouchState *s = SYNC3_TOUCH(dev);
    InputMoveEvent *move;

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        move = evt->u.abs.data;
        *(move->axis == INPUT_AXIS_X ? &s->x : &s->y) =
            MIN(MAX(move->value, 0), INPUT_EVENT_ABS_MAX);
    } else if (evt->type == INPUT_EVENT_KIND_BTN &&
               evt->u.btn.data->button == INPUT_BUTTON_LEFT) {
        s->down = evt->u.btn.data->down;
    }
}

static void touch_input_sync(DeviceState *dev)
{
    Sync3TouchState *s = SYNC3_TOUCH(dev);
    const uint8_t *t7 = s->memory + T7_ADDRESS;
    const uint8_t *t100 = s->memory + T100_ADDRESS;
    uint8_t message[MESSAGE_SIZE] = { touch_report_id(100) + 2 };
    uint32_t x, y;

    /* off, asleep, or not configured to report */
    if (!s->power || !t7[0] || !t7[1] ||
        (t100[0] & T100_REPORT) != T100_REPORT) {
        return;
    }
    x = (uint64_t)s->x * lduw_le_p(t100 + T100_XRANGE) / INPUT_EVENT_ABS_MAX;
    y = (uint64_t)s->y * lduw_le_p(t100 + T100_YRANGE) / INPUT_EVENT_ABS_MAX;
    if (s->down != s->reported_down) {
        message[1] = s->down ? TOUCH_DOWN : TOUCH_UP;
    } else if (s->down && (x != s->reported_x || y != s->reported_y)) {
        message[1] = TOUCH_MOVE;
    } else {
        return;
    }
    stw_le_p(message + 2, x);
    stw_le_p(message + 4, y);
    s->reported_x = x;
    s->reported_y = y;
    s->reported_down = s->down;
    touch_queue(s, message);
}

static const QemuInputHandler touch_input_handler = {
    .name = "SYNC 3 touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = touch_input,
    .sync = touch_input_sync,
};

static void touch_set_power(void *opaque, int n, int level)
{
    Sync3TouchState *s = opaque;

    if (s->power != !!level) {
        s->power = level;
        touch_chip_reset(s);
    }
}

static void touch_realize(DeviceState *dev, Error **errp)
{
    Sync3TouchState *s = SYNC3_TOUCH(dev);

    qdev_init_gpio_out_named(dev, &s->chg, "chg", 1);
    qdev_init_gpio_in_named(dev, touch_set_power, "power", 1);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &touch_input_handler));
}

static const VMStateDescription touch_vmstate = {
    .name = TYPE_SYNC3_TOUCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Sync3TouchState),
        VMSTATE_BOOL(power, Sync3TouchState),
        VMSTATE_UINT8_ARRAY(memory, Sync3TouchState, MEMORY_SIZE),
        VMSTATE_UINT8_ARRAY(nvram, Sync3TouchState, CONFIG_END - CONFIG_START),
        VMSTATE_UINT32(checksum, Sync3TouchState),
        VMSTATE_UINT16(address, Sync3TouchState),
        VMSTATE_UINT8(address_bytes, Sync3TouchState),
        VMSTATE_UINT8_ARRAY(message, Sync3TouchState, MESSAGE_SIZE),
        VMSTATE_UINT8_2DARRAY(queue, Sync3TouchState, QUEUE_LENGTH,
                              MESSAGE_SIZE),
        VMSTATE_UINT8(head, Sync3TouchState),
        VMSTATE_UINT8(count, Sync3TouchState),
        VMSTATE_UINT32(x, Sync3TouchState),
        VMSTATE_UINT32(y, Sync3TouchState),
        VMSTATE_UINT32(reported_x, Sync3TouchState),
        VMSTATE_UINT32(reported_y, Sync3TouchState),
        VMSTATE_BOOL(down, Sync3TouchState),
        VMSTATE_BOOL(reported_down, Sync3TouchState),
        VMSTATE_END_OF_LIST()
    }
};

static void touch_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->realize = touch_realize;
    dc->vmsd = &touch_vmstate;
    slave->recv = touch_recv;
    slave->send = touch_send;
    slave->event = touch_event;
}

static const TypeInfo touch_types[] = {
    {
        .name = TYPE_SYNC3_TOUCH,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(Sync3TouchState),
        .class_init = touch_class_init,
    },
};

DEFINE_TYPES(touch_types)
