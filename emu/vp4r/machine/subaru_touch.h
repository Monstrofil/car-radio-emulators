/*
 * The Subaru unit's touch panel controller.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SUBARU_TOUCH_H
#define SUBARU_TOUCH_H

#define TYPE_SUBARU_TOUCH "subaru-touch"
#define SUBARU_TOUCH_RESET "reset-n"    /* its input, active low */

/* The controller at address 0x24 of the bus; irq falls for each event. */
DeviceState *subaru_touch_create(I2CBus *bus, qemu_irq irq);

#endif
