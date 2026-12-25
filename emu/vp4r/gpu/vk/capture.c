/*
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "capture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE                4096u
#define PAGES               (1u << 20)
#define REGISTERS           0x10000
#define CODE_BASE_0         0x0a0c
#define PROGRAM_HEAPS       0xf0000000u     /* PDS and USSE: no surfaces */
#define KICK_TRANSFER       0x101
#define KICK_TA             0x11b

/* small textures share pages, so it is kept for each few bytes who wrote them */
#define UNIT                16u
#define UNITS               (PAGE / UNIT)
typedef struct {
    uint8_t data[PAGE];
    uint8_t seen[PAGE];         /* the captured page that ours stands for */
    bool ours[UNITS];
    bool fresh[UNITS];          /* written since the last capture */
} Ours;

struct Memory {
    Ours *page[PAGES];          /* by physical page number */
};

typedef struct {
    uint32_t pte;               /* 0: not mapped */
    const uint8_t *data;
} Page;

typedef struct {
    uint8_t *file;
    Page *page;                 /* by virtual page number */
} Space;

struct Capture {
    Memory *memory;
    Space kernel, client;
    uint32_t word[8];
    const uint8_t *registers;
};

static const uint8_t zeros[PAGE];

Memory *memory_new(void)
{
    return calloc(1, sizeof(Memory));
}

void memory_free(Memory *m)
{
    for (unsigned i = 0; i < PAGES; i++) {
        free(m->page[i]);
    }
    free(m);
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint8_t *load(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *data = NULL;
    long length;

    if (!f) {
        return NULL;
    }
    if (!fseek(f, 0, SEEK_END) && (length = ftell(f)) >= 0 &&
        !fseek(f, 0, SEEK_SET) && (data = malloc(length + 1)) &&
        fread(data, 1, length, f) == (size_t)length) {
        *size = length;
    } else {
        free(data);
        data = NULL;
    }
    fclose(f);
    return data;
}

/* {address, PTE, 4096 bytes}; bit 0 of the address: zeros, not stored */
static bool space_open(Space *s, uint8_t *file, size_t at, size_t size)
{
    s->file = file;
    s->page = calloc(PAGES, sizeof(*s->page));
    if (!s->page) {
        return false;
    }
    while (at + 8 <= size) {
        uint32_t va = get32(file + at), pte = get32(file + at + 4);
        Page *p = &s->page[va / PAGE];

        at += 8;
        p->pte = pte;
        p->data = zeros;
        if (!(va & 1)) {
            if (at + PAGE > size) {
                p->pte = 0;
                return false;
            }
            p->data = file + at;
            at += PAGE;
        }
    }
    return at == size;
}

Capture *capture_open(const char *path, Memory *memory)
{
    Capture *c = calloc(1, sizeof(*c));
    size_t size = 0, length = strlen(path);
    uint8_t *file = load(path, &size);
    char *client;

    if (!c || !file || size < 32 + REGISTERS || length < 4 ||
        !space_open(&c->kernel, file, 32 + REGISTERS, size)) {
        fprintf(stderr, "%s: not a capture\n", path);
        if (c && c->kernel.file) {
            capture_close(c);
        } else {
            free(file);
            free(c);
        }
        return NULL;
    }
    c->memory = memory;
    c->registers = file + 32;
    for (int i = 0; i < 8; i++) {
        c->word[i] = get32(file + i * 4);
    }
    client = malloc(length + 4);
    if (client) {
        memcpy(client, path, length - 3);       /* .bin */
        strcpy(client + length - 3, "client");
        file = load(client, &size);
        free(client);
        if (file && !space_open(&c->client, file, 0, size)) {
            fprintf(stderr, "%s: the client's memory is cut off\n", path);
        }
    }
    for (unsigned i = 0; c->client.page && i < PAGES; i++) {
        const Page *p = &c->client.page[i];
        Ours *const *o = &memory->page[p->pte / PAGE];

        if (!p->pte || !*o) {
            continue;
        }
        for (unsigned u = 0; u < UNITS; u++) {
            unsigned at = u * UNIT;

            if (i >= PROGRAM_HEAPS / PAGE) {
                /* it was a surface's page, and was given to a program */
                (*o)->ours[u] = false;
            } else if (!(*o)->fresh[u] &&
                memcmp((*o)->seen + at, p->data + at, UNIT)) {
                /* the guest has written there since */
                (*o)->ours[u] = false;
            }
            if (!(*o)->ours[u]) {
                memcpy((*o)->data + at, p->data + at, UNIT);
            }
            memcpy((*o)->seen + at, p->data + at, UNIT);
            (*o)->fresh[u] = false;
        }
    }
    return c;
}

void capture_close(Capture *c)
{
    if (c) {
        free(c->kernel.file);
        free(c->kernel.page);
        free(c->client.file);
        free(c->client.page);
        free(c);
    }
}

static Page *client_page(Capture *c, uint32_t va)
{
    Page *p = c->client.page ? &c->client.page[va / PAGE] : NULL;

    return p && p->pte ? p : NULL;
}

bool capture_read(void *opaque, uint32_t va, void *buf, size_t len)
{
    Capture *c = opaque;
    uint8_t *out = buf;

    while (len) {
        Page *p = client_page(c, va);
        uint32_t at = va % PAGE;
        size_t n = PAGE - at < len ? PAGE - at : len;
        Ours *o;

        if (!p) {
            return false;
        }
        o = c->memory->page[p->pte / PAGE];
        memcpy(out, (o ? o->data : p->data) + at, n);
        out += n;
        va += n;
        len -= n;
    }
    return true;
}

static bool change(Capture *c, uint32_t va, const uint8_t *in, size_t len,
                   bool fresh)
{
    while (len) {
        Page *p = client_page(c, va);
        uint32_t at = va % PAGE;
        size_t n = PAGE - at < len ? PAGE - at : len;
        Ours **o;

        if (!p) {
            return false;
        }
        o = &c->memory->page[p->pte / PAGE];
        if (!*o) {
            *o = malloc(sizeof(**o));
            if (!*o) {
                return false;
            }
            memcpy((*o)->data, p->data, PAGE);
            memcpy((*o)->seen, p->data, PAGE);
            memset((*o)->ours, 0, sizeof((*o)->ours));
            memset((*o)->fresh, 0, sizeof((*o)->fresh));
        }
        memcpy((*o)->data + at, in, n);
        for (unsigned u = at / UNIT; u <= (at + n - 1) / UNIT; u++) {
            (*o)->ours[u] = true;
            (*o)->fresh[u] |= fresh;
        }
        in += n;
        va += n;
        len -= n;
    }
    return true;
}

bool capture_write(void *opaque, uint32_t va, const void *buf, size_t len)
{
    return change(opaque, va, buf, len, true);
}

bool capture_amend(Capture *c, uint32_t va, const void *buf, size_t len)
{
    return change(c, va, buf, len, false);
}

bool capture_is_ours(Capture *c, uint32_t va)
{
    Page *p = client_page(c, va);

    const Ours *o = p ? c->memory->page[p->pte / PAGE] : NULL;

    return o && o->ours[va % PAGE / UNIT];
}

static uint32_t kernel(const Capture *c, uint32_t va)
{
    const Page *p = &c->kernel.page[va / PAGE];

    return p->pte && va % PAGE <= PAGE - 4 ? get32(p->data + va % PAGE) : 0;
}

static const uint8_t yuv_place[SGX_YUV_WORDS] = {
    0xb8, 0xbc, 0xc0, 0xc4, 0xd8, 0xe0,
};

/* The structures are those of machine/vp4r_sgx.c. */
CaptureKind capture_command(Capture *c, SgxRender *r, SgxTransfer *t)
{
    uint32_t context = c->word[3], base = kernel(c, context + 12);
    uint32_t cmd = base + kernel(c, kernel(c, context + 16) + 4);
    uint32_t bases[SGX_CODE_BASES], registers, depth;

    if (!c->client.page) {
        return CAPTURE_OTHER;
    }
    for (int i = 0; i < SGX_CODE_BASES; i++) {
        bases[i] = get32(c->registers + CODE_BASE_0 + i * 4);
    }
    if (c->word[0] == KICK_TA) {
        registers = kernel(c, cmd + 0x38);
        depth = kernel(c, registers + 0x68);
        *r = (SgxRender) {
            .scene = registers,
            .first = kernel(c, cmd + 4) & 1, .last = kernel(c, cmd + 4) & 2,
            .vdm = kernel(c, cmd + 0x4d0),
            .pixel_event = kernel(c, registers + 0x84),
            .background = { kernel(c, cmd + 8), kernel(c, cmd + 12),
                            kernel(c, cmd + 16) },
        };
        memcpy(&r->background_depth, &depth, 4);
        for (int i = 0; i < SGX_YUV_WORDS; i++) {
            r->yuv[i] = kernel(c, registers + yuv_place[i]);
        }
        memcpy(r->code_base, bases, sizeof(bases));
        return CAPTURE_RENDER;
    }
    if (c->word[0] == KICK_TRANSFER) {
        *t = (SgxTransfer) {
            .flags = kernel(c, cmd), .stream_window = kernel(c, cmd + 0x18),
            .pixel_event = kernel(c, cmd + 0x24),
            .first_tile = kernel(c, cmd + 0x30),
            .last_tile = kernel(c, cmd + 0x34),
        };
        memcpy(t->code_base, bases, sizeof(bases));
        return CAPTURE_TRANSFER;
    }
    return CAPTURE_OTHER;
}
