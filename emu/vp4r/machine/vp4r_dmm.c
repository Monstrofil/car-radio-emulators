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
#include "qemu/main-loop.h"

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
#define DMM_SDRAM_BASE        0x80000000    /* and up to 4 GiB */
/* work done in one go, in slots; the driver's own refills stay far below */
#define DMM_TURN              (2 * LUT_SLOTS)

#define TYPE_VP4R_TILER_IOMMU "vp4r-tiler-iommu"

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rDmmState, VP4R_DMM)

struct Vp4rDmmState {
    SysBusDevice parent_obj;
    MemoryRegion regs_mr;
    IOMMUMemoryRegion view;
    uint32_t regs[DMM_REGS_SIZE / 4];
    uint32_t lut[LUT_SLOTS];            /* physical page, 0: not filled */
    /* descriptors still to do, 0: none; a chain may lead back into itself */
    uint32_t next[DMM_PAT_AREAS];
    QEMUBH *more;
};

/* Copy the page list of one area into the table; return the slots it has. */
static unsigned dmm_fill(Vp4rDmmState *s, uint32_t area, uint32_t data)
{
    unsigned x0 = area & 0xff, y0 = (area >> 8) & 0xff;
    unsigned x1 = (area >> 16) & 0xff, y1 = (area >> 24) & 0xff;

    qemu_log_mask(LOG_UNIMP, "dmm: fill (%u,%u)-(%u,%u) from 0x%08x\n",
                  x0, y0, x1, y1, data);
    if (x1 < x0 || y1 < y0) {
        return 0;
    }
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
    return (x1 - x0 + 1) * (y1 - y0 + 1);
}

/* Go on with an engine's chain. Return false if there is more of it. */
static bool dmm_run(Vp4rDmmState *s, int engine, unsigned done)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .addr_mask = VP4R_TILER_PAGE_SIZE - 1,
            .perm = IOMMU_NONE,
        },
    };

    while (s->next[engine] && done < DMM_TURN) {
        uint32_t descr[4];              /* next, area, ctrl, data */

        address_space_read(&address_space_memory, s->next[engine],
                           MEMTXATTRS_UNSPECIFIED, descr, sizeof(descr));
        done += 64 + dmm_fill(s, le32_to_cpu(descr[1]), le32_to_cpu(descr[3]));
        s->next[engine] = le32_to_cpu(descr[0]);
    }
    /* drop the translations the CPUs have cached */
    memory_region_notify_iommu(&s->view, 0, event);
    if (s->next[engine]) {
        return false;
    }
    /* descriptor and list filled */
    s->regs[DMM_PAT_IRQSTATUS_RAW / 4] |= 3u << (engine * 8);
    return true;
}

static void dmm_more(void *opaque)
{
    Vp4rDmmState *s = opaque;
    bool all = true;

    for (int engine = 0; engine < DMM_PAT_AREAS; engine++) {
        if (s->next[engine]) {
            all &= dmm_run(s, engine, 0);
        }
    }
    if (!all) {
        qemu_bh_schedule(s->more);
    }
}

/* Done at once, unless the chain is longer than any use of the table needs. */
static void dmm_refill(Vp4rDmmState *s, int engine)
{
    hwaddr base = engine * 0x10;
    unsigned done = dmm_fill(s, s->regs[(DMM_PAT_AREA + base) / 4],
                             s->regs[(DMM_PAT_DATA + base) / 4]);

    s->next[engine] = s->regs[(DMM_PAT_DESCR + base) / 4];
    if (!dmm_run(s, engine, done)) {
        qemu_bh_schedule(s->more);
    }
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

    /*
     * The DMM only reaches SDRAM. Without this check a slot could also lead
     * back into the view, and QEMU would follow it for ever.
     */
    if (page < DMM_SDRAM_BASE) {
        page = 0;
    }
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

static int dmm_post_load(void *opaque, int version_id)
{
    qemu_bh_schedule(VP4R_DMM(opaque)->more);
    return 0;
}

static const VMStateDescription dmm_vmstate = {
    .name = TYPE_VP4R_DMM,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = dmm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Vp4rDmmState, DMM_REGS_SIZE / 4),
        VMSTATE_UINT32_ARRAY(lut, Vp4rDmmState, LUT_SLOTS),
        VMSTATE_UINT32_ARRAY(next, Vp4rDmmState, DMM_PAT_AREAS),
        VMSTATE_END_OF_LIST()
    }
};

static void dmm_reset(DeviceState *dev)
{
    Vp4rDmmState *s = VP4R_DMM(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->lut, 0, sizeof(s->lut));
    memset(s->next, 0, sizeof(s->next));
    qemu_bh_cancel(s->more);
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
    s->more = qemu_bh_new(dmm_more, s);
}

static void dmm_finalize(Object *obj)
{
    qemu_bh_delete(VP4R_DMM(obj)->more);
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
        .instance_finalize = dmm_finalize,
        .class_init = dmm_class_init,
    }, {
        .name = TYPE_VP4R_TILER_IOMMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = dmm_iommu_class_init,
    },
};

DEFINE_TYPES(dmm_types)
