/*
 * A PNG file, the smallest writer that works.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "png.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static bool chunk(FILE *f, const char *type, const uint8_t *data, size_t size)
{
    uint8_t head[8], tail[4];

    put32(head, size);
    memcpy(head + 4, type, 4);
    put32(tail, crc32(crc32(0, head + 4, 4), data, size));
    return fwrite(head, 1, 8, f) == 8 && fwrite(data, 1, size, f) == size &&
           fwrite(tail, 1, 4, f) == 4;
}

bool png_write(const char *path, const uint8_t *pixels, unsigned width,
               unsigned height, bool alpha)
{
    unsigned bytes = alpha ? 4 : 3;
    size_t row = (size_t)width * bytes + 1;
    uLongf size = compressBound(row * height);
    uint8_t *raw = malloc(row * height), *packed = malloc(size), head[13];
    FILE *f = fopen(path, "wb");
    bool ok = raw && packed && f;

    for (unsigned y = 0; ok && y < height; y++) {
        uint8_t *out = raw + y * row;

        *out++ = 0;
        for (unsigned x = 0; x < width; x++) {
            memcpy(out + x * bytes, pixels + ((size_t)y * width + x) * 4,
                   bytes);
        }
    }
    put32(head, width);
    put32(head + 4, height);
    memcpy(head + 8, (uint8_t[]) { 8, alpha ? 6 : 2, 0, 0, 0 }, 5);
    ok = ok && compress2(packed, &size, raw, row * height, 1) == Z_OK &&
         fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) == 8 &&
         chunk(f, "IHDR", head, 13) && chunk(f, "IDAT", packed, size) &&
         chunk(f, "IEND", packed, 0);
    if (f) {
        ok &= fclose(f) == 0;
    }
    free(raw);
    free(packed);
    return ok;
}
