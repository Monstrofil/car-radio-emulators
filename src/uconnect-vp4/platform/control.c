/*
 * The radio's own services and the phone know of each other through one program, platform.hook.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * "HOOK free BUS:DEVICE" ends the radio's own driver for the files of the phone there, which has waited for its turn.
 * "HOOK sound off|on|alone|beside" has the radio play its own source, our sound as its source, or our sound for a short
 * while, without its source or besides it. An exit status other than 0: it does not. "HOOK listen" runs all the time and
 * writes what the radio has to say, a line each:
 *   screen free     the phone's picture may be seen: its page is open and nothing of the radio is above it
 *   screen taken    the radio needs the screen, e.g. for the reversing camera
 *   camera yes|no   is that a camera of the car?
 *   source          the user chose another source of sound
 *   ours            the source of sound is ours now. A listener says one of the two at its beginning too
 *   busy yes|no     a call or the speech of the radio's own goes before all other sound
 *   key N           a button, by Android's key codes, was pressed
 *   page yes|no     the user has opened the phone's page in the radio's interface, or another one
 *   bar yes|no      yes: the radio shows something in its bar at the top, like the volume
 *   phone, phone accept, phone end      the buttons for calls: some cars have one, some two
 *   handsfree none|here|linked          the radio's Bluetooth runs; a phone's calls go over it
 *   end, start      the user wants the session to end, or to begin again without the phone being plugged in anew
 *   power yes|no    is the radio on? Off ends the session, on begins one
 *   driving yes|no  no: the car stands in P. Without the listener it counts as driving
 *   night yes|no
 *   guidance        the radio's own navigation begins to guide
 *   again           tell the car all once more
 *   alive           once a second at least, from its first time on. A listener that says nothing for LISTEN_MS hangs, and
 *                   is replaced: it could not say that the radio needs the screen
 * "HOOK car" runs all the time too. It reads lines, does what they say and answers each with "done":
 *   focus phone|radio|nobody                            who shows the way. phone: the radio's own navigation has to stop
 *   guide on|off|rerouting                              does the phone show a way? If not, the next three are empty
 *   turn KIND SIDE ANGLE EXIT ROAD                      the next turn. KIND: depart, name, keep, slight, turn, sharp, uturn,
 *                   onramp, offramp, fork, merge, roundabout, straight, ferry, destination, unknown, or empty. SIDE: left,
 *                   right, of a roundabout cw or ccw, or empty. ANGLE and EXIT of a roundabout; 0: not known
 *   distance THOUSANDTHS UNIT SECONDS                   to it, as it is to be shown. UNIT: m, km, ft, yd, mi, or empty
 *   goal THOUSANDTHS UNIT SECONDS ARRIVAL ADDRESS ROAD  the end of the way; ROAD is the one the car is on
 *   call none|incoming|active|hold NAME NUMBER TYPE SECONDS WHERE   WHERE radio: over the radio's Bluetooth, which shows and
 *                   plays it by itself; phone: the call is heard at the phone only
 *   voice yes|no    the phone's assistant listens or speaks
 *   battery PERCENT of the phone
 *   title TITLE ARTIST ALBUM APP PLAYLIST SECONDS       what plays; all empty: nothing
 *   play playing|paused|stopped|lent SECONDS            and how far it is. lent: a call or the assistant of an iPhone has the
 *                   sound for a while
 * What it is told for the page itself: see show.c.
 * Words are parted by tabs; the texts are UTF-8 without tabs and other control characters. If lines come faster than the hook takes them, only
 * the latest of each kind is told; a hook that starts anew is told all of them.
 *
 * The reversing camera lies above our window, the radio's own pages and other video below it. So it is seen
 * only while the listener lives and has said that the screen is free: without the listener, no picture. Its first line may
 * take START_MS, before that there is no picture either.
 * And the thread that reads the listener does nothing that waits: with a phone that takes nothing, each message to it takes
 * seconds. All but the screen goes to another thread.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "platform.h"

extern char **environ;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    Sound wanted, told;             /* what does the radio play? */
    int again;                      /* so often it did not take its own source back, and has to be told once more */
    bool granting;                  /* the phone waits for it */
    bool doing;                     /* the radio is on its way there */
    volatile pid_t listener, car;
} c = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

enum { TRIES = 3, TAIL_MS = 300, LISTEN_MS = 6000, START_MS = 20000, SOUND_MS = 20000 };
enum { LINE = 1024, CAR_MS = 8000 };              /* how long the hook may take for a line */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    char line[TELL_COUNT][LINE];                    /* empty: never told */
    bool changed[TELL_COUNT], busy;
} car = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER };

/* What the listener said and nobody has done yet, the oldest first */
typedef struct Line { struct Line *next; char text[80]; } Line;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t news;
    Line *first, **last;
} todo = { .lock = PTHREAD_MUTEX_INITIALIZER, .news = PTHREAD_COND_INITIALIZER, .last = &todo.first };

/* @in, @out: if not NULL, our ends of pipes to its input and from its output */
static pid_t start(const char *what, const char *how, int *in, int *out)
{
    /* another thread's program must not get these pipes too, or they would not end with this one */
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    char *args[] = { (char *)platform.hook, (char *)what, (char *)how, NULL };
    posix_spawn_file_actions_t files;
    posix_spawnattr_t how_to;
    sigset_t defaults;
    pid_t pid;
    int to[2] = { -1, -1 }, from[2] = { -1, -1 }, e;

    /* Not ignored as in here: it ends a listener that writes to a receiver which is no more */
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_init(&how_to);
    posix_spawnattr_setsigdefault(&how_to, &defaults);
    posix_spawnattr_setflags(&how_to, POSIX_SPAWN_SETSIGDEF);
    posix_spawn_file_actions_init(&files);
    pthread_mutex_lock(&one);
    e = (in && pipe(to)) || (out && pipe(from)) ? errno : 0;
    for (int i = 0; i < 2; i++) {
        fcntl(to[i], F_SETFD, FD_CLOEXEC);
        fcntl(from[i], F_SETFD, FD_CLOEXEC);
    }
    if (in) {
        posix_spawn_file_actions_adddup2(&files, to[0], STDIN_FILENO);
    }
    if (out) {
        posix_spawn_file_actions_adddup2(&files, from[1], STDOUT_FILENO);
    }
    e = e ? e : posix_spawn(&pid, platform.hook, &files, &how_to, args, environ);
    close(to[0]);
    close(from[1]);
    pthread_mutex_unlock(&one);
    posix_spawnattr_destroy(&how_to);
    posix_spawn_file_actions_destroy(&files);
    if (e) {
        say("%s: %s", platform.hook, strerror(e));
        close(to[1]);
        close(from[0]);
        return -1;
    }
    if (in) {
        *in = to[1];
    }
    if (out) {
        *out = from[0];
    }
    return pid;
}

/* Its exit status, but no longer than SOUND_MS */
static int finish(pid_t pid)
{
    enum { STEP_MS = 10 };
    int status = 0;

    for (int ms = 0; waitpid(pid, &status, WNOHANG) != pid; ms += STEP_MS) {
        if (ms == SOUND_MS) {
            say("%s hangs", platform.hook);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        usleep(STEP_MS * 1000);
    }
    return status;
}

void control_run(const char *what, const char *how)
{
    pid_t pid = start(what, how, NULL, NULL);

    if (pid > 0) {
        finish(pid);
    }
}

static void *tell_radio(void *unused)
{
    static const char *const words[] = { "off", "on", "alone", "beside" };

    pthread_mutex_lock(&c.lock);
    for (;;) {
        Sound how = c.wanted;

        if (how != c.told || c.again) {
            bool tail = how == SOUND_OFF && c.told != SOUND_SOURCE;
            int status = 0;
            pid_t pid;

            c.told = how;
            c.doing = true;
            pthread_mutex_unlock(&c.lock);
            if (tail) {
                usleep(TAIL_MS * 1000);             /* the end of an announcement is still on its way to the speakers */
            }
            pid = start("sound", words[how], NULL, NULL);
            status = pid > 0 ? finish(pid) : 1;
            if (how == SOUND_SOURCE && status) {
                session_sound_lost();               /* the user was faster */
            } else if (how == SOUND_OFF && status) {
                sleep(1);                           /* our input of the mixer may still silence the radio */
            }
            pthread_mutex_lock(&c.lock);
            c.again = how != SOUND_SOURCE && how == c.wanted && status && c.again + 1 < TRIES ? c.again + 1 : 0;
            c.doing = false;
        } else if (c.granting) {
            c.granting = false;
            pthread_mutex_unlock(&c.lock);
            session_sound_ready();
            pthread_mutex_lock(&c.lock);
        } else {
            pthread_cond_wait(&c.news, &c.lock);
        }
    }
    return NULL;
}

bool control_sound(Sound how)
{
    if (!platform.hook) {
        return how != SOUND_OFF;
    }
    pthread_mutex_lock(&c.lock);
    c.wanted = how;
    c.granting = how != SOUND_OFF;
    pthread_cond_signal(&c.news);
    pthread_mutex_unlock(&c.lock);
    return false;
}

static bool radio_plays(Sound how)
{
    bool so;

    pthread_mutex_lock(&c.lock);
    so = !c.doing && (c.told == SOUND_SOURCE) == (how == SOUND_SOURCE);
    pthread_mutex_unlock(&c.lock);
    return so;
}

static void tell_again(void)
{
    pthread_mutex_lock(&car.lock);
    for (int i = 0; i < TELL_COUNT; i++) {
        car.changed[i] = car.line[i][0];
    }
    pthread_cond_signal(&car.news);
    pthread_mutex_unlock(&car.lock);
}

static void heard(char *line)
{
    int key;

    line[strcspn(line, "\r\n")] = 0;
    if (platform.verbose) {
        say("the radio: %s", line);
    }
    if (!strcmp(line, "screen free")) {
        video_allow(true);
    } else if (!strcmp(line, "screen taken")) {
        video_allow(false);
    } else if (!strcmp(line, "camera yes") || !strcmp(line, "camera no")) {
        session_camera(line[7] == 'y');
    } else if (!strcmp(line, "source")) {
        /* A source that we took or left ourselves is no news */
        if (radio_plays(SOUND_SOURCE)) {
            session_sound_lost();
        }
    } else if (!strcmp(line, "ours")) {
        if (radio_plays(SOUND_OFF)) {
            session_sound_chosen();
        }
    } else if (!strcmp(line, "busy yes") || !strcmp(line, "busy no")) {
        session_sound_pause(PAUSE_RADIO, line[5] == 'y');
    } else if (!strcmp(line, "guidance")) {
        session_guidance();
    } else if (!strcmp(line, "again")) {
        tell_again();
    } else if (!strcmp(line, "end")) {
        session_end();
    } else if (!strcmp(line, "start")) {
        session_again();
    } else if (!strcmp(line, "power yes") || !strcmp(line, "power no")) {
        session_power(line[6] == 'y');
    } else if (!strcmp(line, "page yes") || !strcmp(line, "page no")) {
        session_page(line[5] == 'y');
    } else if (!strcmp(line, "bar yes") || !strcmp(line, "bar no")) {
        video_bar(line[4] == 'y');
    } else if (!strcmp(line, "phone")) {
        session_phone(PHONE_BUTTON);
    } else if (!strcmp(line, "phone accept")) {
        session_phone(PHONE_ACCEPT);
    } else if (!strcmp(line, "phone end")) {
        session_phone(PHONE_END);
    } else if (!strcmp(line, "handsfree none")) {
        status_handsfree(HANDSFREE_NONE);
    } else if (!strcmp(line, "handsfree here")) {
        status_handsfree(HANDSFREE_HERE);
    } else if (!strcmp(line, "handsfree linked")) {
        status_handsfree(HANDSFREE_LINKED);
    } else if (!strcmp(line, "driving yes") || !strcmp(line, "driving no")) {
        session_driving(line[8] == 'y');
    } else if (!strcmp(line, "night yes") || !strcmp(line, "night no")) {
        session_night(line[6] == 'y');
    } else if (sscanf(line, "key %d", &key) == 1) {
        session_press(key);
    } else {
        say("%s: \"%s\" is not known", platform.hook, line);
    }
}

static void *obey(void *unused)
{
    for (;;) {
        Line *l;

        pthread_mutex_lock(&todo.lock);
        while (!(l = todo.first)) {
            pthread_cond_wait(&todo.news, &todo.lock);
        }
        if (!(todo.first = l->next)) {
            todo.last = &todo.first;
        }
        pthread_mutex_unlock(&todo.lock);
        heard(l->text);
        free(l);
    }
    return NULL;
}

static void obey_later(const char *text)
{
    Line *l = malloc(sizeof(*l));

    if (!l) {
        return;
    }
    l->next = NULL;
    snprintf(l->text, sizeof(l->text), "%s", text);
    pthread_mutex_lock(&todo.lock);
    *todo.last = l;
    todo.last = &l->next;
    pthread_cond_signal(&todo.news);
    pthread_mutex_unlock(&todo.lock);
}

/* A line of @from, each part of it within @ms. False: its program has ended, or hangs */
static bool get_line(int from, char *line, int room, int ms)
{
    struct pollfd p = { .fd = from, .events = POLLIN };

    for (int n = 0; n < room - 1; n++) {
        int e;

        while ((e = poll(&p, 1, ms)) < 0 && errno == EINTR) {
        }
        if (e != 1 || read(from, line + n, 1) != 1) {
            return false;
        }
        if (line[n] == '\n') {
            line[n] = 0;
            return true;
        }
    }
    return false;
}

static void *listen_radio(void *unused)
{
    for (;;) {
        int from;
        pid_t pid = c.listener = start("listen", NULL, NULL, &from);

        if (pid > 0) {
            char line[80];
            bool alive = false;

            while (get_line(from, line, sizeof(line), alive ? LISTEN_MS : START_MS)) {
                if (!strcmp(line, "alive")) {
                    alive = true;
                } else if (!strncmp(line, "screen ", 7)) {
                    heard(line);
                } else {
                    obey_later(line);
                }
            }
            video_allow(false);
            obey_later("driving yes");
            obey_later("busy no");
            obey_later("camera no");
            close(from);
            c.listener = 0;
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
        say("%s listen has ended or hangs: no picture until it runs again", platform.hook);
        sleep(2);
    }
    return NULL;
}

void control_tell(int kind, const char *format, ...)
{
    char line[LINE];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    pthread_mutex_lock(&car.lock);
    if (strcmp(car.line[kind], line)) {
        if (platform.verbose) {
            say("to the car: %s", line);
        }
        strcpy(car.line[kind], line);
        car.changed[kind] = true;
        pthread_cond_signal(&car.news);
    }
    pthread_mutex_unlock(&car.lock);
}

static void *tell_car(void *unused)
{
    for (;;) {
        int to, from;
        pid_t pid = c.car = start("car", NULL, &to, &from);
        char line[LINE + 1];
        bool alive = pid > 0;

        tell_again();
        pthread_mutex_lock(&car.lock);
        while (alive) {
            int kind = 0, size;

            while (kind < TELL_COUNT && !car.changed[kind]) {
                kind++;
            }
            if (kind == TELL_COUNT) {
                pthread_cond_wait(&car.news, &car.lock);
                continue;
            }
            car.changed[kind] = false;
            car.busy = true;
            size = sprintf(line, "%s\n", car.line[kind]);
            pthread_mutex_unlock(&car.lock);
            alive = write(to, line, size) == size;
            while (alive && (alive = get_line(from, line, sizeof(line), CAR_MS)) && strcmp(line, "done")) {
                heard(line);
            }
            pthread_mutex_lock(&car.lock);
            car.busy = false;
        }
        pthread_mutex_unlock(&car.lock);
        if (pid > 0) {
            say("%s car has ended or hangs: it is started again", platform.hook);
            close(to);
            close(from);
            c.car = 0;
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
        }
        sleep(2);
    }
    return NULL;
}

bool control_init(void)
{
    pthread_t thread;

    if (!platform.hook) {
        video_allow(true);
        session_page(true);
        return true;
    }
    session_driving(true);                          /* until the radio says that it is not so */
    return !pthread_create(&thread, NULL, tell_radio, NULL) && !pthread_create(&thread, NULL, obey, NULL) &&
        !pthread_create(&thread, NULL, listen_radio, NULL) && !pthread_create(&thread, NULL, tell_car, NULL);
}

void control_end(void)
{
    /* at last the radio gets its own sound back, and the car hears that nothing plays any more */
    for (int i = 0; platform.hook && i < 40; i++) {
        bool done;

        pthread_mutex_lock(&c.lock);
        done = c.told == c.wanted && !c.doing;
        pthread_mutex_unlock(&c.lock);
        pthread_mutex_lock(&car.lock);
        for (int kind = 0; kind < TELL_COUNT; kind++) {
            done = done && !(car.changed[kind] && c.car > 0) && !car.busy;
        }
        pthread_mutex_unlock(&car.lock);
        if (done) {
            break;
        }
        usleep(50000);
    }
    if (c.listener > 0) {
        kill(c.listener, SIGTERM);
    }
    if (c.car > 0) {
        kill(c.car, SIGTERM);
    }
}
