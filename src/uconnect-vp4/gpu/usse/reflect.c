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
    uint64_t written[2];    /* primary attributes */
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
            if (write) {
                s->written[n / 64] |= UINT64_C(1) << (n % 64);
            } else if (s->branches ||
                       !(s->written[n / 64] >> (n % 64) & 1)) {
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
                which = o->type != T_F32 && o->type != T_F16 ? bytes(o, 0)
                        : channels(o, p->read ? p->read : in->kind == K_TEST
                                               ? 1u << in->tst.channel : 15);
                break;
            case K_MOVE:
                which = channels(o, p->mask);
                break;
            case K_PACK:
                if (in->pair) {         /* x, y in one and z, w in the other */
                    which = 0;
                    for (unsigned c = 0; c < 4; c++) {
                        unsigned swz = p->src[0].swz[c];

                        if (p->mask >> c & 1 && swz / 2 == k) {
                            which |= bytes(o, swz % 2);
                        }
                    }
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
                        : channels(o, in->smp.lod == 3 ? 15 : in->smp.lod != 0);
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
            which = !in->smp.convert ? 0xf : in->smp.convert == 2 ? 0xff : 0xffff;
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

static void note(UsseReflection *r, const Insn *in)
{
    unsigned n = 0;

    if (!in->unused) {
        return;
    }
    while (n < r->notes && r->note[n].format != usse_format_name[in->format]) {
        n++;
    }
    if (n == USSE_MAX_NOTES) {
        return;                 /* cannot be: fewer formats have such bits */
    }
    if (n == r->notes) {
        r->note[r->notes++] = (UsseNote) { usse_format_name[in->format],
                                           in->address, in->code, 0 };
    }
    r->note[n].bits |= in->unused;
}

bool usse_reflect(const Program *p, UsseReflection *r, UsseError *error)
{
    Scan s = { .r = r, .branches = p->branches };
    unsigned order[USSE_MAX_CODE], n = 0;
    char why[160] = "";

    memset(r, 0, sizeof(*r));
    r->length = p->count;
    r->loops = p->loops;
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
        r->instructions += in->count;
        note(r, in);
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
                    0, USSE_SECONDARY_ATTR, reg, false };
            }
            r->texture[t].raw |= !in->smp.convert;
        }
    }
    for (int n = 0; n < 2 && p->branches; n++) {
        r->primary_unsure[n] = r->primary[n] & s.written[n];
    }
    /* what the program does not write stays as it was */
    r->reads_pixel = s.pixel_read || s.pixel != 15;
    return true;
}

/* ---- neighbouring pixels ---- */

bool usse_derives(const Insn *in)
{
    for (unsigned n = 0; n < in->parts; n++) {
        if (in->part[n].op == OP_DSX || in->part[n].op == OP_DSY) {
            return true;
        }
    }
    return in->kind == K_SAMPLE && in->smp.lod < 2;
}

/*
 * The primary attributes that an instruction reads and writes. False: it reads
 * other registers too, or it is not known what.
 */
static bool attributes(const Insn *in, uint64_t read[2], uint64_t written[2])
{
    UsseReflection r = { 0 };
    Scan s = { .r = &r, .in = in, .branches = true };
    bool only = true;

    for (unsigned i = 0; i < in->count; i++) {
        scan(&s, i);
    }
    for (unsigned n = 0; n < in->parts; n++) {
        for (unsigned k = 0; k < in->part[n].nsrc; k++) {
            only &= in->part[n].src[k].bank == USSE_PRIMARY;
        }
    }
    memcpy(read, r.primary, sizeof(r.primary));
    memcpy(written, s.written, sizeof(s.written));
    return only && !s.bad;
}

/*
 * A derivative is the difference to the neighbouring pixels, so all four of a
 * square have to be at it. After a branch that depends on the pixel they need
 * not be: another may have gone the other way and may have written the register.
 * The attributes as they were loaded are still known, though: their derivatives
 * can be taken at the beginning.
 */
void usse_find_alone(Program *p)
{
    static const uint8_t split = 1, seen = 2;
    struct {
        uint64_t writes[2];         /* the instruction itself */
        uint64_t written[2];        /* on any way that leads here */
        uint8_t flags;
        bool waiting;
    } state[USSE_MAX_CODE] = { 0 };
    int work[USSE_MAX_CODE], to[2];
    unsigned waiting = 0;
    uint64_t read[2], own[2];

    for (unsigned i = 0; i < p->count; i++) {
        attributes(&p->insn[i], read, state[i].writes);
    }
    work[waiting++] = p->entry;
    state[p->entry].flags = seen;
    while (waiting) {               /* until nothing is added any more */
        int at = work[--waiting];
        const Insn *in = &p->insn[at];
        uint8_t flags = state[at].flags;

        state[at].waiting = false;
        if (in->kind == K_BRANCH && in->pred != P_ALWAYS) {
            flags |= split;
        }
        for (unsigned n = usse_successors(p, at, to); n--; ) {
            bool more = flags & ~state[to[n]].flags;

            for (int k = 0; k < 2; k++) {
                uint64_t w = state[at].written[k] | state[at].writes[k];

                more |= (w & ~state[to[n]].written[k]) != 0;
                state[to[n]].written[k] |= w;
            }
            state[to[n]].flags |= flags;
            if (more && !state[to[n]].waiting) {
                state[to[n]].waiting = true;
                work[waiting++] = to[n];
            }
        }
    }
    for (unsigned i = 0; i < p->count; i++) {
        Insn *in = &p->insn[i];

        in->alone = state[i].flags & split;
        in->ahead = in->alone && in->kind == K_FLOAT && usse_derives(in) &&
                    attributes(in, read, own) &&
                    !(read[0] & state[i].written[0]) &&
                    !(read[1] & state[i].written[1]);
    }
}

static bool misfit(const Insn *in, UsseError *error, const char *why)
{
    error->address = in->address;
    error->code = in->code;
    snprintf(error->reason, sizeof(error->reason), "%s", why);
    return false;
}

/* The first instruction where a way without EMIT ends, or NULL */
static const Insn *no_emit(const Program *p)
{
    bool seen[USSE_MAX_CODE] = { false };
    int work[USSE_MAX_CODE], to[2];
    unsigned waiting = 0;

    work[waiting++] = p->entry;
    seen[p->entry] = true;
    while (waiting) {
        int at = work[--waiting];
        const Insn *in = &p->insn[at];
        unsigned n = usse_successors(p, at, to);

        if (in->kind == K_EMIT) {
            continue;
        }
        if (!n) {
            return in;
        }
        while (n--) {
            if (!seen[to[n]]) {
                seen[to[n]] = true;
                work[waiting++] = to[n];
            }
        }
    }
    return NULL;
}

bool usse_fits(const Program *p, const UsseReflection *r, UsseStage stage,
               const uint64_t loaded[2], UsseError *error)
{
    const Insn *first = &p->insn[p->entry], *in;
    bool vertex = stage == USSE_VERTEX;

    for (unsigned i = 0; i < p->count; i++) {
        in = &p->insn[i];
        if (vertex && in->kind != K_SAMPLE && usse_derives(in)) {
            return misfit(in, error, "derivative in a vertex program");
        }
        if (!vertex && usse_derives(in) && in->alone && !in->ahead) {
            return misfit(in, error, "needs the neighbouring pixels, which may "
                          "have taken another branch");
        }
        if ((vertex && in->kind == K_KILL) ||
            (in->kind == K_EMIT && (!vertex || in->emit != 5))) {
            return misfit(in, error, "instruction does not belong to this stage");
        }
    }
    for (unsigned n = 0; n < USSE_MAX_REGS; n++) {
        uint64_t missing = r->primary[n / 64] & ~r->primary_unsure[n / 64] &
                           ~loaded[n / 64];

        if (missing >> (n % 64) & 1) {
            char why[80];

            snprintf(why, sizeof(why), "reads primary attribute %u, which "
                     "nothing has loaded", n);
            return misfit(first, error, why);
        }
    }
    in = vertex ? no_emit(p) : NULL;
    return !in || misfit(in, error, "vertex program ends without EMIT");
}
