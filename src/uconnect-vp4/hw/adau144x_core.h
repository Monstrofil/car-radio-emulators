/*
 * Instruction core of the Analog Devices ADAU1442/1445/1446 ("Sigma200"), plain C without QEMU.
 *
 * The data sheet describes the memories, the number format (5.23, 56 bit accumulators), the 3584 instructions
 * a sample, the start pulse and the registers. It does not describe the instructions: Analog Devices publishes
 * none, SigmaStudio only emits code. What follows was worked out from software that every radio of this kind
 * carries, and each point says from what:
 *   [gen]  the radio's DSP driver contains a small code generator for equaliser filters, with fields it fills in
 *          for multiply, store, jump and no operation, and known double precision biquads as its product;
 *   [use]  the only reading under which a known algorithm in the loaded program (sine generator, Goertzel detector,
 *          filter cascade, limiter, coefficient slewing, safe load) works with the parameters the driver computes;
 *   [assumed] no evidence, but no effect on the programs seen either.
 * An instruction outside of this is reported and skipped, never guessed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Instruction word, 43 bits:  D = [42:29] data address, C = [28:16] coefficient address, op = [15:0]
 *   op [15:13]  1..3: accumulator A0..A2 = source +- data[D] * coefficient[C]    [gen] A0, [use] A1 and A2
 *               5: data pointer DP = coefficient[C]                              [use]
 *               6: coefficient pointer CP = data[D]                              [use]
 *               7: data[D] = source                                              [gen]
 *               0: control, selected by D                                        [gen] jump, [use]
 *   op [12:9]   source: 0 none, 1..3 A0..A2, 5 A0 and DP, 6 A0 or DP, 8 |A0|, 9 the low 23 bits of A0 (as a fraction),
 *               10 A0 >> 23                                                      [gen] 0 1 9 10, [use] the others
 *   op [8]      C is relative to CP;  op [7]  D is relative to DP                [use]
 *   op [6]      subtract the product                                             [use]
 *   op [5]      only if the condition op[2:0] holds, inverted by op[4]           [use]
 *   op [3]      set the flags from the result                                    [use]
 */
#ifndef ADAU144X_CORE_H
#define ADAU144X_CORE_H
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

#define ADAU_ONE        (1 << 23)
#define ADAU_FRAME      3584                    /* instructions a sample at 48 kHz, data sheet */
#define ADAU_IN         0x2000
#define ADAU_OUT        0x20c0
#define ADAU_START      0x10                    /* the program starts at 0x2010, data sheet */

typedef struct AdauInsn {
    uint16_t d, c;
    uint8_t kind, src, flags, cond;             /* cond: 0 always, else op[5:0] & 0x37 */
    uint8_t dst;
    uint16_t moving, offset;                    /* masks: the address moves with the frame, with loops */
    uint16_t row;                               /* how many instructions from here on are plain or nothing */
    uint16_t nops;                              /* and how many are nothing */
} AdauInsn;

/* The first four do the bulk of the work: direct addresses, no condition, no flags */
enum { K_NOP, K_MAC_PLAIN, K_STORE_PLAIN, K_PARAM_PLAIN, K_MAC0, K_MAC1, K_MAC2, K_DP, K_CP, K_STORE, K_PARAM, K_JUMP, K_LOOP, K_CTRL, K_BAD };
enum { F_CREL = 1, F_DREL = 2, F_SUB = 4, F_SET = 8 };

typedef struct AdauCore {
    int32_t coef[0x2000];                       /* coefficient space: RAM, ROM from 0x1000 on */
    int32_t data[0x4000];                       /* data space: RAM, inputs at 0x2000, outputs at 0x20c0, constants */
    uint64_t prog[0x1000];
    AdauInsn insn[0x1000];
    uint32_t mp;                                /* levels the program gave to the MP pins */
    uint32_t modulo;                            /* register E21F: data RAM from here on does not move */
    int64_t acc[4];                             /* [0] is always 0 */
    int32_t dp, cp, cp_saved, co, lin;
    uint32_t frame_off, loop_count, loop_reg, loop_start, loop_end;
    int pointer_mode;
    bool started;                               /* the program has reached its start address once */
    bool f_zero, f_neg, f_a0_above;
    uint32_t pc, peak;
    uint64_t frames, instructions, overflows, overruns;
    uint32_t bad_pc;                            /* 1 + address of an instruction without meaning here */
    void (*mp_write)(void *opaque, int pin, bool level);
    void *opaque;
} AdauCore;

static inline int32_t adau_sext28(uint32_t v) { return (int32_t)(v << 4) >> 4; }

/* Coefficient ROM: a sine of 256 steps, then powers of two; 0x1108 is 1.0 and 0x111f one LSB  [use] */
static void adau_core_init(AdauCore *s)
{
    for (int i = 0; i <= 256; i++) {
        s->coef[0x1000 + i] = (int32_t)lrint(sin(i * M_PI / 128) * ADAU_ONE);
    }
    for (int i = 0x105; i <= 0x11f; i++) {
        s->coef[0x1000 + i] = 1 << (0x11f - i);
    }
    s->data[0x3ffd] = ADAU_ONE;                 /* and 0x3ffe reads as 0  [use] */
    s->modulo = 0x1f00;
}

static void adau_core_reset(AdauCore *s)
{
    s->dp = s->cp = s->cp_saved = s->co = s->lin = 0;
    s->frame_off = s->loop_count = s->loop_reg = s->loop_start = s->loop_end = 0;
    s->pointer_mode = 0;
    s->started = false;
    memset(s->acc, 0, sizeof(s->acc));
    memset(&s->data[ADAU_OUT], 0, 24 * sizeof(s->data[0]));
    s->f_zero = s->f_neg = s->f_a0_above = false;
    s->pc = 0;
    s->mp = 0;
}

/* Special coefficient addresses. 0x1800 + n: use the pointer, then add n - 5 to it  [use: the filter cascade] */
static inline bool adau_step(uint16_t a) { return (a & 0x1ff0) == 0x1800; }

static void adau_decode(AdauCore *s, unsigned addr)
{
    uint64_t w = s->prog[addr];
    uint16_t d = (w >> 29) & 0x3fff, c = (w >> 16) & 0x1fff, op = w;
    AdauInsn *i = &s->insn[addr];
    bool c_ok, d_ok;

    *i = (AdauInsn) { .d = d, .c = c, .src = (op >> 9) & 15, .kind = K_BAD };
    i->flags = (op & 0x100 ? F_CREL : 0) | (op & 0x80 ? F_DREL : 0) | (op & 0x40 ? F_SUB : 0) | (op & 8 ? F_SET : 0);
    i->cond = op & 0x20 ? op & 0x37 : 0;
    if (d == 0x301d) {                          /* loop to C; the whole op field is the count, 0: as loaded by 0x3030 */
        i->kind = K_LOOP;
        i->cond = 0;
        return;
    }
    if (op & 0x20 ? (op & 7) < 2 || (op & 7) == 4 : op & 0x17) {
        return;                                 /* a condition not seen */
    }
    c_ok = c < 0x1000 || adau_step(c) || c == 0x1fff || (c < 0x1120 && (i->flags & F_CREL || s->coef[c] || c == 0x1000));
    d_ok = d < 0x2018 || d == 0x3ffc || d == 0x3ffd || d == 0x3ffe || (d >= 0x3000 && d < 0x3010);
    switch (op >> 13) {
    case 0:
        if (d == 0x3ff7) {                      /* coefficient[C] = source; 0x1240 + n: pin MPn, data sheet */
            i->kind = i->src && (c < 0x1000 || adau_step(c) || c == 0x1241) ? K_PARAM : K_BAD;
        } else if (d == 0x3018 && !(op & 0xffc8)) {
            i->kind = K_JUMP;
        } else if (d == 0x3018) {
            i->kind = K_BAD;
        } else if (op == 0) {
            i->kind = !d && !c ? K_NOP : K_CTRL;
        }
        break;
    case 1: case 2: case 3:
        i->kind = c_ok && d_ok ? K_MAC0 + (op >> 13) - 1 : K_BAD;
        break;
    case 5:
        i->kind = op == 0xa000 && c < 0x1000 ? K_DP : K_BAD;
        break;
    case 6:
        i->kind = op == 0xc000 && (d < 0x2000 || d == 0x3ffc) ? K_CP : K_BAD;
        break;
    case 7:
        i->kind = d < 0x2000 || (d >= 0x20c0 && d < 0x20d8) || (d >= 0x3000 && d < 0x3010) ? K_STORE : K_BAD;
        break;
    }
    if (i->kind >= K_MAC0 && i->kind <= K_MAC2 && (i->src > 10 || i->src == 4 || i->src == 7)) {
        i->kind = K_BAD;
    }
    if (i->kind == K_STORE && (i->src == 0 || i->src > 10 || i->src == 4 || i->src == 7)) {
        i->kind = K_BAD;
    }
    if (i->cond || i->flags || i->src > 3 || c >= 0x1800 || (d >= 0x3000 && d < 0x3ffd && d != 0x3ff7)) {
        return;
    }
    i->moving = d < s->modulo ? 0xffff : 0;
    i->offset = c < 0x1000 ? 0xffff : 0;
    if (i->kind >= K_MAC0 && i->kind <= K_MAC2) {
        i->dst = i->kind - K_MAC0 + 1;
        i->kind = K_MAC_PLAIN;
    } else if (i->kind == K_STORE && d < 0x2000) {
        i->kind = K_STORE_PLAIN;
    } else if (i->kind == K_PARAM && c < 0x1000) {
        i->kind = K_PARAM_PLAIN;
    }
}

/* Once after the program, the border of the moving RAM or both have changed */
static void adau_decode_all(AdauCore *s)
{
    unsigned row = 0, nops = 0;
    for (int a = 0xfff; a >= 0; a--) {
        adau_decode(s, a);
        row = s->insn[a].kind <= K_PARAM_PLAIN ? row + 1 : 0;
        nops = s->insn[a].kind == K_NOP ? nops + 1 : 0;
        s->insn[a].row = row;
        s->insn[a].nops = nops;
    }
}

/* The accumulators have 56 bits; the host's 64 are cut where the difference can show */
static inline int64_t adau_wrap(int64_t a) { return (int64_t)((uint64_t)a << 8) >> 8; }

static inline int64_t adau_source(const AdauCore *s, int n)
{
    int64_t a0 = adau_wrap(s->acc[1]);
    switch (n) {
    case 0: case 1: case 2: case 3: return s->acc[n];
    case 5: return ((a0 >> 23) & s->dp) * ADAU_ONE;
    case 6: return ((a0 >> 23) | s->dp) * ADAU_ONE;
    case 8: return a0 < 0 ? -a0 : a0;
    case 9: return (a0 & (ADAU_ONE - 1)) * ADAU_ONE;
    default: return a0 >> 23;
    }
}

/* Upper half of an accumulator. That it saturates is [assumed]; it cuts instead of rounding  [gen] */
static inline int32_t adau_high(AdauCore *s, int64_t a)
{
    a = adau_wrap(a) >> 23;
    if (a > 0x7ffffff || a < -0x8000000) {
        s->overflows++;
        return a < 0 ? -0x8000000 : 0x7ffffff;
    }
    return a;
}

/* Data RAM below the border moves one place a sample: what was written to X is read at X - 1 next time  [gen] */
static inline int32_t *adau_ram(AdauCore *s, uint32_t a)
{
    a &= 0x1fff;
    if (a < s->modulo) {
        a += s->frame_off;
        a -= a >= s->modulo ? s->modulo : 0;
    }
    return &s->data[a];
}

static inline int32_t *adau_data(AdauCore *s, const AdauInsn *i)
{
    if (i->d >= 0x3000) {                       /* 0x3000 + n: use the pointer, then add n - 5  [use] */
        int32_t *p;
        if (i->flags & F_DREL) {
            p = adau_ram(s, s->dp);
            s->dp += i->d - 0x3005;
        } else {                                /* the start-up loop that clears all of the RAM */
            p = &s->data[s->lin & 0x1fff];
            s->lin += i->d - 0x3005;
        }
        return p;
    }
    return adau_ram(s, i->d + (i->flags & F_DREL ? s->dp : 0));
}

static inline int32_t adau_read_data(AdauCore *s, const AdauInsn *i)
{
    if (i->d == 0x3ffc) {
        return s->dp;                           /* [use] */
    }
    return i->d >= 0x3ffd || (i->d >= 0x2000 && i->d < 0x3000) ? s->data[i->d] : *adau_data(s, i);
}

/* Address in the coefficient space; direct ones move with an offset that loops advance  [use] */
static inline uint32_t adau_param(AdauCore *s, const AdauInsn *i)
{
    uint32_t a;
    if (adau_step(i->c)) {
        int step = (i->c & 15) - 5;
        a = i->flags & F_CREL ? s->cp : s->co;
        s->cp += i->flags & F_CREL ? step : 0;
        s->co += step;
        return a & 0xfff;
    }
    return i->flags & F_CREL ? i->c + s->cp : i->c < 0x1000 ? (i->c + s->co) & 0xfff : i->c;
}

static inline int32_t adau_read_param(AdauCore *s, const AdauInsn *i)
{
    uint32_t a;
    if (i->c == 0x1fff) {
        return s->cp;                           /* [use] */
    }
    a = adau_param(s, i);
    return s->coef[a & 0x1fff];
}

static inline bool adau_cond(const AdauCore *s, int cond)
{
    bool r;
    switch (cond & 7) {
    case 2: r = s->f_a0_above; break;           /* A0 > A1 */
    case 3: r = !s->f_a0_above; break;          /* A0 <= A1 */
    case 5: r = !s->f_neg; break;
    case 6: r = !s->f_zero; break;
    default: r = s->f_neg || s->f_zero; break;  /* 7 */
    }
    return r ^ !!(cond & 0x10);
}

static void adau_write_param(AdauCore *s, const AdauInsn *i, int32_t v)
{
    uint32_t a = adau_param(s, i);
    if (a < 0x1000) {
        s->coef[a] = v;
    } else if (a >= 0x1240 && a < 0x124c) {
        int pin = a - 0x1240;
        bool level = v != 0;
        if (level != !!(s->mp & 1u << pin)) {
            s->mp ^= 1u << pin;
            if (s->mp_write) {
                s->mp_write(s->opaque, pin, level);
            }
        }
    }
}

static bool adau_control(AdauCore *s, const AdauInsn *i)
{
    switch (i->d) {
    case 0x3018: return true;
    case 0x301c: s->pointer_mode = i->c; return true;   /* which of the RAM pointers 0x30xx without DP means */
    case 0x3006:                                        /* 5: the one that moves the RAM, once a sample  [use] */
        if (s->pointer_mode == 5) {
            s->frame_off = s->frame_off + 1 >= s->modulo ? 0 : s->frame_off + 1;
        } else {
            s->lin++;
        }
        return true;
    case 0x301e: s->cp_saved = s->cp; return true;
    case 0x301f: s->cp = s->cp_saved; return true;
    case 0x3020: return true;                           /* before a filter cascade; effect not known */
    case 0x3021: s->co = 0; return true;
    case 0x3026: s->lin = 0; return true;               /* both after a loop, with C = 0x1000  [assumed] */
    case 0x302b: s->co = 0; return true;
    case 0x3027: return true;                           /* 1 before and 0 after the RAM is cleared; not known */
    case 0x3030: s->loop_reg = s->coef[(i->c + s->co) & 0xfff]; return true;
    case 0:
        if (adau_step(i->c)) {
            s->co += (i->c & 15) - 5;
            return true;
        }
    }
    return false;
}

/* A row of plain instructions */
static inline void adau_plain(AdauCore *s, const AdauInsn *i, uint32_t n)
{
    const uint32_t off = s->frame_off, co = s->co, modulo = s->modulo;
    int64_t acc[4];

    memcpy(acc, s->acc, sizeof(acc));

    for (; n; n--, i++) {
        uint32_t a = i->d + (off & i->moving);
        a -= a >= modulo && i->moving ? modulo : 0;
        if (i->kind == K_MAC_PLAIN) {
            acc[i->dst] = acc[i->src] + (int64_t)s->data[a] * s->coef[(i->c + (co & i->offset)) & 0x1fff];
        } else if (i->kind == K_STORE_PLAIN) {
            s->data[a] = adau_high(s, acc[i->src]);
        } else if (i->kind == K_PARAM_PLAIN) {
            s->coef[(i->c + co) & 0xfff] = adau_high(s, acc[i->src]);
        } else {
            uint32_t skip = MIN(i->nops, n) - 1;
            i += skip;
            n -= skip;
        }
    }
    memcpy(s->acc, acc, sizeof(acc));
}

/* One audio sample: from the present place in the program to its jump back to the start */
static void adau_frame(AdauCore *s)
{
    uint32_t pc = s->pc, n = 0;
    int jump = -1;                              /* a jump takes effect after one more instruction  [gen] */

    for (;;) {
        const AdauInsn *i = &s->insn[pc];
        uint32_t next = pc + 1;
        bool run;

        if (i->row > 1 && jump < 0) {           /* all but the last one, which may end a loop */
            uint32_t row = i->row - 1;
            if (s->loop_count && s->loop_end >= pc && s->loop_end - pc < row) {
                row = s->loop_end - pc;
            }
            if (pc < ADAU_START && pc + row > ADAU_START) {
                row = 0;
            }
            adau_plain(s, i, row);
            n += row;
            pc += row;
            i += row;
            next = pc + 1;
        }
        run = !i->cond || adau_cond(s, i->cond);
        if (jump >= 0) {
            next = jump;
            jump = -1;
        } else if (s->loop_count && pc == s->loop_end) {
            if (--s->loop_count) {
                next = s->loop_start;
            }
        }
        switch (i->kind) {
        case K_NOP: case K_MAC_PLAIN: case K_STORE_PLAIN: case K_PARAM_PLAIN:
            adau_plain(s, i, 1);
            break;
        case K_MAC0: case K_MAC1: case K_MAC2: {
            int64_t p, r;
            if (!run) {
                break;
            }
            p = (int64_t)adau_read_data(s, i) * adau_read_param(s, i);
            r = adau_source(s, i->src) + (i->flags & F_SUB ? -p : p);
            r = adau_wrap(r);
            s->acc[i->kind - K_MAC0 + 1] = r;
            if (i->flags & F_SET) {
                s->f_zero = !r;
                s->f_neg = r < 0;
                s->f_a0_above = adau_wrap(s->acc[1]) > adau_wrap(s->acc[2]);
            }
            break;
        }
        case K_DP: s->dp = s->coef[(i->c + s->co) & 0xfff]; break;
        case K_CP: s->cp = i->d == 0x3ffc ? s->dp : *adau_ram(s, i->d); break;
        case K_STORE:
            if (run) {
                int32_t v = adau_high(s, adau_source(s, i->src));
                if (i->d >= ADAU_OUT && i->d < ADAU_OUT + 24) {
                    s->data[i->d] = v >= ADAU_ONE ? ADAU_ONE - 1 : v < -ADAU_ONE ? -ADAU_ONE : v;
                } else {
                    *adau_data(s, i) = v;
                }
            }
            break;
        case K_PARAM:
            if (run) {
                adau_write_param(s, i, adau_high(s, adau_source(s, i->src)));
            }
            break;
        case K_JUMP:
            jump = run ? i->c : -1;
            break;
        case K_LOOP:
            s->loop_count = (uint32_t)(s->prog[pc] & 0xffff) ?: s->loop_reg;
            s->loop_start = pc + 1;
            s->loop_end = i->c;
            break;
        case K_CTRL:
            if (adau_control(s, i)) {
                break;
            }
            /* fall through */
        default:
            if (!s->bad_pc) {
                s->bad_pc = pc + 1;
            }
        }
        n++;
        pc = next & 0xfff;
        if (pc == ADAU_START && next == ADAU_START && n > 1) {
            s->pc = pc;                         /* waits here for the start pulse, data sheet */
            break;
        }
        /* before its first sample the program clears the memories, which takes longer than a sample */
        if (n >= (s->started ? 1 : 8) * ADAU_FRAME) {
            s->overruns++;
            s->pc = ADAU_START;
            break;
        }
    }
    s->started = true;
    s->peak = n;
    s->instructions += n;
    s->frames++;
}
#endif
