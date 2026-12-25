/*
 * Layouts and formats, without Vulkan.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../texture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned failures;

#define CHECK(ok, ...) \
    ((ok) ? (void)0 : (failures++, printf("line %d: ", __LINE__), \
                       printf(__VA_ARGS__), (void)putchar('\n')))

static void message(void *opaque, SgxLogLevel level, const char *text)
{
    (void)opaque;
    (void)level;
    printf("  %s\n", text);
}

static const SgxHost host = { .log = message };
static uint64_t said[FRONT_MAX_SAID];
static Front front = { .host = &host, .said = said };

/* What a shader gets of texel 0 when a texture with these words is sampled,
 * 8 bits per channel */
static uint32_t sampled(uint32_t t0, uint32_t t1, uint32_t t3,
                        const void *memory)
{
    Texture t;
    TexturePlan p;
    uint8_t out[64] = { 0 };
    uint32_t result = 0;

    if (!front_texture(&front, (uint32_t[]) { t0, t1, 0x1000, t3 }, &t) ||
        !texture_plan(&front, &t, &p) || p.host_size > sizeof(out)) {
        CHECK(false, "texture %08x %08x %08x", t0, t1, t3);
        return 0;
    }
    texture_unpack(&t, &p, memory, out);
    for (int c = 0; c < 4; c++) {
        unsigned from = p.channel[c];

        result |= (from == CH_0 ? 0 : from == CH_1 ? 255u : out[from - CH_C0])
                  << (8 * c);
    }
    return result;
}

#define ONE_LEVEL           0x001e0000u
#define STRIDED             0xc0000000u

/* the word of a shader: R 0x11, G 0x22, B 0x33, A 0x44 */
#define RGBA                0x44332211u

static void test_channel_orders(void)
{
    /* what is in memory, lowest byte first */
    static const uint8_t bytes[4][4] = {
        { 0x11, 0x22, 0x33, 0x44 }, { 0x33, 0x22, 0x11, 0x44 },
        { 0x44, 0x33, 0x22, 0x11 }, { 0x44, 0x11, 0x22, 0x33 },
    };

    for (unsigned order = 0; order < 4; order++) {
        Target t = { .format = 0, .swizzle = order, .bytes = 4 };
        uint32_t word = RGBA;
        uint8_t out[4];

        target_pack_row(&t, &word, out, 1);
        CHECK(!memcmp(out, bytes[order], 4), "target order %u: %02x %02x %02x "
              "%02x", order, out[0], out[1], out[2], out[3]);
        /* a texture of the same order undoes it */
        word = sampled(ONE_LEVEL, 0x8c000000, 0x2000 | order << 28,
                       bytes[order]);
        CHECK(word == RGBA, "texture order %u: %08x", order, word);
        word = sampled(ONE_LEVEL, 0x8c000000, 0x2000 | (order + 4) << 28,
                       bytes[order]);
        CHECK(word == (RGBA | 0xff000000), "texture order %u: %08x",
              order + 4, word);
    }
}

/* 16-bit targets, and textures of the same format: only few bits are lost */
static void test_small_formats(void)
{
    static const struct { uint8_t target, texture, orders, bits[4]; } f[] = {
        { 3, 5, 2, { 5, 6, 5, 0 } }, { 4, 4, 4, { 5, 5, 5, 1 } },
        { 5, 2, 4, { 4, 4, 4, 4 } },
    };
    static const uint32_t colours[] = {
        RGBA, 0xff0000ff, 0xff00ff00, 0xffff0000, 0x00ffffff, 0xffffffff
    };

    for (unsigned i = 0; i < 3; i++) {
        for (unsigned order = 0; order < f[i].orders; order++) {
            for (unsigned c = 0; c < 6; c++) {
                Target t = { .format = f[i].target, .swizzle = order,
                             .bytes = 2 };
                uint8_t memory[4];
                uint32_t back;

                target_pack_row(&t, &colours[c], memory, 1);
                back = sampled(ONE_LEVEL, 0x80000000 | f[i].texture << 24,
                               0x2000 | order << 28, memory);
                for (int k = 0; k < 4; k++) {
                    int a = colours[c] >> (8 * k) & 255;
                    int b = back >> (8 * k) & 255;
                    int worst = f[i].bits[k] ?
                                128 / ((1 << f[i].bits[k]) - 1) + 1 : 0;

                    CHECK(!f[i].bits[k] ? b == 255 : abs(a - b) <= worst,
                          "format %u order %u: %08x becomes %08x",
                          f[i].target, order, colours[c], back);
                }
            }
        }
    }
    /* red alone, seen in the bits: 565 has blue lowest in order 1 */
    CHECK(sampled(ONE_LEVEL, 0x85000000, 0x10002000, "\x00\xf8\0\0") ==
          0xff0000ff, "565 red");
    CHECK(sampled(ONE_LEVEL, 0x85000000, 0x00002000, "\x1f\0\0\0") ==
          0xff0000ff, "565 red, other order");
    /* coverage: the value is in alpha only, or in all channels */
    CHECK(sampled(ONE_LEVEL, 0x80000000, 0x60002000, "\x80\0\0\0") ==
          0x80000000, "8 bits, order 6");
    CHECK(sampled(ONE_LEVEL, 0x80000000, 0x30002000, "\x80\0\0\0") ==
          0x80808080, "8 bits, order 3");
    CHECK(sampled(ONE_LEVEL, 0x87000000, 0x20002000, "\x10\x20\0\0") ==
          0x20101010, "two channels, order 2");
}

/* every texel has its own value; each layout must find it */
static void test_layouts(void)
{
    enum { W = 37, H = 45 };
    static const uint32_t layout[4] = { 0, 3, 4, 6 };

    for (unsigned i = 0; i < 4; i++) {
        /* a row of 40 texels: 40 words - 1 in the stride's bits */
        uint32_t t0 = layout[i] == 6 ? (39 & 7) << 9 | 39 >> 3 << 17 :
                                       ONE_LEVEL;
        Texture t;
        TexturePlan p;
        uint32_t *memory, *out;
        bool ok = true;

        front_texture(&front, (uint32_t[]) {
            t0, layout[i] << 29 | 12 << 24 | (W - 1) << 12 | (H - 1), 0x1000,
            0x2000
        }, &t);
        if (!texture_plan(&front, &t, &p)) {
            CHECK(false, "layout %u", layout[i]);
            continue;
        }
        memory = calloc(1, p.guest_size);
        out = calloc(1, p.host_size);
        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++) {
                size_t at = layout[i] == 0 ? texture_twiddle(x, y, 64, 64) :
                            layout[i] == 4 ? texture_tile(x, y, 64) :
                            y * 40 + x;

                if (at * 4 + 4 > p.guest_size || memory[at]) {
                    CHECK(false, "layout %u: %u,%u", layout[i], x, y);
                    break;
                }
                memory[at] = y << 16 | x | 0x80000000;
            }
        }
        texture_unpack(&t, &p, (uint8_t *)memory, (uint8_t *)out);
        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++) {
                ok &= out[y * W + x] == (y << 16 | x | 0x80000000);
            }
        }
        CHECK(ok, "layout %u", layout[i]);
        free(memory);
        free(out);
    }
    CHECK(texture_twiddle(1, 0, 8, 8) == 2 && texture_twiddle(0, 1, 8, 8) == 1
          && texture_twiddle(5, 1, 8, 2) == 2 * 4 + 2 + 1, "twiddled order");
}

static void test_mipmaps(void)
{
    Texture t;
    TexturePlan p;

    /* 8 x 4, twiddled, bytes: 32 + 8 + 2 + 1 */
    front_texture(&front, (uint32_t[]) { 3 << 17, 0x00007003, 0x1000,
                                         0x2000 }, &t);
    CHECK(texture_plan(&front, &t, &p) && p.levels == 4 &&
          p.level[1].guest == 32 && p.level[2].guest == 40 &&
          p.level[3].guest == 42 && p.guest_size == 43 &&
          p.level[2].width == 2 && p.level[2].height == 1, "mipmaps");
}

/* Texels as in the texture: only unsigned channels of up to 8 bits */
static void test_in_bytes(void)
{
    /* U8, U4444, U1555, U565, U8U8 and U8888 */
    const uint32_t yes = 1 << 0 | 1 << 2 | 1 << 4 | 1 << 5 | 1 << 7 | 1 << 12;

    for (uint32_t f = 0; f < 32; f++) {
        CHECK(texture_in_bytes((uint32_t[4]) { ONE_LEVEL, f << 24 }) ==
              (yes >> f & 1), "format %u in bytes", f);
    }
    CHECK(texture_in_bytes((uint32_t[4]) { 1u << 31, 3 << 24 }), "compressed");
}

static void decode(uint32_t format, unsigned size, const uint8_t *memory,
                   uint8_t *out)
{
    Texture t;
    TexturePlan p;

    front_texture(&front, (uint32_t[]) {
        ONE_LEVEL | 0x80000000, format << 24 | (size - 1) << 12 | (size - 1),
        0x1000, 0x2000
    }, &t);
    if (texture_plan(&front, &t, &p) && p.host_size == size * size * 4) {
        texture_unpack(&t, &p, memory, out);
    } else {
        CHECK(false, "compressed format %u", format);
    }
}

static void test_compressed(void)
{
    uint8_t out[8 * 8 * 4], memory[4 * 8];
    /* individual colours 0x8, 0x4, 0x2 and 0x1, 0x2, 0x3; table 0 for both;
     * texel (0, 0): index 1 (+8), texel (3, 3): index 3 (-8) */
    static const uint8_t etc1[8] = {
        0x81, 0x42, 0x23, 0x00, 0x80, 0x00, 0x80, 0x01
    };
    /* the difference is -1: 16, 8, 4 and 15, 7, 3 of 31 */
    static const uint8_t difference[8] = {
        0x87, 0x47, 0x27, 0x03, 0, 0, 0, 0
    };

    decode(4, 4, etc1, out);
    CHECK(out[0] == 136 + 8 && out[1] == 68 + 8 && out[2] == 34 + 8 &&
          out[3] == 255, "ETC1: %u %u %u", out[0], out[1], out[2]);
    CHECK(out[60] == 17 - 8 && out[61] == 34 - 8 && out[62] == 51 - 8,
          "ETC1, other half: %u %u %u", out[60], out[61], out[62]);
    CHECK(out[4] == 136 + 2, "ETC1, index 0: %u", out[4]);
    decode(4, 4, difference, out);
    CHECK(out[0] == 132 + 2 && out[48] == 123 + 2, "ETC1, difference: %u %u",
          out[0], out[48]);

    /* PVRTC, 4 bits: all blocks alike, opaque A (31, 0, 0), B (0, 0, 31),
     * modulation 0, 3/8, 5/8, 1 in the first texels */
    for (int i = 0; i < 4; i++) {
        static const uint8_t block[8] = {
            0xe4, 0, 0, 0, 0x00, 0xfc, 0x1f, 0x80
        };

        memcpy(memory + i * 8, block, 8);
    }
    decode(1, 8, memory, out);
    CHECK(out[0] == 255 && out[2] == 0 && out[3] == 255 &&
          out[4] == 255 * 5 / 8 && out[6] == 255 * 3 / 8 &&
          out[8] == 255 * 3 / 8 && out[10] == 255 * 5 / 8 && out[12] == 0 &&
          out[14] == 255, "PVRTC: %u,%u %u,%u %u,%u %u,%u", out[0], out[2],
          out[4], out[6], out[8], out[10], out[12], out[14]);

    /*
     * 2 bits, the same colours, every other texel with a value of its own. The
     * first texel has only bit 1; bit 0 is clear: averages of four neighbours,
     * and texel (4, 2) keeps both of its bits, 21:20. (1, 0) has the neighbours
     * (0, 0) and (2, 0), 1 and 0, and above and below it (1, 3) and (1, 1),
     * both 0.
     */
    for (int i = 0; i < 4; i++) {
        static const uint8_t block[8] = {
            0x02, 0, 0x10, 0, 0x01, 0xfc, 0x1f, 0x80
        };

        memcpy(memory + i * 8, block, 8);
    }
    decode(0, 8, memory, out);
    CHECK(out[0] == 0 && out[2] == 255, "PVRTC 2 bits, first texel: %u,%u",
          out[0], out[2]);
    CHECK(out[4] == 255 * 6 / 8 && out[6] == 255 * 2 / 8,
          "PVRTC 2 bits, average: %u,%u", out[4], out[6]);
    CHECK(out[8] == 255 && out[10] == 0, "PVRTC 2 bits, texel 2: %u,%u",
          out[8], out[10]);
    CHECK(out[(2 * 8 + 4) * 4] == 255 * 5 / 8 &&
          out[(2 * 8 + 4) * 4 + 2] == 255 * 3 / 8,
          "PVRTC 2 bits, middle texel: %u,%u", out[(2 * 8 + 4) * 4],
          out[(2 * 8 + 4) * 4 + 2]);
}

/* What is written comes back, as far as the format has room for it. */
static void test_targets(void)
{
    static const struct { unsigned format, bytes; uint32_t lost; } formats[] = {
        { 0, 4, 0 }, { 3, 2, 0x00070307 }, { 4, 2, 0x7f070707 },
        { 5, 2, 0x0f0f0f0f }, { 8, 1, 0xffffff00 },
    };

    for (int f = 0; f < 5; f++) {
        for (unsigned order = 0; order < (formats[f].format == 3 ? 2 : 4);
             order++) {
            Target t = { .format = formats[f].format, .bytes = formats[f].bytes,
                         .swizzle = order };

            for (uint32_t v = 0; v < 256; v += 5) {
                uint32_t word = v * 0x01000000 | (255 - v) << 16 | v << 8 |
                                (v ^ 0x55), back, twice;
                uint8_t raw[4], again[4] = { 0 };

                target_pack_row(&t, &word, raw, 1);
                target_unpack_row(&t, raw, &back, 1);
                target_pack_row(&t, &back, again, 1);
                target_unpack_row(&t, again, &twice, 1);
                CHECK(!memcmp(raw, again, t.bytes) && back == twice &&
                      (formats[f].format || back == word),
                      "format %u, order %u: %08x became %08x", t.format, order,
                      word, back);
                for (int c = 0; c < 4 && formats[f].format != 8; c++) {
                    int most = (formats[f].lost >> (8 * c) & 255) + 1;
                    int a = word >> (8 * c) & 255, b = back >> (8 * c) & 255;

                    /* the alpha of 565 is 1 */
                    CHECK((formats[f].format == 3 && c == 3) ||
                          abs(a - b) <= (order & 2 ? 128 : most),
                          "format %u, order %u: %08x became %08x", t.format,
                          order, word, back);
                }
            }
        }
    }
}

/* Y and pairs of U and V, with the factors that the driver uses for BT.601 */
static void test_yuv(void)
{
    static const uint32_t bt601[SGX_YUV_WORDS] = {
        0x02540254, 0x00000254, 0x04090f37, 0x0e600331, 0x1e420000, 0x1dd6010f,
    };
    static const struct { uint8_t y, u, v; uint32_t rgb; } colours[] = {
        { 16, 128, 128, 0xff000000 }, { 235, 128, 128, 0xffffffff },
        { 81, 90, 240, 0xff0000fe }, { 145, 54, 34, 0xff00ff00 },
        { 41, 240, 110, 0xffff0000 },
    };
    uint8_t memory[8 * 2 + 8];
    uint32_t t0 = 0x80000000 | ONE_LEVEL, t1 = 0x70001001;      /* 2 x 2 */
    Texture t;

    CHECK(!front_texture(&front, (uint32_t[]) { t0, t1, 0x1000, 0x2000 }, &t),
          "YUV without a conversion");
    front.yuv = bt601;
    for (unsigned i = 0; i < 5; i++) {
        for (unsigned order = 0; order < 2; order++) {
            uint32_t v;

            memset(memory, 0, sizeof(memory));
            memory[0] = colours[i].y;
            memory[16 + !order] = colours[i].u;
            memory[16 + order] = colours[i].v;
            v = sampled(t0, t1, 0x2000 | order << 28, memory);
            for (int c = 0; c < 32; c += 8) {
                int off = (int)(v >> c & 255) - (int)(colours[i].rgb >> c & 255);

                CHECK(off >= -2 && off <= 2, "colour %u, order %u: %08x", i,
                      order, v);
            }
        }
    }
    CHECK(!front_texture(&front, (uint32_t[]) { t0, 0x10001001, 0x1000, 0 }, &t),
          "twiddled YUV");
    front.yuv = NULL;
}

int main(void)
{
    test_yuv();
    test_channel_orders();
    test_small_formats();
    test_layouts();
    test_mipmaps();
    test_in_bytes();
    test_compressed();
    test_targets();
    printf("textures: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
