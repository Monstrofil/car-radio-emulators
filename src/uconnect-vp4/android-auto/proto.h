/*
 * Protocol buffers, as far as Android Auto needs them, and the phone's texts. What is read here comes from outside:
 * nothing is believed.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROTO_H
#define PROTO_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct Out { uint8_t data[1024]; int size; } Out;

static inline void put(Out *o, const void *data, int size)
{
    if (size > (int)sizeof(o->data) - o->size) {
        abort();                                    /* only our own, short messages are made here */
    }
    memcpy(o->data + o->size, data, size);
    o->size += size;
}

static inline void put_varint(Out *o, uint64_t v)
{
    do {
        uint8_t b = (v & 0x7f) | (v > 0x7f ? 0x80 : 0);
        put(o, &b, 1);
    } while (v >>= 7);
}

static inline void put_number(Out *o, int field, uint64_t v)
{
    put_varint(o, field << 3);
    put_varint(o, v);
}

static inline void put_bytes(Out *o, int field, const void *data, int size)
{
    put_varint(o, field << 3 | 2);
    put_varint(o, size);
    put(o, data, size);
}

static inline void put_text(Out *o, int field, const char *text) { put_bytes(o, field, text, strlen(text)); }
static inline void put_message(Out *o, int field, const Out *m) { put_bytes(o, field, m->data, m->size); }

typedef struct In { const uint8_t *at, *end; } In;

static inline bool get_varint(In *in, uint64_t *v)
{
    *v = 0;
    for (int shift = 0; in->at < in->end && shift < 64; shift += 7) {
        uint8_t b = *in->at++;
        *v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            return true;
        }
    }
    return false;
}

/* The next field: its number, 0 at the end or if it makes no sense. A nested message or text goes to @part */
static inline int get_field(In *in, uint64_t *v, In *part)
{
    uint64_t tag;

    *v = 0;
    part->at = part->end = NULL;
    if (!get_varint(in, &tag)) {
        return 0;
    }
    switch (tag & 7) {
    case 0:
        return get_varint(in, v) ? tag >> 3 : 0;
    case 1:
    case 5: {
        int size = (tag & 7) == 1 ? 8 : 4;
        if (in->end - in->at < size) {
            return 0;
        }
        in->at += size;
        return tag >> 3;
    }
    case 2:
        if (!get_varint(in, v) || *v > (uint64_t)(in->end - in->at)) {
            return 0;
        }
        part->at = in->at;
        part->end = in->at += *v;
        return tag >> 3;
    }
    return 0;
}

static inline uint64_t field(In in, int number, uint64_t otherwise)
{
    uint64_t v;
    In part;

    for (int f; (f = get_field(&in, &v, &part)); ) {
        if (f == number) {
            return v;
        }
    }
    return otherwise;
}

/* The text of a nested field, for one line of at most @room bytes with its end. What is not UTF-8 becomes "?", control
   characters a space; marks that only turn or join the letters around them go. No character is cut in the middle */
static inline void get_text(In in, char *to, int room)
{
    int size = 0;

    while (in.at < in.end) {
        static const uint32_t least[] = { 0, 0, 0x80, 0x800, 0x10000 };
        uint32_t c = *in.at++;
        int n = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
        uint8_t raw[4] = { c };

        if (n > 1) {
            c &= 0x7f >> n;
            for (int i = 1; i < n; i++) {
                if (in.end - in.at < i || (in.at[i - 1] & 0xc0) != 0x80) {
                    n = 0;
                    break;
                }
                raw[i] = in.at[i - 1];
                c = c << 6 | (raw[i] & 0x3f);
            }
            if (n && (c < least[n] || c > 0x10ffff || (c >= 0xd800 && c < 0xe000))) {
                n = 0;
            }
            in.at += n ? n - 1 : 0;
        }
        if (!n) {
            raw[0] = '?';
            n = 1;
        } else if (c < 0x20 || (c >= 0x7f && c < 0xa0) || c == 0x2028 || c == 0x2029) {
            raw[0] = ' ';
            n = 1;
        } else if ((c >= 0x200b && c <= 0x200f) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff) {
            continue;
        }
        if (size + n >= room) {
            break;
        }
        memcpy(to + size, raw, n);
        size += n;
    }
    to[size] = 0;
}

#endif
