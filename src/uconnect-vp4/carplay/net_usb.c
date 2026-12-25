/*
 * The phone behind the cable as connections: the pipe for iAP2, and TCP and UDP out of the network card, by lwIP inside of this
 * program. The radio's own network has no IPv6 and is not touched; the phone reaches nothing but what is opened here.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * lwIP and the driver only fill queues here. The owners of connections are called from net_poll() alone, so they may
 * close and open whatever they want. All of it runs under session_lock(), whichever thread it is.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "usb.h"
#include "lwip/ethip6.h"
#include "lwip/init.h"
#include "lwip/mld6.h"
#include "lwip/nd6.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "netif/ethernet.h"

enum { MOST = 32, UDP_QUEUE = 256, OUT_MAX = 256 << 10, STUCK_MS = 1000, CONTROL_PORT = 7000, MDNS_PORT = 5353 };
enum { INVITE_MS = 20000, INVITES = 5 };            /* a car asked a real iPhone again after 18 to 20 s ([10] in CARPLAY.md) */

typedef struct Piece { struct pbuf *p; struct Piece *next; } Piece;
typedef struct Net {
    Conn c;                                         /* first: a Conn is its Net */
    enum { PIPE, LISTENS, TCP, UDP } kind;
    struct tcp_pcb *tcp;
    struct udp_pcb *udp;
    Piece *first, **last; int count;                /* what came and nobody took yet */
    uint8_t *out; int have, room; int64_t moved;    /* what lwIP does not take yet; when it last took something */
    bool fresh;                                     /* its owner does not know it yet */
    bool ended, broken;                             /* by the phone; at once */
    bool dead;                                      /* closed by its owner: freed by net_poll() */
    void (*accepted)(Conn *, void *);
    void *user;
} Net;
static Net *nets[MOST];
static Net *cable;                                  /* iAP2 */
static struct netif card;
static struct udp_pcb *names;                       /* Bonjour */
static bool here, talks;                            /* the network card is on; its address is ours */
static bool known; static ip_addr_t phone;          /* where the phone is, from its first connection */
static struct { ip_addr_t at; int port; int64_t due; int count; } control;     /* the phone's own service, see invite() */
static int announced;

unsigned lwip_random(void)
{
    unsigned v = 0;
    random_bytes(&v, sizeof(v));
    return v;
}

void lwip_broken(const char *what)
{
    say("lwIP: %s", what);
    abort();
}

u32_t sys_now(void) { return clock_ms(); }

/* ---- connections ---- */

static Net *add(int kind)
{
    for (int i = 0; i < MOST; i++) {
        if (!nets[i]) {
            Net *n = nets[i] = calloc(1, sizeof(*n));
            if (n) {
                n->kind = kind;
                n->last = &n->first;
            }
            return n;
        }
    }
    return NULL;
}

static bool keep(Net *n, struct pbuf *p)
{
    Piece *q = malloc(sizeof(*q));

    if (!q) {
        return false;
    }
    *q = (Piece){ .p = p };
    *n->last = q;
    n->last = &q->next;
    n->count++;
    return true;
}

static struct pbuf *next(Net *n)
{
    Piece *q = n->first;
    struct pbuf *p = q->p;

    n->first = q->next;
    n->last = n->first ? n->last : &n->first;
    n->count--;
    free(q);
    return p;
}

static void detach(Net *n)                          /* lwIP forgets it */
{
    if (n->tcp) {
        tcp_arg(n->tcp, NULL);
        if (n->kind == LISTENS) {
            tcp_accept(n->tcp, NULL);
        } else {
            tcp_recv(n->tcp, NULL);
            tcp_sent(n->tcp, NULL);
            tcp_err(n->tcp, NULL);
        }
        if (tcp_close(n->tcp) != ERR_OK) {          /* no memory for a goodbye */
            tcp_abort(n->tcp);
        }
        n->tcp = NULL;
    }
    if (n->udp) {
        udp_remove(n->udp);
        n->udp = NULL;
    }
}

static void release(Net *n)
{
    cable = n == cable ? NULL : cable;
    detach(n);
    while (n->first) {
        pbuf_free(next(n));
    }
    free(n->out);
    free(n);
}

void conn_close(Conn *c)
{
    Net *n = (Net *)c;

    n->dead = true;
    detach(n);
    net_wake();
}

/* ---- out ---- */

static void push(Net *n)
{
    int done = 0;

    while (n->tcp && done < n->have) {
        int size = LWIP_MIN(n->have - done, LWIP_MIN((int)tcp_sndbuf(n->tcp), 0x4000));
        if (!size || tcp_write(n->tcp, n->out + done, size, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            break;
        }
        done += size;
        n->moved = clock_ms();
    }
    if (done) {
        memmove(n->out, n->out + done, n->have -= done);
    }
    if (n->tcp) {
        tcp_output(n->tcp);
    }
}

bool conn_send(Conn *c, const void *data, int size)
{
    Net *n = (Net *)c;

    if (n->dead || n->broken) {
        return false;
    }
    if (n->kind == PIPE) {
        return gadget_iap2(data, size);
    }
    if (!n->tcp || (n->have && clock_ms() - n->moved > STUCK_MS) || n->have + size > OUT_MAX) {
        return false;                               /* the phone does not take it, or not fast enough */
    }
    if (!n->have) {
        n->moved = clock_ms();
    }
    if (n->have + size > n->room) {
        uint8_t *more = realloc(n->out, 2 * (n->have + size));
        if (!more) {
            return false;
        }
        n->out = more;
        n->room = 2 * (n->have + size);
    }
    memcpy(n->out + n->have, data, size);
    n->have += size;
    push(n);
    return !n->broken;
}

static bool send_udp(struct udp_pcb *u, const ip_addr_t *to, int port, const void *data, int size)
{
    struct pbuf *p = talks && size > 0 && size <= 1500 - 40 - 8 ? pbuf_alloc(PBUF_TRANSPORT, size, PBUF_RAM) : NULL;
    bool ok;

    if (!p) {
        return false;
    }
    memcpy(p->payload, data, size);
    ok = udp_sendto(u, p, to, port) == ERR_OK;
    pbuf_free(p);
    return ok;
}

bool conn_send_to(Conn *c, int port, const void *data, int size)
{
    Net *n = (Net *)c;
    return n->udp && known && send_udp(n->udp, &phone, port, data, size);
}

/* ---- lwIP reports ---- */

static err_t on_sent(void *user, struct tcp_pcb *t, u16_t size)
{
    Net *n = user;

    n->moved = clock_ms();
    if (n->have) {
        push(n);
    }
    return ERR_OK;
}

static err_t on_data(void *user, struct tcp_pcb *t, struct pbuf *p, err_t e)
{
    Net *n = user;

    if (!p) {
        n->ended = true;
        return ERR_OK;
    }
    return keep(n, p) ? ERR_OK : ERR_MEM;           /* then lwIP brings it again */
}

static void on_error(void *user, err_t e)           /* it is freed already */
{
    Net *n = user;

    n->tcp = NULL;
    n->broken = true;
}

static Net *add_tcp(struct tcp_pcb *t)
{
    Net *n = add(TCP);

    if (n) {
        n->tcp = t;
        tcp_arg(t, n);
        tcp_recv(t, on_data);
        tcp_sent(t, on_sent);
        tcp_err(t, on_error);
        tcp_nagle_disable(t);                       /* a finger does not wait for the next one */
    }
    return n;
}

static err_t on_accept(void *user, struct tcp_pcb *t, err_t e)
{
    Net *listener = user, *n = e == ERR_OK && t && listener ? add_tcp(t) : NULL;

    if (!n) {
        if (t) {
            tcp_abort(t);
        }
        return ERR_ABRT;
    }
    n->fresh = true;
    n->accepted = listener->accepted;
    n->user = listener;
    phone = t->remote_ip;
    known = true;
    return ERR_OK;
}

static void on_packet(void *user, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port)
{
    Net *n = user;

    if (p->next || n->count >= UDP_QUEUE || !keep(n, p)) {
        pbuf_free(p);
    }
}

Conn *net_listen(int *port, void (*accepted)(Conn *, void *), void *user)
{
    Net *n = add(LISTENS);
    struct tcp_pcb *t = n ? tcp_new_ip_type(IPADDR_TYPE_V6) : NULL, *l = NULL;

    if (t && tcp_bind(t, IP6_ADDR_ANY, *port) == ERR_OK) {
        l = tcp_listen_with_backlog(t, 4);
    }
    if (!l) {
        say("network: port %d cannot be opened", *port);
        if (t) {
            tcp_abort(t);
        }
        if (n) {
            n->dead = true;
        }
        return NULL;
    }
    n->tcp = l;
    n->accepted = accepted;
    n->user = user;
    tcp_arg(l, n);
    tcp_accept(l, on_accept);
    *port = l->local_port;
    return &n->c;
}

Conn *net_udp(int *port)
{
    Net *n = add(UDP);

    if (!n || !(n->udp = udp_new_ip_type(IPADDR_TYPE_V6)) || udp_bind(n->udp, IP6_ADDR_ANY, *port) != ERR_OK) {
        if (n) {
            conn_close(&n->c);
        }
        return NULL;
    }
    udp_recv(n->udp, on_packet, n);
    *port = n->udp->local_port;
    return &n->c;
}

/* ---- the network card ---- */

static err_t to_phone(struct netif *f, struct pbuf *p)
{
    uint8_t frame[FRAME_MAX];
    int size = p->tot_len - ETH_PAD_SIZE;

    if (size > 0 && size <= FRAME_MAX && pbuf_copy_partial(p, frame, size, ETH_PAD_SIZE) == size) {
        gadget_frame(frame, size);                  /* or dropped, as on any network */
    }
    return ERR_OK;
}

void cable_frame(const uint8_t *frame, int size)
{
    struct pbuf *p;

    if (!here || frame[12] != 0x86 || frame[13] != 0xdd || !(p = pbuf_alloc(PBUF_RAW, size + ETH_PAD_SIZE, PBUF_POOL))) {
        return;                                     /* IPv6 only; and no room, as on any network */
    }
    if (p->next || pbuf_take_at(p, frame, size, ETH_PAD_SIZE) != ERR_OK || card.input(p, &card) != ERR_OK) {
        pbuf_free(p);
    }
}

static err_t set_up(struct netif *f)
{
    unsigned mac[6] = { 2 };

    sscanf(pair_device(), "%x:%x:%x:%x:%x:%x", &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]);
    f->hwaddr_len = 6;
    for (int i = 0; i < 6; i++) {
        f->hwaddr[i] = mac[i];
    }
    f->name[0] = 'u';
    f->name[1] = 's';
    f->mtu = 1500;
    f->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHERNET | NETIF_FLAG_MLD6;
    f->output_ip6 = ethip6_output;
    f->linkoutput = to_phone;
    return ERR_OK;
}

void cable_net(bool on)
{
    if (on == here) {
        return;
    }
    here = on;
    talks = known = false;
    memset(&control, 0, sizeof(control));
    if (on) {
        say("network: the phone is there");
        netif_create_ip6_linklocal_address(&card, 1);       /* and nobody else may have it: lwIP asks around first */
        netif_ip6_addr_set_state(&card, 0, IP6_ADDR_TENTATIVE);
        netif_set_link_up(&card);
        return;
    }
    say("network: gone");
    mdns_stop();
    netif_set_link_down(&card);
    nd6_cleanup_netif(&card);
    for (int i = 0; i < MOST; i++) {                /* nothing of it comes back */
        if (nets[i] && nets[i]->kind == TCP && nets[i]->tcp) {
            tcp_abort(nets[i]->tcp);
        }
    }
    while (tcp_tw_pcbs) {
        tcp_abort(tcp_tw_pcbs);
    }
    while (tcp_active_pcbs) {                       /* half open ones, and those that say goodbye */
        tcp_abort(tcp_active_pcbs);
    }
}

/* ---- Bonjour ---- */

static ip_addr_t group;                             /* ff02::fb */

static void names_out(const uint8_t *packet, int size) { send_udp(names, &group, MDNS_PORT, packet, size); }

static void names_in(void *user, struct udp_pcb *u, struct pbuf *p, const ip_addr_t *from, u16_t port)
{
    /* Only from this cable (RFC 6762, 11), and from a machine that takes part and not only asks */
    if (talks && port == MDNS_PORT && !p->next && ip6_addr_islinklocal(ip_2_ip6(from))) {
        mdns_input(p->payload, p->len);
    }
    pbuf_free(p);
}

static void found(const char *name, const uint8_t address[16], int port)
{
    char text[60];

    memcpy(ip_2_ip6(&control.at)->addr, address, 16);
    IP_SET_TYPE(&control.at, IPADDR_TYPE_V6);
    control.port = port;
    control.count = 0;
    control.due = clock_ms();
    say("the phone's service \"%.60s\" is at %s, port %d", name, ip6addr_ntoa_r(ip_2_ip6(&control.at), text, sizeof(text)), port);
}

/*
 * The phone finds the radio by its service and comes. It also has a service of its own, over which the radio may ask it to;
 * Apple says so without names [2], the names are from recordings
 */
static void invite(void)
{
    struct tcp_pcb *t;
    Net *n;

    control.due = ++control.count < INVITES ? clock_ms() + INVITE_MS : -1;
    if (!session_expects() || !(t = tcp_new_ip_type(IPADDR_TYPE_V6))) {
        return;
    }
    if (!(n = add_tcp(t))) {
        tcp_abort(t);
        return;
    }
    if (tcp_connect(t, &control.at, control.port, NULL) != ERR_OK) {
        conn_close(&n->c);
        return;
    }
    session_invite(&n->c);                          /* lwIP sends it when the phone has answered */
}

void net_invite(void)
{
    control.count = 0;
    control.due = clock_ms();                       /* only if its service was found, see net_poll() */
    net_wake();
}

static void announce(void)
{
    char texts[MDNS_TEXTS][100];
    int count = announced ? info_texts(texts, MDNS_TEXTS) : 0;

    mdns_offer("_airplay._tcp", config.name, announced, (const char (*)[100])texts, count);
    mdns_look(announced ? "_carplay-ctrl._tcp" : NULL);
    control.port = 0;
}

void net_announce(int port)
{
    announced = port;
    announce();
}

/* The address is ours: now the names, not before */
static void talk(void)
{
    static const Mdns calls = { names_out, found };
    char host[30] = "radio-";
    int n = strlen(host);

    talks = true;
    for (const char *p = pair_device(); *p && n < (int)sizeof(host) - 1; p++) {
        if (*p != ':') {
            host[n++] = *p;
        }
    }
    host[n] = 0;
    mdns_start(&calls, host, (const uint8_t *)netif_ip6_addr(&card, 0)->addr);
    say("network: %s", ip6addr_ntoa(netif_ip6_addr(&card, 0)));
}

/* ---- iAP2 ---- */

void cable_up(bool on)
{
    if (cable) {
        cable->broken = true;                       /* net_poll() tells its owner */
        cable = NULL;
    }
    if (on && (cable = add(PIPE))) {
        cable->fresh = true;
    }
}

void cable_iap2(const uint8_t *data, int size)
{
    struct pbuf *p;

    if (cable && !cable->dead && (p = pbuf_alloc(PBUF_RAW, size, PBUF_RAM))) {
        memcpy(p->payload, data, size);
        if (!keep(cable, p)) {
            pbuf_free(p);
        }
        gadget_iap2_wait(cable->count > 16);
    }
}

/* ---- */

bool net_usb_start(bool only_device)
{
    uint8_t theirs[6];

    lwip_init();
    if (!netif_add_noaddr(&card, NULL, set_up, ethernet_input)) {
        return false;
    }
    netif_set_default(&card);
    netif_set_up(&card);
    ip6addr_aton("ff02::fb", ip_2_ip6(&group));
    IP_SET_TYPE(&group, IPADDR_TYPE_V6);
    if (!(names = udp_new_ip_type(IPADDR_TYPE_V6)) || udp_bind(names, IP6_ADDR_ANY, MDNS_PORT) != ERR_OK ||
        mld6_joingroup_netif(&card, ip_2_ip6(&group)) != ERR_OK) {
        return false;
    }
    names->ttl = 255;                               /* RFC 6762, 11 */
    udp_set_multicast_ttl(names, 255);
    udp_recv(names, names_in, NULL);
    memcpy(theirs, card.hwaddr, 6);
    theirs[0] ^= 4;                                 /* still nobody's */
    gadget_start(theirs);
    config.port = config.port ? config.port : CONTROL_PORT;
    role_start(only_device);
    return true;
}

/* What waits for the owner of one connection. False: nothing did */
static bool serve(Net *n)
{
    if (n->fresh) {
        Net *listener = n->user;
        if (n->kind == PIPE) {
            n->fresh = false;
            if (n->broken) {                        /* nobody ever heard of it */
                conn_close(&n->c);
            } else {
                accessory_run(&n->c);
            }
            return true;
        }
        for (int i = 0; i < MOST; i++) {
            if (nets[i] == listener && !listener->dead && listener->kind == LISTENS) {
                n->fresh = false;
                n->user = NULL;
                n->accepted(&n->c, listener->user);
                return true;
            }
        }
        conn_close(&n->c);                          /* the listener went meanwhile */
        return true;
    }
    if (n->first && !n->c.paused && !(n->broken && n->kind != PIPE)) {
        struct pbuf *p = next(n), *rest = p->next;
        int size = p->len;
        if (rest) {                                 /* it may be a chain: one link after the other */
            pbuf_ref(rest);
            Piece *q = malloc(sizeof(*q));
            if (q) {
                *q = (Piece){ rest, n->first };
                n->last = n->first ? n->last : &q->next;
                n->first = q;
                n->count++;
            } else {
                pbuf_free(rest);
                n->broken = true;
            }
        }
        if (n->tcp) {
            tcp_recved(n->tcp, size);
        }
        if (n->c.data && size) {
            n->c.data(&n->c, p->payload, size);
        }
        pbuf_free(p);
        if (n == cable) {
            gadget_iap2_wait(n->count > 16);
        }
        return true;
    }
    if (n->broken || (n->ended && !n->first)) {
        n->dead = true;
        if (n->c.closed) {
            n->c.closed(&n->c);
        }
        detach(n);
        return true;
    }
    return false;
}

int net_poll(void)
{
    int next = -1, times[4];
    bool more;

    times[3] = port_poll();
    sys_check_timeouts();
    if (here && !talks && ip6_addr_ispreferred(netif_ip6_addr_state(&card, 0))) {
        talk();
    }
    if (here && !talks && ip6_addr_isduplicated(netif_ip6_addr_state(&card, 0))) {
        say("network: the phone has our address already");
        netif_ip6_addr_set_state(&card, 0, IP6_ADDR_INVALID);
    }
    do {
        more = false;
        for (int i = 0; i < MOST; i++) {
            for (int k = 0; k < 16 && nets[i] && !nets[i]->dead && serve(nets[i]); k++) {
                more = true;
            }
        }
    } while (more);
    for (int i = 0; i < MOST; i++) {
        if (nets[i] && nets[i]->dead) {
            release(nets[i]);
            nets[i] = NULL;
        }
    }
    if (session_runs()) {
        control.due = -1;                           /* it came. When it leaves again, it knows why: only net_invite() asks then */
    }
    if (talks && control.port && control.due >= 0) {
        int64_t left = control.due - clock_ms();
        if (left <= 0) {
            invite();
            left = control.due < 0 ? -1 : control.due - clock_ms();
        }
        next = left;
    }
    times[0] = role_poll();
    times[1] = mdns_poll();
    times[2] = here ? (int)LWIP_MIN(sys_timeouts_sleeptime(), 60000) : -1;
    for (int i = 0; i < 4; i++) {
        next = times[i] >= 0 && (next < 0 || times[i] < next) ? times[i] : next;
    }
    return next;
}
