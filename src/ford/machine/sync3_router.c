/*
 * The router behind the virtual access point. It has no line to anywhere: no
 * QEMU network device, no socket. What it does is what a home router without a
 * line does: it hands out one address (DHCP, RFC 2131), answers ARP and echo
 * requests for its own address, and tells every question for a name that it
 * cannot find out (DNS "server failure"). All other packets end here, and are
 * named in the log.
 *
 * The addresses are of 192.0.2.0/24, which RFC 5737 keeps free for examples.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "sync3_router.h"

#define ROUTER              0xc0000201      /* 192.0.2.1 */
#define STATION             0xc000020a      /* 192.0.2.10 */
#define NETMASK             0xffffff00
#define LEASE_S             86400

#define IP                  14              /* offsets in a frame */
#define IP_HEADER           20
#define DATA                (IP + IP_HEADER + 8)    /* behind UDP */
#define DHCP_OPTIONS        240             /* offset, behind the magic number */
#define DHCP_MAGIC          0x63825363
#define DHCP_ANSWER         300             /* BOOTP's least size */
#define NONE                (-1)            /* no answer */

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

static const uint8_t *dhcp_option(const uint8_t *dhcp, int len, int wanted)
{
    for (int at = DHCP_OPTIONS; at + 1 < len && dhcp[at] != 255;) {
        if (!dhcp[at]) {
            at++;
            continue;
        }
        if (at + 2 + dhcp[at + 1] > len) {
            break;
        }
        if (dhcp[at] == wanted) {
            return dhcp + at + 1;           /* length, value */
        }
        at += 2 + dhcp[at + 1];
    }
    return NULL;
}

static uint8_t *put_option(uint8_t *at, int kind, uint32_t value)
{
    *at++ = kind;
    *at++ = 4;
    stl_be_p(at, value);
    return at + 4;
}

/* Returns the length of the answer to one DHCP message, or NONE. */
static int router_dhcp(const uint8_t *in, int len, uint8_t *out)
{
    const uint8_t *option, *asked;
    uint32_t wanted;
    uint8_t *at;
    int kind;

    if (len < DHCP_OPTIONS || in[0] != 1 ||
        ldl_be_p(in + 236) != DHCP_MAGIC ||
        !(option = dhcp_option(in, len, 53)) || option[0] != 1) {
        return NONE;
    }
    switch (option[1]) {
    case DISCOVER:
        kind = OFFER;
        break;
    case REQUEST:
        option = dhcp_option(in, len, 54);
        if (option && option[0] == 4 && ldl_be_p(option + 1) != ROUTER) {
            return NONE;                    /* takes another server's offer */
        }
        asked = dhcp_option(in, len, 50);
        wanted = asked && asked[0] == 4 ? ldl_be_p(asked + 1)
                                        : ldl_be_p(in + 12);
        kind = wanted == STATION ? ACK : NAK;
        break;
    default:
        return NONE;
    }
    memset(out, 0, DHCP_ANSWER);
    memcpy(out, in, 8);                     /* kind of address, transaction */
    out[0] = 2;
    out[3] = 0;
    memcpy(out + 10, in + 10, 2);           /* flags */
    memcpy(out + 28, in + 28, 16);          /* the client's own address */
    stl_be_p(out + 236, DHCP_MAGIC);
    at = out + DHCP_OPTIONS;
    *at++ = 53;
    *at++ = 1;
    *at++ = kind;
    at = put_option(at, 54, ROUTER);
    if (kind != NAK) {
        stl_be_p(out + 16, STATION);
        at = put_option(at, 51, LEASE_S);
        at = put_option(at, 1, NETMASK);
        at = put_option(at, 3, ROUTER);
        at = put_option(at, 6, ROUTER);     /* names */
    }
    *at = 255;
    qemu_log_mask(LOG_UNIMP, "router: address %s\n", kind == OFFER ? "offered" :
                  kind == ACK ? "given" : "refused");
    return DHCP_ANSWER;
}

/* One question comes back with "server failure". */
static int router_dns(const uint8_t *in, int len, uint8_t *out)
{
    char name[64] = "";
    int at = 12, n = 0;

    if (len < 12 || in[2] & 0x80 || lduw_be_p(in + 4) != 1) {
        return NONE;
    }
    while (at < len && in[at]) {
        for (int i = 1; i <= in[at] && at + i < len && n < 62; i++) {
            name[n++] = g_ascii_isgraph(in[at + i]) ? in[at + i] : '?';
        }
        if (n < 62) {
            name[n++] = '.';
        }
        at += 1 + in[at];
    }
    at += 5;                                /* end of name, type, class */
    if (at > len || at > ROUTER_FRAME_MAX - DATA) {
        return NONE;
    }
    qemu_log_mask(LOG_UNIMP, "router: cannot find out %s\n", name);
    memcpy(out, in, at);
    out[2] = 0x80 | (in[2] & 0x79);         /* an answer; same question */
    out[3] = 0x80 | 2;                      /* server failure */
    memset(out + 6, 0, 6);                  /* no records */
    return at;
}

static int router_arp(const uint8_t *mac, const uint8_t *in, int len,
                      uint8_t *out)
{
    if (len < IP + 28 || ldl_be_p(in + IP) != 0x00010800 ||
        lduw_be_p(in + IP + 6) != 1 || ldl_be_p(in + IP + 24) != ROUTER) {
        return 0;
    }
    memcpy(out, in + IP + 8, 6);
    memcpy(out + 6, mac, 6);
    memcpy(out + 12, in + 12, 8);
    stw_be_p(out + IP + 6, 2);
    memcpy(out + IP + 8, mac, 6);
    stl_be_p(out + IP + 14, ROUTER);
    memcpy(out + IP + 18, in + IP + 8, 10);
    return IP + 28;
}

int sync3_router_receive(const uint8_t *mac, const uint8_t *frame, int len,
                         uint8_t *answer)
{
    const uint8_t *ip = frame + IP, *udp = ip + IP_HEADER;
    int total, size, port;
    uint32_t from, to;

    if (len < IP || len > ROUTER_FRAME_MAX) {
        return 0;
    }
    if (lduw_be_p(frame + 12) == ETH_P_ARP) {
        return router_arp(mac, frame, len, answer);
    }
    if (lduw_be_p(frame + 12) != ETH_P_IP || len < DATA || ip[0] != 0x45) {
        return 0;
    }
    total = lduw_be_p(ip + 2);
    if (total < IP_HEADER + 8 || total > len - IP ||
        lduw_be_p(ip + 6) & 0x3fff) {       /* cut short, or a fragment */
        return 0;
    }
    from = ldl_be_p(ip + 12);
    to = ldl_be_p(ip + 16);
    port = lduw_be_p(udp + 2);
    memset(answer, 0, DATA);
    if (ip[9] == IP_PROTO_UDP && port == 67) {
        size = router_dhcp(frame + DATA, total - IP_HEADER - 8, answer + DATA);
        /* the client has no address yet: to everyone, or to the promised one */
        if (size != NONE && !from) {
            from = lduw_be_p(frame + DATA + 10) & 0x8000 ||
                   !ldl_be_p(answer + DATA + 16) ? 0xffffffff : STATION;
        }
    } else if (!from) {
        return 0;                           /* nobody to answer */
    } else if (ip[9] == IP_PROTO_UDP && port == 53 && to == ROUTER) {
        size = router_dns(frame + DATA, total - IP_HEADER - 8, answer + DATA);
    } else if (ip[9] == 1 && to == ROUTER && udp[0] == 8) {     /* echo */
        size = total - IP_HEADER - 8;
        memcpy(answer + IP + IP_HEADER, udp, 8 + size);
        stl_be_p(answer + IP + IP_HEADER, 0);
        stw_be_p(answer + IP + IP_HEADER + 2,
                 net_raw_checksum(answer + IP + IP_HEADER, 8 + size));
    } else {
        qemu_log_mask(LOG_UNIMP, "router: protocol %d for %d.%d.%d.%d, port "
                      "%d: ends here\n", ip[9], ip[16], ip[17], ip[18], ip[19],
                      port);
        return 0;
    }
    if (size == NONE) {
        return 0;
    }
    memcpy(answer, frame + 6, 6);
    memcpy(answer + 6, mac, 6);
    stw_be_p(answer + 12, ETH_P_IP);
    answer[IP] = 0x45;
    stw_be_p(answer + IP + 2, IP_HEADER + 8 + size);
    answer[IP + 8] = 64;
    answer[IP + 9] = ip[9];
    stl_be_p(answer + IP + 12, ROUTER);
    stl_be_p(answer + IP + 16, from);
    if (ip[9] == IP_PROTO_UDP) {
        stw_be_p(answer + IP + IP_HEADER, port);
        stw_be_p(answer + IP + IP_HEADER + 2, lduw_be_p(udp));
        stw_be_p(answer + IP + IP_HEADER + 4, 8 + size);
    }
    net_checksum_calculate(answer, DATA + size, CSUM_ALL);
    return DATA + size;
}
