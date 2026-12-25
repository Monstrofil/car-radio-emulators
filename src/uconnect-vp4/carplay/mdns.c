/*
 * Bonjour on the cable: the radio's service, and the look for the phone's. RFC 6762 (multicast DNS) and 6763 (services).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * lwIP has a responder of its own. It is not used, since its part that looks for services copies names from a packet to the stack
 * by a length out of the packet (mdns_handle_response() in 2.2.1). This one knows two machines on a cable:
 * one service each way, answers to all, at once and at most once a second each. Left out: the draw between two
 * machines that try the same name at the same moment, questions in several packets, and answers to one asker only.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "usb.h"

enum { A = 1, PTR = 12, TXT = 16, AAAA = 28, SRV = 33, NSEC = 47, ANY = 255, IN = 1, OURS = 0x8000 };
enum { NAME = 256, HOST_TTL = 120, TTL = 4500, RECORDS_MAX = 64 };
enum { PROBES = 3, PROBE_MS = 250, ANNOUNCES = 3, SECOND = 1000 };
#define SERVICES "_services._dns-sd._udp.local"

/* What we say. The first three are ours alone */
enum { R_HOST, R_SRV, R_TXT, R_PTR, R_SERVICES, R_NSEC, RECORDS };

static Mdns calls;
static bool runs;
static uint8_t address[16];
static char host[80], base[50];                     /* "x.local"; without its end, for another try */
static struct {
    char type[40], name[NAME];                      /* "_x._tcp.local", "Radio._x._tcp.local" */
    char label[64];
    int port, count;
    char text[MDNS_TEXTS][100];
} offer;
static int names;                                   /* so many tries for a name that nobody else has */
static int probes, announces;                       /* so many went out */
static int64_t due = -1;                            /* the next probe or announcement */
static int64_t said[RECORDS];                       /* when each went out last */
static unsigned wanted; static int64_t wanted_due;  /* answers that were too early */
static struct {
    char type[40], name[NAME], target[NAME];
    int port;
    uint8_t address[16];
    bool has_address, told;
    int64_t due; int step;
} look;

/* ---- packets. Names are kept as text with dots; a dot or a backslash inside of a label has a backslash before it ---- */

typedef struct Out { uint8_t b[MDNS_PACKET]; int n; bool full; } Out;

static void put(Out *o, const void *data, int size)
{
    if (o->full || size > (int)sizeof(o->b) - o->n) {
        o->full = true;
        return;
    }
    memcpy(o->b + o->n, data, size);
    o->n += size;
}

static void put16(Out *o, int v) { put(o, (uint8_t[]){ v >> 8, v }, 2); }

static void put_name(Out *o, const char *name)
{
    while (*name) {
        uint8_t label[64];
        int n = 0;
        for (; *name && *name != '.' && n < 63; name++) {
            name += *name == '\\' && name[1];
            label[++n] = *name;
        }
        label[0] = n;
        put(o, label, n + 1);
        name += *name == '.';
        if (!n) {
            break;
        }
    }
    put(o, "", 1);
}

/* The name at @at, which may go on elsewhere: only farther to the front, so it ends. The place behind it, or -1 */
static int get_name(const uint8_t *p, int size, int at, char name[NAME])
{
    int n = 0, behind = -1, limit = at;

    for (;;) {
        if (at >= size) {
            return -1;
        }
        int length = p[at];
        if (!length) {
            name[n ? n - 1 : 0] = 0;
            return behind < 0 ? at + 1 : behind;
        }
        if (length >= 0xc0) {
            if (at + 1 >= size) {
                return -1;
            }
            int to = (length & 0x3f) << 8 | p[at + 1];
            if (behind < 0) {
                behind = at + 2;
            }
            if (to >= limit) {
                return -1;
            }
            at = limit = to;
            continue;
        }
        if (length > 63 || at + 1 + length > size) {
            return -1;
        }
        for (int i = 1; i <= length; i++) {
            int c = p[at + i];
            if (n > NAME - 4 || !c) {
                return -1;
            }
            if (c == '.' || c == '\\') {
                name[n++] = '\\';
            }
            name[n++] = c;
        }
        name[n++] = '.';
        at += 1 + length;
    }
}

static int get16(const uint8_t *p) { return p[0] << 8 | p[1]; }

/* ---- what we say ---- */

static const char *owner(int record)
{
    return record == R_HOST || record == R_NSEC ? host : record == R_SRV || record == R_TXT ? offer.name :
           record == R_PTR ? offer.type : SERVICES;
}

static int type_of(int record)
{
    static const int types[] = { AAAA, SRV, TXT, PTR, PTR, NSEC };
    return types[record];
}

static void put_record(Out *o, int record, bool goodbye)
{
    bool ours = record <= R_TXT || record == R_NSEC;
    int size_at, ttl = goodbye ? 0 : record == R_PTR || record == R_TXT || record == R_SERVICES ? TTL : HOST_TTL;

    put_name(o, owner(record));
    put16(o, type_of(record));
    put16(o, IN | (ours ? OURS : 0));
    put16(o, 0);
    put16(o, ttl);
    size_at = o->n;
    put16(o, 0);
    if (record == R_HOST) {
        put(o, address, 16);
    } else if (record == R_SRV) {
        put16(o, 0);
        put16(o, 0);
        put16(o, offer.port);
        put_name(o, host);
    } else if (record == R_TXT) {
        for (int i = 0; i < offer.count; i++) {
            uint8_t n = strlen(offer.text[i]);
            put(o, &n, 1);
            put(o, offer.text[i], n);
        }
        if (!offer.count) {
            put(o, "", 1);
        }
    } else if (record == R_PTR) {
        put_name(o, offer.name);
    } else if (record == R_SERVICES) {
        put_name(o, offer.type);
    } else {                                        /* this machine has an AAAA and nothing else: block 0, 4 bytes, bit 28 */
        put_name(o, host);
        put(o, (uint8_t[]){ 0, 4, 0, 0, 0, 0x80 >> (AAAA & 7) }, 6);
    }
    if (!o->full) {
        o->b[size_at] = (o->n - size_at - 2) >> 8;
        o->b[size_at + 1] = o->n - size_at - 2;
    }
}

static void head(Out *o, int flags)
{
    o->n = 0;
    o->full = false;
    put16(o, 0);
    put16(o, flags);
    for (int i = 0; i < 4; i++) {
        put16(o, 0);
    }
}

static void send(Out *o) { if (!o->full) { calls.send(o->b, o->n); } }

/* The records of the bits in @set, in one packet */
static void tell(unsigned set, bool goodbye)
{
    Out o;
    int count = 0;

    head(&o, 0x8400);
    for (int i = 0; i < RECORDS; i++) {
        if (set & 1 << i) {
            put_record(&o, i, goodbye);
            said[i] = clock_ms();
            count++;
        }
    }
    o.b[7] = count;
    if (count) {
        send(&o);
    }
}

static unsigned all(void) { return offer.port ? 1 << R_HOST | 1 << R_SRV | 1 << R_TXT | 1 << R_PTR | 1 << R_SERVICES : 1 << R_HOST; }

/* "May I have these names?" (RFC 6762, 8.1): a question for each, and what we would say under "authority" */
static void probe(void)
{
    Out o;

    head(&o, 0);
    put_name(&o, host);
    put16(&o, ANY);
    put16(&o, IN);
    if (offer.port) {
        put_name(&o, offer.name);
        put16(&o, ANY);
        put16(&o, IN);
    }
    put_record(&o, R_HOST, false);
    if (offer.port) {
        put_record(&o, R_SRV, false);
        put_record(&o, R_TXT, false);
    }
    o.b[5] = offer.port ? 2 : 1;
    o.b[9] = offer.port ? 3 : 1;
    send(&o);
}

static void begin(void)
{
    probes = announces = 0;
    wanted = 0;
    due = clock_ms();
}

static void name_all(void)
{
    char more[20] = "", label[2 * 63 + 1];
    int n = 0;

    if (names) {
        snprintf(more, sizeof(more), " (%d)", names + 1);
    }
    snprintf(host, sizeof(host), names ? "%s-%d.local" : "%s.local", base, names + 1);
    if (offer.port) {
        for (const char *at = offer.label; *at && n < 2 * 50; at++) {
            if (*at == '.' || *at == '\\') {
                label[n++] = '\\';
            }
            label[n++] = *at;
        }
        label[n] = 0;
        snprintf(offer.name, sizeof(offer.name), "%s%s.%s", label, more, offer.type);
    }
}

static void taken(const char *name)
{
    say("Bonjour: \"%.60s\" is taken", name);
    names = names < 99 ? names + 1 : 1;
    name_all();
    begin();
    if (names > 9) {                                /* somebody takes them all: slowly from here on (RFC 6762, 8.1) */
        due += 5 * SECOND;
    }
}

void mdns_offer(const char *type, const char *name, int port, const char texts[][100], int count)
{
    if (runs && offer.port && announces) {
        tell(1 << R_SRV | 1 << R_TXT | 1 << R_PTR | 1 << R_SERVICES, true);     /* goodbye */
    }
    memset(&offer, 0, sizeof(offer));
    if (port) {
        snprintf(offer.type, sizeof(offer.type), "%s.local", type);
        snprintf(offer.label, sizeof(offer.label), "%.50s", *name ? name : "radio");
        offer.port = port;
        offer.count = count < MDNS_TEXTS ? count : MDNS_TEXTS;
        for (int i = 0; i < offer.count; i++) {
            snprintf(offer.text[i], sizeof(offer.text[i]), "%s", texts[i]);
        }
    }
    name_all();
    if (runs) {
        begin();
    }
}

/* ---- the look for a service ---- */

static void ask(void)
{
    Out o;
    bool more = look.name[0] && !look.port;

    head(&o, 0);
    put_name(&o, look.port ? look.target : more ? look.name : look.type);
    put16(&o, look.port ? AAAA : more ? SRV : PTR);
    put16(&o, IN);
    o.b[5] = 1;
    send(&o);
}

void mdns_look(const char *type)
{
    memset(&look, 0, sizeof(look));
    look.due = -1;
    if (type) {
        snprintf(look.type, sizeof(look.type), "%s.local", type);
        look.due = clock_ms();
    }
}

/* One record of the phone. The order in a packet is any, so mdns_input() comes by twice */
static void learn(const char *name, int type, uint32_t ttl, const uint8_t *p, int size, int at, int length)
{
    char target[NAME];
    int port;

    if (type == PTR && !strcasecmp(name, look.type) && get_name(p, size, at, target) == at + length) {
        if (!ttl) {
            if (!strcasecmp(target, look.name)) {   /* a goodbye */
                char kind[sizeof(look.type)];
                strcpy(kind, look.type);
                memset(&look, 0, sizeof(look));
                strcpy(look.type, kind);
                look.due = clock_ms() + 5 * SECOND;
            }
        } else if (!look.name[0]) {
            strcpy(look.name, target);
            look.step = 0;
            look.due = clock_ms();
        }
    } else if (type == SRV && ttl && look.name[0] && !strcasecmp(name, look.name) && length > 6 &&
               get_name(p, size, at + 6, target) == at + length && (port = get16(p + at + 4))) {
        if (port != look.port || strcasecmp(target, look.target)) {
            look.port = port;
            strcpy(look.target, target);
            look.has_address = look.told = false;
            look.step = 0;
            look.due = clock_ms();
        }
    } else if (type == AAAA && ttl && look.port && !strcasecmp(name, look.target) && length == 16 &&
               p[at] == 0xfe && (p[at + 1] & 0xc0) == 0x80) {       /* only one on this cable */
        if (!look.has_address || memcmp(look.address, p + at, 16)) {
            look.told = false;
        }
        look.has_address = true;
        memcpy(look.address, p + at, 16);
    }
}

/* ---- what comes ---- */

/* What a question wants of us, as bits */
static unsigned answers_to(const char *name, int type)
{
    unsigned set = 0;

    for (int i = 0; i < R_NSEC; i++) {
        if ((all() & 1 << i) && (type == ANY || type == type_of(i)) && !strcasecmp(name, owner(i))) {
            set |= 1 << i;
        }
    }
    if (set & 1 << R_PTR) {
        set |= 1 << R_SRV | 1 << R_TXT | 1 << R_HOST;       /* it will want them next (RFC 6763, 12) */
    } else if (set & 1 << R_SRV) {
        set |= 1 << R_HOST;
    }
    if (!set && !strcasecmp(name, host)) {
        set = 1 << R_NSEC;                          /* an A for example: there is none */
    }
    return set;
}

/* Is this record what we would say ourselves? */
static bool same(int record, const uint8_t *p, int size, int at, int length)
{
    char name[NAME];
    Out o = { .n = 0 };
    int data;

    if (record == R_SRV) {
        return length > 6 && get16(p + at + 4) == offer.port && get_name(p, size, at + 6, name) > 0 && !strcasecmp(name, host);
    }
    put_record(&o, record, false);
    if (o.full || (data = get_name(o.b, o.n, 0, name)) < 0) {
        return false;
    }
    data += 10;
    return o.n - data == length && !memcmp(o.b + data, p + at, length);
}

void mdns_input(const uint8_t *p, int size)
{
    char name[NAME], data[NAME];
    int at = 12, counts[2], places[RECORDS_MAX], records = 0;
    bool answer;
    unsigned set = 0;

    if (!runs || size < 12 || (p[2] & 0x78) || (p[3] & 0x0f)) {     /* another kind of question, or an error */
        return;
    }
    answer = p[2] & 0x80;
    counts[0] = get16(p + 4);
    counts[1] = get16(p + 6) + get16(p + 8) + get16(p + 10);
    if (counts[0] > RECORDS_MAX || counts[1] > RECORDS_MAX) {
        return;
    }
    for (; counts[0]; counts[0]--) {
        if ((at = get_name(p, size, at, name)) < 0 || at + 4 > size) {
            return;
        }
        int type = get16(p + at), kind = get16(p + at + 2) & 0x7fff;
        if (!answer && (kind == IN || kind == ANY)) {
            set |= answers_to(name, type);
        }
        at += 4;
    }
    while (records < counts[1]) {                   /* the whole packet makes sense, or nothing of it counts */
        places[records++] = at;
        if ((at = get_name(p, size, at, name)) < 0 || at + 10 > size || get16(p + at + 8) > size - at - 10) {
            return;
        }
        at += 10 + get16(p + at + 8);
    }
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < records; i++) {
            at = get_name(p, size, places[i], name);
            int type = get16(p + at), length = get16(p + at + 8);
            uint32_t ttl = (uint32_t)get16(p + at + 4) << 16 | get16(p + at + 6);
            if ((get16(p + at + 2) & 0x7fff) != IN) {
                continue;
            }
            at += 10;
            if (answer) {
                bool mine = !strcasecmp(name, host) || (offer.port && !strcasecmp(name, offer.name));
                if (mine && !pass && ttl) {
                    for (int r = 0; r <= R_TXT; r++) {
                        if (type == type_of(r) && !strcasecmp(name, owner(r)) && !same(r, p, size, at, length)) {
                            taken(name);
                            return;
                        }
                    }
                }
                learn(name, type, ttl, p, size, at, length);
            } else if (type == PTR && ttl >= TTL / 2 && !pass && (set & 1 << R_PTR) && !strcasecmp(name, offer.type) &&
                       get_name(p, size, at, data) > 0 && !strcasecmp(data, offer.name)) {
                set = 0;                            /* it knows us already (RFC 6762, 7.1) */
            }
        }
    }
    if (look.port && look.has_address && !look.told) {
        look.told = true;
        look.due = -1;
        calls.found(look.name, look.address, look.port);
    }
    if (set && announces) {                         /* before that nobody shall hear of us */
        wanted |= set;
    }
}

/* ---- */

void mdns_start(const Mdns *c, const char *name, const uint8_t where[16])
{
    calls = *c;
    memcpy(address, where, 16);
    snprintf(base, sizeof(base), "%s", name);
    names = 0;
    runs = true;
    name_all();
    for (int i = 0; i < RECORDS; i++) {
        said[i] = clock_ms() - SECOND;
    }
    begin();
    if (look.type[0]) {                             /* what another phone told is worth nothing */
        char type[sizeof(look.type)];
        strcpy(type, look.type);
        memset(&look, 0, sizeof(look));
        strcpy(look.type, type);
        look.due = clock_ms();
    }
}

void mdns_stop(void)
{
    runs = false;
    due = -1;
}

int mdns_poll(void)
{
    int64_t now = clock_ms(), next = -1;

    if (!runs) {
        return -1;
    }
    if (due >= 0 && now >= due) {
        if (probes < PROBES) {
            probes++;
            probe();
            due = now + PROBE_MS;
        } else {
            announces++;
            tell(all(), false);
            due = announces < ANNOUNCES ? now + (SECOND << (announces - 1)) : -1;
        }
    }
    if (wanted) {
        int64_t last = 0;
        for (int i = 0; i < RECORDS; i++) {         /* no record twice in a second (RFC 6762, 6) */
            last = (wanted & 1 << i) && said[i] > last ? said[i] : last;
        }
        wanted_due = last + SECOND;
        if (now >= wanted_due) {
            unsigned set = wanted;
            wanted = 0;
            tell(set, false);
        } else {
            next = wanted_due;
        }
    }
    if (look.due >= 0 && look.type[0] && now >= look.due) {
        ask();
        look.due = now + ((int64_t)SECOND << (look.step < 6 ? look.step++ : 6));
    }
    if (due >= 0 && (next < 0 || due < next)) {
        next = due;
    }
    if (look.due >= 0 && look.type[0] && (next < 0 || look.due < next)) {
        next = look.due;
    }
    now = clock_ms();
    return next < 0 ? -1 : next <= now ? 0 : next - now;
}
