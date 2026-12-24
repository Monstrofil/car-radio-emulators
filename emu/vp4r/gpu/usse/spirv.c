/*
 * Translator of USSE programs to SPIR-V 1.3.
 *
 * Every register is a 32-bit word in an array, as in the interpreter; the
 * driver of the host GPU turns constant places in them into values. Arithmetic
 * uses only operations that Vulkan wants rounded correctly, except for the
 * reciprocal, square root, logarithm and exponential.
 *
 * Numbers of the instructions, decorations, ... are from the SPIR-V
 * specification.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "isa.h"
#include "numeric.h"

enum {
    OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
    OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22,
    OpTypeVector = 23, OpTypeImage = 25, OpTypeSampledImage = 27,
    OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30,
    OpTypePointer = 32, OpTypeFunction = 33, OpConstantTrue = 41,
    OpConstantFalse = 42, OpConstant = 43, OpConstantComposite = 44,
    OpConstantNull = 46, OpFunction = 54, OpFunctionParameter = 55,
    OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61,
    OpStore = 62, OpAccessChain = 65, OpArrayLength = 68, OpDecorate = 71,
    OpMemberDecorate = 72, OpCompositeConstruct = 80, OpCompositeExtract = 81,
    OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageRead = 98, OpImageWrite = 99, OpConvertFToS = 110,
    OpConvertSToF = 111, OpConvertUToF = 112, OpBitcast = 124,
    OpFNegate = 127, OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131,
    OpIMul = 132, OpFMul = 133, OpSDiv = 135, OpFDiv = 136,
    OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169,
    OpIEqual = 170, OpINotEqual = 171, OpUGreaterThan = 172,
    OpSGreaterThan = 173, OpULessThan = 176, OpSLessThan = 177,
    OpFOrdEqual = 180, OpFOrdLessThan = 184, OpFOrdGreaterThan = 186,
    OpShiftRightLogical = 194, OpShiftRightArithmetic = 195,
    OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198,
    OpBitwiseAnd = 199, OpNot = 200, OpBitFieldInsert = 201,
    OpBitFieldSExtract = 202, OpBitFieldUExtract = 203, OpDPdx = 207,
    OpDPdy = 208, OpAtomicStore = 228, OpLoopMerge = 246,
    OpSelectionMerge = 247, OpLabel = 248,
    OpBranch = 249, OpBranchConditional = 250, OpSwitch = 251, OpKill = 252,
    OpReturn = 253, OpReturnValue = 254,
    OpBeginInvocationInterlockEXT = 5364, OpEndInvocationInterlockEXT = 5365,
};
enum {      /* GLSL.std.450 */
    RoundEven = 2, FAbs = 4, Floor = 8, Exp2 = 29, Log2 = 30, InverseSqrt = 32,
};
enum {      /* storage classes */
    ClassUniformConstant = 0, ClassInput = 1, ClassOutput = 3, ClassFunction = 7,
    ClassPushConstant = 9, ClassStorageBuffer = 12,
};
enum {      /* decorations */
    Block = 2, ArrayStride = 6, BuiltIn = 11, NoPerspective = 13, Flat = 14,
    Coherent = 23, NonWritable = 24, Location = 30, Binding = 33,
    DescriptorSet = 34, Offset = 35, NoContraction = 42,
    InputAttachmentIndex = 43,
};
enum {      /* built-in variables */
    Position = 0, FragCoord = 15, GlobalInvocationId = 28, VertexIndex = 42,
};

typedef uint32_t Id;

typedef struct {
    uint32_t *w;
    size_t n, room;
} Buf;

typedef struct {
    const UsseConfig *config;
    const Program *p;
    UsseReflection *r;
    bool test;
    bool failed;            /* out of memory */
    const Insn *beyond;     /* uses a register that its bank does not have */
    const Insn *too_long;   /* here the module had become too large */
    size_t cost;            /* words in functions, for every call */
    size_t from_words, to_words;
    Id next;

    Buf decorations, types, functions, locals, code;
    Id interface[USSE_MAX_VARYINGS + 8];
    unsigned interfaces;

    Id glsl, t_void, t_bool, t_u32, t_i32, t_f32;
    Id bank[USSE_BANKS];    /* arrays of the function */
    Id sa, status;          /* buffers */
    Id predicate, pc, turns;
    Id to_f16, from_f16;    /* functions, once needed */
    Id state, state_base;   /* test */
    Id frag_coord;              /* FragCoord, if it is needed */
    Id colour, position, varying[USSE_MAX_VARYINGS];
    Id texture[USSE_MAX_TEXTURES], pixel, coordinate;
    Id t_pixel;

    const Insn *in;
    unsigned i;

    Buf ahead;              /* derivatives taken at the beginning: 4 channels
                             * of each part of each iteration */
    uint32_t ahead_at[USSE_MAX_CODE];
    bool taking;
} Spv;

/* ---- words ---- */

static void put(Spv *s, Buf *b, uint32_t w)
{
    if (b->n == b->room) {
        size_t room = b->room ? b->room * 2 : 256;
        uint32_t *more = realloc(b->w, room * 4);

        if (!more) {
            s->failed = true;
            b->n = 0;
            if (!b->room) {
                return;
            }
        } else {
            b->w = more;
            b->room = room;
        }
    }
    b->w[b->n++] = w;
}

static void putv(Spv *s, Buf *b, uint32_t op, const uint32_t *w, unsigned n)
{
    put(s, b, (n + 1) << 16 | op);
    for (unsigned i = 0; i < n; i++) {
        put(s, b, w[i]);
    }
}

#define COUNT(...)  (sizeof((uint32_t[]) { __VA_ARGS__ }) / 4)
/* an instruction without a result */
#define PUT(b, op, ...) \
    putv(s, &s->b, op, (uint32_t[]) { __VA_ARGS__ }, COUNT(__VA_ARGS__))

static Id new_id(Spv *s)
{
    return s->next++;
}

/* A type or constant, "at" is where its result goes; each only once */
static Id define(Spv *s, uint32_t op, const uint32_t *w, unsigned n, unsigned at)
{
    Buf *b = &s->types;
    Id id;

    for (size_t i = 0; i < b->n; i += b->w[i] >> 16) {
        if (b->w[i] == ((n + 2) << 16 | op) &&
            !memcmp(&b->w[i + 1], w, at * 4) &&
            !memcmp(&b->w[i + 2 + at], w + at, (n - at) * 4)) {
            return b->w[i + 1 + at];
        }
    }
    id = new_id(s);
    put(s, b, (n + 2) << 16 | op);
    for (unsigned i = 0; i <= n; i++) {
        put(s, b, i == at ? id : w[i - (i > at)]);
    }
    return id;
}
#define TYPE(op, ...) \
    define(s, op, (uint32_t[]) { __VA_ARGS__ }, COUNT(__VA_ARGS__), 0)
#define CONSTANT(op, ...) \
    define(s, op, (uint32_t[]) { __VA_ARGS__ }, COUNT(__VA_ARGS__), 1)

static Id opv(Spv *s, uint32_t op, Id type, const uint32_t *w, unsigned n)
{
    Id id = new_id(s);

    put(s, &s->code, (n + 3) << 16 | op);
    put(s, &s->code, type);
    put(s, &s->code, id);
    for (unsigned i = 0; i < n; i++) {
        put(s, &s->code, w[i]);
    }
    if (op == OpFAdd || op == OpFSub || op == OpFMul) {
        PUT(decorations, OpDecorate, id, NoContraction);
    }
    return id;
}
#define OP(op, type, ...) \
    opv(s, op, type, (uint32_t[]) { __VA_ARGS__ }, COUNT(__VA_ARGS__))

/* ---- types, constants, small helpers ---- */

static Id u32(Spv *s, uint32_t v)
{
    return CONSTANT(OpConstant, s->t_u32, v);
}

static Id i32(Spv *s, int32_t v)
{
    return CONSTANT(OpConstant, s->t_i32, v);
}

static Id f32(Spv *s, float v)
{
    return CONSTANT(OpConstant, s->t_f32, bits_from_f32(v));
}

static Id vec(Spv *s, Id type, unsigned n)
{
    return TYPE(OpTypeVector, type, n);
}

static Id pointer(Spv *s, uint32_t class, Id type)
{
    return TYPE(OpTypePointer, class, type);
}

static Id glsl(Spv *s, uint32_t function, Id type, Id a)
{
    return OP(OpExtInst, type, s->glsl, function, a);
}

static Id bits(Spv *s, Id f)        /* of a float or int */
{
    return OP(OpBitcast, s->t_u32, f);
}

static Id real(Spv *s, Id u)
{
    return OP(OpBitcast, s->t_f32, u);
}

static Id integer(Spv *s, Id u)
{
    return OP(OpBitcast, s->t_i32, u);
}

static Id u_op(Spv *s, uint32_t op, Id a, Id b)
{
    return OP(op, s->t_u32, a, b);
}

static Id i_op(Spv *s, uint32_t op, Id a, Id b)
{
    return OP(op, s->t_i32, a, b);
}

static Id f_op(Spv *s, uint32_t op, Id a, Id b)
{
    return OP(op, s->t_f32, a, b);
}

static Id test(Spv *s, uint32_t op, Id a, Id b)
{
    return OP(op, s->t_bool, a, b);
}

static Id choose(Spv *s, Id type, Id condition, Id a, Id b)
{
    return OP(OpSelect, type, condition, a, b);
}

static void label(Spv *s, Id id)
{
    PUT(code, OpLabel, id);
}

static void jump(Spv *s, Id id)
{
    PUT(code, OpBranch, id);
}

static Id variable(Spv *s, uint32_t class, Id type)
{
    Id p = pointer(s, class, type), id;

    if (class == ClassFunction) {
        Id zero = CONSTANT(OpConstantNull, type);

        id = new_id(s);
        PUT(locals, OpVariable, p, id, class, zero);
    } else {
        id = new_id(s);
        PUT(types, OpVariable, p, id, class);
        if (class == ClassInput || class == ClassOutput) {
            s->interface[s->interfaces++] = id;
        }
    }
    return id;
}

static void bind(Spv *s, Id id, unsigned set, unsigned binding)
{
    PUT(decorations, OpDecorate, id, DescriptorSet, set);
    PUT(decorations, OpDecorate, id, Binding, binding);
}

/* buffer { uint word[]; } */
static Id buffer(Spv *s, unsigned set, unsigned binding, bool constant)
{
    Id array = new_id(s), block = new_id(s), id;

    PUT(types, OpTypeRuntimeArray, array, s->t_u32);
    PUT(types, OpTypeStruct, block, array);
    PUT(decorations, OpDecorate, array, ArrayStride, 4);
    PUT(decorations, OpDecorate, block, Block);
    PUT(decorations, OpMemberDecorate, block, 0, Offset, 0);
    if (constant) {
        PUT(decorations, OpMemberDecorate, block, 0, NonWritable);
    }
    id = variable(s, ClassStorageBuffer, block);
    bind(s, id, set, binding);
    return id;
}

static Id buffer_word(Spv *s, Id buffer, Id index)
{
    return OP(OpAccessChain, pointer(s, ClassStorageBuffer, s->t_u32), buffer,
              u32(s, 0), index);
}

/* ---- numbers: the steps are those of numeric.h ---- */

/* Start and end of a helper function uint -> float, or float -> uint */
static Id begin_function(Spv *s, Id result, Id parameter, Id *argument, Buf *was)
{
    Id id = new_id(s), type = TYPE(OpTypeFunction, result, parameter);

    *was = s->code;
    s->code = s->functions;
    PUT(code, OpFunction, result, id, 0, type);
    *argument = new_id(s);
    PUT(code, OpFunctionParameter, parameter, *argument);
    label(s, new_id(s));
    return id;
}

static void end_function(Spv *s, Id value, const Buf *was)
{
    PUT(code, OpReturnValue, value);
    put(s, &s->code, 1 << 16 | OpFunctionEnd);
    s->functions = s->code;
    s->code = *was;
}

static Id f32_of_f16(Spv *s, Id h)
{
    if (!s->from_f16) {
        Buf was;
        Id a, id = begin_function(s, s->t_f32, s->t_u32, &a, &was);
        Id rest = u_op(s, OpBitwiseAnd, a, u32(s, 0x7fff));
        Id sign = u_op(s, OpShiftLeftLogical,
                       u_op(s, OpBitwiseAnd, a, u32(s, 0x8000)), u32(s, 16));
        Id small = bits(s, f_op(s, OpFMul, OP(OpConvertUToF, s->t_f32, rest),
                                f32(s, 0x1p-24f)));
        Id bias = choose(s, s->t_u32,
                         test(s, OpULessThan, rest, u32(s, 0x7c00)),
                         u32(s, 112u << 23), u32(s, 224u << 23));
        Id big = u_op(s, OpIAdd, bias,
                      u_op(s, OpShiftLeftLogical, rest, u32(s, 13)));
        Id v = choose(s, s->t_u32, test(s, OpULessThan, rest, u32(s, 0x400)),
                      small, big);

        s->from_words = s->code.n - s->functions.n;
        end_function(s, real(s, u_op(s, OpBitwiseOr, v, sign)), &was);
        s->from_f16 = id;
    }
    s->cost += s->from_words;
    return OP(OpFunctionCall, s->t_f32, s->from_f16, h);
}

static Id f16_of_f32(Spv *s, Id f)
{
    if (!s->to_f16) {
        Buf was;
        Id a, id = begin_function(s, s->t_u32, s->t_f32, &a, &was);
        Id all = bits(s, a);
        Id rest = u_op(s, OpBitwiseAnd, all, u32(s, 0x7fffffff));
        Id sign = u_op(s, OpBitwiseAnd,
                       u_op(s, OpShiftRightLogical, all, u32(s, 16)),
                       u32(s, 0x8000));
        Id scaled = f_op(s, OpFMul, real(s, rest), f32(s, 0x1p24f));
        Id small = bits(s, OP(OpConvertFToS, s->t_i32,
                              glsl(s, RoundEven, s->t_f32,
                                   choose(s, s->t_f32,
                                          test(s, OpULessThan, rest,
                                               u32(s, 0x38800000)),
                                          scaled, f32(s, 0)))));
        Id h = u_op(s, OpShiftRightLogical,
                    u_op(s, OpISub, rest, u32(s, 0x38000000)), u32(s, 13));
        Id tail = u_op(s, OpBitwiseAnd, rest, u32(s, 0x1fff));
        Id odd = u_op(s, OpBitwiseAnd, h, u32(s, 1));
        /* up if more than half, or half and odd */
        Id up = test(s, OpUGreaterThan, u_op(s, OpIAdd, tail, odd),
                     u32(s, 0x1000));
        Id v = u_op(s, OpIAdd, h,
                    choose(s, s->t_u32, up, u32(s, 1), u32(s, 0)));

        v = choose(s, s->t_u32, test(s, OpULessThan, rest, u32(s, 0x38800000)),
                   small, v);
        v = choose(s, s->t_u32, test(s, OpULessThan, rest, u32(s, 0x477ff000)),
                   v, u32(s, 0x7c00));
        v = choose(s, s->t_u32,
                   test(s, OpUGreaterThan, rest, u32(s, 0x7f800000)),
                   u32(s, 0x7e00), v);
        s->to_words = s->code.n - s->functions.n;
        end_function(s, u_op(s, OpBitwiseOr, v, sign), &was);
        s->to_f16 = id;
    }
    s->cost += s->to_words;
    return OP(OpFunctionCall, s->t_u32, s->to_f16, f);
}

static Id at_least(Spv *s, Id f, float low)
{
    return choose(s, s->t_f32, test(s, OpFOrdGreaterThan, f, f32(s, low)), f,
                  f32(s, low));
}

static Id clamp(Spv *s, Id f, float low, float high)
{
    f = at_least(s, f, low);
    return choose(s, s->t_f32, test(s, OpFOrdLessThan, f, f32(s, high)), f,
                  f32(s, high));
}

/* int */
static Id scaled_of_f32(Spv *s, Id f, float low, float high, float one)
{
    f = f_op(s, OpFMul, clamp(s, f, low, high), f32(s, one));
    f = f_op(s, OpFAdd, f, f32(s, 0.5f));
    return OP(OpConvertFToS, s->t_i32, glsl(s, Floor, s->t_f32, f));
}

static Id f32_of_scaled(Spv *s, Id n, float low, float reciprocal)
{
    return at_least(s, f_op(s, OpFMul, OP(OpConvertSToF, s->t_f32, n),
                            f32(s, reciprocal)), low);
}

/* ---- registers ---- */

static const struct {
    UsseBank bank;
    unsigned at, count;     /* at: in the state of a test */
} state_layout[] = {
    { USSE_TEMP, STATE_R, USSE_MAX_REGS },
    { USSE_OUTPUT, STATE_O, USSE_MAX_REGS },
    { USSE_PRIMARY, STATE_PA, USSE_MAX_REGS },
    { USSE_INTERNAL, STATE_I, 12 },
    { USSE_INDEX, STATE_IDX, 2 },
};

static Id place(Spv *s, UsseBank bank, Id index)
{
    return OP(OpAccessChain, pointer(s, ClassFunction, s->t_u32), s->bank[bank],
              index);
}

/* A register of the function. The last check that it is one: reflect.c should
 * have refused what is not. */
static Id own(Spv *s, UsseBank bank, unsigned n)
{
    unsigned count = 0;

    for (unsigned b = 0; b < sizeof(state_layout) / sizeof(*state_layout); b++) {
        count = state_layout[b].bank == bank ? state_layout[b].count : count;
    }
    if (n >= count) {
        s->beyond = s->in;
        bank = USSE_TEMP;
        n = 0;
    }
    return place(s, bank, u32(s, n));
}

/* Pointer to the register "at" words after the operand's first one */
static Id word(Spv *s, const Operand *o, unsigned at)
{
    unsigned n = o->num + usse_step(s->in, o, s->i);
    Id index;

    if (o->bank == USSE_INTERNAL) {
        return own(s, o->bank, n * 4 + at);
    }
    if (o->index) {         /* always a secondary attribute: see reflect.c */
        Id last = u_op(s, OpISub,
                       OP(OpArrayLength, s->t_u32, s->sa, 0), u32(s, 1));

        index = OP(OpLoad, s->t_u32, place(s, USSE_INDEX, u32(s, o->index - 1)));
        index = u_op(s, OpIAdd, u_op(s, OpIMul, index, u32(s, o->scale)),
                     u32(s, n + at));
        index = choose(s, s->t_u32, test(s, OpULessThan, index, last), index,
                       last);
    } else if (o->bank != USSE_SECONDARY_ATTR) {
        return own(s, o->bank, n + at);
    } else {
        index = u32(s, n + at);
    }
    return buffer_word(s, s->sa, index);
}

static Id load(Spv *s, const Operand *o, unsigned at)
{
    return OP(OpLoad, s->t_u32, word(s, o, at));
}

static void store(Spv *s, const Operand *o, unsigned at, Id value)
{
    PUT(code, OpStore, word(s, o, at), value);
}

/* Replace "width" bits from "shift" on */
static void store_part(Spv *s, const Operand *o, unsigned at, Id value,
                       unsigned shift, unsigned width)
{
    Id p = word(s, o, at), old = OP(OpLoad, s->t_u32, p);

    PUT(code, OpStore, p, OP(OpBitFieldInsert, s->t_u32, old, value,
                             u32(s, shift), u32(s, width)));
}

static Id raw(Spv *s, const Operand *o)
{
    if (o->bank == USSE_IMMEDIATE) {
        return u32(s, o->value);
    }
    if (o->bank == USSE_CONSTANT) {
        return u32(s, usse_f32_constant[0][o->num]);
    }
    return load(s, o, 0);
}

static Id load_c10(Spv *s, const Operand *o, unsigned c)        /* int */
{
    Id v = load(s, o, 0);

    if (c == 3) {
        v = u_op(s, OpBitwiseOr, u_op(s, OpShiftRightLogical, v, u32(s, 30)),
                 u_op(s, OpShiftLeftLogical, load(s, o, 1), u32(s, 2)));
        c = 0;
    }
    return OP(OpBitFieldSExtract, s->t_i32, integer(s, v), u32(s, 10 * c),
              u32(s, 10));
}

static void store_c10(Spv *s, const Operand *o, unsigned c, Id n)
{
    n = bits(s, n);
    store_part(s, o, 0, n, 10 * c, c == 3 ? 2 : 10);
    if (c == 3) {
        store_part(s, o, 1, u_op(s, OpShiftRightLogical, n, u32(s, 2)), 0, 8);
    }
}

static Id load_float(Spv *s, const Operand *o, unsigned channel)
{
    static const float fixed[] = { 0, 1, 2, 0.5f };
    unsigned c = o->swz[channel];
    Id f;

    if (c >= S_0) {
        f = f32(s, fixed[c - S_0]);
    } else if (o->bank == USSE_CONSTANT && o->type == T_F16) {
        f = f32(s, f32_from_f16(usse_f32_constant[c / 2][o->num] >>
                                (c % 2 * 16) & 0xffff));
    } else if (o->bank == USSE_CONSTANT) {
        f = f32(s, f32_from_bits(usse_f32_constant[c == S_Y][o->num]));
    } else if (o->type == T_C10) {
        f = f32_of_scaled(s, load_c10(s, o, c), -2, 1 / 255.0f);
    } else if (o->type == T_F16 && o->bank != USSE_INTERNAL) {
        f = f32_of_f16(s, OP(OpBitFieldUExtract, s->t_u32, load(s, o, c / 2),
                             u32(s, c % 2 * 16), u32(s, 16)));
    } else {
        f = real(s, load(s, o, c));
    }
    if (o->abs) {
        f = glsl(s, FAbs, s->t_f32, f);
    }
    return o->neg ? OP(OpFNegate, s->t_f32, f) : f;
}

static void store_float(Spv *s, const Operand *o, unsigned c, Id f)
{
    if (o->bank == USSE_INTERNAL || o->type == T_F32) {
        store(s, o, c, bits(s, f));
    } else if (o->type == T_F16) {
        store_part(s, o, c / 2, f16_of_f32(s, f), c % 2 * 16, 16);
    } else {
        store_c10(s, o, c, scaled_of_f32(s, f, -2, 2, 255));
    }
}

static unsigned width_of(Type t)
{
    return t == T_U8 || t == T_S8 ? 8 : t == T_U16 || t == T_S16 ? 16 : 32;
}

static bool is_signed(Type t)
{
    return t == T_S8 || t == T_S16 || t == T_S32;
}

static float one_of(Type t)
{
    return t == T_U8 ? 255 : t == T_S8 ? 127 : t == T_U16 ? 65535 : 32767;
}

static bool is_float(Type t)
{
    return t == T_F32 || t == T_F16 || t == T_C10;
}

/* An integer of any width, extended to 32 bits; uint */
static Id load_int(Spv *s, const Operand *o, unsigned c)
{
    unsigned width = width_of(o->type), per = 32 / width;
    bool fixed = o->bank == USSE_IMMEDIATE || o->bank == USSE_CONSTANT;
    Id v = fixed ? raw(s, o) : load(s, o, c / per);

    if (width == 32) {
        return v;
    }
    if (is_signed(o->type)) {
        return bits(s, OP(OpBitFieldSExtract, s->t_i32, integer(s, v),
                          u32(s, c % per * width), u32(s, width)));
    }
    return OP(OpBitFieldUExtract, s->t_u32, v, u32(s, c % per * width),
              u32(s, width));
}

static void store_int(Spv *s, const Operand *o, unsigned c, Id v)
{
    unsigned width = width_of(o->type), per = 32 / width;

    if (width == 32) {
        store(s, o, c, v);
    } else if (o->bank == USSE_INDEX) {
        store(s, o, 0, u_op(s, OpBitwiseAnd, v, u32(s, (1u << width) - 1)));
    } else {
        store_part(s, o, c / per, v, c % per * width, width);
    }
}

/* ---- conditions ---- */

static Id predicate_at(Spv *s, unsigned n)
{
    return OP(OpAccessChain, pointer(s, ClassFunction, s->t_bool), s->predicate,
              u32(s, n));
}

static Id begin_if(Spv *s, Id condition)
{
    Id yes = new_id(s), after = new_id(s);

    PUT(code, OpSelectionMerge, after, 0);
    PUT(code, OpBranchConditional, condition, yes, after);
    label(s, yes);
    return after;
}

static void end_if(Spv *s, Id after)
{
    jump(s, after);
    label(s, after);
}

static Id begin_channel(Spv *s, unsigned c)
{
    return s->in->pred == P_PER_CHANNEL
           ? begin_if(s, OP(OpLoad, s->t_bool, predicate_at(s, c))) : 0;
}

static void end_channel(Spv *s, Id after)
{
    if (after) {
        end_if(s, after);
    }
}

/* ---- vectors of floats ---- */

static void compute(Spv *s, const Part *p, unsigned wanted, Id out[4])
{
    Id v[3][4], sum = 0;
    unsigned read = p->read ? p->read : wanted;

    if (s->in->ahead && !s->taking) {
        size_t at = s->ahead_at[s->in - s->p->insn] +
                    (s->i * s->in->parts + (p - s->in->part)) * 4;

        for (unsigned c = 0; c < 4; c++) {
            out[c] = at + c < s->ahead.n ? s->ahead.w[at + c] : 0;
        }
        return;
    }
    for (unsigned n = 0; n < p->nsrc; n++) {
        for (unsigned c = 0; c < 4; c++) {
            v[n][c] = read >> c & 1 ? load_float(s, &p->src[n], c) : 0;
        }
    }
    if (p->op == OP_DP || p->op == OP_SSQ) {
        for (unsigned c = 0; c < 4; c++) {
            if (read >> c & 1) {
                Id one = f_op(s, OpFMul, v[0][c], v[p->op == OP_SSQ ? 0 : 1][c]);

                sum = sum ? f_op(s, OpFAdd, sum, one) : one;
            }
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        unsigned k = p->read == 1 ? 0 : c;
        Id a = v[0][k], b = v[1][k];

        if (!(wanted >> c & 1)) {
            continue;
        }
        switch (p->op) {
        case OP_MAD:
            out[c] = f_op(s, OpFAdd, f_op(s, OpFMul, a, b), v[2][k]);
            break;
        case OP_MUL:
            out[c] = f_op(s, OpFMul, a, b);
            break;
        case OP_ADD:
            out[c] = f_op(s, OpFAdd, a, b);
            break;
        case OP_SUB:
            out[c] = f_op(s, OpFSub, a, b);
            break;
        case OP_SUBFLR:
            out[c] = f_op(s, OpFSub, a, glsl(s, Floor, s->t_f32, b));
            break;
        case OP_MIN:
            out[c] = choose(s, s->t_f32, test(s, OpFOrdLessThan, a, b), a, b);
            break;
        case OP_MAX:
            out[c] = choose(s, s->t_f32, test(s, OpFOrdGreaterThan, a, b), a, b);
            break;
        case OP_DP:
        case OP_SSQ:
            out[c] = sum;
            break;
        case OP_RCP:
            out[c] = f_op(s, OpFDiv, f32(s, 1), a);
            break;
        case OP_RSQ:
            out[c] = glsl(s, InverseSqrt, s->t_f32, a);
            break;
        case OP_LOG:
            out[c] = glsl(s, Log2, s->t_f32, a);
            break;
        case OP_EXP:
            out[c] = glsl(s, Exp2, s->t_f32, a);
            break;
        case OP_DSX:
            out[c] = OP(OpDPdx, s->t_f32, a);
            break;
        case OP_DSY:
            out[c] = OP(OpDPdy, s->t_f32, a);
            break;
        default:
            out[c] = a;
        }
    }
}

static void store_floats(Spv *s, const Part *p, const Id v[4])
{
    for (unsigned c = 0; c < 4; c++) {
        if (p->mask >> c & 1) {
            Id after = begin_channel(s, c);

            store_float(s, &p->dst, c, v[c]);
            end_channel(s, after);
        }
    }
}

static void do_float(Spv *s)
{
    Id out[2][4];

    for (unsigned n = 0; n < s->in->parts; n++) {
        compute(s, &s->in->part[n], s->in->part[n].mask, out[n]);
    }
    for (unsigned n = 0; n < s->in->parts; n++) {
        store_floats(s, &s->in->part[n], out[n]);
    }
}

/* The derivatives that cannot be taken where they are wanted */
static void take_ahead(Spv *s)
{
    s->taking = true;
    for (unsigned n = 0; n < s->p->count; n++) {
        s->in = &s->p->insn[n];
        s->ahead_at[n] = s->ahead.n;
        for (s->i = 0; s->in->ahead && s->i < s->in->count; s->i++) {
            if (s->cost + s->code.n > USSE_MAX_WORDS) {
                s->too_long = s->in;
                break;
            }
            for (unsigned k = 0; k < s->in->parts; k++) {
                Id out[4] = { 0 };

                compute(s, &s->in->part[k], s->in->part[k].mask, out);
                for (unsigned c = 0; c < 4; c++) {
                    put(s, &s->ahead, out[c]);
                }
            }
        }
    }
    s->taking = false;
}

/* ---- moves and packing ---- */

/* A channel as the move copies it: uint, int for C10, or float */
static Id load_moved(Spv *s, const Operand *o, unsigned c, bool c10)
{
    return o->type == T_S32 ? raw(s, o)
           : c10 ? load_c10(s, o, o->swz[c]) : load_float(s, o, c);
}

static void do_move(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    bool plain = p->dst.type == T_S32;
    Id out[4];

    for (unsigned c = 0; c < 4; c++) {
        bool c10 = p->dst.type == T_C10 && p->src[1].swz[c] < S_0;
        Id type = plain ? s->t_u32 : c10 ? s->t_i32 : s->t_f32;

        if (!(p->mask >> c & 1)) {
            continue;
        }
        out[c] = load_moved(s, &p->src[1], c, c10);
        if (in->conditional) {
            Id zero, less, pass;

            if (plain) {
                Id n = integer(s, raw(s, &p->src[0]));

                zero = test(s, OpIEqual, n, i32(s, 0));
                less = test(s, OpSLessThan, n, i32(s, 0));
            } else {
                Id f = load_float(s, &p->src[0], c);

                zero = test(s, OpFOrdEqual, f, f32(s, 0));
                less = test(s, OpFOrdLessThan, f, f32(s, 0));
            }
            pass = in->test == 0 ? zero
                   : in->test == 1 ? OP(OpLogicalNot, s->t_bool, zero)
                   : in->test == 2 ? less : test(s, OpLogicalOr, less, zero);
            out[c] = choose(s, type, pass, out[c],
                            load_moved(s, &p->src[2], c, c10));
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        Id after;

        if (!(p->mask >> c & 1)) {
            continue;
        }
        after = begin_channel(s, c);
        if (plain) {
            store(s, &p->dst, 0, out[c]);
        } else if (p->dst.type == T_C10 && p->src[1].swz[c] < S_0) {
            store_c10(s, &p->dst, c, out[c]);
        } else {
            store_float(s, &p->dst, c, out[c]);
        }
        end_channel(s, after);
    }
}

static void do_pack(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    Type from = p->src[0].type, to = p->dst.type;
    unsigned width = width_of(to);
    Id out[4];

    for (unsigned c = 0; c < 4; c++) {
        unsigned swz = p->src[0].swz[c];
        Id v;

        if (!(p->mask >> c & 1)) {
            continue;
        }
        if (is_float(from)) {
            Operand o = p->src[in->pair && swz >= S_Z];

            o.swz[0] = in->pair ? swz % 2 : swz;
            v = load_float(s, &o, 0);
            if (!is_float(to) && in->scale) {
                v = bits(s, scaled_of_f32(s, v, is_signed(to) ? -1 : 0, 1,
                                          one_of(to)));
            } else if (!is_float(to)) {
                float high = is_signed(to) ? (1 << (width - 1)) - 1
                                           : (1 << width) - 1;

                v = clamp(s, v, is_signed(to) ? -high - 1 : 0, high);
                v = bits(s, OP(OpConvertFToS, s->t_i32, v));
            }
        } else {
            v = load_int(s, &p->src[0], swz);
            if (is_float(to)) {
                v = integer(s, v);
                v = in->scale ? f32_of_scaled(s, v, is_signed(from) ? -1 : 0,
                                              1 / one_of(from))
                              : OP(OpConvertSToF, s->t_f32, v);
            }
        }
        out[c] = v;
    }
    if (is_float(to)) {
        store_floats(s, p, out);
        return;
    }
    for (unsigned c = 0; c < 4; c++) {
        if (p->mask >> c & 1) {
            Id after = begin_channel(s, c);

            store_int(s, &p->dst, c, out[c]);
            end_channel(s, after);
        }
    }
    for (unsigned c = 0; c < 4 && width == 16 &&
                         p->dst.bank != USSE_INDEX; c += 2) {
        if (p->mask >> c & 1 && !(p->mask >> c & 2)) {
            store_int(s, &p->dst, c + 1, u32(s, 0));
        }
    }
}

/* ---- tests ---- */

static Id bitwise(Spv *s, Op op, Id a, Id b)
{
    static const uint32_t ops[] = {
        [OP_AND] = OpBitwiseAnd, [OP_OR] = OpBitwiseOr, [OP_XOR] = OpBitwiseXor,
        [OP_SHL] = OpShiftLeftLogical, [OP_SHR] = OpShiftRightLogical,
        [OP_ASR] = OpShiftRightArithmetic,
    };
    Id back;

    if (op >= OP_SHL) {
        b = u_op(s, OpBitwiseAnd, b, u32(s, 31));
    }
    if (op != OP_ROL) {
        return u_op(s, ops[op], a, b);
    }
    back = u_op(s, OpBitwiseAnd, u_op(s, OpISub, u32(s, 32), b), u32(s, 31));
    return u_op(s, OpBitwiseOr, u_op(s, OpShiftLeftLogical, a, b),
                u_op(s, OpShiftRightLogical, a, back));
}

static Id passes(Spv *s, Id zero, Id negative)
{
    const Insn *in = s->in;
    Id yes = CONSTANT(OpConstantTrue, s->t_bool);
    Id z = in->tst.zero == 0 ? yes : in->tst.zero == 1
           ? zero : OP(OpLogicalNot, s->t_bool, zero);
    Id n = in->tst.sign == 0 ? yes : in->tst.sign == 1
           ? negative : OP(OpLogicalNot, s->t_bool, negative);

    return test(s, in->tst.both ? OpLogicalAnd : OpLogicalOr, z, n);
}

static Id sign_bit(Spv *s, Id u)
{
    return test(s, OpUGreaterThan, u, u32(s, 0x7fffffff));
}

static void do_test(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    bool all = in->kind == K_TESTMASK;
    Id f[4], pass[4], v, a, b;

    if (is_float(p->src[0].type)) {
        unsigned which = all ? 15 : 1u << in->tst.channel;

        compute(s, p, which, f);
        for (unsigned c = 0; c < 4; c++) {
            if (which >> c & 1) {
                pass[c] = passes(s, test(s, OpFOrdEqual, f[c], f32(s, 0)),
                                 sign_bit(s, bits(s, f[c])));
            }
        }
        if (!all) {
            PUT(code, OpStore, predicate_at(s, in->tst.pdst),
                pass[in->tst.channel]);
        } else if (in->tst.mask_type == 0) {
            v = u32(s, 0);
            for (unsigned c = 0; c < 4; c++) {
                v = u_op(s, OpBitwiseOr, v,
                         choose(s, s->t_u32, pass[c], u32(s, 0xffu << (8 * c)),
                                u32(s, 0)));
            }
            store(s, &p->dst, 0, v);
        } else {
            for (unsigned c = 0; c < 4; c++) {
                store_float(s, &p->dst, c, choose(s, s->t_f32, pass[c],
                                                  f32(s, 1), f32(s, 0)));
            }
        }
        return;
    }
    if (p->op >= OP_AND && p->op <= OP_ASR) {
        v = bitwise(s, p->op, raw(s, &p->src[0]), raw(s, &p->src[1]));
    } else {
        a = load_int(s, &p->src[0], 0);
        b = load_int(s, &p->src[1], 0);
        if (p->src[0].neg) {
            a = u_op(s, OpISub, u32(s, 0), a);
        }
        if (p->op == OP_FPADD) {
            v = u_op(s, OpIAdd, a, b);
            v = choose(s, s->t_u32, test(s, OpUGreaterThan, v, u32(s, 255)),
                       u32(s, 255), v);
        } else if (p->op == OP_FPSUB) {
            v = choose(s, s->t_u32, test(s, OpUGreaterThan, a, b),
                       u_op(s, OpISub, a, b), u32(s, 0));
        } else {
            v = u_op(s, p->op == OP_IADD ? OpIAdd : p->op == OP_ISUB ? OpISub
                                                  : OpIMul, a, b);
        }
    }
    v = u_op(s, OpShiftLeftLogical, v, u32(s, 32 - width_of(p->src[0].type)));
    PUT(code, OpStore, predicate_at(s, in->tst.pdst),
        passes(s, test(s, OpIEqual, v, u32(s, 0)), sign_bit(s, v)));
}

/* ---- integers ---- */

static void do_bits(Spv *s)
{
    const Part *p = &s->in->part[0];
    Id a = raw(s, &p->src[0]), b = raw(s, &p->src[1]);

    if (p->src[1].neg) {
        b = OP(OpNot, s->t_u32, b);
    }
    if (p->dst.type == T_U16) {
        a = u_op(s, OpBitwiseAnd, a, u32(s, 0xffff));
    }
    store_int(s, &p->dst, 0, bitwise(s, p->op, a, b));
}

static void do_ima(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    Id v[3];

    for (int n = 0; n < 3; n++) {
        v[n] = load_int(s, &p->src[n], in->ima.half[n]);
        if (p->src[n].neg) {
            v[n] = u_op(s, OpISub, u32(s, 0), v[n]);
        }
    }
    if (!in->ima.sn) {
        v[2] = u_op(s, OpIAdd, u_op(s, OpIMul, v[0], v[1]), v[2]);
    }
    store_int(s, &p->dst, 0, v[2]);
}

/* ---- 8-bit fractions ---- */

static Id sop_term(Spv *s, const SopTerm *t, unsigned c, Id v[3][4], Id by)
{
    Id f;

    if (t->factor == F_ZERO) {
        return t->complement ? i_op(s, OpIMul, by, i32(s, 255)) : i32(s, 0);
    }
    f = t->factor < F_SRC0A ? v[t->factor - F_SRC0][c]
                            : v[t->factor - F_SRC0A][3];
    if (t->complement) {
        f = i_op(s, OpISub, i32(s, 255), f);
    }
    return i_op(s, OpIMul, by, f);
}

static void do_sop(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    bool wide = p->dst.type == T_C10;
    int32_t low = wide ? -510 : 0, high = wide ? 510 : 255;
    Id v[3][4], out[4];

    for (int n = 0; n < 3; n++) {
        for (unsigned c = 0; c < 4; c++) {
            if (!p->src[n].field) {
                v[n][c] = i32(s, 0);
                continue;
            }
            v[n][c] = p->src[n].type == T_C10
                      ? load_c10(s, &p->src[n], c)
                      : integer(s, load_int(s, &p->src[n], c));
            if (n == 1 && in->complement1[c == 3]) {
                v[n][c] = i_op(s, OpISub, i32(s, 255), v[n][c]);
            }
        }
    }
    for (unsigned c = 0; c < 4; c++) {
        const SopHalf *h = c < 3 ? &in->colour : &in->alpha;
        Id a, b, sum, half;

        if (!(p->mask >> c & 1)) {
            continue;
        }
        a = sop_term(s, &h->term[0], c, v, v[1][c]);
        b = sop_term(s, &h->term[1], c, v, v[2][c]);
        sum = h->op == 0 ? i_op(s, OpIAdd, a, b)
              : h->op == 1 ? i_op(s, OpISub, a, b)
              : choose(s, s->t_i32, test(s, h->op == 2 ? OpSLessThan
                                                       : OpSGreaterThan, a, b),
                       a, b);
        /* to the nearest: a division that cuts off, half of 255 further out */
        half = choose(s, s->t_i32, test(s, OpSLessThan, sum, i32(s, 0)),
                      i32(s, -127), i32(s, 127));
        sum = i_op(s, OpSDiv, i_op(s, OpIAdd, sum, half), i32(s, 255));
        sum = choose(s, s->t_i32, test(s, OpSGreaterThan, sum, i32(s, low)),
                     sum, i32(s, low));
        out[c] = choose(s, s->t_i32, test(s, OpSLessThan, sum, i32(s, high)),
                        sum, i32(s, high));
    }
    for (unsigned c = 0; c < 4; c++) {
        if (p->mask >> c & 1 && wide) {
            store_c10(s, &p->dst, c, out[c]);
        } else if (p->mask >> c & 1) {
            store_int(s, &p->dst, c, bits(s, out[c]));
        }
    }
}

/* ---- textures ---- */

static Id texture(Spv *s, unsigned unit, bool cube)
{
    enum { Dim2D = 1, DimCube = 3 };
    Id type = TYPE(OpTypeSampledImage,
                   TYPE(OpTypeImage, s->t_f32, cube ? DimCube : Dim2D, 0, 0, 0,
                        1, 0));

    if (!s->texture[unit]) {
        s->texture[unit] = variable(s, ClassUniformConstant, type);
        bind(s, s->texture[unit], USSE_SET_TEXTURES, unit);
    }
    return OP(OpLoad, type, s->texture[unit]);
}

/* "level" is what lod says: 1 a bias, 2 the level, 3 the derivatives of x and y
 * in x direction, then in y direction */
static void sample(Spv *s, unsigned unit, bool cube, const Id xyz[3], int lod,
                   const Id level[4], Id texel[4])
{
    enum { Bias = 1, Lod = 2, Grad = 4 };
    Id v4 = vec(s, s->t_f32, 4), image = texture(s, unit, cube), v;
    Id at = cube ? OP(OpCompositeConstruct, vec(s, s->t_f32, 3), xyz[0], xyz[1],
                      xyz[2])
                 : OP(OpCompositeConstruct, vec(s, s->t_f32, 2), xyz[0],
                      xyz[1]);

    if (lod == 3) {
        Id v2 = vec(s, s->t_f32, 2);
        Id dx = OP(OpCompositeConstruct, v2, level[0], level[1]);
        Id dy = OP(OpCompositeConstruct, v2, level[2], level[3]);

        v = OP(OpImageSampleExplicitLod, v4, image, at, Grad, dx, dy);
    } else if (lod == 2 || s->test || s->config->stage == USSE_VERTEX) {
        v = OP(OpImageSampleExplicitLod, v4, image, at, Lod,
               lod == 2 ? level[0] : f32(s, 0));
    } else if (lod == 1) {
        v = OP(OpImageSampleImplicitLod, v4, image, at, Bias, level[0]);
    } else {
        v = OP(OpImageSampleImplicitLod, v4, image, at);
    }
    for (unsigned c = 0; c < 4; c++) {
        texel[c] = OP(OpCompositeExtract, s->t_f32, v, c);
    }
}

static void do_sample(Spv *s)
{
    const Insn *in = s->in;
    const Part *p = &in->part[0];
    unsigned state = p->src[1].num + usse_step(in, &p->src[1], 0), unit = 0;
    Operand dst = p->dst;
    Id texel[4], at[3] = { 0 }, level[4] = { 0 };

    for (unsigned t = 0; t < s->r->textures; t++) {
        if (s->r->texture[t].reg == state) {
            unit = s->r->texture[t].unit;
        }
    }
    at[0] = load_float(s, &p->src[0], 0);
    at[1] = load_float(s, &p->src[0], 1);
    for (unsigned c = 0; c < (in->smp.lod == 3 ? 4 : in->smp.lod != 0); c++) {
        level[c] = load_float(s, &p->src[2], c);
    }
    sample(s, unit, false, at, in->smp.lod, level, texel);
    dst.type = !in->smp.convert ? T_U8 : in->smp.convert == 2 ? T_F16 : T_F32;
    for (unsigned c = 0; c < 4; c++) {
        if (dst.type == T_U8) {
            store_int(s, &dst, c,
                      bits(s, scaled_of_f32(s, texel[c], 0, 1, 255)));
        } else {
            store_float(s, &dst, c, texel[c]);
        }
    }
}

/* ---- the ends of a program ---- */

static void put_state(Spv *s, unsigned at, Id value)
{
    PUT(code, OpStore,
        buffer_word(s, s->state, u_op(s, OpIAdd, s->state_base, u32(s, at))),
        value);
}

static Id get_state(Spv *s, unsigned at)
{
    return OP(OpLoad, s->t_u32,
              buffer_word(s, s->state,
                          u_op(s, OpIAdd, s->state_base, u32(s, at))));
}

static void load_state(Spv *s)
{
    for (unsigned b = 0; b < sizeof(state_layout) / sizeof(*state_layout); b++) {
        for (unsigned n = 0; n < state_layout[b].count; n++) {
            PUT(code, OpStore, place(s, state_layout[b].bank, u32(s, n)),
                get_state(s, state_layout[b].at + n));
        }
    }
    for (unsigned n = 0; n < 4; n++) {
        PUT(code, OpStore, predicate_at(s, n),
            test(s, OpINotEqual, get_state(s, STATE_P + n), u32(s, 0)));
    }
}

static void store_state(Spv *s, bool killed)
{
    for (unsigned b = 0; b < sizeof(state_layout) / sizeof(*state_layout); b++) {
        for (unsigned n = 0; n < state_layout[b].count; n++) {
            put_state(s, state_layout[b].at + n,
                      OP(OpLoad, s->t_u32,
                         place(s, state_layout[b].bank, u32(s, n))));
        }
    }
    for (unsigned n = 0; n < 4; n++) {
        put_state(s, STATE_P + n,
                  choose(s, s->t_u32,
                         OP(OpLoad, s->t_bool, predicate_at(s, n)), u32(s, 1),
                         u32(s, 0)));
    }
    put_state(s, STATE_KILLED, u32(s, killed));
}

static Operand whole(UsseBank bank, unsigned num, Type type)
{
    return (Operand) { .bank = bank, .num = num, .type = type, .scale = 1,
                       .swz = { S_X, S_Y, S_Z, S_W } };
}

/* a register format of the interface */
static Type type_of(UsseFormat f)
{
    return f == USSE_F32 ? T_F32 : f == USSE_F16 ? T_F16
           : f == USSE_U8 ? T_U8 : T_C10;
}

static Id load_formatted(Spv *s, const Operand *o, unsigned c)
{
    if (o->type == T_U8) {
        return f32_of_scaled(s, integer(s, load_int(s, o, c)), 0, 1 / 255.0f);
    }
    return load_float(s, o, c);
}

static const Insn plain = { .count = 1, .moe = { .increment = { 1, 1, 1, 1 } } };

static void vertex_end(Spv *s)
{
    Id v4 = vec(s, s->t_f32, 4), xyzw[4], w;
    Id push = pointer(s, ClassPushConstant, s->t_f32);
    Id block = new_id(s), constants;
    Operand o0 = whole(USSE_OUTPUT, 0, T_F32);

    s->in = &plain;
    s->i = 0;
    PUT(types, OpTypeStruct, block, v4, v4);
    PUT(decorations, OpDecorate, block, Block);
    PUT(decorations, OpMemberDecorate, block, 0, Offset, 0);
    PUT(decorations, OpMemberDecorate, block, 1, Offset, 16);
    constants = variable(s, ClassPushConstant, block);
    w = load_float(s, &o0, 3);
    for (unsigned c = 0; c < 3; c++) {
        Id scale = OP(OpLoad, s->t_f32,
                      OP(OpAccessChain, push, constants, u32(s, 0), u32(s, c)));
        Id offset = OP(OpLoad, s->t_f32,
                       OP(OpAccessChain, push, constants, u32(s, 1),
                          u32(s, c)));

        xyzw[c] = f_op(s, OpFAdd,
                       f_op(s, OpFMul, load_float(s, &o0, c), scale),
                       f_op(s, OpFMul, offset, w));
    }
    PUT(code, OpStore, s->position,
        OP(OpCompositeConstruct, v4, xyzw[0], xyzw[1], xyzw[2], w));
    for (unsigned n = 0; n < s->config->varyings; n++) {
        const UsseVarying *v = &s->config->varying[n];
        Operand o = whole(USSE_OUTPUT, v->reg, type_of(v->format));

        for (unsigned c = 0; c < 4; c++) {
            xyzw[c] = c < v->components ? load_formatted(s, &o, c)
                                        : f32(s, c == 3);
        }
        PUT(code, OpStore, s->varying[n],
            OP(OpCompositeConstruct, v4, xyzw[0], xyzw[1], xyzw[2], xyzw[3]));
    }
}

static void end_interlock(Spv *s)
{
    if (s->config->pixel == USSE_PIXEL_INTERLOCK) {
        put(s, &s->code, 1 << 16 | OpEndInvocationInterlockEXT);
    }
}

static void fragment_end(Spv *s)
{
    Id colour = OP(OpLoad, s->t_u32, place(s, USSE_OUTPUT, u32(s, 0)));

    if (s->config->pixel == USSE_PIXEL_INTERLOCK) {
        Id zero = u32(s, 0);

        if (s->config->keep) {
            Id old = OP(OpImageRead, vec(s, s->t_u32, 4),
                        OP(OpLoad, s->t_pixel, s->pixel), s->coordinate);

            colour = u_op(s, OpBitwiseOr,
                          u_op(s, OpBitwiseAnd, colour,
                               u32(s, ~s->config->keep)),
                          u_op(s, OpBitwiseAnd,
                               OP(OpCompositeExtract, s->t_u32, old, 0),
                               u32(s, s->config->keep)));
        }

        PUT(code, OpImageWrite, OP(OpLoad, s->t_pixel, s->pixel), s->coordinate,
            OP(OpCompositeConstruct, vec(s, s->t_u32, 4), colour, zero, zero,
               zero));
        end_interlock(s);
    } else {
        PUT(code, OpStore, s->colour, colour);
    }
}

static void finish(Spv *s)
{
    if (s->test) {
        store_state(s, false);
    } else if (s->config->stage == USSE_VERTEX) {
        vertex_end(s);
    } else {
        fragment_end(s);
    }
}

/* Ends the block */
static void do_kill(Spv *s)
{
    if (s->test) {
        store_state(s, true);
        put(s, &s->code, 1 << 16 | OpReturn);
    } else {
        end_interlock(s);
        put(s, &s->code, 1 << 16 | OpKill);
    }
}

/* ---- the program ---- */

static void execute(Spv *s)
{
    switch (s->in->kind) {
    case K_FLOAT:
        do_float(s);
        break;
    case K_MOVE:
        do_move(s);
        break;
    case K_PACK:
        do_pack(s);
        break;
    case K_TEST:
    case K_TESTMASK:
        do_test(s);
        break;
    case K_BITS:
        do_bits(s);
        break;
    case K_IMA16:
    case K_IMA32:
        do_ima(s);
        break;
    case K_SOP:
        do_sop(s);
        break;
    case K_LIMM:
        store(s, &s->in->part[0].dst, 0, u32(s, s->in->imm));
        break;
    case K_SAMPLE:
        do_sample(s);
        break;
    default:            /* no effect here; the others were refused before */
        break;
    }
}

static bool empty(const Insn *in)
{
    return in->kind == K_NOP || in->kind == K_PHASE || in->kind == K_BRANCH ||
           in->kind == K_EMIT;
}

static Id condition(Spv *s, Pred pred)
{
    Id p;

    if (pred <= P_P3) {
        return OP(OpLoad, s->t_bool, predicate_at(s, pred - P_P0));
    }
    p = OP(OpLoad, s->t_bool, predicate_at(s, pred - P_NOT0));
    return OP(OpLogicalNot, s->t_bool, p);
}

/* All of an instruction but where it goes on. False: nothing can follow. */
static bool instruction(Spv *s, const Insn *in)
{
    bool always = in->pred == P_ALWAYS || in->pred == P_PER_CHANNEL;
    Id after = 0;

    s->in = in;
    if (s->cost + s->code.n > USSE_MAX_WORDS) {
        s->too_long = s->too_long ? s->too_long : in;
        return true;            /* leave the rest out: nobody will get it */
    }
    if (empty(in)) {
        return true;
    }
    if (!always) {
        after = begin_if(s, condition(s, in->pred));
    }
    if (in->kind == K_KILL) {
        do_kill(s);
        if (always) {
            return false;
        }
        label(s, after);
        return true;
    }
    for (s->i = 0; s->i < in->count; s->i++) {
        execute(s);
    }
    if (after) {
        end_if(s, after);
    }
    return true;
}

static int following(const Program *p, int at)
{
    return p->insn[at].end ? p->insn[at].next : at + 1;
}

/* One block after the other. False: the end is not reached. */
static bool straight(Spv *s)
{
    for (int at = s->p->entry; at >= 0; at = following(s->p, at)) {
        if (!instruction(s, &s->p->insn[at])) {
            return false;
        }
    }
    return true;
}

/* Too many turns: tell it, and leave the pixel as it is */
static void give_up(Spv *s)
{
    enum { Device = 1, Relaxed = 0 };
    Id over = test(s, OpULessThan, OP(OpLoad, s->t_u32, s->pc),
                   u32(s, s->p->count));
    Id after = begin_if(s, over);

    PUT(code, OpAtomicStore, buffer_word(s, s->status, u32(s, 0)),
        u32(s, Device), u32(s, Relaxed), u32(s, 1));
    if (s->test) {
        put_state(s, STATE_STATUS, u32(s, 1));
        end_if(s, after);
    } else if (s->config->stage == USSE_FRAGMENT) {
        do_kill(s);
        label(s, after);
    } else {
        end_if(s, after);
    }
}

/*
 * With branches: a loop around a switch over the blocks. If the program can go
 * round, the turns are counted, since one that does not end would stop the
 * host's GPU.
 */

static void set_pc(Spv *s, int at)
{
    PUT(code, OpStore, s->pc, u32(s, at));
}

static void blocks(Spv *s)
{
    const Program *p = s->p;
    unsigned turns = s->config->turns ? s->config->turns : USSE_TURNS;
    Id block[USSE_MAX_CODE + 1] = { 0 };
    Id head = new_id(s), body = new_id(s), again = new_id(s), out = new_id(s);
    Id merge = new_id(s), pc, more;
    unsigned cases = 0;

    for (unsigned at = 0; at < p->count; at++) {
        if (p->insn[at].leader) {
            block[at] = new_id(s);
            cases++;
        }
    }
    s->pc = variable(s, ClassFunction, s->t_u32);
    if (p->loops) {
        s->turns = variable(s, ClassFunction, s->t_u32);
        s->status = buffer(s, USSE_SET_REGISTERS, USSE_BINDING_STATUS, false);
    }
    set_pc(s, p->entry);
    jump(s, head);
    label(s, head);
    PUT(code, OpLoopMerge, out, again, 0);
    jump(s, body);
    label(s, body);
    pc = OP(OpLoad, s->t_u32, s->pc);
    PUT(code, OpSelectionMerge, merge, 0);
    put(s, &s->code, (3 + 2 * cases) << 16 | OpSwitch);
    put(s, &s->code, pc);
    put(s, &s->code, merge);
    for (unsigned at = 0; at < p->count; at++) {
        if (block[at]) {
            put(s, &s->code, at);
            put(s, &s->code, block[at]);
        }
    }
    for (unsigned at = 0; at < p->count; at++) {
        const Insn *in = &p->insn[at];
        int next = following(p, at);

        if (block[at]) {
            label(s, block[at]);
        }
        if (!instruction(s, in)) {      /* the rest up to a label is dead */
            while (at + 1 < p->count && !block[at + 1]) {
                at++;
            }
            continue;
        }
        if (in->kind == K_BRANCH) {
            if (in->pred == P_ALWAYS) {
                set_pc(s, in->target);
            } else {
                PUT(code, OpStore, s->pc,
                    choose(s, s->t_u32, condition(s, in->pred),
                           u32(s, in->target), u32(s, next)));
            }
            jump(s, merge);
        } else if (in->end || block[at + 1]) {
            set_pc(s, next);
            jump(s, merge);
        }
    }
    label(s, merge);
    jump(s, again);
    label(s, again);
    pc = OP(OpLoad, s->t_u32, s->pc);
    more = test(s, OpULessThan, pc, u32(s, p->count));
    if (p->loops) {
        Id n = u_op(s, OpIAdd, OP(OpLoad, s->t_u32, s->turns), u32(s, 1));

        PUT(code, OpStore, s->turns, n);
        more = test(s, OpLogicalAnd, more,
                    test(s, OpULessThan, n, u32(s, turns)));
    }
    PUT(code, OpBranchConditional, more, head, out);
    label(s, out);
    if (p->loops) {
        give_up(s);
    }
}

/* ---- the beginning ---- */

static Id located(Spv *s, uint32_t class, Id type, unsigned location)
{
    Id id = variable(s, class, type);

    PUT(decorations, OpDecorate, id, Location, location);
    return id;
}

static Id built_in(Spv *s, uint32_t class, Id type, uint32_t which)
{
    Id id = variable(s, class, type);

    PUT(decorations, OpDecorate, id, BuiltIn, which);
    return id;
}

static Id frag_coord(Spv *s)
{
    if (!s->frag_coord) {
        s->frag_coord = built_in(s, ClassInput, vec(s, s->t_f32, 4), FragCoord);
    }
    return s->frag_coord;
}

static void vertex_begin(Spv *s)
{
    Id v4 = vec(s, s->t_f32, 4), base;
    Id pa = buffer(s, USSE_SET_REGISTERS, USSE_BINDING_VERTEX_PRIMARY, true);

    base = OP(OpLoad, s->t_i32,
              built_in(s, ClassInput, s->t_i32, VertexIndex));
    base = u_op(s, OpIMul, bits(s, base), u32(s, s->config->primary_words));
    for (unsigned n = 0; n < s->config->primary_words; n++) {
        if (s->r->primary[n / 64] >> (n % 64) & 1) {
            Id at = u_op(s, OpIAdd, base, u32(s, n));

            PUT(code, OpStore, place(s, USSE_PRIMARY, u32(s, n)),
                OP(OpLoad, s->t_u32, buffer_word(s, pa, at)));
        }
    }
    s->position = built_in(s, ClassOutput, v4, Position);
    for (unsigned n = 0; n < s->config->varyings; n++) {
        s->varying[n] = located(s, ClassOutput, v4, s->config->varying[n].slot);
    }
}

static void fragment_input(Spv *s, const UsseInput *in, Id slot)
{
    Id v4 = vec(s, s->t_f32, 4), v = OP(OpLoad, v4, slot), f[4];
    Operand to = whole(USSE_PRIMARY, in->reg, type_of(in->format));

    for (unsigned c = 0; c < 4; c++) {
        f[c] = OP(OpCompositeExtract, s->t_f32, v, c);
    }
    for (unsigned c = 0; c < 3 && in->projected; c++) {
        f[c] = f_op(s, OpFDiv, f[c], f[3]);
    }
    if (in->sampled) {
        sample(s, in->unit, in->cube, f, 0, 0, f);
    }
    for (unsigned c = 0; c < in->components; c++) {
        if (in->format == USSE_U8) {
            store_int(s, &to, c, bits(s, scaled_of_f32(s, f[c], 0, 1, 255)));
        } else {
            store_float(s, &to, c, f[c]);
        }
    }
}

static void fragment_begin(Spv *s)
{
    enum { SubpassData = 6, R32ui = 33 };
    Id v4 = vec(s, s->t_f32, 4), xy = vec(s, s->t_i32, 2);
    Id slot[USSE_MAX_VARYINGS] = { 0 };
    UssePixel pixel = s->config->pixel;

    s->in = &plain;
    s->i = 0;
    for (unsigned n = 0; n < s->config->inputs; n++) {
        const UsseInput *in = &s->config->input[n];

        if (in->position) {
            fragment_input(s, in, frag_coord(s));
            continue;
        }
        if (!slot[in->slot]) {
            slot[in->slot] = located(s, ClassInput, v4, in->slot);
            if (in->flat || in->linear) {
                PUT(decorations, OpDecorate, slot[in->slot],
                    in->flat ? Flat : NoPerspective);
            }
        }
        fragment_input(s, in, slot[in->slot]);
    }
    if (pixel == USSE_PIXEL_INTERLOCK) {
        Id at = OP(OpLoad, v4, frag_coord(s));

        s->t_pixel = TYPE(OpTypeImage, s->t_u32, 1, 0, 0, 0, 2, R32ui);
        s->pixel = variable(s, ClassUniformConstant, s->t_pixel);
        PUT(decorations, OpDecorate, s->pixel, Coherent);
        bind(s, s->pixel, USSE_SET_PIXEL, 0);
        s->coordinate = OP(OpCompositeConstruct, xy,
                           OP(OpConvertFToS, s->t_i32,
                              OP(OpCompositeExtract, s->t_f32, at, 0)),
                           OP(OpConvertFToS, s->t_i32,
                              OP(OpCompositeExtract, s->t_f32, at, 1)));
        put(s, &s->code, 1 << 16 | OpBeginInvocationInterlockEXT);
    } else {
        s->colour = located(s, ClassOutput, s->t_u32, 0);
        if (pixel == USSE_PIXEL_INPUT_ATTACHMENT) {
            s->t_pixel = TYPE(OpTypeImage, s->t_u32, SubpassData, 0, 0, 0, 2, 0);
        }
    }
    if (pixel == USSE_PIXEL_INPUT_ATTACHMENT && s->r->reads_pixel) {
        s->pixel = variable(s, ClassUniformConstant, s->t_pixel);
        PUT(decorations, OpDecorate, s->pixel, InputAttachmentIndex, 0);
        bind(s, s->pixel, USSE_SET_PIXEL, 0);
        s->coordinate = CONSTANT(OpConstantComposite, xy, i32(s, 0), i32(s, 0));
    }
    if (s->r->reads_pixel) {
        Id texel = OP(OpImageRead, vec(s, s->t_u32, 4),
                      OP(OpLoad, s->t_pixel, s->pixel), s->coordinate);

        PUT(code, OpStore, place(s, USSE_OUTPUT, u32(s, 0)),
            OP(OpCompositeExtract, s->t_u32, texel, 0));
    }
}

static void test_begin(Spv *s)
{
    Id v3 = vec(s, s->t_u32, 3), at;

    s->state = buffer(s, USSE_SET_REGISTERS, 1, false);
    at = OP(OpLoad, v3, built_in(s, ClassInput, v3, GlobalInvocationId));
    s->state_base = u_op(s, OpIMul, OP(OpCompositeExtract, s->t_u32, at, 0),
                         u32(s, STATE_WORDS));
    load_state(s);
}

/* ---- the module ---- */

static void append(Spv *s, Buf *to, const Buf *from)
{
    for (size_t i = 0; i < from->n; i++) {
        put(s, to, from->w[i]);
    }
}

static void put_string(Spv *s, Buf *b, const char *text)
{
    size_t n = strlen(text) + 1;

    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;

        for (size_t k = 0; k < 4 && i + k < n; k++) {
            w |= (uint32_t)(uint8_t)text[i + k] << (8 * k);
        }
        put(s, b, w);
    }
}

static void put_text(Spv *s, Buf *b, uint32_t op, const char *text)
{
    put(s, b, (1 + strlen(text) / 4 + 1) << 16 | op);
    put_string(s, b, text);
}

static void module(Spv *s, Buf *out)
{
    enum { Shader = 1, InputAttachment = 40, PixelInterlock = 5378 };
    enum { Vertex = 0, Fragment = 4, Compute = 5 };
    enum { OriginUpperLeft = 7, EarlyFragmentTests = 9, LocalSize = 17,
           PixelInterlockOrdered = 5366 };
    enum { Logical = 0, GLSL450 = 1 };
    bool fragment = !s->test && s->config->stage == USSE_FRAGMENT;
    bool interlock = fragment && s->config->pixel == USSE_PIXEL_INTERLOCK;
    Id main = new_id(s), type, first = new_id(s);
    Buf *b = out;

    s->t_void = new_id(s);
    PUT(types, OpTypeVoid, s->t_void);
    s->t_bool = new_id(s);
    PUT(types, OpTypeBool, s->t_bool);
    s->t_u32 = TYPE(OpTypeInt, 32, 0);
    s->t_i32 = TYPE(OpTypeInt, 32, 1);
    s->t_f32 = TYPE(OpTypeFloat, 32);
    s->glsl = new_id(s);
    type = TYPE(OpTypeFunction, s->t_void);
    for (unsigned n = 0; n < sizeof(state_layout) / sizeof(*state_layout); n++) {
        Id array = TYPE(OpTypeArray, s->t_u32, u32(s, state_layout[n].count));

        s->bank[state_layout[n].bank] = variable(s, ClassFunction, array);
    }
    s->predicate = variable(s, ClassFunction,
                            TYPE(OpTypeArray, s->t_bool, u32(s, 4)));
    s->sa = buffer(s, USSE_SET_REGISTERS,
                   fragment ? USSE_BINDING_FRAGMENT_SECONDARY
                            : USSE_BINDING_VERTEX_SECONDARY, true);

    if (s->test) {
        test_begin(s);
    } else if (fragment) {
        fragment_begin(s);
    } else {
        vertex_begin(s);
    }
    if (s->p->branches) {
        take_ahead(s);
        blocks(s);
        finish(s);
        put(s, &s->code, 1 << 16 | OpReturn);
    } else if (straight(s)) {
        finish(s);
        put(s, &s->code, 1 << 16 | OpReturn);
    }

    put(s, b, 0x07230203);
    put(s, b, 0x00010300);
    put(s, b, 0);
    put(s, b, s->next);
    put(s, b, 0);
    putv(s, b, OpCapability, (uint32_t[]) { Shader }, 1);
    if (fragment && s->config->pixel == USSE_PIXEL_INPUT_ATTACHMENT) {
        putv(s, b, OpCapability, (uint32_t[]) { InputAttachment }, 1);
    }
    if (interlock) {
        putv(s, b, OpCapability, (uint32_t[]) { PixelInterlock }, 1);
        put_text(s, b, OpExtension, "SPV_EXT_fragment_shader_interlock");
    }
    put(s, b, 6 << 16 | OpExtInstImport);
    put(s, b, s->glsl);
    put_string(s, b, "GLSL.std.450");
    putv(s, b, OpMemoryModel, (uint32_t[]) { Logical, GLSL450 }, 2);
    put(s, b, (5 + s->interfaces) << 16 | OpEntryPoint);
    put(s, b, s->test ? Compute : fragment ? Fragment : Vertex);
    put(s, b, main);
    put_string(s, b, "main");
    for (unsigned n = 0; n < s->interfaces; n++) {
        put(s, b, s->interface[n]);
    }
    if (s->test) {
        putv(s, b, OpExecutionMode,
             (uint32_t[]) { main, LocalSize, STATE_GROUP, 1, 1 }, 5);
    } else if (fragment) {
        putv(s, b, OpExecutionMode, (uint32_t[]) { main, OriginUpperLeft }, 2);
        if (!s->r->writes_depth && !s->config->late_tests) {
            putv(s, b, OpExecutionMode,
                 (uint32_t[]) { main, EarlyFragmentTests }, 2);
        }
        if (interlock) {
            putv(s, b, OpExecutionMode,
                 (uint32_t[]) { main, PixelInterlockOrdered }, 2);
        }
    }
    append(s, b, &s->decorations);
    append(s, b, &s->types);
    putv(s, b, OpFunction, (uint32_t[]) { s->t_void, main, 0, type }, 4);
    putv(s, b, OpLabel, (uint32_t[]) { first }, 1);
    append(s, b, &s->locals);
    append(s, b, &s->code);
    put(s, b, 1 << 16 | OpFunctionEnd);
    append(s, b, &s->functions);
}

static bool refuse(UsseError *e, const Program *p, const char *why)
{
    e->address = p->insn[p->entry].address;
    e->code = p->insn[p->entry].code;
    snprintf(e->reason, sizeof(e->reason), "%s", why);
    return false;
}

/* The registers that a formatted value takes, or 0 */
static unsigned size_of(UsseFormat f, unsigned components)
{
    if (components < 1 || components > 4 || (unsigned)f > USSE_C10) {
        return 0;
    }
    return f == USSE_F32 ? components : f == USSE_F16 ? (components + 1) / 2
           : f == USSE_U8 ? 1 : components == 4 ? 2 : 1;
}

/* Is what the renderer asks for possible? Assigns units to textures. */
static bool check(const UsseConfig *c, const Program *p, bool test,
                  UsseReflection *r, UsseError *e)
{
    uint64_t loaded[2] = { 0 };
    uint32_t used = 0;
    unsigned unit = 0;

    if (c->stage != USSE_VERTEX && c->stage != USSE_FRAGMENT) {
        return refuse(e, p, "only vertex and fragment programs are translated");
    }
    if (c->primary_words > USSE_MAX_REGS || c->varyings > USSE_MAX_VARYINGS ||
        c->inputs > USSE_MAX_INPUTS) {
        return refuse(e, p, "configuration out of range");
    }
    for (unsigned n = 0; c->stage == USSE_VERTEX && n < c->varyings; n++) {
        const UsseVarying *v = &c->varying[n];
        unsigned size = size_of(v->format, v->components);

        if (!size || v->reg + size > USSE_MAX_REGS ||
            v->slot >= USSE_MAX_VARYINGS || used >> v->slot & 1) {
            return refuse(e, p, "varying not possible");
        }
        used |= 1u << v->slot;
    }
    for (unsigned n = 0; c->stage == USSE_FRAGMENT && n < c->inputs; n++) {
        const UsseInput *in = &c->input[n];
        unsigned size = size_of(in->format, in->components);

        if (!size || in->reg + size > USSE_MAX_REGS ||
            in->slot >= USSE_MAX_VARYINGS ||
            (in->sampled && in->unit >= USSE_MAX_TEXTURES) ||
            (in->cube && (!in->sampled || in->projected)) ||
            (in->position && (in->sampled || in->components > 2))) {
            return refuse(e, p, "input not possible");
        }
        for (unsigned k = 0; k < n; k++) {
            if (c->input[k].slot == in->slot && !in->position &&
                !c->input[k].position &&
                (c->input[k].flat != in->flat ||
                 c->input[k].linear != in->linear)) {
                return refuse(e, p, "a varying interpolated in two ways");
            }
            if (in->sampled && c->input[k].sampled &&
                c->input[k].unit == in->unit && c->input[k].cube != in->cube) {
                return refuse(e, p, "a texture as a cube and as an image");
            }
        }
        used |= in->sampled ? 1u << in->unit : 0;
        for (unsigned k = in->reg; k < in->reg + size; k++) {
            loaded[k / 64] |= UINT64_C(1) << (k % 64);
        }
    }
    if (c->stage == USSE_FRAGMENT && r->reads_pixel &&
        c->pixel == USSE_PIXEL_WRITE_ONLY) {
        return refuse(e, p, "program reads the pixel, which is write only");
    }
    if (c->stage == USSE_FRAGMENT && c->keep &&
        c->pixel != USSE_PIXEL_INTERLOCK) {
        return refuse(e, p, "a colour mask without the interlock");
    }
    used = c->stage == USSE_FRAGMENT ? used : 0;
    for (unsigned t = 0; t < r->textures; t++) {
        while (unit < USSE_MAX_TEXTURES && used >> unit & 1) {
            unit++;
        }
        if (unit == USSE_MAX_TEXTURES) {
            return refuse(e, p, "too many textures");
        }
        r->texture[t].unit = unit++;
    }
    for (unsigned n = 0; n < USSE_MAX_REGS; n++) {
        if (test || (c->stage == USSE_VERTEX && n < c->primary_words)) {
            loaded[n / 64] |= UINT64_C(1) << (n % 64);
        }
    }
    return usse_fits(p, r, c->stage, loaded, e);
}

/* Why there is no module, or NULL; empty: no memory */
static const char *failure(const Spv *s, size_t words, const Insn **in)
{
    *in = s->beyond;
    if (s->beyond) {
        return "register out of range";
    }
    *in = s->too_long;
    if (s->too_long || words + s->cost > USSE_MAX_WORDS) {
        return "the program needs too large a module";
    }
    return s->failed ? "" : NULL;
}

bool usse_emit(const UsseConfig *config, const Program *program, bool test,
               uint32_t **words, size_t *count, UsseReflection *reflection,
               UsseError *error)
{
    Spv spv = { .config = config, .p = program, .test = test, .next = 1 };
    UsseReflection own;
    Buf out = { 0 };
    const Insn *in;
    const char *why;

    spv.r = reflection ? reflection : &own;
    if (!usse_reflect(program, spv.r, error) ||
        !check(config, program, test, spv.r, error)) {
        return false;
    }
    module(&spv, &out);
    free(spv.decorations.w);
    free(spv.types.w);
    free(spv.functions.w);
    free(spv.locals.w);
    free(spv.code.w);
    free(spv.ahead.w);
    why = failure(&spv, out.n, &in);
    if (why) {
        free(out.w);
        refuse(error, program, why);
        error->address = in ? in->address : error->address;
        error->code = in ? in->code : error->code;
        return false;
    }
    *words = out.w;
    *count = out.n;
    return true;
}

bool usse_translate(const UsseConfig *config, uint32_t **words, size_t *count,
                    UsseReflection *reflection, UsseError *error)
{
    Program p;
    bool ok;

    if (!usse_load(config->address, config->code_base, config->read,
                   config->opaque, &p, error)) {
        return false;
    }
    ok = usse_emit(config, &p, false, words, count, reflection, error);
    usse_unload(&p);
    return ok;
}
