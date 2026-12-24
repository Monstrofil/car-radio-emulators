/*
 * TI OMAP5432 DMM/TILER as driven by the QNX "tiler" server (tiler_pat.so).
 *
 * The PAT engine fills lookup tables of 4 KiB slots, 256 wide. OMAP5 has two
 * of 128 rows (Linux: OMAP5_LUT_OFFSET): the first serves the 8, 16 and 32-bit
 * views at 0x60000000, 0x68000000 and 0x70000000, the second (rows 128 to 255
 * for the refill engine) the page view at 0x78000000. The page view is an IOMMU
 * region. The other views are translated access by access, since a slot there
 * is a tile of 64 lines of 64 bytes or 32 lines of 128 bytes. Not modelled:
 * rotated and mirrored views.
 * Register layout: Linux drivers/gpu/drm/omapdrm/omap_dmm_priv.h.
 *
 * Derived from the DRA74x model of the vp4r project, copyright (c) 2026.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "qom/object.h"
#include "omap5.h"
#include "migration/vmstate.h"

#define DMM_REGS_SIZE         0x800
#define DMM_PAT_IRQSTATUS_RAW 0x480
#define DMM_PAT_IRQSTATUS     0x490
#define DMM_PAT_DESCR         0x500     /* per area: DESCR, AREA, CTRL, DATA */
#define DMM_PAT_AREA          0x504
#define DMM_PAT_CTRL          0x508
#define DMM_PAT_DATA          0x50c
#define DMM_PAT_AREAS         4
#define IRQ_DONE              0x3       /* descriptor and page list */
#define IRQ_ERR_INV_DSC       0x4

#define DMM_PAGE_VIEW_SIZE    0x08000000
#define DMM_TILED_SIZE        0x18000000    /* 8, 16 and 32-bit views */

#define LUT_WIDTH             256
#define LUT_PAGE_VIEW         (LUT_WIDTH * 128)
#define SLOT_SHIFT            12
#define LUT_SLOTS             (LUT_WIDTH * 256)
/*
 * What one start of an engine may do. The guest waits meanwhile, and so does
 * the whole emulator; the firmware fills one area at a time.
 */
#define REFILL_MAX_LINKS      1024
#define REFILL_MAX_SLOTS      (2 * LUT_SLOTS)
/* The DMM sits in front of the memory controllers: it leads nowhere else. */
#define DRAM_BASE             0x80000000u

#define TYPE_OMAP5_TILER_IOMMU "omap5-tiler-iommu"

OBJECT_DECLARE_SIMPLE_TYPE(Omap5DmmState, OMAP5_DMM)

struct Omap5DmmState {
    SysBusDevice parent_obj;
    MemoryRegion regs_mr;
    MemoryRegion tiled;
    IOMMUMemoryRegion view;
    uint32_t regs[DMM_REGS_SIZE / 4];
    uint32_t lut[LUT_SLOTS];            /* physical page, 0: not filled */
};

/* Copy the page list of one area into the lookup table; returns its length. */
static unsigned dmm_fill(Omap5DmmState *s, uint32_t area, uint32_t data)
{
    unsigned x0 = area & 0xff, y0 = (area >> 8) & 0xff;
    unsigned x1 = (area >> 16) & 0xff, y1 = (area >> 24) & 0xff;

    qemu_log_mask(LOG_UNIMP, "dmm: fill (%u,%u)-(%u,%u) from 0x%08x\n",
                  x0, y0, x1, y1, data);
    if (x1 < x0 || y1 < y0) {
        return 0;
    }
    for (unsigned y = y0; y <= y1; y++) {
        uint32_t *slot = &s->lut[y * LUT_WIDTH + x0];
        uint32_t list[LUT_WIDTH] = { 0 };
        unsigned n = x1 - x0 + 1;

        address_space_read(&omap5_dma_space, data, MEMTXATTRS_UNSPECIFIED,
                           list, n * 4);
        data += n * 4;
        for (unsigned i = 0; i < n; i++) {
            uint32_t page = le32_to_cpu(list[i]) & ~((1u << SLOT_SHIFT) - 1);

            if (page && page < DRAM_BASE) {
                qemu_log_mask(LOG_GUEST_ERROR, "dmm: slot (%u,%u) leads to "
                              "0x%08x, which is not memory\n", x0 + i, y,
                              page);
                page = 0;
            }
            /* CPUs translate through the table meanwhile, without the lock */
            qatomic_set(&slot[i], page);
        }
    }
    return (x1 - x0 + 1) * (y1 - y0 + 1);
}

/* Drop the translations that the CPUs have cached. */
static void dmm_flush(Omap5DmmState *s)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .addr_mask = DMM_PAGE_VIEW_SIZE - 1,
            .perm = IOMMU_NONE,
        },
    };

    memory_region_notify_iommu(&s->view, 0, event);
}

static void dmm_refill(Omap5DmmState *s, int engine)
{
    hwaddr base = engine * 0x10;
    uint32_t next = s->regs[(DMM_PAT_DESCR + base) / 4];
    uint32_t status = IRQ_DONE;
    unsigned slots, links = 0;

    slots = dmm_fill(s, s->regs[(DMM_PAT_AREA + base) / 4],
                     s->regs[(DMM_PAT_DATA + base) / 4]);
    while (next) {
        uint32_t descr[4];              /* next, area, ctrl, data */

        if (links++ == REFILL_MAX_LINKS || slots > REFILL_MAX_SLOTS) {
            OMAP5_LIMIT("a refill of the DMM ends after %u descriptors, at "
                        "0x%08x", links, next);
            status = IRQ_ERR_INV_DSC;
            break;
        }
        address_space_read(&omap5_dma_space, next, MEMTXATTRS_UNSPECIFIED,
                           descr, sizeof(descr));
        slots += dmm_fill(s, le32_to_cpu(descr[1]), le32_to_cpu(descr[3]));
        next = le32_to_cpu(descr[0]);
    }
    dmm_flush(s);
    /* the refill finishes at once */
    s->regs[DMM_PAT_IRQSTATUS_RAW / 4] |= status << (engine * 8);
}

static uint64_t dmm_read(void *opaque, hwaddr offset, unsigned size)
{
    Omap5DmmState *s = opaque;

    if (offset == DMM_PAT_IRQSTATUS) {
        offset = DMM_PAT_IRQSTATUS_RAW;
    }
    return s->regs[offset / 4];
}

static void dmm_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    Omap5DmmState *s = opaque;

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

/* Physical address of a byte in the 8, 16 and 32-bit views, 0: not filled */
static hwaddr dmm_tiled_address(Omap5DmmState *s, hwaddr offset)
{
    int width = offset >> 27 ? 7 : 6;           /* bytes per slot, log2 */
    int lines = 12 - width;
    uint32_t x = offset & ((LUT_WIDTH << width) - 1);
    uint32_t y = (offset & 0x07ffffff) >> (width + 8);
    uint32_t page = s->lut[(y >> lines) * LUT_WIDTH + (x >> width)];

    return page ? page + ((y & ((1u << lines) - 1)) << width) +
                  (x & ((1u << width) - 1)) : 0;
}

static uint64_t dmm_tiled_read(void *opaque, hwaddr offset, unsigned size)
{
    hwaddr addr = dmm_tiled_address(opaque, offset);
    uint8_t data[8] = { 0 };

    if (!addr) {
        qemu_log_mask(LOG_GUEST_ERROR, "dmm: read of an empty tile, 0x%"
                      HWADDR_PRIx "\n", 0x60000000 + offset);
        return 0;
    }
    address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                       data, size);
    return ldq_le_p(data);
}

static void dmm_tiled_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    hwaddr addr = dmm_tiled_address(opaque, offset);
    uint8_t data[8];

    if (!addr) {
        qemu_log_mask(LOG_GUEST_ERROR, "dmm: write to an empty tile, 0x%"
                      HWADDR_PRIx "\n", 0x60000000 + offset);
        return;
    }
    stq_le_p(data, value);
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        data, size);
}

static const MemoryRegionOps dmm_tiled_ops = {
    .read = dmm_tiled_read,
    .write = dmm_tiled_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static IOMMUTLBEntry dmm_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                   IOMMUAccessFlags flag, int iommu_idx)
{
    Omap5DmmState *s = container_of(iommu, Omap5DmmState, view);
    hwaddr mask = (1u << SLOT_SHIFT) - 1;
    uint32_t page = qatomic_read(&s->lut[LUT_PAGE_VIEW + (addr >> SLOT_SHIFT)]);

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
    .name = TYPE_OMAP5_DMM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Omap5DmmState, DMM_REGS_SIZE / 4),
        VMSTATE_UINT32_ARRAY(lut, Omap5DmmState, LUT_SLOTS),
        VMSTATE_END_OF_LIST()
    }
};

static void dmm_reset(DeviceState *dev)
{
    Omap5DmmState *s = OMAP5_DMM(dev);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->lut, 0, sizeof(s->lut));
    dmm_flush(s);
}

static void dmm_init(Object *obj)
{
    Omap5DmmState *s = OMAP5_DMM(obj);

    memory_region_init_io(&s->regs_mr, obj, &dmm_ops, s, TYPE_OMAP5_DMM,
                          DMM_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->regs_mr);
    memory_region_init_iommu(&s->view, sizeof(s->view), TYPE_OMAP5_TILER_IOMMU,
                             obj, "omap5.tiler-page", DMM_PAGE_VIEW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), MEMORY_REGION(&s->view));
    memory_region_init_io(&s->tiled, obj, &dmm_tiled_ops, s,
                          "omap5.tiler-2d", DMM_TILED_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->tiled);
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
        .name = TYPE_OMAP5_DMM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Omap5DmmState),
        .instance_init = dmm_init,
        .class_init = dmm_class_init,
    }, {
        .name = TYPE_OMAP5_TILER_IOMMU,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = dmm_iommu_class_init,
    },
};

DEFINE_TYPES(dmm_types)
