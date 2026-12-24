/*
 * Draw captured GPU commands offline and write the targets as PNG files.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include "capture.h"
#include "front.h"
#include "png.h"
#include "texture.h"
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static bool quiet;

static void message(void *opaque, SgxLogLevel level, const char *text)
{
    static const char *const names[] = { "info", "unknown", "guest", "host" };

    (void)opaque;
    if (!quiet) {
        printf("    %s: %s\n", names[level], text);
    }
}

/* The front end asks for its world through this; it changes with the file. */
static Capture *current;

static bool read_current(void *opaque, uint32_t va, void *buf, size_t len)
{
    (void)opaque;
    return capture_read(current, va, buf, len);
}

static bool write_current(void *opaque, uint32_t va, const void *buf,
                          size_t len)
{
    (void)opaque;
    return capture_write(current, va, buf, len);
}

/* ---- surfaces that the older model has left in rows ---- */

/*
 * That model kept tiled surfaces as rows of the same stride, wrongly, but in
 * itself consistent. Rows of tiles take the same bytes in both forms, so each
 * is put right by itself, unless the renderer has written it.
 */
static void rows_to_tiles(uint32_t address, unsigned stride, unsigned height,
                          unsigned size)
{
    size_t bytes = (size_t)stride * 32 * size;
    uint8_t *rows = malloc(bytes), *tiles = malloc(bytes);

    for (unsigned y = 0; rows && tiles && y < height; y += 32) {
        uint32_t at = address + y / 32 * bytes;
        bool ours = false;

        for (size_t i = 0; i < bytes; i += 16) {
            ours |= capture_is_ours(current, at + i);
        }
        if (ours || !capture_read(current, at, rows, bytes)) {
            continue;
        }
        for (unsigned j = 0; j < 32; j++) {
            for (unsigned x = 0; x < stride; x += 32) {
                memcpy(tiles + texture_tile(x, j, stride) * size,
                       rows + ((size_t)j * stride + x) * size, 32 * size);
            }
        }
        capture_amend(current, at, tiles, bytes);
    }
    free(rows);
    free(tiles);
}

static void fix_target(Front *f, uint32_t pixel_event)
{
    Target t;

    if (front_target(f, pixel_event, &t) && t.layout == 1) {
        rows_to_tiles(t.address, (t.stride + 31) & ~31u, t.y + t.height,
                      t.bytes);
    }
}

static void fix_program(Front *f, uint32_t primary)
{
    PixelProgram p;

    if (!PDS_WORDS(primary) || !front_pixel_program(f, primary, &p)) {
        return;
    }
    for (unsigned i = 0; i < p.textures; i++) {
        Texture t;
        TexturePlan plan;

        if (front_texture(f, p.texture[i], &t) && t.layout == LAYOUT_TILED &&
            texture_plan(f, &t, &plan)) {
            unsigned stride = (t.width + 31) & ~31u;

            rows_to_tiles(t.address, stride, t.height,
                          plan.level[0].stride / stride);
        }
    }
}

static bool fix_draw(void *opaque, const State *state, const Draw *draw)
{
    (void)draw;
    if (state->has_pixel) {
        fix_program(opaque, state->primary);
    }
    return true;
}

/* ---- pictures ---- */

static bool picture(Front *f, const Target *t, const char *path, bool alpha)
{
    static const uint8_t formats[16] = { [0] = 12, [3] = 5, [4] = 4, [5] = 2,
                                         [8] = 0 };
    static const Layout layouts[3] = {
        LAYOUT_STRIDED, LAYOUT_TILED, LAYOUT_TWIDDLED
    };
    Texture x = {
        .layout = layouts[t->layout], .format = formats[t->format],
        .swizzle = t->format == 8 ? 3 : t->swizzle,
        .width = t->x + t->width, .height = t->y + t->height, .levels = 1,
        .faces = 1,
        .stride = t->stride * t->bytes, .address = t->address,
    };
    TexturePlan plan;
    uint8_t *guest = NULL, *host = NULL;
    bool ok = texture_plan(f, &x, &plan) && plan.host_bytes <= 4 &&
              (guest = malloc(plan.guest_size)) &&
              (host = malloc(plan.host_size + (size_t)x.width * x.height * 4))
              && capture_read(current, x.address, guest, plan.guest_size);

    if (ok) {
        uint8_t *out = host + plan.host_size;

        texture_unpack(&x, &plan, guest, host);
        for (size_t i = 0; i < (size_t)x.width * x.height; i++) {
            for (int c = 0; c < 4; c++) {
                out[i * 4 + c] = plan.channel[c] < CH_C0 ?
                                 plan.channel[c] == CH_1 ? 255 : 0 :
                                 host[i * plan.host_bytes + plan.channel[c] -
                                      CH_C0];
            }
        }
        ok = png_write(path, out, x.width, x.height, alpha);
    }
    free(guest);
    free(host);
    return ok;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec + t.tv_nsec * 1e-9) * 1000;
}

static int usage(void)
{
    fputs("usage: sgx-replay [-d cpu|gpu] [-v] [-a] [-q] [-t] [-c FILE]\n"
          "                  [-n TIMES] [-o DIRECTORY] CAPTURE-DIRECTORY...\n"
          "  -v  with Vulkan's validation layer\n"
          "  -a  keep alpha in the pictures\n"
          "  -t  tiled surfaces are right in the captures already\n"
          "  -n  go through the captures so many times, for measurements\n"
          "  -c  file of the pipeline cache\n", stderr);
    return 2;
}

/* cmd99 before cmd100 */
static int by_number(const void *a, const void *b)
{
    return strverscmp(*(char *const *)a, *(char *const *)b);
}

int main(int argc, char **argv)
{
    SgxHost host = { NULL, read_current, write_current, message };
    SgxHost silent = { NULL, read_current, write_current, NULL };
    SgxOptions options = { SGX_DEVICE_CPU };
    const char *out = NULL;
    bool alpha = false, tiled = false;
    unsigned times = 1, done = 0, right = 0;
    uint64_t said[FRONT_MAX_SAID];
    Front front = { .host = &silent, .said = said };
    SgxGpu *gpu;
    SgxStats s;
    int opt;

    setvbuf(stdout, NULL, _IOLBF, 0);
    while ((opt = getopt(argc, argv, "d:vaqtn:o:c:")) != -1) {
        switch (opt) {
        case 'd':
            if (strcmp(optarg, "gpu") && strcmp(optarg, "cpu")) {
                fprintf(stderr, "sgx-replay: -d is gpu or cpu\n");
                return 1;
            }
            options.device = !strcmp(optarg, "gpu") ? SGX_DEVICE_GPU :
                                                      SGX_DEVICE_CPU;
            break;
        case 'v': options.validation = true; break;
        case 'a': alpha = true; break;
        case 'q': quiet = true; break;
        case 't': tiled = true; break;
        case 'n': times = atoi(optarg); break;
        case 'o': out = optarg; break;
        case 'c': options.cache_file = optarg; break;
        default: return usage();
        }
    }
    if (optind == argc) {
        return usage();
    }
    gpu = sgx_gpu_new(&host, &options);
    if (!gpu) {
        return 1;
    }
    for (int d = optind; d < argc; d++) {
        const char *name = strrchr(argv[d], '/') ? strrchr(argv[d], '/') + 1 :
                           argv[d];
        char *pattern;
        glob_t files;

        if (asprintf(&pattern, "%s/cmd*.bin", argv[d]) < 0 ||
            glob(pattern, 0, NULL, &files)) {
            fprintf(stderr, "%s: no captures\n", argv[d]);
            free(pattern);
            continue;
        }
        free(pattern);
        qsort(files.gl_pathv, files.gl_pathc, sizeof(*files.gl_pathv),
              by_number);
        for (unsigned n = 0; n < times; n++) {
            Memory *memory = memory_new();

            sgx_gpu_reset(gpu);
            for (size_t i = 0; memory && i < files.gl_pathc; i++) {
                const char *file = strrchr(files.gl_pathv[i], '/') + 1;
                int length = strcspn(file, ".");
                SgxRender r;
                SgxTransfer t;
                CaptureKind kind;
                uint32_t event;
                Target target;
                SgxStats before, after;
                double start;
                bool ok;

                current = capture_open(files.gl_pathv[i], memory);
                if (!current ||
                    (kind = capture_command(current, &r, &t)) ==
                    CAPTURE_OTHER) {
                    capture_close(current);
                    continue;
                }
                event = kind == CAPTURE_RENDER ? r.pixel_event : t.pixel_event;
                front.code_base = kind == CAPTURE_RENDER ? r.code_base :
                                                           t.code_base;
                if (!tiled) {
                    TransferObject o;

                    fix_target(&front, event);
                    if (kind == CAPTURE_RENDER) {
                        State state;

                        front_state_reset(&state);
                        front_stream(&front, r.vdm, &state, fix_draw, &front);
                    } else if (front_transfer(&front, t.stream_window, t.flags,
                                              &o)) {
                        fix_program(&front, o.primary);
                    }
                }
                sgx_gpu_stats(gpu, &before);
                start = now();
                ok = kind == CAPTURE_RENDER ? sgx_gpu_render(gpu, &r) :
                                              sgx_gpu_transfer(gpu, &t);
                start = now() - start;
                sgx_gpu_stats(gpu, &after);
                done++;
                right += ok;
                printf("%s/%.*s %s %s %7.2f ms (%.2f + %.2f + %.2f)", name,
                       length, file,
                       kind == CAPTURE_RENDER ? "render  " : "transfer",
                       ok ? "ok    " : "FAILED", start,
                       (after.seconds_front - before.seconds_front) * 1000,
                       (after.seconds_gpu - before.seconds_gpu) * 1000,
                       (after.seconds_write - before.seconds_write) * 1000);
                if (kind == CAPTURE_RENDER) {
                    printf("  scene %08x%s%s", r.scene, r.first ? " first" : "",
                           r.last ? " last" : "");
                }
                if (front_target(&front, event, &target)) {
                    printf("  %ux%u at %u,%u of %08x format %08x", target.width,
                           target.height, target.x, target.y, target.address,
                           target.format_word);
                    if (out && !n && (kind != CAPTURE_RENDER || r.last)) {
                        char *path;

                        if (asprintf(&path, "%s/%s-%.*s-%08x.png", out, name, length,
                                     file, target.address) > 0 &&
                            !picture(&front, &target, path, alpha)) {
                            printf("  no picture");
                        }
                        free(path);
                    }
                }
                putchar('\n');
                capture_close(current);
            }
            if (memory) {
                memory_free(memory);
            }
        }
        globfree(&files);
    }
    sgx_gpu_stats(gpu, &s);
    printf("%u of %u commands complete on %s\n"
           "%u renders, %u transfers, %u draws, %u left out\n"
           "%u programs, %u pipelines, %u textures made\n"
           "%.1f MiB of textures, %.1f MiB written; %.1f ms preparing, "
           "%.1f ms drawing, %.1f ms writing\n"
           "%.1f ms for the longest submission\n", right, done,
           sgx_gpu_name(gpu), s.renders, s.transfers, s.draws, s.skipped,
           s.programs, s.pipelines, s.textures, s.bytes_uploaded / 1048576.0,
           s.bytes_written / 1048576.0, s.seconds_front * 1000,
           s.seconds_gpu * 1000, s.seconds_write * 1000,
           s.longest_submission * 1000);
    sgx_gpu_free(gpu);
    return right == done ? 0 : 1;
}
