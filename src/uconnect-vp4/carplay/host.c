/*
 * The receiver on a PC, for tests: the phone's USB pipes are a UNIX socket, its network is 127.0.0.1, picture and sound go
 * to files in the current directory, and lines on the standard input play the user and the radio.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "cp.h"

enum { MOST = 32 };
typedef struct Host {
    Conn c;                                         /* first: a Conn is its Host */
    int fd;
    bool listens, udp, dead;
    void (*accepted)(Conn *, void *);
    void *user;
} Host;
static Host *hosts[MOST];
static int wake[2] = { -1, -1 };

/* ---- network ---- */

static Conn *add(int fd)
{
    struct timeval second = { 1, 0 };
    int room = 65536;

    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &second, sizeof(second));   /* a phone that does not read stops nobody */
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
    for (int i = 0; fd >= 0 && i < MOST; i++) {
        if (!hosts[i]) {
            hosts[i] = calloc(1, sizeof(Host));
            hosts[i]->fd = fd;
            return &hosts[i]->c;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    return NULL;
}

bool conn_send(Conn *c, const void *data, int size)
{
    const char *at = data;

    for (int n; size > 0; at += n, size -= n) {
        if ((n = send(((Host *)c)->fd, at, size, 0)) <= 0) {
            return false;
        }
    }
    return true;
}

static struct sockaddr_in here(int port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

bool conn_send_to(Conn *c, int port, const void *data, int size)
{
    struct sockaddr_in a = here(port);
    return sendto(((Host *)c)->fd, data, size, 0, (struct sockaddr *)&a, sizeof(a)) == size;
}

void conn_close(Conn *c) { ((Host *)c)->dead = true; }     /* freed by the loop: its data() may be at work */

static Conn *open_port(int kind, int *port)
{
    int fd = socket(AF_INET, kind, 0);
    struct sockaddr_in a = here(*port);
    socklen_t size = sizeof(a);

    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || (kind == SOCK_STREAM && listen(fd, 4)) ||
        getsockname(fd, (struct sockaddr *)&a, &size)) {
        say("port: %s", strerror(errno));
        if (fd >= 0) {
            close(fd);
        }
        return NULL;
    }
    *port = ntohs(a.sin_port);
    return add(fd);
}

Conn *net_listen(int *port, void (*accepted)(Conn *, void *), void *user)
{
    Host *h = (Host *)open_port(SOCK_STREAM, port);

    if (!h) {
        return NULL;
    }
    h->listens = true;
    h->accepted = accepted;
    h->user = user;
    return &h->c;
}

Conn *net_udp(int *port)
{
    Host *h = (Host *)open_port(SOCK_DGRAM, port);

    if (!h) {
        return NULL;
    }
    h->udp = true;
    return &h->c;
}

/* The stand-in has no Bonjour: it reads the file */
void net_announce(int port)
{
    FILE *f = port ? fopen("port.new", "w") : NULL;

    if (f) {
        fprintf(f, "%d\n", port);
        fclose(f);
        rename("port.new", "port");
    } else {
        unlink("port");
    }
}

void net_wake(void)
{
    if (wake[1] >= 0 && write(wake[1], "", 1) < 0) {
        return;
    }
}

/* ---- the loop ---- */

static void line(char *text)
{
    static int16_t ramp[800];
    char what[20], why[60] = "test";
    int a, b, c;

    if (sscanf(text, "touch %d %d %d", &a, &b, &c) == 3) {
        session_touch(a, b, c);
    } else if (sscanf(text, "key %d %d", &a, &b) == 2) {
        session_key(a, b);
    } else if (sscanf(text, "transfer %19s %d %59s", what, &a, why) >= 2) {
        session_transfer(!strcmp(what, "screen"), a, why);
    } else if (!strncmp(text, "show", 4)) {
        session_show();
    } else if (!strncmp(text, "key-frame", 9)) {
        session_key_frame();
    } else if (!strncmp(text, "say", 3)) {
        for (int i = 0; i < 800; i++) {
            ramp[i] = i * 37;
        }
        session_mic(ramp, 800);
    } else {
        say("not known: %s", text);
    }
}

static void phone_came(Conn *c, void *user)
{
    accessory_run(c);
}

static int sooner(int a, int b) { return a < 0 ? b : b < 0 || a < b ? a : b; }

int platform_loop(const char *where)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0), input = 0;
    Host *h;
    static uint8_t b[65536];

    strncpy(a.sun_path, where ? where : "phone", sizeof(a.sun_path) - 1);
    unlink(a.sun_path);
    if (pipe(wake) || bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1) || !(h = (Host *)add(s))) {
        perror(a.sun_path);
        return 1;
    }
    h->listens = true;
    h->accepted = phone_came;
    for (;;) {
        struct pollfd p[MOST + 2] = { { wake[0], POLLIN, 0 }, { input, POLLIN, 0 } };
        int next;

        session_lock(true);
        next = sooner(accessory_poll(), session_poll());
        for (int i = 0; i < MOST; i++) {
            if (hosts[i] && hosts[i]->dead) {
                close(hosts[i]->fd);
                free(hosts[i]);
                hosts[i] = NULL;
            }
            p[i + 2].fd = hosts[i] && !hosts[i]->c.paused ? hosts[i]->fd : -1;
            p[i + 2].events = POLLIN;
        }
        session_lock(false);
        if (poll(p, MOST + 2, next) < 0 && errno != EINTR) {
            return 1;
        }
        session_lock(true);
        if (p[0].revents) {
            int n = read(wake[0], b, 100);
            (void)n;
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
        for (int i = 0; i < MOST; i++) {
            if (!(h = hosts[i]) || h->dead || h->fd != p[i + 2].fd || !p[i + 2].revents) {
                continue;
            }
            if (h->listens) {
                int fd = accept(h->fd, NULL, NULL);
                Conn *c = add(fd);
                if (c) {
                    h->accepted(c, h->user);
                }
                continue;
            }
            int n = recv(h->fd, b, sizeof(b), 0);
            if (n > 0 || (n == 0 && h->udp)) {
                h->c.data(&h->c, b, n);
            } else if (!h->udp) {
                h->dead = true;
                h->c.closed(&h->c);
            }
        }
        session_lock(false);
    }
}

/* ---- picture, sound and radio ---- */

static FILE *video, *sound[CH_COUNT];

bool video_init(void) { return (video = fopen("video.h264", "wb")) != NULL; }
void video_size(int w, int h) { say("video of %dx%d", w, h); }

void video_data(const uint8_t *data, int size)
{
    fwrite(data, 1, size, video);
    fflush(video);
    session_ack(CH_VIDEO);
}

void video_show(bool on) { say("video %s", on ? "shown" : "hidden"); }
void video_end(void) { fflush(video); }

void sound_start(int ch)
{
    char name[] = "sound0.raw";

    name[5] += ch;
    if (!sound[ch]) {
        sound[ch] = fopen(name, "wb");
    }
}

void sound_data(int ch, const uint8_t *data, int size)
{
    if (sound[ch]) {
        fwrite(data, 1, size, sound[ch]);
        fflush(sound[ch]);
    }
}

void sound_stop(int ch) { say("sound %d ends", ch); }
void mic_open(bool on) { say("microphone %s, %d Hz", on ? "on" : "off", sound_rate(CH_MIC)); }
void control_sound(bool on) { say("sound is %s", on ? "the phone's" : "the radio's"); }
