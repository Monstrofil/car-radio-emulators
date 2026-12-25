/*
 * Binary property lists ("bplist00"), the bodies of the control connection. The format is described in Apple's open
 * CoreFoundation (CFBinaryPList.c); no code is from there.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   "bplist00", objects, a table with the objects' places, 32 bytes at the end that say where the table is
 *   object: a byte with kind and size, then data or the numbers of the members
 */
#include <stdlib.h>
#include <string.h>
#include "cp.h"

enum { DEPTH = 12, NODES = 8192, TAIL = 32, BYTES = 8 << 20 };

/* ---- the tree ---- */

static Plist *node(int kind)
{
    Plist *p = calloc(1, sizeof(*p));

    if (!p) {
        abort();
    }
    p->kind = kind;
    return p;
}

static char *copy(const void *data, int size)
{
    char *c = malloc(size + 1);

    if (!c) {
        abort();
    }
    memcpy(c, data, size);
    c[size] = 0;
    return c;
}

void plist_free(Plist *p)
{
    while (p) {
        Plist *next = p->next;
        plist_free(p->first);
        free(p->text);
        free(p->key);
        free(p);
        p = next;
    }
}

Plist *plist_dict(void) { return node(P_DICT); }
Plist *plist_array(void) { return node(P_ARRAY); }

Plist *plist_add(Plist *to, const char *key, Plist *member)
{
    if (key) {
        member->key = copy(key, strlen(key));
    }
    if (to->last) {
        to->last->next = member;
    } else {
        to->first = member;
    }
    to->last = member;
    return member;
}

Plist *plist_int(Plist *to, const char *key, int64_t v)
{
    Plist *p = plist_add(to, key, node(P_INT));
    p->number = v;
    return p;
}

Plist *plist_bool(Plist *to, const char *key, bool v)
{
    Plist *p = plist_add(to, key, node(P_BOOL));
    p->number = v;
    return p;
}

Plist *plist_data(Plist *to, const char *key, const void *v, int size)
{
    Plist *p = plist_add(to, key, node(P_DATA));
    p->text = copy(v, size);
    p->size = size;
    return p;
}

Plist *plist_text(Plist *to, const char *key, const char *v)
{
    Plist *p = plist_data(to, key, v, strlen(v));
    p->kind = P_TEXT;
    return p;
}

const Plist *plist_get(const Plist *p, const char *key)
{
    if (p && p->kind == P_DICT) {
        for (p = p->first; p; p = p->next) {
            if (!strcmp(p->key, key)) {
                return p;
            }
        }
    }
    return NULL;
}

int64_t plist_get_int(const Plist *p, const char *key, int64_t otherwise)
{
    p = plist_get(p, key);
    return p && (p->kind == P_INT || p->kind == P_BOOL) ? p->number : otherwise;
}

const char *plist_get_text(const Plist *p, const char *key)
{
    p = plist_get(p, key);
    return p && p->kind == P_TEXT ? p->text : "";
}

/* ---- reading ---- */

typedef struct In { const uint8_t *data; int size, objects, table, place, ref, nodes; int64_t bytes; } In;

static uint64_t number(const uint8_t *p, int size)
{
    uint64_t v = 0;
    while (size-- > 0) {
        v = v << 8 | *p++;
    }
    return v;
}

static char *from_utf16(const uint8_t *p, int count, int *size)
{
    char *text = malloc(3 * count + 1), *out = text;

    if (!text) {
        abort();
    }
    for (int i = 0; i < count; i++) {
        uint32_t c = p[2 * i] << 8 | p[2 * i + 1];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < count && (p[2 * i + 2] & 0xfc) == 0xdc) {
            c = 0x10000 + ((c & 0x3ff) << 10) + ((p[2 * i + 2] & 3) << 8 | p[2 * i + 3]);
            i++;
        }
        if (c < 0x80) {
            *out++ = c;
        } else {
            if (c >= 0x10000) {
                *out++ = 0xf0 | c >> 18;
                *out++ = 0x80 | (c >> 12 & 0x3f);
            } else if (c >= 0x800) {
                *out++ = 0xe0 | c >> 12;
            }
            *out++ = c >= 0x800 ? 0x80 | (c >> 6 & 0x3f) : 0xc0 | c >> 6;
            *out++ = 0x80 | (c & 0x3f);
        }
    }
    *out = 0;
    *size = out - text;
    return text;
}

static Plist *read_object(In *in, uint64_t index, int depth)
{
    uint64_t at, count;
    int kind;
    Plist *p;

    /* A list may name an object many times, also itself: so depth, number and size of all are limited */
    if (index >= (uint64_t)in->objects || depth > DEPTH || ++in->nodes > NODES) {
        return NULL;
    }
    at = number(in->data + in->table + index * in->place, in->place);
    if (at < 8 || at >= (uint64_t)in->table) {
        return NULL;
    }
    kind = in->data[at] >> 4;
    count = in->data[at++] & 15;
    if (kind == 1 || kind == 2 || kind == 3) {
        int size = 1 << (count & 7);
        if (count > 4 || size > in->table - (int)at) {
            return NULL;
        }
        if (kind == 1) {
            p = node(P_INT);
            p->number = size > 8 ? number(in->data + at + 8, 8) : number(in->data + at, size);
        } else {
            union { uint32_t i; float f; } small;
            union { uint64_t i; double f; } large;
            p = node(P_REAL);
            small.i = large.i = number(in->data + at, size);
            p->real = size == 4 ? small.f : size == 8 ? large.f : 0;
        }
        return p;
    }
    if (kind == 0 && (!count || count == 8 || count == 9)) {     /* nothing counts as "no" */
        p = node(P_BOOL);
        p->number = count == 9;
        return p;
    }
    if (kind == 8 && (int64_t)count + 1 <= in->table - (int)at) {
        p = node(P_INT);
        p->number = number(in->data + at, count + 1);
        return p;
    }
    if (kind < 4 || kind == 7 || kind == 8 || kind == 9 || kind == 11 || kind > 13) {
        return NULL;
    }
    if (count == 15) {                              /* the size follows as an object */
        int size;
        if (at >= (uint64_t)in->table || in->data[at] >> 4 != 1 || (in->data[at] & 15) > 3) {
            return NULL;
        }
        size = 1 << (in->data[at++] & 15);
        if (size > in->table - (int)at) {
            return NULL;
        }
        count = number(in->data + at, size);
        at += size;
    }
    if (count > (uint64_t)in->table - at || (in->bytes += count) > BYTES) {
        return NULL;
    }
    if (kind == 4 || kind == 5) {
        p = node(kind == 4 ? P_DATA : P_TEXT);
        p->text = copy(in->data + at, count);
        p->size = count;
        return p;
    }
    if (kind == 6) {
        if (2 * count > (uint64_t)in->table - at) {
            return NULL;
        }
        p = node(P_TEXT);
        p->text = from_utf16(in->data + at, count, &p->size);
        return p;
    }
    if (count * in->ref * (kind == 13 ? 2 : 1) > (uint64_t)in->table - at) {
        return NULL;
    }
    p = node(kind == 13 ? P_DICT : P_ARRAY);
    for (uint64_t i = 0; i < count; i++) {
        Plist *key = NULL, *member;
        if (kind == 13) {
            key = read_object(in, number(in->data + at + i * in->ref, in->ref), DEPTH);
            if (!key || key->kind != P_TEXT) {
                plist_free(key);
                plist_free(p);
                return NULL;
            }
        }
        member = read_object(in, number(in->data + at + (kind == 13 ? count + i : i) * in->ref, in->ref), depth + 1);
        if (!member) {
            plist_free(key);
            plist_free(p);
            return NULL;
        }
        plist_add(p, key ? key->text : NULL, member);
        plist_free(key);
    }
    return p;
}

Plist *plist_read(const uint8_t *data, int size)
{
    In in = { data, size, 0, 0, 0, 0, 0, 0 };
    const uint8_t *tail;
    uint64_t objects, top, table;

    if (size < 8 + TAIL || memcmp(data, "bplist0", 7)) {
        return NULL;
    }
    tail = data + size - TAIL;
    in.place = tail[6];
    in.ref = tail[7];
    objects = number(tail + 8, 8);
    top = number(tail + 16, 8);
    table = number(tail + 24, 8);
    if (!in.place || in.place > 8 || !in.ref || in.ref > 8 || table < 9 || table > (uint64_t)(size - TAIL) ||
        objects > (size - TAIL - table) / in.place) {
        return NULL;
    }
    in.objects = objects;
    in.table = table;
    return read_object(&in, top, 0);
}

/* ---- writing ---- */

typedef struct Out { uint8_t *data; int size, room; int *places, count, objects; } Out;

static void put(Out *o, const void *data, int size)
{
    if (o->size + size > o->room) {
        o->room = 2 * (o->size + size) + 256;
        if (!(o->data = realloc(o->data, o->room))) {
            abort();
        }
    }
    memcpy(o->data + o->size, data, size);
    o->size += size;
}

static void put_number(Out *o, uint64_t v, int size)
{
    uint8_t b[8];
    for (int i = 0; i < size; i++) {
        b[i] = v >> 8 * (size - 1 - i);
    }
    put(o, b, size);
}

static void put_int(Out *o, int64_t v)
{
    int log = v < 0 || v > 0xffffffffLL ? 3 : v > 0xffff ? 2 : v > 0xff ? 1 : 0;
    put_number(o, 0x10 | log, 1);
    put_number(o, v, 1 << log);
}

static void put_head(Out *o, int kind, int count)
{
    put_number(o, kind << 4 | (count < 15 ? count : 15), 1);
    if (count >= 15) {
        put_int(o, count);
    }
}

static int count_all(const Plist *p)
{
    int n = 1;
    for (const Plist *m = p->first; m; m = m->next) {
        n += count_all(m) + (p->kind == P_DICT);
    }
    return n;
}

static void put_text(Out *o, const char *text, int size)
{
    int wide = 0, count = 0;

    for (int i = 0; i < size; i++) {
        wide |= text[i] & 0x80;
        count += (text[i] & 0xc0) != 0x80;
    }
    if (!wide) {
        put_head(o, 5, size);
        put(o, text, size);
        return;
    }
    put_head(o, 6, count);
    for (int i = 0; i < size; ) {                   /* our own texts, up to 3 bytes for a letter */
        uint8_t c = text[i++];
        int more = c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0, v = more == 2 ? c & 15 : more ? c & 31 : c;
        for (; more-- > 0 && i < size; ) {
            v = v << 6 | (text[i++] & 0x3f);
        }
        put_number(o, v, 2);
    }
}

/* Numbers have 2 bytes. Members first: the number of the object written */
static int put_object(Out *o, const Plist *p)
{
    int refs[2 * 256], n = 0, count = 0;

    for (const Plist *m = p->first; m; m = m->next) {
        count++;
    }
    if (count > 256) {
        abort();                                    /* only our own, short lists are made here */
    }
    if (p->kind == P_DICT) {
        for (const Plist *m = p->first; m; m = m->next) {
            o->places[o->count] = o->size;
            refs[n++] = o->count++;
            put_text(o, m->key, strlen(m->key));
        }
    }
    for (const Plist *m = p->first; m; m = m->next) {
        refs[n++] = put_object(o, m);
    }
    o->places[o->count] = o->size;
    if (p->kind == P_BOOL) {
        put_number(o, p->number ? 9 : 8, 1);
    } else if (p->kind == P_INT) {
        put_int(o, p->number);
    } else if (p->kind == P_REAL) {
        union { double f; uint64_t i; } v = { p->real };
        put_number(o, 0x23, 1);
        put_number(o, v.i, 8);
    } else if (p->kind == P_TEXT) {
        put_text(o, p->text, p->size);
    } else if (p->kind == P_DATA) {
        put_head(o, 4, p->size);
        put(o, p->text, p->size);
    } else {
        put_head(o, p->kind == P_DICT ? 13 : 10, count);
        for (int i = 0; i < n; i++) {
            put_number(o, refs[i], 2);
        }
    }
    return o->count++;
}

int plist_write(const Plist *p, uint8_t **data)
{
    Out o = { NULL, 0, 0, NULL, 0, count_all(p) };
    int top, table;

    if (o.objects > 0xffff || !(o.places = calloc(o.objects, sizeof(int)))) {
        return 0;
    }
    put(&o, "bplist00", 8);
    top = put_object(&o, p);
    table = o.size;
    for (int i = 0; i < o.count; i++) {
        put_number(&o, o.places[i], 4);
    }
    put(&o, "\0\0\0\0\0\0\4\2", 8);
    put_number(&o, o.count, 8);
    put_number(&o, top, 8);
    put_number(&o, table, 8);
    free(o.places);
    *data = o.data;
    return o.size;
}
