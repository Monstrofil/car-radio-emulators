/*
 * USB host controllers of the DRA74x as used by the VP4R firmware.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_USB_H
#define HW_ARM_VP4R_USB_H

#include "hw/qdev-core.h"

#define VP4R_USB_HOSTS 2
#define TYPE_VP4R_MEDIA_HUB "vp4r-media-hub"

/* Create both host controllers; their interrupts go into the GIC. */
void vp4r_usb_init(DeviceState *gic, DeviceState *host[VP4R_USB_HOSTS]);

#endif
