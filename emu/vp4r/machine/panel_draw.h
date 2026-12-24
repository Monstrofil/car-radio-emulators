/*
 * Shapes and letters with smooth edges, for the pictures that a device draws
 * itself (the front panel).
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_PANEL_DRAW_H
#define HW_ARM_PANEL_DRAW_H

/* 0xrrggbb pixels, `stride` of them from one row to the next */
typedef struct Canvas {
    uint32_t *pixels;
    int width, height, stride;
} Canvas;

/* Filled, the colour goes from `top` to `bottom` */
void draw_disc(const Canvas *c, float x, float y, float radius,
               uint32_t top, uint32_t bottom);
void draw_box(const Canvas *c, float x0, float y0, float x1, float y1,
              float radius, uint32_t top, uint32_t bottom);
void draw_line(const Canvas *c, float x0, float y0, float x1, float y1,
               float width, uint32_t colour);
/*
 * Lines through points in a string: a digit or a letter from '0' on for x and
 * one from 'a' on for y, a space lifts the pen. (x, y) is where "0a" goes, and
 * `scale` pixels are one unit.
 */
void draw_strokes(const Canvas *c, const char *points, float x, float y,
                  float scale, float width, uint32_t colour);
/* Capital letters and '/', centred at x; `size` is their height */
void draw_text(const Canvas *c, const char *text, float x, float y, float size,
               uint32_t colour);
/* From angle a0 to a1, in radians clockwise from the right */
void draw_arc(const Canvas *c, float x, float y, float radius, float a0,
              float a1, float width, uint32_t colour);

#endif
