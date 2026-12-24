/*
 * i.MX6 IOMUXC, and plain register files for blocks without behaviour.
 *
 * IOMUXC: registers are storage. The one pad that is really routed is
 * EIM_EB2, the chip select of the SPI NOR flash: the boot loader uses it as
 * ECSPI1_SS0 (ALT1), the kernel as GPIO2_30 (ALT5).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "imx6_iomuxc.h"

#define MUX_EIM_EB2 (0x8c / 4)

static void update_cs(Imx6IomuxcState *s)
{
    unsigned alt = s->regs[MUX_EIM_EB2] & 7;

    qemu_set_irq(s->nor_cs, alt == 5 ? s->level[0] :
                            alt == 1 ? s->level[1] : 1);
}

static void source_level(void *opaque, int n, int level)
{
    Imx6IomuxcState *s = opaque;

    s->level[n] = level;
    update_cs(s);
}

uint32_t imx6_iomuxc_gpr(Imx6IomuxcState *s, unsigned n)
{
    return s->regs[n];
}

static uint64_t iomuxc_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6IomuxcState *s = opaque;

    return s->regs[offset / 4];
}

static void iomuxc_write(void *opaque, hwaddr offset, uint64_t value,
                         unsigned size)
{
    Imx6IomuxcState *s = opaque;

    s->regs[offset / 4] = value;
    if (offset / 4 == MUX_EIM_EB2) {
        update_cs(s);
    }
}

static const MemoryRegionOps iomuxc_ops = {
    .read = iomuxc_read,
    .write = iomuxc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void iomuxc_reset(DeviceState *dev)
{
    Imx6IomuxcState *s = IMX6_IOMUXC(dev);

    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0x4c / 4; i < 0x360 / 4; i++) {
        s->regs[i] = 5;                 /* most pads reset to GPIO */
    }
    s->level[0] = s->level[1] = 1;
    update_cs(s);
}

static void iomuxc_realize(DeviceState *dev, Error **errp)
{
    Imx6IomuxcState *s = IMX6_IOMUXC(dev);

    memory_region_init_io(&s->io, OBJECT(s), &iomuxc_ops, s, "iomuxc", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->io);
    qdev_init_gpio_in(dev, source_level, 2);
    qdev_init_gpio_out(dev, &s->nor_cs, 1);
}

static void iomuxc_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = iomuxc_realize;
    dc->desc = "i.MX6 IOMUX controller";
    device_class_set_legacy_reset(dc, iomuxc_reset);
}

OBJECT_DECLARE_SIMPLE_TYPE(CmuRegfile, CMU_REGFILE)

struct CmuRegfile {
    SysBusDevice parent_obj;
    MemoryRegion io;
    char *name;
    uint32_t size;
    uint32_t *regs;
};

static uint64_t regfile_read(void *opaque, hwaddr offset, unsigned size)
{
    CmuRegfile *s = opaque;
    uint32_t v = s->regs[offset / 4] >> (offset % 4 * 8);

    qemu_log_mask(LOG_UNIMP, "%s: read 0x%04" HWADDR_PRIx " -> 0x%08x "
                  "(stored value)\n", s->name, offset, v);
    return v;
}

static void regfile_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    CmuRegfile *s = opaque;
    uint32_t *r = &s->regs[offset / 4];

    qemu_log_mask(LOG_UNIMP, "%s: write 0x%04" HWADDR_PRIx " = 0x%08x\n",
                  s->name, offset, (uint32_t)value);
    *r = deposit32(*r, offset % 4 * 8, size * 8, value);
}

static const MemoryRegionOps regfile_ops = {
    .read = regfile_read,
    .write = regfile_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void regfile_reset(DeviceState *dev)
{
    CmuRegfile *s = CMU_REGFILE(dev);

    memset(s->regs, 0, s->size);
}

static void regfile_realize(DeviceState *dev, Error **errp)
{
    CmuRegfile *s = CMU_REGFILE(dev);

    s->regs = g_malloc0(s->size);
    memory_region_init_io(&s->io, OBJECT(s), &regfile_ops, s, s->name,
                          s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->io);
}

static const Property regfile_props[] = {
    DEFINE_PROP_STRING("name", CmuRegfile, name),
    DEFINE_PROP_UINT32("size", CmuRegfile, size, 0x4000),
};

static void regfile_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = regfile_realize;
    dc->desc = "registers without behaviour";
    device_class_set_legacy_reset(dc, regfile_reset);
    device_class_set_props(dc, regfile_props);
}

void cmu_regfile_create(const char *name, hwaddr base, uint32_t size)
{
    DeviceState *dev = qdev_new(TYPE_CMU_REGFILE);

    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint32(dev, "size", size);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
}

static const TypeInfo types[] = {
    {
        .name = TYPE_IMX6_IOMUXC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Imx6IomuxcState),
        .class_init = iomuxc_class_init,
    }, {
        .name = TYPE_CMU_REGFILE,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(CmuRegfile),
        .class_init = regfile_class_init,
    },
};
DEFINE_TYPES(types)
