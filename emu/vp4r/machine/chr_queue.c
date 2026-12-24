/*
 * Whole messages to the program at the other end of a character device, see
 * chr_queue.h.
 *
 * Copyright (c) 2026 vp4r project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "chr_queue.h"

#define MESSAGES_MAX 1024       /* for those who ask chr_queue_has_room() */

static void drop_first(ChrQueue *q)
{
    GByteArray *message = g_queue_pop_head(&q->messages);

    q->used -= message->len;
    q->sent = 0;
    g_byte_array_unref(message);
}

static gboolean chr_queue_ready(void *do_not_use, GIOCondition condition,
                                void *opaque);

static void chr_queue_write(ChrQueue *q)
{
    while (!g_queue_is_empty(&q->messages)) {
        GByteArray *message = g_queue_peek_head(&q->messages);
        int n = qemu_chr_fe_write(q->chr, message->data + q->sent,
                                  message->len - q->sent);

        if (n > 0) {
            q->sent += n;
            if (q->sent == message->len) {
                drop_first(q);
                if (q->sent_some) {
                    q->sent_some(q->opaque);
                }
            }
            continue;
        }
        if (n < 0 && errno != EAGAIN) {         /* the reader has gone */
            chr_queue_closed(q);
            return;
        }
        if (!q->watch) {
            q->watch = qemu_chr_fe_add_watch(q->chr, G_IO_OUT | G_IO_HUP,
                                             chr_queue_ready, q);
        }
        if (!q->watch) {        /* nobody will say when it can go on */
            chr_queue_closed(q);
        }
        return;
    }
    if (q->dropped) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: %u messages were dropped\n",
                      q->name, q->dropped);
        q->dropped = 0;
    }
}

static gboolean chr_queue_ready(void *do_not_use, GIOCondition condition,
                                void *opaque)
{
    ChrQueue *q = opaque;

    q->watch = 0;
    chr_queue_write(q);
    return G_SOURCE_REMOVE;
}

bool chr_queue_send(ChrQueue *q, const void *header, size_t header_length,
                    const void *data, size_t length)
{
    size_t size = header_length + length;
    GByteArray *message;

    if (!size) {
        return true;
    }
    if (size > q->limit - q->used) {
        if (!q->dropped++) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "%s: the program does not read, message dropped\n",
                          q->name);
        }
        return false;
    }
    message = g_byte_array_sized_new(size);
    g_byte_array_append(message, header, header_length);
    g_byte_array_append(message, data, length);
    g_queue_push_tail(&q->messages, message);
    q->used += size;
    if (!q->watch) {
        chr_queue_write(q);
    }
    return true;
}

bool chr_queue_has_room(const ChrQueue *q, size_t size)
{
    return size <= q->limit - q->used &&
           g_queue_get_length((GQueue *)&q->messages) < MESSAGES_MAX;
}

void chr_queue_reset(ChrQueue *q)
{
    while (g_queue_get_length(&q->messages) > (q->sent ? 1 : 0)) {
        GByteArray *message = g_queue_pop_tail(&q->messages);

        q->used -= message->len;
        g_byte_array_unref(message);
    }
}

void chr_queue_closed(ChrQueue *q)
{
    while (!g_queue_is_empty(&q->messages)) {
        drop_first(q);
    }
    q->dropped = 0;
    g_clear_handle_id(&q->watch, g_source_remove);
}

void chr_queue_init(ChrQueue *q, CharBackend *chr, const char *name,
                    size_t limit)
{
    q->chr = chr;
    q->name = name;
    q->limit = limit;
    g_queue_init(&q->messages);
}

void chr_queue_destroy(ChrQueue *q)
{
    chr_queue_closed(q);
}
