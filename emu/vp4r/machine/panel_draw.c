/*
 * Shapes and letters with smooth edges, see panel_draw.h. A pixel is covered as
 * far as its centre lies inside of the shape's edge.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "panel_draw.h"

/* Strokes on a grid of 8 x 12 units, for draw_strokes() */
#define LETTER_HEIGHT   12
#define LETTER_ADVANCE  11
static const char *const letters[128] = {
    ['/'] = "1m7a",
    ['A'] = "0m4a8m 1i7i",
    ['B'] = "0a0m5m7k7h5g0g 5g7e7c5a0a",
    ['C'] = "8c6a2a0c0k2m6m8k",
    ['D'] = "0a0m5m8j8d5a0a",
    ['E'] = "7a0a0m7m 0g5g",
    ['F'] = "7a0a0m 0g5g",
    ['L'] = "0a0m7m",
    ['M'] = "0m0a4h8a8m",
    ['N'] = "0m0a8m8a",
    ['O'] = "2a0c0k2m6m8k8c6a2a",
    ['R'] = "0m0a5a7c7e5g0g 4g7m",
    ['S'] = "8b6a2a0c0e2g6g8i8k6m2m0l",
    ['T'] = "0a8a 4a4m",
    ['U'] = "0a0k2m6m8k8a",
    ['V'] = "0a4m8a",
    ['W'] = "0a2m4d6m8a",
};

static uint32_t mix(uint32_t from, uint32_t to, float part)
{
    uint32_t result = 0;

    part = MIN(MAX(part, 0), 1);
    for (int shift = 0; shift < 24; shift += 8) {
        float a = from >> shift & 0xff, b = to >> shift & 0xff;

        result |= (uint32_t)(a + (b - a) * part + 0.5f) << shift;
    }
    return result;
}

/* `outside`: how far the pixel's centre is outside of the edge */
static void put(const Canvas *c, int x, int y, uint32_t colour, float outside)
{
    uint32_t *pixel = c->pixels + y * c->stride + x;

    if (outside < 0.5f) {
        *pixel = mix(*pixel, colour, 0.5f - outside);
    }
}

#define FOR_PIXELS(c, x, y, x0, y0, x1, y1)                                   \
    for (int y = MAX(0, (int)floorf(y0) - 1);                                 \
         y < MIN((c)->height, (int)ceilf(y1) + 1); y++)                       \
        for (int x = MAX(0, (int)floorf(x0) - 1);                             \
             x < MIN((c)->width, (int)ceilf(x1) + 1); x++)

void draw_disc(const Canvas *c, float cx, float cy, float radius,
               uint32_t top, uint32_t bottom)
{
    FOR_PIXELS(c, x, y, cx - radius, cy - radius, cx + radius, cy + radius) {
        float dx = x + 0.5f - cx, dy = y + 0.5f - cy;

        put(c, x, y, mix(top, bottom, (dy / radius + 1) / 2),
            hypotf(dx, dy) - radius);
    }
}

void draw_box(const Canvas *c, float x0, float y0, float x1, float y1,
              float radius, uint32_t top, uint32_t bottom)
{
    FOR_PIXELS(c, x, y, x0, y0, x1, y1) {
        float px = x + 0.5f, py = y + 0.5f;
        float dx = MAX(x0 + radius - px, px - (x1 - radius));
        float dy = MAX(y0 + radius - py, py - (y1 - radius));

        put(c, x, y, mix(top, bottom, (py - y0) / (y1 - y0)),
            hypotf(MAX(dx, 0), MAX(dy, 0)) + MIN(MAX(dx, dy), 0) - radius);
    }
}

void draw_line(const Canvas *c, float x0, float y0, float x1, float y1,
               float width, uint32_t colour)
{
    float r = width / 2, lx = x1 - x0, ly = y1 - y0;
    float square = lx * lx + ly * ly;

    FOR_PIXELS(c, x, y, MIN(x0, x1) - r, MIN(y0, y1) - r, MAX(x0, x1) + r,
               MAX(y0, y1) + r) {
        float px = x + 0.5f - x0, py = y + 0.5f - y0;
        float at = square > 0 ? (px * lx + py * ly) / square : 0;

        at = MIN(MAX(at, 0), 1);
        put(c, x, y, colour, hypotf(px - at * lx, py - at * ly) - r);
    }
}

void draw_strokes(const Canvas *c, const char *points, float x, float y,
                  float scale, float width, uint32_t colour)
{
    float from_x = 0, from_y = 0;
    bool down = false;

    while (*points) {
        float to_x, to_y;

        if (*points == ' ') {
            down = false;
            points++;
            continue;
        }
        to_x = x + (*points > '9' ? *points - 'A' + 10 : *points - '0') * scale;
        to_y = y + (points[1] - 'a') * scale;
        if (down) {
            draw_line(c, from_x, from_y, to_x, to_y, width, colour);
        }
        from_x = to_x;
        from_y = to_y;
        down = true;
        points += 2;
    }
}

void draw_text(const Canvas *c, const char *text, float x, float y, float size,
               uint32_t colour)
{
    float scale = size / LETTER_HEIGHT;

    x -= (strlen(text) * LETTER_ADVANCE - (LETTER_ADVANCE - 8)) * scale / 2;
    for (; *text; text++, x += LETTER_ADVANCE * scale) {
        const char *points = letters[*text & 0x7f];

        if (points) {
            draw_strokes(c, points, x, y - size / 2, scale,
                         MAX(size / 7, 1.3f), colour);
        }
    }
}

void draw_arc(const Canvas *c, float x, float y, float radius, float a0,
              float a1, float width, uint32_t colour)
{
    int steps = MAX(2, (int)(fabsf(a1 - a0) * 6));

    for (int i = 0; i < steps; i++) {
        float from = a0 + (a1 - a0) * i / steps;
        float to = a0 + (a1 - a0) * (i + 1) / steps;

        draw_line(c, x + radius * cosf(from), y + radius * sinf(from),
                  x + radius * cosf(to), y + radius * sinf(to), width, colour);
    }
}
