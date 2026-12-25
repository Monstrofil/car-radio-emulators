/*
 * The radio's OTG controller, a dual role core by Mentor in the OMAP3730, driven through its registers: musb.c. The endpoints of
 * the device role are the port_ functions of usb.h. Who may have the controller, and its interrupt: port_qnx.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CP_MUSB_H
#define CP_MUSB_H
#include "usb.h"

/* From one thread, which may wait: */
void musb_open(volatile void *registers);           /* takes the controller, in no role */
void musb_close(void);                              /* silent, without VBUS, as the stock driver leaves it. Also without musb_open() */
bool musb_host(int *vendor, int *product);          /* becomes the host, waits for a device and gives it an address */
int musb_request(const uint8_t setup[8], uint8_t *data, bool leaves);   /* as host: bytes that came, or -1. @leaves: the device wants
                                                       to be the host after it */
bool musb_device(void);                             /* becomes the device, also from the host's role */

void musb_interrupt(void);                          /* from the interrupt's thread: does all that is due */
bool musb_report(void);                             /* from port_poll(): what happened, to role.c and gadget.c. True: call it again */
#endif
