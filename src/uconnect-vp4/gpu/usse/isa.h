/*
 * USSE instructions as the interpreter and the translator see them.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_ISA_H
#define USSE_ISA_H

#include "usse.h"

typedef enum {
#define X(name, bits) FMT_##name,
#include "table.h"
    USSE_FORMATS(X)
#undef X
    FMT_COUNT,              /* of the SGX544 */
    FMT_BEFORE_SGX530 = FMT_COUNT - 1,
#define X(name, bits) FMT_##name,
    USSE_FORMATS_SGX530(X)
#undef X
    FMT_ALL
} Format;

/* what a register, or part of it, holds */
typedef enum {
    T_F32, T_F16, T_C10, T_U8, T_S8, T_O8, T_U16, T_S16, T_U32, T_S32, T_BAD
} Type;

/* a swizzle selects one of these for each channel */
enum { S_X, S_Y, S_Z, S_W, S_0, S_1, S_2, S_HALF, S_BAD };

typedef enum {
    /* vectors of floats, by "Part" */
    OP_NONE, OP_MAD, OP_MUL, OP_ADD, OP_SUB, OP_SUBFLR, OP_DSX, OP_DSY,
    OP_MIN, OP_MAX, OP_DP, OP_SSQ, OP_RCP, OP_RSQ, OP_LOG, OP_EXP, OP_MOV,
    /* one register of bits */
    OP_AND, OP_OR, OP_XOR, OP_SHL, OP_ROL, OP_SHR, OP_ASR,
    /* integers; type of the operands tells width and sign */
    OP_IADD, OP_ISUB, OP_IMUL,
    /* 8-bit fractions */
    OP_FPADD, OP_FPSUB, OP_FPMUL,
    OP_COUNT
} Op;

typedef enum {
    K_FLOAT,        /* one or two Parts */
    K_BITS, K_MOVE, K_PACK, K_TEST, K_TESTMASK, K_SOP, K_IMA8, K_IMA16,
    K_IMA32, K_LIMM, K_SAMPLE, K_LOAD, K_STORE, K_KILL, K_DEPTH, K_EMIT,
    K_PHASE, K_BRANCH, K_NOP,   /* K_NOP: also SMLSI and SMBO, once decoded */
} Kind;

typedef enum {
    P_ALWAYS, P_P0, P_P1, P_P2, P_P3, P_NOT0, P_NOT1, P_NOT2, P_PER_CHANNEL
} Pred;

typedef struct {
    UsseBank bank;
    int num;                /* first register; USSE_INTERNAL: 0 to 2 */
    int32_t value;          /* USSE_IMMEDIATE */
    Type type;
    uint8_t swz[4];
    bool neg, abs;
    bool gpi;               /* an internal register that external repeats
                             * leave alone */
    int index;              /* 0, or 1 + the index register that is added to
                             * num, times scale */
    int scale;              /* registers per step of a repeat or index */
    uint8_t field;          /* 0 destination, 1 to 3 sources 0 to 2: selects
                             * what Moe holds for it */
} Operand;

typedef struct {
    Op op;
    Operand dst;
    Operand src[3];
    unsigned nsrc;
    uint8_t mask;           /* channels written */
    uint8_t read;           /* channels of the sources; 0: as mask */
} Part;

/* factors of the SOP instructions */
typedef enum {
    F_ZERO, F_SRC0, F_SRC1, F_SRC2, F_SRC0A, F_SRC1A, F_SRC2A
} Factor;
typedef struct {
    Factor factor;
    bool complement;        /* 1 - factor */
} SopTerm;
typedef struct {            /* src1 * term[0] op src2 * term[1] */
    SopTerm term[2];
    uint8_t op;             /* 0 +, 1 -, 2 min, 3 max */
} SopHalf;

typedef enum { REP_NONE, REP_STEP, REP_EXTERNAL, REP_INTERNAL, REP_BOTH } Rep;

/* What SMLSI and SMBO have set, for destination, source 0, 1, 2 */
typedef struct {
    bool swizzle[4];        /* the increment is four offsets of 2 bits */
    uint8_t increment[4];
    uint16_t base[4];
} Moe;
#define MOE_RESET (Moe) { .increment = { 1, 1, 1, 1 } }

typedef struct {
    uint32_t address;
    uint64_t code;
    Format format;
    Kind kind;
    Pred pred;
    bool end;
    uint64_t unused;        /* bits that are set and have no known effect */

    Rep rep;
    unsigned count;         /* iterations, at least 1 */
    Moe moe;

    unsigned parts;
    Part part[2];
    /* part[0] holds the operands of the other kinds as well */

    bool scale;             /* K_PACK: 0 to 255 is 0 to 1 */
    bool pair;              /* K_PACK: src[0].xy and src[1].xy are the source */
    uint8_t test;           /* K_MOVE, conditional: 0 ==, 1 !=, 2 <, 3 <= */
    bool conditional;

    struct {                /* K_TEST, K_TESTMASK */
        uint8_t zero, sign; /* 0 any, 1 is (zero, negative), 2 is not */
        bool both;          /* and, not or */
        uint8_t channel;
        uint8_t mask_type;
        int pdst;
        bool write;         /* also the result of the operation */
    } tst;

    SopHalf colour, alpha;  /* K_SOP */
    bool complement1[2];    /* K_SOP: 1 - src1, colour and alpha */

    struct {                /* K_IMA8, K_IMA16, K_IMA32: a * b + c */
        bool negate;        /* K_IMA8, K_IMA32: - c */
        uint8_t half[3];    /* byte or half of each source */
        bool saturate;
        uint8_t sn;
    } ima;

    uint32_t imm;           /* K_LIMM */

    struct {                /* K_SAMPLE */
        uint8_t dim, lod, mode;
        uint8_t convert;    /* 0 as the texture: U8x4, 2 F16, 3 F32 */
    } smp;

    struct {                /* K_LOAD, K_STORE */
        unsigned elements;
        uint8_t mode, step;
        bool decrement, range;
    } mem;

    struct {                /* K_PHASE */
        uint32_t next;      /* code words / 2 from the code base */
        uint8_t rate, wait, temps;
    } phase;

    int next;               /* where it goes on after "end": the next phase's
                             * first instruction, or -1; set by usse_load */
    int target;             /* K_BRANCH: index; set by usse_load */
    bool leader;            /* a block begins here; set by usse_load */
    bool alone;             /* behind a branch: the neighbouring pixels may be
                             * elsewhere; set by usse_find_alone */
    bool ahead;             /* alone, but a derivative of attributes that are
                             * as they were at the beginning */
    int32_t jump;           /* K_BRANCH, in instructions */
    bool link, ret;
    uint8_t emit;           /* K_EMIT: target */
    uint32_t emit_flags;    /* the bits not understood */

    /* SMLSI, SMBO: what they set */
    bool sets_step, sets_base;
    Moe set;
} Insn;

/* Decode one instruction, but not what depends on the ones before it (moe). */
bool usse_decode(uint32_t address, uint64_t code, Insn *insn, char reason[160]);
bool usse_decode_core(UsseCore core, uint32_t address, uint64_t code, Insn *insn,
                      char reason[160]);

/*
 * Is the meaning of a decoded instruction known, and done in the interpreter
 * and the translator?
 */
bool usse_supported(const Insn *insn, char reason[160]);

/* Does it need the neighbouring pixels in a fragment program? */
bool usse_derives(const Insn *insn);

/* The registers added to an operand in iteration i */
int usse_step(const Insn *insn, const Operand *o, unsigned i);

/* Text of an instruction */
void usse_disassemble(const Insn *insn, char *out, size_t size);

/*
 * A whole program: all that can be reached from the entry point, in the order
 * of addresses, phases included.
 */
typedef struct {
    Insn *insn;
    unsigned count;
    unsigned entry;
    bool branches;
    bool loops;
} Program;
bool usse_load(uint32_t address, uint32_t code_base, UsseRead read,
               void *opaque, Program *program, UsseError *error);
bool usse_load_core(UsseCore core, uint32_t address, uint32_t code_base,
                    UsseRead read, void *opaque, Program *program,
                    UsseError *error);
void usse_unload(Program *program);

/* Where the program can go on after an instruction: up to two places */
unsigned usse_successors(const Program *program, int at, int to[2]);

/* Sets "alone" and "ahead" of a program with branches; a part of usse_load */
void usse_find_alone(Program *program);

/*
 * The constants of the special bank: raw words of channel x and y. As F16 the
 * channels are the halves of x, then those of y.
 */
extern const uint32_t usse_f32_constant[2][64];

/*
 * The interpreter: the reference for the translator. Registers are raw words.
 */
typedef struct Cpu Cpu;
struct Cpu {
    uint32_t r[USSE_MAX_REGS], o[USSE_MAX_REGS], i[3][4];
    uint32_t *pa, *sa;      /* a secondary program has its registers in pa */
    unsigned pa_words, sa_words;
    uint32_t idx[2];
    bool p[4];
    bool killed;
    int emitted;            /* target of the last EMIT, or -1 */
    uint32_t emit[6], emit_flags;
    /* texture whose state is at secondary attribute "state"; lod: 0 none,
     * 1 bias, 2 level, 3 derivatives: of both in x, then in y direction */
    bool (*sample)(Cpu *cpu, int state, const float at[2], int lod,
                   const float level[4], float texel[4]);
    void *opaque;
    unsigned turns;         /* 0: USSE_TURNS */
    unsigned *steps;        /* or NULL */
};
bool usse_run(const Program *program, Cpu *cpu, UsseError *error);

uint32_t usse_field(uint64_t code, const char *bits, char letter);
extern const char *const usse_format_bits[FMT_ALL];
extern const char *const usse_format_name[FMT_ALL];
/* fields that the decoder does not look at: hints, and what is not known */
extern const char *const usse_format_hints[FMT_ALL];
extern const char *const usse_format_unknown[FMT_ALL];

/*
 * What a vertex or fragment program uses. False if it uses anything that is
 * not supported, or registers out of range.
 */
bool usse_reflect(const Program *program, UsseReflection *reflection,
                  UsseError *error);

/*
 * Does it belong to the stage? "loaded" are the primary attributes that have a
 * value when it starts.
 */
bool usse_fits(const Program *program, const UsseReflection *reflection,
               UsseStage stage, const uint64_t loaded[2], UsseError *error);

/*
 * The translator. As "test" it makes a compute shader that starts with, and
 * leaves behind, the whole register state, for comparison with usse_run:
 * set 0 binding 1 is then buffer { State state[]; }, indexed by
 * gl_GlobalInvocationID.x.
 */
#define STATE_R         0       /* word offsets in a state */
#define STATE_O         128
#define STATE_PA        256
#define STATE_I         384
#define STATE_IDX       396
#define STATE_P         398
#define STATE_KILLED    402
#define STATE_STATUS    403     /* too many turns */
#define STATE_WORDS     512
#define STATE_GROUP     64      /* invocations in a work group */
bool usse_emit(const UsseConfig *config, const Program *program, bool test,
               uint32_t **words, size_t *count, UsseReflection *reflection,
               UsseError *error);

#endif
