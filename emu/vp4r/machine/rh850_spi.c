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
 * Only what the driver uses is modelled: McSPI channel 0, and EDMA3 A-synced
 * transfers with linking and completion interrupts.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "rh850_spi.h"

/* ------------------------------------------------------------------------
 * EDMA3 channel controller. Global registers at 0x1000 and the shadow region
 * registers at 0x2000.. act on the same state.
 */
OBJECT_DECLARE_SIMPLE_TYPE(Dra7EdmaState, DRA7_EDMA)

#define EDMA_SIZE       0x8000
#define EDMA_PARAM      0x4000
#define EDMA_CHANNELS   64
#define EDMA_OPT_TCINTEN (1u << 20)
#define EDMA_LINK_NULL  0xffff

struct PaRam {
    uint32_t opt, src, a_b_cnt, dst, src_dst_bidx, link_bcntrld,
             src_dst_cidx, ccnt;
};

struct Dra7EdmaState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint64_t event, enabled, int_enabled, int_pending;
    uint32_t regs[EDMA_SIZE / 4];       /* PaRAM and everything else */
};

static void edma_update(Dra7EdmaState *s)
{
    qemu_set_irq(s->irq, (s->int_pending & s->int_enabled) != 0);
}

/* One A-synchronised transfer: ACNT bytes of the channel's PaRAM set. */
static void edma_transfer(Dra7EdmaState *s, unsigned ch)
{
    struct PaRam *p = (struct PaRam *)&s->regs[EDMA_PARAM / 4 + ch * 8];
    uint32_t acnt = p->a_b_cnt & 0xffff, bcnt = p->a_b_cnt >> 16;
    g_autofree uint8_t *buf = NULL;

    if (!acnt || !bcnt || !p->ccnt) {
        return;                         /* null or exhausted set */
    }
    buf = g_malloc(acnt);
    address_space_read(&address_space_memory, p->src, MEMTXATTRS_UNSPECIFIED,
                       buf, acnt);
    address_space_write(&address_space_memory, p->dst, MEMTXATTRS_UNSPECIFIED,
                        buf, acnt);
    p->src += (int16_t)p->src_dst_bidx;
    p->dst += (int16_t)(p->src_dst_bidx >> 16);
    bcnt--;
    if (bcnt) {
        p->a_b_cnt = acnt | bcnt << 16;
        return;
    }
    if (p->ccnt > 1) {
        p->ccnt--;
        p->a_b_cnt = acnt | (p->link_bcntrld & 0xffff0000);
        p->src += (int16_t)p->src_dst_cidx;
        p->dst += (int16_t)(p->src_dst_cidx >> 16);
        return;
    }
    if (p->opt & EDMA_OPT_TCINTEN) {
        s->int_pending |= 1ull << ((p->opt >> 12) & 0x3f);
    }
    if ((p->link_bcntrld & 0xffff) != EDMA_LINK_NULL) {
        uint32_t from = p->link_bcntrld & (EDMA_SIZE - 1) & ~31;

        memcpy(p, &s->regs[from / 4], sizeof(*p));
    } else {
        memset(p, 0, sizeof(*p));
        p->link_bcntrld = EDMA_LINK_NULL;
    }
    edma_update(s);
}

/* A peripheral's DMA request. */
static void edma_event(Dra7EdmaState *s, unsigned ch)
{
    if (s->enabled & (1ull << ch)) {
        edma_transfer(s, ch);
    } else {
        s->event |= 1ull << ch;
    }
}

/* The 64-bit register pairs: low and high word of *value, chosen by offset. */
static uint32_t half(uint64_t value, hwaddr reg)
{
    return reg & 4 ? value >> 32 : value;
}

static uint64_t spread(uint32_t value, hwaddr reg)
{
    return (uint64_t)value << (reg & 4 ? 32 : 0);
}

/* Offset within the register block shared by 0x1000 and the shadow regions */
static int edma_region_reg(hwaddr offset)
{
    if (offset >= 0x1000 && offset < 0x1080) {
        return offset - 0x1000;
    }
    if (offset >= 0x2000 && offset < 0x3000 && (offset & 0x1ff) < 0x80) {
        return offset & 0x1ff;
    }
    return -1;
}

static uint64_t edma_read(void *opaque, hwaddr offset, unsigned size)
{
    Dra7EdmaState *s = opaque;
    int reg = edma_region_reg(offset);

    if (reg < 0) {
        return s->regs[offset / 4];
    }
    switch (reg & ~4) {
    case 0x00:                          /* ER */
        return half(s->event, reg);
    case 0x20:                          /* EER */
        return half(s->enabled, reg);
    case 0x50:                          /* IER */
        return half(s->int_enabled, reg);
    case 0x68:                          /* IPR */
        return half(s->int_pending, reg);
    default:                            /* SER and friends: nothing missed */
        return 0;
    }
}

static void edma_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Dra7EdmaState *s = opaque;
    int reg = edma_region_reg(offset);
    uint64_t bits;

    if (reg < 0) {
        s->regs[offset / 4] = value;
        return;
    }
    bits = spread(value, reg);
    switch (reg & ~4) {
    case 0x08:                          /* ECR */
        s->event &= ~bits;
        break;
    case 0x10:                          /* ESR: started by software */
        for (unsigned ch = 0; ch < EDMA_CHANNELS; ch++) {
            if (bits & (1ull << ch)) {
                edma_transfer(s, ch);
            }
        }
        break;
    case 0x28:                          /* EECR */
        s->enabled &= ~bits;
        break;
    case 0x30:                          /* EESR */
        s->enabled |= bits;
        break;
    case 0x58:                          /* IECR */
        s->int_enabled &= ~bits;
        break;
    case 0x60:                          /* IESR */
        s->int_enabled |= bits;
        break;
    case 0x70:                          /* ICR */
        s->int_pending &= ~bits;
        break;
    }
    edma_update(s);
}

static const MemoryRegionOps edma_ops = {
    .read = edma_read,
    .write = edma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void edma_reset(DeviceState *dev)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

    s->event = s->enabled = s->int_enabled = s->int_pending = 0;
    memset(s->regs, 0, sizeof(s->regs));
}

static void edma_init(Object *obj)
{
    Dra7EdmaState *s = DRA7_EDMA(obj);

    memory_region_init_io(&s->iomem, obj, &edma_ops, s, TYPE_DRA7_EDMA,
                          EDMA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription edma_vmstate = {
    .name = TYPE_DRA7_EDMA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(event, Dra7EdmaState),
        VMSTATE_UINT64(enabled, Dra7EdmaState),
        VMSTATE_UINT64(int_enabled, Dra7EdmaState),
        VMSTATE_UINT64(int_pending, Dra7EdmaState),
        VMSTATE_UINT32_ARRAY(regs, Dra7EdmaState, EDMA_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void edma_class_init(ObjectClass *klass, void *data)
{
    DEVICE_CLASS(klass)->vmsd = &edma_vmstate;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), edma_reset);
}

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

struct Dra7McspiState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    CharBackend chr;
    Dra7EdmaState *edma;
    QEMUTimer *rest;            /* finishes a transfer after its first word */
    bool armed;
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

    qemu_chr_fe_write_all(&s->chr, header, sizeof(header));
    if (length) {
        qemu_chr_fe_write_all(&s->chr, data, length);
    }
}

static bool mcspi_is_armed(Dra7McspiState *s)
{
    uint32_t dma = MCSPI_CONF_DMAR | MCSPI_CONF_DMAW;

    return (s->regs[MCSPI_CH0CTRL / 4] & 1) &&
           (s->regs[MCSPI_CH0CONF / 4] & dma) == dma;
}

/* Clock one word: the slave's TX request is served before its RX request. */
static void mcspi_clock_word(Dra7McspiState *s)
{
    edma_event(s->edma, EDMA_CH_TX);
    s->miso[s->position] = s->regs[MCSPI_TX0 / 4];
    s->regs[MCSPI_RX0 / 4] = s->mosi[s->position];
    edma_event(s->edma, EDMA_CH_RX);
    s->position++;
}

static void mcspi_finish(void *opaque)
{
    Dra7McspiState *s = opaque;

    while (s->position < s->length) {
        mcspi_clock_word(s);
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
    mcspi_clock_word(s);
    /*
     * The driver links a one-word PaRAM set to the set of the remaining words
     * and expects a completion interrupt for each, so give it time to take
     * the first one.
     */
    timer_mod(s->rest, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 200);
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

static void mcspi_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Dra7McspiState *s = opaque;

    if (offset == MCSPI_SYSCONFIG && (value & 2)) {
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
    Dra7McspiState *s = DRA7_MCSPI_SLAVE(dev);

    timer_del(s->rest);
    s->armed = false;
    s->in_length = 0;
    memset(s->regs, 0, sizeof(s->regs));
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
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mcspi_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(rest, Dra7McspiState),
        VMSTATE_BOOL(armed, Dra7McspiState),
        VMSTATE_UINT8_ARRAY(mosi, Dra7McspiState, FRAME_MAX),
        VMSTATE_UINT8_ARRAY(miso, Dra7McspiState, FRAME_MAX),
        VMSTATE_UINT32(length, Dra7McspiState),
        VMSTATE_UINT32(position, Dra7McspiState),
        VMSTATE_UINT32_ARRAY(regs, Dra7McspiState, 0x200 / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void mcspi_realize(DeviceState *dev, Error **errp)
{
    Dra7McspiState *s = DRA7_MCSPI_SLAVE(dev);

    s->rest = timer_new_us(QEMU_CLOCK_VIRTUAL, mcspi_finish, s);
    qemu_chr_fe_set_handlers(&s->chr, mcspi_can_receive, mcspi_receive, NULL,
                             NULL, s, NULL, true);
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
void vp4r_rh850_spi_create(Chardev *master, qemu_irq edma_irq)
{
    DeviceState *edma = qdev_new(TYPE_DRA7_EDMA);
    DeviceState *spi = qdev_new(TYPE_DRA7_MCSPI_SLAVE);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(edma), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(edma), 0, DRA7_EDMA_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(edma), 0, edma_irq);

    DRA7_MCSPI_SLAVE(spi)->edma = DRA7_EDMA(edma);
    qdev_prop_set_chr(spi, "chardev", master);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(spi), 0, DRA7_MCSPI1_BASE);
}

static const TypeInfo rh850_spi_types[] = {
    {
        .name = TYPE_DRA7_EDMA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7EdmaState),
        .instance_init = edma_init,
        .class_init = edma_class_init,
    }, {
        .name = TYPE_DRA7_MCSPI_SLAVE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7McspiState),
        .instance_init = mcspi_init,
        .class_init = mcspi_class_init,
    }
};

DEFINE_TYPES(rh850_spi_types)
