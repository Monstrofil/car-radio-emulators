/*
 * Decoder of USSE instructions.
 *
 * Fields, operand banks, swizzles and constants follow Vita3K's decoder for the
 * SGX543 (vita3k/shader: usse_translator_entry.cpp, usse_decode_helpers.cpp,
 * usse_constant_table.h, translator/ *.cpp); what captures of the SGX544
 * confirm is listed in docs/usse.md. Anything not known is an error.
 *
 * Copyright (c) 2026 vp4r project
 * Portions copyright (C) 2026 Vita3K team
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isa.h"

const char *const usse_format_bits[FMT_ALL] = {
#define X(name, bits) [FMT_##name] = bits,
    USSE_FORMATS(X)
    USSE_FORMATS_SGX530(X)
#undef X
};
const char *const usse_format_name[FMT_ALL] = {
#define X(name, bits) [FMT_##name] = #name,
    USSE_FORMATS(X)
    USSE_FORMATS_SGX530(X)
#undef X
};
const char *const usse_format_hints[FMT_ALL] = {
#define X(name, hints, unknown) [FMT_##name] = hints,
    USSE_IGNORED(X)
#undef X
};
const char *const usse_format_unknown[FMT_ALL] = {
#define X(name, hints, unknown) [FMT_##name] = unknown,
    USSE_IGNORED(X)
#undef X
};

const uint32_t usse_f32_constant[2][64] = { {
    0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x40000000, 0x41000000,
    0x42000000, 0x43000000, 0x44000000, 0x45000000, 0x46000000, 0x47000000,
    0x3f000000, 0x3e000000, 0x3d000000, 0x3c000000, 0x3b000000, 0x3a000000,
    0x39000000, 0x38000000, 0x402df854, 0x3fb504f3, 0x40490fdb, 0x3f490fdb,
    0x40c90fdb, 0x41c90fdb, 0x37800000, 0x37800080, 0x35d00d01, 0x39888889,
    0x3caaaaab, 0x3f000000, 0x00000000, 0x00000000, 0x3c003c00, 0x44004000,
    0x54005000, 0x64006000, 0x74007000, 0x34003800, 0x24002800, 0x14001800,
    0x04000800, 0x35e2416f, 0x39a83da8, 0x3e484248, 0x4a484648, 0x00000000,
    0x00000000, 0x30002555, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0x7fff7fff, 0x7fff7fff, 0x7fff7fff, 0x7fff7fff,
}, {
    0x00000000, 0x3f800000, 0x00000000, 0x3f800000, 0x40800000, 0x41800000,
    0x42800000, 0x43800000, 0x44800000, 0x45800000, 0x46800000, 0x47800000,
    0x3e800000, 0x3d800000, 0x3c800000, 0x3b800000, 0x3a800000, 0x39800000,
    0x38800000, 0x37800000, 0x3ebc5ab2, 0x3f3504f3, 0x3fc90fdb, 0x3ec90fdb,
    0x41490fdb, 0x00000000, 0x38000000, 0x38000100, 0x37b60b61, 0x3b2aaaab,
    0x3e000000, 0x3f800000, 0x3c000000, 0x00000000, 0x3c003c00, 0x4c004800,
    0x5c005800, 0x6c006800, 0x00007800, 0x2c003000, 0x1c002000, 0x0c001000,
    0x00000000, 0x00000000, 0x00000000, 0x36483a48, 0x00004e48, 0x00000000,
    0x19550c44, 0x3c003800, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000,
} };

/* ---- fields ---- */

uint32_t usse_field(uint64_t code, const char *bits, char letter)
{
    uint32_t value = 0;

    for (int i = 0; i < 64; i++) {
        if (bits[i] == letter) {
            value = value << 1 | ((code >> (63 - i)) & 1);
        }
    }
    return value;
}

static bool matches(uint64_t code, const char *bits)
{
    for (int i = 0; i < 64; i++) {
        unsigned bit = (code >> (63 - i)) & 1;

        if ((bits[i] == '0' && bit) || (bits[i] == '1' && !bit)) {
            return false;
        }
    }
    return true;
}

static bool reserved(uint64_t code, const char *bits)
{
    for (int i = 0; i < 64; i++) {
        if (bits[i] == '-' && (code >> (63 - i)) & 1) {
            return true;
        }
    }
    return false;
}

typedef struct {
    UsseCore core;
    uint64_t code;
    const char *bits;
    Insn *insn;
    char *reason;
    bool bad;
} Dec;

static void fail(Dec *d, const char *format, ...)
{
    va_list ap;

    if (!d->bad) {
        va_start(ap, format);
        vsnprintf(d->reason, 160, format, ap);
        va_end(ap);
    }
    d->bad = true;
}

#define F(c) usse_field(d->code, d->bits, c)

/* Note the fields that have no effect here, if they are not zero */
static void unused(Dec *d, const char *letters)
{
    for (int i = 0; i < 64; i++) {
        if (strchr(letters, d->bits[i])) {
            d->insn->unused |= d->code & UINT64_C(1) << (63 - i);
        }
    }
}

static void need(Dec *d, char letter, uint32_t value, const char *what)
{
    if (F(letter) != value) {
        fail(d, "%s: %s = %u not known", usse_format_name[d->insn->format],
             what, F(letter));
    }
}

/*
 * SGX530: with "select" clear the count is a mask of the iterations to do. The
 * programs all have 1, the first one alone. (Seen by what they compute: two that
 * invert pa0 and then use pa1 would else invert that as well.)
 */
static void only_once(Dec *d, char select, char count)
{
    if (d->core == USSE_SGX530) {
        if ((select && F(select)) || F(count) != 1) {
            fail(d, "%s: repeat not known", usse_format_name[d->insn->format]);
        }
        d->insn->rep = REP_NONE;
        d->insn->count = 1;
    }
}

/* ---- operands ---- */

static const uint8_t identity[4] = { S_X, S_Y, S_Z, S_W };

/*
 * Finish an operand: "bits" is the width of its number, after doubling. The
 * last registers of the temporaries stand for the internal ones; the upper
 * half of the special bank for the global registers.
 */
static Operand finish(Dec *d, UsseBank bank, int index, unsigned n,
                      bool doubled, unsigned bits, Type type)
{
    Operand o = { .bank = bank, .type = type, .index = index,
                  .scale = doubled ? 2 : 1 };
    unsigned internals = doubled ? 8 : 4, limit = (1u << bits) - internals;

    memcpy(o.swz, identity, 4);
    if (bank == USSE_CONSTANT) {
        if (n & 0x40) {
            o.bank = USSE_GLOBAL;
        }
        o.num = n & 0x3f;
        return o;
    }
    if (bank == USSE_IMMEDIATE) {
        o.value = n;
        return o;
    }
    if (doubled) {
        n = (n << 1) & 0xff;
    }
    if (index) {
        static const UsseBank inner[] = { USSE_TEMP, USSE_OUTPUT, USSE_PRIMARY,
                                          USSE_SECONDARY_ATTR };

        if (bits != 7) {
            fail(d, "indexed operand in this format not known");
        }
        o.bank = inner[(n >> 5) & 3];
        o.num = n & 0x1f;
        return o;
    }
    o.num = n;
    if (bank == USSE_TEMP && n >= limit) {
        o.bank = USSE_INTERNAL;
        o.num = (n - limit) / (doubled ? 2 : 1);
        if (o.num > 2) {
            fail(d, "internal register i%d does not exist", o.num);
        }
    }
    return o;
}

static Operand dest(Dec *d, unsigned n, unsigned bank, unsigned ext,
                    bool doubled, unsigned bits, Type type)
{
    static const UsseBank banks[2][4] = {
        { USSE_TEMP, USSE_OUTPUT, USSE_PRIMARY, USSE_INDEXED_1 },
        { USSE_SECONDARY_ATTR, USSE_CONSTANT, USSE_INDEX, USSE_INDEXED_2 },
    };
    UsseBank b = banks[ext][bank];

    if (b == USSE_CONSTANT) {
        fail(d, "write to a special register");
    }
    if (b == USSE_INDEX) {      /* 1 and 2 in the code */
        if (n != 1 && n != 2) {
            fail(d, "index register %u does not exist", n);
        }
        return finish(d, b, 0, n - 1, false, bits, type);
    }
    return finish(d, b, b == USSE_INDEXED_1 ? 1 : b == USSE_INDEXED_2 ? 2 : 0,
                  n, doubled, bits, type);
}

static Operand src0(Dec *d, unsigned n, unsigned bank, unsigned ext,
                    bool doubled, unsigned bits, Type type)
{
    static const UsseBank banks[2][2] = {
        { USSE_TEMP, USSE_PRIMARY }, { USSE_OUTPUT, USSE_SECONDARY_ATTR },
    };

    Operand o = finish(d, banks[ext][bank], 0, n, doubled, bits, type);

    o.field = 1;
    return o;
}

static Operand src12(Dec *d, unsigned n, unsigned bank, unsigned ext,
                     bool doubled, unsigned bits, Type type)
{
    static const UsseBank banks[2][4] = {
        { USSE_TEMP, USSE_OUTPUT, USSE_PRIMARY, USSE_SECONDARY_ATTR },
        { USSE_INDEXED_1, USSE_CONSTANT, USSE_IMMEDIATE, USSE_INDEXED_2 },
    };
    UsseBank b = banks[ext][bank];

    return finish(d, b, b == USSE_INDEXED_1 ? 1 : b == USSE_INDEXED_2 ? 2 : 0,
                  n, doubled, bits, type);
}

static Operand src1(Dec *d, unsigned n, unsigned bank, unsigned ext,
                    bool doubled, unsigned bits, Type type)
{
    Operand o = src12(d, n, bank, ext, doubled, bits, type);

    o.field = 2;
    return o;
}

static Operand src2(Dec *d, unsigned n, unsigned bank, unsigned ext,
                    bool doubled, unsigned bits, Type type)
{
    Operand o = src12(d, n, bank, ext, doubled, bits, type);

    o.field = 3;
    return o;
}

static Operand internal(unsigned n, Type type)
{
    Operand o = { .bank = USSE_INTERNAL, .num = n, .type = type, .gpi = true,
                  .scale = 1 };

    memcpy(o.swz, identity, 4);
    return o;
}

static void modify(Operand *o, unsigned modifier)
{
    o->neg = modifier & 1;
    o->abs = modifier & 2;
}

/* "xyzw01Hh2": h is one half */
static void swizzle(Dec *d, Operand *o, const char *s)
{
    static const char names[] = "xyzw012h";

    for (int i = 0; i < 4; i++) {
        const char *at = s[i] ? strchr(names, s[i]) : NULL;

        if (!at) {
            fail(d, "swizzle not known");
            return;
        }
        o->swz[i] = at - names;
    }
}

/* channel 3 of the three-component ones is never read; it is given as x */
static const char *const vec4_standard[16] = {
    "xxxx", "yyyy", "zzzz", "wwww", "xyzw", "yzww", "xyzz", "xxyz",
    "xyxy", "xywz", "zxyw", "zwzw", "yzxz", "xxyy", "xzww", "xyz1",
};
static const char *const vec4_extended[16] = {
    "yzxw", "zwxy", "xzwy", "yyww", "wyzw", "wzwz", "xyzx", "zzww",
    "xwzx", "yyyx", "yyyz", "xzyw", "xxxy", "zyxw", "yyzz", "zzzy",
};
static const char *const vec3_standard[16] = {
    "xxxx", "yyyx", "zzzx", "wwwx", "xyzx", "yzwx", "xxyx", "xyxx",
    "yyxx", "yyzx", "zxyx", "xzyx", "yzxx", "zyxx", "zzyx", "xy1x",
};
static const char *const vec3_extended[16] = {
    "xyyx", "yxyx", "xxzx", "yxxx", "xy0x", "x10x", "000x", "111x",
    "hhhx", "222x", "x00x", "?", "?", "?", "?", "?",
};
static const char *const dual4_standard[16] = {
    "xxxx", "yyyy", "zzzz", "wwww", "xyzw", "yzww", "xyzz", "xxyz",
    "xyxy", "xywz", "zxyw", "zwzw", "0000", "hhhh", "1111", "2222",
};
static const char *const dual4_extended[16] = {
    "yzxw", "zwxy", "xzwy", "yyww", "wyzw", "wzwz", "xyzx", "zzww",
    "xwzx", "yyyx", "yyyz", "zwzw", "yzxz", "xxyy", "xzww", "xyz1",
};
static const char *const dual3_standard[16] = {
    "xxxx", "yyyx", "zzzx", "wwwx", "xyzx", "yzwx", "xxyx", "xyxx",
    "yyxx", "yyzx", "zxyx", "xzyx", "000x", "hhhx", "111x", "222x",
};
static const char *const dual3_extended[16] = {
    "xyyx", "yxyx", "xxzx", "yxxx", "xy0x", "x10x", "xzyx", "yzxx",
    "zyxx", "zzyx", "xy1x", "?", "?", "?", "?", "?",
};

static const char *vector_swizzle(bool four, bool extended, unsigned n)
{
    return four ? (extended ? vec4_extended : vec4_standard)[n]
                : (extended ? vec3_extended : vec3_standard)[n];
}

static const char *dual_swizzle(bool four, bool extended, unsigned n)
{
    return four ? (extended ? dual4_extended : dual4_standard)[n]
                : (extended ? dual3_extended : dual3_standard)[n];
}

/*
 * The channels that a 64-bit wide result writes: outside of the internal
 * registers x and y as F32; as F16 bit 0 stands for x and y, bit 2 for z and w.
 */
static uint8_t narrow_mask(const Operand *o, unsigned mask, bool half)
{
    if (o->bank == USSE_INTERNAL) {
        return mask;
    }
    if (half) {
        return (mask & 1 ? 3 : 0) | (mask & 4 ? 12 : 0);
    }
    return mask & 3;
}

/* ---- predicates ---- */

static Pred pred_extended(unsigned p)
{
    static const Pred t[8] = { P_ALWAYS, P_P0, P_P1, P_P2, P_P3, P_NOT0, P_NOT1,
                               P_PER_CHANNEL };

    return t[p];
}

static Pred pred_vector(unsigned p)
{
    static const Pred t[8] = { P_ALWAYS, P_P0, P_P1, P_P2, P_NOT0, P_NOT1,
                               P_NOT2, P_PER_CHANNEL };

    return t[p];
}

static Pred pred_short(unsigned p)
{
    static const Pred t[4] = { P_ALWAYS, P_P0, P_P1, P_NOT0 };

    return t[p];
}

/* ---- vectors of floats ---- */

static void decode_vmad2(Dec *d)
{
    static const char *const s0[8] = { "xxxx", "yyyy", "zzzz", "wwww", "xyzw",
                                       "yzxw", "xyww", "zwxy" };
    static const char *const s1[8] = { "xxxx", "yyyy", "zzzz", "wwww", "xyzw",
                                       "xyyz", "yyww", "wyzw" };
    static const char *const s2[8] = { "xxxx", "yyyy", "zzzz", "wwww", "xyzw",
                                       "xzww", "xxyz", "xyzz" };
    static const Pred preds[4] = { P_ALWAYS, P_P0, P_P1, P_P2 };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type t = F('d') ? T_F16 : T_F32;

    in->kind = K_FLOAT;
    in->pred = preds[F('p')];
    in->parts = 1;
    p->op = OP_MAD;
    p->nsrc = 3;
    p->dst = dest(d, F('h'), F('t'), 0, true, 7, t);
    p->src[0] = src0(d, F('l'), F('k'), 0, true, 7, t);
    p->src[1] = src1(d, F('q'), F('f'), F('b'), true, 7, t);
    p->src[2] = src2(d, F('u'), F('g'), F('a'), true, 7, t);
    swizzle(d, &p->src[0], s0[F('r') << 2 | F('j')]);
    swizzle(d, &p->src[1], s1[F('i') << 2 | F('z')]);
    swizzle(d, &p->src[2], s2[F('w')]);
    p->src[0].abs = F('c');
    modify(&p->src[1], F('m'));
    modify(&p->src[2], F('o'));
    p->mask = narrow_mask(&p->dst, F('e'), t == T_F16);
}

static void decode_vnmad(Dec *d)
{
    static const Op ops[8] = { OP_MUL, OP_ADD, OP_SUBFLR, OP_DSX, OP_DSY,
                               OP_MIN, OP_MAX, OP_DP };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type t = in->format == FMT_V16NMAD ? T_F16 : T_F32;
    unsigned s = F('z') | F('i') << 7 | F('c') << 9 | F('r') << 10;

    in->kind = K_FLOAT;
    in->pred = pred_vector(F('p'));
    in->parts = 1;
    p->op = ops[F('g')];
    p->nsrc = 2;
    p->dst = dest(d, F('f'), F('t'), F('d'), true, 7, t);
    p->src[0] = src1(d, F('h'), F('k'), F('b'), true, 7, t);
    p->src[1] = src2(d, F('j'), F('l'), F('a'), true, 7, t);
    modify(&p->src[0], F('m'));
    p->src[1].abs = F('o');
    for (int i = 0; i < 4; i++) {
        p->src[0].swz[i] = (s >> (3 * i)) & 7;
    }
    swizzle(d, &p->src[1], vec4_standard[F('w')]);
    p->mask = F('e');
    if (p->op == OP_DP) {
        p->read = 15;
    }
}

static Rep repeat_mode(unsigned r)
{
    static const Rep t[4] = { REP_EXTERNAL, REP_INTERNAL, REP_BOTH, REP_STEP };

    return t[r];
}

static void decode_vmad(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    bool four = F('o');

    in->kind = K_FLOAT;
    in->pred = pred_vector(F('p'));
    in->end = F('e');
    in->rep = repeat_mode(F('a'));
    in->count = F('t') + 1;
    in->parts = 1;
    p->op = OP_MAD;
    p->nsrc = 3;
    p->dst = dest(d, F('m'), F('k'), F('d'), true, 7, T_F32);
    p->src[0] = internal(F('l'), T_F32);
    p->src[1] = src1(d, F('B'), F('j'), F('r'), true, 7, T_F32);
    p->src[2] = internal(F('v'), T_F32);
    if (F('l') > 2 || F('v') > 2) {
        fail(d, "internal register i3 does not exist");
    }
    swizzle(d, &p->src[0], vector_swizzle(four, F('z'), F('q')));
    swizzle(d, &p->src[1], vector_swizzle(four, F('y'), F('A')));
    swizzle(d, &p->src[2], vector_swizzle(four, F('g'), F('u')));
    p->src[0].abs = F('i');
    p->src[0].neg = F('x');
    p->src[1].abs = F('b');
    p->src[1].neg = F('c');
    p->src[2].abs = F('h');
    p->src[2].neg = F('f');
    p->mask = F('w');
}

static void decode_vdp(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    bool four = F('o');
    static const char letters[] = "xyqm";

    in->kind = K_FLOAT;
    in->pred = pred_vector(F('p'));
    in->end = F('e');
    in->rep = repeat_mode(F('a'));
    in->count = F('t') + 1;
    in->parts = 1;
    p->op = OP_DP;
    p->nsrc = 2;
    p->read = four ? 15 : 7;
    p->dst = dest(d, F('j'), F('k'), F('d'), true, 7, T_F32);
    p->src[0] = src1(d, F('u'), F('h'), F('r'), true, 7, T_F32);
    p->src[1] = internal(F('i'), T_F32);
    if (F('i') > 2) {
        fail(d, "internal register i3 does not exist");
    }
    for (int i = 0; i < 4; i++) {
        p->src[0].swz[i] = F(letters[i]);
    }
    swizzle(d, &p->src[1], vector_swizzle(four, false, F('z')));
    p->src[0].neg = F('b');
    p->src[0].abs = F('f');
    p->src[1].abs = F('g');
    p->mask = F('w');
    if (F('c')) {
        fail(d, "VDP: result to clip plane %u not done", F('l'));
    }
}

static void decode_vcomp(Dec *d)
{
    static const Op ops[4] = { OP_RCP, OP_RSQ, OP_LOG, OP_EXP };
    static const Type types[4] = { T_F32, T_F16, T_C10, T_BAD };
    Insn *in = d->insn;
    Part *p = &in->part[0];

    in->kind = K_FLOAT;
    in->pred = pred_extended(F('p'));
    in->end = F('n');
    in->rep = REP_STEP;
    in->count = F('a') + 1;
    in->parts = 1;
    p->op = ops[F('b')];
    p->nsrc = 1;
    p->dst = dest(d, F('g'), F('t'), F('e'), true, 8, types[F('d')]);
    p->src[0] = src1(d, F('h'), F('k'), F('r'), true, 8, types[F('c')]);
    modify(&p->src[0], F('m'));
    memset(p->src[0].swz, F('f'), 4);
    p->mask = F('w');
}

/*
 * Two operations at once. One writes any register ("unified"), the other an
 * internal one; at most one source is unified. Which source is where depends
 * on how many the two have.
 */
enum { D_NONE, D_I0, D_I1, D_I2, D_U };

static const uint8_t *dual_layout(unsigned first, unsigned second,
                                  bool of_second, unsigned config)
{
    static const uint8_t one[4][3] = { { D_U }, { D_I0 }, { D_I1 }, { D_I2 } };
    static const uint8_t two[4][3] = { { D_U, D_I1 }, { D_I0, D_U },
                                       { D_I0, D_I1 } };
    static const uint8_t three[4][3] = {
        { D_U, D_I1, D_I2 }, { D_I0, D_U, D_I2 }, { D_I0, D_I1, D_U },
        { D_I0, D_I1, D_I2 } };
    static const uint8_t s11[4][3] = { { D_I0 }, { D_U }, { D_U }, { D_U } };
    static const uint8_t s12[4][3] = { { D_I0, D_I1 }, { D_U, D_I1 },
                                       { D_I0, D_U }, { D_I1, D_U } };
    static const uint8_t s13[4][3] = {
        { D_I0, D_I1, D_I2 }, { D_U, D_I1, D_I2 }, { D_I0, D_U, D_I2 },
        { D_I0, D_U, D_I1 } };
    static const uint8_t s21[4][3] = { { D_I0 }, { D_I1 }, { D_U } };
    static const uint8_t s22[4][3] = { { D_I0, D_I2 }, { D_I1, D_I2 },
                                       { D_I2, D_U } };
    static const uint8_t s31[4][3] = { { D_I0 }, { D_I1 }, { D_I2 }, { D_U } };
    const uint8_t (*t)[3] = NULL;

    if (!of_second) {
        t = first == 1 ? one : first == 2 ? two : three;
    } else if (first == 1) {
        t = second == 1 ? s11 : second == 2 ? s12 : s13;
    } else if (first == 2) {
        t = second == 1 ? s21 : second == 2 ? s22 : NULL;
    } else {
        t = second == 1 ? s31 : NULL;
    }
    return t && t[config][0] ? t[config] : NULL;
}

static void decode_vdual(Dec *d)
{
    static const struct {
        Op op;
        uint8_t sources;
        bool load, store;       /* of vectors */
    } ops[16] = {
        { OP_MAD, 3, true, true }, { OP_DP, 2, true, false },
        { OP_SSQ, 1, true, false }, { OP_MUL, 2, true, true },
        { OP_ADD, 2, true, true }, { OP_MOV, 1, true, true },
        { OP_RSQ, 1, false, false }, { OP_RCP, 1, false, false },
        { OP_MAD, 3, false, false }, { OP_ADD, 2, false, false },
        { OP_MUL, 2, false, false }, { OP_SUBFLR, 2, false, false },
        { OP_EXP, 1, false, false }, { OP_LOG, 1, false, false },
        { OP_NONE }, { OP_NONE },
    };
    static const Pred preds[4] = { P_ALWAYS, P_P0, P_NOT0, P_PER_CHANNEL };
    Insn *in = d->insn;
    bool four = F('c'), half = F('t'), first_unified = F('r');
    unsigned code[2] = { (!four && F('d')) << 3 | F('a'), F('l') << 3 | F('o') };
    Type t = half ? T_F16 : T_F32;
    unsigned mask = F('y') | (four && F('d')) << 3;
    unsigned first;

    in->kind = K_FLOAT;
    in->pred = preds[F('s')];
    in->parts = 2;
    if (!ops[code[0]].op || !ops[code[1]].op || !code[1]) {
        fail(d, "VDUAL: operations %u and %u not known", code[0], code[1]);
        return;
    }
    first = ops[code[0]].sources;
    for (int i = 0; i < 2; i++) {
        Part *p = &in->part[i];
        bool unified = first_unified == !i;
        const uint8_t *layout = dual_layout(first, ops[code[1]].sources, i,
                                            F('h'));

        if (!layout) {
            fail(d, "VDUAL: operands %u of operations %u and %u not known",
                 F('h'), code[0], code[1]);
            return;
        }
        p->op = ops[code[i]].op;
        p->nsrc = ops[code[i]].sources;
        if (unified) {
            bool v = ops[code[i]].store;

            p->dst = dest(d, F('b'), F('m'), 0, v, v ? 8 : 7, t);
            p->mask = v ? (half ? 15 : 3) : (half ? 3 : 1);
        } else {
            p->dst = internal(F('e'), t);
            p->mask = mask;
        }
        /*
         * The mask field goes with the internal result if the first operation
         * writes the unified register, else also with the internal one: the
         * unified one has none.
         */
        for (unsigned s = 0; s < p->nsrc; s++) {
            Operand *o = &p->src[s];
            bool v = ops[code[i]].load;

            switch (layout[s]) {
            case D_U:
                *o = src1(d, F('z'), F('f'), 0, v, v ? 8 : 7, t);
                swizzle(d, o, dual_swizzle(four, first < 2 && F('j'), F('u')));
                o->abs = first < 2 && F('q');
                o->neg = F('n');
                break;
            case D_I0:
                *o = internal(F('x'), t);
                swizzle(d, o, dual_swizzle(four, false, F('i')));
                break;
            case D_I1:
                *o = internal(F('v'), t);
                swizzle(d, o, dual_swizzle(four, F('p'), F('w')));
                o->neg = F('g');
                break;
            default:
                *o = internal(first >= 2 ? F('j') << 1 | F('q') : 2, t);
                break;
            }
            if (o->bank == USSE_INTERNAL && o->num > 2) {
                fail(d, "internal register i3 does not exist");
            }
        }
        if (p->op == OP_DP || p->op == OP_SSQ) {
            p->read = four ? 15 : 7;
        } else if (!ops[code[i]].load) {
            p->read = 1;
        }
    }
}

/* ---- moves, packing ---- */

static bool is_float(Type t)
{
    return t == T_F32 || t == T_F16 || t == T_C10;
}

static void decode_vmov(Dec *d)
{
    static const Type types[8] = { T_S8, T_S16, T_S32, T_C10, T_F16, T_F32,
                                   T_U8, T_U16 };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type t = types[F('o')];
    bool wide = is_float(t);
    unsigned bits = wide ? 7 : 6;

    in->kind = K_MOVE;
    in->pred = pred_extended(F('p'));
    in->rep = REP_STEP;
    in->count = F('a') + 1;
    in->parts = 1;
    p->op = OP_MOV;
    p->dst = dest(d, F('j'), F('l'), F('d'), wide, bits, t);
    p->src[1] = src1(d, F('u'), F('f'), F('c'), wide, bits, t);
    p->mask = !wide ? 1 : t == T_C10 ? F('h') :
              narrow_mask(&p->dst, F('h'), t == T_F16);
    if (wide) {
        swizzle(d, &p->src[1], vec4_standard[F('w')]);
    }
    switch (F('m')) {
    case 0:
        in->end = F('e');
        break;
    case 2:
        fail(d, "VMOVCU8 not done");
        break;
    case 1:
        in->conditional = true;
        in->test = F('t') << 1 | F('i');
        p->src[0] = src0(d, F('q'), F('k'), F('e'), wide, bits, t);
        p->src[2] = src2(d, F('v'), F('g'), F('b'), wide, bits, t);
        if (F('r')) {
            memcpy(p->src[0].swz, p->src[1].swz, 4);
        }
        memcpy(p->src[2].swz, p->src[1].swz, 4);
        break;
    default:
        fail(d, "VMOV: kind 3 not known");
    }
}

/*
 * SGX530 only: a register to a register, or one of two after a look at a third.
 * How the fields are known: the driver has 14 raster operations of two pictures,
 * and those that give the source and the target as they are, 0xcc and 0xaa, are
 * this instruction alone with pa0 and with pa1. For a colour key it has a program
 * that leaves (pixel ^ key) & mask in r0 and ends with this one and t = 3; the
 * picture that shows where the key is found is source 1, the other one source 2.
 */
static void decode_movc(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];

    in->kind = K_MOVE;
    in->end = F('e');
    in->parts = 1;
    p->op = OP_MOV;
    p->mask = 1;
    p->dst = dest(d, F('u'), F('f'), F('d'), false, 7, T_S32);
    p->src[1] = src1(d, F('o'), F('g'), F('c'), false, 7, T_S32);
    if (F('t') == 3) {
        in->conditional = true;     /* in->test 0: == 0 */
        p->src[0] = src0(d, F('q'), F('k'), 0, false, 7, T_S32);
        p->src[2] = src2(d, F('v'), F('j'), F('x'), false, 7, T_S32);
    } else {
        need(d, 't', 0, "test");
    }
}

static void decode_vpck(Dec *d)
{
    static const Type types[8] = { T_U8, T_S8, T_O8, T_U16, T_S16, T_F16, T_F32,
                                   T_C10 };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type from = types[F('f')], to = types[F('t')];
    unsigned mask = F('m'), n = F('q');
    uint8_t s[4];

    in->kind = K_PACK;
    in->pred = pred_extended(F('p'));
    in->end = F('e');
    in->rep = REP_STEP;
    in->count = F('a') + 1;
    in->scale = F('h');
    in->parts = 1;
    p->op = OP_MOV;
    p->mask = mask;
    if ((from == T_C10 || to == T_C10) && !in->scale) {
        fail(d, "VPCK: C10 without scaling not known");
        return;
    }
    if (from == T_O8 || to == T_O8 ||
        (from == T_C10 && !is_float(to)) || (to == T_C10 && !is_float(from))) {
        fail(d, "VPCK: %u to %u not known", F('f'), F('t'));
        return;
    }
    p->dst = dest(d, F('g'), F('b'), F('d'), false, 7, to);
    if (!is_float(from)) {
        n = n << 1 | F('v');
    }
    p->src[0] = src1(d, n, F('k'), F('r'), is_float(from), 7, from);
    s[0] = F('x') | (from == T_F32 ? F('v') : F('w') & 1) << 1;
    s[1] = F('i');
    s[2] = F('j');
    s[3] = F('o');
    /*
     * F32: source 1 holds x and y, source 2 z and w. The second one has no
     * meaning if it is an immediate.
     */
    if (from == T_F32) {
        p->src[1] = src2(d, F('w'), F('l'), F('c'), true, 7, from);
        in->pair = p->src[1].bank != USSE_IMMEDIATE;
    }
    /*
     * Between floats, or with scaled bytes, a channel takes its own selector.
     * Otherwise the channels written take the selectors in turn; with bytes
     * and all four written, the first two selectors twice.
     */
    if ((is_float(from) && is_float(to)) ||
        (in->scale && (from == T_U8 || to == T_U8))) {
        memcpy(p->src[0].swz, s, 4);
    } else {
        int taken = 0;

        for (int i = 0; i < 4; i++) {
            if (mask & (1 << i)) {
                bool turns = (from == T_U8 || to == T_U8) && mask == 15;

                p->src[0].swz[i] = turns ? s[i % 2] : s[taken++];
            }
        }
    }
    /*
     * SGX530: registers hold one float, the mask counts bytes of the destination.
     * One form is seen, the index of a palette as a coordinate: byte / 255.
     */
    if (d->core == USSE_SGX530) {
        only_once(d, 'u', 'a');
        if (from != T_U8 || to != T_F32 || !in->scale || mask != 15) {
            fail(d, "VPCK: %u to %u not known", F('f'), F('t'));
        }
        p->mask = 1;
    }
}

/* ---- tests ---- */

static void decode_test(Dec *d)
{
    static const Op floats[16] = {
        [2] = OP_ADD, [3] = OP_SUBFLR, [4] = OP_RCP, [5] = OP_RSQ, [6] = OP_LOG,
        [7] = OP_EXP, [8] = OP_DP, [9] = OP_MIN, [10] = OP_MAX, [11] = OP_DSX,
        [12] = OP_DSY, [13] = OP_MUL, [14] = OP_SUB,
    };
    static const struct { Op op; Type type; } ints[2][16] = { {
        [6] = { OP_IADD, T_S16 }, [7] = { OP_ISUB, T_S16 },
        [8] = { OP_IMUL, T_S16 }, [9] = { OP_IADD, T_U16 },
        [10] = { OP_ISUB, T_U16 }, [11] = { OP_IMUL, T_U16 },
        [12] = { OP_IADD, T_S32 }, [13] = { OP_IADD, T_U32 },
        [14] = { OP_ISUB, T_S32 }, [15] = { OP_ISUB, T_U32 },
    }, {
        [0] = { OP_IADD, T_S8 }, [1] = { OP_ISUB, T_S8 },
        [2] = { OP_IADD, T_U8 }, [3] = { OP_ISUB, T_U8 },
        [4] = { OP_IMUL, T_S8 }, [5] = { OP_FPMUL, T_U8 },
        [6] = { OP_IMUL, T_U8 }, [7] = { OP_FPADD, T_U8 },
        [8] = { OP_FPSUB, T_U8 },
    } };
    static const Op bits[16] = {
        [0] = OP_AND, [1] = OP_OR, [2] = OP_XOR, [3] = OP_SHL, [4] = OP_SHR,
        [5] = OP_ROL, [7] = OP_ASR,
    };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    bool to_mask = in->format == FMT_VTSTMSK;
    unsigned select = F('l'), op = to_mask ? F('g') : F('u');
    unsigned full = to_mask ? F('e') : F('a');
    bool v = select == 0;
    unsigned width = v ? 8 : 7;
    Type t;

    in->kind = to_mask ? K_TESTMASK : K_TEST;
    in->pred = pred_extended(F('p'));
    in->parts = 1;
    if (v) {
        p->op = floats[op];
        t = full ? T_F32 : T_F16;
    } else if (select == 3) {
        p->op = bits[op];
        t = T_U32;
    } else {
        p->op = ints[select - 1][op].op;
        t = ints[select - 1][op].type;
    }
    if (!p->op) {
        fail(d, "test operation %u of unit %u not known", op, select);
        return;
    }
    p->nsrc = 2;
    if (to_mask) {
        p->dst = dest(d, F('f'), F('b'), F('d'), v, width, t);
        p->src[0] = src1(d, F('h'), F('n'), F('r'), v, width, t);
        p->src[1] = src2(d, F('j'), F('k'), F('c'), v, width, t);
        p->src[0].neg = F('t');
        in->tst.mask_type = F('a');
        in->tst.write = F('w');
        if (!F('w') || F('a') == 3 || F('u')) {
            fail(d, "VTSTMSK: write %u, type %u, repeat %u not known", F('w'),
                 F('a'), F('u'));
        }
        if (!v && F('a')) {
            fail(d, "VTSTMSK: mask type %u of integers not known", F('a'));
        }
    } else {
        p->src[0] = src1(d, F('j'), F('k'), F('c'), v, width, t);
        p->src[1] = src2(d, F('q'), F('f'), F('e'), v, width, t);
        p->src[0].neg = F('r');
        in->tst.channel = F('h');
        in->tst.pdst = F('n');
        in->tst.write = F('w');
        if (F('h') > 3) {
            fail(d, "VTST: test of several channels (%u) not known", F('h'));
        }
        if (F('t')) {
            fail(d, "VTST: repeated");
        }
        if (F('w')) {
            p->dst = dest(d, F('g'), F('b'), F('d'), v, width, t);
            p->mask = 1u << F('h');
        } else {
            unused(d, "dbg");
        }
    }
    if (F('v')) {
        memset(p->src[1].swz, S_X, 4);
    }
    if (p->op == OP_DP) {
        p->read = 15;
    }
    in->tst.zero = F('z');
    in->tst.sign = F('i');
    in->tst.both = F('m');
    if (F('z') == 3 || F('i') == 3) {
        fail(d, "test of zero %u, sign %u not known", F('z'), F('i'));
    }
}

/* ---- bits and integers ---- */

static void decode_vbw(Dec *d)
{
    static const Op ops[8][2] = {
        [2] = { OP_AND, OP_OR }, [3] = { OP_XOR, OP_XOR },
        [4] = { OP_SHL, OP_ROL }, [5] = { OP_SHR, OP_ASR },
    };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type t = F('w') ? T_U16 : T_U32;
    unsigned turn = F('t');

    in->kind = K_BITS;
    in->pred = pred_extended(F('p'));
    in->end = F('e');
    in->rep = REP_STEP;
    in->count = F('a') + 1;
    in->parts = 1;
    only_once(d, 'r', 'a');
    p->op = ops[F('o')][F('b')];
    p->nsrc = 2;
    p->mask = 1;
    if (!p->op || (p->op == OP_XOR && F('b'))) {
        fail(d, "bitwise operation %u.%u not known", F('o'), F('b'));
        return;
    }
    /* 'r' is set in the driver's own programs, clear in compiled ones; the
     * count means the same in both */
    p->dst = dest(d, F('j'), F('k'), F('d'), false, 7, t);
    p->src[0] = src1(d, F('m'), F('f'), F('c'), false, 7, t);
    p->src[1] = src2(d, F('q'), F('g'), F('x'), false, 7, t);
    if (p->src[1].bank == USSE_IMMEDIATE) {
        uint32_t v = F('q') | F('l') << 7 | F('h') << 14;

        if (t == T_U16) {
            turn &= 15;
            v = ((v << turn) | (v >> (16 - turn))) & 0xffff;
        } else if (turn) {
            v = v << turn | v >> (32 - turn);
        }
        if (F('i')) {
            v = ~v & (t == T_U16 ? 0xffff : 0xffffffff);
        }
        p->src[1].value = v;
    } else {
        if (turn || F('l') || F('h')) {
            fail(d, "bitwise: rotated or masked register not done");
        }
        p->src[1].neg = F('i');         /* here: inverted */
    }
}

/*
 * The SOP instructions work on U8x4. The top bit of a register number selects
 * C10x4 instead. (Measured: a program that has just packed C10 into pa2 reads
 * it as 66; image programs read their C10 iterator as 64.)
 */
static void select_c10(Dec *d, Operand *o)
{
    if (o->bank == USSE_INTERNAL || o->bank == USSE_CONSTANT ||
        o->bank == USSE_GLOBAL || o->bank == USSE_IMMEDIATE || o->index) {
        fail(d, "SOP: operand bank not done");
    } else if (o->num & 0x40) {
        o->num &= 0x3f;
        o->type = T_C10;
    }
}

/*
 * Once the factors are known. Minimum and maximum take the sources themselves,
 * as the blend equations of OpenGL do: the driver's sixteen programs for the
 * colour masks are all "s1 * 0 max s1 * 0" and have to give s1. An operand that
 * counts for nothing may be in any bank: the driver leaves zeros there.
 */
static void finish_sop(Dec *d)
{
    Part *p = &d->insn->part[0];
    bool read[3] = { false };

    for (int half = 0; half < 2; half++) {
        SopHalf *h = half ? &d->insn->alpha : &d->insn->colour;

        if (!(p->mask & (half ? 8 : 7))) {
            continue;
        }
        for (int n = 0; n < 2; n++) {
            SopTerm *t = &h->term[n];

            if (h->op >= 2) {
                if (t->factor != F_ZERO) {
                    fail(d, "SOP: minimum or maximum with a factor not known");
                }
                t->complement = true;
            }
            if (t->factor != F_ZERO) {
                read[(t->factor - F_SRC0) % 3] = true;
            }
            read[n + 1] |= t->factor != F_ZERO || t->complement;
        }
    }
    select_c10(d, &p->dst);
    for (int n = 0; n < 3; n++) {
        if (!read[n]) {
            p->src[n] = (Operand) { .bank = USSE_IMMEDIATE, .type = T_U8 };
        } else {
            select_c10(d, &p->src[n]);
        }
    }
}

static void decode_sop2(Dec *d)
{
    static const Factor colour[8] = { F_ZERO, F_SRC1, F_SRC2, F_SRC1A, F_SRC2A };
    static const Factor alpha[4] = { F_ZERO, F_SRC1A, F_SRC2A };
    Insn *in = d->insn;
    Part *p = &in->part[0];

    in->kind = K_SOP;
    in->pred = pred_short(F('p'));
    in->end = F('e');
    in->rep = REP_STEP;
    in->count = F('o') + 1;
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 15;
    p->dst = dest(d, F('q'), F('t'), F('d'), false, 7, T_U8);
    p->src[1] = src1(d, F('z'), F('k'), F('r'), false, 7, T_U8);
    p->src[2] = src2(d, F('A'), F('j'), F('b'), false, 7, T_U8);
    if (F('g') > 4 || F('h') > 4 || F('a') > 2 || F('l') > 2) {
        fail(d, "SOP2: factors %u %u, %u %u not known", F('g'), F('h'), F('a'),
             F('l'));
    }
    in->colour = (SopHalf) { { { colour[F('g')], F('c') },
                               { colour[F('h')], F('m') } }, F('v') };
    in->alpha = (SopHalf) { { { alpha[F('a')], F('f') },
                              { alpha[F('l')], F('i') } }, F('w') };
    in->complement1[0] = F('u');
    in->complement1[1] = F('x');
    if (d->core == USSE_SGX530) {
        need(d, 'o', 0, "repeat");
    }
    need(d, 'y', 0, "destination modifier");
    finish_sop(d);
}

static Factor sop_factor(Dec *d, unsigned n)
{
    static const Factor t[8] = { F_ZERO, F_ZERO, F_SRC1, F_SRC1A, F_SRC0,
                                 F_SRC0A, F_SRC2, F_SRC2A };

    if (n == 1) {
        fail(d, "SOP: saturated alpha factor not done");
    }
    return t[n];
}

static Factor alpha_of(Factor f)
{
    return f == F_ZERO || f >= F_SRC0A ? f : f + (F_SRC0A - F_SRC0);
}

static void decode_sop2m(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    unsigned mask = F('w');
    Factor a = sop_factor(d, F('l')), b = sop_factor(d, F('f'));

    in->kind = K_SOP;
    in->pred = pred_short(F('p'));
    in->end = F('e');
    in->parts = 1;
    p->nsrc = 3;
    p->mask = mask >> 1 | (mask & 1) << 3;      /* bit 0 is w */
    p->dst = dest(d, F('u'), F('t'), F('d'), false, 7, T_U8);
    p->src[1] = src1(d, F('h'), F('k'), F('r'), false, 7, T_U8);
    p->src[2] = src2(d, F('i'), F('g'), F('b'), false, 7, T_U8);
    if (F('l') == 4 || F('l') == 5 || F('f') == 4 || F('f') == 5) {
        fail(d, "SOP2M: factors %u, %u not known", F('l'), F('f'));
    }
    in->colour = (SopHalf) { { { a, F('m') }, { b, F('o') } }, F('c') };
    in->alpha = (SopHalf) { { { alpha_of(a), F('m') },
                              { alpha_of(b), F('o') } }, F('a') };
    finish_sop(d);
}

static void decode_sop3(Dec *d)
{
    static const Factor alpha[4] = { F_ZERO, F_SRC0A, F_SRC1A, F_SRC2A };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Factor a = sop_factor(d, F('h')), b = sop_factor(d, F('i'));

    in->kind = K_SOP;
    in->pred = pred_short(F('p'));
    in->end = F('e');
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 15;
    p->dst = dest(d, F('u'), F('t'), F('d'), false, 7, T_U8);
    p->src[0] = src0(d, F('v'), F('k'), 0, false, 7, T_U8);
    p->src[1] = src1(d, F('w'), F('j'), F('r'), false, 7, T_U8);
    p->src[2] = src2(d, F('x'), F('q'), F('b'), false, 7, T_U8);
    in->colour = (SopHalf) { { { a, F('c') }, { b, F('m') } }, F('o') };
    in->alpha = (SopHalf) { { { alpha[F('l')], F('a') },
                              { alpha_of(b), F('m') } }, F('g') };
    if (d->core == USSE_SGX530 && !F('o') && F('g') == 2 && F('l') == 1 &&
        !F('a') && F('i') == 4 && !F('m')) {
        /*
         * Alpha operation 2 is seen in one program, which multiplies a picture
         * (source 0) that has its alpha in its colours by a constant alpha (source
         * 2), before it is put over the target (source 1). For that the alpha has
         * to become s0.w * s2.w: which of the two factors, that are both s0.w, is
         * left out or how they are combined cannot be told from it. So this
         * combination of fields alone is accepted.
         */
        in->alpha.term[0] = (SopTerm) { F_ZERO, false };
        in->alpha.op = 0;
    } else if (F('o') > 1 || F('g') > 1) {
        fail(d, "SOP3: operations %u, %u not known", F('o'), F('g'));
    }
    finish_sop(d);
    need(d, 'f', 0, "destination modifier");
}

static void decode_i8mad(Dec *d)
{
    static const char modifiers[] = "cmolfghueijk";
    Insn *in = d->insn;
    Part *p = &in->part[0];

    in->kind = K_IMA8;
    in->pred = pred_short(F('p'));
    in->end = F('a');
    in->rep = REP_STEP;
    in->count = F('t') + 1;
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 15;
    p->dst = dest(d, F('y'), F('v'), F('d'), false, 7, T_U8);
    p->src[2] = src0(d, F('z'), F('q'), 0, false, 7, T_U8);
    p->src[0] = src1(d, F('A'), F('w'), F('r'), false, 7, T_U8);
    p->src[1] = src2(d, F('B'), F('x'), F('b'), false, 7, T_U8);
    for (const char *m = modifiers; *m; m++) {
        need(d, *m, 0, "modifier");
    }
    fail(d, "I8MAD not done");
}

static void decode_i16mad(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    bool sign = F('m') >= 2;
    Type t = sign ? T_S16 : T_U16;

    /* source 0 * source 1 + source 2; low half of the destination */
    in->kind = K_IMA16;
    in->pred = pred_short(F('p'));
    in->end = F('b');
    in->rep = REP_STEP;
    in->count = F('t') + 1;
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 1;
    p->dst = dest(d, F('u'), F('i'), F('d'), false, 7, t);
    p->src[0] = src0(d, F('v'), F('g'), 0, false, 7, t);
    p->src[1] = src1(d, F('w'), F('j'), F('c'), false, 7, t);
    p->src[2] = src2(d, F('x'), F('q'), F('k'), false, 7, t);
    in->ima.saturate = F('m') & 1;
    if (F('o') > 1 || F('f') > 1) {
        fail(d, "I16MAD: source formats %u, %u not known", F('o'), F('f'));
    }
    if (F('o')) {
        p->src[1].type = sign ? T_S8 : T_U8;
        in->ima.half[1] = F('e');
    }
    if (F('f')) {
        p->src[2].type = sign ? T_S8 : T_U8;
        in->ima.half[2] = F('l');
    }
    if ((F('e') && !F('o')) || (F('l') && !F('f'))) {
        fail(d, "I16MAD: upper byte without a byte source");
    }
    need(d, 'a', 0, "abs");
    need(d, 'r', 0, "source 2 negated");
    need(d, 'h', 0, "shift");
}

static void decode_i32mad(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    bool sign = F('i');
    Type half = sign ? T_S16 : T_U16;

    in->kind = K_IMA32;
    in->pred = pred_short(F('p'));
    in->end = F('e');
    in->rep = REP_STEP;
    in->count = F('t') + 1;
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 1;
    p->dst = dest(d, F('l'), F('g'), F('d'), false, 7, sign ? T_S32 : T_U32);
    p->src[0] = src0(d, F('m'), F('k'), 0, false, 7, half);
    p->src[1] = src1(d, F('o'), F('h'), F('b'), false, 7, half);
    p->src[2] = src2(d, F('q'), F('j'), F('a'), false, 7,
                      F('y') == 2 ? p->dst.type : half);
    in->ima.half[0] = F('s');
    in->ima.half[1] = F('r');
    in->ima.half[2] = F('c');
    if ((F('y') != 0 && F('y') != 2) || (F('y') == 2 && F('c'))) {
        fail(d, "I32MAD: source 2 type %u not known", F('y'));
    }
    need(d, 'f', 0, "saturation");
}

static void decode_i32mad2(Dec *d)
{
    Insn *in = d->insn;
    Part *p = &in->part[0];
    Type t = F('i') ? T_S32 : T_U32;

    in->kind = K_IMA32;
    in->pred = pred_extended(F('p'));
    in->end = F('e');
    in->rep = REP_STEP;
    in->count = F('o') + 1;
    in->parts = 1;
    p->nsrc = 3;
    p->mask = 1;
    p->dst = dest(d, F('j'), F('t'), F('d'), false, 7, t);
    p->src[0] = src0(d, F('l'), F('k'), F('b'), false, 7, t);
    p->src[1] = src1(d, F('m'), F('f'), F('r'), false, 7, t);
    p->src[2] = src2(d, F('q'), F('h'), F('c'), false, 7, t);
    p->src[1].neg = F('g');
    p->src[2].neg = F('a');
    in->ima.sn = F('s');
    if (F('s') > 1) {
        fail(d, "I32MAD2: step %u not known", F('s'));
    }
}

/* ---- the rest ---- */

static void decode_smp(Dec *d)
{
    static const Type types[4] = { T_F32, T_F16, T_C10, T_BAD };
    Insn *in = d->insn;
    Part *p = &in->part[0];

    in->kind = K_SAMPLE;
    in->pred = pred_extended(F('p'));
    in->parts = 1;
    p->nsrc = 3;
    p->dst = finish(d, F('t') ? USSE_PRIMARY : USSE_TEMP, 0, F('o'), false, 7,
                    T_U32);
    p->src[0] = src0(d, F('q'), F('k'), F('r'), true, 8, types[F('g')]);
    p->src[1] = src1(d, F('u'), F('i'), F('c'), true, 8, T_U32);
    p->src[2] = src2(d, F('v'), F('j'), F('e'), true, 8, types[F('g')]);
    in->smp.dim = F('d') + 1;
    in->smp.lod = F('l');
    if (!F('l')) {
        p->nsrc = 2;            /* and src[2] is any bank */
        p->src[2] = (Operand) { .bank = USSE_IMMEDIATE, .type = T_U32 };
    }
    in->smp.mode = F('b');
    in->smp.convert = F('f');
    if (F('g') > 1) {
        fail(d, "SMP: coordinate type %u not done", F('g'));
    }
    if (d->core == USSE_SGX530) {
        /*
         * Seen once, for a palette: r0 and r1 are the place, the state is at sa0,
         * the texel goes to r0. All numbers are 0: whether they count in ones or
         * in twos, as on the SGX544, does not show.
         */
        only_once(d, 0, 'a');
        if (F('g') || F('f') || F('l') || F('b') || F('d') != 1 || F('o') ||
            F('q') || F('u')) {
            fail(d, "SMP: form not known");
        }
    } else if (F('b') || F('d') != 1 || F('f') == 1 || F('a')) {
        fail(d, "SMP: mode %u, dimension %u, conversion %u, count %u not done",
             F('b'), F('d') + 1, F('f'), F('a'));
    }
    if (F('m')) {
        fail(d, "SMP: minimum packing not known");
    }
}

static void decode_ldst(Dec *d)
{
    static const Type types[4] = { T_U32, T_U16, T_U8, T_BAD };
    Insn *in = d->insn;
    Part *p = &in->part[0];
    unsigned op = F('o');

    in->kind = op == 1 ? K_LOAD : K_STORE;
    in->pred = pred_extended(F('p'));
    in->parts = 1;
    p->nsrc = 3;
    if (op != 1 && op != 2) {
        fail(d, "instruction not known");
        return;
    }
    p->dst = finish(d, F('t') ? USSE_PRIMARY : USSE_TEMP, 0, F('v'), false, 7,
                    T_U32);
    p->src[0] = src0(d, F('w'), F('h'), F('r'), false, 7, T_U32);
    p->src[1] = src1(d, F('x'), F('q'), F('b'), false, 7, T_U32);
    p->src[2] = src2(d, F('z'), F('u'), F('a'), false, 7, T_U32);
    p->dst.type = types[F('f')];
    in->mem.elements = F('k') + 1;
    in->mem.mode = F('e');
    in->mem.step = F('d');
    in->mem.range = F('g');
    in->mem.decrement = F('i');
}

static void decode_special(Dec *d)
{
    static const Pred kills[4] = { P_ALWAYS, P_NOT0, P_NOT1, P_P0 };
    Insn *in = d->insn;
    Part *p = &in->part[0];

    switch (in->format) {
    case FMT_PHAS:
        in->kind = K_PHASE;
        in->end = F('e');
        in->phase.rate = F('a') << 1 | F('t');
        in->phase.wait = F('w');
        in->phase.temps = F('p');
        in->phase.next = F('x') << 14 | F('o') << 7 | F('d');
        if (!F('i') || F('r') || F('c') || F('b') || F('n') || F('s')) {
            fail(d, "PHAS: form not known");
        }
        /* rates above 1 are not in the captures; "mode" (its name is all that
         * Vita3K has) is, in the only program there with branches */
        unused(d, "am");
        break;
    case FMT_NOP:
        in->kind = K_NOP;
        in->end = F('e');
        break;
    case FMT_WDF:
        /*
         * "Wait for the data fence": seen three times, always between SMP or
         * LD and the first use of what they fetch. Here they are done at once.
         */
        in->kind = K_NOP;
        break;
    case FMT_BR:
        in->kind = K_BRANCH;
        in->pred = pred_extended(F('p'));
        in->jump = F('o');
        if (in->jump & 0x80000) {
            in->jump -= 0x100000;
        }
        in->link = F('a');
        if (!F('r') || F('a') || F('i') || F('l') || F('b') || F('e')) {
            fail(d, "BR: form not known");
        }
        break;
    case FMT_SMLSI:
        in->kind = K_NOP;
        in->sets_step = true;
        for (int i = 0; i < 4; i++) {
            in->set.swizzle[i] = F("drci"[i]);
            in->set.increment[i] = F("eabf"[i]);
        }
        break;
    case FMT_SMBO:
        in->kind = K_NOP;
        in->sets_base = true;
        for (int i = 0; i < 4; i++) {
            in->set.base[i] = F("dsrc"[i]);
        }
        break;
    case FMT_KILL:
        in->kind = K_KILL;
        in->pred = kills[F('p')];
        break;
    case FMT_LIMM:
        in->kind = K_LIMM;
        in->pred = pred_extended(F('p'));
        in->end = F('e');
        in->parts = 1;
        in->imm = F('v') | F('m') << 21 | F('i') << 26;
        p->mask = 1;
        p->dst = dest(d, F('u'), F('t'), F('d'), false, 7, T_U32);
        break;
    case FMT_DEPTHF:
        in->kind = K_DEPTH;
        in->pred = pred_short(F('p'));
        in->end = F('e');
        in->parts = 1;
        p->nsrc = 1;
        p->src[0] = src0(d, F('h'), F('a'), F('r'), true, 7, T_F32);
        if (F('t') || F('f')) {
            fail(d, "DEPTHF: two-sided %u, feedback %u not known", F('t'),
                 F('f'));
        }
        break;
    default:
        in->kind = K_EMIT;
        in->end = F('e');
        in->emit = F('t');
        in->emit_flags = F('?') << 7 | F('m');
        if (in->emit) {
            unused(d, "?");     /* of target 0 they are what is emitted */
        }
        in->parts = 1;
        p->nsrc = 3;
        p->src[0] = src0(d, F('h'), F('a'), F('r'), true, 8, T_U32);
        p->src[1] = src1(d, F('i'), F('k'), F('c'), true, 8, T_U32);
        p->src[2] = src2(d, F('j'), F('d'), F('b'), true, 8, T_U32);
        break;
    }
}

bool usse_decode(uint32_t address, uint64_t code, Insn *in, char reason[160])
{
    return usse_decode_core(USSE_SGX544, address, code, in, reason);
}

/*
 * The formats that the SGX530 has in common with the SGX544, as far as its
 * driver's programs for 2D show it: what they are to do is known from the
 * interface that offers them (raster operations by number, colour keys, blending),
 * and is what these formats say, field by field. Its other opcodes, among them all
 * vectors of floats, mean something else or are not known.
 */
static bool in_sgx530(int format)
{
    switch (format) {
    case FMT_MOVC: case FMT_VPCK: case FMT_VBW: case FMT_SOP2: case FMT_SOP2M:
    case FMT_SOP3: case FMT_SMP: case FMT_NOP: case FMT_WDF: case FMT_LIMM:
        return true;
    default:
        return false;
    }
}

bool usse_decode_core(UsseCore core, uint32_t address, uint64_t code, Insn *in,
                      char reason[160])
{
    Dec dec = { .core = core, .code = code, .insn = in, .reason = reason };
    Dec *d = &dec;
    int f, end = core == USSE_SGX530 ? FMT_ALL : FMT_COUNT;

    memset(in, 0, sizeof(*in));
    in->address = address;
    in->code = code;
    in->count = 1;
    in->moe = MOE_RESET;
    for (f = 0; f < end && !((core == USSE_SGX544 || in_sgx530(f)) &&
                             matches(code, usse_format_bits[f])); f++) {
    }
    if (f == end) {
        snprintf(reason, 160, "instruction not known");
        return false;
    }
    in->format = f;
    d->bits = usse_format_bits[f];
    switch (in->format) {
    case FMT_VMAD2:
        decode_vmad2(d);
        break;
    case FMT_V32NMAD:
    case FMT_V16NMAD:
        decode_vnmad(d);
        break;
    case FMT_VMAD:
        decode_vmad(d);
        break;
    case FMT_VDP:
        decode_vdp(d);
        break;
    case FMT_VDUAL:
        decode_vdual(d);
        break;
    case FMT_VCOMP:
        decode_vcomp(d);
        break;
    case FMT_VMOV:
        decode_vmov(d);
        break;
    case FMT_MOVC:
        decode_movc(d);
        break;
    case FMT_VPCK:
        decode_vpck(d);
        break;
    case FMT_VTST:
    case FMT_VTSTMSK:
        decode_test(d);
        break;
    case FMT_VBW:
        decode_vbw(d);
        break;
    case FMT_SOP2:
        decode_sop2(d);
        break;
    case FMT_SOP2M:
        decode_sop2m(d);
        break;
    case FMT_SOP3:
        decode_sop3(d);
        break;
    case FMT_I8MAD:
        decode_i8mad(d);
        break;
    case FMT_I16MAD:
        decode_i16mad(d);
        break;
    case FMT_I32MAD:
        decode_i32mad(d);
        break;
    case FMT_I32MAD2:
        decode_i32mad2(d);
        break;
    case FMT_SMP:
        decode_smp(d);
        break;
    case FMT_LDST:
        decode_ldst(d);
        break;
    default:
        decode_special(d);
        break;
    }
    unused(d, usse_format_unknown[f]);
    if (reserved(code, d->bits)) {
        fail(d, "%s: reserved bits set", usse_format_name[f]);
    }
    for (unsigned i = 0; i < in->parts; i++) {
        for (unsigned s = 0; s < in->part[i].nsrc; s++) {
            for (int c = 0; c < 4; c++) {
                if (in->part[i].src[s].swz[c] >= S_BAD) {
                    fail(d, "swizzle not known");
                }
            }
        }
    }
    return !d->bad;
}

static bool refuse(char reason[160], const char *what)
{
    snprintf(reason, 160, "%s", what);
    return false;
}

static bool operand_known(const Insn *in, const Operand *o, bool written,
                          char reason[160])
{
    if (o->type == T_BAD) {
        return refuse(reason, "type of an operand not known");
    }
    if (o->bank == USSE_GLOBAL) {
        return refuse(reason, "global register not known");
    }
    if (o->bank == USSE_INTERNAL) {
        if (o->type != T_F32 && o->type != T_F16 && o->type != T_U32 &&
            o->type != T_S32) {
            return refuse(reason, "type of an internal register not done");
        }
        for (unsigned i = 0; i < in->count; i++) {
            if ((unsigned)(o->num + usse_step(in, o, i)) > 2) {
                return refuse(reason, "internal register beyond i2");
            }
        }
        return true;
    }
    if (is_float(o->type) && o->bank == USSE_IMMEDIATE) {
        return refuse(reason, "immediate as a float not known");
    }
    if (o->type == T_C10 && o->bank == USSE_CONSTANT) {
        return refuse(reason, "constant as C10 not known");
    }
    if (o->bank == USSE_INDEX && (!written || o->type == T_U8 ||
                                  is_float(o->type) || in->count > 1 ||
                                  in->part[0].mask != 1)) {
        return refuse(reason, "this use of an index register not known");
    }
    return true;
}

/* zero and sign tests that can be read in only one way */
static bool test_known(const Insn *in)
{
    static const bool ok[3][3][2] = {   /* zero, sign, both */
        { { true, true }, { false, true }, { false, true } },
        { { false, true }, { true, false }, { true, false } },
        { { false, true }, { false, true }, { false, true } },
    };

    return ok[in->tst.zero][in->tst.sign][in->tst.both];
}

bool usse_supported(const Insn *in, char reason[160])
{
    const Part *p = &in->part[0];
    bool vector = in->parts && is_float(p->src[0].type);

    for (unsigned i = 0; i < in->parts; i++) {
        const Part *q = &in->part[i];
        bool all = in->kind == K_PACK || in->kind == K_MOVE;

        if ((q->mask || in->kind == K_TESTMASK || in->kind == K_SAMPLE) &&
            !operand_known(in, &q->dst, true, reason)) {
            return false;
        }
        for (unsigned s = 0; s < (all ? 3 : q->nsrc); s++) {
            if ((!all || q->src[s].field) &&
                !(in->kind == K_PACK && s == 1 && !in->pair) &&
                !operand_known(in, &q->src[s], false, reason)) {
                return false;
            }
        }
    }
    if (in->pred == P_PER_CHANNEL && in->kind != K_FLOAT &&
        in->kind != K_MOVE && in->kind != K_PACK) {
        return refuse(reason, "a predicate for each channel, but no channels");
    }
    switch (in->kind) {
    case K_MOVE:
        if (!is_float(p->dst.type) && p->dst.type != T_S32) {
            return refuse(reason, "VMOV of 8 or 16 bits not known");
        }
        break;
    case K_PACK:
        if (in->scale && !is_float(p->dst.type) && !is_float(p->src[0].type)) {
            return refuse(reason, "VPCK: scaling between integers not known");
        }
        break;
    case K_BITS:
        if (p->dst.type == T_U16 && (p->op == OP_ASR || p->op == OP_ROL)) {
            return refuse(reason, "16-bit rotation or signed shift not known");
        }
        break;
    case K_TEST:
    case K_TESTMASK:
        if (!test_known(in)) {
            return refuse(reason, "combination of zero and sign test not known");
        }
        if (in->kind == K_TEST && in->tst.write) {
            return refuse(reason, "VTST that also writes its result not known");
        }
        if (in->kind == K_TESTMASK && (!vector || in->tst.mask_type == 1)) {
            return refuse(reason, "VTSTMSK: kind of mask not done");
        }
        if (!vector && in->tst.channel) {
            return refuse(reason, "VTST: channel of integers not known");
        }
        /* the lowest bytes, as numbers from 0 to 1; what is seen is a test for
         * zero (SGX544MP2) */
        if (!vector && (p->src[0].type == T_U8 || p->src[0].type == T_S8) &&
            ((p->op != OP_FPADD && p->op != OP_FPSUB) || in->tst.sign ||
             p->src[0].neg)) {
            return refuse(reason, "VTST: test of bytes not done");
        }
        break;
    case K_IMA16:
        if (in->ima.saturate) {
            return refuse(reason, "I16MAD: saturation not done");
        }
        break;
    case K_LOAD:
    case K_STORE:
        return refuse(reason, "memory access not done");
    case K_SAMPLE:
        if (p->src[1].bank != USSE_SECONDARY_ATTR || p->src[1].index) {
            return refuse(reason, "SMP: texture state outside of the secondary "
                                  "attributes");
        }
        break;
    case K_DEPTH:
        return refuse(reason, "DEPTHF not done");
    case K_EMIT:
        if (in->emit != 0 && in->emit != 5) {
            return refuse(reason, "EMIT: target not known");
        }
        break;
    default:
        break;
    }
    return true;
}

int usse_step(const Insn *in, const Operand *o, unsigned i)
{
    bool inner = o->bank == USSE_INTERNAL;
    int by = 0;

    if (o->bank == USSE_IMMEDIATE || o->bank == USSE_CONSTANT) {
        return 0;
    }
    switch (in->rep) {
    case REP_EXTERNAL:
        by = inner ? (o->gpi ? 0 : i) : i * 4;
        break;
    case REP_INTERNAL:
        by = inner ? i : 0;
        break;
    case REP_BOTH:
        by = inner ? i : i * 4;
        break;
    case REP_STEP:
        if (o->gpi) {
            break;
        }
        by = in->moe.swizzle[o->field]
             ? (in->moe.increment[o->field] >> (2 * (i & 3))) & 3
             : (int)i * (int8_t)in->moe.increment[o->field];
        by *= inner ? 1 : o->scale;
        break;
    case REP_NONE:
        break;
    }
    /*
     * The base counts in units of the operand, as its number does. (Measured:
     * the two programs of the splash screen find each other's three constants,
     * right after the 476 that are loaded, only this way.)
     */
    return by + (inner ? 0 : in->moe.base[o->field] * o->scale);
}
