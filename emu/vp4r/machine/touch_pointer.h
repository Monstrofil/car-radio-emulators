/*
 * QEMU's pointer as a finger on a touch panel: where it is, and the contacts
 * that the guest has not taken yet.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TOUCH_POINTER_H
#define HW_ARM_TOUCH_POINTER_H

#include "migration/vmstate.h"
#include "ui/input.h"

#define TOUCH_CONTACTS          16
#define TOUCH_POINTER_EVENTS    (INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | \
                                 INPUT_EVENT_MASK_REL)

typedef struct TouchContact {
    uint16_t x, y;
    bool down;
} TouchContact;

typedef struct TouchPointer {
    uint16_t width, height;             /* units of the panel, set by its owner */
    TouchContact now, queued;           /* the finger, and the newest report */
    TouchContact queue[TOUCH_CONTACTS];
    uint8_t head, count;
} TouchPointer;

extern const VMStateDescription vmstate_touch_pointer;

void touch_pointer_reset(TouchPointer *p);
/* For the event and sync functions of a QemuInputHandler; sync returns whether
 * there is something new to report. */
void touch_pointer_event(TouchPointer *p, InputEvent *evt);
bool touch_pointer_sync(TouchPointer *p);
/* Take the oldest contact; false if there is none */
bool touch_pointer_next(TouchPointer *p, TouchContact *contact);

#endif
