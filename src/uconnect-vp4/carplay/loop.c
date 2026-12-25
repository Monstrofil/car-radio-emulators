/*
 * The one thread that runs all parts of the receiver, on a PC and in the radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include "cp.h"

enum { MOST = 32 };
static int wake[2] = { -1, -1 };

void net_wake(void)
{
    if (wake[1] >= 0 && write(wake[1], "", 1) < 0) {
        return;                                     /* it is full, so the loop wakes anyway */
    }
}

static int sooner(int a, int b) { return a < 0 ? b : b < 0 || a < b ? a : b; }

int loop_run(const char *where, int input, void (*line)(char *), int (*more)(void))
{
    static uint8_t b[1001];

    if (pipe(wake) || fcntl(wake[0], F_SETFL, O_NONBLOCK) || fcntl(wake[1], F_SETFL, O_NONBLOCK)) {
        return 1;
    }
    fcntl(wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(wake[1], F_SETFD, FD_CLOEXEC);
    session_lock(true);
    if (!net_start(where)) {
        return 1;
    }
    session_lock(false);
    for (;;) {
        struct pollfd p[MOST + 2] = { { wake[0], POLLIN, 0 }, { input, POLLIN, 0 } };
        int next, files;

        session_lock(true);
        next = sooner(net_poll(), sooner(accessory_poll(), session_poll()));
        next = more ? sooner(next, more()) : next;
        files = net_files(p + 2, MOST);
        session_lock(false);
        if (poll(p, files + 2, next) < 0) {
            if (errno != EINTR) {
                return 1;
            }
            continue;
        }
        session_lock(true);
        if (p[0].revents) {
            while (read(wake[0], b, 1000) > 0) {
            }
        }
        if (p[1].revents) {                         /* one line at a time: a line is one write of the test */
            int n = read(input, b, 1000);
            if (n <= 0) {
                input = -1;
            } else {
                b[n] = 0;
                for (char *at = strtok((char *)b, "\n"); at; at = strtok(NULL, "\n")) {
                    line(at);
                }
            }
        }
        net_take(p + 2, files);
        session_lock(false);
    }
}
