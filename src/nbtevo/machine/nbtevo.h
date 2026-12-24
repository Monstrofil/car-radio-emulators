/*
 * BMW NBT EVO head unit: devices around the OMAP5432.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_NBTEVO_H
#define HW_ARM_NBTEVO_H

#include "../sync3/omap5_soc.h"

#define TYPE_OMAP5_C2C    "omap5-c2c"
#define TYPE_OMAP5_MCSPI  "omap5-mcspi"
#define TYPE_NBTEVO_IOHUB "nbtevo-iohub"
#define TYPE_NBTEVO_V850  "nbtevo-v850"

/* The other end of a McSPI that is a slave; see omap5_mcspi.c */
bool omap5_mcspi_clock(DeviceState *dev, uint32_t in, uint32_t *out);
void omap5_mcspi_set_master(DeviceState *dev, void (*poll)(void *opaque),
                            void *opaque);

/*
 * @program: what speaks for the controller; NULL: it is silent. Its lines are
 * the named GPIOs "request" and "txdone" (in) and "sack" (out).
 */
DeviceState *nbtevo_v850_create(Chardev *program, DeviceState *mcspi);

#endif
