/*
 * Conversions of numbers. The translator emits the same steps, so that every
 * GPU gives the same bits; what the SGX544 does in the cases marked "assumed"
 * has not been measured.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_NUMERIC_H
#define USSE_NUMERIC_H

#include <math.h>
#include <stdint.h>
#include <string.h>

static inline float f32_from_bits(uint32_t bits)
{
    float f;

    memcpy(&f, &bits, 4);
    return f;
}

static inline uint32_t bits_from_f32(float f)
{
    uint32_t bits;

    memcpy(&bits, &f, 4);
    return bits;
}

static inline float f32_from_f16(uint32_t h)
{
    uint32_t rest = h & 0x7fff, sign = (h & 0x8000) << 16, bits;

    if (rest < 0x400) {
        bits = bits_from_f32(rest * 0x1p-24f);
    } else {
        bits = (rest << 13) + (rest < 0x7c00 ? 112u << 23 : 224u << 23);
    }
    return f32_from_bits(bits | sign);
}

/* To the nearest, ties to even; too large gives infinity (assumed) */
static inline uint32_t f16_from_f32(float f)
{
    uint32_t bits = bits_from_f32(f), rest = bits & 0x7fffffff;
    uint32_t sign = bits >> 16 & 0x8000, h, tail;

    if (rest > 0x7f800000) {
        h = 0x7e00;
    } else if (rest >= 0x477ff000) {
        h = 0x7c00;
    } else if (rest < 0x38800000) {
        h = (uint32_t)nearbyintf(f32_from_bits(rest) * 0x1p24f);
    } else {
        h = (rest - 0x38000000) >> 13;
        tail = rest & 0x1fff;
        h += tail > 0x1000 || (tail == 0x1000 && (h & 1));
    }
    return h | sign;
}

/* "one" is what 1.0 is as an integer: scaled to it, to the nearest */
static inline int32_t scaled_from_f32(float f, float low, float high, float one)
{
    f = f > low ? f : low;      /* also what is not a number */
    f = f < high ? f : high;
    f = f * one;
    f = f + 0.5f;
    return (int32_t)floorf(f);
}

static inline float f32_from_scaled(int32_t n, float low, float reciprocal)
{
    float f = (float)n * reciprocal;

    return f > low ? f : low;
}

/* a sum of products of 8-bit fractions, back to a fraction */
static inline int32_t divide_255(int32_t n)
{
    return n < 0 ? -((-n + 127) / 255) : (n + 127) / 255;
}

#endif
