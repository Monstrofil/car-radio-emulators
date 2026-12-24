/*
 * The instructions of the SGX530 that the library knows: programs made up here,
 * against what they are to compute. Needs no GPU.
 *
 *   usse-sgx530
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "assemble.h"

static unsigned wrong;
static uint64_t code[8], seed = 1;
static unsigned length;

static void check(bool good, const char *what, const char *more)
{
    if (!good) {
        printf("WRONG: %s: %s\n", what, more);
        wrong++;
    }
}

static uint32_t rnd(void)       /* splitmix64 */
{
    uint64_t z = seed += 0x9e3779b97f4a7c15;

    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9;
    z = (z ^ z >> 27) * 0x94d049bb133111eb;
    return (z ^ z >> 31) >> 32;
}

static bool read_code(void *opaque, uint32_t address, uint32_t *word)
{
    (void)opaque;
    if (address >= length * 8) {
        return false;
    }
    *word = code[address / 8] >> (address / 4 % 2 * 32);
    return true;
}

/* the texel is made of the place and the first word of the state */
static bool sample(Cpu *cpu, int state, const float at[2], int lod,
                   const float level[4], float texel[4])
{
    (void)level;
    check(state == 0 && lod == 0, "SMP", "state or level");
    texel[0] = at[0];
    texel[1] = at[1];
    texel[2] = (cpu->sa[0] & 0xff) / 255.0f;
    texel[3] = 1;
    return true;
}

static bool run(const char *what, const uint32_t pa[2], const uint32_t sa[2],
                uint32_t *out)
{
    uint32_t p[2] = { pa[0], pa[1] }, s[2] = { sa[0], sa[1] };
    static Cpu cpu;
    Program program;
    UsseError e;
    bool ok;

    memset(&cpu, 0, sizeof(cpu));
    memset(cpu.o, 0xee, sizeof(cpu.o));
    cpu.pa = p;
    cpu.pa_words = 2;
    cpu.sa = s;
    cpu.sa_words = 2;
    cpu.sample = sample;
    ok = usse_load_core(USSE_SGX530, 0, 0, read_code, NULL, &program, &e);
    if (ok) {
        ok = usse_run(&program, &cpu, &e);
        usse_unload(&program);
    }
    check(ok, what, e.reason);
    check(!ok || cpu.o[1] == 0xeeeeeeee, what, "ran twice");
    *out = cpu.o[0];
    return ok;
}

#define PROGRAM(...) do { \
    const char *const t_[][2] = { __VA_ARGS__ }; \
    length = sizeof(t_) / sizeof(*t_); \
    for (unsigned i_ = 0; i_ < length; i_++) { \
        code[i_] = assemble(t_[i_][0], t_[i_][1]); \
    } \
} while (0)

static uint32_t byte(uint32_t v, int c)
{
    return v >> (8 * c) & 255;
}

/* a * f + b * g, both factors 0 to 255, for each byte */
static uint32_t mix(uint32_t a, const uint32_t f[4], uint32_t b,
                    const uint32_t g[4])
{
    uint32_t r = 0;

    for (int c = 0; c < 4; c++) {
        uint32_t v = (byte(a, c) * f[c] + byte(b, c) * g[c] + 127) / 255;

        r |= (v > 255 ? 255 : v) << (8 * c);
    }
    return r;
}

static void test_results(void)
{
    static const uint32_t one[4] = { 255, 255, 255, 255 };

    for (int n = 0; n < 2000; n++) {
        uint32_t pa[2] = { rnd(), rnd() }, sa[2] = { rnd(), rnd() }, o;
        uint32_t a, f[4], g[4], first;

        if (n % 4 == 0) {
            pa[n / 4 % 2] = sa[0] ^ (rnd() & ~sa[1]);   /* the key is met */
        }
        a = byte(pa[0], 3);

        /* registers of bits: pa are bank 2, sa bank 3, o bank 1 */
        PROGRAM({ "VBW", "o2 a1 k1 f2 g3 q1" }, { "VBW", "o3 a1 e1 k1 f1 g2 q1" });
        if (run("and, xor", pa, sa, &o)) {
            check(o == ((pa[0] & sa[1]) ^ pa[1]), "and, xor", "result");
        }
        PROGRAM({ "VBW", "o2 b1 a1 e1 k1 f3 g2 i1 q1" });
        if (run("or, inverted", pa, sa, &o)) {
            check(o == (sa[0] | ~pa[1]), "or, inverted", "result");
        }

        PROGRAM({ "MOVC", "e1 x1 f1 g2 j2 o1" });
        if (run("move", pa, sa, &o)) {
            check(o == pa[1], "move", "result");
        }
        PROGRAM({ "VBW", "o3 a1 k0 j3 f2 g3" }, { "VBW", "o2 a1 k0 j3 f0 m3 g3 q1" },
                { "MOVC", "e1 t3 f1 k0 q3 g2 o1 j2 v0" });
        if (run("key", pa, sa, &o)) {
            check(o == ((pa[0] ^ sa[0]) & sa[1] ? pa[0] : pa[1]), "key",
                  "result");
        }

        /* pa0 over pa1: s1 * (1 - 0) + s2 * (1 - s1.w) */
        PROGRAM({ "SOP2M", "w15 e1 m1 f3 l0 o1 t1 k2 g2 h0 i1" });
        for (int c = 0; c < 4; c++) {
            f[c] = 255 - a;
        }
        if (run("SOP2M", pa, sa, &o)) {
            check(o == mix(pa[0], one, pa[1], f), "SOP2M", "result");
        }
        /* alpha operation 2, as described in decode_sop3 */
        PROGRAM({ "SOP3", "l1 g2 i4 k1 t2 j2 q3 w1" },
                { "SOP2M", "w15 e1 m1 f3 l0 o1 t1 k2 g2 h0 i1" });
        for (int c = 0; c < 4; c++) {
            g[c] = byte(sa[0], c);
        }
        first = mix(pa[0], g, 0, one);
        for (int c = 0; c < 4; c++) {
            f[c] = 255 - byte(first, 3);
        }
        if (run("SOP3", pa, sa, &o)) {
            check(o == mix(first, one, pa[1], f), "SOP3", "result");
        }

        /* a byte as a coordinate: r0 = byte / 255, r1 = 0 */
        PROGRAM({ "VBW", "o3 a1 k0 j1 f0 m1 g0 q1" },
                { "VPCK", "a1 f0 t6 m15 b0 k2 l2 h1" },
                { "SMP", "a1 d1 k0 i3 j2 e1" }, { "WDF", "" },
                { "MOVC", "e1 x1 f1 g0 j2" });
        if (run("SMP", pa, sa, &o)) {
            check(o == ((pa[0] & 255) | (sa[0] & 255) << 16 | 0xff000000), "SMP",
                  "result");
        }
    }
}

/* What is not known must not pass as what the SGX544 has there */
static void test_refused(void)
{
    static const char *const no[][2] = {
        { "VBW", "o2 a0 e1 k1 f2 g2 q1" }, { "VBW", "o2 a3 e1 k1 f2 g2 q1" },
        { "VBW", "o2 r1 a1 e1 k1 f2 g2 q1" }, { "MOVC", "e1 t1 f1 g2" },
        { "MOVC", "e1 t2 f1 g2" }, { "SOP3", "l2 g2 i4 k1 t2 j2 q3 w1" },
        { "SOP3", "l1 g3 i4 k1 t2 j2 q3 w1" }, { "SOP3", "l1 g2 i4 m1 k1 t2 j2 q3" },
        { "SMP", "a1 d1 k0 i3 j2 e1 o1" }, { "SMP", "a1 d1 l1 k0 i3 j2 e1" },
        { "VPCK", "a1 f0 t5 m15 b0 k2 l2 h1" }, { "VPCK", "a1 f0 t6 m3 k2 l2 h1" },
    };
    char reason[160], text[512];
    Insn in;

    for (unsigned n = 0; n < sizeof(no) / sizeof(*no); n++) {
        bool ok = usse_decode_core(USSE_SGX530, 0, assemble(no[n][0], no[n][1]),
                                   &in, reason);

        check(!ok, no[n][0], no[n][1]);
    }
    for (unsigned n = 0; n < 400000; n++) {
        uint64_t v = (uint64_t)rnd() << 32 | rnd();
        unsigned opcode = n % 32;
        bool ok;

        v = (v & ~(UINT64_C(31) << 59)) | (uint64_t)opcode << 59;
        if (n % 2) {                    /* more that is accepted */
            v &= ~UINT64_C(0x0f6ff00000000000);
            v |= UINT64_C(0x0000100000000000);
        }
        ok = usse_decode_core(USSE_SGX530, 0, v, &in, reason);
        if (ok) {
            usse_disassemble(&in, text, sizeof(text));
            usse_supported(&in, reason);
        }
        check(!ok || opcode == 5 || opcode >= 8, "opcode", "a vector of floats");
        check(!usse_decode(0, v, &in, reason) || in.format < FMT_COUNT,
              "MOVC", "accepted for the SGX544");
        if (wrong > 20) {
            break;
        }
    }
}

int main(void)
{
    test_results();
    test_refused();
    printf(wrong ? "%u wrong\n" : "the SGX530's instructions: good\n", wrong);
    return wrong != 0;
}
