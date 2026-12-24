/*
 * List the programs in GPU captures, or show their code.
 *
 *   usse-programs [-d] [-h HASH] CAPTURE.bin...
 *
 * What it prints with -d is firmware code: do not publish it.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../isa.h"
#include "capture.h"

#define MAX_PROGRAMS 1024

typedef struct {
    UsseStage stage;
    uint32_t head, whole;       /* hash of three instructions, of all */
    unsigned length, uses;
    bool done;
} Entry;

static Entry entry[MAX_PROGRAMS];
static unsigned entries, failed;
static uint64_t unused[FMT_COUNT];  /* see UsseNote */
static bool dump;
static uint32_t wanted;

static const char *const stage_name[] = { "vertex", "fragment", "event",
                                          "secondary" };

static bool read_code(void *opaque, uint32_t address, uint32_t *word)
{
    return capture_read(opaque, address, word);
}

static uint32_t fnv(uint32_t hash, uint32_t word)
{
    for (int i = 0; i < 4; i++, word >>= 8) {
        hash = (hash ^ (word & 0xff)) * 0x01000193;
    }
    return hash;
}

/*
 * Pixel event programs differ in the immediates that say where to write to:
 * leave those out of their hash.
 */
static uint64_t significant(const Insn *in, UsseStage stage)
{
    return stage == USSE_PIXEL_EVENT && in->kind == K_LIMM
           ? in->code & ~UINT64_C(0x0003f1f0001fffff) : in->code;
}

static void show(void *opaque, const Capture *c, const CaptureProgram *cp)
{
    CaptureSpace *s = (CaptureSpace *)&c->client;
    uint32_t head = 0x811c9dc5, whole = 0x811c9dc5;
    UsseError e;
    Program p;
    bool ok;
    unsigned i;

    (void)opaque;
    for (int n = 0; n < 6; n++) {
        head = fnv(head, capture_word(s, cp->code + n * 4));
    }
    ok = usse_load(cp->code, cp->base, read_code, s, &p, &e);
    if (ok) {
        for (unsigned n = 0; n < p.count; n++) {
            uint64_t code = significant(&p.insn[n], cp->stage);

            whole = fnv(fnv(whole, code), code >> 32);
            unused[p.insn[n].format] |= p.insn[n].unused;
        }
    } else {
        whole = 0;
    }
    if (cp->stage == USSE_PIXEL_EVENT) {
        head = whole;
    }
    for (i = 0; i < entries; i++) {
        if (entry[i].stage == cp->stage && entry[i].head == head &&
            entry[i].whole == whole) {
            entry[i].uses++;
            break;
        }
    }
    if (i == entries && entries < MAX_PROGRAMS) {
        entry[entries++] = (Entry) { cp->stage, head, whole,
                                     ok ? p.count : 0, 1, ok };
        if (!ok) {
            failed++;
            fprintf(stderr, "%s program %08x at %08x: %08x: %016" PRIx64
                    ": %s\n", stage_name[cp->stage], head, cp->code, e.address,
                    e.code, e.reason);
        }
        if (dump && (!wanted || wanted == head)) {
            printf("\n%s %08x at %08x (%s)\n", stage_name[cp->stage], head,
                   cp->code, c->name);
            for (unsigned n = 0; n < 24; n++) {
                printf("%s%x", n ? " " : "  data ",
                       capture_word(s, cp->data + n * 4));
            }
            for (unsigned n = 0; n < 24 && (cp->secondary | cp->constants); n++) {
                printf("%s%x", n ? " " : "\n  constants ",
                       capture_word(s, (cp->secondary | cp->constants) + n * 4));
            }
            printf("\n");
            for (unsigned n = 0; ok && n < p.count; n++) {
                char text[256];

                usse_disassemble(&p.insn[n], text, sizeof(text));
                printf("  %08x %08x %08x  %s\n", p.insn[n].address,
                       (uint32_t)(p.insn[n].code >> 32),
                       (uint32_t)p.insn[n].code, text);
            }
        }
    }
    if (ok) {
        usse_unload(&p);
    }
}

int main(int argc, char **argv)
{
    int i = 1;

    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-d")) {
            dump = true;
        } else if (!strcmp(argv[i], "-h") && i + 1 < argc) {
            wanted = strtoul(argv[++i], NULL, 16);
        } else {
            break;
        }
    }
    if (i >= argc) {
        fprintf(stderr, "usage: %s [-d] [-h HASH] CAPTURE.bin...\n", argv[0]);
        return 2;
    }
    for (; i < argc; i++) {
        Capture c;

        if (!capture_open(&c, argv[i])) {
            fprintf(stderr, "%s: cannot be read\n", argv[i]);
            return 1;
        }
        capture_programs(&c, show, NULL);
        capture_close(&c);
    }
    printf("\n%-9s %-8s %-8s %6s %6s\n", "stage", "head", "whole", "length",
           "uses");
    for (unsigned n = 0; n < entries; n++) {
        printf("%-9s %08x %08x %6u %6u%s\n", stage_name[entry[n].stage],
               entry[n].head, entry[n].whole, entry[n].length, entry[n].uses,
               entry[n].done ? "" : "  not decoded");
    }
    for (int f = 0; f < FMT_COUNT; f++) {
        if (unused[f]) {
            printf("%s: bits %016" PRIx64 " are set and have no effect here\n",
                   usse_format_name[f], unused[f]);
        }
    }
    return failed != 0;
}
