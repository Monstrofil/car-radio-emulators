/*
 * A guest that asks for too much, a driver that hangs or crashes, and the
 * programs in between: here the translator is the real one, and Vulkan is in
 * its process. Every case must end in the time given, leave the target alone
 * where nothing was drawn, and must not keep the next picture from being drawn.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "guest.h"
#include "../confine.h"
#include "../worker.h"
#include "../../usse/tests/assemble.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static SgxDevice device = SGX_DEVICE_CPU;
static atomic_bool cancel;

/* from here to 0xdfffffff every MiB is the same one, as page tables can say */
#define REPEATED            0x20000000u
static uint8_t repeated[1 << 20];
static uint32_t hole, hole_size;        /* not mapped */
static unsigned written;                /* accesses */

static bool access_guest(uint32_t va, uint8_t *to, const uint8_t *from,
                         size_t len)
{
    if (va - hole < hole_size) {
        return false;
    }
    if (va < REPEATED || va >= 0xe0000000u) {
        return to ? guest_read(NULL, va, to, len) :
                    guest_write(NULL, va, from, len);
    }
    for (size_t n; len; len -= n, va += n) {
        size_t at = va & (sizeof(repeated) - 1);

        n = len < sizeof(repeated) - at ? len : sizeof(repeated) - at;
        if (to) {
            memcpy(to, repeated + at, n);
            to += n;
        } else {
            memcpy(repeated + at, from, n);
            from += n;
        }
    }
    return true;
}

static bool host_read(void *opaque, uint32_t va, void *buf, size_t len)
{
    (void)opaque;
    return access_guest(va, buf, NULL, len);
}

static bool host_write(void *opaque, uint32_t va, const void *buf, size_t len)
{
    (void)opaque;
    written++;
    return access_guest(va, NULL, buf, len);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void open_gpu(size_t memory, size_t textures)
{
    SgxHost host = { NULL, host_read, host_write, message };
    SgxOptions options = {
        .device = device, .memory = memory, .texture_memory = textures,
        .cancel = &cancel,
    };

    gpu = sgx_gpu_new(&host, &options);
    if (!gpu) {
        printf("no device\n");
        exit(77);
    }
}

static void close_gpu(void)
{
    sgx_gpu_free(gpu);
    gpu = NULL;
}

/* ---- programs ---- */

static void code(uint32_t va, const uint64_t *c, unsigned count)
{
    guest_write(NULL, va, c, count * 8);
}
#define CODE_AT(va, ...) \
    code(va, (uint64_t[]) { __VA_ARGS__ }, \
         sizeof((uint64_t[]) { __VA_ARGS__ }) / 8)
#define PROGRAM(n)          (CODE + (n) * 0x100)

/* the end: o0 = pa0, pa2, or the four F16 from pa0 on as U8 */
#define MOVE    assemble("VMOV", "j0 l1 f2 u0 o2 h1 w4 m0 e1")
#define MOVE_2  assemble("VMOV", "j2 l1 f2 u0 o2 h1 w4 m0 e1")
#define PACK    assemble("VPCK", "f5 t0 m15 h1 b1 k2 i1 j2 o3 e1")

static uint64_t branch(int to)
{
    char fields[40];

    snprintf(fields, sizeof(fields), "r1 o%u", (unsigned)to & 0xfffff);
    return assemble("BR", fields);
}

/* What a guest that behaves has: positions and colours are passed on. */
static void programs(void)
{
    uint64_t c[6];

    for (int i = 0; i < 5; i++) {
        char fields[60];

        snprintf(fields, sizeof(fields), "j%d l1 f2 u%d o5 h3 w4 m0 e0", i, i);
        c[i] = assemble("VMOV", fields);
    }
    c[5] = assemble("EMIT", "t5 e1");
    code(VERTEX_CODE + 0x100, c, 6);
    CODE_AT(PROGRAM(SOLID), PACK);
    CODE_AT(PROGRAM(TEXTURED), MOVE_2);
    CODE_AT(PROGRAM(COPY), MOVE);
    CODE_AT(PROGRAM(PLACE),
            assemble("VPCK", "f6 t0 m15 h0 b1 k2 l2 w1 i1 j2 o3 e1"));
    CODE_AT(PROGRAM(8), assemble("NOP", "e1"));         /* the constants' */
}

static Stream stream;

static bool simple(const Surface *t, uint32_t scene, const float colour[4],
                   bool first, bool last)
{
    look(&stream, &LOOK(.program = SOLID));
    quad(&stream, 0, 0, t->width, t->height, 0.5, colour, false);
    return kick(t, scene, &stream, first, last);
}

/* Is all well again? "limit": seconds that the back-off may take */
static void recovers(double limit)
{
    Surface t = surface(5, 0, 64, 64);
    double start = now();
    bool ok;

    programs();
    begin();
    do {
        begin();
        ok = simple(&t, 77, (float[4])GREEN, true, true);
        if (!ok) {
            usleep(50000);
        }
    } while (!ok && now() - start < limit);
    CHECK(ok && pixel(&t, 33, 21) == 0xff00ff00, "no picture %.1f s after it, "
          "pixel %08x", now() - start, pixel(&t, 33, 21));
}

/* ---- the process ---- */

/* our children's process ids, the first one; 0: none */
static pid_t server(void)
{
    char path[60];
    int pid = 0;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/self/task/%d/children", (int)gettid());
    f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &pid) != 1) {
            pid = 0;
        }
        fclose(f);
    }
    return pid;
}

static long resident(pid_t pid)         /* MiB */
{
    char path[60];
    long all, here = 0;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
    f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%ld %ld", &all, &here) != 2) {
            here = 0;
        }
        fclose(f);
    }
    return here * getpagesize() >> 20;
}

static void fault(const char *what)
{
    if (what) {
        setenv("SGX_VULKAN_FAULT", what, 1);
    } else {
        unsetenv("SGX_VULKAN_FAULT");
    }
}

/* ---- the translator and the renderer together ---- */

/*
 * "if (red + n == 0) discard;" and the same with -, on bytes: a sum stays at 255
 * and a difference at 0.
 */
static void test_bytes(const Surface *t)
{
    static const struct {
        const char *test;
        unsigned red;
        bool drawn;
    } cases[] = {
        { "l2 u7 z1 m1 e1 f2 q0", 0, false }, { "l2 u7 z1 m1 e1 f2 q0", 1, true },
        { "l2 u7 z1 m1 e1 f2 q1", 0, true }, { "l2 u7 z1 m1 e1 f2 q1", 255, true },
        { "l2 u7 z1 m1", 128, true },           /* red + red */
        { "l2 u8 z1 m1 e1 f2 q2", 1, false }, { "l2 u8 z1 m1 e1 f2 q2", 2, false },
        { "l2 u8 z1 m1 e1 f2 q2", 3, true },
    };
    uint32_t mark[64];

    for (int i = 0; i < 64; i++) {
        mark[i] = 0x12345678;
    }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        float colour[4] = { cases[i].red / 255.0f, 1, 0, 1 };

        begin();
        CODE_AT(PROGRAM(SOLID), assemble("VPCK", "f5 t0 m15 h1 k2 i1 j2 o3"),
                assemble("VTST", cases[i].test),
                /* bits that the driver of an SGX544MP2 sets */
                assemble("KILL", "p3 w1 o0x184"),
                assemble("VMOV", "l1 u0 o2 h1 w4 m0 e1"));
        for (int y = 0; y < 64; y++) {
            guest_write(NULL, t->address + y * sizeof(mark), mark, sizeof(mark));
        }
        CHECK(simple(t, 3, colour, true, true), "bytes %u", i);
        EXPECT(t, 20, 30, cases[i].drawn ? 0xff00ff00 | cases[i].red : mark[0]);
    }
    programs();
}

static void test_programs(void)
{
    static const float colour[4] = { 0x11 / 255.0f, 0x22 / 255.0f,
                                     0x33 / 255.0f, 0x44 / 255.0f };
    Surface t = surface(0, 0, 64, 64), u = surface(1, 0x00100000, 64, 64);

    begin();
    programs();
    open_gpu(0, 0);
    CHECK(simple(&t, 1, colour, true, true), "render");
    EXPECT(&t, 63, 63, 0x44332211);
    CHECK(transfer(&u, &t, COPY, 0, 0, 64, 64), "transfer");
    EXPECT(&u, 63, 63, 0x44112233);
    /* the pixel's own position; halves are rounded either way */
    begin();
    look(&stream, &LOOK(.program = PLACE));
    QUAD(&stream, 0, 0, 64, 64, 0.5, WHITE);
    CHECK(kick(&t, 2, &stream, true, true), "position");
    for (int i = 0; i < 64; i += 9) {
        uint32_t got = pixel(&t, i, 63 - i);

        CHECK((got & 0xff) - i <= 1 && (got >> 8 & 0xff) - (63 - i) <= 1,
              "pixel %d,%d has the position %08x", i, 63 - i, got);
    }
    CHECK(!unexpected, "%u messages", unexpected);
    test_bytes(&t);
}

/* A transfer whose program reads the pixel gets the target's, not what another
 * scene has left. */
static void test_transfer_reads_target(void)
{
    Surface dirty = surface(3, 0, 64, 64), from = surface(0, 0, 64, 64);
    static const uint32_t formats[4] = { 0, 0x04100000, 0x08200000, 0x00300000 };

    for (int i = 0; i < 4; i++) {
        Surface to = surface(1, formats[i], 64, 64);

        begin();
        memset(place(dirty.address, 16384), 0xee, 16384);
        CODE_AT(PROGRAM(COPY), MOVE);
        transfer(&dirty, &dirty, COPY, 0, 0, 64, 64);
        for (int p = 0; p < 64 * 64; p++) {
            uint32_t v = 0x44332211 + p;

            guest_write(NULL, to.address + p * 4, &v, 4);
        }
        /* o0 = o0 | pa0, and pa0 is 0 */
        CODE_AT(PROGRAM(COPY), assemble("VBW",
                                        "o2 b1 j0 k1 m0 f1 q0 g2 e1"));
        CHECK(transfer(&to, &from, COPY, 0, 0, 64, 64), "transfer");
        for (int p = 0; p < 64 * 64; p += 77) {
            uint32_t v = 0;

            guest_read(NULL, to.address + p * 4, &v, 4);
            CHECK(v == 0x44332211u + p, "format %08x: %08x became %08x",
                  formats[i], 0x44332211 + p, v);
        }
    }
    programs();
}

/* Without a background that can be drawn the target's own pixels stay. */
static void test_background(void)
{
    Surface t = surface(1, 0x00100000, 100, 60);
    uint32_t mark = 0x11223344;
    SgxRender r = { .scene = 2, .first = true, .last = true,
                    .background_depth = 1 };
    uint32_t words[4];

    begin();
    guest_write(NULL, t.address + (50 * 100 + 90) * 4, &mark, 4);
    look(&stream, &LOOK(.program = SOLID));
    QUAD(&stream, 0, 0, 20, 20, 0.5, RED);
    emit(&stream, 0xc0000000);
    texture_of(&t, words);
    words[1] = (words[1] & ~(31u << 24)) | 22u << 24;   /* not a format */
    r.vdm = put(&heap_at, 4, stream.w, stream.n * 4);
    stream.n = 0;
    r.pixel_event = pixel_event(&t, 2);
    r.background[0] = no_constants();
    r.background[2] = pixel_program(COPY, words);
    memcpy(r.code_base, bases, sizeof(bases));
    CHECK(!sgx_gpu_render(gpu, &r), "no error");
    EXPECT(&t, 5, 5, 0xffff0000);
    EXPECT(&t, 90, 50, mark);
    EXPECT(&t, 91, 50, 0u);
}

/* A mask may be larger than the target, and is cut to that. */
static void test_mask(void)
{
    static const float white[4] = WHITE;
    Surface t = surface(0, 0, 100, 60);
    Vertex v[3] = { { -4, -4, 0.5, 1 }, { 300, -4, 0.5, 1 },
                    { -4, 200, 0.5, 1 } };
    static const uint16_t index[3] = { 0, 1, 2 };

    begin();
    look(&stream, &LOOK(.isp_a = 3u << 25, .isp_c = 0x02000000));
    draw(&stream, LIST, v, 3, index, 3, false);
    look(&stream, &LOOK(.program = SOLID));
    quad(&stream, 0, 0, 100, 60, 0.5, white, false);
    CHECK(kick(&t, 1, &stream, true, true), "render");
    EXPECT(&t, 99, 59, 0xffffffff);
    CHECK(!unexpected, "%u messages", unexpected);
}

/* Code that could not be read is looked at again. */
static void test_unmapped(void)
{
    Surface t = surface(0, 0, 64, 64);

    begin();
    CODE_AT(PROGRAM(SOLID), assemble("NOP", "e0"), PACK);
    hole = PROGRAM(SOLID);
    hole_size = 0x100;
    CHECK(!simple(&t, 1, (float[4])RED, true, true), "drawn without a program");
    hole_size = 0;
    CHECK(simple(&t, 1, (float[4])RED, true, true), "render");
    EXPECT(&t, 9, 9, 0xff0000ff);
    programs();
}

/* ---- too much of something ---- */

static void test_endless(void)
{
    static const unsigned sides[] = { 64, 256, 1024, 2048 };
    const char *most = getenv("SGX_TEST_SIDE");
    SgxStats stats;
    uint64_t c[20];
    int n = 0;

    /* 16 x something slow, then round again */
    while (n < 16) {
        c[n++] = assemble("VCOMP", "g0 h0 f0 w3 b3 a15 k0 t0");
    }
    c[n] = branch(-n);
    code(PROGRAM(SOLID), c, n + 1);
    for (int i = 0; i < 4; i++) {
        Surface t = { REPEATED, 0x00010000, sides[i], sides[i], sides[i] };
        double start, took;

        begin();
        memset(repeated, 0x55, sizeof(repeated));
        look(&stream, &LOOK(.program = SOLID));
        for (int k = 0; k < 4; k++) {
            QUAD(&stream, 0, 0, sides[i], sides[i], 0.5, RED);
        }
        start = now();
        CHECK(!kick(&t, 1, &stream, true, true), "an endless program ends");
        took = now() - start;
        printf("  endless program, %u x %u, 4 times: %.2f s\n", sides[i],
               sides[i], took);
        CHECK(took < 15, "%.1f s", took);
        sgx_gpu_stats(gpu, &stats);
        printf("  the longest submission until now: %.1f ms\n",
               stats.longest_submission * 1e3);
        /* a GPU has others to serve; "endless" with SGX_TEST_SIDE stops at
         * this size, for a first try */
        CHECK(device == SGX_DEVICE_CPU || stats.longest_submission < 0.05,
              "too long for a GPU");
        if (device != SGX_DEVICE_CPU && stats.longest_submission >= 0.05) {
            break;
        }
        if (most && sides[i] >= strtoul(most, NULL, 10)) {
            break;
        }
    }
    recovers(1);
}

static void test_textures(void)
{
    Surface a = surface(0, 0, 64, 64), b = surface(1, 0, 64, 64);
    Surface image = { REPEATED, 0x00010000, 512, 512, 512 };
    SgxStats stats;
    long before;

    close_gpu();
    open_gpu(0, 8 << 20);
    programs();
    begin();
    simple(&a, 1, (float[4])RED, true, false);          /* never ends */
    before = resident(server());
    for (int i = 0; i < 300; i++) {
        Look l = LOOK(.program = TEXTURED);

        begin();
        memcpy(repeated, &i, sizeof(i));
        texture_of(&image, l.texture);
        look(&stream, &l);
        QUAD(&stream, 0, 0, 64, 64, 0.5, WHITE);
        CHECK(kick(&b, 2, &stream, true, true), "render %d", i);
    }
    sgx_gpu_stats(gpu, &stats);
    CHECK(stats.texture_bytes <= 8 << 20, "%zu bytes of textures",
          stats.texture_bytes);
    printf("  300 new textures of 1 MiB beside an abandoned scene: Vulkan "
           "process from %ld to %ld MiB\n", before, resident(server()));
    CHECK(resident(server()) - before < 60, "memory grows");
    /* one scene that needs more than there is */
    begin();
    for (int i = 0; i < 12; i++) {
        Look l = LOOK(.program = TEXTURED);

        texture_of(&(Surface) { REPEATED + i * 4096, 0x00010000, 512, 512, 512 },
                   l.texture);
        look(&stream, &l);
        QUAD(&stream, 0, 0, 64, 64, 0.5, WHITE);
    }
    CHECK(!kick(&b, 3, &stream, true, true), "too many textures are drawn");
    sgx_gpu_stats(gpu, &stats);
    CHECK(stats.texture_bytes <= 8 << 20, "%zu bytes of textures",
          stats.texture_bytes);
    sgx_gpu_drop(gpu, 1);
    recovers(1);
    close_gpu();
    open_gpu(0, 0);
}

/* 128 words for each of 7998 vertices, times 8, in 20 scenes that never end */
static void test_vertices(void)
{
    static uint32_t index[65535];
    Surface t = surface(0, 0, 64, 64);
    double start = now();

    programs();
    for (int i = 0; i < 65535; i++) {
        index[i] = i * 4;
    }
    for (int scene = 1; scene <= 20; scene++) {
        uint32_t at, ref;

        begin();
        look(&stream, &LOOK(.program = SOLID));
        at = put(&heap_at, 4, index, 8000 * 4);
        ref = PDS_PROGRAM(8, REPEATED, 127 << 8, 4, 0, 0x20 << 4 | 10, 0, 0, 0,
                          0x67800072, 0x2f0191a3, 0x030401f5, 0xaf000000);
        for (int d = 0; d < 8; d++) {
            emit(&stream, 0x81c00000 | 7998);
            emit(&stream, at);
            emit(&stream, 0x71000000);
            emit(&stream, 0x003fffff);
            emit(&stream, 0x78000000 | (ref & 0xffffff));
            emit(&stream, 0x05800002);
        }
        kick(&t, scene, &stream, true, false);
    }
    printf("  20 abandoned scenes with 32 MiB of vertices each: %.1f s, "
           "Vulkan process %ld MiB, this one %ld MiB\n", now() - start,
           resident(server()), resident(getpid()));
    CHECK(resident(server()) < 1000 && resident(getpid()) < 800, "memory grows");
    CHECK(now() - start < 60, "%.1f s", now() - start);
    sgx_gpu_reset(gpu);
    recovers(1);
}

/* Programs that take turns in one place are kept, but not without end. */
static void test_many_programs(void)
{
    Surface t = surface(0, 0, 64, 64);
    SgxStats before, after;

    programs();
    sgx_gpu_stats(gpu, &before);
    for (int i = 0; i < 40; i++) {
        begin();
        if (i & 1) {
            CODE_AT(PROGRAM(SOLID), PACK);
        } else {
            CODE_AT(PROGRAM(SOLID), assemble("NOP", "e0"), PACK);
        }
        CHECK(simple(&t, 1, (float[4])RED, true, true), "render");
    }
    sgx_gpu_stats(gpu, &after);
    CHECK(after.programs - before.programs <= 4, "%u programs translated for 2",
          after.programs - before.programs);
    for (int i = 0; i < 300; i++) {
        uint64_t c[13];

        /* another number of moves between other registers each time */
        for (int k = 0; k < 10; k++) {
            c[k] = i >> k & 1 ? assemble("NOP", "e0") :
                   assemble("VMOV", "j0 l1 f2 u0 o2 h1 w4 m0 e0");
        }
        c[10] = PACK;
        begin();
        code(PROGRAM(SOLID), c, 11);
        CHECK(simple(&t, 1, (float[4])RED, true, true), "render %d", i);
    }
    sgx_gpu_stats(gpu, &after);
    CHECK(after.programs_kept <= 256 && after.pipelines <= 512,
          "%u programs, %u pipelines", after.programs_kept, after.pipelines);
    printf("  300 programs in one place: %u kept, %u pipelines, Vulkan process "
           "%ld MiB\n", after.programs_kept, after.pipelines,
           resident(server()));
    recovers(1);
}

static void test_long_program(void)
{
    static uint64_t c[4096];
    Surface t = surface(0, 0, 64, 64);
    static const int lengths[] = { 64, 512, 4000 };

    for (int i = 0; i < 3; i++) {
        double start = now();
        bool ok;

        for (int k = 0; k < lengths[i]; k++) {
            c[k] = assemble("VPCK", "f5 t7 h1 a7 m15 i1 j2 o3 g0 q32 e0");
        }
        c[lengths[i]] = PACK;
        begin();
        code(CODE + 0x5000, c, lengths[i] + 1);
        CODE_AT(PROGRAM(SOLID), branch((0x5000 - SOLID * 0x100) / 8));
        ok = simple(&t, 1, (float[4])RED, true, true);
        printf("  %d pack instructions with 32 repeats: %s after %.1f s\n",
               lengths[i], ok ? "drawn" : "left out", now() - start);
        CHECK(now() - start < 16, "%.1f s", now() - start);
        recovers(20);
        /* and it is known then */
        CODE_AT(PROGRAM(SOLID), branch((0x5000 - SOLID * 0x100) / 8));
        start = now();
        CHECK(simple(&t, 1, (float[4])RED, true, true) == ok, "other result");
        CHECK(now() - start < 3, "again %.1f s", now() - start);
        recovers(20);
    }
}

/* The interpreter's budget is one for all draws of a command. */
static void test_endless_constants(void)
{
    Surface t = surface(0, 0, 64, 64);
    double one = 0;

    for (int draws = 1; draws <= 256; draws *= 16) {
        double start;

        begin();
        programs();
        CODE_AT(PROGRAM(8), assemble("VCOMP", "g0 h0 f0 w3 b3 a15 k0 t0"),
                branch(-1));
        look(&stream, &LOOK(.program = SOLID));
        for (int i = 0; i < draws && stream.n < 4000; i++) {
            QUAD(&stream, 0, 0, 64, 64, 0.5, RED);
        }
        start = now();
        CHECK(!kick(&t, 1, &stream, true, true), "endless constants end");
        printf("  endless constants, %d draws: %.2f s\n", draws, now() - start);
        one = now() - start;
    }
    CHECK(one < 5, "%.1f s", one);
    recovers(1);
}

/* ---- the Vulkan process goes wrong ---- */

/* A scene of two kicks, and the process gone after "kicks" of them */
static void kill_scene(int kicks)
{
    Surface t = surface(0, 0, 64, 64);
    uint32_t mark = 0x12345678;
    double start;

    begin();
    guest_write(NULL, t.address + 400, &mark, 4);
    if (kicks) {
        CHECK(simple(&t, 1, (float[4])RED, true, false), "first kick");
    }
    kill(server(), SIGKILL);
    start = now();
    if (kicks) {
        CHECK(!simple(&t, 1, (float[4])BLUE, false, true), "last kick");
        EXPECT(&t, 100, 0, mark);
    } else {
        /* one that is whole is done again */
        CHECK(simple(&t, 1, (float[4])BLUE, true, true), "it is not repeated");
        EXPECT(&t, 100, 0, 0xffff0000);
    }
    printf("  process killed after %d kicks: known after %.3f s\n", kicks,
           now() - start);
    CHECK(now() - start < 3, "%.1f s", now() - start);
}

static void test_killed(void)
{
    SgxStats stats;
    double start = now();

    programs();
    kill_scene(1);
    recovers(1);
    close_gpu();
    open_gpu(0, 0);
    kill_scene(0);
    recovers(1);
    /* again and again: longer pauses, but no end */
    for (int i = 0; i < 5; i++) {
        kill(server(), SIGKILL);
        recovers(20);
    }
    sgx_gpu_stats(gpu, &stats);
    printf("  7 losses in %.1f s, all recovered from\n", now() - start);
    CHECK(stats.losses > 2, "%u losses", stats.losses);
    close_gpu();
    open_gpu(0, 0);
}

static void test_faults(void)
{
    static const struct {
        const char *name;
        double limit;
    } faults[] = { { "crash", 3 }, { "hang", 14 }, { "compile", 14 } };
    Surface t = surface(0, 0, 64, 64);

    for (int i = 0; i < 3; i++) {
        uint32_t mark = 0x12345678;
        double start;
        bool ok;

        close_gpu();
        fault(faults[i].name);
        open_gpu(0, 0);
        fault(NULL);
        programs();
        begin();
        guest_write(NULL, t.address, &mark, 4);
        start = now();
        ok = simple(&t, 1, (float[4])RED, true, true);
        printf("  %s: %s after %.2f s\n", faults[i].name,
               ok ? "drawn" : "left out", now() - start);
        CHECK(now() - start < faults[i].limit, "%.1f s", now() - start);
        EXPECT(&t, 0, 0, ok ? 0xff0000ffu : mark);
        CHECK(ok == !strcmp(faults[i].name, "crash"), "result %d", ok);
        if (strcmp(faults[i].name, "compile")) {
            recovers(5);
        } else {
            /* the program is not tried again, others are */
            CHECK(!simple(&t, 1, (float[4])RED, true, true) &&
                  sgx_gpu_name(gpu)[0], "a bad program is tried again");
            CODE_AT(PROGRAM(BLEND), assemble("NOP", "e0"), PACK);
        }
    }
    close_gpu();
    open_gpu(0, 0);
    recovers(1);
}

static void on_timer(int signal)
{
    (void)signal;
    atomic_store(&cancel, true);
}

/* Someone else asks for an end of it. */
static void test_cancel(void)
{
    double start;
    Surface t = surface(0, 0, 64, 64);
    struct itimerspec in = { .it_value.tv_nsec = 300000000 };
    struct sigevent event = { .sigev_notify = SIGEV_SIGNAL,
                              .sigev_signo = SIGUSR1 };
    timer_t timer;

    close_gpu();
    fault("hang");
    open_gpu(0, 0);
    fault(NULL);
    programs();
    begin();
    timer_create(CLOCK_MONOTONIC, &event, &timer);
    timer_settime(timer, 0, &in, NULL);
    start = now();
    CHECK(!simple(&t, 1, (float[4])RED, true, true), "drawn");
    CHECK(now() - start < 1, "cancelled after %.1f s", now() - start);
    timer_delete(timer);
    atomic_store(&cancel, false);
    recovers(0.1);
}

static void test_memory(void)
{
    Surface t = { REPEATED, 0x00010000, 2048, 2048, 2048 };
    Surface image = { REPEATED, 0x00010000, 1024, 1024, 1024 };
    Surface small = surface(0, 0, 64, 64);
    Look l = LOOK(.program = TEXTURED);

    close_gpu();
    open_gpu(48 << 20, 0);
    programs();
    begin();
    CHECK(!simple(&t, 1, (float[4])RED, true, true), "drawn without memory");
    recovers(0.1);
    /* full of textures: they make room */
    for (int i = 0; i < 20; i++) {
        begin();
        memcpy(repeated, &i, sizeof(i));
        texture_of(&image, l.texture);
        look(&stream, &l);
        QUAD(&stream, 0, 0, 64, 64, 0.5, WHITE);
        CHECK(kick(&small, 2, &stream, true, true), "render %d", i);
    }
    CHECK(server() && resident(server()) < 500, "%ld MiB",
          resident(server()));
    recovers(0.1);
    close_gpu();
    open_gpu(0, 0);
}

/* The process must not outlive the one that has started it. */
static void test_orphan(void)
{
    int ends[2];
    pid_t child, other = 0;
    char path[60];

    if (pipe(ends)) {
        return;
    }
    fflush(stdout);
    child = fork();
    if (!child) {
        open_gpu(0, 0);
        other = server();
        if (write(ends[1], &other, sizeof(other)) < 0) {
            _exit(1);
        }
        for (;;) {
            pause();
        }
    }
    if (read(ends[0], &other, sizeof(other)) != sizeof(other)) {
        other = 0;
    }
    close(ends[0]);
    close(ends[1]);
    CHECK(other && !kill(other, 0), "no process");
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    snprintf(path, sizeof(path), "/proc/%d/exe", (int)other);
    for (int i = 0; i < 100 && !access(path, F_OK); i++) {
        usleep(10000);
    }
    CHECK(access(path, F_OK), "process %d is an orphan", (int)other);
}

/* what the Vulkan process gives up */
/* On the CPU no GPU is opened, whatever drivers there are to choose from. */
static void test_no_gpu(void)
{
    static const char *const names[] = { "VK_ICD_FILENAMES", "VK_DRIVER_FILES" };
    SgxHost host = { NULL, host_read, host_write, message };
    char *kept[2], path[300], to[200];
    struct dirent *e;
    ssize_t n;
    DIR *d;

    if (device != SGX_DEVICE_CPU) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        kept[i] = getenv(names[i]) ? strdup(getenv(names[i])) : NULL;
        unsetenv(names[i]);
    }
    close_gpu();
    gpu = sgx_gpu_new(&host, &(SgxOptions) { 0 });
    if (!gpu) {
        printf("  no lavapipe by default: not tested\n");
    } else {
        snprintf(path, sizeof(path), "/proc/%d/fd", (int)server());
        d = opendir(path);
        CHECK(d, "%s", path);
        while (d && (e = readdir(d))) {
            snprintf(path, sizeof(path), "/proc/%d/fd/%s", (int)server(),
                     e->d_name);
            n = readlink(path, to, sizeof(to) - 1);
            to[n > 0 ? n : 0] = 0;
            CHECK(strncmp(to, "/dev/nvidia", 11) && strncmp(to, "/dev/dri", 8),
                  "drawing on the CPU has %s open", to);
        }
        if (d) {
            closedir(d);
        }
    }
    close_gpu();
    for (int i = 0; i < 2; i++) {
        if (kept[i]) {
            setenv(names[i], kept[i], 1);
        }
        free(kept[i]);
    }
    open_gpu(0, 0);
}

static void test_confined(void)
{
    pid_t child;
    int status;

    fflush(stdout);
    child = fork();
    if (!child) {
        const char *failed = confine(0, false);
        char *const argv[] = { "/bin/true", NULL };
        int bad = 0;

        if (failed) {
            printf("  %s\n", failed);
            fflush(stdout);
            _exit(100);
        }
        bad |= open("/etc/passwd", O_RDONLY) >= 0 ? 1 : 0;
        bad |= open("/tmp", O_RDONLY) >= 0 ? 2 : 0;
        bad |= open("/tmp/sgx-test", O_CREAT | O_WRONLY, 0600) >= 0 ? 4 : 0;
        bad |= socket(AF_INET, SOCK_STREAM, 0) >= 0 ? 8 : 0;
        bad |= kill(getppid(), 0) == 0 ? 16 : 0;
        bad |= open("/usr/lib", O_RDONLY) < 0 ? 32 : 0;
        bad |= open("/dev/nvidiactl", O_RDWR) >= 0 ||
               open("/dev/dri/renderD128", O_RDWR) >= 0 ? 64 : 0;
        execv(argv[0], argv);
        _exit(bad);
    }
    waitpid(child, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 100) {
        printf("  not tested\n");
        return;
    }
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status), "it can still do %x",
          status);
}

/* ---- the thread ---- */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned done;
    bool begun, ended;
} Bell;

static void bell_begin(void *opaque)
{
    ((Bell *)opaque)->begun = true;
}

static void bell_done(void *opaque)
{
    Bell *b = opaque;

    pthread_mutex_lock(&b->lock);
    b->done++;
    pthread_cond_broadcast(&b->changed);
    pthread_mutex_unlock(&b->lock);
}

static void bell_end(void *opaque)
{
    ((Bell *)opaque)->ended = true;
}

static SgxWorker *open_worker(Bell *b)
{
    SgxHost host = { NULL, host_read, host_write, message };
    SgxOptions options = { .device = device };
    SgxWorkerHooks hooks = { b, bell_begin, bell_done, bell_end };

    *b = (Bell) { .lock = PTHREAD_MUTEX_INITIALIZER,
                  .changed = PTHREAD_COND_INITIALIZER };
    return sgx_worker_new(&host, &options, &hooks);
}

static SgxWork work_of(const Surface *t, uint32_t scene, const float colour[4],
                       bool first, bool last)
{
    look(&stream, &LOOK(.program = SOLID));
    quad(&stream, 0, 0, t->width, t->height, 0.5, colour, false);
    return (SgxWork) {
        .render = render_of(t, scene, &stream, first, last)
    };
}

/* As the machine does it: a command, what it did when it is over, and then the
 * guest may change all that it used. */
static void test_worker(void)
{
    static const float colours[2][4] = { RED, BLUE };
    Surface t = surface(0, 0, 64, 64);
    double longest = 0;
    size_t size;
    void *saved;
    SgxWorker *w;
    SgxWork k;
    Bell b;

    close_gpu();
    programs();
    w = open_worker(&b);
    CHECK(w && b.begun, "no worker");
    if (!w) {
        return;
    }
    for (unsigned i = 0; i < 100; i++) {
        double start;

        begin();                /* the same memory each time */
        k = work_of(&t, 1, colours[i & 1], true, true);
        start = now();
        sgx_worker_start(w, &k);
        longest = now() - start > longest ? now() - start : longest;
        pthread_mutex_lock(&b.lock);
        while (b.done == i) {
            pthread_cond_wait(&b.changed, &b.lock);
        }
        pthread_mutex_unlock(&b.lock);
        CHECK(sgx_worker_wait(w, 0)->complete, "render %u", i);
        CHECK(!sgx_worker_working(w), "it works still");
        EXPECT(&t, 9, 9, i & 1 ? 0xffff0000u : 0xff0000ffu);
        CHECK(sgx_worker_wait(w, 0)->draws == 1, "%u draws",
              sgx_worker_wait(w, 0)->draws);
    }
    printf("  a command is handed over in %.3f ms at most\n", longest * 1e3);
    CHECK(longest < 0.05, "%.3f s", longest);
    /* a snapshot between two kicks */
    begin();
    k = work_of(&t, 2, colours[0], true, false);
    sgx_worker_start(w, &k);
    saved = sgx_worker_save(w, &size);
    CHECK(saved, "not saved");
    sgx_worker_reset(w);
    CHECK(sgx_worker_load(w, saved, size), "not loaded");
    free(saved);
    look(&stream, &LOOK(.program = SOLID));
    QUAD(&stream, 0, 0, 5, 5, 0.5, GREEN);
    k.render = render_of(&t, 2, &stream, false, true);
    sgx_worker_start(w, &k);
    CHECK(sgx_worker_wait(w, 5)->complete, "last kick");
    EXPECT(&t, 4, 4, 0xff00ff00);
    EXPECT(&t, 5, 5, 0xff0000ff);
    sgx_worker_drop(w, 2);
    sgx_worker_free(w);
    CHECK(b.ended, "the thread has not ended");
    open_gpu(0, 0);
}

/* How long whoever holds the machine's lock can be kept waiting */
static void test_worker_stuck(void)
{
    static const char *const names[] = { "waits", "resets", "ends" };
    Surface t = surface(0, 0, 64, 64);

    close_gpu();
    programs();
    for (int i = 0; i < 3; i++) {
        SgxWorker *w;
        SgxWork k;
        double start;
        Bell b;

        fault("hang");
        w = open_worker(&b);
        fault(NULL);
        begin();
        k = work_of(&t, 1, (float[4])RED, true, true);
        sgx_worker_start(w, &k);
        usleep(100000);
        start = now();
        CHECK(sgx_worker_working(w), "not stuck");
        CHECK(now() - start < 0.05, "asking takes %.3f s", now() - start);
        start = now();
        if (i == 0) {
            CHECK(!sgx_worker_wait(w, 1)->complete, "drawn");
        } else if (i == 1) {
            sgx_worker_reset(w);
        } else {
            sgx_worker_free(w);
        }
        printf("  while the Vulkan process hangs the machine %s: %.2f s\n",
               names[i], now() - start);
        CHECK(now() - start < 1.5, "%.2f s", now() - start);
        if (i < 2) {
            begin();
            k = work_of(&t, 1, (float[4])GREEN, true, true);
            sgx_worker_start(w, &k);
            CHECK(sgx_worker_wait(w, 0)->complete, "render after it");
            EXPECT(&t, 3, 3, 0xff00ff00);
            sgx_worker_free(w);
        }
    }
    open_gpu(0, 0);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } tests[] = {
        { "programs", test_programs },          /* opens the renderer */
        { "target", test_transfer_reads_target },
        { "background", test_background }, { "mask", test_mask },
        { "unmapped", test_unmapped }, { "endless", test_endless },
        { "textures", test_textures }, { "vertices", test_vertices },
        { "many", test_many_programs }, { "long", test_long_program },
        { "constants", test_endless_constants }, { "killed", test_killed },
        { "faults", test_faults }, { "cancel", test_cancel },
        { "memory", test_memory }, { "orphan", test_orphan },
        { "confined", test_confined },
        { "no-gpu", test_no_gpu }, { "worker", test_worker },
        { "worker-stuck", test_worker_stuck },
    };

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGUSR1, on_timer);
    if (argc > 1 && !strcmp(argv[1], "gpu")) {
        device = SGX_DEVICE_GPU;
    }
    for (int i = 0; i < REGIONS; i++) {
        regions[i].data = calloc(1, regions[i].size);
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        unsigned before = failures;
        double start = now();

        if (i && argc > 2 && strcmp(argv[2], tests[i].name)) {
            continue;
        }
        printf("%s\n", tests[i].name);
        tests[i].run();
        printf("%s: %s, %.1f s\n", tests[i].name,
               failures == before ? "ok" : "FAILED", now() - start);
    }
    close_gpu();
    CHECK(!server(), "the Vulkan process is still there");
    printf("abuse: %s\n", failures ? "FAILED" : "ok");
    for (int i = 0; i < REGIONS; i++) {
        free(regions[i].data);
    }
    return failures != 0;
}
