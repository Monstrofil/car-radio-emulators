/*
 * Reader of GPU captures.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "capture.h"

#define PAGE            4096u
#define HEADER          (32u + 0x10000u)    /* command, register file */
#define PDS(x)          (0xf0000000u + (((x) & 0xffffffu) << 4))
#define COMMAND_TA      0x11bu
#define COMMAND_TQ      0x101u
#define STREAM_WORDS    1024

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *data = NULL;
    long n;

    if (!f) {
        return NULL;
    }
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET)) {
        data = malloc(n + 1);
        if (data && fread(data, 1, n, f) != (size_t)n) {
            free(data);
            data = NULL;
        }
        *size = n;
    }
    fclose(f);
    return data;
}

static int by_va(const void *a, const void *b)
{
    uint32_t x = ((const CapturePage *)a)->va, y = ((const CapturePage *)b)->va;

    return x < y ? -1 : x > y;
}

static bool index_pages(CaptureSpace *s, size_t at, size_t size)
{
    s->page = calloc(size / 8 + 1, sizeof(*s->page));
    if (!s->page) {
        return false;
    }
    while (at + 8 <= size) {
        uint32_t va = le32(s->file + at);

        at += 8;
        if (va & 1) {
            s->page[s->pages++] = (CapturePage) { va - 1, NULL };
        } else if (at + PAGE <= size) {
            s->page[s->pages++] = (CapturePage) { va, s->file + at };
            at += PAGE;
        } else {
            break;
        }
    }
    qsort(s->page, s->pages, sizeof(*s->page), by_va);
    return true;
}

bool capture_open(Capture *c, const char *path)
{
    size_t size = 0, n = strlen(path);
    char client[300];

    memset(c, 0, sizeof(*c));
    if (n < 4 || n >= sizeof(c->name)) {
        return false;
    }
    strcpy(c->name, path);
    c->kernel.file = read_file(path, &size);
    if (!c->kernel.file || size < HEADER) {
        capture_close(c);
        return false;
    }
    for (int i = 0; i < 8; i++) {
        c->command[i] = le32(c->kernel.file + i * 4);
    }
    if (!index_pages(&c->kernel, HEADER, size)) {
        capture_close(c);
        return false;
    }
    snprintf(client, sizeof(client), "%.*sclient", (int)n - 3, path);
    c->client.file = read_file(client, &size);
    if (c->client.file && !index_pages(&c->client, 0, size)) {
        capture_close(c);
        return false;
    }
    return true;
}

void capture_close(Capture *c)
{
    free(c->kernel.file);
    free(c->kernel.page);
    free(c->client.file);
    free(c->client.page);
    memset(c, 0, sizeof(*c));
}

bool capture_read(const CaptureSpace *s, uint32_t va, uint32_t *word)
{
    unsigned low = 0, high = s->pages;

    while (low < high) {
        unsigned middle = (low + high) / 2;
        const CapturePage *p = &s->page[middle];

        if (p->va == (va & ~(PAGE - 1))) {
            *word = p->data ? le32(p->data + (va & (PAGE - 4))) : 0;
            return true;
        }
        if (p->va < va) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return false;
}

uint32_t capture_word(const CaptureSpace *s, uint32_t va)
{
    uint32_t word;

    return capture_read(s, va, &word) ? word : 0;
}

/* The words of the vertex data stream, links followed */
static unsigned read_stream(const CaptureSpace *s, uint32_t va, uint32_t *w)
{
    unsigned words = 0, links = 0;
    uint32_t x;

    while (words + 6 <= STREAM_WORDS && capture_read(s, va, &x) &&
           x != 0xc0000000u) {
        unsigned size = x >> 30 == 1 ? 2 :
                        (x & 0xc1ff0000u) == 0x81c00000u ? 6 : 0;

        if (x && x >> 30 == 0 && links++ < 4) {
            va = x << 2;
            continue;
        }
        if (!size) {
            fprintf(stderr, "stream: %08x at %08x not known\n", x, va);
            break;
        }
        for (; size; size--, va += 4) {
            w[words++] = capture_word(s, va);
        }
    }
    return words;
}

static void event_program(const Capture *c, uint32_t data, CaptureFn *fn,
                          void *opaque)
{
    uint32_t d;

    if (capture_read(&c->client, data, &d) && d) {
        CaptureProgram p = { USSE_PIXEL_EVENT,
            USE_FRAGMENT_BASE + ((d & 0xfffff0) >> 1), USE_FRAGMENT_BASE,
            data, 0, 0, NULL };

        fn(opaque, c, &p);
    }
}

/*
 * The vertex fetch: descriptors of four words, {address, registers, stride,
 * step}, four words with the one that starts the program first, then the PDS
 * code, whose first instruction is 0x67800072.
 */
static uint32_t vertex_start(const CaptureSpace *s, uint32_t data)
{
    for (unsigned at = 4; at < 64; at += 4) {
        if (capture_word(s, data + at * 4) == 0x67800072u) {
            return capture_word(s, data + (at - 4) * 4);
        }
    }
    return 0;
}

/* The PDS data of constants: up to two DMA pairs, then the program's word */
static void secondary_program(const Capture *c, uint32_t data, uint32_t base,
                              CaptureFn *fn, void *opaque)
{
    const CaptureSpace *s = &c->client;

    for (unsigned at = 4; data && at <= 16; at += 4) {
        uint32_t op = capture_word(s, data + at * 4);

        if (op >> 24 == 0x07) {     /* the first DOUT: data ends before it */
            unsigned dma = 0, start;
            uint32_t d;

            while ((capture_word(s, data + (at + dma) * 4) & 0xffff) == 0x8113) {
                dma++;
            }
            start = dma * 4;
            d = capture_word(s, data + start * 4);
            if (start < at && d) {
                CaptureProgram p = { USSE_SECONDARY,
                    base + ((d & 0xfffff0) >> 1), base, data, 0, 0, NULL };

                fn(opaque, c, &p);
            }
            return;
        }
    }
}

bool capture_code(void *opaque, uint32_t address, uint32_t *word)
{
    return capture_read(opaque, address, word);
}

/* "words - 1" in bits 7:0, the first register above */
static bool copy(const CaptureSpace *s, uint32_t from, uint32_t field,
                 uint32_t *to, unsigned room, unsigned *used)
{
    unsigned first = field >> 8 & 0xfff, n = (field & 0xff) + 1;

    if (first + n > room) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        if (!capture_read(s, from + i * 4, &to[first + i])) {
            return false;
        }
    }
    if (used && first + n > *used) {
        *used = first + n;
    }
    return true;
}

/*
 * A DMA descriptor is {address, field}, the field as in the vertex fetch:
 * 0x100db is 220 words to register 256.
 */
bool capture_constants(const Capture *c, uint32_t data, uint32_t base,
                       uint32_t *sa, unsigned words, UsseError *error)
{
    const CaptureSpace *s = &c->client;

    memset(error, 0, sizeof(*error));
    snprintf(error->reason, sizeof(error->reason), "constants not known");
    error->address = data;
    for (unsigned at = 0; at < 16; at += 4) {
        uint32_t w = capture_word(s, data + at * 4);
        uint32_t n = capture_word(s, data + at * 4 + 4);

        if (w >> 28 == 15) {
            if (!copy(s, w, n, sa, words, NULL)) {
                return false;
            }
        } else {
            return usse_run_secondary(base + ((w & 0xfffff0) >> 1), base,
                                      capture_code, (void *)s, sa, words,
                                      error);
        }
    }
    return false;
}

unsigned capture_vertex(const Capture *c, uint32_t data, unsigned index,
                        uint32_t pa[USSE_MAX_REGS])
{
    const CaptureSpace *s = &c->client;
    unsigned used = 0;

    for (unsigned at = 0; capture_word(s, data + (at + 4) * 4) != 0x67800072u;
         at += 4) {
        uint32_t d[4];

        for (int i = 0; i < 4; i++) {
            d[i] = capture_word(s, data + (at + i) * 4);
        }
        if (at == 32 || !copy(s, d[0] + index * d[2], d[1], pa, USSE_MAX_REGS,
                              &used)) {
            return 0;
        }
    }
    return used;
}

/*
 * The PDS code (docs/graphics.md) loads the iterated value first, then the
 * texel. Bits 5:4 and 7:6 of the DOUTI instruction are the registers of the
 * two, minus one; bits 5:4 of DOUTT the format of the texel, 2: F16.
 */
unsigned capture_inputs(const Capture *c, uint32_t data,
                        UsseInput input[USSE_MAX_INPUTS])
{
    const CaptureSpace *s = &c->client;
    uint32_t douti = capture_word(s, data + 12), code = 0;
    unsigned n = 0, reg = 0;

    if (capture_word(s, data + 16) == 0x070001b5u) {
        code = data + 16;
    } else if (capture_word(s, data + 32) == 0x070001b5u) {
        code = data + 32;
    }
    if (!code || !douti) {
        return 0;
    }
    if ((douti >> 12 & 15) != 15) {
        static const UsseFormat formats[] = { USSE_F32, USSE_C10, USSE_F16,
                                              USSE_F32 };
        unsigned slot = douti >> 12 & 15;

        input[n++] = (UsseInput) {
            .slot = slot, .reg = reg, .components = 4,
            .format = slot >= USSE_SLOT_COLOUR && !(douti >> 28 & 3)
                      ? USSE_U8 : formats[douti >> 28 & 3] };
        reg += 1 + (capture_word(s, code + 4) >> 4 & 3);
    }
    if ((douti & 15) != 15) {
        bool half = (capture_word(s, code + 8) >> 4 & 3) == 2;

        input[n++] = (UsseInput) { .slot = douti & 15, .reg = reg,
                                   .components = 4, .sampled = true,
                                   .format = half ? USSE_F16 : USSE_U8 };
    }
    return n;
}

static void draw_programs(const Capture *c, uint32_t stream, CaptureFn *fn,
                          void *opaque)
{
    const CaptureSpace *s = &c->client;
    uint32_t w[STREAM_WORDS], constants = 0, primary = 0, secondary = 0;
    unsigned words = read_stream(s, stream, w), i = 0;

    while (i < words) {
        if (w[i] >> 30 == 1) {
            uint32_t at = PDS(w[i]);

            if (w[i] >> 28 == 4 && w[i + 1] >> 24 == 0x1a) {
                uint32_t state = capture_word(s, at), h;

                h = capture_word(s, state);
                if (state >> 24 == 0xf2 && (h & 0x40)) {
                    unsigned n = 1 + (h & 1) + (h >> 1 & 1) + (h >> 2 & 1);

                    secondary = PDS(capture_word(s, state + n * 4));
                    primary = PDS(capture_word(s, state + n * 4 + 8));
                }
            } else if (w[i] >> 28 == 4) {
                constants = at;
            }
            i += 2;
        } else {
            uint32_t data = PDS(w[i + 4]), d = vertex_start(s, data);
            CaptureProgram v = { USSE_VERTEX,
                USE_VERTEX_BASE + ((d & 0xfffff0) >> 1), USE_VERTEX_BASE, data,
                0, constants, &w[i] };

            if (d) {
                fn(opaque, c, &v);
            } else {
                fprintf(stderr, "%s: vertex fetch at %08x not known\n",
                        c->name, data);
            }
            if (primary) {
                d = capture_word(s, primary);
                CaptureProgram f = { USSE_FRAGMENT,
                    USE_FRAGMENT_BASE + ((d & 0xfffff0) >> 1),
                    USE_FRAGMENT_BASE, primary, secondary, 0, &w[i] };

                fn(opaque, c, &f);
            }
            secondary_program(c, constants, USE_VERTEX_BASE, fn, opaque);
            secondary_program(c, secondary, USE_FRAGMENT_BASE, fn, opaque);
            i += 6;
        }
    }
}

bool capture_programs(const Capture *c, CaptureFn *fn, void *opaque)
{
    uint32_t context = c->command[3], command;

    if (c->command[0] != COMMAND_TA && c->command[0] != COMMAND_TQ) {
        return true;            /* it draws nothing */
    }
    command = capture_word(&c->kernel, context + 12) +
              capture_word(&c->kernel, capture_word(&c->kernel, context + 16) + 4);
    if (c->command[0] == COMMAND_TQ) {
        event_program(c, capture_word(&c->client, command + 0x24), fn, opaque);
        /* the source rectangles: see graphics.md, "Transfers" */
        for (uint32_t at = 0xf0000000u; at < 0xf0010000u; at += 16) {
            uint32_t d = capture_word(&c->client, at), op;

            for (unsigned n = 4; n <= 32; n += 4) {
                op = capture_word(&c->client, at + n * 4);
                if (op == 0x070001a5u) {        /* starts constants */
                    break;
                }
                if (op == 0x070001b5u) {
                    uint32_t code = USE_FRAGMENT_BASE + ((d & 0xfffff0) >> 1);

                    if (code >= USE_FRAGMENT_BASE + 0x1000 &&
                        capture_word(&c->client, code + 4) >> 20 == 0xfa4) {
                        CaptureProgram f = { USSE_FRAGMENT, code,
                            USE_FRAGMENT_BASE, at, 0, 0, NULL };

                        fn(opaque, c, &f);
                    }
                    break;
                }
            }
        }
        return true;
    }
    event_program(c, capture_word(&c->client, capture_word(&c->client,
                  capture_word(&c->client, command + 0x38) + 0x84)) ?
                  capture_word(&c->client,
                               capture_word(&c->client, command + 0x38) + 0x84)
                  : 0, fn, opaque);
    draw_programs(c, capture_word(&c->client, command + 0x4d0), fn, opaque);
    return true;
}
