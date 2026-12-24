/*
 * Interpreter of USSE programs: slow, plain, and the reference for the
 * translator, which is written apart from it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include "isa.h"
#include "numeric.h"

typedef struct {
    Cpu *cpu;
    const Insn *in;
    unsigned i;             /* iteration */
    const char *bad;
} Run;

static uint32_t none;

/* The register "at" words after the operand's first one */
static uint32_t *word(Run *run, const Operand *o, unsigned at)
{
    Cpu *c = run->cpu;
    unsigned n = o->num + usse_step(run->in, o, run->i);
    unsigned limit = USSE_MAX_REGS;
    uint32_t *bank = NULL;

    if (o->bank == USSE_INTERNAL && n < 3 && at < 4) {
        return &c->i[n][at];
    }
    n += at;
    if (o->index) {
        n += c->idx[o->index - 1] * o->scale;
        /* beyond the end is the last one, as in the translator; what the chip
         * does is not known */
        if (o->bank == USSE_SECONDARY_ATTR && c->sa_words && n >= c->sa_words) {
            n = c->sa_words - 1;
        }
    }
    switch (o->bank) {
    case USSE_TEMP:
        bank = c->r;
        break;
    case USSE_OUTPUT:
        bank = c->o;
        break;
    case USSE_PRIMARY:
        bank = c->pa;
        limit = c->pa_words;
        break;
    case USSE_SECONDARY_ATTR:
        bank = c->sa;
        limit = c->sa_words;
        break;
    case USSE_INDEX:
        bank = c->idx;
        limit = 2;
        break;
    default:
        break;
    }
    if (!bank || n >= limit) {
        run->bad = "register out of range";
        none = 0;
        return &none;
    }
    return &bank[n];
}

static uint32_t raw(Run *run, const Operand *o)
{
    if (o->bank == USSE_IMMEDIATE) {
        return o->value;
    }
    if (o->bank == USSE_CONSTANT) {
        return usse_f32_constant[0][o->num];
    }
    return *word(run, o, 0);
}

static int32_t extend(uint32_t v, unsigned bits, bool sign)
{
    v <<= 32 - bits;
    return sign ? (int32_t)v >> (32 - bits) : (int32_t)(v >> (32 - bits));
}

/* The ten bits of channel c of a register pair */
static int32_t get_c10(Run *run, const Operand *o, unsigned c)
{
    uint32_t v = *word(run, o, 0) >> (10 * c);

    if (c == 3) {
        v = v | *word(run, o, 1) << 2;
    }
    return extend(v, 10, true);
}

static void put_c10(Run *run, const Operand *o, unsigned c, int32_t v)
{
    uint32_t *lo = word(run, o, 0), *hi;
    uint32_t mask = 0x3ffu << (10 * c);

    *lo = (*lo & ~mask) | ((uint32_t)v << (10 * c) & mask);
    if (c == 3) {
        hi = word(run, o, 1);
        *hi = (*hi & ~0xffu) | ((uint32_t)v >> 2 & 0xff);
    }
}

static float get_float(Run *run, const Operand *o, unsigned channel)
{
    static const float fixed[] = { 0, 1, 2, 0.5f };
    unsigned c = o->swz[channel];
    uint32_t v;
    float f;

    if (c >= S_0) {
        f = fixed[c - S_0];
    } else if (o->bank == USSE_INTERNAL) {
        f = f32_from_bits(*word(run, o, c));
    } else if (o->type == T_C10) {
        f = f32_from_scaled(get_c10(run, o, c), -2, 1 / 255.0f);
    } else if (o->type == T_F16) {
        v = o->bank == USSE_CONSTANT ? usse_f32_constant[c / 2][o->num]
                                     : *word(run, o, c / 2);
        f = f32_from_f16(v >> (c % 2 * 16) & 0xffff);
    } else {
        f = f32_from_bits(o->bank == USSE_CONSTANT
                          ? usse_f32_constant[c == S_Y][o->num]
                          : *word(run, o, c));
    }
    f = o->abs ? fabsf(f) : f;
    return o->neg ? -f : f;
}

static void put_float(Run *run, const Operand *o, unsigned c, float f)
{
    uint32_t *w;

    if (o->bank == USSE_INTERNAL || o->type == T_F32) {
        *word(run, o, c) = bits_from_f32(f);
    } else if (o->type == T_F16) {
        w = word(run, o, c / 2);
        *w = c % 2 ? (*w & 0xffff) | f16_from_f32(f) << 16
                   : (*w & 0xffff0000) | f16_from_f32(f);
    } else {
        put_c10(run, o, c, scaled_from_f32(f, -2, 2, 255));
    }
}

static bool channel_on(Run *run, unsigned c)
{
    return run->in->pred != P_PER_CHANNEL || run->cpu->p[c];
}

/* ---- vectors of floats ---- */

static void compute(Run *run, const Part *p, unsigned wanted, float out[4])
{
    float s[3][4], sum = 0;
    unsigned read = p->read ? p->read : wanted;

    for (unsigned n = 0; n < p->nsrc; n++) {
        for (unsigned c = 0; c < 4; c++) {
            if (read >> c & 1) {
                s[n][c] = get_float(run, &p->src[n], c);
            }
        }
    }
    if (p->op == OP_DP || p->op == OP_SSQ) {
        for (unsigned c = 0; c < 4; c++) {
            if (read >> c & 1) {
                float product = s[0][c] * s[p->op == OP_DP][c];

                sum = c ? sum + product : product;
            }
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        unsigned k = p->read == 1 ? 0 : c;
        float t;

        if (!(wanted >> c & 1)) {
            continue;
        }
        switch (p->op) {
        case OP_MAD:
            t = s[0][k] * s[1][k];      /* rounded twice: assumed */
            out[c] = t + s[2][k];
            break;
        case OP_MUL:
            out[c] = s[0][k] * s[1][k];
            break;
        case OP_ADD:
            out[c] = s[0][k] + s[1][k];
            break;
        case OP_SUB:
            out[c] = s[0][k] - s[1][k];
            break;
        case OP_SUBFLR:
            t = floorf(s[1][k]);
            out[c] = s[0][k] - t;
            break;
        case OP_MIN:
            out[c] = s[0][k] < s[1][k] ? s[0][k] : s[1][k];
            break;
        case OP_MAX:
            out[c] = s[0][k] > s[1][k] ? s[0][k] : s[1][k];
            break;
        case OP_DP:
        case OP_SSQ:
            out[c] = sum;
            break;
        case OP_RCP:
            out[c] = 1 / s[0][k];
            break;
        case OP_RSQ:
            out[c] = 1 / sqrtf(s[0][k]);
            break;
        case OP_LOG:
            out[c] = log2f(s[0][k]);
            break;
        case OP_EXP:
            out[c] = exp2f(s[0][k]);
            break;
        case OP_MOV:
            out[c] = s[0][k];
            break;
        default:
            run->bad = "derivative: needs the neighbouring pixels";
            out[c] = 0;
        }
    }
}

static void do_float(Run *run)
{
    const Insn *in = run->in;
    float out[2][4];

    for (unsigned n = 0; n < in->parts; n++) {
        compute(run, &in->part[n], in->part[n].mask, out[n]);
    }
    for (unsigned n = 0; n < in->parts; n++) {
        for (unsigned c = 0; c < 4; c++) {
            if (in->part[n].mask >> c & 1 && channel_on(run, c)) {
                put_float(run, &in->part[n].dst, c, out[n][c]);
            }
        }
    }
}

/* ---- moves and packing ---- */

static bool compare(unsigned test, bool less, bool zero)
{
    switch (test) {
    case 0:
        return zero;
    case 1:
        return !zero;
    case 2:
        return less;
    default:
        return less || zero;
    }
}

static void do_move(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    uint32_t out[4];
    bool real = p->dst.type != T_S32;

    for (unsigned c = 0; c < 4; c++) {
        const Operand *from = &p->src[1];

        if (!(p->mask >> c & 1)) {
            continue;
        }
        if (in->conditional) {
            bool pass;

            if (real) {
                float f = get_float(run, &p->src[0], c);

                pass = compare(in->test, f < 0, f == 0);
            } else {
                int32_t n = raw(run, &p->src[0]);

                pass = compare(in->test, n < 0, n == 0);
            }
            from = pass ? from : &p->src[2];
        }
        if (!real) {
            out[c] = raw(run, from);
        } else if (p->dst.type == T_C10 && from->swz[c] < S_0) {
            out[c] = get_c10(run, from, from->swz[c]);
        } else {
            out[c] = bits_from_f32(get_float(run, from, c));
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        if (!(p->mask >> c & 1) || !channel_on(run, c)) {
            continue;
        }
        if (!real) {
            *word(run, &p->dst, 0) = out[c];
        } else if (p->dst.type == T_C10 && p->src[1].swz[c] < S_0) {
            put_c10(run, &p->dst, c, out[c]);
        } else {
            put_float(run, &p->dst, c, f32_from_bits(out[c]));
        }
    }
}

typedef struct {
    unsigned bits;
    bool sign;
    float one;              /* the integer for 1.0 */
} Integer;

static Integer integer(Type t)
{
    switch (t) {
    case T_U8:
        return (Integer) { 8, false, 255 };
    case T_S8:
        return (Integer) { 8, true, 127 };
    case T_U16:
        return (Integer) { 16, false, 65535 };
    case T_S16:
        return (Integer) { 16, true, 32767 };
    default:
        return (Integer) { 32, t == T_S32, 0 };
    }
}

static int32_t get_int(Run *run, const Operand *o, unsigned c)
{
    Integer k = integer(o->type);
    unsigned per = 32 / k.bits;
    uint32_t v = o->bank == USSE_IMMEDIATE || o->bank == USSE_CONSTANT
                 ? raw(run, o) : *word(run, o, c / per);

    return extend(v >> (c % per * k.bits), k.bits, k.sign);
}

static void put_int(Run *run, const Operand *o, unsigned c, int32_t v)
{
    Integer k = integer(o->type);
    unsigned per = 32 / k.bits, shift = c % per * k.bits;
    uint32_t *w = word(run, o, c / per);
    uint32_t mask = (k.bits == 32 ? 0xffffffff : (1u << k.bits) - 1) << shift;

    if (o->bank == USSE_INDEX) {
        *w = v & mask;
        return;
    }
    *w = (*w & ~mask) | ((uint32_t)v << shift & mask);
}

static void do_pack(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    Type from = p->src[0].type, to = p->dst.type;
    bool from_float = from == T_F32 || from == T_F16 || from == T_C10;
    bool to_float = to == T_F32 || to == T_F16 || to == T_C10;
    Integer a = integer(from), b = integer(to);
    int32_t n[4] = { 0 };
    float f[4] = { 0 };

    for (unsigned c = 0; c < 4; c++) {
        unsigned s = p->src[0].swz[c];

        if (!(p->mask >> c & 1)) {
            continue;
        }
        if (from_float) {
            Operand o = in->pair && s >= S_Z ? p->src[1] : p->src[0];

            o.swz[0] = in->pair ? s & 1 : s;
            f[c] = get_float(run, &o, 0);
        } else {
            n[c] = get_int(run, &p->src[0], s);
            if (to_float) {
                f[c] = in->scale
                       ? f32_from_scaled(n[c], a.sign ? -1 : 0, 1 / a.one)
                       : (float)n[c];
            }
        }
        if (from_float && !to_float) {
            if (in->scale) {
                n[c] = scaled_from_f32(f[c], b.sign ? -1 : 0, 1, b.one);
            } else {                    /* saturated: assumed */
                float high = (float)((1 << (b.bits - b.sign)) - 1);
                float low = b.sign ? -high - 1 : 0;
                float t = f[c] > low ? f[c] : low;

                n[c] = (int32_t)(t < high ? t : high);
            }
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        if (!(p->mask >> c & 1) || !channel_on(run, c)) {
            continue;
        }
        if (to_float) {
            put_float(run, &p->dst, c, f[c]);
        } else {
            put_int(run, &p->dst, c, n[c]);
        }
    }
    /*
     * The low half alone clears the high one (from Vita3K, found there with a
     * program that depends on it)
     */
    for (unsigned c = 0; c < 4 && b.bits == 16 && !to_float &&
                         p->dst.bank != USSE_INDEX; c += 2) {
        if (p->mask >> c & 1 && !(p->mask >> c & 2)) {
            put_int(run, &p->dst, c + 1, 0);
        }
    }
}

/* ---- tests ---- */

static uint32_t bitwise(Op op, uint32_t a, uint32_t b)
{
    unsigned n = b & 31;

    switch (op) {
    case OP_AND:
        return a & b;
    case OP_OR:
        return a | b;
    case OP_XOR:
        return a ^ b;
    case OP_SHL:
        return a << n;
    case OP_SHR:
        return a >> n;
    case OP_ASR:
        return (int32_t)a >> n;
    default:
        return n ? a << n | a >> (32 - n) : a;
    }
}

static bool passes(const Insn *in, bool zero, bool negative)
{
    bool z = in->tst.zero == 0 || (in->tst.zero == 1) == zero;
    bool s = in->tst.sign == 0 || (in->tst.sign == 1) == negative;

    return in->tst.both ? z && s : z || s;
}

static void do_test(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    Type t = p->src[0].type;
    float f[4];
    uint32_t mask = 0;

    if (t == T_F32 || t == T_F16) {
        bool all = in->kind == K_TESTMASK;
        bool pass[4] = { false };

        compute(run, p, all ? 15 : 1u << in->tst.channel, f);
        for (unsigned c = 0; c < 4; c++) {
            if (all || c == in->tst.channel) {
                pass[c] = passes(in, f[c] == 0, signbit(f[c]));
                mask |= pass[c] ? 0xffu << (8 * c) : 0;
            }
        }
        if (!all) {
            run->cpu->p[in->tst.pdst] = pass[in->tst.channel];
        } else if (in->tst.mask_type == 0) {
            *word(run, &p->dst, 0) = mask;
        } else {
            for (unsigned c = 0; c < 4; c++) {
                put_float(run, &p->dst, c, pass[c]);
            }
        }
        return;
    }
    if (p->op >= OP_AND && p->op <= OP_ASR) {
        mask = bitwise(p->op, raw(run, &p->src[0]), raw(run, &p->src[1]));
    } else {
        uint32_t a = get_int(run, &p->src[0], 0), b = get_int(run, &p->src[1], 0);

        a = p->src[0].neg ? -a : a;
        switch (p->op) {
        case OP_IADD: mask = a + b; break;
        case OP_ISUB: mask = a - b; break;
        case OP_FPADD: mask = a + b > 255 ? 255 : a + b; break;
        case OP_FPSUB: mask = a > b ? a - b : 0; break;
        default: mask = a * b; break;
        }
    }
    mask <<= 32 - integer(t).bits;
    run->cpu->p[in->tst.pdst] = passes(in, mask == 0, mask >> 31);
}

/* ---- integers ---- */

static void do_bits(Run *run)
{
    const Part *p = &run->in->part[0];
    uint32_t a = raw(run, &p->src[0]), b = raw(run, &p->src[1]);

    b = p->src[1].neg ? ~b : b;
    if (p->dst.type == T_U16) {
        a &= 0xffff;
    }
    put_int(run, &p->dst, 0, bitwise(p->op, a, b));
}

static void do_ima(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    uint32_t v[3];

    for (int s = 0; s < 3; s++) {
        v[s] = get_int(run, &p->src[s], in->ima.half[s]);
        v[s] = p->src[s].neg ? -v[s] : v[s];
    }
    put_int(run, &p->dst, 0, in->ima.sn ? v[2] : v[0] * v[1] + v[2]);
}

/* ---- 8-bit fractions ---- */

static int32_t sop_half(const SopHalf *h, unsigned c, int32_t s[3][4])
{
    int32_t v[2];

    for (int n = 0; n < 2; n++) {
        Factor f = h->term[n].factor;
        int32_t by = f == F_ZERO ? 0 : f < F_SRC0A ? s[f - F_SRC0][c]
                                                   : s[f - F_SRC0A][3];

        by = h->term[n].complement ? 255 - by : by;
        v[n] = s[n + 1][c] * by;
    }
    switch (h->op) {
    case 0:
        return v[0] + v[1];
    case 1:
        return v[0] - v[1];
    case 2:
        return v[0] < v[1] ? v[0] : v[1];
    default:
        return v[0] > v[1] ? v[0] : v[1];
    }
}

static void do_sop(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    int32_t s[3][4] = { { 0 } }, out[4];
    bool wide = p->dst.type == T_C10;

    for (int n = 0; n < 3; n++) {
        for (unsigned c = 0; c < 4 && p->src[n].field; c++) {
            s[n][c] = p->src[n].type == T_C10 ? get_c10(run, &p->src[n], c)
                                              : get_int(run, &p->src[n], c);
            if (n == 1 && in->complement1[c == 3]) {
                s[n][c] = 255 - s[n][c];
            }
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        int32_t v = divide_255(sop_half(c < 3 ? &in->colour : &in->alpha, c, s));
        int32_t low = wide ? -510 : 0, high = wide ? 510 : 255;

        out[c] = v < low ? low : v > high ? high : v;
    }
    for (unsigned c = 0; c < 4; c++) {
        if (p->mask >> c & 1) {
            if (wide) {
                put_c10(run, &p->dst, c, out[c]);
            } else {
                put_int(run, &p->dst, c, out[c]);
            }
        }
    }
}

/* ---- the rest ---- */

static void do_sample(Run *run)
{
    const Insn *in = run->in;
    const Part *p = &in->part[0];
    float at[2], level[4] = { 0 }, texel[4];
    Operand dst = p->dst;

    at[0] = get_float(run, &p->src[0], 0);
    at[1] = get_float(run, &p->src[0], 1);
    for (unsigned c = 0; c < (in->smp.lod == 3 ? 4 : in->smp.lod != 0); c++) {
        level[c] = get_float(run, &p->src[2], c);
    }
    if (!run->cpu->sample ||
        !run->cpu->sample(run->cpu, p->src[1].num + usse_step(in, &p->src[1], 0),
                          at, in->smp.lod, level, texel)) {
        run->bad = "texture cannot be sampled";
        return;
    }
    dst.type = !in->smp.convert ? T_U8 : in->smp.convert == 2 ? T_F16 : T_F32;
    for (unsigned c = 0; c < 4; c++) {
        if (dst.type == T_U8) {
            put_int(run, &dst, c, scaled_from_f32(texel[c], 0, 1, 255));
        } else {
            put_float(run, &dst, c, texel[c]);
        }
    }
}

static void do_emit(Run *run)
{
    const Part *p = &run->in->part[0];
    Cpu *cpu = run->cpu;

    cpu->emitted = run->in->emit;
    cpu->emit_flags = run->in->emit_flags;
    if (run->in->emit == 0) {
        for (int s = 0; s < 3; s++) {
            for (int n = 0; n < 2; n++) {
                cpu->emit[s * 2 + n] = p->src[s].bank == USSE_IMMEDIATE
                                       ? 0 : *word(run, &p->src[s], n);
            }
        }
    }
}

static void execute(Run *run)
{
    const Insn *in = run->in;

    switch (in->kind) {
    case K_FLOAT:
        do_float(run);
        break;
    case K_MOVE:
        do_move(run);
        break;
    case K_PACK:
        do_pack(run);
        break;
    case K_TEST:
    case K_TESTMASK:
        do_test(run);
        break;
    case K_BITS:
        do_bits(run);
        break;
    case K_IMA16:
    case K_IMA32:
        do_ima(run);
        break;
    case K_SOP:
        do_sop(run);
        break;
    case K_LIMM:
        *word(run, &in->part[0].dst, 0) = in->imm;
        break;
    case K_SAMPLE:
        do_sample(run);
        break;
    case K_KILL:
        run->cpu->killed = true;
        break;
    case K_EMIT:
        do_emit(run);
        break;
    case K_PHASE:
    case K_BRANCH:
    case K_NOP:
        break;
    default:
        run->bad = "not done in the interpreter";
    }
}

static bool taken(const Insn *in, const Cpu *cpu)
{
    if (in->pred == P_ALWAYS || in->pred == P_PER_CHANNEL) {
        return true;
    }
    return in->pred <= P_P3 ? cpu->p[in->pred - P_P0]
                            : !cpu->p[in->pred - P_NOT0];
}

static bool stop(const Insn *in, UsseError *e, const char *why)
{
    e->address = in->address;
    e->code = in->code;
    snprintf(e->reason, sizeof(e->reason), "%s", why);
    return false;
}

bool usse_run(const Program *p, Cpu *cpu, UsseError *error)
{
    unsigned turns = cpu->turns ? cpu->turns : USSE_TURNS;
    int at = p->entry;
    char why[160];

    cpu->emitted = -1;
    while (at >= 0) {
        const Insn *in = &p->insn[at];
        Run run = { .cpu = cpu, .in = in };
        bool go = taken(in, cpu);

        if (cpu->steps && *cpu->steps < in->count) {
            *cpu->steps = 0;
            return stop(in, error, "no steps left for the interpreter");
        }
        if (cpu->steps) {
            *cpu->steps -= in->count;
        }
        if (!usse_supported(in, why)) {
            return stop(in, error, why);
        }
        for (run.i = 0; go && run.i < in->count && !run.bad; run.i++) {
            execute(&run);
        }
        if (run.bad) {
            return stop(in, error, run.bad);
        }
        if (cpu->killed) {
            return true;
        }
        at = in->kind == K_BRANCH && go ? in->target : in->end ? in->next
                                                              : at + 1;
        /* counted as the translator does: the blocks */
        if (p->loops && at >= 0 && p->insn[at].leader && !--turns) {
            return stop(&p->insn[at], error, "program does not end");
        }
    }
    return true;
}

/* Load a program, at the expense of "steps" */
static bool load(uint32_t address, uint32_t code_base, UsseRead read,
                 void *opaque, unsigned *steps, Program *p, UsseError *error)
{
    if (!steps || *steps) {
        if (!usse_load(address, code_base, read, opaque, p, error)) {
            return false;
        }
        if (!steps) {
            return true;
        }
        if (*steps >= p->count) {
            *steps -= p->count;
            return true;
        }
        usse_unload(p);
        *steps = 0;
    }
    memset(error, 0, sizeof(*error));
    error->address = address;
    snprintf(error->reason, sizeof(error->reason),
             "no steps left for the interpreter");
    return false;
}

/* The program ran but did not emit what it has to */
static bool no_emit(uint32_t address, UsseError *error, const char *what)
{
    memset(error, 0, sizeof(*error));
    error->address = address;
    snprintf(error->reason, sizeof(error->reason), "no %s emitted", what);
    return false;
}

bool usse_run_secondary(uint32_t address, uint32_t code_base, UsseRead read,
                        void *opaque, uint32_t *sa, unsigned words,
                        unsigned *steps, UsseError *error)
{
    Cpu cpu = { .pa = sa, .pa_words = words, .steps = steps };
    Program p;
    bool ok = load(address, code_base, read, opaque, steps, &p, error);

    if (ok) {
        ok = usse_run(&p, &cpu, error);
        usse_unload(&p);
    }
    return ok;
}

bool usse_run_vertex(uint32_t address, uint32_t code_base, UsseRead read,
                     void *opaque, const uint32_t *pa, unsigned pa_words,
                     uint32_t *sa, unsigned sa_words, unsigned *steps,
                     uint32_t out[USSE_MAX_REGS], UsseError *error)
{
    /* the registers after the vertex's are there for the program to use */
    uint32_t primary[USSE_MAX_REGS] = { 0 };
    uint64_t loaded[2] = { 0 };
    Cpu cpu = { .pa = primary, .pa_words = USSE_MAX_REGS, .sa = sa,
                .sa_words = sa_words, .steps = steps };
    UsseReflection r;
    Program p;
    bool ok = load(address, code_base, read, opaque, steps, &p, error);

    if (!ok) {
        return false;
    }
    for (unsigned n = 0; n < pa_words && n < USSE_MAX_REGS; n++) {
        primary[n] = pa[n];
        loaded[n / 64] |= UINT64_C(1) << (n % 64);
    }
    ok = usse_reflect(&p, &r, error) &&
         usse_fits(&p, &r, USSE_VERTEX, loaded, error) &&
         usse_run(&p, &cpu, error);
    usse_unload(&p);
    if (ok) {
        memcpy(out, cpu.o, sizeof(cpu.o));
    }
    return ok;
}

bool usse_run_pixel_event(uint32_t address, uint32_t code_base, UsseRead read,
                          void *opaque, UssePixelEvent *event, UsseError *error)
{
    Cpu cpu = { 0 };
    Program p;
    bool ok = load(address, code_base, read, opaque, NULL, &p, error);

    if (ok) {
        ok = usse_run(&p, &cpu, error);
        usse_unload(&p);
    }
    if (ok && cpu.emitted != 0) {
        ok = no_emit(address, error, "pixels");
    }
    if (ok) {
        memcpy(event->word, cpu.emit, sizeof(event->word));
        event->flags = cpu.emit_flags;
    }
    return ok;
}
