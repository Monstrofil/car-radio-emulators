/*
 * aa-receiver: Android Auto for the Uconnect VP4.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "aa.h"

extern char **environ;
Config config;

void say(const char *format, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct timespec t;
    va_list args;

    clock_gettime(CLOCK_MONOTONIC, &t);
    va_start(args, format);
    pthread_mutex_lock(&lock);
    printf("aa %ld.%03ld ", (long)t.tv_sec, t.tv_nsec / 1000000);
    vprintf(format, args);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&lock);
    va_end(args);
}

/* Nobody waits for the program: SIGCHLD is ignored, so that it leaves no zombie */
void hook(const char *what, bool on)
{
    char *args[] = { (char *)config.hook, (char *)what, on ? "on" : "off", NULL };
    pid_t pid;
    int e;

    if (config.hook && (e = posix_spawnp(&pid, config.hook, NULL, NULL, args, environ))) {
        say("%s: %s", config.hook, strerror(e));
    }
}

static int usage(void)
{
    fputs("usage: aa-receiver --cert PEM --key PEM [--phone-ca PEM] [--hook PROGRAM] [--verbose] [WHERE]\n"
          "  --cert, --key  certificate (with its chain) and key of this radio. None are built in\n"
          "  --phone-ca     whom to trust with a phone's certificate; without it every phone is taken\n"
          "  --hook         called with \"sound on\", \"sound off\", \"video on\", \"video off\"\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *where = NULL;

    for (int i = 1; i < argc; i++) {
        const char **value = !strcmp(argv[i], "--cert") ? &config.cert : !strcmp(argv[i], "--key") ? &config.key :
                             !strcmp(argv[i], "--phone-ca") ? &config.phone_ca : !strcmp(argv[i], "--hook") ? &config.hook : NULL;
        if (value) {
            if (++i == argc) {
                return usage();
            }
            *value = argv[i];
        } else if (!strcmp(argv[i], "--verbose")) {
            config.verbose = true;
        } else if (argv[i][0] != '-' && !where) {
            where = argv[i];
        } else {
            return usage();
        }
    }
    if (!config.cert || !config.key) {
        return usage();
    }
    if (access(config.cert, R_OK) || access(config.key, R_OK)) {
        say("certificate or key: %s", strerror(errno));
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    return video_init() ? link_loop(where) : 1;
}
