/*
 * OMAP3730 USB glue: the ULPI PHYs behind the EHCI host and the host/TLL wrappers. The OTG core is in omap3_musb.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "omap3.h"

OBJECT_DECLARE_SIMPLE_TYPE(Omap3Usb, OMAP3_USB)
struct Omap3Usb {
    SysBusDevice parent_obj;
    MemoryRegion host, tll, ulpi;
    uint32_t host_regs[0x400 / 4], tll_regs[0x1000 / 4];
    uint32_t insn05;
    uint8_t phy[4][64];         /* [1..3] host ports */
};

static uint8_t phy_read(Omap3Usb *s, int n, uint8_t r)
{
    /* set/clear aliases read the register itself */
    r &= 0x3f;
    if (r >= 0x04 && r < 0x16) {
        r = r - (r - 4) % 3;
    }
    return s->phy[n][r];
}

static void phy_write(Omap3Usb *s, int n, uint8_t r, uint8_t v)
{
    r &= 0x3f;
    if (r >= 0x04 && r < 0x13) {
        int k = (r - 4) % 3;
        uint8_t *p = &s->phy[n][r - k];
        *p = k == 0 ? v : k == 1 ? *p | v : *p & ~v;
        if (r - k == 4) {
            *p &= ~0x20;                        /* Reset clears itself */
        }
        return;
    }
    if (r >= 0x16) {
        s->phy[n][r] = v;
    }
}

/* ---- host wrapper, TLL ---- */

static uint64_t host_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Usb *s = opaque;
    return a == 0x14 ? 7 : s->host_regs[a / 4];
}

static void host_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Usb *s = opaque;
    s->host_regs[a / 4] = a == 0x10 ? v & ~2 : v;
}

static uint64_t tll_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Usb *s = opaque;
    return a == 0x14 ? 1 : s->tll_regs[a / 4];
}

static void tll_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Usb *s = opaque;
    s->tll_regs[a / 4] = a == 0x10 ? v & ~2 : v;
}

/* ---- INSNREG05: ULPI access of the host ports ---- */

static uint64_t ulpi_read(void *opaque, hwaddr a, unsigned size)
{
    Omap3Usb *s = opaque;
    return a == 4 ? s->insn05 : 0;
}

static void ulpi_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    Omap3Usb *s = opaque;
    int port = (v >> 24) & 15, op = (v >> 22) & 3;
    uint8_t r = (v >> 16) & 0x3f;

    if (a != 4) {
        return;
    }
    if (r == 0x2f) {
        r = (v >> 8) & 0xff;                    /* extended access */
    }
    if ((v & (1u << 31)) && port >= 1 && port <= 3) {
        if (op == 3) {
            v = (v & ~0xffull) | phy_read(s, port, r);
        } else if (op == 2) {
            phy_write(s, port, r, v);
        }
    }
    s->insn05 = v & ~(1u << 31);
}

static Omap3RegKind host_kind(hwaddr a) { return OMAP3_REG_WORD; }
static Omap3RegKind ulpi_kind(hwaddr a) { return OMAP3_REG_WORD; }

static Omap3RegKind tll_kind(hwaddr a) { return OMAP3_REG_WORD; }

OMAP3_REG_OPS(host);
OMAP3_REG_OPS(tll);
OMAP3_REG_OPS(ulpi);

static void usb_reset(DeviceState *dev)
{
    Omap3Usb *s = OMAP3_USB(dev);
    memset(s->host_regs, 0, sizeof(s->host_regs));
    memset(s->tll_regs, 0, sizeof(s->tll_regs));
    s->host_regs[0] = 0x10;
    memset(s->phy, 0, sizeof(s->phy));
    for (int i = 0; i < 4; i++) {
        static const uint8_t id[4] = { 0x24, 0x04, 0x09, 0x00 };    /* SMSC USB83340 */
        memcpy(s->phy[i], id, 4);
        s->phy[i][0x04] = 0x41;
        s->phy[i][0x07] = 0x00;
        s->phy[i][0x0a] = 0x06;
        s->phy[i][0x0d] = s->phy[i][0x10] = 0x1f;
        s->phy[i][0x13] = 0x14;                 /* ID high (no host cable), session end */
    }
}

static void usb_init(Object *obj)
{
    Omap3Usb *s = OMAP3_USB(obj);
    SysBusDevice *d = SYS_BUS_DEVICE(obj);
    memory_region_init_io(&s->host, obj, &host_ops, s, "omap3-uhh", 0x400);
    memory_region_init_io(&s->tll, obj, &tll_ops, s, "omap3-tll", 0x1000);
    memory_region_init_io(&s->ulpi, obj, &ulpi_ops, s, "omap3-ulpi", 0x10);
    sysbus_init_mmio(d, &s->host);
    sysbus_init_mmio(d, &s->tll);
    sysbus_init_mmio(d, &s->ulpi);
}

static void usb_class_init(ObjectClass *oc, void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), usb_reset);
    DEVICE_CLASS(oc)->vmsd = &cmc_no_vmstate;
}

static const TypeInfo omap3_usb_types[] = {
    { .name = TYPE_OMAP3_USB, .parent = TYPE_SYS_BUS_DEVICE,
      .instance_size = sizeof(Omap3Usb), .instance_init = usb_init,
      .class_init = usb_class_init },
};
DEFINE_TYPES(omap3_usb_types)
