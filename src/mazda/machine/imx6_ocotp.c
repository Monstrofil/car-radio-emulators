/*
 * i.MX6 fuse controller (OCOTP). Fuses are per-chip data, not firmware, so
 * the values are made up here: only the calibration of the temperature
 * sensor is set, all others read 0. Fuse words cannot be programmed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX6_OCOTP "imx6-ocotp"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6OcotpState, IMX6_OCOTP)

enum { CTRL, TIMING, DATA, READ_CTRL, READ_FUSE_DATA, SW_STICKY, SCS,
       VERSION = 9, NREGS };

#define FUSE_BASE   0x400
#define FUSES       0x40                /* 8 banks of 8 words */
#define FUSE_ANA1   0x0e

struct Imx6OcotpState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    uint32_t regs[NREGS];
};

static uint64_t ocotp_read(void *opaque, hwaddr offset, unsigned size)
{
    Imx6OcotpState *s = opaque;

    if (offset >= FUSE_BASE && offset < FUSE_BASE + FUSES * 0x10) {
        unsigned fuse = (offset - FUSE_BASE) / 0x10;

        if (fuse == FUSE_ANA1) {
            /* 25 degrees: 1402; 125 degrees: 1221 */
            return 1402 << 20 | 1221 << 8 | 125;
        }
        qemu_log_mask(LOG_UNIMP, "ocotp: fuse bank %u word %u reads 0\n",
                      fuse / 8, fuse % 8);
        return 0;
    }
    if (offset / 0x10 < NREGS) {
        return s->regs[offset / 0x10];
    }
    qemu_log_mask(LOG_UNIMP, "ocotp: read 0x%03" HWADDR_PRIx "\n", offset);
    return 0;
}

static void ocotp_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    Imx6OcotpState *s = opaque;
    unsigned r = offset / 0x10;

    if (r == CTRL || r == SCS) {
        switch (offset & 0xc) {
        case 0x0:
            s->regs[r] = value;
            break;
        case 0x4:
            s->regs[r] |= value;
            break;
        case 0x8:
            s->regs[r] &= ~value;
            break;
        case 0xc:
            s->regs[r] ^= value;
            break;
        }
        s->regs[CTRL] &= ~((1u << 8) | (1u << 10));    /* BUSY, RELOAD */
    } else if (r == TIMING || r == READ_CTRL || r == SW_STICKY) {
        s->regs[r] = value;
    } else {
        qemu_log_mask(LOG_UNIMP, "ocotp: write 0x%03" HWADDR_PRIx
                      " = 0x%08x\n", offset, (uint32_t)value);
    }
}

static const MemoryRegionOps ocotp_ops = {
    .read = ocotp_read,
    .write = ocotp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void ocotp_reset(DeviceState *dev)
{
    Imx6OcotpState *s = IMX6_OCOTP(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[TIMING] = 0x01461299;
    s->regs[VERSION] = 0x02000000;
}

static void ocotp_init(Object *obj)
{
    Imx6OcotpState *s = IMX6_OCOTP(obj);

    memory_region_init_io(&s->io, obj, &ocotp_ops, s, "ocotp", 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->io);
}

static void ocotp_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->desc = "i.MX6 fuse controller";
    device_class_set_legacy_reset(DEVICE_CLASS(oc), ocotp_reset);
}

static const TypeInfo ocotp_info = {
    .name = TYPE_IMX6_OCOTP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Imx6OcotpState),
    .instance_init = ocotp_init,
    .class_init = ocotp_class_init,
};

static void ocotp_register(void)
{
    type_register_static(&ocotp_info);
}
type_init(ocotp_register)
