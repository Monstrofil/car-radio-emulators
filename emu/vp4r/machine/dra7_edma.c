/*
 * EDMA3 channel controller of the DRA74x: A- and AB-synchronised transfers
 * with linking and completion interrupts. Not modelled: chaining, QDMA, missed
 * events, error interrupts, the event map (channel n takes event n).
 *
 * Global registers at 0x1000 and the shadow region registers at 0x2000.. act
 * on the same state.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "dra7_edma.h"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7EdmaState, DRA7_EDMA)

#define EDMA_SIZE       0x8000
#define EDMA_PARAM      0x4000
#define EDMA_CHANNELS   64
#define EDMA_OPT_SYNCDIM (1u << 2)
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

/* One event: ACNT bytes, or BCNT times that if the set is AB-synchronised. */
static void edma_transfer(Dra7EdmaState *s, unsigned ch)
{
    struct PaRam *p = (struct PaRam *)&s->regs[EDMA_PARAM / 4 + ch * 8];
    uint32_t acnt = p->a_b_cnt & 0xffff, bcnt = p->a_b_cnt >> 16;
    uint32_t src = p->src, dst = p->dst;
    g_autofree uint8_t *buf = NULL;

    if (!acnt || !bcnt || !p->ccnt) {
        return;                         /* null or exhausted set */
    }
    buf = g_malloc(acnt);
    do {
        address_space_read(&address_space_memory, p->src,
                           MEMTXATTRS_UNSPECIFIED, buf, acnt);
        address_space_write(&address_space_memory, p->dst,
                            MEMTXATTRS_UNSPECIFIED, buf, acnt);
        p->src += (int16_t)p->src_dst_bidx;
        p->dst += (int16_t)(p->src_dst_bidx >> 16);
        bcnt--;
    } while (bcnt && (p->opt & EDMA_OPT_SYNCDIM));
    if (bcnt) {
        p->a_b_cnt = acnt | bcnt << 16;
        return;
    }
    if (p->ccnt > 1) {
        p->ccnt--;
        if (p->opt & EDMA_OPT_SYNCDIM) {        /* from the frame's start */
            p->src = src;
            p->dst = dst;
        } else {
            p->a_b_cnt = acnt | (p->link_bcntrld & 0xffff0000);
        }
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

void dra7_edma_event(DeviceState *dev, unsigned ch)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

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

DeviceState *dra7_edma_create(qemu_irq irq)
{
    DeviceState *dev = qdev_new(TYPE_DRA7_EDMA);

    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, DRA7_EDMA_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    return dev;
}

static const TypeInfo edma_types[] = {
    {
        .name = TYPE_DRA7_EDMA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7EdmaState),
        .instance_init = edma_init,
        .class_init = edma_class_init,
    },
};

DEFINE_TYPES(edma_types)
