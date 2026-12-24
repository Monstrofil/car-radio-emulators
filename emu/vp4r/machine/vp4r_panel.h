/*
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_VP4R_PANEL_H
#define HW_ARM_VP4R_PANEL_H

#include "chardev/char.h"
#include "ui/console.h"

#define TYPE_VP4R_PANEL "vp4r-panel"
/* The device's name: -display sdl,device=, screendump, input-send-event */
#define VP4R_PANEL_ID   "panel"

/*
 * @radio: the console with the radio's picture. @car: the program that is the
 * rest of the car, or NULL. After the touch controller, see panel_sync().
 */
void vp4r_panel_create(QemuConsole *radio, Chardev *car);

#endif
