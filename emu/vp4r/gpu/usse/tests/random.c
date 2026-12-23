/*
 * Compare the translator with the interpreter: random instructions of every
 * format, each on random registers, the whole register state afterwards.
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
#include "vk.h"

#define STATES      256
#define SA_WORDS    USSE_MAX_SECONDARY
#define BASE        0x1000u
#define LENGTH      2       /* instructions of a program: it and an end */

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
    }
    return v;
}

static uint64_t nop_end(void)
{
    return UINT64_C(0xf804014000000000);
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

int main(int argc, char **argv)
{
    static uint32_t expect[STATES][STATE_WORDS];
    unsigned cases = 100, wrong = 0, done[FMT_COUNT] = { 0 }, total = 0;
    unsigned tried[FMT_COUNT] = { 0 };
    const char *only = NULL, *keep = NULL;
    Memory sa, state;
    Gpu gpu;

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
    gpu_open(&gpu);
    printf("device: %s\n", gpu.name);
    memory_open(&gpu, &sa, SA_WORDS * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &state, sizeof(expect), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

    for (int f = 0; f < FMT_COUNT; f++) {
        if (only && strcmp(only, usse_format_name[f])) {
            continue;
        }
        while (done[f] < cases && tried[f]++ < cases * 4000) {
            UsseConfig config = { .stage = USSE_FRAGMENT,
                                  .pixel = USSE_PIXEL_INPUT_ATTACHMENT };
            UsseReflection used;
            uint32_t *words, *actual = state.map;
            size_t count;
            Program p;
            UsseError e;
            const Insn *in;
            Type t = T_U32;
            bool rough;
            char text[256];

            code[0] = random_code(f);
            code[1] = nop_end();
            if (!usse_load(BASE, 0, read_code, NULL, &p, &e)) {
                continue;
            }
            in = &p.insn[p.entry];
            if ((Format)in->format != (Format)f || in->kind == K_SAMPLE ||
                derivative(in) ||
                !usse_emit(&config, &p, true, &words, &count, &used, &e)) {
                usse_unload(&p);
                continue;
            }
            rough = approximate(in);
            for (unsigned n = 0; n < in->parts; n++) {
                for (int s = 0; s < 3; s++) {
                    Type k = in->part[n].src[s].type;

                    if (in->part[n].src[s].bank != USSE_INTERNAL &&
                        (k == T_F16 || (k == T_F32 && t != T_F16 &&
                                        in->part[n].src[s].field))) {
                        t = k;
                    }
                }
            }
            for (int n = 0; n < SA_WORDS; n++) {
                ((uint32_t *)sa.map)[n] = value(t);
            }
            for (int n = 0; n < STATES; n++) {
                static Cpu cpu;
                uint32_t pa[USSE_MAX_REGS];

                memset(expect[n], 0, sizeof(expect[n]));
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
                if (!usse_run(&p, &cpu, &e)) {
                    usse_disassemble(in, text, sizeof(text));
                    printf("INTERPRETER: %s %s: %s\n", usse_format_name[f],
                           text, e.reason);
                    wrong++;
                    break;
                }
                from_cpu(&cpu, expect[n]);
            }
            if (keep) {
                char name[512];
                FILE *out;

                snprintf(name, sizeof(name), "%s/%s-%u.spv", keep,
                         usse_format_name[f], done[f]);
                out = fopen(name, "wb");
                if (out) {
                    fwrite(words, 4, count, out);
                    fclose(out);
                }
            }
            gpu_run_states(&gpu, words, count, &sa, &state, STATES);
            for (int n = 0; n < STATES * STATE_WORDS; n++) {
                unsigned at = n % STATE_WORDS;
                uint32_t a = expect[n / STATE_WORDS][at], b = actual[n];
                Type d = at >= STATE_I && at < STATE_IDX ? T_F32
                         : in->part[0].dst.type;

                if (a != b && !(rough && close_to(a, b, d))) {
                    usse_disassemble(in, text, sizeof(text));
                    printf("DIFFERENT: %s %016" PRIx64 " %s: state %d word %u: "
                           "%08x, translated %08x\n", usse_format_name[f],
                           code[0], text, n / STATE_WORDS, at, a, b);
                    wrong++;
                    break;
                }
            }
            free(words);
            usse_unload(&p);
            done[f]++;
        }
        printf("%-8s %5u instructions compared (%u tried)\n",
               usse_format_name[f], done[f], tried[f]);
        total += done[f];
    }
    printf("%u instructions, %u states each, %u different\n", total, STATES,
           wrong);
    memory_close(&gpu, &sa);
    memory_close(&gpu, &state);
    gpu_close(&gpu);
    return wrong != 0;
}
