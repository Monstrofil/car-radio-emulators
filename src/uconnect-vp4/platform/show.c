/*
 * What the radio's interface shows of Android Auto, for platform.hook (see control.c).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * "HOOK state STATE" says how far a phone is, for the words on the interface's page of Android Auto:
 *   found        a phone that knows the accessory mode; it is asked to change into it, or was reset and has to come back
 *   connecting   it is in this mode: version, certificates
 *   running      the phone has asked what the radio can do
 *   refused      it did not get as far as that, and is still plugged in
 *   ended        it did, but the session is over; the phone is still plugged in. With this and the last one, "start" from the
 *                interface (see control.c) begins again
 *   unplugged
 * "HOOK leave": the phone asks for the radio's own interface.
 */
#include <pthread.h>
#include <string.h>
#include "platform.h"

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    const char *state, *told;
    bool leave;
} w = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

/* The hook takes a while. States that are over by then are left out */
static void *tell(void *unused)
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

bool show_init(void)
{
    pthread_t thread;

    w.state = "none";                               /* also after a receiver that ended in the middle of a session */
    return !platform.hook || !pthread_create(&thread, NULL, tell, NULL);
}

void show_state(const char *state)
{
    pthread_mutex_lock(&w.lock);
    if (strcmp(state, w.state)) {
        say("the phone: %s", state);
        w.state = state;
        pthread_cond_signal(&w.news);
    }
    pthread_mutex_unlock(&w.lock);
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
