/*
 * The head unit's touch panel controller.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef VP4R_TOUCH_H
#define VP4R_TOUCH_H

#define TYPE_VP4R_TOUCH "vp4r-touch"

/* The controller at address 0x4a of the bus; chg is its interrupt line. */
void vp4r_touch_create(I2CBus *bus, qemu_irq chg);

#endif
