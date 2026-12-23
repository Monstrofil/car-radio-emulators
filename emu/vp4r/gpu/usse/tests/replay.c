/*
 * Translate every vertex and fragment program of GPU captures, and compare the
 * translation with the interpreter on the captured constants and vertices.
 *
 *   usse-replay [-o DIRECTORY] [-v] CAPTURE.bin...
 *
 * -o keeps the modules (for the renderer, and the ones for the comparison) for
 * spirv-val. -v prints what the first vertices of each draw become. All of
 * that is derived from firmware: do not publish it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "../numeric.h"
#include "../tools/capture.h"
#include "vk.h"

#define SA_WORDS        USSE_MAX_SECONDARY
#define STATES          64
#define DRAWS           12      /* compared on the GPU, of each program */
#define MAX_PROGRAMS    64

static struct {
    UsseStage stage;
    uint32_t hash;
    unsigned draws, translated, compared, matched;
    bool reads_pixel;
} entry[MAX_PROGRAMS];
static unsigned entries;
static Gpu gpu;
static Memory sa, state;
static const char *keep;
static bool verbose;
static unsigned failures, events, left_out;
static uint32_t noise = 1;

static uint32_t rnd(void)
{
    noise ^= noise << 13;
    noise ^= noise >> 17;
    noise ^= noise << 5;
    return noise;
}

static uint32_t hash_of(const Program *p)
{
    uint32_t hash = 0x811c9dc5;

    for (unsigned n = 0; n < p->count; n++) {
        for (int i = 0; i < 64; i += 8) {
            hash = (hash ^ (p->insn[n].code >> i & 0xff)) * 0x01000193;
        }
    }
    return hash;
}

static void save(const char *stage, uint32_t hash, const char *kind,
                 const uint32_t *words, size_t count)
{
    char name[512];
    FILE *f;

    snprintf(name, sizeof(name), "%s/%s-%08x-%s.spv", keep, stage, hash, kind);
    f = fopen(name, "wb");
    if (f) {
        fwrite(words, 4, count, f);
        fclose(f);
    }
}

static void complain(const char *what, uint32_t hash, const UsseError *e)
{
    printf("%s: program %08x: %08x: %s\n", what, hash, e->address, e->reason);
    failures++;
}

/* What the rasteriser and the textures could give */
static uint32_t input_word(const UsseInput *in)
{
    float a = (rnd() & 0xffff) / 65535.0f, b = (rnd() & 0xffff) / 65535.0f;

    switch (in->format) {
    case USSE_F32:
        return bits_from_f32(a);
    case USSE_F16:
        return f16_from_f32(a) | f16_from_f32(b) << 16;
    default:
        return rnd();
    }
}

static bool same(const uint32_t *a, const uint32_t *b)
{
    return !memcmp(a, b, STATE_WORDS * 4);
}

/*
 * Vulkan lets a GPU take denormal numbers for zero, and some do. Reading 64
 * vertices from the start of each draw also reads what lies behind its last
 * one; where that is not a float it often is such a number. Those are left out.
 */
static bool denormal(const uint32_t *pa, unsigned words)
{
    for (unsigned n = 0; n < words; n++) {
        if (!(pa[n] & 0x7f800000) && (pa[n] & 0x7fffff)) {
            return true;
        }
    }
    return false;
}

static void program(void *opaque, const Capture *c, const CaptureProgram *cp)
{
    static uint32_t start[STATES][STATE_WORDS], expect[STATES][STATE_WORDS];
    static Cpu cpu;
    bool vertex = cp->stage == USSE_VERTEX;
    UsseConfig config = { .stage = cp->stage, .address = cp->code,
                          .code_base = cp->base, .read = capture_code,
                          .opaque = (void *)&c->client,
                          .pixel = USSE_PIXEL_INTERLOCK };
    UsseReflection used;
    UsseError e;
    Program p;
    uint32_t hash, *words, constants[SA_WORDS] = { 0 };
    uint32_t data = vertex ? cp->constants : cp->secondary;
    uint32_t pa[USSE_MAX_REGS];
    size_t count;
    unsigned i, states = 0;

    (void)opaque;
    if (cp->stage == USSE_PIXEL_EVENT) {
        UssePixelEvent event;

        events++;
        if (!usse_run_pixel_event(cp->code, cp->base, capture_code,
                                  config.opaque, &event, &e)) {
            complain("pixel event", 0, &e);
        } else if (verbose) {
            printf("event %s: %08x %08x %08x %08x %08x %08x flags %x\n",
                   strrchr(c->name, '/') + 1, event.word[0], event.word[1],
                   event.word[2], event.word[3], event.word[4], event.word[5],
                   event.flags);
        }
        return;
    }
    if (cp->stage != USSE_VERTEX && cp->stage != USSE_FRAGMENT) {
        return;
    }
    if (!usse_load(cp->code, cp->base, capture_code, config.opaque, &p, &e)) {
        complain("not decoded", 0, &e);
        return;
    }
    hash = hash_of(&p);
    for (i = 0; i < entries && (entry[i].hash != hash ||
                                entry[i].stage != cp->stage); i++) {
    }
    if (i == MAX_PROGRAMS) {
        usse_unload(&p);
        return;
    }
    if (vertex) {
        config.primary_words = capture_vertex(c, cp->data, 0, pa);
        config.varyings = 2;
        config.varying[0] = (UsseVarying) { 0, 4, 4, USSE_F32 };
        config.varying[1] = (UsseVarying) { 1, 8, 2, USSE_F32 };
    } else {
        config.inputs = capture_inputs(c, cp->data, config.input);
    }
    if (i == entries) {
        entries++;
        entry[i].stage = cp->stage;
        entry[i].hash = hash;
        if (usse_translate(&config, &words, &count, &used, &e)) {
            entry[i].translated = 1;
            entry[i].reads_pixel = used.reads_pixel;
            if (keep) {
                save(vertex ? "vertex" : "fragment", hash, "interlock", words,
                     count);
            }
            free(words);
        } else {
            complain("not translated", hash, &e);
        }
        config.pixel = USSE_PIXEL_INPUT_ATTACHMENT;
        if (!vertex && usse_translate(&config, &words, &count, NULL, &e)) {
            if (keep) {
                save("fragment", hash, "attachment", words, count);
            }
            free(words);
        }
    }
    entry[i].draws++;
    if (entry[i].compared >= DRAWS * STATES) {
        usse_unload(&p);
        return;
    }
    if (data && !capture_constants(c, data, cp->base, constants, SA_WORDS, &e)) {
        complain("constants", hash, &e);
        usse_unload(&p);
        return;
    }
    for (; states < STATES; states++) {
        memset(start[states], 0, sizeof(start[states]));
        if (vertex) {
            if (!capture_vertex(c, cp->data, states,
                                &start[states][STATE_PA])) {
                break;
            }
            continue;
        }
        for (unsigned n = 0; n < config.inputs; n++) {
            const UsseInput *in = &config.input[n];
            unsigned size = in->format == USSE_U8 ? 1
                            : in->format == USSE_F32 ? 4 : 2;

            for (unsigned k = 0; k < size; k++) {
                start[states][STATE_PA + in->reg + k] = input_word(in);
            }
        }
        start[states][STATE_O] = rnd();
    }
    for (unsigned n = 0; n < states; n++) {
        memset(&cpu, 0, sizeof(cpu));
        memcpy(pa, &start[n][STATE_PA], sizeof(pa));
        cpu.o[0] = start[n][STATE_O];
        cpu.pa = pa;
        cpu.pa_words = USSE_MAX_REGS;
        cpu.sa = constants;
        cpu.sa_words = SA_WORDS;
        if (!usse_run(&p, &cpu, &e)) {
            complain("interpreter", hash, &e);
            usse_unload(&p);
            return;
        }
        if (vertex) {
            uint32_t out[USSE_MAX_REGS], in[USSE_MAX_REGS];

            memcpy(in, &start[n][STATE_PA], sizeof(in));
            if (!usse_run_vertex(cp->code, cp->base, capture_code,
                                 config.opaque, in, USSE_MAX_REGS, constants,
                                 SA_WORDS, out, &e) ||
                memcmp(out, cpu.o, sizeof(out))) {
                complain("usse_run_vertex", hash, &e);
            }
        }
        memset(expect[n], 0, sizeof(expect[n]));
        memcpy(&expect[n][STATE_R], cpu.r, sizeof(cpu.r));
        memcpy(&expect[n][STATE_O], cpu.o, sizeof(cpu.o));
        memcpy(&expect[n][STATE_PA], pa, sizeof(pa));
        memcpy(&expect[n][STATE_I], cpu.i, sizeof(cpu.i));
        memcpy(&expect[n][STATE_IDX], cpu.idx, sizeof(cpu.idx));
        for (int k = 0; k < 4; k++) {
            expect[n][STATE_P + k] = cpu.p[k];
        }
        if (verbose && vertex && n < 4) {
            printf("%08x %s vertex %u:", hash, strrchr(c->name, '/') + 1, n);
            for (int k = 0; k < 8; k++) {
                printf(" %g", f32_from_bits(cpu.o[k]));
            }
            printf("  uv %g %g\n", f32_from_bits(cpu.o[8]),
                   f32_from_bits(cpu.o[9]));
        }
    }
    if (states && usse_emit(&config, &p, true, &words, &count, NULL, &e)) {
        uint32_t (*actual)[STATE_WORDS] = state.map;

        memcpy(sa.map, constants, sizeof(constants));
        memcpy(state.map, start, sizeof(start));
        gpu_run_states(&gpu, words, count, &sa, &state, STATES);
        for (unsigned n = 0; n < states; n++) {
            if (vertex && denormal(&start[n][STATE_PA], config.primary_words)) {
                left_out++;
                continue;
            }
            entry[i].compared++;
            if (same(expect[n], actual[n])) {
                entry[i].matched++;
                continue;
            }
            failures++;
            for (int k = 0; k < STATE_WORDS && verbose; k++) {
                if (expect[n][k] != actual[n][k]) {
                    printf("%08x state %u word %d: %08x, translated %08x\n",
                           hash, n, k, expect[n][k], actual[n][k]);
                }
            }
        }
        if (keep) {
            save(vertex ? "vertex" : "fragment", hash, "test", words, count);
        }
        free(words);
    }
    usse_unload(&p);
}

int main(int argc, char **argv)
{
    int i = 1;

    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) {
            keep = argv[++i];
        } else if (!strcmp(argv[i], "-v")) {
            verbose = true;
        }
    }
    gpu_open(&gpu);
    printf("device: %s\n", gpu.name);
    memory_open(&gpu, &sa, SA_WORDS * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    memory_open(&gpu, &state, STATES * STATE_WORDS * 4,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    for (; i < argc; i++) {
        Capture c;

        if (!capture_open(&c, argv[i])) {
            fprintf(stderr, "%s: cannot be read\n", argv[i]);
            return 1;
        }
        capture_programs(&c, program, NULL);
        capture_close(&c);
    }
    printf("stage    program   draws translated  states matched  reads pixel\n");
    for (unsigned n = 0; n < entries; n++) {
        printf("%-8s %08x %6u %10s %7u %7u  %s\n",
               entry[n].stage == USSE_VERTEX ? "vertex" : "fragment",
               entry[n].hash, entry[n].draws,
               entry[n].translated ? "yes" : "NO", entry[n].compared,
               entry[n].matched, entry[n].reads_pixel ? "yes" : "no");
    }
    printf("%u vertices with denormal numbers left out\n", left_out);
    printf("%u pixel event programs run\n%u failures\n", events, failures);
    memory_close(&gpu, &sa);
    memory_close(&gpu, &state);
    gpu_close(&gpu);
    return failures != 0;
}
