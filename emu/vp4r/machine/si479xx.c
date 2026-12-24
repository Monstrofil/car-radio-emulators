/*
 * SPI end of a Silicon Labs Si479xx tuner, as the firmware's dev-silabs uses
 * it. What the commands do is left to a program on the other end of a chardev.
 *
 * One chip select period is one transfer:
 *   command:  code, arguments...               code is not 0
 *   reply:    00 | <- status (4 bytes), data...
 * Bit 7 of the first status byte says that the chip takes a command. It is
 * cleared here when a command ends and comes back with the program's answer.
 *
 * Guess: a chip in reset, or without a program, leaves its output low.
 *
 * Wire format of the chardev, both ways: a 16-bit little-endian length n, then
 * n bytes. To the program: a command, or n = 1 and 00 (reset) or n = 2 and
 * 00 01 (out of reset). From the program: status and data of the next replies.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "chardev/char-fe.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "chr_queue.h"
#include "si479xx.h"

OBJECT_DECLARE_SIMPLE_TYPE(Si479xxState, SI479XX)

#define STATUS_CTS      0x80
#define COMMAND_MAX     8192
#define REPLY_MAX       4096
#define QUEUE_BYTES     65536

struct Si479xxState {
    SSIPeripheral parent_obj;
    CharBackend chr;
    ChrQueue to_program;
    bool running;                       /* not in reset */
    uint32_t position;                  /* in the transfer */
    uint32_t in_length, reply_length;
    uint8_t in[COMMAND_MAX], reply[REPLY_MAX], message[2 + REPLY_MAX];
};

static void si_send(Si479xxState *s, const uint8_t *data, unsigned length)
{
    uint8_t header[2] = { length, length >> 8 };

    chr_queue_send(&s->to_program, header, sizeof(header), data, length);
}

static int si_set_cs(SSIPeripheral *dev, bool level)
{
    Si479xxState *s = SI479XX(dev);

    if (level && s->running && s->position && s->in[0]) {
        if (s->position > sizeof(s->in)) {
            qemu_log_mask(LOG_UNIMP, "si479xx: command of %u bytes\n",
                          s->position);
        } else {
            s->reply[0] &= ~STATUS_CTS;
            si_send(s, s->in, s->position);
        }
    }
    s->position = 0;
    return 0;
}

static uint32_t si_transfer(SSIPeripheral *dev, uint32_t value)
{
    Si479xxState *s = SI479XX(dev);
    uint32_t n = s->position++;

    if (n < sizeof(s->in)) {
        s->in[n] = value;
    }
    if (!s->running || s->in[0] || !n || n > s->reply_length) {
        return 0;
    }
    return s->reply[n - 1];
}

static int si_can_receive(void *opaque)
{
    Si479xxState *s = opaque;

    return sizeof(s->message) - s->in_length;
}

static void si_receive(void *opaque, const uint8_t *buf, int size)
{
    Si479xxState *s = opaque;

    memcpy(s->message + s->in_length, buf, size);
    s->in_length += size;
    while (s->in_length >= 2) {
        unsigned length = lduw_le_p(s->message);

        if (length > REPLY_MAX) {
            s->in_length = 0;           /* lost framing: start over */
            return;
        }
        if (s->in_length < 2 + length) {
            return;
        }
        if (s->running) {
            memcpy(s->reply, s->message + 2, length);
            s->reply_length = length;
        }
        s->in_length -= 2 + length;
        memmove(s->message, s->message + 2 + length, s->in_length);
    }
}

static void si_event(void *opaque, QEMUChrEvent event)
{
    Si479xxState *s = opaque;

    if (event == CHR_EVENT_CLOSED) {    /* the next program starts afresh */
        s->in_length = 0;
        chr_queue_closed(&s->to_program);
    }
}

static void si_set_reset(void *opaque, int line, int level)
{
    Si479xxState *s = opaque;
    uint8_t message[2] = { 0, 1 };

    if (s->running != !!level) {
        s->running = level;
        s->reply_length = 0;
        s->reply[0] = 0;
        si_send(s, message, level ? 2 : 1);
    }
}

static void si_reset(DeviceState *dev)
{
    Si479xxState *s = SI479XX(dev);

    s->running = false;
    s->position = s->reply_length = 0;
    s->reply[0] = 0;
    chr_queue_reset(&s->to_program);
}

static void si_realize(SSIPeripheral *dev, Error **errp)
{
    Si479xxState *s = SI479XX(dev);

    qdev_init_gpio_in(DEVICE(dev), si_set_reset, 1);
    chr_queue_init(&s->to_program, &s->chr, TYPE_SI479XX, QUEUE_BYTES);
    qemu_chr_fe_set_handlers(&s->chr, si_can_receive, si_receive, si_event,
                             NULL, s, NULL, true);
}

static const VMStateDescription si_vmstate = {
    .name = TYPE_SI479XX,
    .unmigratable = 1,          /* the program's state would be lost */
};

static const Property si_properties[] = {
    DEFINE_PROP_CHR("chardev", Si479xxState, chr),
};

static void si_class_init(ObjectClass *klass, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = si_realize;
    k->transfer = si_transfer;
    k->set_cs = si_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), si_reset);
    DEVICE_CLASS(klass)->vmsd = &si_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), si_properties);
}

static const TypeInfo si_types[] = {
    {
        .name = TYPE_SI479XX,
        .parent = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(Si479xxState),
        .class_init = si_class_init,
    },
};

DEFINE_TYPES(si_types)
