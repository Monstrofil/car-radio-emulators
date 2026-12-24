/*
 * OMAP5432 chip-to-chip link (C2C): the registers of the SoC's end and of the
 * other chip's end, which has the same layout, and the wake and standby
 * handshake between them.
 *
 * We have no manual that describes C2C. Everything here is what BMW's loader
 * writes and waits for (IPL 17193A) and what the QNX startup tests:
 *
 *   0x14 bits 3:2  both set: the link has seen a reset ("Reset Detected!")
 *   0x1c           events, cleared by writing 1: bit 2 WAKE_ACK, bit 3 WAIT
 *   0x40..0x4c     clock and speeds, only printed
 *   0x50 / 0x54    wake request / acknowledge
 *   0x60 / 0x64    standby request / acknowledge; 0 = the link runs
 *   0x68           bit 0 WAIT, follows the standby request
 *
 * All other registers keep what is written. The other chip answers at once.
 * While the link does not run, the window behind it is not there.
 *
 * Interrupts from the other chip are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "nbtevo.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5C2cState, OMAP5_C2C)

#define C2C_SIZE        0x1000
#define C2C_WORDS       (0x100 / 4)

#define C2C_EVENTS      0x1c
#define EVENT_WAKE_ACK  (1u << 2)
#define EVENT_WAIT      (1u << 3)
#define C2C_WAKE_REQ    0x50
#define C2C_WAKE_ACK    0x54
#define C2C_STANDBY_REQ 0x60
#define C2C_STANDBY_ACK 0x64
#define C2C_WAIT        0x68

typedef struct C2cEnd {
    MemoryRegion iomem;
    Omap5C2cState *link;
    uint32_t regs[C2C_WORDS];
} C2cEnd;

struct Omap5C2cState {
    SysBusDevice parent_obj;
    C2cEnd end[2];                      /* SoC, other chip */
    qemu_irq link;                      /* high: the window works */
};

static void c2c_update(Omap5C2cState *s)
{
    const uint32_t *r = s->end[0].regs;

    qemu_set_irq(s->link, r[C2C_WAKE_ACK / 4] && !r[C2C_STANDBY_ACK / 4]);
}

static uint64_t c2c_read(void *opaque, hwaddr offset, unsigned size)
{
    C2cEnd *end = opaque;

    if (offset / 4 >= C2C_WORDS) {
        qemu_log_mask(LOG_UNIMP, "omap5-c2c: read 0x%" HWADDR_PRIx "\n", offset);
        return 0;
    }
    return omap5_part(end->regs[offset / 4], offset, size);
}

static void c2c_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    C2cEnd *end = opaque;
    uint32_t *r = end->regs;
    uint32_t word;

    if (offset / 4 >= C2C_WORDS) {
        qemu_log_mask(LOG_UNIMP, "omap5-c2c: write 0x%" HWADDR_PRIx "\n",
                      offset);
        return;
    }
    switch (offset & ~3) {
    case C2C_EVENTS:
        r[offset / 4] &= ~omap5_merge(0, offset, value, size);
        return;
    case C2C_WAKE_ACK:
    case C2C_STANDBY_ACK:
    case C2C_WAIT:
        return;                         /* the other side's signals */
    }
    word = omap5_merge(r[offset / 4], offset, value, size);
    r[offset / 4] = word;
    switch (offset & ~3) {
    case C2C_WAKE_REQ:
        r[C2C_WAKE_ACK / 4] = word & 1;
        r[C2C_EVENTS / 4] |= EVENT_WAKE_ACK;
        break;
    case C2C_STANDBY_REQ:
        r[C2C_STANDBY_ACK / 4] = word & 1;
        r[C2C_WAIT / 4] = word & 1;
        r[C2C_EVENTS / 4] |= EVENT_WAIT;
        break;
    default:
        return;
    }
    c2c_update(end->link);
}

static const MemoryRegionOps c2c_ops = {
    .read = c2c_read,
    .write = c2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void c2c_reset_hold(Object *obj, ResetType type)
{
    Omap5C2cState *s = OMAP5_C2C(obj);

    for (int i = 0; i < 2; i++) {
        memset(s->end[i].regs, 0, sizeof(s->end[i].regs));
        s->end[i].regs[C2C_STANDBY_REQ / 4] = 1;
        s->end[i].regs[C2C_STANDBY_ACK / 4] = 1;
        s->end[i].regs[C2C_WAIT / 4] = 1;
    }
}

static void c2c_reset_exit(Object *obj, ResetType type)
{
    c2c_update(OMAP5_C2C(obj));
}

static int c2c_post_load(void *opaque, int version_id)
{
    c2c_update(opaque);
    return 0;
}

static const VMStateDescription c2c_vmstate = {
    .name = TYPE_OMAP5_C2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = c2c_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(end[0].regs, Omap5C2cState, C2C_WORDS),
        VMSTATE_UINT32_ARRAY(end[1].regs, Omap5C2cState, C2C_WORDS),
        VMSTATE_END_OF_LIST()
    }
};

static void c2c_init(Object *obj)
{
    Omap5C2cState *s = OMAP5_C2C(obj);

    for (int i = 0; i < 2; i++) {
        s->end[i].link = s;
        memory_region_init_io(&s->end[i].iomem, obj, &c2c_ops, &s->end[i],
                              i ? "omap5-c2c.far" : "omap5-c2c", C2C_SIZE);
        sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->end[i].iomem);
    }
    qdev_init_gpio_out_named(DEVICE(obj), &s->link, "link", 1);
}

static void c2c_class_init(ObjectClass *klass, void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = c2c_reset_hold;
    rc->phases.exit = c2c_reset_exit;
    DEVICE_CLASS(klass)->vmsd = &c2c_vmstate;
}

static const TypeInfo omap5_c2c_types[] = {
    {
        .name = TYPE_OMAP5_C2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5C2cState),
        .instance_init = c2c_init,
        .class_init = c2c_class_init,
    },
};

DEFINE_TYPES(omap5_c2c_types)
