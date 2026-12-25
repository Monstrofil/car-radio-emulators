/*
 * The radio's own services and Android Auto know of each other through one program, config.hook.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * "HOOK sound on|off" has the radio play our sound or its own again. "HOOK listen" runs all the time and writes what the
 * radio has to say, a line each:
 *   screen free     Android Auto may be seen: its page is open and nothing of the radio is above it
 *   screen taken    the radio needs the screen, e.g. for the reversing camera
 *   source          the user chose another source of sound
 *   key N           a button, by Android's key codes, was pressed
 *   page yes|no     the user has opened Android Auto's page in the radio's interface, or another one
 *   bar yes|no      yes: the radio shows something in its bar at the top, like the volume
 *   driving yes|no  no: the car stands in P. Without the listener it counts as driving
 *   night yes|no
 * More of the hook: see show.c.
 * The window of Android Auto would cover the camera. So it is seen only while the listener lives and has said that the
 * screen is free: without the listener, no picture. The two lines about the screen are obeyed at once, all others in a
 * thread of their own, since they may have to wait for the phone: up to 10 s, if it hangs.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "aa.h"

extern char **environ;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    bool wanted, told;              /* does the radio play our sound? */
    bool granting;                  /* the phone waits for it */
    volatile pid_t listener;
    int lines[2];                   /* a pipe with what else the listener says */
} c = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

/* @out: where its output goes, or -1 */
static pid_t start(const char *what, const char *how, int out)
{
    char *args[] = { (char *)config.hook, (char *)what, (char *)how, NULL };
    posix_spawn_file_actions_t files;
    posix_spawnattr_t how_to;
    sigset_t defaults;
    pid_t pid;
    int e;

    /* Not ignored as in here: it ends a listener that writes to a receiver which is no more */
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_init(&how_to);
    posix_spawnattr_setsigdefault(&how_to, &defaults);
    posix_spawnattr_setflags(&how_to, POSIX_SPAWN_SETSIGDEF);
    posix_spawn_file_actions_init(&files);
    if (out >= 0) {
        posix_spawn_file_actions_adddup2(&files, out, STDOUT_FILENO);
    }
    e = posix_spawn(&pid, config.hook, &files, &how_to, args, environ);
    posix_spawnattr_destroy(&how_to);
    posix_spawn_file_actions_destroy(&files);
    if (e) {
        say("%s: %s", config.hook, strerror(e));
        return -1;
    }
    return pid;
}

void control_run(const char *what, const char *how)
{
    pid_t pid = start(what, how, -1);

    while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
}

static void *tell_radio(void *unused)
{
    for (;;) {
        bool on, grant;

        pthread_mutex_lock(&c.lock);
        while (c.wanted == c.told && !c.granting) {
            pthread_cond_wait(&c.news, &c.lock);
        }
        if (c.wanted != c.told) {
            on = c.told = c.wanted;
            pthread_mutex_unlock(&c.lock);
            control_run("sound", on ? "on" : "off");
            pthread_mutex_lock(&c.lock);
        }
        grant = c.granting && c.wanted && c.told;
        if (c.wanted == c.told) {
            c.granting = false;
        }
        pthread_mutex_unlock(&c.lock);
        if (grant) {
            session_sound_ready();
        }
    }
    return NULL;
}

void control_sound(bool on)
{
    if (!config.hook) {
        if (on) {
            session_sound_ready();
        }
        return;
    }
    pthread_mutex_lock(&c.lock);
    c.wanted = c.granting = on;
    pthread_cond_signal(&c.news);
    pthread_mutex_unlock(&c.lock);
}

static void heard(char *line)
{
    int key;

    line[strcspn(line, "\r\n")] = 0;
    if (config.verbose) {
        say("the radio: %s", line);
    }
    if (!strcmp(line, "screen free")) {
        video_allow(true);
    } else if (!strcmp(line, "screen taken")) {
        video_allow(false);
    } else if (!strcmp(line, "source")) {
        session_sound_lost();
    } else if (!strcmp(line, "page yes") || !strcmp(line, "page no")) {
        session_page(line[5] == 'y');
    } else if (!strcmp(line, "bar yes") || !strcmp(line, "bar no")) {
        video_bar(line[4] == 'y');
    } else if (!strcmp(line, "driving yes") || !strcmp(line, "driving no")) {
        session_driving(line[8] == 'y');
    } else if (!strcmp(line, "night yes") || !strcmp(line, "night no")) {
        session_night(line[6] == 'y');
    } else if (sscanf(line, "key %d", &key) == 1) {
        session_press(key);
    } else {
        say("%s listen: \"%s\" is not known", config.hook, line);
    }
}

static void *obey(void *unused)
{
    FILE *f = fdopen(c.lines[0], "r");
    char line[80];

    while (f && fgets(line, sizeof(line), f)) {
        heard(line);
    }
    return NULL;
}

/* Never waits. A pipe takes 4 KB and more, so what is lost comes after hundreds of lines that nobody could obey */
static void later(const char *line)
{
    if (!strncmp(line, "screen ", 7)) {
        heard((char *)line);
    } else if (write(c.lines[1], line, strlen(line)) < 0) {
        say("too late for: %s", line);
    }
}

static void *listen_radio(void *unused)
{
    for (;;) {
        int ends[2];
        pid_t pid;
        FILE *f;
        char line[80];

        if (!pipe(ends)) {
            fcntl(ends[0], F_SETFD, FD_CLOEXEC);
            pid = c.listener = start("listen", NULL, ends[1]);
            close(ends[1]);
            f = fdopen(ends[0], "r");
            while (f && pid > 0 && fgets(line, sizeof(line), f)) {
                later(line);
            }
            video_allow(false);
            later("driving yes\n");
            f ? fclose(f) : close(ends[0]);
            c.listener = 0;
            if (pid > 0) {
                waitpid(pid, NULL, 0);
            }
        }
        say("%s listen has ended: no picture until it runs again", config.hook);
        sleep(2);
    }
    return NULL;
}

bool control_init(void)
{
    pthread_t thread;

    if (!config.hook) {
        video_allow(true);
        session_page(true);
        return true;
    }
    session_driving(true);                          /* until the radio says that it is not so */
    if (pipe(c.lines)) {
        say("no pipe: %s", strerror(errno));
        return false;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(c.lines[i], F_SETFD, FD_CLOEXEC);
    }
    fcntl(c.lines[1], F_SETFL, O_NONBLOCK);
    return !pthread_create(&thread, NULL, tell_radio, NULL) && !pthread_create(&thread, NULL, obey, NULL) &&
        !pthread_create(&thread, NULL, listen_radio, NULL);
}

void control_end(void)
{
    if (c.listener > 0) {
        kill(c.listener, SIGTERM);
    }
}
