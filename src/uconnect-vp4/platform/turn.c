/*
 * One phone at a time. The two receivers are programs of their own; each writes its number into a file of its own in platform.turns
 * while it has a phone, and before it asks one. The other one waits then: its phone stays what it is for the rest of the radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * No program touches the other's file. If both write at the same time both see it: the one for "apple" steps back at once, the other
 * one waits for that. What a receiver that is no more has left behind does not count, and goes when it starts again.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "platform.h"

enum { STEP_US = 20000, STEPS = 10 };

static void path(char *to, int room, bool ours)
{
    bool apple = !strcmp(platform.phone, "apple") == ours;

    snprintf(to, room, "%s/phone-turn-%s", platform.turns, apple ? "apple" : "android");
}

static bool others(void)
{
    char name[100];
    long pid = 0;
    FILE *f;
    int n;

    path(name, sizeof(name), false);
    if (!(f = fopen(name, "r"))) {
        return false;
    }
    n = fscanf(f, "%ld", &pid);
    fclose(f);
    return n != 1 || pid <= 1 || !kill(pid, 0) || errno == EPERM;       /* no number yet: it is just being written */
}

bool turn_take(void)
{
    char name[100];
    int steps = !strcmp(platform.phone, "apple") ? 0 : STEPS;
    FILE *f;

    if (!platform.turns) {
        return true;                                /* there is no other one */
    }
    path(name, sizeof(name), true);
    if (!(f = fopen(name, "w"))) {
        say("%s: %s", name, strerror(errno));
        return true;
    }
    fprintf(f, "%ld\n", (long)getpid());
    fclose(f);
    for (int i = 0; others(); i++) {
        if (i == steps) {
            unlink(name);
            return false;
        }
        usleep(STEP_US);
    }
    return true;
}

void turn_leave(void)
{
    char name[100];

    if (platform.turns) {
        path(name, sizeof(name), true);
        unlink(name);
    }
}
