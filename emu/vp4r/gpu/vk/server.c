/*
 * sgx-vulkan: the process that has the Vulkan device. client.c starts it, with
 * a socket and shared memory, and gives it operations: see wire.h. It ends when
 * the socket is closed or its parent does, and does not try to survive the loss
 * of the device.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wire.h"
#include "confine.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* of the driver and its compiler, when that draws on the CPU too */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CPU_DEVICE_MEMORY   0           /* the sanitizers map terabytes */
#else
#define CPU_DEVICE_MEMORY   ((size_t)3 << 30)
#endif

typedef struct {
    Canvas *canvas;
    unsigned width, height;
    uint32_t *data;             /* handles by the client's count; */
    unsigned count, size;
    bool drawn;                 /* its first draw was tried */
} ServedCanvas;
#define NO_DATA             UINT32_MAX

static struct {
    Vk *vk;
    uint8_t *shared;
    WireHeader *header;
    GpuModule *module[WIRE_MODULES];
    GpuTexture *texture[WIRE_TEXTURES];
    ServedCanvas canvas[WIRE_CANVASES];
    uint32_t drawing[2];        /* modules of the draw being worked on */
    unsigned left_out;
    bool no_memory, turns, blank;
    float longest;
    char name[256];
    /* tests: what goes wrong at which operation, see fault() */
    const char *fault;
    unsigned fault_at, runs;
} server;

static void to_client(const void *packet, size_t size)
{
    if (send(WIRE_SOCKET, packet, size, MSG_NOSIGNAL) != (ssize_t)size) {
        _exit(1);
    }
}

static void log_text(void *opaque, SgxLogLevel level, const char *text)
{
    WireLog m = { .kind = WIRE_LOG, .level = level };

    (void)opaque;
    snprintf(m.text, sizeof(m.text), "%s", text);
    to_client(&m, offsetof(WireLog, text) + strlen(m.text) + 1);
}

/*
 * For tests, by the environment variable SGX_VULKAN_FAULT: "hang", "crash" or
 * "compile", with ":n" at the n-th run instead of the first.
 */
static bool fault(const char *kind)
{
    size_t n = strlen(kind);

    return server.fault && !strncmp(server.fault, kind, n) &&
           (!server.fault[n] || server.fault[n] == ':') &&
           server.runs == server.fault_at;
}

static void hang(void)
{
    for (;;) {
        pause();
    }
}

static void watch(void *opaque, bool compiling)
{
    (void)opaque;
    for (int i = 0; i < 2; i++) {
        atomic_store(&server.header->compiling[i],
                     compiling ? server.drawing[i] : 0);
    }
    if (compiling && fault("compile")) {
        hang();
    }
    atomic_fetch_add(&server.header->progress, 1);
}

static void out_of_step(const char *what)
{
    log_text(NULL, SGX_HOST, what);
    _exit(1);
}

/* ---- operations ---- */

static void canvas_done(ServedCanvas *c)
{
    free(c->data);
    *c = (ServedCanvas) { 0 };
}

static void do_draw(const WireDraw *o)
{
    ServedCanvas *c = &server.canvas[o->o.object];
    DrawCall d = o->call;
    uint32_t *data[4] = {
        &d.vertex_secondary, &d.primary, &d.fragment_secondary, &d.indices
    };
    bool ok = c->canvas != NULL;

    d.vertex = o->vertex < WIRE_MODULES ? server.module[o->vertex] : NULL;
    d.fragment = o->fragment < WIRE_MODULES ? server.module[o->fragment] : NULL;
    d.rectangle = o->rectangle;
    ok &= d.vertex && (d.fragment || !o->fragment) &&
          d.textures <= USSE_MAX_TEXTURES &&
          sizeof(*o) + d.rectangles * sizeof(Rectangle) <= o->o.size;
    for (unsigned i = 0; ok && i < d.textures; i++) {
        d.texture[i] = o->texture[i] < WIRE_TEXTURES ?
                       server.texture[o->texture[i]] : NULL;
        ok = d.texture[i] != NULL;
    }
    for (int i = 0; ok && i < 4; i++) {
        ok = *data[i] < c->count && c->data[*data[i]] != NO_DATA;
        if (ok) {
            *data[i] = c->data[*data[i]];
        }
    }
    server.drawing[0] = o->vertex;
    server.drawing[1] = o->fragment;
    if (!ok || !vk_draw(server.vk, c->canvas, &d)) {
        server.left_out++;
        server.blank |= !c->drawn;
    }
    c->drawn = true;
}

static void do_data(const WireData *o, const uint8_t *bytes)
{
    ServedCanvas *c = &server.canvas[o->o.object];
    Data d = { 0, NULL };

    if (c->count == c->size) {
        c->size = c->size ? c->size * 2 : 64;
        c->data = realloc(c->data, c->size * sizeof(*c->data));
        if (!c->data) {
            out_of_step("no memory");
        }
    }
    if (c->canvas) {
        d = vk_data(server.vk, c->canvas, o->words);
    }
    if (d.words) {
        memcpy(d.words, bytes, (size_t)o->words * 4);
    }
    c->data[c->count++] = d.words ? d.handle : NO_DATA;
}

static bool do_finish(const WireFinish *o)
{
    ServedCanvas *c = &server.canvas[o->o.object];
    CanvasResult result = { 0 };
    const void *data = NULL;
    size_t size = 0;

    if (c->canvas && o->o.op == OP_SAVE) {
        size = (size_t)c->width * c->height * CANVAS_BYTES;
        data = vk_canvas_save(server.vk, c->canvas, &result);
    } else if (c->canvas) {
        size = (size_t)(o->area.right - o->area.left) *
               (o->area.bottom - o->area.top) * 4;
        data = vk_canvas_finish(server.vk, c->canvas, o->area, &result);
    }
    canvas_done(c);
    server.no_memory |= result.no_memory;
    server.turns |= result.turns;
    if (result.longest > server.longest) {
        server.longest = result.longest;
    }
    if (!data || size > WIRE_DATA_SIZE) {
        return false;
    }
    memcpy(server.shared + WIRE_DATA_AT, data, size);
    return true;
}

static bool run(uint32_t bytes)
{
    static const uint32_t least[] = {
        [OP_MODULE] = sizeof(WireModule), [OP_MODULE_FREE] = sizeof(WireOp),
        [OP_TEXTURE] = sizeof(WireTexture), [OP_TEXTURE_FREE] = sizeof(WireOp),
        [OP_CANVAS] = sizeof(WireCanvas), [OP_CANVAS_DROP] = sizeof(WireOp),
        [OP_DATA] = sizeof(WireData), [OP_DRAW] = sizeof(WireDraw),
        [OP_FINISH] = sizeof(WireFinish), [OP_SAVE] = sizeof(WireFinish),
    };
    static const uint32_t most[] = {
        [OP_MODULE] = WIRE_MODULES, [OP_MODULE_FREE] = WIRE_MODULES,
        [OP_TEXTURE] = WIRE_TEXTURES, [OP_TEXTURE_FREE] = WIRE_TEXTURES,
        [OP_CANVAS] = WIRE_CANVASES, [OP_CANVAS_DROP] = WIRE_CANVASES,
        [OP_DATA] = WIRE_CANVASES, [OP_DRAW] = WIRE_CANVASES,
        [OP_FINISH] = WIRE_CANVASES, [OP_SAVE] = WIRE_CANVASES,
    };
    bool ok = true;

    if (bytes > WIRE_OPS_SIZE) {
        out_of_step("operations beyond their area");
    }
    for (uint32_t at = 0, next; at < bytes && !vk_lost(server.vk); at = next) {
        const WireOp *o = (WireOp *)(server.shared + WIRE_OPS_AT + at);
        const uint8_t *data = server.shared + WIRE_DATA_AT + o->data;
        uint8_t *to = NULL;

        if (!o->op || o->op > OP_SAVE || o->size < least[o->op] ||
            o->size > bytes - at || o->object >= most[o->op] ||
            o->data > WIRE_DATA_SIZE) {
            out_of_step("operations that make no sense");
        }
        next = at + o->size;
        switch (o->op) {
        case OP_MODULE: {
            const WireModule *m = (const WireModule *)o;

            vk_module_free(server.vk, server.module[o->object]);
            server.module[o->object] =
                vk_module(server.vk, m->words ? (const uint32_t *)data : NULL,
                          m->words);
            break;
        }
        case OP_MODULE_FREE:
            vk_module_free(server.vk, server.module[o->object]);
            server.module[o->object] = NULL;
            break;
        case OP_TEXTURE: {
            const WireTexture *t = (const WireTexture *)o;

            vk_texture_free(server.vk, server.texture[o->object]);
            server.texture[o->object] = vk_texture(server.vk, &t->plan, &to);
            if (server.texture[o->object]) {
                memcpy(to, data, t->plan.host_size);
            }
            break;
        }
        case OP_TEXTURE_FREE:
            vk_texture_free(server.vk, server.texture[o->object]);
            server.texture[o->object] = NULL;
            break;
        case OP_CANVAS: {
            const WireCanvas *w = (const WireCanvas *)o;
            ServedCanvas *c = &server.canvas[o->object];

            vk_canvas_drop(server.vk, c->canvas);
            canvas_done(c);
            c->width = w->width;
            c->height = w->height;
            c->canvas = vk_canvas(server.vk, w->width, w->height, w->depth,
                                  w->init, &to);
            if (c->canvas && w->init != CANVAS_CLEAR) {
                memcpy(to, data, (size_t)w->width * w->height *
                       (w->init == CANVAS_SAVED ? CANVAS_BYTES : 4));
            }
            break;
        }
        case OP_CANVAS_DROP:
            vk_canvas_drop(server.vk, server.canvas[o->object].canvas);
            canvas_done(&server.canvas[o->object]);
            break;
        case OP_DATA:
            do_data((const WireData *)o, data);
            break;
        case OP_DRAW:
            do_draw((const WireDraw *)o);
            break;
        case OP_FINISH:
        case OP_SAVE:
            ok = do_finish((const WireFinish *)o);
            break;
        }
    }
    return ok && !vk_lost(server.vk);
}

/* ---- requests ---- */

static bool start(const WireRequest *r)
{
    VkLog log = { NULL, log_text };
    VkSettings settings = {
        .device = r->device, .validation = r->validation, .memory = r->memory,
        .cache = r->bytes && r->bytes <= WIRE_DATA_SIZE ?
                 server.shared + WIRE_DATA_AT : NULL,
        .cache_size = r->bytes, .watch = watch,
    };
    const char *failed;

    if (r->magic != WIRE_MAGIC || r->layout != WIRE_LAYOUT) {
        out_of_step("sgx-vulkan is not of the same build as the renderer");
    }
    if (r->device == SGX_DEVICE_CPU && !getenv("VK_DRIVER_FILES") &&
        !getenv("VK_ICD_FILENAMES")) {
        /* or the loader loads all to ask what they have, and a GPU's driver
         * then keeps the GPU open */
        setenv("VK_LOADER_DRIVERS_SELECT", "*lvp*,*swiftshader*", 0);
    }
    failed = confine(r->device == SGX_DEVICE_CPU ? CPU_DEVICE_MEMORY : 0,
                     r->device == SGX_DEVICE_GPU);
    if (failed) {
        char text[200];

        snprintf(text, sizeof(text), "the Vulkan process is less confined than "
                 "it should be: %s", failed);
        log_text(NULL, SGX_HOST, text);
    }
    server.vk = vk_new(&settings, &log);
    return server.vk != NULL;
}

int main(int argc, char **argv)
{
    WireRequest request;
    struct stat s;
    ssize_t n;

    /* the parent may be gone since before this was asked for */
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (argc != 2 || getppid() != atoi(argv[1]) || fstat(WIRE_MEMORY, &s) ||
        s.st_size != WIRE_SIZE) {
        fprintf(stderr, "sgx-vulkan is started by the renderer\n");
        return 2;
    }
    syscall(SYS_close_range, WIRE_MEMORY + 1, ~0u, 0);
    server.shared = mmap(NULL, WIRE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                         WIRE_MEMORY, 0);
    if (server.shared == MAP_FAILED) {
        return 1;
    }
    close(WIRE_MEMORY);
    server.header = (WireHeader *)server.shared;
    server.fault = getenv("SGX_VULKAN_FAULT");
    if (server.fault && strchr(server.fault, ':')) {
        server.fault_at = atoi(strchr(server.fault, ':') + 1);
    } else {
        server.fault_at = 1;
    }
    while ((n = recv(WIRE_SOCKET, &request, sizeof(request), 0)) != 0) {
        WireAnswer answer = { .kind = WIRE_DONE };

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n != sizeof(request) || (request.kind != WIRE_START && !server.vk)) {
            return 1;
        }
        switch (request.kind) {
        case WIRE_START:
            answer.ok = start(&request);
            if (answer.ok) {
                snprintf(answer.name, sizeof(answer.name), "%s",
                         vk_name(server.vk));
            }
            break;
        case WIRE_RUN:
            server.runs++;
            if (fault("hang")) {
                hang();
            }
            if (fault("crash")) {
                abort();
            }
            answer.ok = run(request.bytes);
            answer.pipelines = vk_pipelines(server.vk);
            answer.left_out = server.left_out;
            answer.no_memory = server.no_memory;
            answer.turns = server.turns;
            answer.blank = server.blank;
            answer.longest = server.longest;
            server.longest = 0;
            server.left_out = 0;
            server.no_memory = server.turns = server.blank = false;
            break;
        case WIRE_SAVE_CACHE: {
            size_t size;
            void *data = vk_cache(server.vk, &size);

            if (data && size <= WIRE_DATA_SIZE) {
                memcpy(server.shared + WIRE_DATA_AT, data, size);
                answer.ok = 1;
                answer.bytes = size;
            }
            free(data);
            break;
        }
        case WIRE_QUIT:
            vk_free(server.vk);
            return 0;
        default:
            return 1;
        }
        answer.lost = server.vk && vk_lost(server.vk);
        to_client(&answer, sizeof(answer));
        if (answer.lost || !server.vk) {
            /* not exit(): the driver's own clean-up might wait for ever */
            _exit(0);
        }
    }
    _exit(0);
}
