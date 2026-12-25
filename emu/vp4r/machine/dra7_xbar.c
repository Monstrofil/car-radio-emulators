/*
 * TI DRA74x interrupt crossbar: CTRL_CORE_MPU_IRQ_x_y and CTRL_CORE_IPU2_IRQ_x_y
 * in the control module choose for each interrupt line of a CPU which of the
 * chip's 420 interrupt sources drives it.
 *
 * Only devices that more than one CPU can listen to go through here; the
 * others are wired straight to the line that the firmware uses (dra7_soc.c).
 * Numbers of the inputs and of the lines: the public Linux device tree of the
 * chip (dra7.dtsi).
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "hw/irq.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "dra7_xbar.h"

#define MPU_FIELDS       (0x130 / 2)
#define IPU2_FIELDS      (0x74 / 2)
#define IPU2_FIRST_LINE  23
#define FIELD_MASK       0x1ff

OBJECT_DECLARE_SIMPLE_TYPE(Dra7XbarState, DRA7_XBAR)

struct Dra7XbarState {
    SysBusDevice parent_obj;
    MemoryRegion mpu_regs, ipu2_regs;
    qemu_irq mpu[DRA7_XBAR_MPU_LINES], ipu2[DRA7_XBAR_IPU2_LINES];
    uint16_t mpu_source[MPU_FIELDS], ipu2_source[IPU2_FIELDS];
    bool mpu_level[MPU_FIELDS], ipu2_level[IPU2_FIELDS];
    bool input[FIELD_MASK + 1];
};

/* Lines 0 to 3, 5, 6, 131 and 132 have a fixed source and no field */
static int mpu_line(int field)
{
    return field == 0 ? 4 : field <= 124 ? field + 6 : field + 8;
}

/*
 * A line without a routed source stays alone: it may be one that a device
 * drives directly.
 */
static void drive(qemu_irq line, bool *was, bool level)
{
    if (*was != level) {
        *was = level;
        qemu_set_irq(line, level);
    }
}

static void xbar_update(Dra7XbarState *s)
{
    for (int i = 0; i < MPU_FIELDS; i++) {
        if (mpu_line(i) < DRA7_XBAR_MPU_LINES) {
            drive(s->mpu[mpu_line(i)], &s->mpu_level[i],
                  s->input[s->mpu_source[i]]);
        }
    }
    for (int i = 0; i < IPU2_FIELDS; i++) {
        if (IPU2_FIRST_LINE + i < DRA7_XBAR_IPU2_LINES) {
            drive(s->ipu2[IPU2_FIRST_LINE + i], &s->ipu2_level[i],
                  s->input[s->ipu2_source[i]]);
        }
    }
}

static void xbar_set(void *opaque, int n, int level)
{
    Dra7XbarState *s = opaque;

    if (s->input[n] != !!level) {
        s->input[n] = level;
        xbar_update(s);
    }
}

static uint64_t mpu_read(void *opaque, hwaddr offset, unsigned size)
{
    return DRA7_XBAR(opaque)->mpu_source[offset / 2];
}

static void mpu_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    DRA7_XBAR(opaque)->mpu_source[offset / 2] = value & FIELD_MASK;
    xbar_update(opaque);
}

static uint64_t ipu2_read(void *opaque, hwaddr offset, unsigned size)
{
    return DRA7_XBAR(opaque)->ipu2_source[offset / 2];
}

static void ipu2_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    DRA7_XBAR(opaque)->ipu2_source[offset / 2] = value & FIELD_MASK;
    xbar_update(opaque);
}

static const MemoryRegionOps mpu_ops = {
    .read = mpu_read,
    .write = mpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
}, ipu2_ops = {
    .read = ipu2_read,
    .write = ipu2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
};

static const VMStateDescription xbar_vmstate = {
    .name = TYPE_DRA7_XBAR,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(mpu_source, Dra7XbarState, MPU_FIELDS),
        VMSTATE_UINT16_ARRAY(ipu2_source, Dra7XbarState, IPU2_FIELDS),
        VMSTATE_BOOL_ARRAY(mpu_level, Dra7XbarState, MPU_FIELDS),
        VMSTATE_BOOL_ARRAY(ipu2_level, Dra7XbarState, IPU2_FIELDS),
        VMSTATE_BOOL_ARRAY(input, Dra7XbarState, FIELD_MASK + 1),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Reset values: the devices that are wired directly show that MPU line n
 * starts with source n - 5 up to line 130. IPU2's lines of timers 3, 4, 9 and
 * 11 are from the firmware's program, which uses them without a route of its
 * own, and so does the codec with the line of IVA's mailbox. That one and those
 * of IVA's two cores are also in the public AM572x manual. The others are not
 * known; source 0 never fires.
 */
static void xbar_reset(DeviceState *dev)
{
    Dra7XbarState *s = DRA7_XBAR(dev);

    for (int i = 0; i < MPU_FIELDS; i++) {
        int line = mpu_line(i);

        s->mpu_source[i] = line >= 7 && line <= 130 ? line - 5 : 0;
    }
    memset(s->ipu2_source, 0, sizeof(s->ipu2_source));
    s->ipu2_source[38 - IPU2_FIRST_LINE] = 132;
    s->ipu2_source[39 - IPU2_FIRST_LINE] = 98;
    s->ipu2_source[40 - IPU2_FIRST_LINE] = 99;
    s->ipu2_source[53 - IPU2_FIRST_LINE] = 34;
    s->ipu2_source[54 - IPU2_FIRST_LINE] = 35;
    s->ipu2_source[55 - IPU2_FIRST_LINE] = 40;
    s->ipu2_source[56 - IPU2_FIRST_LINE] = 42;
    xbar_update(s);
}

static void xbar_init(Object *obj)
{
    Dra7XbarState *s = DRA7_XBAR(obj);

    memory_region_init_io(&s->ipu2_regs, obj, &ipu2_ops, s,
                          TYPE_DRA7_XBAR "-ipu2", IPU2_FIELDS * 2);
    memory_region_init_io(&s->mpu_regs, obj, &mpu_ops, s,
                          TYPE_DRA7_XBAR "-mpu", MPU_FIELDS * 2);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->ipu2_regs);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mpu_regs);
    qdev_init_gpio_in(DEVICE(obj), xbar_set, DRA7_XBAR_INPUTS);
    qdev_init_gpio_out_named(DEVICE(obj), s->mpu, DRA7_XBAR_MPU,
                             DRA7_XBAR_MPU_LINES);
    qdev_init_gpio_out_named(DEVICE(obj), s->ipu2, DRA7_XBAR_IPU2,
                             DRA7_XBAR_IPU2_LINES);
}

static void xbar_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), xbar_reset);
    DEVICE_CLASS(klass)->vmsd = &xbar_vmstate;
}

static const TypeInfo xbar_types[] = {
    {
        .name = TYPE_DRA7_XBAR,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Dra7XbarState),
        .instance_init = xbar_init,
        .class_init = xbar_class_init,
    },
};

DEFINE_TYPES(xbar_types)
