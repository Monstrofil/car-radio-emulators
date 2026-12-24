/*
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SGX_CONFINE_H
#define SGX_CONFINE_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Give up what a Vulkan process does not need. "memory": the most bytes of
 * ordinary memory, 0: no limit. "gpu": leave it the device nodes of GPUs. NULL, or
 * what could not be done.
 */
const char *confine(size_t memory, bool gpu);

#endif
