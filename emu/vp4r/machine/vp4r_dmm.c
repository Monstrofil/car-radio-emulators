/*
 * TI DRA74x DMM/TILER as driven by the QNX "tiler" server (tiler_pat.so).
 *
 * The PAT engine fills a lookup table of 4 KiB slots, 256 wide. The page-mode
 * view at 0x78000000 goes through that table (an IOMMU region, so CPU and
 * device accesses both follow it). The 8, 16 and 32-bit tiled views are not
 * translated: the board maps plain RAM there.
 * Register layout: Linux drivers/gpu/drm/omapdrm/omap_dmm_priv.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "qom/object.h"
#include "vp4r_dmm.h"
#include "migration/vmstate.h"

#define DMM_REGS_SIZE         0x800
#define DMM_LISA_MAP_3        0x04c
#define DMM_PAT_IRQSTATUS_RAW 0x480
#define DMM_PAT_IRQSTATUS     0x490
#define DMM_PAT_DESCR         0x500     /* per area: DESCR, AREA, CTRL, DATA */
#define DMM_PAT_AREA          0x504
#define DMM_PAT_CTRL          0x508
#define DMM_PAT_DATA          0x50c
#define DMM_PAT_AREAS         4
#define DMM_LISA_2GIB         0x80740300

#define LUT_WIDTH             256
#define SLOT_SHIFT            12
#define LUT_SLOTS             (VP4R_TILER_PAGE_SIZE >> SLOT_SHIFT)

#define TYPE_VP4R_TILER_IOMMU "vp4r-tiler-iommu"

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rDmmState, VP4R_DMM)

struct Vp4rDmmState {
    SysBusDevice parent_obj;
    MemoryRegion regs_mr;
    IOMMUMemoryRegion view;
    uint32_t regs[DMM_REGS_SIZE / 4];
    uint32_t lut[LUT_SLOTS];            /* physical page, 0: not filled */
};

/* Copy the page list of one area into the lookup table. */
static void dmm_fill(Vp4rDmmState *s, uint32_t area, uint32_t data)
{
    unsigned x0 = area & 0xff, y0 = (area >> 8) & 0xff;
    unsigned x1 = (area >> 16) & 0xff, y1 = (area >> 24) & 0xff;

    qemu_log_mask(LOG_UNIMP, "dmm: fill (%u,%u)-(%u,%u) from 0x%08x\n",
                  x0, y0, x1, y1, data);
    for (unsigned y = y0; y <= y1; y++) {
        for (unsigned x = x0; x <= x1; x++, data += 4) {
            unsigned slot = y * LUT_WIDTH + x;

            if (slot < LUT_SLOTS) {
                s->lut[slot] = address_space_ldl_le(&address_space_memory,
                                   data, MEMTXATTRS_UNSPECIFIED, NULL) &
                               ~((1u << SLOT_SHIFT) - 1);
            }
        }
    }
}

static void dmm_refill(Vp4rDmmState *s, int engine)
{
    hwaddr base = engine * 0x10;
    uint32_t next = s->regs[(DMM_PAT_DESCR + base) / 4];
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .addr_mask = VP4R_TILER_PAGE_SIZE - 1,
            .perm = IOMMU_NONE,
        },
    };

    dmm_fill(s, s->regs[(DMM_PAT_AREA + base) / 4],
             s->regs[(DMM_PAT_DATA + base) / 4]);
    for (int links = 0; next && links < 1024; links++) {
        uint32_t descr[4];              /* next, area, ctrl, data */

        address_space_read(&address_space_memory, next, MEMTXATTRS_UNSPECIFIED,
                           descr, sizeof(descr));
        dmm_fill(s, le32_to_cpu(descr[1]), le32_to_cpu(descr[3]));
        next = le32_to_cpu(descr[0]);
    }
    /* drop the translations the CPUs have cached */
    memory_region_notify_iommu(&s->view, 0, event);
    /* the refill finishes at once: descriptor and list filled */
    s->regs[DMM_PAT_IRQSTATUS_RAW / 4] |= 3u << (engine * 8);
}

static uint64_t dmm_read(void *opaque, hwaddr offset, unsigned size)
{
    Vp4rDmmState *s = opaque;

    if (offset == DMM_PAT_IRQSTATUS) {
        offset = DMM_PAT_IRQSTATUS_RAW;
    }
    return s->regs[offset / 4];
}

static void dmm_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Vp4rDmmState *s = opaque;

    if (offset == DMM_PAT_IRQSTATUS) {          /* write 1 to clear */
        s->regs[DMM_PAT_IRQSTATUS_RAW / 4] &= ~value;
        return;
    }
    s->regs[offset / 4] = value;
    for (int engine = 0; engine < DMM_PAT_AREAS; engine++) {
        if (offset == DMM_PAT_CTRL + engine * 0x10 && (value & 1)) {
            dmm_refill(s, engine);
        }
    }
}

static const MemoryRegionOps dmm_ops = {
    .read = dmm_read,
    .write = dmm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static IOMMUTLBEntry dmm_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                   IOMMUAccessFlags flag, int iommu_idx)
{
    Vp4rDmmState *s = container_of(iommu, Vp4rDmmState, view);
    hwaddr mask = (1u << SLOT_SHIFT) - 1;
    uint32_t page = s->lut[addr >> SLOT_SHIFT];

    return (IOMMUTLBEntry) {
        .target_as = &address_space_memory,
        .iova = addr & ~mask,
        .translated_addr = page,
        .addr_mask = mask,
        .perm = page ? IOMMU_RW : IOMMU_NONE,
    };
}

/* One table for all accesses. TCG calls this without checking for NULL. */
static int dmm_attrs_to_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    return 0;
}

static const VMStateDescription dmm_vmstate = {
    .name = TYPE_VP4R_DMM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Vp4rDmmState, DMM_REGS_SIZE / 4),
        VMSTATE_UINT32_ARRAY(lut, Vp4rDmmState, LUT_SLOTS),
        VMSTATE_END_OF_LIST()
    }
};

static void dmm_reset(DeviceState *dev)
{
    Vp4rDmmState *s = VP4R_DMM(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->lut, 0, sizeof(s->lut));
    s->regs[DMM_LISA_MAP_3 / 4] = DMM_LISA_2GIB;
}

static void dmm_init(Object *obj)
{
    Vp4rDmmState *s = VP4R_DMM(obj);

    memory_region_init_io(&s->regs_mr, obj, &dmm_ops, s, TYPE_VP4R_DMM,
                          DMM_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->regs_mr);
    memory_region_init_iommu(&s->view, sizeof(s->view), TYPE_VP4R_TILER_IOMMU,
                             obj, "vp4r.tiler-page", VP4R_TILER_PAGE_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), MEMORY_REGION(&s->view));
}

static void dmm_class_init(ObjectClass *klass, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), dmm_reset);
    DEVICE_CLASS(klass)->vmsd = &dmm_vmstate;
}

static void dmm_iommu_class_init(ObjectClass *klass, void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = dmm_translate;
    imrc->attrs_to_index = dmm_attrs_to_index;
}

static const TypeInfo dmm_types[] = {
    {
        .name = TYPE_VP4R_DMM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Vp4rDmmState),
        .instance_init = dmm_init,
        .class_init = dmm_class_init,
    }, {
        .name = TYPE_VP4R_TILER_IOMMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = dmm_iommu_class_init,
    },
};

DEFINE_TYPES(dmm_types)
