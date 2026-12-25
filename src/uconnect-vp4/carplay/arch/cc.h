/*
 * What lwIP wants to know of the machine and the compiler. See ../net_usb.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CP_ARCH_CC_H
#define CP_ARCH_CC_H
unsigned lwip_random(void);
void lwip_broken(const char *what) __attribute__((noreturn));

#define LWIP_RAND() lwip_random()
#define LWIP_PLATFORM_ASSERT(what) lwip_broken(what)
#define LWIP_PLATFORM_DIAG(what) do { } while (0)
#endif
