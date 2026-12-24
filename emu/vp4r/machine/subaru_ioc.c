/*
 * SPI end of the RH850 ("IOC") of the Subaru Gen 3.0 unit: framing and the two
 * handshake lines, as the firmware's dev-ipc expects them. What the messages
 * say is left to a program on the other end of a chardev.
 *
 * One chip select period is one transfer; the IOC pulses IPC_ACK after each.
 *   host writes:  A2 n | channel data...            n = 1 + length of the data
 *   host reads:   A1 00 | <- A1 n | <- channel data...     n = 0: no message
 * The IOC pulses IPC_REQ while it has a message. A single byte 5E, sent when
 * the driver starts, is taken as synchronisation.
 *
 * Guess: both lines rest high and pulse low; the driver only waits for the
 * interrupt, and which edge raises it is the guest's setting.
 *
 * Wire format of the chardev, both ways: length n, then n bytes from "channel".
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/fifo8.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "chr_queue.h"
#include "subaru_ioc.h"

OBJECT_DECLARE_SIMPLE_TYPE(SubaruIocState, SUBARU_IOC)

#define CMD_READ        0xa1
#define CMD_WRITE       0xa2
#define CMD_SYNC        0x5e
#define QUEUE_BYTES     65536
#define PULSE_US        20
#define ACK_DELAY_US    50
#define REQ_REPEAT_US   20000   /* ask again if the host did not come */

enum { IOC_IDLE, IOC_WRITE_BODY, IOC_READ_HEAD, IOC_READ_BODY };

struct SubaruIocState {
    SSIPeripheral parent_obj;
    CharBackend chr;
    ChrQueue to_program;
    qemu_irq req, ack;
    QEMUTimer *ack_timer, *req_timer;
    bool ack_low, req_low;
    uint8_t state;
    uint8_t in[256], out[256];
    uint32_t in_length, out_length, position;
    uint32_t announced;         /* by the host for the message it sends next */
    Fifo8 queue;                /* messages for the host: n, then n bytes */
};

/*
 * The queue has the chardev's format; a message counts when it is complete.
 * One without a channel byte is none and is dropped.
 */
static bool ioc_message_complete(SubaruIocState *s)
{
    while (!fifo8_is_empty(&s->queue) && !fifo8_peek(&s->queue)) {
        fifo8_pop(&s->queue);
    }
    return !fifo8_is_empty(&s->queue) &&
           fifo8_num_used(&s->queue) > fifo8_peek(&s->queue);
}

static void ioc_schedule_req(SubaruIocState *s, int64_t us)
{
    if (ioc_message_complete(s)) {
        timer_mod(s->req_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us);
    }
}

static void ioc_ack_tick(void *opaque)
{
    SubaruIocState *s = opaque;

    s->ack_low = !s->ack_low;
    qemu_set_irq(s->ack, !s->ack_low);
    if (s->ack_low) {
        timer_mod(s->ack_timer,
                  qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + PULSE_US);
    }
}

static void ioc_req_tick(void *opaque)
{
    SubaruIocState *s = opaque;

    s->req_low = !s->req_low;
    qemu_set_irq(s->req, !s->req_low);
    if (s->req_low) {
        timer_mod(s->req_timer,
                  qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + PULSE_US);
    } else {
        ioc_schedule_req(s, REQ_REPEAT_US);
    }
}

/* The chip select went away: look at what came in, prepare what goes out. */
static void ioc_end_of_transfer(SubaruIocState *s)
{
    uint8_t length;

    s->out_length = 0;
    switch (s->state) {
    case IOC_WRITE_BODY:
        if (s->in_length == 2 && s->announced != 2 && s->in[0] == CMD_WRITE) {
            /* the driver has not seen the ACK within 1 ms and starts again */
            s->announced = s->in[1];
            break;
        }
        s->state = IOC_IDLE;
        if (s->in_length != s->announced) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ioc: message of %u bytes, %u announced: dropped\n",
                          s->in_length, s->announced);
            return;             /* a guess: it does not acknowledge that */
        }
        length = s->in_length;
        if (!chr_queue_send(&s->to_program, &length, 1, s->in, length)) {
            return;             /* nor one for which it has no room */
        }
        break;
    case IOC_READ_HEAD:
        if (s->out[1]) {
            /* the program may have gone since: then the host reads zeros */
            if (ioc_message_complete(s) &&
                fifo8_peek(&s->queue) == s->out[1]) {
                s->out_length = fifo8_pop(&s->queue);
                for (unsigned i = 0; i < s->out_length; i++) {
                    s->out[i] = fifo8_pop(&s->queue);
                }
            }
            s->state = IOC_READ_BODY;
        } else {
            s->state = IOC_IDLE;
        }
        break;
    case IOC_READ_BODY:
        s->state = IOC_IDLE;
        ioc_schedule_req(s, ACK_DELAY_US + 2 * PULSE_US);
        break;
    default:
        if (s->in_length == 2 && s->in[0] == CMD_WRITE) {
            s->announced = s->in[1];
            s->state = IOC_WRITE_BODY;
        } else if (s->in_length == 2 && s->in[0] == CMD_READ) {
            s->out[0] = CMD_READ;
            s->out[1] = ioc_message_complete(s) ? fifo8_peek(&s->queue) : 0;
            s->out_length = 2;
            s->state = IOC_READ_HEAD;
        } else if (s->in_length != 1 || s->in[0] != CMD_SYNC) {
            qemu_log_mask(LOG_UNIMP, "ioc: transfer of %u bytes, first %02x\n",
                          s->in_length, s->in[0]);
        }
        break;
    }
    /* a new pulse, even if the host was faster than the last one */
    s->ack_low = false;
    qemu_set_irq(s->ack, 1);
    timer_mod(s->ack_timer,
              qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + ACK_DELAY_US);
}

static int ioc_set_cs(SSIPeripheral *dev, bool level)
{
    SubaruIocState *s = SUBARU_IOC(dev);

    if (level && s->in_length) {        /* high: no longer selected */
        ioc_end_of_transfer(s);
    }
    s->in_length = s->position = 0;
    return 0;
}

static uint32_t ioc_transfer(SSIPeripheral *dev, uint32_t value)
{
    SubaruIocState *s = SUBARU_IOC(dev);

    if (s->in_length < sizeof(s->in)) {
        s->in[s->in_length] = value;
    }
    s->in_length++;
    return s->position < s->out_length ? s->out[s->position++] : 0;
}

static int ioc_can_receive(void *opaque)
{
    SubaruIocState *s = opaque;

    return MIN(fifo8_num_free(&s->queue), 4096);
}

static void ioc_receive(void *opaque, const uint8_t *buf, int size)
{
    SubaruIocState *s = opaque;

    fifo8_push_all(&s->queue, buf, size);
    if (!timer_pending(s->req_timer)) {
        ioc_schedule_req(s, 0);
    }
}

static void ioc_event(void *opaque, QEMUChrEvent event)
{
    SubaruIocState *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        fifo8_reset(&s->queue);
        chr_queue_closed(&s->to_program);
    }
}

static void ioc_reset(DeviceState *dev)
{
    SubaruIocState *s = SUBARU_IOC(dev);

    timer_del(s->ack_timer);
    timer_del(s->req_timer);
    chr_queue_reset(&s->to_program);
    s->ack_low = s->req_low = false;
    s->state = IOC_IDLE;
    s->in_length = s->out_length = s->position = s->announced = 0;
    qemu_set_irq(s->ack, 1);
    qemu_set_irq(s->req, 1);
    ioc_schedule_req(s, REQ_REPEAT_US);
}

static void ioc_realize(SSIPeripheral *dev, Error **errp)
{
    SubaruIocState *s = SUBARU_IOC(dev);

    s->ack_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, ioc_ack_tick, s);
    s->req_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, ioc_req_tick, s);
    fifo8_create(&s->queue, QUEUE_BYTES);
    chr_queue_init(&s->to_program, &s->chr, TYPE_SUBARU_IOC, QUEUE_BYTES);
    qdev_init_gpio_out_named(DEVICE(dev), &s->req, SUBARU_IOC_REQ, 1);
    qdev_init_gpio_out_named(DEVICE(dev), &s->ack, SUBARU_IOC_ACK, 1);
    qemu_chr_fe_set_handlers(&s->chr, ioc_can_receive, ioc_receive, ioc_event,
                             NULL, s, NULL, true);
}

static const VMStateDescription ioc_vmstate = {
    .name = TYPE_SUBARU_IOC,
    .unmigratable = 1,          /* the peer's state would be lost */
};

static const Property ioc_properties[] = {
    DEFINE_PROP_CHR("chardev", SubaruIocState, chr),
};

static void ioc_class_init(ObjectClass *klass, void *data)
{
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = ioc_realize;
    k->transfer = ioc_transfer;
    k->set_cs = ioc_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), ioc_reset);
    DEVICE_CLASS(klass)->vmsd = &ioc_vmstate;
    device_class_set_props(DEVICE_CLASS(klass), ioc_properties);
}

static const TypeInfo ioc_types[] = {
    {
        .name = TYPE_SUBARU_IOC,
        .parent = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(SubaruIocState),
        .class_init = ioc_class_init,
    },
};

DEFINE_TYPES(ioc_types)
