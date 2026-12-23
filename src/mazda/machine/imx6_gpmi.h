/*
 * i.MX6 raw NAND path: APBH DMA, GPMI and the BCH ECC unit.
 * Regions: 0 APBH, 1 GPMI, 2 BCH. Interrupts in the same order.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_IMX6_GPMI_H
#define MAZDA_IMX6_GPMI_H

#include "qom/object.h"

#define TYPE_IMX6_GPMI "imx6-gpmi"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6GpmiState, IMX6_GPMI)

#endif
