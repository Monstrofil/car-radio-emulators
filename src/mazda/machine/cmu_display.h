/*
 * Mazda CMU: the display unit at the other end of the LVDS cable
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CMU_DISPLAY_H
#define CMU_DISPLAY_H

#include "chardev/char.h"

#define TYPE_CMU_DISPLAY "cmu-display"

/* what the UART of the link talks to */
Chardev *cmu_display_chardev(DeviceState *dev);

#endif
