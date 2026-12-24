/*
 * What the library must refuse, bound or report. Needs no GPU.
 *
 *   usse-formats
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

#define BASE    0x1000u

static unsigned wrong;
static uint64_t code[USSE_MAX_CODE + 8], seed = 1;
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
    unsigned n = (address - BASE) / 4;

    (void)opaque;
    if (address < BASE || n >= length * 2) {
        return false;
    }
    *word = code[n / 2] >> (n % 2 * 32);
    return true;
}

/* ---- the table of formats ---- */

/*
 * The first match counts, so two formats that a word can both match need a
 * reason. All that there are:
 */
static const char *const overlaps[][3] = {
    /* the special instructions are opcode 11111 with all their reserved bits
     * free to match; NOP has fewer fixed bits than the others */
    { "PHAS", "LDST", "LDST with operation 7, which is refused" },
    { "NOP", "LDST", "the same" }, { "BR", "LDST", "the same" },
    { "SMLSI", "LDST", "the same" }, { "SMBO", "LDST", "the same" },
    { "KILL", "LDST", "the same" }, { "WDF", "LDST", "the same" },
    { "LIMM", "LDST", "the same" }, { "DEPTHF", "LDST", "the same" },
    { "EMIT", "LDST", "the same" },
    { "SMP", "LDST", "LDST with operation 4, which is refused" },
    { "VPCK", "VBW", "VBW with operation 0, which does not exist" },
    { "VTST", "VBW", "VBW with operation 1, the same" },
    { "VTSTMSK", "VBW", "VBW with operation 7, the same" },
};

static void test_overlaps(void)
{
    bool seen[sizeof(overlaps) / sizeof(*overlaps)] = { false };

    for (int a = 0; a < FMT_COUNT; a++) {
        for (int b = a + 1; b < FMT_COUNT; b++) {
            const char *x = usse_format_bits[a], *y = usse_format_bits[b];
            bool both = true, listed = false;
            char pair[64];

            for (int i = 0; i < 64; i++) {
                both &= !((x[i] == '0' && y[i] == '1') ||
                          (x[i] == '1' && y[i] == '0'));
            }
            for (unsigned n = 0; n < sizeof(seen); n++) {
                if (!strcmp(overlaps[n][0], usse_format_name[a]) &&
                    !strcmp(overlaps[n][1], usse_format_name[b])) {
                    listed = seen[n] = true;
                }
            }
            snprintf(pair, sizeof(pair), "%s, %s", usse_format_name[a],
                     usse_format_name[b]);
            check(both == listed, pair, both ? "formats overlap" : "do not "
                  "overlap any more");
        }
        check(strlen(usse_format_bits[a]) == 64, usse_format_name[a],
              "not 64 bits");
    }
    for (unsigned n = 0; n < sizeof(seen); n++) {
        check(seen[n], overlaps[n][0], "in the list of overlaps, not in the "
              "table");
    }
}

/*
 * A field that changes nothing in what is decoded must be in the lists of
 * table.h, or somebody has forgotten it. Not so the extended banks (r, b) of
 * the SOP instructions: with them only operands that count for nothing pass.
 */
static void test_ignored(void)
{
    for (int f = 0; f < FMT_COUNT; f++) {
        unsigned tried[64] = { 0 }, same[64] = { 0 };

        for (unsigned n = 0, good = 0; n < 400000 && good < 2000; n++) {
            uint64_t v = 0;
            char reason[160];
            Insn a, b;

            for (int i = 0; i < 64; i++) {
                char x = usse_format_bits[f][i];

                v = v << 1 | (x == '1' || (x != '0' && x != '-' &&
                                           rnd() % 4 == 0));
            }
            if (!usse_decode(0, v, &a, reason) ||
                !usse_supported(&a, reason) || a.format != (Format)f) {
                continue;
            }
            good++;
            for (int i = 0; i < 64; i++) {
                char x = usse_format_bits[f][i];

                if (x == '0' || x == '1' || x == '-' ||
                    !usse_decode(0, v ^ UINT64_C(1) << (63 - i), &b, reason) ||
                    !usse_supported(&b, reason) ||
                    b.format != (Format)f) {
                    continue;
                }
                tried[i]++;
                b.code = a.code;
                same[i] += !memcmp(&a, &b, sizeof(a));
            }
        }
        for (int i = 0; i < 64; i++) {
            char x = usse_format_bits[f][i], text[64];

            if (tried[i] > 20 && same[i] == tried[i] &&
                !strchr(usse_format_hints[f], x) &&
                !(!strncmp(usse_format_name[f], "SOP", 3) &&
                  (x == 'r' || x == 'b'))) {
                snprintf(text, sizeof(text), "field %c, bit %d", x, 63 - i);
                check(false, usse_format_name[f], text);
            }
        }
    }
}

/* ---- programs ---- */

static void program(const char *const insn[][2], unsigned n)
{
    memset(code, 0, sizeof(code));
    for (length = 0; length < n && insn[length][0]; length++) {
        code[length] = assemble(insn[length][0], insn[length][1]);
    }
}

static bool translate(UsseStage stage, UsseReflection *r, UsseError *e,
                      size_t *count)
{
    UsseConfig config = {
        .stage = stage, .address = BASE, .code_base = BASE, .read = read_code,
        .primary_words = 4, .inputs = 1,
        .input = { { .slot = 0, .reg = 0, .components = 4,
                     .format = USSE_F32 } },
        .pixel = USSE_PIXEL_INTERLOCK };
    uint32_t *words;

    if (!usse_translate(&config, &words, count, r, e)) {
        return false;
    }
    free(words);
    return true;
}

static const struct {
    UsseStage stage;
    const char *insn[4][2];
    const char *reason;     /* a part of it; NULL: translated */
} programs[] = {
    /* the bytes of a mask, and four floats, to index register 1 and after */
    { USSE_FRAGMENT, { { "VTSTMSK", "g2 e1 z1 m1 w1 a0 d1 b2 f1 n2 k2 h0 j2" },
                       { "NOP", "e1" } }, "index register" },
    { USSE_FRAGMENT, { { "VTSTMSK", "g2 e1 z1 m1 w1 a2 d1 b2 f2 n2 k2 h0 j2" },
                       { "NOP", "e1" } }, "index register" },
    { USSE_FRAGMENT, { { "VTSTMSK", "g2 e1 z1 m1 w1 a2 b0 f124 n2 k2 h0 j1" },
                       { "NOP", "e1" } }, "" },
    { USSE_FRAGMENT, { { "VTSTMSK", "g2 e1 z1 m1 w1 a2 b1 f0 n2 k2 h0 j0" },
                       { "NOP", "e1" } }, NULL },
    { USSE_FRAGMENT, { { "VTSTMSK", "g2 e1 z1 m1 w1 a2 b1 f63 n2 k2 h0 j0" },
                       { "NOP", "e1" } }, "register out of range" },
    /* x of a 16-bit pack to an index register, then y */
    { USSE_FRAGMENT, { { "VPCK", "f3 t3 m1 d1 b2 g1 k2" }, { "NOP", "e1" } },
      NULL },
    { USSE_FRAGMENT, { { "VPCK", "f3 t3 m2 d1 b2 g1 k2" }, { "NOP", "e1" } },
      "index register" },
    { USSE_FRAGMENT, { { "VPCK", "f3 t3 m15 d1 b2 g1 k2" }, { "NOP", "e1" } },
      "index register" },
    /* p7 is p0 to p3 for x to w */
    { USSE_FRAGMENT, { { "VBW", "p7 o2 b1 f2 g2 x1 e1" } }, "each channel" },
    { USSE_FRAGMENT, { { "BR", "p7 r1 o1" }, { "NOP", "e1" } },
      "each channel" },
    { USSE_FRAGMENT, { { "VPCK", "p7 f6 t6 m3 b1 k2 l2 i1 e1" } }, NULL },
    /* pa3 is loaded, pa4 is not, unless the program writes it */
    { USSE_FRAGMENT, { { "VBW", "o2 b1 k1 f2 m3 g2 x1 e1" } }, NULL },
    { USSE_FRAGMENT, { { "VBW", "o2 b1 k1 f2 m4 g2 x1 e1" } },
      "primary attribute 4" },
    { USSE_FRAGMENT, { { "VBW", "o2 b1 k2 j4 f2 m3 g2 x1" },
                       { "VBW", "o2 b1 k1 f2 m4 g2 x1 e1" } }, NULL },
    { USSE_VERTEX, { { "VBW", "o2 b1 k1 f2 m4 g2 x1" }, { "EMIT", "t5 e1" } },
      "primary attribute 4" },
    /* derivatives: of an attribute, before and behind a branch; of one that is
     * written on a way to there; of a temporary register; by the sampler */
    { USSE_FRAGMENT, { { "V32NMAD", "g3 k2 l2 e1" }, { "NOP", "e1" } }, NULL },
    { USSE_FRAGMENT, { { "BR", "p1 r1 o2" }, { "V32NMAD", "g3 k2 l2 e1" },
                       { "NOP", "e1" } }, NULL },
    { USSE_FRAGMENT, { { "BR", "p1 r1 o2" }, { "VBW", "o2 b1 k2 f2 g2 x1" },
                       { "V32NMAD", "g3 k2 l2 e1" }, { "NOP", "e1" } },
      "neighbouring pixels" },
    { USSE_FRAGMENT, { { "BR", "p1 r1 o2" }, { "V32NMAD", "g3 e1" },
                       { "NOP", "e1" } }, "neighbouring pixels" },
    { USSE_FRAGMENT, { { "V32NMAD", "g3 e1" }, { "BR", "p1 r1 o2" },
                       { "NOP", "" }, { "NOP", "e1" } }, NULL },
    { USSE_FRAGMENT, { { "BR", "p1 r1 o2" }, { "SMP", "d1 f3 k1 i3" },
                       { "NOP", "e1" } }, "neighbouring pixels" },
    { USSE_FRAGMENT, { { "BR", "p1 r1 o2" }, { "SMP", "d1 f3 k1 i3 l3 j3" },
                       { "NOP", "e1" } }, NULL },
    { USSE_VERTEX, { { "V32NMAD", "g3 k2 l2 e1" }, { "EMIT", "t5 e1" } },
      "derivative" },
    /* a vertex that is never emitted, or not on one of two ways */
    { USSE_VERTEX, { { "VBW", "o2 b1 k1 f2 m3 g2 x1" }, { "EMIT", "t5 e1" } },
      NULL },
    { USSE_VERTEX, { { "VBW", "o2 b1 k1 f2 m3 g2 x1 e1" } }, "without EMIT" },
    { USSE_VERTEX, { { "VTST", "l1 u14 i1 m1 k2 e1 f2" }, { "BR", "p1 r1 o2" },
                     { "EMIT", "t5 e1" }, { "NOP", "e1" } }, "without EMIT" },
};

static void test_programs(void)
{
    for (unsigned n = 0; n < sizeof(programs) / sizeof(*programs); n++) {
        uint32_t pa[4] = { 0 }, out[USSE_MAX_REGS];
        char name[32];
        size_t count;
        UsseError e;
        bool ok;

        program(programs[n].insn, 4);
        snprintf(name, sizeof(name), "program %u", n);
        ok = translate(programs[n].stage, NULL, &e, &count);
        check(ok == !programs[n].reason, name, ok ? "translated" : e.reason);
        check(ok || !programs[n].reason ||
              strstr(e.reason, programs[n].reason), name, e.reason);
        if (programs[n].stage == USSE_VERTEX) {
            check(usse_run_vertex(BASE, BASE, read_code, NULL, pa, 4, NULL, 0,
                                  NULL, out, &e) == ok,
                  name, "interpreter and translator do not agree");
        }
    }
}

/* ---- limits ---- */

static void test_limits(void)
{
    /* the most expensive instruction: 8 times F16x4 to C10x4 */
    uint64_t pack = assemble("VPCK", "f5 t7 h1 a7 m15 i1 j2 o3 q32");
    unsigned fits = 0;
    size_t count = 0, most = 0;
    UsseReflection r;
    UsseError e;

    for (unsigned n = 1; n <= 512; n++) {
        for (length = 0; length < n; length++) {
            code[length] = pack;
        }
        code[length++] = assemble("NOP", "e1");
        if (translate(USSE_FRAGMENT, &r, &e, &count)) {
            fits = n;
            most = count;
            check(r.instructions == 8 * n + 1 && !r.loops, "instructions",
                  "wrong number");
        } else {
            check(strstr(e.reason, "too large") != NULL, "large", e.reason);
        }
    }
    check(fits >= 16 && fits < 64 && most <= USSE_MAX_WORDS, "limit of words",
          "not where it should be");
    printf("%u of the largest instructions fit: %zu words\n", fits, most);

    for (length = 0; length < USSE_MAX_CODE - 1; length++) {
        code[length] = assemble("VBW", "o2 b1 f2 g2 x1");
    }
    code[length++] = assemble("NOP", "e1");
    check(translate(USSE_FRAGMENT, &r, &e, &count), "longest", e.reason);
    printf("%u short ones: %zu words\n", length, count);
    code[0] = assemble("BR", "r1 p1 o1");       /* and as many with blocks */
    check(translate(USSE_FRAGMENT, &r, &e, &count), "longest, blocks",
          e.reason);
    code[length - 1] = assemble("NOP", "");
    code[length++] = assemble("NOP", "e1");
    check(!translate(USSE_FRAGMENT, &r, &e, &count) &&
          strstr(e.reason, "too long"), "too long", e.reason);
}

static void test_steps(void)
{
    /* sa0 = sa0 + 1, for ever; and once */
    static const char *const endless[][2] = {
        { "I32MAD2", "i1 t2 f2 c1 h2 l0 m0 q1" }, { "BR", "r1 o0xfffff" } };
    static const char *const once[][2] = {
        { "VBW", "o2 b1 k1 f2 g2 x1 a3" }, { "EMIT", "t5 e1" } };
    uint32_t sa[4] = { 0 }, out[USSE_MAX_REGS];
    unsigned steps = 100, calls = 0;
    UsseError e;

    program(endless, 2);
    check(!usse_run_secondary(BASE, BASE, read_code, NULL, sa, 4, &steps, &e) &&
          strstr(e.reason, "no steps") && !steps, "steps", e.reason);
    check(!usse_run_secondary(BASE, BASE, read_code, NULL, sa, 4, &steps, &e) &&
          strstr(e.reason, "no steps"), "no steps at all", e.reason);
    check(!usse_run_secondary(BASE, BASE, read_code, NULL, sa, 4, NULL, &e) &&
          strstr(e.reason, "does not end"), "turns", e.reason);
    program(once, 2);
    steps = 100;                /* 2 to decode, 4 + 1 to run */
    while (usse_run_vertex(BASE, BASE, read_code, NULL, sa, 4, NULL, 0, &steps,
                           out, &e)) {
        calls++;
    }
    check(calls == 14 && !steps, "budget for several calls", "not 14");
}

static void test_unmapped(void)
{
    static const char *const open_end[][2] = { { "NOP", "" } };
    static const char *const unknown[][2] = { { "SOP3", "o3 e1" } };
    size_t count;
    UsseError e;

    program(open_end, 1);
    check(!translate(USSE_FRAGMENT, NULL, &e, &count) && e.unmapped &&
          e.address == BASE + 8, "code not mapped", e.reason);
    program(unknown, 1);
    memset(&e, 0xff, sizeof(e));
    check(!translate(USSE_FRAGMENT, NULL, &e, &count) && !*(char *)&e.unmapped,
          "mapped, but not known", e.reason);
}

static void test_notes(void)
{
    static const char *const plain[][2] = {
        { "VBW", "s1 n1 o2 b1 k1 f2 g2 x1 e1" } };
    static const char *const noted[][2] = {
        { "VDP", "o0 w1 u0 h2 l5 k1 q2 y1" },
        { "VDP", "o0 w1 u0 h2 l2 k1 q2 y1" },
        { "VBW", "r1 y1 o2 b1 k1 f2 g2 x1 e1" } };
    UsseReflection r;
    size_t count;
    UsseError e;

    program(plain, 1);
    check(translate(USSE_FRAGMENT, &r, &e, &count) && !r.notes, "notes",
          "hints are noted");
    program(noted, 3);
    check(translate(USSE_FRAGMENT, &r, &e, &count), "notes", e.reason);
    check(r.notes == 2 && !strcmp(r.note[0].format, "VDP") &&
          r.note[0].bits == UINT64_C(7) << 34 && r.note[0].address == BASE &&
          !strcmp(r.note[1].format, "VBW") &&
          r.note[1].bits == UINT64_C(3) << 52, "notes", "not as expected");
}

/* A 16-bit value to an index register, and what it then selects */
static void test_index(void)
{
    static const char *const insn[][2] = {
        { "VPCK", "f3 t3 m1 d1 b2 g1 k2" },
        { "VBW", "o2 b1 k1 c1 f0 m97 g2 x1" },     /* o0 = sa[1 + idx0] */
        { "EMIT", "t5 e1" } };
    uint32_t pa[1] = { 0xffff0002 }, sa[5] = { 10, 11, 12, 13, 14 };
    uint32_t out[USSE_MAX_REGS];
    UsseError e = { 0 };

    program(insn, 3);
    check(usse_run_vertex(BASE, BASE, read_code, NULL, pa, 1, sa, 5, NULL, out,
                          &e) && out[0] == 13, "index", e.reason);
    pa[0] = 7;                  /* the last one stands for all after it */
    check(usse_run_vertex(BASE, BASE, read_code, NULL, pa, 1, sa, 5, NULL, out,
                          &e) && out[0] == 14, "index too large", e.reason);
}

int main(void)
{
    test_overlaps();
    test_ignored();
    test_programs();
    test_limits();
    test_steps();
    test_unmapped();
    test_notes();
    test_index();
    printf("formats, refusals, limits: %u wrong\n", wrong);
    return wrong != 0;
}
