/*
 * EDMA3 channel controller of the DRA74x: A- and AB-synchronised transfers
 * with linking and completion interrupts, and CTRL_CORE_DMA_EDMA_DREQ_x_y in the
 * control module, which choose the source of each event. Not modelled: chaining,
 * QDMA, missed events, error interrupts, the event map (channel n takes event n),
 * regions of their own (DRAE; there is one interrupt for all channels). A guest
 * that uses one of the first three, constant addresses or intermediate completion
 * is told on in the log (-d unimp), once for each.
 *
 * Transfers are done at once, one after the other. One that is large goes on
 * from the main loop, and events that come in the meantime wait for it.
 *
 * Global registers at 0x1000 and the shadow region registers at 0x2000.. act
 * on the same state.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "exec/address-spaces.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "dra7_edma.h"

OBJECT_DECLARE_SIMPLE_TYPE(Dra7EdmaState, DRA7_EDMA)

#define EDMA_SIZE       0x8000
#define EDMA_PARAM      0x4000
#define EDMA_OPT_SYNCDIM (1u << 2)
#define EDMA_OPT_TCINTEN (1u << 20)
#define EDMA_LINK_NULL  0xffff
#define EDMA_QEESR      0x8c
#define EDMA_XBAR_BASE  0x4a002c78
#define EDMA_CHANNELS   64
/* work in one go: bytes, and what each access costs in addition */
#define EDMA_TURN       (4 * MiB)
#define EDMA_ACCESS     256
/*
 * ... and host time, as an access can start work in the device it goes to. This
 * decides only when the next array comes. A device whose next request needs the
 * last one served has to look at dra7_edma_busy() first.
 */
#define EDMA_TURN_NS    (2 * SCALE_MS)

struct PaRam {
    uint32_t opt, src, a_b_cnt, dst, src_dst_bidx, link_bcntrld,
             src_dst_cidx, ccnt;
};

struct Dra7EdmaState {
    SysBusDevice parent_obj;
    MemoryRegion iomem, xbar;
    qemu_irq irq;
    uint8_t source[EDMA_CHANNELS];      /* crossbar input of each event */
    uint64_t event, enabled, int_enabled, int_pending;
    uint64_t waiting;                   /* channels whose transfer is due */
    uint32_t told;                      /* what the log has already */
    bool running;                       /* a transfer, on this channel: */
    uint32_t channel, arrays, frame_src, frame_dst;
    bool in_run;
    uint32_t work;                      /* done in this turn of the main loop */
    int64_t spent;                      /* host time for it */
    QEMUBH *more;
    VMChangeStateEntry *vm_state;
    uint8_t buf[0x10000];               /* one array on its way */
    uint32_t regs[EDMA_SIZE / 4];       /* PaRAM and everything else */
};

static void edma_update(Dra7EdmaState *s)
{
    qemu_set_irq(s->irq, (s->int_pending & s->int_enabled) != 0);
}

static struct PaRam *edma_param(Dra7EdmaState *s, unsigned ch)
{
    return (struct PaRam *)&s->regs[EDMA_PARAM / 4 + ch * 8];
}

/* The transfer has moved its last array: prepare the set for the next event. */
static void edma_frame_done(Dra7EdmaState *s, struct PaRam *p)
{
    uint32_t acnt = p->a_b_cnt & 0xffff, bcnt = p->a_b_cnt >> 16;

    if (!(p->opt & EDMA_OPT_SYNCDIM) && bcnt > 1) {
        p->a_b_cnt = acnt | (bcnt - 1) << 16;
        return;
    }
    if (p->ccnt > 1) {
        p->ccnt--;
        if (p->opt & EDMA_OPT_SYNCDIM) {        /* from the frame's start */
            p->src = s->frame_src;
            p->dst = s->frame_dst;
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

        memmove(p, &s->regs[from / 4], sizeof(*p));
    } else {
        memset(p, 0, sizeof(*p));
        p->link_bcntrld = EDMA_LINK_NULL;
    }
    edma_update(s);
}

static void not_modelled(Dra7EdmaState *s, int number, unsigned channel,
                         const char *what)
{
    if (!(s->told & 1u << number)) {
        s->told |= 1u << number;
        qemu_log_mask(LOG_UNIMP, "dra7.edma: not modelled: %s (channel %u)\n",
                      what, channel);
    }
}

static void check_options(Dra7EdmaState *s, unsigned channel, uint32_t opt)
{
    static const struct {
        uint32_t bits;
        const char *what;
    } option[] = {
        { 3u, "constant address mode" },
        { 1u << 21, "interrupt after each part of a transfer" },
        { 3u << 22, "chaining" },
    };

    for (int i = 0; i < ARRAY_SIZE(option); i++) {
        if (opt & option[i].bits) {
            not_modelled(s, i, channel, option[i].what);
        }
    }
}

/*
 * Do what is due, up to EDMA_TURN in a turn of the main loop, however many
 * events come. One event moves ACNT bytes, or BCNT times that if the set is
 * AB-synchronised.
 */
static void edma_run(Dra7EdmaState *s)
{
    int64_t start;

    if (s->in_run || !(s->running || s->waiting)) {
        return;                 /* a transfer raised an event: it waits */
    }
    s->in_run = true;
    start = get_clock();
    qemu_bh_schedule(s->more);
    while (s->running || s->waiting) {
        struct PaRam *p;
        uint32_t acnt;

        if (!s->running) {
            s->channel = ctz64(s->waiting);
            s->waiting &= ~(1ull << s->channel);
            p = edma_param(s, s->channel);
            if (!(p->a_b_cnt & 0xffff) || !(p->a_b_cnt >> 16) || !p->ccnt) {
                continue;                       /* null or exhausted set */
            }
            check_options(s, s->channel, p->opt);
            s->running = true;
            s->arrays = p->opt & EDMA_OPT_SYNCDIM ? p->a_b_cnt >> 16 : 1;
            s->frame_src = p->src;
            s->frame_dst = p->dst;
        }
        p = edma_param(s, s->channel);
        acnt = p->a_b_cnt & 0xffff;
        while (s->arrays && s->work < EDMA_TURN &&
               s->spent + get_clock() - start < EDMA_TURN_NS) {
            address_space_read(&address_space_memory, p->src,
                               MEMTXATTRS_UNSPECIFIED, s->buf, acnt);
            address_space_write(&address_space_memory, p->dst,
                                MEMTXATTRS_UNSPECIFIED, s->buf, acnt);
            p->src += (int16_t)p->src_dst_bidx;
            p->dst += (int16_t)(p->src_dst_bidx >> 16);
            s->arrays--;
            s->work += acnt + EDMA_ACCESS;
        }
        if (s->arrays) {
            break;
        }
        s->running = false;
        edma_frame_done(s, p);
    }
    s->spent += get_clock() - start;
    s->in_run = false;
}

/* The next turn */
static void edma_more(void *opaque)
{
    Dra7EdmaState *s = opaque;

    if (!runstate_is_running()) {       /* edma_vm_state() goes on */
        return;
    }
    s->work = s->spent = 0;
    edma_run(s);
}

static void edma_start(Dra7EdmaState *s, uint64_t channels)
{
    s->waiting |= channels;
    edma_run(s);
}

void dra7_edma_event(DeviceState *dev, unsigned ch)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

    if ((s->event | s->waiting) & (1ull << ch)) {
        not_modelled(s, 3, ch, "an event missed, as the one before still waits");
    }
    if (s->enabled & (1ull << ch)) {
        edma_start(s, 1ull << ch);
    } else {
        s->event |= 1ull << ch;
    }
}

void dra7_edma_request(DeviceState *dev, unsigned source)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

    for (int ch = 0; ch < EDMA_CHANNELS; ch++) {
        if (s->source[ch] == source) {
            dra7_edma_event(dev, ch);
        }
    }
}

bool dra7_edma_unserved(DeviceState *dev, unsigned source, bool *ends)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

    for (int ch = 0; ch < EDMA_CHANNELS; ch++) {
        struct PaRam *p = edma_param(s, ch);

        if (s->source[ch] == source && p->opt & EDMA_OPT_TCINTEN &&
            (s->int_pending | ~s->int_enabled) >> ((p->opt >> 12) & 0x3f) & 1) {
            *ends = p->ccnt <= 1 &&
                    (p->opt & EDMA_OPT_SYNCDIM || p->a_b_cnt >> 16 <= 1);
            return true;
        }
    }
    return false;
}

bool dra7_edma_busy(DeviceState *dev)
{
    return DRA7_EDMA(dev)->running || DRA7_EDMA(dev)->waiting;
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

static uint32_t edma_read_word(Dra7EdmaState *s, hwaddr offset)
{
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

static uint64_t edma_read(void *opaque, hwaddr offset, unsigned size)
{
    return extract32(edma_read_word(opaque, offset & ~3), (offset & 3) * 8,
                     size * 8);
}

static void edma_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    Dra7EdmaState *s = opaque;
    int reg = edma_region_reg(offset & ~3), shift = (offset & 3) * 8;
    uint64_t bits;

    if (offset >= 0x1000 && offset < 0x3000 && value &&
        (offset & 0x1ff) == EDMA_QEESR) {
        not_modelled(s, 4, ctz64(value), "QDMA");
    }
    if (reg < 0) {              /* drivers write the PaRAM by halfwords, too */
        s->regs[offset / 4] = deposit32(s->regs[offset / 4], shift, size * 8,
                                        value);
        return;
    }
    bits = spread(value << shift, reg);
    switch (reg & ~4) {
    case 0x08:                          /* ECR */
        s->event &= ~bits;
        break;
    case 0x10:                          /* ESR: started by software */
        edma_start(s, bits);
        break;
    case 0x28:                          /* EECR */
        s->enabled &= ~bits;
        break;
    case 0x30:                          /* EESR */
        s->enabled |= bits;
        bits &= s->event;               /* these came too early */
        s->event &= ~bits;
        edma_start(s, bits);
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
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t xbar_read(void *opaque, hwaddr offset, unsigned size)
{
    return DRA7_EDMA(opaque)->source[offset / 2];
}

static void xbar_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    DRA7_EDMA(opaque)->source[offset / 2] = value;
}

static const MemoryRegionOps xbar_ops = {
    .read = xbar_read,
    .write = xbar_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void edma_reset(DeviceState *dev)
{
    Dra7EdmaState *s = DRA7_EDMA(dev);

    s->event = s->enabled = s->int_enabled = s->int_pending = 0;
    memset(s->regs, 0, sizeof(s->regs));
    s->waiting = 0;
    s->work = s->spent = 0;
    s->running = false;
    for (int ch = 0; ch < EDMA_CHANNELS; ch++) {
        s->source[ch] = ch + 1;         /* inferred from McSPI1's channels */
    }
    qemu_bh_cancel(s->more);
    edma_update(s);
}

/* A machine that stands still does not go on copying; also after a snapshot. */
static void edma_vm_state(void *opaque, bool running, RunState state)
{
    if (running) {
        qemu_bh_schedule(((Dra7EdmaState *)opaque)->more);
    }
}

static void edma_init(Object *obj)
{
    Dra7EdmaState *s = DRA7_EDMA(obj);

    memory_region_init_io(&s->iomem, obj, &edma_ops, s, TYPE_DRA7_EDMA,
                          EDMA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->xbar, obj, &xbar_ops, s, TYPE_DRA7_EDMA "-xbar",
                          EDMA_CHANNELS * 2);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->xbar);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->more = qemu_bh_new(edma_more, s);
    s->vm_state = qemu_add_vm_change_state_handler(edma_vm_state, s);
}

static void edma_finalize(Object *obj)
{
    qemu_del_vm_change_state_handler(DRA7_EDMA(obj)->vm_state);
    qemu_bh_delete(DRA7_EDMA(obj)->more);
}

static int edma_post_load(void *opaque, int version_id)
{
    Dra7EdmaState *s = opaque;

    return s->channel < 64 ? 0 : -EINVAL;
}

static const VMStateDescription edma_vmstate = {
    .name = TYPE_DRA7_EDMA,
    .version_id = 3,
    .minimum_version_id = 3,
    .post_load = edma_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(source, Dra7EdmaState, EDMA_CHANNELS),
        VMSTATE_UINT64(event, Dra7EdmaState),
        VMSTATE_UINT64(enabled, Dra7EdmaState),
        VMSTATE_UINT64(int_enabled, Dra7EdmaState),
        VMSTATE_UINT64(int_pending, Dra7EdmaState),
        VMSTATE_UINT64(waiting, Dra7EdmaState),
        VMSTATE_BOOL(running, Dra7EdmaState),
        VMSTATE_UINT32(channel, Dra7EdmaState),
        VMSTATE_UINT32(arrays, Dra7EdmaState),
        VMSTATE_UINT32(frame_src, Dra7EdmaState),
        VMSTATE_UINT32(frame_dst, Dra7EdmaState),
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
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, EDMA_XBAR_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, irq);
    return dev;
}

static const TypeInfo edma_types[] = {
    {
        .name = TYPE_DRA7_EDMA,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7EdmaState),
        .instance_init = edma_init,
        .instance_finalize = edma_finalize,
        .class_init = edma_class_init,
    },
};

DEFINE_TYPES(edma_types)
