/*
 * Text of USSE instructions. The notation is our own.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "isa.h"

typedef struct {
    char *at, *end;
} Out;

static void put(Out *o, const char *format, ...)
{
    va_list ap;
    int n;

    va_start(ap, format);
    n = vsnprintf(o->at, o->end - o->at, format, ap);
    va_end(ap);
    if (n > 0) {
        o->at = n < o->end - o->at ? o->at + n : o->end - 1;
    }
}

static const char *const type_name[] = { "f32", "f16", "c10", "u8", "s8", "o8",
                                         "u16", "s16", "u32", "s32", "?" };
static const char *const op_name[OP_COUNT] = {
    "?", "mad", "mul", "add", "sub", "subflr", "dsx", "dsy", "min", "max", "dp",
    "ssq", "rcp", "rsq", "log2", "exp2", "mov", "and", "or", "xor", "shl",
    "rol", "shr", "asr", "iadd", "isub", "imul", "fpadd", "fpsub", "fpmul",
};

static bool is_wide(Type t)
{
    return t == T_F32 || t == T_F16 || t == T_C10;
}

static void put_channels(Out *o, const uint8_t swz[4], unsigned mask)
{
    static const char names[] = "xyzw012h?";

    put(o, ".");
    for (int i = 0; i < 4; i++) {
        if (mask & (1 << i)) {
            put(o, "%c", names[swz[i]]);
        }
    }
}

static const uint8_t identity[4] = { 0, 1, 2, 3 };

/* "mask" 0: a whole register */
static void put_operand(Out *o, const Insn *in, const Operand *r,
                        unsigned mask, bool dst)
{
    static const char *const banks[] = { "r", "o", "pa", "sa", "i", "c", "g",
                                         "#", "idx", "?", "?", "p" };

    if (r->neg) {
        put(o, in->kind == K_BITS ? "~" : "-");
    }
    if (r->abs) {
        put(o, "|");
    }
    if (r->bank == USSE_IMMEDIATE) {
        put(o, "#0x%x", (uint32_t)r->value);
    } else if (r->index) {
        put(o, "%s[idx%d*%d+%d]", banks[r->bank], r->index - 1, r->scale,
            r->num + in->moe.base[r->field]);
    } else {
        put(o, "%s%d", banks[r->bank], r->num + (r->bank == USSE_INTERNAL ||
            r->bank == USSE_CONSTANT ? 0 : in->moe.base[r->field]));
    }
    if (mask) {
        put_channels(o, dst ? identity : r->swz, mask);
    }
    if (in->kind == K_SOP && r->type == T_C10) {
        put(o, ":c10");
    }
    if (r->abs) {
        put(o, "|");
    }
}

static void put_part(Out *o, const Insn *in, const Part *p)
{
    unsigned read = p->read ? p->read : p->mask;

    put(o, "%s.%s ", op_name[p->op], type_name[p->dst.type]);
    put_operand(o, in, &p->dst, p->mask, true);
    for (unsigned s = 0; s < p->nsrc; s++) {
        put(o, ", ");
        put_operand(o, in, &p->src[s], read, false);
        if (p->src[s].type != p->dst.type) {
            put(o, ":%s", type_name[p->src[s].type]);
        }
    }
}

static void put_sop_half(Out *o, const SopHalf *h, const char *one,
                         const char *channels)
{
    static const char *const factor[] = { "0", "s0", "s1", "s2", "s0.w", "s1.w",
                                          "s2.w" };
    static const char *const ops[] = { "+", "-", "min", "max" };

    put(o, "%s=%s*(%s%s) %s s2*(%s%s)", channels, one,
        h->term[0].complement ? "1-" : "", factor[h->term[0].factor],
        ops[h->op], h->term[1].complement ? "1-" : "",
        factor[h->term[1].factor]);
}

static void put_test(Out *o, const Insn *in)
{
    static const char *const zero[] = { "any", "=0", "!=0", "?" };
    static const char *const sign[] = { "any", "neg", "pos", "?" };
    const Part *p = &in->part[0];
    unsigned mask = in->kind == K_TEST ? 1u << in->tst.channel : 15;

    put(o, "test(%s %s %s) %s.%s ", zero[in->tst.zero],
        in->tst.both ? "and" : "or", sign[in->tst.sign], op_name[p->op],
        type_name[p->src[0].type]);
    if (in->kind == K_TEST) {
        put(o, "p%d", in->tst.pdst);
        if (in->tst.write) {
            put(o, "+");
            put_operand(o, in, &p->dst, mask, true);
        }
    } else {
        put_operand(o, in, &p->dst, 0, true);
        put(o, " mask%u", in->tst.mask_type);
    }
    for (unsigned s = 0; s < p->nsrc; s++) {
        put(o, ", ");
        put_operand(o, in, &p->src[s], p->read ? p->read : mask, false);
    }
}

void usse_disassemble(const Insn *in, char *text, size_t size)
{
    static const char *const preds[] = { "", "p0 ", "p1 ", "p2 ", "p3 ", "!p0 ",
                                         "!p1 ", "!p2 ", "pN " };
    static const char *const compares[] = { "==", "!=", "<", "<=" };
    Out out = { text, text + size }, *o = &out;
    const Part *p = &in->part[0];

    text[0] = 0;
    put(o, "%s", preds[in->pred]);
    switch (in->kind) {
    case K_FLOAT:
        put_part(o, in, p);
        if (in->parts > 1) {
            put(o, "  +  ");
            put_part(o, in, &in->part[1]);
        }
        break;
    case K_BITS:
        put(o, "%s%s ", op_name[p->op], p->dst.type == T_U16 ? ".u16" : "");
        for (int i = 0; i < 3; i++) {
            put(o, i ? ", " : "");
            put_operand(o, in, i ? &p->src[i - 1] : &p->dst, 0, !i);
        }
        break;
    case K_MOVE: {
        unsigned mask = is_wide(p->dst.type) ? p->mask : 0;

        put(o, "mov.%s ", type_name[p->dst.type]);
        put_operand(o, in, &p->dst, mask, true);
        put(o, ", ");
        if (in->conditional) {
            put(o, "(");
            put_operand(o, in, &p->src[0], mask, false);
            put(o, " %s 0) ? ", compares[in->test]);
        }
        put_operand(o, in, &p->src[1], mask, false);
        if (in->conditional) {
            put(o, " : ");
            put_operand(o, in, &p->src[2], mask, false);
        }
        break;
    }
    case K_PACK:
        put(o, "pack.%s.%s%s ", type_name[p->dst.type],
            type_name[p->src[0].type], in->scale ? ".scale" : "");
        put_operand(o, in, &p->dst, p->mask, true);
        put(o, ", ");
        if (in->pair) {
            put(o, "{");
            put_operand(o, in, &p->src[0], 0, false);
            put(o, ".xy, ");
            put_operand(o, in, &p->src[1], 0, false);
            put(o, ".xy}");
            put_channels(o, p->src[0].swz, p->mask);
        } else {
            put_operand(o, in, &p->src[0], p->mask, false);
        }
        break;
    case K_TEST:
    case K_TESTMASK:
        put_test(o, in);
        break;
    case K_SOP:
        put(o, "sop.u8 ");
        put_operand(o, in, &p->dst, p->mask, true);
        put(o, " s0=");
        if (in->format == FMT_SOP3) {
            put_operand(o, in, &p->src[0], 0, false);
        } else {
            put(o, "none");
        }
        put(o, " s1=");
        put_operand(o, in, &p->src[1], 0, false);
        put(o, " s2=");
        put_operand(o, in, &p->src[2], 0, false);
        put(o, " ");
        put_sop_half(o, &in->colour, in->complement1[0] ? "(1-s1)" : "s1",
                     "xyz");
        put(o, ", ");
        put_sop_half(o, &in->alpha, in->complement1[1] ? "(1-s1)" : "s1", "w");
        break;
    case K_IMA8:
    case K_IMA16:
    case K_IMA32:
        put(o, "imad%s.%s ", in->ima.saturate ? ".sat" : "",
            type_name[p->dst.type]);
        put_operand(o, in, &p->dst, 0, true);
        for (int s = 0; s < 3; s++) {
            put(o, ", ");
            put_operand(o, in, &p->src[s], 0, false);
            if (p->src[s].type != p->dst.type || in->ima.half[s]) {
                put(o, ":%s[%d]", type_name[p->src[s].type], in->ima.half[s]);
            }
        }
        if (in->ima.sn) {
            put(o, " sn=%u", in->ima.sn);
        }
        break;
    case K_LIMM:
        put(o, "limm ");
        put_operand(o, in, &p->dst, 0, true);
        put(o, ", #0x%08x", in->imm);
        break;
    case K_SAMPLE:
        put(o, "smp%ud.%s ", in->smp.dim, in->smp.convert == 0 ? "raw" :
            in->smp.convert == 2 ? "f16" : "f32");
        put_operand(o, in, &p->dst, 0, true);
        put(o, ", ");
        put_operand(o, in, &p->src[0], in->smp.dim == 3 ? 7 : 3, false);
        put(o, ":%s, texture ", type_name[p->src[0].type]);
        put_operand(o, in, &p->src[1], 0, false);
        if (in->smp.lod) {
            put(o, ", lod%u ", in->smp.lod);
            put_operand(o, in, &p->src[2], 0, false);
        }
        break;
    case K_LOAD:
    case K_STORE:
        put(o, "%s.%s x%u ", in->kind == K_LOAD ? "ld" : "st",
            type_name[p->dst.type], in->mem.elements);
        put_operand(o, in, &p->dst, 0, true);
        for (int s = 0; s < 3; s++) {
            put(o, ", ");
            put_operand(o, in, &p->src[s], 0, false);
        }
        put(o, " mode %u step %u%s", in->mem.mode, in->mem.step,
            in->mem.decrement ? " down" : "");
        break;
    case K_KILL:
        put(o, "kill");
        break;
    case K_DEPTH:
        put(o, "depthf ");
        put_operand(o, in, &p->src[0], 1, false);
        break;
    case K_EMIT:
        put(o, "emit target %u flags 0x%x, ", in->emit, in->emit_flags);
        for (int s = 0; s < 3; s++) {
            put(o, s ? ", " : "");
            put_operand(o, in, &p->src[s], 0, false);
        }
        break;
    case K_PHASE:
        put(o, "phas next 0x%x rate %u wait %u temps %u", in->phase.next,
            in->phase.rate, in->phase.wait, in->phase.temps);
        break;
    case K_BRANCH:
        put(o, "br %+d", in->jump);
        break;
    case K_NOP:
        if (in->sets_step) {
            static const char *const who[] = { "dst", "s0", "s1", "s2" };

            put(o, "smlsi");
            for (int i = 0; i < 4; i++) {
                put(o, in->set.swizzle[i] ? " %s swizzle 0x%02x" : " %s %+d",
                    who[i], in->set.swizzle[i] ? in->set.increment[i]
                                           : (int8_t)in->set.increment[i]);
            }
        } else if (in->sets_base) {
            put(o, "smbo dst %u s0 %u s1 %u s2 %u", in->set.base[0],
                in->set.base[1], in->set.base[2], in->set.base[3]);
        } else {
            put(o, in->format == FMT_WDF ? "wdf" : "nop");
        }
        break;
    }
    if (in->count > 1) {
        static const char *const how[] = { "", "", " external", " internal",
                                           " both" };

        put(o, " (x%u%s)", in->count, how[in->rep]);
    }
    if (in->end) {
        put(o, " .end");
    }
}
