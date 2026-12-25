/*
 * aa-receiver: Android Auto for the Uconnect VP4.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "aa.h"

Config config;

/* The log lies in the radio's memory, and a phone can cause lines without end: a file that is full begins anew */
enum { LOG_MOST = 512 << 10 };

static void bound_log(void)
{
    struct stat s;

    if (!fstat(STDOUT_FILENO, &s) && S_ISREG(s.st_mode) && s.st_size > LOG_MOST && !ftruncate(STDOUT_FILENO, 0)) {
        lseek(STDOUT_FILENO, 0, SEEK_SET);
        puts("the log was full and begins anew");
    }
}

void say(const char *format, ...)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct timespec t;
    va_list args;

    clock_gettime(CLOCK_MONOTONIC, &t);
    va_start(args, format);
    pthread_mutex_lock(&lock);
    bound_log();
    printf("aa %ld.%03ld ", (long)t.tv_sec, t.tv_nsec / 1000000);
    vprintf(format, args);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&lock);
    va_end(args);
}

static int usage(void)
{
    fputs("usage: aa-receiver --cert PEM --key PEM (--phone-ca PEM | --insecure) [--hook PROGRAM] [--bluetooth ADDRESS|FILE]\n"
          "                   [--cropped] [--verbose] [WHERE]\n"
          "  --cert, --key  certificate (with its chain) and key of this radio. None are built in\n"
          "  --phone-ca     whom to trust with a phone's certificate\n"
          "  --insecure     only for tests: take every phone, its certificate is not checked\n"
          "  --hook         path of the program between this one and the radio: see control.c\n"
          "  --bluetooth    the radio's Bluetooth address, AA:BB:CC:DD:EE:FF, or the path of a file with the digits\n"
          "  --cropped      show only the middle of the picture, dot by dot, and not all of it, scaled to 80 %\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *where = NULL;
    int status;

    for (int i = 1; i < argc; i++) {
        const char **value = !strcmp(argv[i], "--cert") ? &config.cert : !strcmp(argv[i], "--key") ? &config.key :
                             !strcmp(argv[i], "--phone-ca") ? &config.phone_ca : !strcmp(argv[i], "--hook") ? &config.hook :
                             !strcmp(argv[i], "--bluetooth") ? &config.bluetooth : NULL;
        if (value) {
            if (++i == argc) {
                return usage();
            }
            *value = argv[i];
        } else if (!strcmp(argv[i], "--verbose")) {
            config.verbose = true;
        } else if (!strcmp(argv[i], "--cropped")) {
            config.cropped = true;
        } else if (!strcmp(argv[i], "--insecure")) {
            config.insecure = true;
        } else if (argv[i][0] != '-' && !where) {
            where = argv[i];
        } else {
            return usage();
        }
    }
    if (!config.cert || !config.key || !config.phone_ca == !config.insecure) {      /* one of the two, not both */
        return usage();
    }
    if (config.insecure) {
        say("--insecure: the phone's certificate is not checked. Only for tests");
    }
    if (access(config.cert, R_OK) || access(config.key, R_OK)) {
        say("certificate or key: %s", strerror(errno));
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    status = video_init() && show_init() && control_init() ? link_loop(where) : 1;
    control_end();
    fflush(stdout);
    _exit(status);                                  /* exit() would wait for the file that the listener's thread reads */
}
