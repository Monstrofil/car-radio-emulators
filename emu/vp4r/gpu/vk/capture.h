/*
 * GPU captures that the VM writes (docs/graphics.md, "Capturing command
 * streams"), as the world of the renderer. Offline only.
 *
 * The memory in a capture was written by the model that the VM ran then. What
 * the renderer writes is kept beside it, by physical address, and carried over
 * to the captures that follow, until the guest itself writes there.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_CAPTURE_H
#define SGX_CAPTURE_H

#include "sgx_gpu.h"

typedef struct Memory Memory;       /* what the renderer has written */
Memory *memory_new(void);
void memory_free(Memory *m);

typedef struct Capture Capture;
/* NULL: not readable */
Capture *capture_open(const char *bin_path, Memory *memory);
void capture_close(Capture *c);

typedef enum { CAPTURE_OTHER, CAPTURE_RENDER, CAPTURE_TRANSFER } CaptureKind;
/* What was kicked; one of the two is filled in */
CaptureKind capture_command(Capture *c, SgxRender *r, SgxTransfer *t);

/* SgxHost's functions; opaque is the capture */
bool capture_read(void *opaque, uint32_t va, void *buf, size_t len);
bool capture_write(void *opaque, uint32_t va, const void *buf, size_t len);

/* Has the renderer written the byte, or one next to it? */
bool capture_is_ours(Capture *c, uint32_t va);
/* As capture_write(), for what is only put into another form */
bool capture_amend(Capture *c, uint32_t va, const void *buf, size_t len);

#endif
