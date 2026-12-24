/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef IMX6_IPU_H
#define IMX6_IPU_H

#include "qom/object.h"
#include "ui/surface.h"

#define TYPE_IMX6_IPU "imx6-ipu"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6IpuState, IMX6_IPU)

/* Size of the picture on display interface DI; false when it is off */
bool imx6_ipu_size(Imx6IpuState *s, unsigned di, int *width, int *height);

/*
 * Compose the picture of display interface DI into a 32 bpp surface: the lines
 * that differ from the last time, or all. False: nothing has changed, else the
 * changes are in the lines from top up to, not including, bottom.
 */
bool imx6_ipu_render(Imx6IpuState *s, unsigned di, DisplaySurface *surface,
                     bool all, int *top, int *bottom);

#endif
