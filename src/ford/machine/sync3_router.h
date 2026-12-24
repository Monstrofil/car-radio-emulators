/*
 * The router behind the virtual access point: see sync3_router.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SYNC3_ROUTER_H
#define SYNC3_ROUTER_H

#define ROUTER_FRAME_MAX    1514

/*
 * Gives the router one Ethernet frame. Its answer goes to `answer`, which holds
 * ROUTER_FRAME_MAX bytes; returns the answer's length, 0 for none.
 */
int sync3_router_receive(const uint8_t *mac, const uint8_t *frame, int len,
                         uint8_t *answer);

#endif
