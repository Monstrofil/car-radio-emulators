/*
 * i.MX6 General Power Controller.
 *
 * Modelled: the power switch of the GPU/VPU/IPU domain (requests finish at
 * once and leave their trace in the status register) and the interrupt mask
 * registers as storage. The wake-up logic for low power modes is not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX6_GPC "imx6-gpc"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6GpcState, IMX6_GPC)

enum {
    GPC_CNTR = 0x000 / 4,
    GPC_IMR1 = 0x008 / 4, GPC_IMR4 = 0x014 / 4,
    GPC_ISR1 = 0x018 / 4, GPC_ISR4 = 0x024 / 4,
    PGC_GPU_CTRL = 0x260 / 4, PGC_GPU_SR = 0x26c / 4,
    PGC_CPU_CTRL = 0x2a0 / 4, PGC_CPU_SR = 0x2ac / 4,
};
#define CNTR_GPU_PDN 1
#define CNTR_GPU_PUP 2

struct Imx6GpcState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    uint32_t regs[0x400 / 4];
};

static bool known(unsigned r)
{
    return r == GPC_CNTR || (r >= GPC_IMR1 && r <= GPC_IMR4) ||
           (r >= PGC_GPU_CTRL && r <= PGC_GPU_SR) ||
           (r >= PGC_CPU_CTRL && r <= PGC_CPU_SR);
}

static uint64_t gpc_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6GpcState *s = opaque;
    unsigned r = offset / 4;

    if (r >= ARRAY_SIZE(s->regs) || !known(r)) {
        qemu_log_mask(LOG_UNIMP, "gpc: read 0x%03" HWADDR_PRIx "\n", offset);
        return 0;
    }
    return s->regs[r];
}

static void gpc_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Imx6GpcState *s = opaque;
    unsigned r = offset / 4;

    if (r >= ARRAY_SIZE(s->regs) || !known(r)) {
        qemu_log_mask(LOG_UNIMP, "gpc: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      offset, (uint32_t)value);
        return;
    }
    switch (r) {
    case GPC_CNTR:
        if ((value & CNTR_GPU_PDN) && (s->regs[PGC_GPU_CTRL] & 1)) {
            s->regs[PGC_GPU_SR] |= 1;           /* has been powered down */
        }
        s->regs[r] = value & ~(CNTR_GPU_PDN | CNTR_GPU_PUP);
        break;
    case PGC_GPU_SR:
    case PGC_CPU_SR:
        s->regs[r] &= ~value;                   /* write 1 to clear */
        break;
    default:
        s->regs[r] = value;
    }
}

static const MemoryRegionOps gpc_ops = {
    .read = gpc_read,
    .write = gpc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void gpc_reset(DeviceState *dev)
{
    Imx6GpcState *s = IMX6_GPC(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[GPC_CNTR] = 0x00100000;
    s->regs[PGC_GPU_CTRL + 1] = s->regs[PGC_CPU_CTRL + 1] = 0x0f01;
    s->regs[PGC_GPU_CTRL + 2] = s->regs[PGC_CPU_CTRL + 2] = 0x0101;
}

static void gpc_init(Object *obj)
{
    Imx6GpcState *s = IMX6_GPC(obj);

    memory_region_init_io(&s->io, obj, &gpc_ops, s, "gpc", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
}

static void gpc_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->desc = "i.MX6 power controller";
    device_class_set_legacy_reset(DEVICE_CLASS(oc), gpc_reset);
}

static const TypeInfo gpc_info = {
    .name = TYPE_IMX6_GPC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6GpcState),
    .instance_init = gpc_init,
    .class_init = gpc_class_init,
};

static void gpc_register(void)
{
    type_register_static(&gpc_info);
}
type_init(gpc_register)
