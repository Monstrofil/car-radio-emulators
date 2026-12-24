/*
 * Compare the translator with the interpreter: random instructions of every
 * format, each on random registers, the whole register state afterwards.
 *
 * Then a few programs with branches, phases, register increments, ...
 *
 *   usse-random [-s SEED] [-n CASES] [-f FORMAT] [-o DIRECTORY]
 *
 * -o keeps the modules, for spirv-val. The device is the first one that Vulkan
 * finds: choose with VK_ICD_FILENAMES.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "../numeric.h"
#include "assemble.h"
#include "vk.h"

#define STATES      256
#define SA_WORDS    USSE_MAX_SECONDARY
#define BASE        0x1000u
#define LENGTH      12      /* instructions of a program */

static uint64_t seed = 1;

static uint32_t rnd(void)       /* splitmix64 */
{
    uint64_t z = seed += 0x9e3779b97f4a7c15;

    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9;
    z = (z ^ z >> 27) * 0x94d049bb133111eb;
    return (z ^ z >> 31) >> 32;
}

static float moderate(void)
{
    float f = ldexpf(1 + (rnd() >> 9) * 0x1p-23f, (int)(rnd() % 16) - 8);

    switch (rnd() % 16) {
    case 0:
        return 0;
    case 1:
        return (float)(rnd() % 9) - 4;
    }
    return rnd() & 1 ? -f : f;
}

/* A register of the kind that the instruction reads */
static uint32_t value(Type t)
{
    switch (t) {
    case T_F32:
        return bits_from_f32(moderate());
    case T_F16:
        return f16_from_f32(moderate()) | f16_from_f32(moderate()) << 16;
    default:
        return rnd() % 8 ? rnd() : rnd() & 0x00ff00ff;
    }
}

static uint64_t code[LENGTH];

static bool read_code(void *opaque, uint32_t address, uint32_t *word)
{
    unsigned n = (address - BASE) / 4;

    (void)opaque;
    if (address < BASE || n >= LENGTH * 2) {
        return false;
    }
    *word = code[n / 2] >> (n % 2 * 32);
    return true;
}

/* The bits of a format, its fields filled at random; some are kept simple so
 * that more of the results can be decoded */
static uint64_t random_code(Format f)
{
    const char *bits = usse_format_bits[f];
    uint64_t v = 0;

    for (int i = 0; i < 64; i++) {
        v = v << 1 | (bits[i] == '1' ||
                      (bits[i] != '0' && bits[i] != '-' && (rnd() & 1)));
        if (f == FMT_SMP && strchr("dbamgfci", bits[i])) {
            v &= ~UINT64_C(1);          /* too few of all are done */
        }
    }
    static const char *const samples[4] = { "d1 f2 i3", "d1 f3 i3 g1", "d1 i3",
                                            "d1 i3 g1" };

    return f == FMT_SMP ? v | assemble("SMP", samples[rnd() % 4]) : v;
}

static bool approximate(const Insn *in)
{
    for (unsigned n = 0; n < in->parts; n++) {
        if (in->part[n].op >= OP_RCP && in->part[n].op <= OP_EXP) {
            return true;
        }
    }
    return false;
}

/* needs the neighbouring pixels: neither side can do it here */
static bool derivative(const Insn *in)
{
    for (unsigned n = 0; n < in->parts; n++) {
        if (in->part[n].op == OP_DSX || in->part[n].op == OP_DSY) {
            return true;
        }
    }
    return false;
}

/* The constants from 56 on are not numbers: their sign is anybody's guess */
static bool no_number(const Insn *in)
{
    for (int s = 0; s < 3; s++) {
        const Operand *o = &in->part[0].src[s];

        if (o->bank == USSE_CONSTANT && o->num >= 56 &&
            (o->type == T_F32 || o->type == T_F16)) {
            return true;
        }
    }
    return false;
}

static bool close_to(uint32_t a, uint32_t b, Type t)
{
    if (t == T_F16) {
        return close_to(bits_from_f32(f32_from_f16(a & 0xffff)),
                        bits_from_f32(f32_from_f16(b & 0xffff)), T_BAD) &&
               close_to(bits_from_f32(f32_from_f16(a >> 16)),
                        bits_from_f32(f32_from_f16(b >> 16)), T_BAD);
    }
    float x = f32_from_bits(a), y = f32_from_bits(b);
    float limit = t == T_BAD ? 0x1p-9f : 0x1p-20f;

    /* what is absolute in the precision of the logarithm */
    return (isnan(x) && isnan(y)) || x == y ||
           fabsf(x - y) <= limit * fmaxf(fabsf(x), 0.5f);
}

/*
 * Vulkan leaves the sign of a zero, and the bits of what is not a number, to
 * the implementation.
 */
static bool same_float(float x, float y, uint32_t a, uint32_t b)
{
    return a == b || (x == 0 && y == 0) || (isnan(x) && isnan(y));
}

static bool same_word(uint32_t a, uint32_t b, Type t)
{
    if (t == T_F32) {
        return same_float(f32_from_bits(a), f32_from_bits(b), a, b);
    }
    if (t == T_F16) {
        return same_float(f32_from_f16(a & 0xffff), f32_from_f16(b & 0xffff),
                          a & 0xffff, b & 0xffff) &&
               same_float(f32_from_f16(a >> 16), f32_from_f16(b >> 16),
                          a >> 16, b >> 16);
    }
    return a == b;
}

static void to_cpu(const uint32_t *state, Cpu *cpu, uint32_t *pa)
{
    memcpy(cpu->r, state + STATE_R, sizeof(cpu->r));
    memcpy(cpu->o, state + STATE_O, sizeof(cpu->o));
    memcpy(pa, state + STATE_PA, USSE_MAX_REGS * 4);
    memcpy(cpu->i, state + STATE_I, sizeof(cpu->i));
    memcpy(cpu->idx, state + STATE_IDX, sizeof(cpu->idx));
    for (int n = 0; n < 4; n++) {
        cpu->p[n] = state[STATE_P + n];
    }
}

static void from_cpu(const Cpu *cpu, uint32_t *state)
{
    memcpy(state + STATE_R, cpu->r, sizeof(cpu->r));
    memcpy(state + STATE_O, cpu->o, sizeof(cpu->o));
    memcpy(state + STATE_PA, cpu->pa, USSE_MAX_REGS * 4);
    memcpy(state + STATE_I, cpu->i, sizeof(cpu->i));
    memcpy(state + STATE_IDX, cpu->idx, sizeof(cpu->idx));
    for (int n = 0; n < 4; n++) {
        state[STATE_P + n] = cpu->p[n];
    }
    state[STATE_KILLED] = cpu->killed;
}

static uint32_t expect[STATES][STATE_WORDS];
static bool at_edge[STATES];

static bool sample(Cpu *cpu, int texture, const float at[2], int lod,
                   const float level[4], float texel[4])
{
    (void)texture;                      /* all are the same, with one level */
    (void)lod;
    (void)level;
    if (!test_sample(false, at, texel)) {
        *(bool *)cpu->opaque = true;
    }
    return true;
}

static Memory sa, state, status;
static Gpu gpu;
static const char *keep;

enum { SKIPPED, SAME, DIFFERENT };

/* The program in code[], which "name" and "number" name in what is printed;
 * "turns" as in UsseConfig */
static int compare(const char *name, unsigned number, bool random_format,
                   unsigned turns)
{
    UsseConfig config = { .stage = USSE_FRAGMENT,
                          .pixel = USSE_PIXEL_INPUT_ATTACHMENT,
                          .turns = turns };
    uint32_t *words, *actual = state.map;
    unsigned given_up = 0;
    UsseReflection used;
    UsseError e;
    Program p;
    const Insn *in;
    Type t = T_U32;
    size_t count;
    bool rough;
    char text[256];
    int result = SAME;

    if (!usse_load(BASE, 0, read_code, NULL, &p, &e)) {
        if (!random_format) {
            printf("%s: %08x: %s\n", name, e.address, e.reason);
        }
        return SKIPPED;
    }
    in = &p.insn[p.entry];
    if ((random_format && strcmp(name, usse_format_name[in->format])) ||
        derivative(in) ||
        /* the test of a result that is not exact may go either way */
        (in->kind != K_FLOAT && (approximate(in) || no_number(in))) ||
        !usse_emit(&config, &p, true, &words, &count, &used, &e)) {
        usse_unload(&p);
        return SKIPPED;
    }
    rough = approximate(in);
    for (unsigned n = 0; n < in->parts; n++) {
        for (int s = 0; s < 3; s++) {
            const Operand *o = &in->part[n].src[s];

            if (o->bank != USSE_INTERNAL &&
                (o->type == T_F16 ||
                 (o->type == T_F32 && t != T_F16 && o->field))) {
                t = o->type;
            }
        }
    }
    for (int n = 0; n < SA_WORDS; n++) {
        ((uint32_t *)sa.map)[n] = value(t);
    }
    for (int n = 0; n < STATES; n++) {
        static Cpu cpu;
        uint32_t pa[USSE_MAX_REGS];

        for (int k = 0; k < STATE_WORDS; k++) {
            expect[n][k] = k < STATE_I ? value(t)
                           : k < STATE_IDX ? value(t == T_U32 ? t : T_F32)
                           : k < STATE_P ? rnd() % 128
                           : k < STATE_KILLED ? rnd() & 1 : 0;
        }
        memcpy(actual + n * STATE_WORDS, expect[n], sizeof(expect[n]));
        memset(&cpu, 0, sizeof(cpu));
        to_cpu(expect[n], &cpu, pa);
        cpu.pa = pa;
        cpu.pa_words = USSE_MAX_REGS;
        cpu.sa = sa.map;
        cpu.sa_words = SA_WORDS;
        at_edge[n] = false;
        cpu.sample = sample;
        cpu.opaque = &at_edge[n];
        cpu.turns = turns;
        expect[n][STATE_STATUS] = 0;
        if (usse_run(&p, &cpu, &e)) {
        } else if (!strcmp(e.reason, "program does not end")) {
            expect[n][STATE_STATUS] = 1;
            given_up++;
        } else {
            usse_disassemble(in, text, sizeof(text));
            printf("INTERPRETER: %s %s: %s\n", name, text, e.reason);
            result = DIFFERENT;
            break;
        }
        from_cpu(&cpu, expect[n]);
    }
    if (keep) {
        char path[512];
        FILE *out;

        snprintf(path, sizeof(path), "%s/%s-%u.spv", keep, name, number);
        out = fopen(path, "wb");
        if (out) {
            fwrite(words, 4, count, out);
            fclose(out);
        }
    }
    *(uint32_t *)status.map = 0;
    gpu_run_states(&gpu, words, count, &sa, &state, &status, STATES);
    if (*(uint32_t *)status.map != (given_up > 0)) {
        printf("DIFFERENT: %s: status %u, %u states too long\n", name,
               *(uint32_t *)status.map, given_up);
        result = DIFFERENT;
    }
    if (!random_format) {
        printf("%-10s %u of %d states given up\n", name, given_up, STATES);
    }
    for (int n = 0; n < STATES * STATE_WORDS; n++) {
        unsigned at = n % STATE_WORDS;
        uint32_t a = expect[n / STATE_WORDS][at], b = actual[n];
        Type d = at >= STATE_I && at < STATE_IDX ? T_F32
                 : in->part[0].dst.type;

        if (!at_edge[n / STATE_WORDS] && !same_word(a, b, d) &&
            !(rough && close_to(a, b, d))) {
            usse_disassemble(in, text, sizeof(text));
            printf("DIFFERENT: %s %016" PRIx64 " %s: state %d word %u: %08x, "
                   "translated %08x\n", name, code[0], text, n / STATE_WORDS,
                   at, a, b);
            result = DIFFERENT;
            break;
        }
    }
    free(words);
    usse_unload(&p);
    return result;
}

/* Fields by their letters in table.h; register 0 of r, o, pa, ... */
static const struct {
    const char *name;
    const char *insn[LENGTH][2];
    unsigned turns;
} written[] = {
    /* r1 = pa0 & 7 | 1; r0 = 0; do { r0++; pa1 = pa1 * 3 + r0; }
     * while (r0 != r1); */
    { "loop", { { "VBW", "o2 j1 f2 g2 x1 q7" },
                { "VBW", "o2 b1 j1 f0 m1 g2 x1 q1" },
                { "LIMM", "" },
                { "I32MAD2", "i1 r1 f2 c1 h2 m1 q1" },
                { "I32MAD2", "i1 t2 j1 k1 l1 r1 f2 m3" },
                { "VTST", "l1 u14 z2 m1 q1" },
                { "BR", "p1 r1 o0xffffd" },
                { "NOP", "e1" } } },
    /* the same, but some of the states have too few turns: all of 5 and 7 */
    { "limit", { { "VBW", "o2 j1 f2 g2 x1 q7" },
                 { "VBW", "o2 b1 j1 f0 m1 g2 x1 q1" },
                 { "LIMM", "" },
                 { "I32MAD2", "i1 r1 f2 c1 h2 m1 q1" },
                 { "I32MAD2", "i1 t2 j1 k1 l1 r1 f2 m3" },
                 { "VTST", "l1 u14 z2 m1 q1" },
                 { "BR", "p1 r1 o0xffffd" },
                 { "NOP", "e1" } }, 5 },
    { "endless", { { "I32MAD2", "i1 t2 r1 f2 c1 h2 m1 q1" },
                   { "BR", "r1 o0xfffff" } } },
    /* branches, but none back: nothing to count */
    { "forward", { { "VTST", "l1 u14 i1 m1 k2 e1 f2" },
                   { "BR", "p1 r1 o2" },
                   { "VBW", "o2 b1 k2 j1 f2 m2 g2 x1" },
                   { "NOP", "e1" } }, 1 },
    /* idx0 = pa0, any number; r0 = sa[1 + idx0]; idx1 = low half of pa1; r2 =
     * sa[2 + idx1] */
    { "index", { { "VBW", "o2 b1 d1 k2 j1 f2 g2 x1" },
                 { "VBW", "o2 b1 c1 f0 m97 g2 x1" },
                 { "VPCK", "f3 t3 m1 d1 b2 g2 k2 q0 v1" },
                 { "VBW", "o2 b1 j2 c1 f3 m98 g2 x1 e1" } } },
    /* if (pa0 < 0) discard; pa1 = pa2; */
    { "discard", { { "VTST", "l1 u14 i1 m1 k2 e1 f2" },
                   { "KILL", "p3" },
                   { "VBW", "o2 b1 k2 j1 f2 m2 g2 x1 e1" } } },
    { "predicate", { { "VTST", "l1 u14 i1 m1 k2 e1 f2 n1" },
                     { "VBW", "o2 b1 p2 k2 j1 f2 m2 g2 x1" },
                     { "VBW", "o2 b1 p6 k2 j1 f2 m3 g2 x1" },
                     { "NOP", "e1" } } },
    /* four times, by 2, 1, 3 and 1; then by a list; then as before */
    { "increments", { { "SMLSI", "e2 a1 b3 f1" },
                      { "VBW", "o2 b1 a3 k1 f2 g3 q4" },
                      { "SMLSI", "e1 a1 c1 b0x1b f0xff" },
                      { "VBW", "o3 a3 k1 j16 f2 m8 g3 q20" },
                      { "SMLSI", "e1 a1 b1 f1" },
                      { "VBW", "o2 a3 k1 j32 f2 m8 g3 q20 e1" } } },
    { "bases", { { "SMBO", "d9 r33 c200" },
                 { "VBW", "o3 a3 k1 f2 g3 q20" },
                 { "SMBO", "" },
                 { "VBW", "o2 b1 a1 k2 f1 m9 g2 x1 e1" } } },
    { "extremes", { { "SOP2M", "t2 k2 g2 i1 c3 a2 w15" },
                    { "SOP2", "t1 k2 j2 z66 A3 v2 w3 u1 e1" } } },
    /* the end of the first phase leads to another place */
    { "phases", { { "PHAS", "i1 e1 o4 d2" },
                  { "NOP", "" },
                  { "PHAS", "i1 w7" },
                  { "VBW", "o2 b1 k1 f2 m5 g2 x1 e1" } } },
};

int main(int argc, char **argv)
{
    unsigned cases = 100, wrong = 0, total = 0;
    const char *only = NULL;

    for (int i = 1; i + 1 < argc; i += 2) {
        switch (argv[i][1]) {
        case 's':
            seed = strtoull(argv[i + 1], NULL, 0);
            break;
        case 'n':
            cases = atoi(argv[i + 1]);
            break;
        case 'f':
            only = argv[i + 1];
            break;
        case 'o':
            keep = argv[i + 1];
            break;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    gpu_open(&gpu);
    printf("device: %s\n", gpu.name);
    memory_open(&gpu, &sa, SA_WORDS * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &state, sizeof(expect), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &status, 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

    for (int f = 0; f < FMT_COUNT; f++) {
        unsigned done = 0, tried = 0;

        if (only && strcmp(only, usse_format_name[f])) {
            continue;
        }
        while (done < cases && tried++ < 50000 + cases * 400) {
            int result;

            memset(code, 0, sizeof(code));
            code[0] = random_code(f);
            code[1] = assemble("NOP", "e1");
            result = compare(usse_format_name[f], done, true, 0);
            done += result != SKIPPED;
            wrong += result == DIFFERENT;
        }
        printf("%-10s %5u instructions compared (%u tried)\n",
               usse_format_name[f], done, tried);
        total += done;
    }
    for (unsigned n = 0; n < sizeof(written) / sizeof(*written); n++) {
        int result;

        if (only && strcmp(only, written[n].name)) {
            continue;
        }
        memset(code, 0, sizeof(code));
        for (int i = 0; i < LENGTH && written[n].insn[i][0]; i++) {
            code[i] = assemble(written[n].insn[i][0], written[n].insn[i][1]);
        }
        result = compare(written[n].name, 0, false, written[n].turns);
        printf("%-10s %s\n", written[n].name, result == SAME ? "same"
               : result == SKIPPED ? "NOT TRANSLATED" : "DIFFERENT");
        wrong += result != SAME;
    }
    printf("%u instructions, %u states each, %u different\n", total, STATES,
           wrong);
    memory_close(&gpu, &sa);
    memory_close(&gpu, &state);
    memory_close(&gpu, &status);
    gpu_close(&gpu);
    return wrong != 0;
}
