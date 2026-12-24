/*
 * QEMU's pointer as a finger on a touch panel, see touch_pointer.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "touch_pointer.h"

void touch_pointer_reset(TouchPointer *p)
{
    memset(&p->now, 0, sizeof(p->now));
    memset(&p->queued, 0, sizeof(p->queued));
    memset(p->queue, 0, sizeof(p->queue));
    p->head = p->count = 0;
}

void touch_pointer_event(TouchPointer *p, InputEvent *evt)
{
    InputMoveEvent *move;
    uint16_t *axis;
    int size;

    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS:          /* VNC, QMP */
    case INPUT_EVENT_KIND_REL:          /* the monitor's mouse_move */
        move = evt->type == INPUT_EVENT_KIND_ABS ? evt->u.abs.data
                                                 : evt->u.rel.data;
        axis = move->axis == INPUT_AXIS_X ? &p->now.x : &p->now.y;
        size = move->axis == INPUT_AXIS_X ? p->width : p->height;
        if (evt->type == INPUT_EVENT_KIND_ABS) {
            *axis = qemu_input_scale_axis(move->value, INPUT_EVENT_ABS_MIN,
                                          INPUT_EVENT_ABS_MAX, 0, size - 1);
        } else {
            *axis = MIN(MAX((int64_t)*axis + move->value, 0), size - 1);
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->u.btn.data->button == INPUT_BUTTON_LEFT) {
            p->now.down = evt->u.btn.data->down;
        }
        break;
    default:
        break;
    }
}

bool touch_pointer_sync(TouchPointer *p)
{
    TouchContact *last = &p->queue[(p->head + p->count + TOUCH_CONTACTS - 1) %
                                   TOUCH_CONTACTS];
    bool moved = p->now.x != p->queued.x || p->now.y != p->queued.y;

    if (p->now.down == p->queued.down && !(p->now.down && moved)) {
        return false;
    }
    /*
     * A guest that does not keep up gets the latest position only, but it gets
     * every touch and release.
     */
    if (p->count > 1 && p->now.down && last->down &&
        p->queue[(p->head + p->count - 2) % TOUCH_CONTACTS].down) {
        *last = p->now;
    } else {
        if (p->count == TOUCH_CONTACTS) {           /* nobody reads */
            p->head = (p->head + 1) % TOUCH_CONTACTS;
            p->count--;
        }
        p->queue[(p->head + p->count) % TOUCH_CONTACTS] = p->now;
        p->count++;
    }
    p->queued = p->now;
    return true;
}

bool touch_pointer_next(TouchPointer *p, TouchContact *contact)
{
    if (!p->count) {
        return false;
    }
    *contact = p->queue[p->head];
    p->head = (p->head + 1) % TOUCH_CONTACTS;
    p->count--;
    return true;
}

static const VMStateDescription vmstate_touch_contact = {
    .name = "touch-contact",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(x, TouchContact),
        VMSTATE_UINT16(y, TouchContact),
        VMSTATE_BOOL(down, TouchContact),
        VMSTATE_END_OF_LIST()
    }
};

static int touch_pointer_post_load(void *opaque, int version_id)
{
    TouchPointer *p = opaque;

    return p->head < TOUCH_CONTACTS && p->count <= TOUCH_CONTACTS ? 0 : -EINVAL;
}

const VMStateDescription vmstate_touch_pointer = {
    .name = "touch-pointer",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = touch_pointer_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(now, TouchPointer, 1, vmstate_touch_contact,
                       TouchContact),
        VMSTATE_STRUCT(queued, TouchPointer, 1, vmstate_touch_contact,
                       TouchContact),
        VMSTATE_STRUCT_ARRAY(queue, TouchPointer, TOUCH_CONTACTS, 1,
                             vmstate_touch_contact, TouchContact),
        VMSTATE_UINT8(head, TouchPointer),
        VMSTATE_UINT8(count, TouchPointer),
        VMSTATE_END_OF_LIST()
    }
};
