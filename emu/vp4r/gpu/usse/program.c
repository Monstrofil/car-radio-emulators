/*
 * A USSE program: the instructions that can be reached from its entry point.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isa.h"

typedef struct {
    Moe moe;
    uint32_t next;          /* address of the next phase, or 0 */
} State;

typedef struct {
    Program *p;
    State *state;
    uint32_t *work;
    unsigned waiting;
    uint32_t code_base;
    UsseRead read;
    void *opaque;
    UsseError *error;
} Load;

static bool stop(Load *l, uint32_t address, uint64_t code, const char *why)
{
    l->error->address = address;
    l->error->code = code;
    snprintf(l->error->reason, sizeof(l->error->reason), "%s", why);
    return false;
}

static int find(const Program *p, uint32_t address)
{
    for (unsigned i = 0; i < p->count; i++) {
        if (p->insn[i].address == address) {
            return i;
        }
    }
    return -1;
}

static bool same_moe(const Moe *a, const Moe *b)
{
    for (int i = 0; i < 4; i++) {
        if (a->swizzle[i] != b->swizzle[i] || a->base[i] != b->base[i] ||
            a->increment[i] != b->increment[i]) {
            return false;
        }
    }
    return true;
}

/* The instruction at "address" is reached with "state". */
static bool reach(Load *l, uint32_t address, const State *state)
{
    Program *p = l->p;
    int i = find(p, address);
    Insn *in;
    uint32_t lo, hi;
    char why[160];

    if (i >= 0) {
        if (!same_moe(&l->state[i].moe, &state->moe) ||
            l->state[i].next != state->next) {
            return stop(l, address, p->insn[i].code,
                        "reached with different register increments or phases");
        }
        return true;
    }
    if (p->count == USSE_MAX_CODE) {
        return stop(l, address, 0, "program too long");
    }
    if (!l->read(l->opaque, address, &lo) ||
        !l->read(l->opaque, address + 4, &hi)) {
        return stop(l, address, 0, "code not mapped");
    }
    in = &p->insn[p->count];
    if (!usse_decode(address, (uint64_t)hi << 32 | lo, in, why)) {
        return stop(l, address, (uint64_t)hi << 32 | lo, why);
    }
    in->next = -1;
    in->target = -1;
    in->moe = state->moe;
    l->state[p->count] = *state;
    l->work[l->waiting++] = p->count++;
    return true;
}

static bool follow(Load *l, unsigned i)
{
    Insn in = l->p->insn[i];
    State s = l->state[i];

    if (in.sets_step) {
        memcpy(s.moe.swizzle, in.set.swizzle, sizeof(s.moe.swizzle));
        memcpy(s.moe.increment, in.set.increment, sizeof(s.moe.increment));
    }
    if (in.sets_base) {
        memcpy(s.moe.base, in.set.base, sizeof(s.moe.base));
    }
    if (in.kind == K_PHASE) {
        s.next = in.phase.next ? l->code_base + in.phase.next * 8 : 0;
        if (!s.next != (in.phase.wait == 7)) {
            return stop(l, in.address, in.code,
                        "PHAS: last phase and wait condition do not agree");
        }
    }
    if (in.kind == K_BRANCH) {
        l->p->branches = true;
        if (!reach(l, in.address + in.jump * 8, &s)) {
            return false;
        }
        if (in.pred == P_ALWAYS) {
            return true;
        }
    }
    if (!in.end) {
        return reach(l, in.address + 8, &s);
    }
    if (s.next) {
        uint32_t next = s.next;

        l->p->insn[i].next = next;      /* an address until the end */
        if (!same_moe(&s.moe, &MOE_RESET)) {
            return stop(l, in.address, in.code,
                        "register increments at the end of a phase");
        }
        s.next = 0;
        return reach(l, next, &s);
    }
    return true;
}

static int by_address(const void *a, const void *b)
{
    const Insn *x = a, *y = b;

    return x->address < y->address ? -1 : x->address > y->address;
}

bool usse_load(uint32_t address, uint32_t code_base, UsseRead read,
               void *opaque, Program *p, UsseError *error)
{
    Load l = { .p = p, .code_base = code_base, .read = read, .opaque = opaque,
               .error = error };
    State first;
    bool ok;

    memset(&first, 0, sizeof(first));
    first.moe = MOE_RESET;
    memset(p, 0, sizeof(*p));
    p->insn = calloc(USSE_MAX_CODE, sizeof(*p->insn));
    l.state = calloc(USSE_MAX_CODE, sizeof(*l.state));
    l.work = calloc(USSE_MAX_CODE, sizeof(*l.work));
    ok = p->insn && l.state && l.work;
    if (!ok) {
        stop(&l, address, 0, "out of memory");
    }
    ok = ok && reach(&l, address, &first);
    while (ok && l.waiting) {
        ok = follow(&l, l.work[--l.waiting]);
    }
    if (ok) {
        qsort(p->insn, p->count, sizeof(*p->insn), by_address);
        p->entry = find(p, address);
        for (unsigned i = 0; i < p->count; i++) {
            Insn *in = &p->insn[i];

            if (in->next != -1) {
                in->next = find(p, in->next);
            }
            if (in->kind == K_BRANCH) {
                in->target = find(p, in->address + in->jump * 8);
            }
        }
    }
    if (ok && !p->branches) {       /* phases must not lead back */
        unsigned steps = 0;

        for (int at = p->entry; at >= 0 && ok; steps++) {
            at = p->insn[at].end ? p->insn[at].next : at + 1;
            if (steps == p->count) {
                ok = stop(&l, address, 0, "phases go round in a circle");
            }
        }
    }
    free(l.state);
    free(l.work);
    if (!ok) {
        usse_unload(p);
    }
    return ok;
}

void usse_unload(Program *p)
{
    free(p->insn);
    memset(p, 0, sizeof(*p));
}
