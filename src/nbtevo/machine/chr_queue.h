/*
 * Whole messages to the program at the other end of a character device, without
 * ever waiting for it.
 *
 * The devices run under QEMU's main lock. A write that waits there for a program
 * that does not read, because it waits for QEMU itself, stops both for good. So
 * a message is written as far as it goes at once; the rest follows when the
 * program reads. A message for which there is no room is dropped as a whole, so
 * that the program never sees a part of one.
 *
 * From the VP4R machine (emu/vp4r/machine), which may have a newer one; it has no
 * counterpart among the devices that this machine shares.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_CHR_QUEUE_H
#define HW_ARM_CHR_QUEUE_H

#include "chardev/char-fe.h"

typedef struct ChrQueue {
    CharBackend *chr;
    const char *name;           /* for the log */
    size_t limit, used;         /* bytes, headers included */
    GQueue messages;
    size_t sent;                /* of the first one */
    guint watch;
    unsigned dropped;           /* since there was room last */
} ChrQueue;

/* @limit: most bytes that wait. Of the device's realize. */
void chr_queue_init(ChrQueue *q, CharBackend *chr, const char *name,
                    size_t limit);
/* @header and @data are one message. False: dropped, and logged once */
bool chr_queue_send(ChrQueue *q, const void *header, size_t header_length,
                    const void *data, size_t length);
/*
 * The device was reset: forget what waits, but finish a message of which the
 * program has a part already.
 */
void chr_queue_reset(ChrQueue *q);
/* The program has gone (CHR_EVENT_CLOSED): the next one starts afresh. */
void chr_queue_closed(ChrQueue *q);
/* For unrealize. What waits is not part of a snapshot. */
void chr_queue_destroy(ChrQueue *q);

#endif
