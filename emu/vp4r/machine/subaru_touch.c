/*
 * The Subaru unit's touch panel: a Cypress TrueTouch controller at I2C address
 * 0x24, fed by QEMU's pointer.
 *
 * Modelled from what the guest's mtouch driver, libmtouch-cypress-j6.so.1,
 * does. After reset the controller is in its boot loader. The driver sends two
 * boot loader packets, "enter" (0x38) and "launch application" (0x3b); the
 * application starts in system information mode, where a table of offsets
 * describes its registers; the driver then selects operating mode. From there
 * on each falling edge of the interrupt line makes it read one touch report.
 * A null command every few seconds checks that the controller still answers.
 *
 * The layout of the registers is the controller's own choice, which the driver
 * reads from it. The versions and identity below are placeholders: the driver
 * only logs them. Flashing and the test mode are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "ui/console.h"
#include "ui/input.h"
#include "subaru_touch.h"

OBJECT_DECLARE_SIMPLE_TYPE(SubaruTouchState, SUBARU_TOUCH)

/* The unit's graphics.conf: width=1024,height=1024 */
#define SENSOR_SIZE     1024
/*
 * ... of which the display covers the first 780 rows, says the unit's
 * scaling.conf. (640 on units with the file /fs/data/flags/touch_h640.)
 */
#define VISIBLE_ROWS    780

/* Register 0 */
#define MODE_BOOTLOADER 0x01
#define MODE_MASK       0x70
#define MODE_OPERATING  0x00
#define MODE_SYSINFO    0x10
#define MODE_CHANGE     0x08            /* the host asks; clears when done */

/* System information mode: where its tables are, and their sizes */
#define INFO_CYDATA     0x10
#define INFO_MFGID_SIZE 4
#define INFO_PCFG       (INFO_CYDATA + 0x1a + INFO_MFGID_SIZE)
#define INFO_OPCFG      (INFO_PCFG + 13)
#define INFO_DDATA      (INFO_OPCFG + 0x22)
#define INFO_MDATA      (INFO_DDATA + 8)
#define INFO_SIZE       (INFO_MDATA + 8)

/* Operating mode */
#define OP_COMMAND      0x02
#define OP_COMMAND_DONE 0x40
#define OP_REPORT       0x08            /* length, status, touches, records */
#define OP_TOUCHES      (OP_REPORT + 2)
#define OP_RECORD       (OP_REPORT + 3)
#define RECORD_SIZE     6               /* x, y, contact, event */

enum { EVENT_DOWN = 1, EVENT_MOVE = 2, EVENT_UP = 3 };

/* Boot loader packets: ff 01 command length16 data crc16 17 */
#define PACKET_MIN      8
#define BL_ENTER        0x38
#define BL_LAUNCH       0x3b
#define GENERATION_4    0x90            /* "Family: Gen 4" */

/* Guesses; the driver waits 400 ms after a reset and does not poll. */
#define BOOT_TIME_MS    50
#define REPLY_TIME_MS   1
#define LAUNCH_TIME_MS  20
#define MODE_TIME_MS    5

typedef enum { IN_RESET, BOOTLOADER, APPLICATION } Program;

struct SubaruTouchState {
    I2CSlave parent_obj;
    qemu_irq irq;
    QEMUTimer *timer;                   /* end of what it is doing */
    Program program;
    bool launching;
    uint8_t registers[256];
    uint8_t reply[32];
    uint8_t reply_length;
    uint8_t pointer, position;          /* register; offset in the transfer */
    uint8_t written[32];
    uint8_t written_length;
    /* the pointer, in sensor units, and what has been reported of it */
    uint32_t x, y, reported_x, reported_y;
    bool down, reported_down;
};

static void touch_after(SubaruTouchState *s, unsigned ms)
{
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

static void touch_signal(SubaruTouchState *s)
{
    qemu_irq_raise(s->irq);
    qemu_irq_lower(s->irq);
}

/* The checksum of boot loader packets, as calculate_bootloader_crc() does it */
static uint16_t touch_crc(const uint8_t *data, unsigned length)
{
    uint16_t crc = 0xffff;

    while (length--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = crc & 1 ? (crc >> 1) ^ 0x8408 : crc >> 1;
        }
    }
    return bswap16(~crc);
}

static void touch_load_info(SubaruTouchState *s)
{
    uint8_t *r = s->registers, *opcfg = r + INFO_OPCFG;

    memset(r, 0, sizeof(s->registers));
    r[0] = MODE_SYSINFO;
    stw_be_p(r + 0x02, INFO_SIZE);
    stw_be_p(r + 0x04, INFO_CYDATA);
    stw_be_p(r + 0x06, INFO_PCFG);      /* test data: none */
    stw_be_p(r + 0x08, INFO_PCFG);
    stw_be_p(r + 0x0a, INFO_OPCFG);
    stw_be_p(r + 0x0c, INFO_DDATA);
    stw_be_p(r + 0x0e, INFO_MDATA);
    r[INFO_CYDATA + 0x12] = INFO_MFGID_SIZE;
    stw_be_p(r + INFO_PCFG + 6, SENSOR_SIZE);
    stw_be_p(r + INFO_PCFG + 8, SENSOR_SIZE);
    opcfg[0] = OP_COMMAND;
    opcfg[1] = OP_REPORT;
    stw_be_p(opcfg + 2, 3 + RECORD_SIZE);
    opcfg[5] = OP_TOUCHES;
    opcfg[7] = 1;                       /* touches at once */
    opcfg[8] = RECORD_SIZE;
    /* fields of a record: byte offset (5 bits) and shift, size in bits */
    opcfg[0x09] = 0;                    /* x */
    opcfg[0x0a] = 16;
    opcfg[0x0b] = 2;                    /* y */
    opcfg[0x0c] = 16;
    opcfg[0x0f] = 4;                    /* contact */
    opcfg[0x10] = 5;
    opcfg[0x11] = 5;                    /* event */
    opcfg[0x12] = 2;
}

static void touch_timer(void *opaque)
{
    SubaruTouchState *s = opaque;

    if (s->program == IN_RESET) {
        s->program = BOOTLOADER;
        s->registers[0] = s->registers[1] = MODE_BOOTLOADER;
    } else if (s->launching) {
        s->launching = false;
        s->program = APPLICATION;
        touch_load_info(s);
    } else if (s->program == APPLICATION) {
        uint8_t mode = s->registers[0] & MODE_MASK;

        if (mode == MODE_SYSINFO) {
            touch_load_info(s);
        } else {
            memset(s->registers, 0, sizeof(s->registers));
            s->registers[0] = mode;
            s->registers[OP_COMMAND] = OP_COMMAND_DONE;
        }
    }
    touch_signal(s);
}

static void touch_restart(SubaruTouchState *s)
{
    s->program = IN_RESET;
    s->launching = false;
    s->reply_length = s->written_length = s->pointer = 0;
    s->reported_down = false;
    memset(s->registers, 0, sizeof(s->registers));
    touch_after(s, BOOT_TIME_MS);
}

static void touch_reset_line(void *opaque, int n, int level)
{
    SubaruTouchState *s = opaque;

    if (level) {
        touch_restart(s);
    } else {
        s->program = IN_RESET;
        timer_del(s->timer);
    }
}

static void touch_packet(SubaruTouchState *s)
{
    const uint8_t *packet = s->written;
    unsigned length = s->written_length;
    uint8_t *reply = s->reply;

    if (length < PACKET_MIN || packet[0] != 0xff || packet[1] != 1 ||
        lduw_le_p(packet + 3) != length - PACKET_MIN ||
        packet[length - 1] != 0x17 ||
        lduw_le_p(packet + length - 3) != touch_crc(packet + 1, length - 4)) {
        qemu_log_mask(LOG_GUEST_ERROR, "touch: bad boot loader packet\n");
        return;
    }
    switch (packet[2]) {
    case BL_ENTER:
        memset(reply, 0, sizeof(s->reply));
        reply[0] = 1;
        stw_le_p(reply + 2, 8);         /* silicon id, revision, version */
        reply[4] = GENERATION_4;
        stw_le_p(reply + 12, touch_crc(reply, 12));
        reply[14] = 0x17;
        s->reply_length = 15;
        touch_after(s, REPLY_TIME_MS);
        break;
    case BL_LAUNCH:
        s->reply_length = 0;
        s->launching = true;
        touch_after(s, LAUNCH_TIME_MS);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "touch: boot loader command %02x\n",
                      packet[2]);
        break;
    }
}

static void touch_written(SubaruTouchState *s)
{
    unsigned address = s->pointer;

    if (s->program == BOOTLOADER) {
        if (address == 0) {
            touch_packet(s);
        }
        return;
    }
    if (s->program != APPLICATION) {
        return;
    }
    for (unsigned i = 0; i < s->written_length; i++, address++) {
        uint8_t value = s->written[i];

        if (address == 0) {
            if (value & MODE_CHANGE) {
                if ((value & MODE_MASK) > MODE_SYSINFO) {
                    qemu_log_mask(LOG_UNIMP, "touch: mode %02x\n", value);
                    continue;           /* it stays as it is */
                }
                s->registers[0] = value;
                touch_after(s, MODE_TIME_MS);
            }
        } else if (s->registers[0] == MODE_OPERATING && address == OP_COMMAND) {
            if (value) {
                qemu_log_mask(LOG_UNIMP, "touch: command %02x\n", value);
                s->registers[address] = value;
            } else {
                s->registers[address] = OP_COMMAND_DONE;
            }
        }
    }
}

static uint8_t touch_recv(I2CSlave *slave)
{
    SubaruTouchState *s = SUBARU_TOUCH(slave);
    unsigned position = s->position++;

    if (s->program == BOOTLOADER && s->reply_length) {
        return position < s->reply_length ? s->reply[position] : 0;
    }
    return s->registers[(s->pointer + position) & 0xff];
}

static int touch_send(I2CSlave *slave, uint8_t data)
{
    SubaruTouchState *s = SUBARU_TOUCH(slave);

    if (s->position++ == 0) {
        s->pointer = data;
        if (s->program == BOOTLOADER) {
            s->reply_length = 0;
        }
    } else if (s->written_length < sizeof(s->written)) {
        s->written[s->written_length++] = data;
    }
    return 0;
}

static int touch_event(I2CSlave *slave, enum i2c_event event)
{
    SubaruTouchState *s = SUBARU_TOUCH(slave);

    if (event == I2C_START_SEND && s->program == IN_RESET) {
        return -1;                      /* no acknowledge */
    }
    if (event != I2C_NACK && s->written_length) {
        touch_written(s);
        s->written_length = 0;
    }
    s->position = 0;
    return 0;
}

static void touch_report(SubaruTouchState *s, uint8_t event)
{
    uint8_t *record = s->registers + OP_RECORD;

    if (s->program != APPLICATION || s->registers[0] != MODE_OPERATING) {
        return;
    }
    s->reported_x = s->x;
    s->reported_y = s->y;
    s->reported_down = event != EVENT_UP;
    s->registers[OP_REPORT] = 3 + RECORD_SIZE;
    s->registers[OP_TOUCHES] = 1;
    stw_be_p(record, s->x);
    stw_be_p(record + 2, s->y);
    record[4] = 0;
    record[5] = event;
    touch_signal(s);
}

static uint32_t touch_moved(uint32_t old, int64_t by, unsigned size)
{
    return MIN(MAX((int64_t)old + by, 0), size - 1);
}

static void touch_input(DeviceState *dev, QemuConsole *console,
                        InputEvent *evt)
{
    SubaruTouchState *s = SUBARU_TOUCH(dev);
    InputMoveEvent *move;

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:
        move = evt->u.abs.data;
        if (move->axis == INPUT_AXIS_X) {
            s->x = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX,
                                         0, SENSOR_SIZE - 1);
        } else {
            s->y = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                         INPUT_EVENT_ABS_MAX,
                                         0, VISIBLE_ROWS - 1);
        }
        break;
    case INPUT_EVENT_KIND_REL:          /* the monitor's mouse_move */
        move = evt->u.rel.data;
        if (move->axis == INPUT_AXIS_X) {
            s->x = touch_moved(s->x, move->value, SENSOR_SIZE);
        } else {
            s->y = touch_moved(s->y, move->value, VISIBLE_ROWS);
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
    SubaruTouchState *s = SUBARU_TOUCH(dev);

    if (s->down != s->reported_down) {
        touch_report(s, s->down ? EVENT_DOWN : EVENT_UP);
    } else if (s->down &&
               (s->x != s->reported_x || s->y != s->reported_y)) {
        touch_report(s, EVENT_MOVE);
    }
}

static const QemuInputHandler touch_input_handler = {
    .name = "Subaru touch panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_REL,
    .event = touch_input,
    .sync = touch_input_sync,
};

static void touch_reset(DeviceState *dev)
{
    SubaruTouchState *s = SUBARU_TOUCH(dev);

    s->x = s->y = s->reported_x = s->reported_y = 0;
    s->down = false;
    s->position = 0;
    qemu_irq_raise(s->irq);
    touch_restart(s);
}

static void touch_realize(DeviceState *dev, Error **errp)
{
    SubaruTouchState *s = SUBARU_TOUCH(dev);

    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, touch_timer, s);
    qdev_init_gpio_out(dev, &s->irq, 1);
    qdev_init_gpio_in_named(dev, touch_reset_line, SUBARU_TOUCH_RESET, 1);
    qemu_input_handler_activate(
        qemu_input_handler_register(dev, &touch_input_handler));
}

static void touch_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *slave = I2C_SLAVE_CLASS(klass);

    dc->realize = touch_realize;
    device_class_set_legacy_reset(dc, touch_reset);
    slave->recv = touch_recv;
    slave->send = touch_send;
    slave->event = touch_event;
}

static const TypeInfo touch_info = {
    .name = TYPE_SUBARU_TOUCH,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(SubaruTouchState),
    .class_init = touch_class_init,
};

static void touch_register_types(void)
{
    type_register_static(&touch_info);
}

type_init(touch_register_types)

DeviceState *subaru_touch_create(I2CBus *bus, qemu_irq irq)
{
    DeviceState *dev = DEVICE(i2c_slave_create_simple(bus, TYPE_SUBARU_TOUCH,
                                                      0x24));

    qdev_connect_gpio_out(dev, 0, irq);
    return dev;
}
