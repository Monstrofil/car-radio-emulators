/*
 * vk.h by way of another process, "sgx-vulkan" (server.c). A shader or a driver
 * that hangs, crashes or takes memory without end does it there; that process
 * can be killed, a thread of this one could not.
 *
 * What the server answers is not trusted: it has a driver in it that has been
 * given the guest's programs. Its numbers are checked here, and no size or
 * offset is taken from the shared memory.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wire.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* seconds: to start Vulkan; without any progress; for one packet in all */
#define START_LIMIT         30.0
#define STALL_LIMIT         10.0
#define TOTAL_LIMIT         30.0
#define QUIT_LIMIT          3.0
#define MAX_MESSAGES        200         /* of one server */
/* vertices, indices, constants of a scene */
#define MAX_SCENE_DATA      (64u << 20)

struct GpuModule {
    uint32_t id;
};

struct GpuTexture {
    uint32_t id;
};

struct Canvas {
    uint32_t id;
    unsigned width, height;
    uint32_t data_count;
    size_t data_bytes;
};

struct Vk {
    VkLog log;
    const atomic_bool *cancel;
    pid_t pid;                  /* 0: none */
    int socket;
    uint8_t *shared;
    uint32_t ops, data;         /* bytes used */
    bool lost, timed_out;
    unsigned messages, pipelines;
    uint32_t blamed[2];
    CanvasResult result;
    char name[256];
    /* numbers in use */
    uint8_t module[WIRE_MODULES], texture[WIRE_TEXTURES],
            canvas[WIRE_CANVASES];
};

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void __attribute__((format(printf, 3, 4)))
say(Vk *vk, SgxLogLevel level, const char *format, ...)
{
    char text[700];
    va_list args;

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (vk->log.log) {
        vk->log.log(vk->log.opaque, level, text);
    }
}

/* ---- the process ---- */

/*
 * Killed ones that have not gone yet: one that is inside the kernel's GPU
 * driver goes when the driver lets it. They are asked for until they are gone.
 */
static atomic_int leaving[16];

static void reap_leaving(void)
{
    for (int i = 0; i < 16; i++) {
        int pid = atomic_load(&leaving[i]);

        if (pid && waitpid(pid, NULL, WNOHANG) != 0) {
            atomic_compare_exchange_strong(&leaving[i], &pid, 0);
        }
    }
}

/* It has ended, or does now. "limit": seconds that it may take by itself. */
static void end_server(Vk *vk, double limit, bool expected)
{
    double start = now();
    bool killed = false;
    int status = 0;
    pid_t gone = 0;

    if (!vk->pid) {
        return;
    }
    while ((gone = waitpid(vk->pid, &status, WNOHANG)) == 0) {
        if (!killed && now() - start > limit) {
            kill(vk->pid, SIGKILL);
            killed = true;
            start = now();
        } else if (killed && now() - start > QUIT_LIMIT) {
            break;
        }
        usleep(1000);
    }
    if (gone == 0) {
        say(vk, SGX_HOST, "the Vulkan process %d does not end: it is still in "
            "the kernel", (int)vk->pid);
        for (int i = 0, none; i < 16; i++) {
            none = 0;
            if (atomic_compare_exchange_strong(&leaving[i], &none, vk->pid)) {
                break;
            }
        }
    } else if (gone > 0 && !killed && !expected) {
        say(vk, SGX_HOST, "the Vulkan process has ended by itself: %s %d",
            WIFSIGNALED(status) ? "signal" : "status",
            WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    }
    vk->pid = 0;
}

static void lose(Vk *vk, const char *why, bool late)
{
    WireHeader *h = (WireHeader *)vk->shared;

    if (vk->lost) {
        return;
    }
    vk->lost = true;
    vk->timed_out = late;
    if (why) {
        say(vk, SGX_HOST, "the Vulkan process is stopped: %s", why);
    }
    for (int i = 0; i < 2 && h; i++) {
        vk->blamed[i] = atomic_load(&h->compiling[i]);
    }
    end_server(vk, why ? 0 : 0.2, false);
}

/* The server is a file beside the program that runs, unless it is given. */
static bool server_path(const char *given, char *path, size_t size)
{
    ssize_t n;
    char *slash;

    if (given) {
        return (size_t)snprintf(path, size, "%s", given) < size;
    }
    n = readlink("/proc/self/exe", path, size - 1);
    if (n <= 0) {
        return false;
    }
    path[n] = 0;
    slash = strrchr(path, '/');
    return slash && (size_t)snprintf(slash + 1, size - (slash + 1 - path),
                                     "sgx-vulkan") < size - (slash + 1 - path);
}

/* what the Vulkan loader and drivers are told by; nothing else goes along */
static char **server_environment(void)
{
    static const char *const names[] = {
        "PATH=", "LANG=", "LD_LIBRARY_PATH=", "ASAN_OPTIONS=",
        "UBSAN_OPTIONS=", "SGX_VULKAN_",
    };
    static const char *const fixed[] = {
        "MESA_SHADER_CACHE_DISABLE=true", "__GL_SHADER_DISK_CACHE=0",
    };
    size_t count = 0, n = 0;
    char **list;

    while (environ[count]) {
        count++;
    }
    list = calloc(count + 3, sizeof(*list));
    for (size_t i = 0; list && i < count; i++) {
        bool take = !strncmp(environ[i], "VK_", 3) ||
                    !strncmp(environ[i], "LP_", 3);

        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
            take |= !strncmp(environ[i], names[k], strlen(names[k]));
        }
        if (take) {
            list[n++] = environ[i];
        }
    }
    if (list) {
        list[n++] = (char *)fixed[0];
        list[n++] = (char *)fixed[1];
    }
    return list;
}

static bool start_server(Vk *vk, const char *given)
{
    char path[4096], parent[32], *argv[] = { path, parent, NULL }, **env;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    sigset_t none, all;
    int pair[2] = { -1, -1 }, memory, high[2] = { -1, -1 }, error = -1;

    if (!server_path(given, path, sizeof(path))) {
        return false;
    }
    snprintf(parent, sizeof(parent), "%d", (int)getpid());
    memory = memfd_create("sgx", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    env = server_environment();
    if (memory >= 0 && !ftruncate(memory, WIRE_SIZE) &&
        /* or the server could take it away under our feet */
        !fcntl(memory, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW |
                                    F_SEAL_SEAL) && env &&
        !socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) {
        vk->shared = mmap(NULL, WIRE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                          memory, 0);
        /* out of the way of the numbers that the server is given */
        high[0] = fcntl(pair[1], F_DUPFD_CLOEXEC, 10);
        high[1] = fcntl(memory, F_DUPFD_CLOEXEC, 10);
    }
    if (vk->shared == MAP_FAILED) {
        vk->shared = NULL;
    }
    if (vk->shared && high[0] >= 0 && high[1] >= 0 &&
        !posix_spawn_file_actions_init(&actions)) {
        /* the machine's own may be its monitor */
        if (!posix_spawn_file_actions_addopen(&actions, 0, "/dev/null",
                                              O_RDONLY, 0) &&
            !posix_spawn_file_actions_addopen(&actions, 1, "/dev/null",
                                              O_WRONLY, 0) &&
            !posix_spawn_file_actions_adddup2(&actions, high[0],
                                              WIRE_SOCKET) &&
            !posix_spawn_file_actions_adddup2(&actions, high[1],
                                              WIRE_MEMORY)) {
            /* the threads of QEMU block signals */
            sigemptyset(&none);
            sigfillset(&all);
            sigdelset(&all, SIGKILL);
            sigdelset(&all, SIGSTOP);
            posix_spawnattr_init(&attributes);
            posix_spawnattr_setsigmask(&attributes, &none);
            posix_spawnattr_setsigdefault(&attributes, &all);
            /* a group of its own: Ctrl-C is for the machine, which ends it */
            posix_spawnattr_setpgroup(&attributes, 0);
            posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK |
                                     POSIX_SPAWN_SETSIGDEF |
                                     POSIX_SPAWN_SETPGROUP);
            error = posix_spawn(&vk->pid, path, &actions, &attributes, argv,
                                env);
            posix_spawnattr_destroy(&attributes);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    if (error) {
        vk->pid = 0;
        say(vk, SGX_HOST, "%s cannot be started: %s", path,
            strerror(error > 0 ? error : errno));
    }
    for (int i = 0; i < 2; i++) {
        if (high[i] >= 0) {
            close(high[i]);
        }
    }
    if (pair[1] >= 0) {
        close(pair[1]);
    }
    if (memory >= 0) {
        close(memory);
    }
    vk->socket = pair[0];
    free(env);
    return !error;
}

static void log_answer(Vk *vk, WireLog *m, size_t size)
{
    SgxLogLevel level = m->level <= SGX_HOST ? (SgxLogLevel)m->level : SGX_HOST;

    if (vk->messages == MAX_MESSAGES) {
        say(vk, SGX_HOST, "no more messages of this Vulkan process are shown");
    }
    if (++vk->messages > MAX_MESSAGES) {
        return;
    }
    ((char *)m)[size] = 0;
    for (char *c = m->text; *c; c++) {
        *c = (unsigned char)*c < 32 || *c == 127 ? ' ' : *c;
    }
    say(vk, level, "%s", m->text);
}

/* Send a packet and wait for the answer. False: the server is gone. */
static bool ask(Vk *vk, const WireRequest *request, double stall, double total,
                WireAnswer *answer)
{
    WireHeader *h = (WireHeader *)vk->shared;
    unsigned progress = atomic_load(&h->progress);
    double start = now(), moved = start;
    union {
        WireAnswer answer;
        WireLog log;
        char bytes[sizeof(WireLog) + sizeof(WireAnswer) + 1];
    } in;

    if (vk->lost) {
        return false;
    }
    if (send(vk->socket, request, sizeof(*request), MSG_NOSIGNAL) !=
        sizeof(*request)) {
        lose(vk, NULL, false);
        return false;
    }
    for (;;) {
        struct pollfd p = { .fd = vk->socket, .events = POLLIN };
        int ready = poll(&p, 1, 50);
        double t = now();
        ssize_t n;

        if (vk->cancel && atomic_load(vk->cancel)) {
            lose(vk, "it is not waited for any longer", false);
            return false;
        }
        if (ready <= 0) {
            unsigned at = atomic_load(&h->progress);

            if (at != progress) {
                progress = at;
                moved = t;
            }
            if (t - moved > stall || t - start > total) {
                lose(vk, atomic_load(&h->compiling[0]) ?
                     "compiling a program takes too long" :
                     "it does not answer in time", true);
                return false;
            }
            continue;
        }
        n = recv(vk->socket, &in, sizeof(in) - 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            continue;
        }
        if (n > (ssize_t)offsetof(WireLog, text) && in.log.kind == WIRE_LOG) {
            log_answer(vk, &in.log, n);
            continue;
        }
        if (n != sizeof(in.answer) || in.answer.kind != WIRE_DONE) {
            lose(vk, n > 0 ? "it answers nonsense" : NULL, false);
            return false;
        }
        *answer = in.answer;
        answer->name[sizeof(answer->name) - 1] = 0;
        if (answer->lost) {
            /* mostly because a submission did not end in time */
            lose(vk, "the device is lost", true);
            return false;
        }
        return true;
    }
}

/* Have everything done that is written down. */
static bool run(Vk *vk)
{
    WireRequest request = { .kind = WIRE_RUN, .bytes = vk->ops };
    WireAnswer answer;

    vk->ops = vk->data = 0;
    if (!ask(vk, &request, STALL_LIMIT, TOTAL_LIMIT, &answer)) {
        return false;
    }
    vk->pipelines = answer.pipelines;
    vk->result.left_out += answer.left_out;
    vk->result.no_memory |= answer.no_memory != 0;
    vk->result.turns |= answer.turns != 0;
    vk->result.blank |= answer.blank != 0;
    if (answer.longest > vk->result.longest) {
        vk->result.longest = answer.longest;
    }
    return answer.ok;
}

/*
 * Room for an operation and its bytes, after having done what is written down
 * if there is none. The header is filled in. NULL: too big, or lost.
 */
static void *operation(Vk *vk, uint32_t op, size_t size, uint32_t object,
                       size_t data, uint8_t **bytes)
{
    WireOp *o;

    size = (size + 15) & ~(size_t)15;
    data = (data + 63) & ~(size_t)63;
    if (size > WIRE_OPS_SIZE || data > WIRE_DATA_SIZE || vk->lost) {
        return NULL;
    }
    if (vk->ops + size > WIRE_OPS_SIZE || vk->data + data > WIRE_DATA_SIZE) {
        run(vk);
        if (vk->lost) {
            return NULL;
        }
    }
    o = (WireOp *)(vk->shared + WIRE_OPS_AT + vk->ops);
    memset(o, 0, size);
    *o = (WireOp) { op, size, object, vk->data };
    if (bytes) {
        *bytes = vk->shared + WIRE_DATA_AT + vk->data;
    }
    vk->ops += size;
    vk->data += data;
    return o;
}

/* Numbers start from 1. 0: all are in use. */
static uint32_t take_number(uint8_t *used, unsigned count)
{
    for (unsigned i = 1; i < count; i++) {
        if (!used[i]) {
            used[i] = 1;
            return i;
        }
    }
    return 0;
}

Vk *vk_new(const VkSettings *settings, const VkLog *log)
{
    WireRequest request = {
        .kind = WIRE_START, .magic = WIRE_MAGIC, .layout = WIRE_LAYOUT,
        .device = settings->device, .validation = settings->validation,
        .memory = settings->memory,
    };
    WireAnswer answer;
    Vk *vk = calloc(1, sizeof(*vk));

    if (!vk) {
        return NULL;
    }
    reap_leaving();
    vk->log = *log;
    vk->cancel = settings->cancel;
    vk->socket = -1;
    if (start_server(vk, settings->server)) {
        if (settings->cache && settings->cache_size <= WIRE_DATA_SIZE) {
            memcpy(vk->shared + WIRE_DATA_AT, settings->cache,
                   settings->cache_size);
            request.bytes = settings->cache_size;
        }
        if (ask(vk, &request, START_LIMIT, START_LIMIT, &answer) &&
            answer.ok) {
            memcpy(vk->name, answer.name, sizeof(vk->name));
            for (char *c = vk->name; *c; c++) {
                *c = (unsigned char)*c < 32 || *c == 127 ? ' ' : *c;
            }
            return vk;
        }
    }
    vk_free(vk);
    return NULL;
}

void vk_free(Vk *vk)
{
    if (!vk) {
        return;
    }
    if (vk->pid) {
        WireRequest request = { .kind = WIRE_QUIT };

        send(vk->socket, &request, sizeof(request), MSG_NOSIGNAL);
        end_server(vk, QUIT_LIMIT, true);
    }
    if (vk->socket >= 0) {
        close(vk->socket);
    }
    if (vk->shared) {
        munmap(vk->shared, WIRE_SIZE);
    }
    reap_leaving();
    free(vk);
}

const char *vk_name(const Vk *vk)
{
    return vk->name;
}

bool vk_lost(const Vk *vk)
{
    return vk->lost;
}

bool vk_timed_out(const Vk *vk)
{
    return vk->timed_out;
}

unsigned vk_pipelines(const Vk *vk)
{
    return vk->pipelines;
}

void *vk_cache(Vk *vk, size_t *size)
{
    WireRequest request = { .kind = WIRE_SAVE_CACHE };
    WireAnswer answer;
    void *data;

    *size = 0;
    if (vk->ops) {
        run(vk);
    }
    if (!ask(vk, &request, QUIT_LIMIT, QUIT_LIMIT, &answer) || !answer.ok ||
        !answer.bytes || answer.bytes > WIRE_DATA_SIZE ||
        !(data = malloc(answer.bytes))) {
        return NULL;
    }
    memcpy(data, vk->shared + WIRE_DATA_AT, answer.bytes);
    *size = answer.bytes;
    return data;
}

/* ---- the calls ---- */

GpuModule *vk_module(Vk *vk, const uint32_t *words, size_t count)
{
    GpuModule *m = calloc(1, sizeof(*m));
    uint8_t *bytes;
    WireModule *o;

    count = words ? count : 0;
    if (!m || !(m->id = take_number(vk->module, WIRE_MODULES)) ||
        !(o = operation(vk, OP_MODULE, sizeof(*o), m->id, count * 4,
                        &bytes))) {
        vk_module_free(vk, m);
        return NULL;
    }
    o->words = count;
    if (count) {
        memcpy(bytes, words, count * 4);
    }
    return m;
}

void vk_module_free(Vk *vk, GpuModule *m)
{
    if (m && m->id) {
        operation(vk, OP_MODULE_FREE, sizeof(WireOp), m->id, 0, NULL);
        vk->module[m->id] = 0;
    }
    free(m);
}

bool vk_module_blamed(const Vk *vk, const GpuModule *m)
{
    return m && (vk->blamed[0] == m->id || vk->blamed[1] == m->id);
}

GpuTexture *vk_texture(Vk *vk, const TexturePlan *plan, uint8_t **texels)
{
    GpuTexture *t = calloc(1, sizeof(*t));
    WireTexture *o;

    if (!t || !(t->id = take_number(vk->texture, WIRE_TEXTURES)) ||
        !(o = operation(vk, OP_TEXTURE, sizeof(*o), t->id, plan->host_size,
                        texels))) {
        vk_texture_free(vk, t);
        return NULL;
    }
    o->plan = *plan;
    return t;
}

void vk_texture_free(Vk *vk, GpuTexture *t)
{
    if (t && t->id) {
        operation(vk, OP_TEXTURE_FREE, sizeof(WireOp), t->id, 0, NULL);
        vk->texture[t->id] = 0;
    }
    free(t);
}

Canvas *vk_canvas(Vk *vk, unsigned width, unsigned height, float depth,
                  CanvasInit init, uint8_t **contents)
{
    static const uint8_t bytes[] = { 0, 4, CANVAS_BYTES };
    Canvas *c = calloc(1, sizeof(*c));
    WireCanvas *o;

    if (!c || !(c->id = take_number(vk->canvas, WIRE_CANVASES)) ||
        !(o = operation(vk, OP_CANVAS, sizeof(*o), c->id,
                        (size_t)width * height * bytes[init], contents))) {
        vk_canvas_drop(vk, c);
        return NULL;
    }
    c->width = o->width = width;
    c->height = o->height = height;
    o->init = init;
    o->depth = depth;
    return c;
}

static void canvas_gone(Vk *vk, Canvas *c)
{
    if (c && c->id) {
        vk->canvas[c->id] = 0;
    }
    free(c);
}

void vk_canvas_drop(Vk *vk, Canvas *c)
{
    if (c && c->id) {
        operation(vk, OP_CANVAS_DROP, sizeof(WireOp), c->id, 0, NULL);
    }
    canvas_gone(vk, c);
}

Data vk_data(Vk *vk, Canvas *c, size_t words)
{
    uint8_t *bytes;
    WireData *o;

    if (words > MAX_SCENE_DATA / 4 ||
        c->data_bytes + words * 4 > MAX_SCENE_DATA ||
        !(o = operation(vk, OP_DATA, sizeof(*o), c->id, words * 4, &bytes))) {
        return (Data) { 0, NULL };
    }
    o->words = words;
    c->data_bytes += words * 4;
    return (Data) { c->data_count++, (uint32_t *)bytes };
}

bool vk_draw(Vk *vk, Canvas *c, const DrawCall *d)
{
    size_t rectangles = d->rectangles * sizeof(Rectangle);
    WireDraw *o = operation(vk, OP_DRAW, sizeof(*o) + rectangles, c->id, 0,
                            NULL);

    if (!o) {
        return false;
    }
    o->call = *d;
    o->vertex = d->vertex->id;
    o->fragment = d->fragment ? d->fragment->id : 0;
    for (unsigned i = 0; i < d->textures; i++) {
        o->texture[i] = d->texture[i]->id;
    }
    memcpy(o->rectangle, d->rectangle, rectangles);
    return true;
}

static const uint8_t *finish(Vk *vk, Canvas *c, uint32_t op, Rectangle area,
                             CanvasResult *result)
{
    WireFinish *o = operation(vk, op, sizeof(*o), c->id, 0, NULL);
    bool ok = o != NULL;

    if (ok) {
        o->area = area;
        ok = run(vk);
    }
    *result = vk->result;
    vk->result = (CanvasResult) { 0 };
    canvas_gone(vk, c);
    /* it has given its last answer: the pixels do not change any more, and if
     * they do, they are only pixels */
    return ok ? vk->shared + WIRE_DATA_AT : NULL;
}

const uint32_t *vk_canvas_finish(Vk *vk, Canvas *c, Rectangle area,
                                 CanvasResult *result)
{
    if (area.left < 0 || area.top < 0 || area.right <= area.left ||
        area.bottom <= area.top || (unsigned)area.right > c->width ||
        (unsigned)area.bottom > c->height) {
        *result = (CanvasResult) { 0 };
        vk_canvas_drop(vk, c);
        return NULL;
    }
    return (const uint32_t *)finish(vk, c, OP_FINISH, area, result);
}

const uint8_t *vk_canvas_save(Vk *vk, Canvas *c, CanvasResult *result)
{
    return finish(vk, c, OP_SAVE, (Rectangle) { 0 }, result);
}
