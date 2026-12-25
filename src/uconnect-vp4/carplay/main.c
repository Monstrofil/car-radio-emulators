/*
 * cp-receiver: CarPlay for the Uconnect VP4. See ../CARPLAY.md for what is missing.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cp.h"
#include "../platform/log.h"

Platform platform = { .name = "carplay", .phone = "apple" };
Config config = {
    .name = "Car radio", .model = "VP4", .maker = "cp-receiver", .serial = "0", .firmware = "0.1", .hardware = "0", .language = "en",
    .state = "carplay-state", .i2c = "/dev/i2c2", .width = SCREEN_W, .height = SCREEN_H,
};

void say(const char *format, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    char text[300];
    va_list args;
    int64_t t = clock_ms();

    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    for (char *p = text; *p; p++) {                 /* names and such come from the phone */
        if ((unsigned char)*p < ' ' || *p == 127) {
            *p = '?';
        }
    }
    pthread_mutex_lock(&lock);
    bound_log();
    printf("cp %ld.%03d %s\n", (long)(t / 1000), (int)(t % 1000), text);
    fflush(stdout);
    pthread_mutex_unlock(&lock);
}

int64_t clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int usage(void)
{
    fputs("usage: cp-receiver [--name TEXT] [--model TEXT] [--maker TEXT] [--serial TEXT] [--firmware TEXT] [--hardware TEXT]\n"
          "    [--language CODE] [--components FILE] [--state FOLDER] [--i2c BUS] [--size WxH] [--port NUMBER] [--only-device]\n"
          "    [--hook PROGRAM] [--turns FOLDER] [--cropped] [--verbose]\n"
#ifdef CP_TEST_CHIP
          "    --test-chip FOLDER [WHERE]\n"
          "  --test-chip   key and certificate of make-test-chip.sh. No iPhone accepts them, only stand_in_iphone.py\n"
#else
          "    [WHERE]\n"
#endif
          "  --components  more parameters of the identification: see accessory.c\n"
          "  --state       folder for this radio's key and the phones it knows\n"
          "  --size        the picture that the phone is asked for\n"
          "  --port        where the phone connects to; else 7000 by cable\n"
          "  --hook        the program between this one and the radio: ../platform/hook.sh. Without it only the picture is shown\n"
          "  --turns       where this one and the receiver for Android phones see whose turn it is\n"
          "  --cropped     the middle of the picture dot by dot, not all of it scaled. These three only in the radio\n"
          "  --only-device the USB port is never the host: the phone needs no change of roles\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    static const struct { const char *option, **value; } TEXTS[] = {
        { "--name", &config.name }, { "--model", &config.model }, { "--maker", &config.maker }, { "--serial", &config.serial },
        { "--firmware", &config.firmware }, { "--hardware", &config.hardware }, { "--language", &config.language },
        { "--components", &config.components }, { "--state", &config.state }, { "--i2c", &config.i2c },
        { "--hook", &platform.hook }, { "--turns", &platform.turns },
#ifdef CP_TEST_CHIP
        { "--test-chip", &config.test_chip },
#endif
    };
    const char *where = NULL;

    for (int i = 1; i < argc; i++) {
        const char **value = NULL;
        for (unsigned k = 0; k < sizeof(TEXTS) / sizeof(*TEXTS); k++) {
            value = strcmp(argv[i], TEXTS[k].option) ? value : TEXTS[k].value;
        }
        if (value) {
            if (++i == argc || strlen(argv[i]) > 200) {
                return usage();
            }
            *value = argv[i];
        } else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &config.width, &config.height) != 2 || config.width < 16 || config.height < 16 ||
                config.width > 4096 || config.height > 4096) {
                return usage();
            }
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            config.port = atoi(argv[++i]);
            if (config.port < 1 || config.port > 65535) {
                return usage();
            }
        } else if (!strcmp(argv[i], "--cropped")) {
            platform.cropped = true;
        } else if (!strcmp(argv[i], "--only-device")) {
            config.only_device = true;
        } else if (!strcmp(argv[i], "--verbose")) {
            config.verbose = platform.verbose = true;
        } else if (argv[i][0] != '-' && !where) {
            where = argv[i];
        } else {
            return usage();
        }
    }
    signal(SIGPIPE, SIG_IGN);
    if (!pair_init()) {
        return 1;
    }
    if (!accessory_init()) {
        return platform_no_chip();
    }
    if (!video_init()) {
        return 1;
    }
    return platform_loop(where);
}
