/*
 * A display behind an FPD-Link III cable: the serializer in the head unit and
 * the deserializer in the display.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_FPDLINK_H
#define HW_ARM_FPDLINK_H

#include "hw/i2c/i2c.h"

#define TYPE_DS90UH925 "ds90uh925"
#define TYPE_DS90UH926 "ds90uh926"

/*
 * The serializer at "address" of the bus, with the deserializer at the other
 * end; intb is the interrupt line to the CPU. The returned bus is the one in
 * the display, *intb_in the interrupt line of the devices there; both active
 * low.
 */
I2CBus *fpdlink_create(I2CBus *bus, uint8_t address, qemu_irq intb,
                       qemu_irq *intb_in);

#endif
