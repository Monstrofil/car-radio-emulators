/*
 * An assembler for tests: a format's name and the values of its fields, by the
 * letters of table.h. What is not given is 0.
 *
 *   assemble("VBW", "o2 b1 e1 ...")
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef USSE_TEST_ASSEMBLE_H
#define USSE_TEST_ASSEMBLE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"

static inline uint64_t assemble(const char *format, const char *fields)
{
    const char *bits = NULL, *at = fields;
    uint64_t code = 0;

    for (int f = 0; f < FMT_COUNT; f++) {
        if (!strcmp(format, usse_format_name[f])) {
            bits = usse_format_bits[f];
        }
    }
    for (int i = 0; bits && i < 64; i++) {
        code = code << 1 | (bits[i] == '1');
    }
    while (bits && *at) {
        char letter = *at++;
        unsigned long value = strtoul(at, (char **)&at, 0);

        for (int i = 63; i >= 0; i--) {
            if (bits[i] == letter) {
                code |= (uint64_t)(value & 1) << (63 - i);
                value >>= 1;
            }
        }
        if (value || !strchr(bits, letter)) {
            bits = NULL;        /* no such field, or it is too narrow */
        }
        at += strspn(at, " ");
    }
    if (!bits) {
        fprintf(stderr, "assemble: %s: %s\n", format, fields);
        exit(3);
    }
    return code;
}

#endif
