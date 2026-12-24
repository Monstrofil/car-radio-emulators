/*
 * Bluetooth half of a Broadcom BCM4339: the chip as a UART's other end.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_BCM4339_BT_H
#define HW_ARM_BCM4339_BT_H

#include "chardev/char.h"

#define TYPE_BCM4339_BT "chardev-bcm4339-bt"

/* The chip's pins: its power (BT_REG_ON) and its CTS, low when it may send */
enum { BCM4339_BT_ON, BCM4339_BT_CTS, BCM4339_BT_PINS };

/*
 * A new chip without power; *pins are its inputs. With @telephone there is
 * somebody in the room that the car can pair with.
 */
Chardev *bcm4339_bt_create(const char *id, bool telephone,
                           qemu_irq pins[BCM4339_BT_PINS]);
/* The board's supply goes off and on */
void bcm4339_bt_reset(Chardev *chr);

#endif
