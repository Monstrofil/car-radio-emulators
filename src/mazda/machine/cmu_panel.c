/*
 * The LVDS side of the CMU display: the i.MX6 LDB and the panel behind it.
 *
 * The LDB has no registers of its own but two of the IOMUXC: GPR2 switches
 * its channel 0 on (bits 1:0; 1 or 3), GPR3 selects the display interface
 * that feeds it (bits 7:6: IPU1 DI0, IPU1 DI1, IPU2 DI0, IPU2 DI1).
 * The panel shows what arrives there. It has no size of its own: the window
 * takes the size of the picture. The serializer and deserializer chips
 * between the two are not modelled here.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "ui/console.h"
#include "imx6_iomuxc.h"
#include "imx6_ipu.h"
#include "cmu_panel.h"

OBJECT_DECLARE_SIMPLE_TYPE(CmuPanelState, CMU_PANEL)

struct CmuPanelState {
    DeviceState parent_obj;
    QemuConsole *con;
    Imx6IomuxcState *iomuxc;
    Imx6IpuState *ipu[2];
    unsigned mux;
    bool blank;                 /* no picture, and that has been drawn */
    bool all;                   /* the next picture is to be drawn anew */
};

static void panel_update(void *opaque)
{
    CmuPanelState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    unsigned mode = imx6_iomuxc_gpr(s->iomuxc, 2) & 3;
    unsigned mux = imx6_iomuxc_gpr(s->iomuxc, 3) >> 6 & 3;
    Imx6IpuState *ipu = s->ipu[mux >> 1];
    bool all = s->all || mux != s->mux || s->blank;
    int w, h, top, bottom;

    if (!(mode & 1) || !imx6_ipu_size(ipu, mux & 1, &w, &h)) {
        if (!s->blank || s->all) {
            memset(surface_data(surface), 0,
                   surface_stride(surface) * surface_height(surface));
            dpy_gfx_update_full(s->con);
        }
        s->blank = true;
        s->all = false;
        return;
    }
    if (w != surface_width(surface) || h != surface_height(surface)) {
        qemu_console_resize(s->con, w, h);
        surface = qemu_console_surface(s->con);
        all = true;
    }
    s->mux = mux;
    s->all = s->blank = false;
    if (imx6_ipu_render(ipu, mux & 1, surface, all, &top, &bottom)) {
        dpy_gfx_update(s->con, 0, top, w, bottom - top);
    }
}

static void panel_invalidate(void *opaque)
{
    CMU_PANEL(opaque)->all = true;
}

static const GraphicHwOps panel_ops = {
    .invalidate = panel_invalidate,
    .gfx_update = panel_update,
};

static void panel_realize(DeviceState *dev, Error **errp)
{
    CmuPanelState *s = CMU_PANEL(dev);

    if (!s->iomuxc || !s->ipu[0] || !s->ipu[1]) {
        error_setg(errp, "cmu-panel: not connected");
        return;
    }
    s->con = graphic_console_init(dev, 0, &panel_ops, s);
    qemu_console_resize(s->con, 800, 480);
}

static const Property panel_props[] = {
    DEFINE_PROP_LINK("iomuxc", CmuPanelState, iomuxc, TYPE_IMX6_IOMUXC,
                     Imx6IomuxcState *),
    DEFINE_PROP_LINK("ipu1", CmuPanelState, ipu[0], TYPE_IMX6_IPU,
                     Imx6IpuState *),
    DEFINE_PROP_LINK("ipu2", CmuPanelState, ipu[1], TYPE_IMX6_IPU,
                     Imx6IpuState *),
};

static void panel_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = panel_realize;
    dc->desc = "Mazda CMU display";
    device_class_set_props(dc, panel_props);
}

static const TypeInfo panel_info = {
    .name = TYPE_CMU_PANEL,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(CmuPanelState),
    .class_init = panel_class_init,
};

static void panel_register(void)
{
    type_register_static(&panel_info);
}
type_init(panel_register)
