/*
 * USB host controllers of the DRA74x as used by the VP4R firmware.
 *
 * The stock io-usb-otg runs devu-hcd-omap5-xhci.so on the two DWC3 cores.
 * A DWC3 core in host mode is an xHCI controller, so QEMU's xHCI model sits at
 * the core's base address. The DWC3 global registers (+0xc100) and the TI
 * wrapper (core - 0x10000) stay in the register file.
 *
 * The driver maps only the first few KiB of the core, where the real DWC3 keeps
 * all of its xHCI registers. QEMU puts the runtime and doorbell registers at
 * +0x1000 and +0x2000, so both are shown again lower and RTSOFF/DBOFF say so.
 * With the offsets of QEMU the driver's writes never reach the controller.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/usb/hcd-xhci-sysbus.h"
#include "exec/address-spaces.h"
#include "vp4r_usb.h"

/* As on the guest's io-usb-otg command line: irq= is the GIC interrupt ID. */
static const struct { hwaddr base; int irq; } vp4r_xhci[VP4R_USB_HOSTS] = {
    { 0x48890000, 108 },    /* USB1: usb-bus.0 */
    { 0x488d0000, 110 },    /* USB2: usb-bus.1 */
};
#define GIC_FIRST_SPI 32

/* where QEMU's model has the registers, and where the guest is told */
#define QEMU_OFF_RUNTIME  0x1000
#define QEMU_OFF_DOORBELL 0x2000
#define OFF_RUNTIME       0x600
#define OFF_DOORBELL      0x800
#define RUNTIME_SIZE      0x40      /* MFINDEX and one interrupter */
#define DOORBELL_SIZE     0x200
#define CAP_DBOFF         0x14      /* followed by RTSOFF */

static uint64_t offsets_read(void *opaque, hwaddr reg, unsigned size)
{
    return reg < 4 ? OFF_DOORBELL : OFF_RUNTIME;
}

static void offsets_write(void *opaque, hwaddr reg, uint64_t value,
                          unsigned size)
{
}

static const MemoryRegionOps offsets_ops = {
    .read = offsets_read,
    .write = offsets_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void show_at(MemoryRegion *mr, hwaddr addr)
{
    memory_region_add_subregion_overlap(get_system_memory(), addr, mr, 1);
}

static void compact_layout(MemoryRegion *xhci, hwaddr base)
{
    MemoryRegion *offsets = g_new(MemoryRegion, 1);
    MemoryRegion *runtime = g_new(MemoryRegion, 1);
    MemoryRegion *doorbell = g_new(MemoryRegion, 1);

    memory_region_init_io(offsets, NULL, &offsets_ops, NULL,
                          "vp4r.xhci-offsets", 8);
    show_at(offsets, base + CAP_DBOFF);
    memory_region_init_alias(runtime, NULL, "vp4r.xhci-runtime", xhci,
                             QEMU_OFF_RUNTIME, RUNTIME_SIZE);
    show_at(runtime, base + OFF_RUNTIME);
    memory_region_init_alias(doorbell, NULL, "vp4r.xhci-doorbell", xhci,
                             QEMU_OFF_DOORBELL, DOORBELL_SIZE);
    show_at(doorbell, base + OFF_DOORBELL);
}

void vp4r_usb_init(DeviceState *gic, DeviceState *host[VP4R_USB_HOSTS])
{
    for (int i = 0; i < VP4R_USB_HOSTS; i++) {
        DeviceState *dev = host[i] = qdev_new(TYPE_XHCI_SYSBUS);

        qdev_prop_set_uint32(dev, "intrs", 1);
        qdev_prop_set_uint32(dev, "slots", 64);
        /* two ports: with one, QEMU puts a full speed hub in front */
        qdev_prop_set_uint32(dev, "p2", 2);
        qdev_prop_set_uint32(dev, "p3", 2);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, vp4r_xhci[i].base);
        compact_layout(sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
                       vp4r_xhci[i].base);
        qdev_connect_gpio_out_named(dev, SYSBUS_DEVICE_GPIO_IRQ, 0,
                qdev_get_gpio_in(gic, vp4r_xhci[i].irq - GIC_FIRST_SPI));
    }
}
