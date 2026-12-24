/*
 * Mazda CMU: the Bluetooth controller on UART4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CMU_BT_H
#define CMU_BT_H

#include "chardev/char.h"

#define TYPE_CMU_BT "cmu-bt"

/* What the UART talks to */
Chardev *cmu_bt_chardev(DeviceState *dev);

#endif
