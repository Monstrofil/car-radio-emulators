/*
 * TI DRA74x DMM/TILER as driven by the QNX "tiler" server (tiler_pat.so).
 *
 * The PAT engine fills a lookup table of 4 KiB slots, 256 wide and 256 high. The
 * page-mode view at 0x78000000 goes through the lower half of that table, rows
 * 128 to 255 (an IOMMU region, so CPU and device accesses both follow it). Rows 0
 * to 127 belong to the 8, 16 and 32-bit tiled views, which are not translated:
 * the board maps plain RAM there.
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
#include "hw/core/cpu.h"
#include "qom/object.h"
#include "vp4r_dmm.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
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
#define LUT_SLOTS             (256 * LUT_WIDTH)
#define LUT_PAGE_VIEW         (128 * LUT_WIDTH)     /* its first slot */
#define DMM_SDRAM_BASE        0x80000000    /* and up to 4 GiB */
/* work done in one go, in slots: more than the largest area, 256 x 256 */
#define DMM_TURN              (2 * 256 * LUT_WIDTH)

#define TYPE_VP4R_TILER_IOMMU "vp4r-tiler-iommu"

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rDmmState, VP4R_DMM)

/* A chain of descriptors, which may lead back into itself */
typedef struct PatEngine {
    bool busy;
    uint32_t next;                      /* descriptor after this area, or 0 */
    uint32_t area, data;
    uint32_t filled;                    /* pages of the area */
} PatEngine;

struct Vp4rDmmState {
    SysBusDevice parent_obj;
    MemoryRegion regs_mr;
    IOMMUMemoryRegion view;
    uint32_t regs[DMM_REGS_SIZE / 4];
    uint32_t lut[LUT_SLOTS];            /* physical page, 0: not filled */
    PatEngine engine[DMM_PAT_AREAS];
    unsigned work, first;               /* in this turn of the main loop */
    QEMUBH *more;
    VMChangeStateEntry *vm_state;
};

/* The next page of the area goes into the table. Return false after the last. */
static bool dmm_fill(Vp4rDmmState *s, PatEngine *engine)
{
    unsigned x0 = engine->area & 0xff, y0 = (engine->area >> 8) & 0xff;
    unsigned x1 = (engine->area >> 16) & 0xff, y1 = engine->area >> 24;
    unsigned width = x1 - x0 + 1, slot;

    if (x1 < x0 || y1 < y0 || engine->filled >= width * (y1 - y0 + 1)) {
        return false;
    }
    slot = (y0 + engine->filled / width) * LUT_WIDTH + x0 +
           engine->filled % width;
    s->lut[slot] = address_space_ldl_le(&address_space_memory,
                                        engine->data + engine->filled * 4,
                                        MEMTXATTRS_UNSPECIFIED, NULL) &
                   ~((1u << SLOT_SHIFT) - 1);
    engine->filled++;
    return true;
}

static void dmm_load(PatEngine *engine, uint32_t next, uint32_t area,
                     uint32_t data)
{
    qemu_log_mask(LOG_UNIMP, "dmm: fill (%u,%u)-(%u,%u) from 0x%08x\n",
                  area & 0xff, (area >> 8) & 0xff, (area >> 16) & 0xff,
                  area >> 24, data);
    engine->busy = true;
    engine->next = next;
    engine->area = area;
    engine->data = data;
    engine->filled = 0;
}

/* Go on with an engine's chain, as far as this turn of the main loop allows. */
static void dmm_run(Vp4rDmmState *s, int number)
{
    PatEngine *engine = &s->engine[number];
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .addr_mask = VP4R_TILER_PAGE_SIZE - 1,
            .perm = IOMMU_NONE,
        },
    };

    qemu_bh_schedule(s->more);
    if (s->work >= DMM_TURN) {
        return;
    }
    while (s->work < DMM_TURN) {
        uint32_t descr[4];              /* next, area, ctrl, data */

        if (dmm_fill(s, engine)) {
            s->work++;
            continue;
        }
        s->work += 64;
        if (!engine->next) {
            engine->busy = false;
            break;
        }
        address_space_read(&address_space_memory, engine->next,
                           MEMTXATTRS_UNSPECIFIED, descr, sizeof(descr));
        dmm_load(engine, le32_to_cpu(descr[0]), le32_to_cpu(descr[1]),
                 le32_to_cpu(descr[3]));
    }
    /* drop the translations the CPUs have cached */
    memory_region_notify_iommu(&s->view, 0, event);
    if (!engine->busy) {
        /* descriptor and list filled */
        s->regs[DMM_PAT_IRQSTATUS_RAW / 4] |= 3u << (number * 8);
    }
}

/* The next turn */
static void dmm_more(void *opaque)
{
    Vp4rDmmState *s = opaque;

    if (!runstate_is_running()) {       /* dmm_vm_state() goes on */
        return;
    }
    s->work = 0;
    s->first = (s->first + 1) % DMM_PAT_AREAS;
    for (int i = 0; i < DMM_PAT_AREAS; i++) {
        int number = (s->first + i) % DMM_PAT_AREAS;

        if (s->engine[number].busy) {
            dmm_run(s, number);
        }
    }
}

/*
 * A CPU's request is done at once, unless it is a long chain: the driver starts
 * six in a row, and its wait for the last must not depend on when the main loop
 * gets its turn. DMA masters can start any number, so theirs share a turn.
 */
static void dmm_refill(Vp4rDmmState *s, int number)
{
    hwaddr base = number * 0x10;

    if (current_cpu) {
        s->work = 0;
    }
    dmm_load(&s->engine[number], s->regs[(DMM_PAT_DESCR + base) / 4],
             s->regs[(DMM_PAT_AREA + base) / 4],
             s->regs[(DMM_PAT_DATA + base) / 4]);
    dmm_run(s, number);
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
    uint32_t page = s->lut[LUT_PAGE_VIEW + (addr >> SLOT_SHIFT)];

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

static const VMStateDescription engine_vmstate = {
    .name = TYPE_VP4R_DMM "-engine",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(busy, PatEngine),
        VMSTATE_UINT32(next, PatEngine),
        VMSTATE_UINT32(area, PatEngine),
        VMSTATE_UINT32(data, PatEngine),
        VMSTATE_UINT32(filled, PatEngine),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription dmm_vmstate = {
    .name = TYPE_VP4R_DMM,
    .version_id = 4,
    .minimum_version_id = 4,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Vp4rDmmState, DMM_REGS_SIZE / 4),
        VMSTATE_UINT32_ARRAY(lut, Vp4rDmmState, LUT_SLOTS),
        VMSTATE_STRUCT_ARRAY(engine, Vp4rDmmState, DMM_PAT_AREAS, 1,
                             engine_vmstate, PatEngine),
        VMSTATE_END_OF_LIST()
    }
};

static void dmm_reset(DeviceState *dev)
{
    Vp4rDmmState *s = VP4R_DMM(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->lut, 0, sizeof(s->lut));
    memset(s->engine, 0, sizeof(s->engine));
    s->work = 0;
    qemu_bh_cancel(s->more);
    s->regs[DMM_LISA_MAP_3 / 4] = DMM_LISA_2GIB;
}

/* A machine that stands still does not go on refilling; also after a snapshot. */
static void dmm_vm_state(void *opaque, bool running, RunState state)
{
    if (running) {
        qemu_bh_schedule(((Vp4rDmmState *)opaque)->more);
    }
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
    s->vm_state = qemu_add_vm_change_state_handler(dmm_vm_state, s);
}

static void dmm_finalize(Object *obj)
{
    qemu_del_vm_change_state_handler(VP4R_DMM(obj)->vm_state);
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
