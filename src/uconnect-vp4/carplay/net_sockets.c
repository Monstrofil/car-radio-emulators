/*
 * The phone without a cable, for tests on a PC: its USB pipe is a UNIX socket, its network is 127.0.0.1.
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

/* ---- for the loop ---- */

static void phone_came(Conn *c, void *user) { accessory_run(c); }

bool net_start(const char *where)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    Host *h;

    strncpy(a.sun_path, where ? where : "phone", sizeof(a.sun_path) - 1);
    unlink(a.sun_path);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) || listen(s, 1) || !(h = (Host *)add(s))) {
        perror(a.sun_path);
        return false;
    }
    h->listens = true;
    h->accepted = phone_came;
    return true;
}

int net_poll(void) { return -1; }

int net_files(struct pollfd *p, int most)
{
    for (int i = 0; i < MOST; i++) {
        if (hosts[i] && hosts[i]->dead) {
            close(hosts[i]->fd);
            free(hosts[i]);
            hosts[i] = NULL;
        }
        p[i].fd = hosts[i] && !hosts[i]->c.paused ? hosts[i]->fd : -1;
        p[i].events = POLLIN;
    }
    return MOST;
}

void net_take(const struct pollfd *p, int count)
{
    static uint8_t b[65536];
    Host *h;

    for (int i = 0; i < count; i++) {
        if (!(h = hosts[i]) || h->dead || h->fd != p[i].fd || !p[i].revents) {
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
}

/* There is no cable here that could be given back */
void role_end(const char *state) { }
