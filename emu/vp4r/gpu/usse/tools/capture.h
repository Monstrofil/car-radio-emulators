/*
 * Reader of the GPU captures that the VM writes (docs/graphics.md, "Capturing
 * command streams"): the client's memory of one kick, and the programs that
 * its command starts.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_CAPTURE_H
#define USSE_CAPTURE_H

#include "../usse.h"

#define USE_FRAGMENT_BASE   0xf9000000u
#define USE_VERTEX_BASE     0xfe000000u

typedef struct {
    uint32_t va;
    const uint8_t *data;    /* NULL: zeros */
} CapturePage;

typedef struct {
    CapturePage *page;
    unsigned pages;
    uint8_t *file;
} CaptureSpace;

typedef struct {
    char name[256];
    uint32_t command[8];
    CaptureSpace kernel, client;
} Capture;

bool capture_open(Capture *c, const char *bin_path);
void capture_close(Capture *c);
bool capture_read(const CaptureSpace *s, uint32_t va, uint32_t *word);
uint32_t capture_word(const CaptureSpace *s, uint32_t va);  /* 0: unmapped */

/* One draw, or the end of a render: the addresses that select its programs */
typedef struct {
    UsseStage stage;
    uint32_t code;          /* of the first instruction */
    uint32_t base;          /* of the code */
    uint32_t data;          /* PDS data that starts the program */
    uint32_t secondary;     /* fragment: PDS data of the constants */
    uint32_t constants;     /* vertex: the same */
    const uint32_t *stream; /* vertex: the draw's words */
} CaptureProgram;
typedef void CaptureFn(void *opaque, const Capture *c, const CaptureProgram *p);

/* Call "fn" for each program that the captured command starts. */
bool capture_programs(const Capture *c, CaptureFn *fn, void *opaque);

/*
 * Load the constants that the PDS data at "data" asks for into sa, and run
 * their program. False: something is not mapped or not known.
 */
bool capture_constants(const Capture *c, uint32_t data, uint32_t base,
                       uint32_t *sa, unsigned words, UsseError *error);

/* The primary attributes of a vertex; returns how many words, 0: not mapped */
unsigned capture_vertex(const Capture *c, uint32_t data, unsigned index,
                        uint32_t pa[USSE_MAX_REGS]);

/* What the fragment data loads into primary attributes */
unsigned capture_inputs(const Capture *c, uint32_t data,
                        UsseInput input[USSE_MAX_INPUTS]);

/* UsseRead on the client's memory; opaque is a CaptureSpace */
bool capture_code(void *opaque, uint32_t address, uint32_t *word);

#endif
