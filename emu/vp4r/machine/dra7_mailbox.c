/*
 * TI DRA74x mailbox module (system mailboxes 2 to 13): twelve queues of four
 * messages, four users with an interrupt each. Which CPU is which user is a
 * matter of the interrupt crossbar and of the software.
 *
 * Register layout from Linux' omap-mailbox.c (type 2) and the public AM572x
 * manual.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/fifo32.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "dra7_mailbox.h"

#define QUEUES      12
#define QUEUE_DEPTH 4

#define R_REVISION    0x000
#define R_SYSCONFIG   0x010
#define R_MESSAGE     0x040
#define R_FIFOSTATUS  0x080
#define R_MSGSTATUS   0x0c0
#define R_IRQ         0x100     /* 0x10 for each user: */
#define R_IRQ_RAW     0x0
#define R_IRQ_CLR     0x4
#define R_IRQ_ENABLE  0x8
#define R_IRQ_DISABLE 0xc
#define R_IRQ_EOI     0x140

/* Two bits for each queue in the interrupt registers */
#define NEW_MESSAGE(queue) (1u << ((queue) * 2))
#define NOT_FULL(queue)    (2u << ((queue) * 2))

OBJECT_DECLARE_SIMPLE_TYPE(Dra7MailboxState, DRA7_MAILBOX)

struct Dra7MailboxState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq[DRA7_MAILBOX_USERS];
    Fifo32 queue[QUEUES];
    uint32_t sysconfig;
    uint32_t lost;                              /* queues that ran over */
    uint32_t status[DRA7_MAILBOX_USERS], enable[DRA7_MAILBOX_USERS];
};

/* An event stays pending as long as its cause does, whatever is cleared */
static void mailbox_update(Dra7MailboxState *s)
{
    uint32_t cause = 0;

    for (int i = 0; i < QUEUES; i++) {
        if (!fifo32_is_empty(&s->queue[i])) {
            cause |= NEW_MESSAGE(i);
        }
        if (!fifo32_is_full(&s->queue[i])) {
            cause |= NOT_FULL(i);
        }
    }
    for (int i = 0; i < DRA7_MAILBOX_USERS; i++) {
        s->status[i] |= cause;
        qemu_set_irq(s->irq[i], (s->status[i] & s->enable[i]) != 0);
    }
}

static void mailbox_clear(Dra7MailboxState *s)
{
    for (int i = 0; i < QUEUES; i++) {
        fifo32_reset(&s->queue[i]);
    }
    memset(s->status, 0, sizeof(s->status));
    memset(s->enable, 0, sizeof(s->enable));
    s->sysconfig = s->lost = 0;
    mailbox_update(s);
}

static uint64_t mailbox_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7MailboxState *s = opaque;
    int queue = (offset & 0x3f) / 4, user = (offset - R_IRQ) / 0x10;
    uint32_t value = 0;

    switch (offset) {
    case R_REVISION:
        return 0x400;
    case R_SYSCONFIG:
        return s->sysconfig;
    case R_MESSAGE ... R_MESSAGE + QUEUES * 4 - 1:
        if (!fifo32_is_empty(&s->queue[queue])) {
            value = fifo32_pop(&s->queue[queue]);
            mailbox_update(s);
        }
        return value;
    case R_FIFOSTATUS ... R_FIFOSTATUS + QUEUES * 4 - 1:
        return fifo32_is_full(&s->queue[queue]);
    case R_MSGSTATUS ... R_MSGSTATUS + QUEUES * 4 - 1:
        return fifo32_num_used(&s->queue[queue]);
    case R_IRQ ... R_IRQ + DRA7_MAILBOX_USERS * 0x10 - 1:
        switch (offset & 0xf) {
        case R_IRQ_RAW:
            return s->status[user];
        case R_IRQ_CLR:
            return s->status[user] & s->enable[user];
        default:
            return s->enable[user];
        }
    case R_IRQ_EOI:
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "dra7.mailbox: read 0x%" HWADDR_PRIx "\n", offset);
    return 0;
}

static void mailbox_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    Dra7MailboxState *s = opaque;
    int queue = (offset & 0x3f) / 4, user = (offset - R_IRQ) / 0x10;

    switch (offset) {
    case R_SYSCONFIG:
        if (value & 1) {                        /* soft reset, done at once */
            mailbox_clear(s);
        }
        s->sysconfig = value & ~1;
        return;
    case R_MESSAGE ... R_MESSAGE + QUEUES * 4 - 1:
        if (fifo32_is_full(&s->queue[queue])) {
            if (!(s->lost & (1 << queue))) {    /* said once */
                qemu_log_mask(LOG_GUEST_ERROR, "dra7.mailbox: queue %d is "
                              "full, messages lost\n", queue);
            }
            s->lost |= 1 << queue;
            return;
        }
        fifo32_push(&s->queue[queue], value);
        break;
    case R_IRQ ... R_IRQ + DRA7_MAILBOX_USERS * 0x10 - 1:
        switch (offset & 0xf) {
        case R_IRQ_RAW:
            s->status[user] |= value;
            break;
        case R_IRQ_CLR:
            s->status[user] &= ~value;
            break;
        case R_IRQ_ENABLE:
            s->enable[user] |= value;
            break;
        case R_IRQ_DISABLE:
            s->enable[user] &= ~value;
            break;
        }
        break;
    case R_IRQ_EOI:                             /* the lines are levels */
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "dra7.mailbox: write 0x%" HWADDR_PRIx
                      " <- 0x%" PRIx64 "\n", offset, value);
        return;
    }
    mailbox_update(s);
}

static const MemoryRegionOps mailbox_ops = {
    .read = mailbox_read,
    .write = mailbox_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static const VMStateDescription queue_vmstate = {
    .name = TYPE_DRA7_MAILBOX "-queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(fifo, Fifo32),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription mailbox_vmstate = {
    .name = TYPE_DRA7_MAILBOX,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(queue, Dra7MailboxState, QUEUES, 1, queue_vmstate,
                             Fifo32),
        VMSTATE_UINT32(sysconfig, Dra7MailboxState),
        VMSTATE_UINT32(lost, Dra7MailboxState),
        VMSTATE_UINT32_ARRAY(status, Dra7MailboxState, DRA7_MAILBOX_USERS),
        VMSTATE_UINT32_ARRAY(enable, Dra7MailboxState, DRA7_MAILBOX_USERS),
        VMSTATE_END_OF_LIST()
    }
};

static void mailbox_reset(DeviceState *dev)
{
    mailbox_clear(DRA7_MAILBOX(dev));
}

static void mailbox_init(Object *obj)
{
    Dra7MailboxState *s = DRA7_MAILBOX(obj);

    memory_region_init_io(&s->iomem, obj, &mailbox_ops, s, TYPE_DRA7_MAILBOX,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int i = 0; i < DRA7_MAILBOX_USERS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    for (int i = 0; i < QUEUES; i++) {
        fifo32_create(&s->queue[i], QUEUE_DEPTH);
    }
}

static void mailbox_finalize(Object *obj)
{
    for (int i = 0; i < QUEUES; i++) {
        fifo32_destroy(&DRA7_MAILBOX(obj)->queue[i]);
    }
}

static void mailbox_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), mailbox_reset);
    DEVICE_CLASS(klass)->vmsd = &mailbox_vmstate;
}

static const TypeInfo mailbox_types[] = {
    {
        .name = TYPE_DRA7_MAILBOX,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7MailboxState),
        .instance_init = mailbox_init,
        .instance_finalize = mailbox_finalize,
        .class_init = mailbox_class_init,
    },
};

DEFINE_TYPES(mailbox_types)
