/*
 * lwIP for the cable to the phone: IPv6 with one link-local address, TCP and UDP, called by one thread at a time.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Fixed numbers of connections and packets: a phone that opens thousands gets no further, and the oldest dying one makes room.
 */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

#define NO_SYS                      1
#define SYS_LIGHTWEIGHT_PROT        0               /* session_lock() is around everything */
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0
#define LWIP_STATS                  0
#define LWIP_SINGLE_NETIF           1
#define LWIP_NETIF_TX_SINGLE_PBUF   1

#define LWIP_IPV4                   0
#define LWIP_ARP                    0
#define LWIP_ETHERNET               1
#define LWIP_RAW                    0
#define LWIP_DNS                    0
#define LWIP_IPV6                   1
#define LWIP_IPV6_NUM_ADDRESSES     1
#define LWIP_IPV6_FRAG              0               /* the cable takes whole packets; pieces of packets are dropped */
#define LWIP_IPV6_REASS             0
#define LWIP_IPV6_AUTOCONFIG        0               /* no other address than fe80::, whatever a router says */
#define LWIP_IPV6_SEND_ROUTER_SOLICIT 0
#define LWIP_IPV6_DHCP6             0
#define LWIP_ND6_ALLOW_RA_UPDATES   0
#define LWIP_ND6_NUM_NEIGHBORS      4
#define LWIP_ND6_NUM_DESTINATIONS   8
#define LWIP_ND6_NUM_PREFIXES       1
#define LWIP_ND6_NUM_ROUTERS        1
#define LWIP_MULTICAST_TX_OPTIONS   1

/* Memory: fixed numbers of everything that comes in, malloc for what goes out */
#define MEM_LIBC_MALLOC             1
#define MEM_ALIGNMENT               8
#ifndef MEMP_MEM_MALLOC                             /* 1 when fuzzing: the sanitizer sees each piece then */
#define MEMP_MEM_MALLOC             0
#endif
#define ETH_PAD_SIZE                2
#define PBUF_POOL_SIZE              512             /* each takes the longest frame */
#define MEMP_NUM_TCP_PCB            24
#define MEMP_NUM_TCP_PCB_LISTEN     6
#define MEMP_NUM_UDP_PCB            8
#define MEMP_NUM_TCP_SEG            1024
#define MEMP_NUM_ND6_QUEUE          64
#define MEMP_NUM_MLD6_GROUP         8

#define TCP_MSS                     1440            /* 1500 less the headers of IPv6 and TCP */
#define LWIP_WND_SCALE              1
#define TCP_RCV_SCALE               3
#define TCP_WND                     (256 * 1024)    /* a big picture on its way */
#define TCP_SND_BUF                 (64 * 1024)
#define TCP_OOSEQ_MAX_BYTES         TCP_WND
#define TCP_OOSEQ_MAX_PBUFS         256
#define TCP_LISTEN_BACKLOG          1
#define LWIP_TCP_RTO_TIME           1000
#define TCP_MSL                     1000            /* nothing stays under way for longer on a cable */
#endif
