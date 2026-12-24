/*
 * Between the renderer (client.c) and the process that has Vulkan (server.c).
 *
 * The client writes operations, and the bytes they need, into shared memory and
 * then sends one packet that has them carried out. The answer to that is one
 * packet as well, after packets with messages for the log. Both ends are from
 * the same build.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_WIRE_H
#define SGX_WIRE_H

#include <stdatomic.h>
#include "vk.h"

#define WIRE_MAGIC          0x53475832
/* the shared memory: this header, operations, data */
#define WIRE_OPS_AT         4096u
#define WIRE_OPS_SIZE       (4u << 20)
#define WIRE_DATA_AT        (WIRE_OPS_AT + WIRE_OPS_SIZE)
#define WIRE_DATA_SIZE      (160u << 20)
#define WIRE_SIZE           (WIRE_DATA_AT + WIRE_DATA_SIZE)
/* file descriptors of the server */
#define WIRE_SOCKET         3
#define WIRE_MEMORY         4

typedef struct {
    /* changes whenever something is over: a process that is only slow is not
     * killed for it */
    atomic_uint progress;
    /* the modules of the pipeline being compiled; 0: none is */
    atomic_uint compiling[2];
} WireHeader;

/* client to server */
enum { WIRE_START = 1, WIRE_RUN, WIRE_SAVE_CACHE, WIRE_QUIT };
typedef struct {
    uint32_t kind;
    uint32_t bytes;             /* START: pipeline cache, in the data; RUN:
                                 * operations */
    uint32_t magic, layout;     /* START: do both know the same structures? */
    uint32_t device, validation;
    uint64_t memory;            /* most device memory */
} WireRequest;

/* server to client */
enum { WIRE_LOG = 1, WIRE_DONE };
typedef struct {
    uint32_t kind;
    uint32_t ok;                /* RUN: the last FINISH or SAVE worked */
    uint32_t lost;              /* the device is gone */
    uint32_t no_memory;         /* something was left out for lack of it */
    uint32_t turns;             /* a program was stopped in a loop */
    uint32_t left_out;          /* draws */
    uint32_t blank;             /* the first draw of the canvas is one */
    uint32_t pipelines;
    float longest;              /* seconds of a single submission */
    uint32_t bytes;             /* SAVE_CACHE: in the data */
    char name[256];             /* START: the device */
} WireAnswer;
typedef struct {
    uint32_t kind, level;
    char text[600];
} WireLog;

/* operations; objects have numbers that the client gives */
enum {
    OP_MODULE = 1, OP_MODULE_FREE, OP_TEXTURE, OP_TEXTURE_FREE, OP_CANVAS,
    OP_CANVAS_DROP, OP_DATA, OP_DRAW, OP_FINISH, OP_SAVE,
};
typedef struct {
    uint32_t op, size;          /* bytes of this header and what follows */
    uint32_t object;
    uint32_t data;              /* offset of its bytes in the data */
} WireOp;
typedef struct { WireOp o; uint32_t words; } WireModule;    /* 0: the quad */
typedef struct { WireOp o; TexturePlan plan; } WireTexture;
typedef struct {
    WireOp o;
    uint32_t width, height, init;
    float depth;
} WireCanvas;
typedef struct { WireOp o; uint32_t words; } WireData;
typedef struct {
    WireOp o;
    DrawCall call;              /* its pointers mean nothing */
    uint32_t vertex, fragment, texture[USSE_MAX_TEXTURES];
    Rectangle rectangle[];
} WireDraw;
typedef struct { WireOp o; Rectangle area; } WireFinish;

#define WIRE_LAYOUT ((uint32_t)(sizeof(WireDraw) * 65536 + \
                     sizeof(WireTexture) * 256 + sizeof(WireAnswer)))

/* numbers of objects are below these */
#define WIRE_MODULES        1024
#define WIRE_TEXTURES       4096
#define WIRE_CANVASES       32

#endif
