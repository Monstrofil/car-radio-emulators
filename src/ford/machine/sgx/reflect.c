/*
 * What a program reads and writes.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include "isa.h"

typedef struct {
    UsseReflection *r;
    const Insn *in;
    const char *bad;
    bool branches;
    uint8_t pixel;          /* bytes of output 0 written for certain */
    bool pixel_read;
} Scan;

/* A bit per byte of the words from the operand on, up to 8 words */
static uint32_t bytes(const Operand *o, unsigned c)
{
    switch (o->type) {
    case T_F32:
    case T_U32:
    case T_S32:
        return 0xfu << (4 * c);
    case T_F16:
    case T_U16:
    case T_S16:
        return 3u << (2 * c);
    case T_C10:                 /* not whole bytes: the last one is in both */
        return c == 3 ? 0x18 : 3u << c;
    default:
        return 1u << c;
    }
}

static void touch(Scan *s, const Operand *o, uint32_t which, unsigned i,
                  bool write)
{
    unsigned n = o->num + usse_step(s->in, o, i);
    UsseReflection *r = s->r;

    if (o->bank == USSE_IMMEDIATE || o->bank == USSE_CONSTANT ||
        o->bank == USSE_INTERNAL || o->bank == USSE_INDEX) {
        return;
    }
    if (o->index) {
        if (o->bank == USSE_SECONDARY_ATTR && !write) {
            r->secondary_indexed = true;
        } else {
            s->bad = "only secondary attributes can be read by index";
        }
        return;
    }
    for (unsigned at = 0; at < 8; at++, n++) {
        uint8_t part = which >> (4 * at) & 15;

        if (!part) {
            continue;
        }
        if (n >= (o->bank == USSE_SECONDARY_ATTR ? USSE_MAX_SECONDARY
                                                 : USSE_MAX_REGS)) {
            s->bad = "register out of range";
            return;
        }
        switch (o->bank) {
        case USSE_TEMP:
            r->temps = n >= r->temps ? n + 1 : r->temps;
            break;
        case USSE_PRIMARY:
            if (!write) {
                r->primary[n / 64] |= UINT64_C(1) << (n % 64);
            }
            break;
        case USSE_SECONDARY_ATTR:
            if (write) {
                s->bad = "writes a secondary attribute";
            }
            r->secondary[n / 64] |= UINT64_C(1) << (n % 64);
            break;
        default:
            if (write) {
                r->output[n / 64] |= UINT64_C(1) << (n % 64);
            }
            if (n == 0 && write && s->in->pred == P_ALWAYS && !s->branches) {
                s->pixel |= part;
            } else if (n == 0 && !write && (part & ~s->pixel)) {
                s->pixel_read = true;
            }
            break;
        }
    }
}

static uint32_t channels(const Operand *o, unsigned mask)
{
    uint32_t which = 0;

    for (unsigned c = 0; c < 4; c++) {
        if (mask >> c & 1 && o->swz[c] < S_0) {
            which |= bytes(o, o->swz[c]);
        }
    }
    return which;
}

static void scan(Scan *s, unsigned i)
{
    const Insn *in = s->in;

    for (unsigned n = 0; n < in->parts; n++) {
        const Part *p = &in->part[n];

        for (unsigned k = 0; k < 3; k++) {
            const Operand *o = &p->src[k];
            uint32_t which;

            if (!o->field && !o->gpi) {
                continue;
            }
            switch (in->kind) {
            case K_FLOAT:
                which = channels(o, p->read ? p->read : p->mask);
                break;
            case K_TEST:
            case K_TESTMASK:
                which = o->type == T_F32 || o->type == T_F16
                        ? channels(o, 15) : bytes(o, 0);
                break;
            case K_MOVE:
                which = channels(o, p->mask);
                break;
            case K_PACK:
                if (in->pair) {         /* two registers each */
                    which = 0xff;
                } else if (k) {
                    continue;
                } else {
                    which = channels(o, p->mask);
                }
                break;
            case K_SOP:
                which = channels(o, 15);
                break;
            case K_IMA16:
            case K_IMA32:
                which = bytes(o, in->ima.half[k]);
                break;
            case K_SAMPLE:
                which = k == 0 ? channels(o, 3) : k == 1 ? 0xffff
                        : in->smp.lod ? channels(o, 1) : 0;
                break;
            case K_EMIT:
                which = in->emit == 0 ? 0xff : 0;
                break;
            default:
                which = bytes(o, 0);
            }
            touch(s, o, which, i, false);
        }
    }
    for (unsigned n = 0; n < in->parts; n++) {
        const Part *p = &in->part[n];
        const Operand *o = &p->dst;
        uint32_t which = 0;

        if (in->kind == K_SAMPLE) {
            which = in->smp.convert == 2 ? 0xff : 0xffff;
        } else if (in->kind == K_TESTMASK) {
            which = in->tst.mask_type == 0 ? 0xf
                    : o->type == T_F16 ? 0xff : 0xffff;
        } else if (in->kind != K_TEST && in->kind != K_EMIT) {
            for (unsigned c = 0; c < 4; c++) {
                which |= p->mask >> c & 1 ? bytes(o, c) : 0;
            }
        }
        if (o->type == T_C10 && which) {
            touch(s, o, which, i, false);       /* keeps the other bits */
        }
        touch(s, o, which, i, true);
    }
}

bool usse_reflect(const Program *p, UsseReflection *r, UsseError *error)
{
    Scan s = { .r = r, .branches = p->branches };
    unsigned order[USSE_MAX_CODE], n = 0;
    char why[160] = "";

    memset(r, 0, sizeof(*r));
    r->length = p->count;
    if (p->branches) {
        for (; n < p->count; n++) {
            order[n] = n;
        }
    } else {
        for (int at = p->entry; at >= 0; at = p->insn[at].end
                                              ? p->insn[at].next : at + 1) {
            order[n++] = at;
        }
    }
    for (unsigned k = 0; k < n; k++) {
        const Insn *in = s.in = &p->insn[order[k]];

        if (!usse_supported(in, why)) {
            s.bad = why;
        }
        for (unsigned i = 0; i < in->count && !s.bad; i++) {
            scan(&s, i);
        }
        if (s.bad) {
            error->address = in->address;
            error->code = in->code;
            snprintf(error->reason, sizeof(error->reason), "%s", s.bad);
            return false;
        }
        r->discards |= in->kind == K_KILL;
        r->writes_depth |= in->kind == K_DEPTH;
        if (in->kind == K_SAMPLE) {
            uint16_t reg = in->part[0].src[1].num +
                          usse_step(in, &in->part[0].src[1], 0);
            unsigned t = 0;

            while (t < r->textures && r->texture[t].reg != reg) {
                t++;
            }
            if (t == USSE_MAX_TEXTURES) {
                error->address = in->address;
                error->code = in->code;
                snprintf(error->reason, sizeof(error->reason),
                         "too many textures");
                return false;
            }
            if (t == r->textures) {
                r->texture[r->textures++] = (UsseTexture) {
                    0, USSE_SECONDARY_ATTR, reg };
            }
        }
    }
    /* what the program does not write stays as it was */
    r->reads_pixel = s.pixel_read || s.pixel != 15;
    return true;
}
