/*
 * What the radio's interface shows of a phone, for platform.hook (see control.c).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * "HOOK state STATE" says how far a phone is, for the words on the interface's page for phones:
 *   found        a phone that can do it; it is asked to change over to it, or was reset and has to come back
 *   connecting   it has changed over: version, certificates
 *   running      there is a session
 *   refused      it did not get as far as that, and is still plugged in
 *   ended        it did, but the session is over; the phone is still plugged in. With this and the last one, "start" from the
 *                interface (see control.c) begins again
 *   unplugged
 *   socket       an iPhone that can do it, but in a socket where it cannot change over: it stays an ordinary device
 *   nochip       the radio's authentication chip does not answer: no session with an iPhone
 * "HOOK leave": the phone asks for the radio's own interface.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "platform.h"

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    const char *state, *told;
    bool leave;
} w = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

/* The hook takes a while. States that are over by then are left out */
static void *tell_interface(void *unused)
{
    pthread_mutex_lock(&w.lock);
    for (;;) {
        const char *state = w.state;
        bool leave = w.leave;

        if (state == w.told && !leave) {
            pthread_cond_wait(&w.news, &w.lock);
            continue;
        }
        w.leave = false;
        pthread_mutex_unlock(&w.lock);
        if (leave) {
            control_run("leave", NULL);
        }
        if (state != w.told) {                      /* only this thread changes it */
            control_run("state", state);
        }
        pthread_mutex_lock(&w.lock);
        w.told = state;
    }
    return NULL;
}

/* Is a phone being asked, or in a session? */
static bool busy(const char *state) { return !strcmp(state, "found") || !strcmp(state, "connecting") || !strcmp(state, "running"); }

bool show_init(void)
{
    pthread_t thread;

    setenv("PHONE", platform.phone, 1);             /* for the hook, before anything runs it */
    w.state = "none";                               /* also after a receiver that ended in the middle of a session */
    turn_leave();
    return !platform.hook || !pthread_create(&thread, NULL, tell_interface, NULL);
}

void show_state(const char *state)
{
    pthread_mutex_lock(&w.lock);
    if (strcmp(state, w.state)) {
        say("the phone: %s", state);
        w.state = state;
        pthread_cond_signal(&w.news);
        if (!busy(state)) {
            turn_leave();
        }
    }
    pthread_mutex_unlock(&w.lock);
}

void show_end(void)
{
    bool told = !platform.hook;

    for (int i = 0; !told && i < 200; i++) {        /* at the radio's start the hook is slow */
        usleep(50000);
        pthread_mutex_lock(&w.lock);
        told = w.told == w.state;
        pthread_mutex_unlock(&w.lock);
    }
}

bool show_runs(void)
{
    bool runs;

    pthread_mutex_lock(&w.lock);
    runs = !strcmp(w.state, "running");
    pthread_mutex_unlock(&w.lock);
    return runs;
}

void show_leave(void)
{
    pthread_mutex_lock(&w.lock);
    w.leave = true;
    pthread_cond_signal(&w.news);
    pthread_mutex_unlock(&w.lock);
}
