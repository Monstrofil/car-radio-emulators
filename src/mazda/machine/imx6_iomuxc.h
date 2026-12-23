/*
 * i.MX6 IOMUXC, and plain register files for blocks without behaviour.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MAZDA_IMX6_IOMUXC_H
#define MAZDA_IMX6_IOMUXC_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX6_IOMUXC "imx6-iomuxc"
OBJECT_DECLARE_SIMPLE_TYPE(Imx6IomuxcState, IMX6_IOMUXC)

struct Imx6IomuxcState {
    SysBusDevice parent_obj;
    MemoryRegion io;
    uint32_t regs[0x1000];
    qemu_irq nor_cs;                    /* the pad EIM_EB2 */
    int level[2];                       /* its sources: GPIO2_30, ECSPI1 SS0 */
};

uint32_t imx6_iomuxc_gpr(Imx6IomuxcState *s, unsigned n);

/*
 * A register block that stores what is written and does nothing else.
 * Every access is logged as unimplemented, so nothing hides behind it.
 */
#define TYPE_CMU_REGFILE "cmu-regfile"
void cmu_regfile_create(const char *name, hwaddr base, uint32_t size);

#endif
