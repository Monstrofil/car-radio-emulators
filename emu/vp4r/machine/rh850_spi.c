/*
 * The J6 side of the RH850 IPC link. ps_ipc talks to the RH850 through
 * spi-dm814xslave: McSPI1 in slave mode, both directions moved by EDMA3.
 * The RH850 is the SPI master; here it is a program on the other end of a
 * chardev (guest/rh850.py), so that all message logic stays outside QEMU.
 *
 * Wire format of the chardev, both ways: a 16-bit little-endian length
 * followed by that many bytes.
 *   QEMU -> master   length 0: the slave has armed a transfer
 *                    length N: the N bytes the slave sent in the last transfer
 *   master -> QEMU   N bytes to clock into the armed slave
 * The GPIO handshake lines (SREQ, SRDY) are not used: "armed" is read from the
 * controller itself.
 *
 * Only what the driver uses is modelled: McSPI channel 0.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "chr_queue.h"
#include "dra7_edma.h"
#include "rh850_spi.h"

/* ------------------------------------------------------------------------
 * McSPI, one channel, slave. Data moves only through the two DMA requests.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7McspiState, DRA7_MCSPI_SLAVE)

#define MCSPI_SYSCONFIG 0x110
#define MCSPI_SYSSTATUS 0x114
#define MCSPI_CH0CONF   0x12c
#define MCSPI_CH0STAT   0x130
#define MCSPI_CH0CTRL   0x134
#define MCSPI_TX0       0x138
#define MCSPI_RX0       0x13c
#define MCSPI_CONF_DMAW (1u << 14)
#define MCSPI_CONF_DMAR (1u << 15)
/* EDMA channels of McSPI1 channel 0, as spi-dm814xslave port 0 programs them */
#define EDMA_CH_TX      34
#define EDMA_CH_RX      35
#define FRAME_MAX       512
/* What waits for a master that does not read; it answers each message */
#define QUEUE_MAX       (64 * KiB)

struct Dra7McspiState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    CharBackend chr;
    ChrQueue queue;             /* a snapshot has a new master: not in it */
    DeviceState *edma;
    QEMUTimer *rest;            /* finishes a transfer after its first word */
    bool armed;
    bool loading;               /* the TX request of this word is made */
    uint8_t mosi[FRAME_MAX], miso[FRAME_MAX];
    unsigned length, position;
    uint8_t in[2 + FRAME_MAX];
    unsigned in_length;
    uint32_t regs[0x200 / 4];
    bool resumed;               /* tell the new master about an armed slave */
};

static void mcspi_send(Dra7McspiState *s, const uint8_t *data, unsigned length)
{
    uint8_t header[2] = { length, length >> 8 };

    chr_queue_send(&s->queue, header, sizeof(header), data, length);
}

static bool mcspi_is_armed(Dra7McspiState *s)
{
    uint32_t dma = MCSPI_CONF_DMAR | MCSPI_CONF_DMAW;

    return (s->regs[MCSPI_CH0CTRL / 4] & 1) &&
           (s->regs[MCSPI_CH0CONF / 4] & dma) == dma;
}

/*
 * Clock one word: the slave's TX request is served before its RX request. False:
 * the EDMA has yet to serve the last request. The master of the real link keeps
 * a pace at which that does not happen, so this one waits.
 */
static bool mcspi_clock_word(Dra7McspiState *s)
{
    if (dra7_edma_busy(s->edma)) {
        return false;
    }
    if (!s->loading) {
        s->loading = true;
        dra7_edma_event(s->edma, EDMA_CH_TX);
        if (dra7_edma_busy(s->edma)) {
            return false;
        }
    }
    s->loading = false;
    s->miso[s->position] = s->regs[MCSPI_TX0 / 4];
    s->regs[MCSPI_RX0 / 4] = s->mosi[s->position];
    dra7_edma_event(s->edma, EDMA_CH_RX);
    s->position++;
    return true;
}

static void mcspi_go_on_in(Dra7McspiState *s, int us)
{
    timer_mod(s->rest, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us);
}

static void mcspi_go_on(void *opaque)
{
    Dra7McspiState *s = opaque;

    while (s->position < s->length) {
        bool first = s->position == 0;

        if (!mcspi_clock_word(s)) {
            mcspi_go_on_in(s, 20);
            return;
        }
        if (first) {
            /*
             * The driver links a one-word PaRAM set to the set of the remaining
             * words and expects a completion interrupt for each, so give it time
             * to take the first one.
             */
            mcspi_go_on_in(s, 200);
            return;
        }
    }
    if (dra7_edma_busy(s->edma)) {              /* the last word */
        mcspi_go_on_in(s, 20);
        return;
    }
    mcspi_send(s, s->miso, s->length);
}

static void mcspi_transfer(Dra7McspiState *s, const uint8_t *data,
                           unsigned length)
{
    if (!s->armed) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "mcspi: transfer while the slave is not armed\n");
        return;
    }
    s->armed = false;
    memcpy(s->mosi, data, length);
    s->length = length;
    s->position = 0;
    s->loading = false;
    mcspi_go_on(s);
}

static int mcspi_can_receive(void *opaque)
{
    Dra7McspiState *s = opaque;

    return sizeof(s->in) - s->in_length;
}

static void mcspi_receive(void *opaque, const uint8_t *buf, int size)
{
    Dra7McspiState *s = opaque;

    memcpy(s->in + s->in_length, buf, size);
    s->in_length += size;
    while (s->in_length >= 2) {
        unsigned length = lduw_le_p(s->in);

        if (!length || length > FRAME_MAX) {
            s->in_length = 0;           /* lost framing: start over */
            return;
        }
        if (s->in_length < 2 + length) {
            return;
        }
        mcspi_transfer(s, s->in + 2, length);
        s->in_length -= 2 + length;
        memmove(s->in, s->in + 2 + length, s->in_length);
    }
}

static uint64_t mcspi_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7McspiState *s = opaque;

    switch (offset) {
    case MCSPI_SYSSTATUS:
        return 1;                       /* reset done */
    case MCSPI_CH0STAT:
        return 0x6;                     /* TXS, EOT */
    default:
        return s->regs[offset / 4];
    }
}

/* What has come of the next frame stays: the framing would be lost with it. */
static void mcspi_clear(Dra7McspiState *s)
{
    timer_del(s->rest);
    s->armed = s->loading = false;
    s->length = s->position = 0;
    memset(s->regs, 0, sizeof(s->regs));
}

static void mcspi_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7McspiState *s = opaque;

    if (offset == MCSPI_SYSCONFIG && (value & 2)) {
        mcspi_clear(s);
        value = 1;      /* soft reset done; the driver waits for AUTOIDLE */
    }
    s->regs[offset / 4] = value;
    if (offset == MCSPI_CH0CTRL || offset == MCSPI_CH0CONF) {
        bool armed = mcspi_is_armed(s);

        if (armed && !s->armed) {
            s->armed = true;
            mcspi_send(s, NULL, 0);
        } else if (!armed) {
            s->armed = false;
        }
    }
}

static const MemoryRegionOps mcspi_ops = {
    .read = mcspi_read,
    .write = mcspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mcspi_reset(DeviceState *dev)
{
    mcspi_clear(DRA7_MCSPI_SLAVE(dev));
    chr_queue_reset(&DRA7_MCSPI_SLAVE(dev)->queue);
}

static int mcspi_post_load(void *opaque, int version_id)
{
    Dra7McspiState *s = opaque;

    s->in_length = 0;
    s->resumed = true;
    return s->length > FRAME_MAX || s->position > s->length ? -EINVAL : 0;
}

/* The master of a resumed VM is a new process that has seen nothing yet. */
static void mcspi_vm_state(void *opaque, bool running, RunState state)
{
    Dra7McspiState *s = opaque;

    if (running && s->resumed) {
        s->resumed = false;
        if (s->armed) {
            mcspi_send(s, NULL, 0);
        }
    }
}

static const VMStateDescription mcspi_vmstate = {
    .name = TYPE_DRA7_MCSPI_SLAVE,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = mcspi_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(rest, Dra7McspiState),
        VMSTATE_BOOL(armed, Dra7McspiState),
        VMSTATE_BOOL(loading, Dra7McspiState),
        VMSTATE_UINT8_ARRAY(mosi, Dra7McspiState, FRAME_MAX),
        VMSTATE_UINT8_ARRAY(miso, Dra7McspiState, FRAME_MAX),
        VMSTATE_UINT32(length, Dra7McspiState),
        VMSTATE_UINT32(position, Dra7McspiState),
        VMSTATE_UINT32_ARRAY(regs, Dra7McspiState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void mcspi_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_CLOSED) {
        chr_queue_closed(&DRA7_MCSPI_SLAVE(opaque)->queue);
    }
}

static void mcspi_realize(DeviceState *dev, Error **errp)
{
    Dra7McspiState *s = DRA7_MCSPI_SLAVE(dev);

    s->rest = timer_new_us(QEMU_CLOCK_VIRTUAL, mcspi_go_on, s);
    chr_queue_init(&s->queue, &s->chr, "mcspi", QUEUE_MAX);
    qemu_chr_fe_set_handlers(&s->chr, mcspi_can_receive, mcspi_receive,
                             mcspi_event, NULL, s, NULL, true);
    qemu_add_vm_change_state_handler(mcspi_vm_state, s);
}

static void mcspi_init(Object *obj)
{
    Dra7McspiState *s = DRA7_MCSPI_SLAVE(obj);

    memory_region_init_io(&s->iomem, obj, &mcspi_ops, s,
                          TYPE_DRA7_MCSPI_SLAVE, 0x200);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const Property mcspi_properties[] = {
    DEFINE_PROP_CHR("chardev", Dra7McspiState, chr),
};

static void mcspi_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = mcspi_realize;
    dc->vmsd = &mcspi_vmstate;
    device_class_set_legacy_reset(dc, mcspi_reset);
    device_class_set_props(dc, mcspi_properties);
}

/* ------------------------------------------------------------------------ */
void vp4r_rh850_spi_create(Chardev *master, DeviceState *edma)
{
    DeviceState *spi = qdev_new(TYPE_DRA7_MCSPI_SLAVE);

    DRA7_MCSPI_SLAVE(spi)->edma = edma;
    qdev_prop_set_chr(spi, "chardev", master);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(spi), 0, DRA7_MCSPI1_BASE);
}

static const TypeInfo rh850_spi_types[] = {
    {
        .name = TYPE_DRA7_MCSPI_SLAVE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7McspiState),
        .instance_init = mcspi_init,
        .class_init = mcspi_class_init,
    }
};

DEFINE_TYPES(rh850_spi_types)
