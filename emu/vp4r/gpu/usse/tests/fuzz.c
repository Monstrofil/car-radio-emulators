/*
 * Random programs of several instructions, branches and phases among them, for
 * the decoder, the interpreter and the translator: build with -fsanitize. The
 * code comes from the guest, so nothing in it may do harm.
 *
 *   usse-fuzz [PROGRAMS [SEED [DIRECTORY]]]     DIRECTORY: keep some modules
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"

#define LENGTH  24

static uint64_t code[LENGTH], seed = 1;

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
    if (address >= sizeof(code)) {
        return false;
    }
    *word = code[address / 8] >> (address / 4 % 2 * 32);
    return true;
}

/* "jumpy": only a few formats, a third of them branches */
static uint64_t random_code(bool jumpy)
{
    static const Format few[] = { FMT_VBW, FMT_VPCK, FMT_VTST, FMT_BR, FMT_BR,
                                  FMT_VMOV };
    char reason[160], text[256];
    uint64_t v;
    Insn in;

    for (;;) {
        const char *bits = usse_format_bits[jumpy ? few[rnd() % 6]
                                                  : rnd() % FMT_COUNT];

        v = 0;
        for (int i = 0; i < 64; i++) {
            v = v << 1 | (bits[i] == '1' || (bits[i] != '0' && bits[i] != '-' &&
                                             (rnd() & 1)));
        }
        if (usse_decode(0, v, &in, reason)) {
            usse_disassemble(&in, text, sizeof(text));
            if (in.kind == K_BRANCH) {      /* somewhere near */
                v = (v & ~UINT64_C(0xfffff)) |
                    ((rnd() % LENGTH - LENGTH / 2) & 0xfffff);
            }
            if (in.kind != K_PHASE && in.end && rnd() % 4) {
                continue;
            }
            if (usse_supported(&in, reason) || rnd() % 64 == 0) {
                return v;
            }
        }
    }
}

int main(int argc, char **argv)
{
    unsigned programs = argc > 1 ? atoi(argv[1]) : 100000, kept = 0;
    unsigned loaded = 0, translated = 0, ran = 0, branches = 0;

    seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    for (unsigned n = 0; n < programs; n++) {
        static const UsseStage stages[] = { USSE_VERTEX, USSE_FRAGMENT };
        UsseConfig config = {
            .stage = stages[n % 2], .read = read_code, .primary_words = 128,
            .varyings = 2, .varying = { { 0, 4, 4, USSE_F16 },
                                        { 10, 9, 4, USSE_C10 } },
            .inputs = 2, .input = { { .slot = 1, .reg = 0, .components = 4,
                                      .format = USSE_F16 },
                                    { .slot = 2, .reg = 2, .components = 4,
                                      .format = USSE_U8, .sampled = true } },
            .pixel = n % 4 < 2 ? USSE_PIXEL_INTERLOCK
                               : USSE_PIXEL_INPUT_ATTACHMENT,
            .turns = n % 3 };
        uint32_t *words;
        size_t count;
        UsseError e;
        Program p;

        /* most registers have a value, or most programs would be refused */
        for (; config.inputs < USSE_MAX_INPUTS; config.inputs++) {
            config.input[config.inputs] = (UsseInput) {
                .slot = 3 + config.inputs % 8, .reg = config.inputs * 8 - 12,
                .components = 4, .format = USSE_F32 };
        }
        for (int i = 0; i < LENGTH; i++) {
            code[i] = random_code(n % 4 == 3 || n % 8 == 4);
        }
        /* EMIT of a vertex, or NOP; both end the program */
        code[LENGTH - 1] = n % 2 ? UINT64_C(0xf804014000000000)
                                 : UINT64_C(0xfb275000a0200000);
        if (!usse_load(0, 0, read_code, NULL, &p, &e)) {
            continue;
        }
        loaded++;
        if (n % 8 == 0 || p.count > 4) {
            uint32_t pa[USSE_MAX_REGS], sa[64];
            static Cpu cpu;

            memset(&cpu, 0, sizeof(cpu));
            for (int i = 0; i < USSE_MAX_REGS; i++) {
                pa[i] = rnd();
                cpu.r[i] = rnd();
            }
            memset(sa, 0, sizeof(sa));
            cpu.idx[0] = rnd();
            cpu.idx[1] = rnd() % 64;
            cpu.pa = pa;
            cpu.pa_words = USSE_MAX_REGS;
            cpu.sa = sa;
            cpu.sa_words = 64;
            ran += usse_run(&p, &cpu, &e);
        }
        if (usse_translate(&config, &words, &count, NULL, &e)) {
            translated++;
            branches += p.branches;
            if (argc > 3 && kept < 300 && (p.branches || p.count > 3)) {
                char name[512];
                FILE *f;

                snprintf(name, sizeof(name), "%s/fuzz-%u.spv", argv[3], kept++);
                f = fopen(name, "wb");
                if (f) {
                    fwrite(words, 4, count, f);
                    fclose(f);
                }
            }
            free(words);
        }
        usse_unload(&p);
    }
    printf("%u programs: %u decoded, %u ran to the end, %u translated, %u of "
           "them with branches\n", programs, loaded, ran, translated, branches);
    return 0;
}
