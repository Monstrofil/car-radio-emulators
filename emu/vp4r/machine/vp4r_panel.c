/*
 * The buttons and knobs under the head unit's screen, to be used with a mouse.
 *
 * In the car this panel is a control unit of its own on the vehicle bus: the
 * radio hears of a press from its RH850, the climate unit hears of it by itself,
 * and the lamps show what the units answer. Here a program on the other end of a
 * chardev (guest/rh850.py with guest/car.py) is all of these, so the panel only
 * says what is pressed or turned and shows the lamps that it is told.
 *
 * The device has a console of its own: the radio's picture and the panel below
 * it, as in the car. What the pointer does on the radio's part goes on to the
 * touch controller. The radio's console stays as it is.
 *
 * Wire format of the chardev:
 *   panel -> car   2 bytes: the control's number (enum control), and 1 pressed,
 *                  0 released or, for a knob, the steps, below 0 to the left.
 *                  0, 0: the panel starts, nothing is pressed, no lamp is lit
 *   car -> panel   3 bytes: 0x5a, the lamps that are lit (bit n is lamp n of enum
 *                  lamp), the same inverted
 * It is made for this emulator and is not the traffic on the car's bus.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "monitor/qdev.h"
#include "system/runstate.h"
#include "ui/console.h"
#include "ui/input.h"
#include "chr_queue.h"
#include "panel_draw.h"
#include "vp4r_dss.h"
#include "vp4r_panel.h"

OBJECT_DECLARE_SIMPLE_TYPE(Vp4rPanelState, VP4R_PANEL)

/* The radio's part has at least the size of its screen, also before it draws */
#define RADIO_WIDTH     1024
#define RADIO_HEIGHT    768
#define PANEL_WIDTH     1024
#define PANEL_HEIGHT    296

#define STEP_ANGLE      ((float)M_PI / 12)      /* of a knob: 24 in a turn */
#define TURN_MAX        24                      /* steps in one message */
/* What waits for a program that does not read: 512 messages */
#define QUEUE_MAX       KiB
#define LAMPS_MAGIC     0x5a

enum control {
    NONE,
    VOLUME, POWER, MUTE, ESC_OFF, STOP_START_OFF, SCREEN_OFF, TUNE, ENTER,
    DRIVER_WARMER, DRIVER_COOLER, FAN, FAN_OFF, AUTO,
    PASSENGER_WARMER, PASSENGER_COOLER, AC, RECIRCULATION, FRONT_DEFROST,
    REAR_DEFROST,
    CONTROLS
};

enum lamp {
    LAMP_ESC_OFF, LAMP_STOP_START_OFF, LAMP_AUTO, LAMP_AC, LAMP_RECIRCULATION,
    LAMP_FRONT_DEFROST, LAMP_REAR_DEFROST, NO_LAMP
};

/* Rectangles of the panel; knobs and what is on them follow below */
static const struct {
    uint8_t control;
    int16_t x0, y0, x1, y1;
    uint8_t lamp;
} buttons[] = {
    { MUTE,             292,  24, 404,  82, NO_LAMP },
    { ESC_OFF,          428,  24, 509,  82, LAMP_ESC_OFF },
    { STOP_START_OFF,   515,  24, 596,  82, LAMP_STOP_START_OFF },
    { SCREEN_OFF,       620,  24, 732,  82, NO_LAMP },
    { DRIVER_WARMER,    326, 106, 414, 180, NO_LAMP },
    { DRIVER_COOLER,    326, 184, 414, 258, NO_LAMP },
    { PASSENGER_WARMER, 610, 106, 698, 180, NO_LAMP },
    { PASSENGER_COOLER, 610, 184, 698, 258, NO_LAMP },
    { AC,                98, 200, 204, 268, LAMP_AC },
    { RECIRCULATION,    210, 200, 316, 268, LAMP_RECIRCULATION },
    { FRONT_DEFROST,    708, 200, 814, 268, LAMP_FRONT_DEFROST },
    { REAR_DEFROST,     820, 200, 926, 268, LAMP_REAR_DEFROST },
};

/* The ring turns, the cap is one button or two, one above the other */
static const struct {
    uint8_t turn, upper, lower;
    int16_t x, y, radius, cap;
} knobs[] = {
    { VOLUME, POWER,   POWER, 112, 104, 78, 52 },
    { TUNE,   ENTER,   ENTER, 912, 104, 78, 52 },
    { FAN,    FAN_OFF, AUTO,  512, 184, 88, 62 },
};

/* For the "controls" property, from which panel.py knows them */
static const char *const names[CONTROLS] = {
    [VOLUME] = "volume", [POWER] = "power", [MUTE] = "mute",
    [ESC_OFF] = "esc-off", [STOP_START_OFF] = "stop-start-off",
    [SCREEN_OFF] = "screen-off", [TUNE] = "tune", [ENTER] = "enter",
    [DRIVER_WARMER] = "driver-warmer", [DRIVER_COOLER] = "driver-cooler",
    [FAN] = "fan", [FAN_OFF] = "fan-off", [AUTO] = "auto",
    [PASSENGER_WARMER] = "passenger-warmer",
    [PASSENGER_COOLER] = "passenger-cooler", [AC] = "ac",
    [RECIRCULATION] = "recirculation", [FRONT_DEFROST] = "front-defrost",
    [REAR_DEFROST] = "rear-defrost",
};

/* What the button of the mouse holds */
enum grab { FREE, NOTHING, RADIO, BUTTON, RING };

struct Vp4rPanelState {
    SysBusDevice parent_obj;
    CharBackend chr;
    ChrQueue queue;             /* a snapshot has a new reader: not in it */
    QemuConsole *console, *radio;
    uint8_t in[3];              /* the last bytes from the car */

    uint8_t lamps;
    uint8_t held;               /* the control that is pressed, or NONE */
    uint8_t angle[ARRAY_SIZE(knobs)];   /* in steps, only to be seen */

    /* The pointer, 0..INPUT_EVENT_ABS_MAX, and what it does */
    int32_t x, y, wheel;
    bool down;
    uint8_t grab, ring;         /* ring: index in knobs[] */
    bool turned;                /* since the ring was taken */
    float ring_angle;           /* where the next step counts from */

    bool redraw;                /* the panel's part of the picture is old */
    int radio_width, radio_height;      /* as drawn last */
};

static void panel_send(Vp4rPanelState *s, uint8_t control, int8_t value)
{
    uint8_t message[2] = { control, value };

    if (qemu_chr_fe_backend_open(&s->chr)) {
        chr_queue_send(&s->queue, message, sizeof(message), NULL, 0);
    }
}

static void panel_hold(Vp4rPanelState *s, uint8_t control)
{
    if (s->held) {
        panel_send(s, s->held, 0);
    }
    s->held = control;
    if (control) {
        panel_send(s, control, 1);
    }
    s->redraw = true;
}

static void panel_turn(Vp4rPanelState *s, int knob, int steps)
{
    steps = MIN(MAX(steps, -TURN_MAX), TURN_MAX);
    if (steps) {
        panel_send(s, knobs[knob].turn, steps);
        s->angle[knob] = (s->angle[knob] + 24 + steps) % 24;
        s->redraw = true;
    }
}

/* ------------------------------------------------------------------------
 * The pointer
 */
static int picture_width(Vp4rPanelState *s)
{
    return surface_width(qemu_console_surface(s->console));
}

static int radio_height(Vp4rPanelState *s)
{
    return surface_height(qemu_console_surface(s->console)) - PANEL_HEIGHT;
}

/* Where the pointer is on the panel; above it is below 0 */
static void panel_position(Vp4rPanelState *s, int *x, int *y)
{
    int width = picture_width(s), height = radio_height(s) + PANEL_HEIGHT;

    *x = qemu_input_scale_axis(s->x, INPUT_EVENT_ABS_MIN, INPUT_EVENT_ABS_MAX,
                               0, width - 1) - (width - PANEL_WIDTH) / 2;
    *y = qemu_input_scale_axis(s->y, INPUT_EVENT_ABS_MIN, INPUT_EVENT_ABS_MAX,
                               0, height - 1) - radio_height(s);
}

static int knob_at(int x, int y)
{
    for (int i = 0; i < ARRAY_SIZE(knobs); i++) {
        if (hypotf(x - knobs[i].x, y - knobs[i].y) <= knobs[i].radius) {
            return i;
        }
    }
    return -1;
}

/*
 * The radio's part of the picture is its touch panel. The touch controller takes
 * the events of every console that no other device has claimed; its sync follows
 * ours in the same round, because this handler was registered after it and so
 * comes first (panel_realize).
 */
static void panel_touch(Vp4rPanelState *s, bool button)
{
    DisplaySurface *radio = qemu_console_surface(s->radio);
    int width = surface_width(radio), height = surface_height(radio);
    int x, y;

    panel_position(s, &x, &y);
    x -= (PANEL_WIDTH - width) / 2;
    y += radio_height(s);
    qemu_input_queue_abs(s->radio, INPUT_AXIS_X, MIN(MAX(x, 0), width - 1), 0,
                         width - 1);
    qemu_input_queue_abs(s->radio, INPUT_AXIS_Y, MIN(MAX(y, 0), height - 1), 0,
                         height - 1);
    if (button) {
        qemu_input_queue_btn(s->radio, INPUT_BUTTON_LEFT, s->down);
    }
}

static void panel_press(Vp4rPanelState *s)
{
    int x, y, knob;

    s->grab = NOTHING;
    panel_position(s, &x, &y);
    if (y < 0) {
        s->grab = RADIO;
        panel_touch(s, true);
        return;
    }
    knob = knob_at(x, y);
    if (knob >= 0) {
        int dx = x - knobs[knob].x, dy = y - knobs[knob].y;

        if (hypotf(dx, dy) <= knobs[knob].cap) {
            s->grab = BUTTON;
            panel_hold(s, dy < 0 ? knobs[knob].upper : knobs[knob].lower);
        } else {
            s->grab = RING;
            s->ring = knob;
            s->ring_angle = atan2f(dy, dx);
            s->turned = false;
        }
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(buttons); i++) {
        if (x >= buttons[i].x0 && x < buttons[i].x1 &&
            y >= buttons[i].y0 && y < buttons[i].y1) {
            s->grab = BUTTON;
            panel_hold(s, buttons[i].control);
            return;
        }
    }
}

static void panel_drag(Vp4rPanelState *s)
{
    int x, y, steps;
    float angle;

    if (s->grab == RADIO) {
        panel_touch(s, false);
    }
    if (s->grab != RING) {
        return;
    }
    panel_position(s, &x, &y);
    angle = atan2f(y - knobs[s->ring].y, x - knobs[s->ring].x);
    angle = remainderf(angle - s->ring_angle, 2 * (float)M_PI);
    steps = angle / STEP_ANGLE;
    if (steps) {
        s->turned = true;
        s->ring_angle += steps * STEP_ANGLE;
        panel_turn(s, s->ring, steps);
    }
}

static void panel_release(Vp4rPanelState *s)
{
    int x, y;

    switch (s->grab) {
    case RADIO:
        panel_touch(s, true);
        break;
    case BUTTON:
        panel_hold(s, NONE);
        break;
    case RING:
        if (!s->turned) {       /* a click: one step to the side where it was */
            panel_position(s, &x, &y);
            panel_turn(s, s->ring, x < knobs[s->ring].x ? -1 : 1);
        }
        break;
    }
    s->grab = FREE;
}

static void panel_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    Vp4rPanelState *s = VP4R_PANEL(dev);

    if (evt->type == INPUT_EVENT_KIND_ABS) {
        InputMoveEvent *move = evt->u.abs.data;
        int32_t value = MIN(MAX(move->value, INPUT_EVENT_ABS_MIN),
                            INPUT_EVENT_ABS_MAX);

        if (move->axis == INPUT_AXIS_X) {
            s->x = value;
        } else {
            s->y = value;
        }
    } else if (evt->type == INPUT_EVENT_KIND_BTN) {
        InputBtnEvent *button = evt->u.btn.data;

        if (button->button == INPUT_BUTTON_LEFT) {
            s->down = button->down;
        } else if (button->down && button->button == INPUT_BUTTON_WHEEL_UP) {
            s->wheel++;
        } else if (button->down && button->button == INPUT_BUTTON_WHEEL_DOWN) {
            s->wheel--;
        }
    }
}

/* SDL tells of a button before it tells where it was: only look at the end */
static void panel_sync(DeviceState *dev)
{
    Vp4rPanelState *s = VP4R_PANEL(dev);
    int x, y, knob;

    if (s->down && s->grab == FREE) {
        panel_press(s);
    } else if (!s->down && s->grab != FREE) {
        panel_release(s);
    } else if (s->down) {
        panel_drag(s);
    }
    if (s->wheel) {
        panel_position(s, &x, &y);
        knob = knob_at(x, y);
        if (knob >= 0) {
            panel_turn(s, knob, s->wheel);
        }
        s->wheel = 0;
    }
}

static const QemuInputHandler panel_input_handler = {
    .name = "VP4R front panel",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = panel_event,
    .sync = panel_sync,
};

/* ------------------------------------------------------------------------
 * The picture
 */
#define WHITE   0xe8eaec
#define AMBER   0xffa028
#define RED     0xff4438
#define BLUE    0x3c8cff

static void draw_lamp(const Canvas *c, float x, float y, bool lit)
{
    if (lit) {
        draw_box(c, x - 15, y - 5, x + 15, y + 5, 5, 0x5a3a14, 0x5a3a14);
    }
    draw_box(c, x - 12, y - 2.5f, x + 12, y + 2.5f, 2.5f,
             lit ? AMBER : 0x08090a, lit ? AMBER : 0x3a3c40);
}

/* Three waves with an arrow head at the top: warm air */
static void draw_warm_air(const Canvas *c, float x, float y)
{
    for (int i = -1; i <= 1; i++) {
        draw_strokes(c, "1a0b2d0f1h 0b1a2b", x + i * 9 - 2, y - 7, 2.2f, 1.6f,
                     WHITE);
    }
}

static void draw_car(const Canvas *c, float x, float y, float scale)
{
    draw_strokes(c, "0f0d2c4a9aBcDcEdEf 2f9f", x, y, scale, 1.8f, WHITE);
    draw_arc(c, x + 1.2f * scale, y + 5 * scale, 1.2f * scale, 0, 6.3f, 1.8f,
             WHITE);
    draw_arc(c, x + 10.5f * scale, y + 5 * scale, 1.2f * scale, 0, 6.3f, 1.8f,
             WHITE);
}

static void draw_button_face(const Canvas *c, int control, float x, float y)
{
    switch (control) {
    case MUTE:
        draw_text(c, "MUTE", x, y, 15, WHITE);
        break;
    case SCREEN_OFF:
        draw_text(c, "SCREEN", x, y - 10, 13, WHITE);
        draw_text(c, "OFF", x, y + 10, 13, WHITE);
        break;
    case ESC_OFF:               /* a car from behind and its skid marks */
        draw_strokes(c, "2a1c0d0f8f8d7c6a2a 1f1g 7f7g 1c7c", x - 9, y - 12,
                     2.2f, 1.8f, WHITE);
        draw_strokes(c, "1a0b1c0d 5a4b5c4d", x - 7, y + 3, 2, 1.6f, WHITE);
        draw_text(c, "OFF", x, y + 18, 12, WHITE);
        break;
    case STOP_START_OFF:
        draw_text(c, "A", x, y - 4, 11, WHITE);
        draw_arc(c, x, y - 4, 11, -1.2f, 4.0f, 1.8f, WHITE);
        draw_strokes(c, "0a2b1d", x, y - 17, 2, 1.8f, WHITE);
        draw_text(c, "OFF", x, y + 18, 12, WHITE);
        break;
    case DRIVER_WARMER:
    case PASSENGER_WARMER:
        draw_strokes(c, "0d4a8d", x - 14, y - 5, 3.5f, 4, RED);
        break;
    case DRIVER_COOLER:
    case PASSENGER_COOLER:
        draw_strokes(c, "0a4d8a", x - 14, y - 5, 3.5f, 4, BLUE);
        break;
    case AC:
        draw_text(c, "A/C", x, y + 5, 18, WHITE);
        break;
    case RECIRCULATION:         /* a car and the arrow of the air inside */
        draw_car(c, x - 28, y - 9, 4);
        draw_strokes(c, "0a4a4c0c 1b0c1d", x - 9, y - 3, 3, 1.8f, WHITE);
        break;
    case FRONT_DEFROST:
        draw_strokes(c, "0b2a6a8b6h2h0b", x - 18, y - 16, 4.5f, 1.8f, WHITE);
        draw_warm_air(c, x, y);
        draw_text(c, "FRONT", x, y + 25, 11, WHITE);
        break;
    case REAR_DEFROST:
        draw_strokes(c, "0a8a8f0f0a", x - 20, y - 14, 5, 1.8f, WHITE);
        draw_warm_air(c, x, y);
        draw_text(c, "REAR", x, y + 25, 11, WHITE);
        break;
    }
}

static void draw_fan(const Canvas *c, float x, float y)
{
    for (int i = 0; i < 3; i++) {
        float a = (i * 4 - 3) * (float)M_PI / 6;

        draw_line(c, x + 3 * cosf(a), y + 3 * sinf(a), x + 7 * cosf(a + 0.3f),
                  y + 7 * sinf(a + 0.3f), 6, WHITE);
    }
    draw_disc(c, x, y, 2.5f, WHITE, WHITE);
}

static void draw_knob(const Canvas *c, Vp4rPanelState *s, int knob)
{
    float x = knobs[knob].x, y = knobs[knob].y;
    float radius = knobs[knob].radius, cap = knobs[knob].cap;
    bool upper = s->held && s->held == knobs[knob].upper;
    bool lower = s->held && s->held == knobs[knob].lower;

    draw_disc(c, x, y + 3, radius + 4, 0x050506, 0x050506);     /* shadow */
    draw_disc(c, x, y, radius, 0x5a5d62, 0x26282b);
    draw_disc(c, x, y, radius - 2.5f, 0x2c2e32, 0x101113);
    for (int i = 0; i < 48; i++) {                              /* the grip */
        float a = (s->angle[knob] + i / 2.0f) * STEP_ANGLE;
        bool mark = i % 16 == 0;
        float from = mark ? cap + 7 : radius - 9;

        draw_line(c, x + from * cosf(a), y + from * sinf(a),
                  x + (radius - 4) * cosf(a), y + (radius - 4) * sinf(a),
                  mark ? 2.4f : 1.6f, mark ? 0x9a9ea4 : 0x4a4d52);
    }
    draw_disc(c, x, y, cap + 3.5f, 0xd6d9dc, 0x55585d);         /* chrome */
    draw_disc(c, x, y, cap, upper ? 0x101113 : 0x303236,
              lower ? 0x0c0d0e : 0x1a1b1e);
    switch (knobs[knob].turn) {
    case VOLUME:
        draw_text(c, "VOLUME", x, y - 27, 11, WHITE);
        draw_arc(c, x, y + 9, 13, -0.9f, 4.05f, 2.6f, WHITE);
        draw_line(c, x, y - 8, x, y + 6, 2.6f, WHITE);
        break;
    case TUNE:
        draw_text(c, "TUNE", x, y - 34, 10, WHITE);
        draw_text(c, "BROWSE", x, y - 9, 12, WHITE);
        draw_text(c, "ENTER", x, y + 9, 12, WHITE);
        draw_text(c, "SCROLL", x, y + 34, 9, WHITE);
        break;
    case FAN:
        draw_fan(c, x, y - 38);
        draw_arc(c, x, y + 4, 48, -2.45f, -1.95f, 3.5f, WHITE);
        draw_arc(c, x, y + 4, 48, -1.19f, -0.69f, 5, WHITE);
        draw_text(c, "OFF", x, y - 14, 14, WHITE);
        draw_line(c, x - cap + 1, y, x + cap - 1, y, 2, 0x050506);
        draw_text(c, "AUTO", x, y + 19, 14, WHITE);
        draw_lamp(c, x, y + 42, s->lamps & (1 << LAMP_AUTO));
        break;
    }
}

static void panel_draw(Vp4rPanelState *s, const Canvas *c)
{
    draw_box(c, -20, 0, c->width + 20, c->height + 20, 0, 0x242628, 0x121315);
    draw_line(c, 0, 1, c->width, 1, 2, 0x050506);
    /* the chrome frame around the lower row */
    draw_box(c, 88, 190, 936, 278, 22, 0xc8ccd0, 0x5c6066);
    draw_box(c, 91, 193, 933, 275, 19, 0x0a0b0c, 0x0a0b0c);
    draw_box(c, 320, 98, 704, 266, 16, 0x0a0b0c, 0x0a0b0c);
    draw_box(c, 422, 18, 602, 88, 14, 0x0a0b0c, 0x0a0b0c);
    draw_box(c, 286, 18, 410, 88, 14, 0x0a0b0c, 0x0a0b0c);
    draw_box(c, 614, 18, 738, 88, 14, 0x0a0b0c, 0x0a0b0c);
    for (int i = 0; i < ARRAY_SIZE(buttons); i++) {
        float x0 = buttons[i].x0, y0 = buttons[i].y0;
        float x1 = buttons[i].x1, y1 = buttons[i].y1;
        bool held = s->held == buttons[i].control;
        float x = (x0 + x1) / 2, y = (y0 + y1) / 2 + held;

        draw_box(c, x0, y0, x1, y1, 9, held ? 0x0c0d0e : 0x54575c, 0x1c1d20);
        draw_box(c, x0 + 1, y0 + 1.5f, x1 - 1, y1 - 1, 8,
                 held ? 0x141517 : 0x34363a, held ? 0x202225 : 0x1f2023);
        draw_button_face(c, buttons[i].control, x, y);
        if (buttons[i].lamp != NO_LAMP) {
            draw_lamp(c, x, y0 + 8, s->lamps & (1 << buttons[i].lamp));
        }
    }
    for (int i = 0; i < ARRAY_SIZE(knobs); i++) {
        draw_knob(c, s, i);
    }
}

static void panel_update(void *opaque)
{
    Vp4rPanelState *s = opaque;
    DisplaySurface *radio, *surface;
    int width, height, first = 0, end = 0, lines;

    graphic_hw_update(s->radio);
    radio = qemu_console_surface(s->radio);
    width = MAX(surface_width(radio), RADIO_WIDTH);
    height = MAX(surface_height(radio), RADIO_HEIGHT);
    surface = qemu_console_surface(s->console);
    if (surface_width(surface) != width ||
        surface_height(surface) != height + PANEL_HEIGHT) {
        qemu_console_resize(s->console, width, height + PANEL_HEIGHT);
        surface = qemu_console_surface(s->console);
        s->redraw = true;
    }
    if (s->redraw || surface_width(radio) != s->radio_width ||
        surface_height(radio) != s->radio_height) {
        s->radio_width = surface_width(radio);
        s->radio_height = surface_height(radio);
        memset(surface_data(surface), 0, surface_stride(surface) * height);
        end = height;
    }
    /* the lines that are new: a window is slow to show, so not more than these */
    lines = surface_height(radio);
    for (int y = 0; y < lines; y++) {
        const uint8_t *from = (uint8_t *)surface_data(radio) +
                              y * surface_stride(radio);
        uint8_t *to = (uint8_t *)surface_data(surface) +
                      y * surface_stride(surface) +
                      (width - surface_width(radio)) / 2 * 4;

        if (memcmp(to, from, surface_width(radio) * 4)) {
            memcpy(to, from, surface_width(radio) * 4);
            first = end ? first : y;
            end = MAX(end, y + 1);
        }
    }
    if (s->redraw) {
        Canvas canvas = {
            .pixels = (uint32_t *)((uint8_t *)surface_data(surface) +
                                   height * surface_stride(surface)) +
                      (width - PANEL_WIDTH) / 2,
            .width = PANEL_WIDTH, .height = PANEL_HEIGHT,
            .stride = surface_stride(surface) / 4,
        };

        panel_draw(s, &canvas);
        s->redraw = false;
        first = 0;
        end = height + PANEL_HEIGHT;
    }
    if (first < end) {
        vp4r_show(s->console, first, end - first);
    }
}

static void panel_invalidate(void *opaque)
{
    VP4R_PANEL(opaque)->redraw = true;
}

static const GraphicHwOps panel_gfx_ops = {
    .gfx_update = panel_update,
    .invalidate = panel_invalidate,
};

/* ------------------------------------------------------------------------
 * The car
 */
/* Nothing changes in a stopped machine; panel_vm_state() asks for the rest */
static int panel_can_receive(void *opaque)
{
    Vp4rPanelState *s = opaque;

    return runstate_is_running() ? sizeof(s->in) : 0;
}

static void panel_receive(void *opaque, const uint8_t *buf, int size)
{
    Vp4rPanelState *s = opaque;

    for (int i = 0; i < size; i++) {
        s->in[0] = s->in[1];
        s->in[1] = s->in[2];
        s->in[2] = buf[i];
        if (s->in[0] == LAMPS_MAGIC && s->in[1] == (uint8_t)~s->in[2]) {
            s->lamps = s->in[1];
            s->redraw = true;
            memset(s->in, 0, sizeof(s->in));
        }
    }
}

static void panel_chr_event(void *opaque, QEMUChrEvent event)
{
    Vp4rPanelState *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        chr_queue_closed(&s->queue);
        memset(s->in, 0, sizeof(s->in));
    }
}

/*
 * A stopped machine gets no input, so a release may have been missed; and after
 * a snapshot there is no hand at all, but the old one is still on the button.
 */
static void panel_vm_state(void *opaque, bool running, RunState state)
{
    Vp4rPanelState *s = opaque;

    if (!running) {
        return;
    }
    s->down = false;
    if (s->grab == RADIO) {
        panel_touch(s, true);
        qemu_input_event_sync();
    } else if (s->held) {
        panel_hold(s, NONE);
    }
    s->grab = FREE;
    qemu_chr_fe_accept_input(&s->chr);
}

static void panel_reset(DeviceState *dev)
{
    Vp4rPanelState *s = VP4R_PANEL(dev);

    s->lamps = 0;
    s->held = NONE;
    s->grab = s->down ? NOTHING : FREE;     /* the hand has to let go first */
    s->wheel = 0;
    s->redraw = true;
    chr_queue_reset(&s->queue);
    panel_send(s, NONE, 0);
}

static int panel_post_load(void *opaque, int version_id)
{
    Vp4rPanelState *s = opaque;

    s->grab = FREE;
    s->redraw = true;
    return s->held < CONTROLS ? 0 : -EINVAL;
}

static const VMStateDescription panel_vmstate = {
    .name = TYPE_VP4R_PANEL,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = panel_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(lamps, Vp4rPanelState),
        VMSTATE_UINT8(held, Vp4rPanelState),
        VMSTATE_UINT8_ARRAY(angle, Vp4rPanelState, ARRAY_SIZE(knobs)),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * "size WIDTH HEIGHT\n" of the console's picture, and "NAME X Y\n" for each
 * control: where it is there
 */
static char *panel_get_controls(Object *obj, Error **errp)
{
    Vp4rPanelState *s = VP4R_PANEL(obj);
    GString *text = g_string_new(NULL);
    int left = (picture_width(s) - PANEL_WIDTH) / 2, top = radio_height(s);

    g_string_append_printf(text, "size %d %d\n", picture_width(s),
                           top + PANEL_HEIGHT);
    for (int i = 0; i < ARRAY_SIZE(buttons); i++) {
        g_string_append_printf(text, "%s %d %d\n", names[buttons[i].control],
                               left + (buttons[i].x0 + buttons[i].x1) / 2,
                               top + (buttons[i].y0 + buttons[i].y1) / 2);
    }
    for (int i = 0; i < ARRAY_SIZE(knobs); i++) {
        int x = left + knobs[i].x, y = top + knobs[i].y, half = knobs[i].cap / 2;

        g_string_append_printf(text, "%s %d %d\n", names[knobs[i].turn], x, y);
        g_string_append_printf(text, "%s %d %d\n", names[knobs[i].upper], x,
                               y - half);
        if (knobs[i].lower != knobs[i].upper) {
            g_string_append_printf(text, "%s %d %d\n", names[knobs[i].lower], x,
                                   y + half);
        }
    }
    return g_string_free(text, false);
}

static void panel_realize(DeviceState *dev, Error **errp)
{
    Vp4rPanelState *s = VP4R_PANEL(dev);
    QemuInputHandlerState *input;

    s->console = graphic_console_init(dev, 0, &panel_gfx_ops, s);
    qemu_console_resize(s->console, RADIO_WIDTH, RADIO_HEIGHT + PANEL_HEIGHT);
    s->redraw = true;
    input = qemu_input_handler_register(dev, &panel_input_handler);
    qemu_input_handler_bind(input, VP4R_PANEL_ID, 0, &error_abort);
    qemu_input_handler_activate(input);
    chr_queue_init(&s->queue, &s->chr, "panel", QUEUE_MAX);
    qemu_chr_fe_set_handlers(&s->chr, panel_can_receive, panel_receive,
                             panel_chr_event, NULL, s, NULL, true);
    qemu_add_vm_change_state_handler(panel_vm_state, s);
}

static const Property panel_properties[] = {
    DEFINE_PROP_CHR("chardev", Vp4rPanelState, chr),
};

static void panel_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = panel_realize;
    dc->vmsd = &panel_vmstate;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, panel_reset);
    device_class_set_props(dc, panel_properties);
    object_class_property_add_str(klass, "controls", panel_get_controls, NULL);
}

static const TypeInfo panel_info = {
    .name = TYPE_VP4R_PANEL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Vp4rPanelState),
    .class_init = panel_class_init,
};

static void panel_register_types(void)
{
    type_register_static(&panel_info);
}

type_init(panel_register_types)

void vp4r_panel_create(QemuConsole *radio, Chardev *car)
{
    DeviceState *dev = qdev_new(TYPE_VP4R_PANEL);

    VP4R_PANEL(dev)->radio = radio;
    if (car) {
        qdev_prop_set_chr(dev, "chardev", car);
    }
    qdev_set_id(dev, g_strdup(VP4R_PANEL_ID), &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
}
