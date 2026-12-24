/*
 * The USB port of the car: QEMU's DWC3 and xHCI with the OMAP5's register
 * layout (omap5.dtsi usb_dwc3, SPI 92; driver devu-hcd-omap5-xhci). The
 * wrapper at 0x4a020000 and the PHYs are plain registers of omap5_regs.c.
 *
 * QEMU has the runtime registers and doorbells of the xHCI at 0x1000 and
 * 0x2000. io-usb-otg maps only 4 KiB of a controller that is not on PCI, so on
 * this chip they are in the first page. The offsets below are free places and
 * not read from a chip; the driver takes them from RTSOFF and DBOFF.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/usb/hcd-dwc3.h"
#include "omap5.h"

#define RUNTIME_OFFSET  0x480
#define DOORBELL_OFFSET 0x500

/* DBOFF and RTSOFF */
static uint64_t offsets_read(void *opaque, hwaddr offset, unsigned size)
{
    return offset ? RUNTIME_OFFSET : DOORBELL_OFFSET;
}

static void offsets_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
}

static const MemoryRegionOps offsets_ops = {
    .read = offsets_read,
    .write = offsets_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* One USB 2 and one USB 3 root port, one interrupter. */
void sync3_usb_create(MemoryRegion *memory, MemoryRegion *dma, hwaddr base,
                      qemu_irq irq)
{
    DeviceState *dev = qdev_new(TYPE_USB_DWC3);
    XHCISysbusState *sysbus = &USB_DWC3(dev)->sysbus_xhci;
    XHCIState *xhci = &sysbus->xhci;
    MemoryRegion *offsets = g_new(MemoryRegion, 1);
    MemoryRegion *runtime = g_new(MemoryRegion, 1);
    MemoryRegion *doorbells = g_new(MemoryRegion, 1);

    qdev_prop_set_uint32(dev, "intrs", 1);
    qdev_prop_set_uint32(dev, "slots", XHCI_MAXSLOTS);
    object_property_set_link(OBJECT(sysbus), "dma", OBJECT(dma), &error_abort);
    qdev_prop_set_uint32(DEVICE(xhci), "p2", 1);
    qdev_prop_set_uint32(DEVICE(xhci), "p3", 1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(sysbus), 0, irq);

    memory_region_init_io(offsets, OBJECT(dev), &offsets_ops, NULL,
                          "xhci-offsets", 8);
    memory_region_add_subregion_overlap(memory, base + 0x14, offsets, 1);
    memory_region_init_alias(runtime, OBJECT(dev), "xhci-runtime",
                             &xhci->mem_runtime, 0, 0x40);
    memory_region_add_subregion_overlap(memory, base + RUNTIME_OFFSET, runtime,
                                        1);
    memory_region_init_alias(doorbells, OBJECT(dev), "xhci-doorbells",
                             &xhci->mem_doorbell, 0, (XHCI_MAXSLOTS + 1) * 4);
    memory_region_add_subregion_overlap(memory, base + DOORBELL_OFFSET,
                                        doorbells, 1);
}
