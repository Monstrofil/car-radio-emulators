/*
 * Ethernet frames in the blocks of a USB network card: USB-IF, "Network Control Model Devices", revision 1.0, chapter 3.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   header (12):  "NCMH", its size (2), number (2), size of the block (2), where the first table is (2)
 *   table:        "NCM0", its size (2), where the next one is or 0 (2), then for each frame: where (2), size (2); at last 0, 0
 *
 * All numbers little endian, tables at multiples of 4. Only blocks with 16-bit numbers and frames without a checksum, as the
 * iPhones choose it that others recorded (../CARPLAY.md).
 */
#include <string.h>
#include "usb.h"

enum { HEADER = 12, TABLE = 8, ENTRY = 4 };

static int get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static void put16(uint8_t *p, int v) { p[0] = v; p[1] = v >> 8; }

/*
 * All of it is checked before the first frame goes out. Tables may be anywhere and in any order; so that a block cannot make us
 * work for longer than its size is worth, all its frames together may not be larger than it.
 */
int ncm_read(const uint8_t *block, int size, void (*frame)(const uint8_t *, int))
{
    int whole, count = 0, total = 0, tables;

    if (size < HEADER || memcmp(block, "NCMH", 4) || get16(block + 4) != HEADER) {
        return -1;
    }
    whole = get16(block + 8) ? get16(block + 8) : size;     /* 0: the transfer's end is the block's */
    if (whole < HEADER || whole > size) {           /* more may have come: a byte in place of an empty packet */
        return -1;
    }
    for (int pass = 0; pass < 2; pass++) {
        tables = 0;                                 /* a row of tables may bite its own tail */
        for (int at = get16(block + 10); at; at = get16(block + at + 6)) {
            int length, i = TABLE;
            if (at & 3 || at < HEADER || at > whole - TABLE - 2 * ENTRY || memcmp(block + at, "NCM0", 4)) {
                return -1;
            }
            length = get16(block + at + 4);
            if (length < TABLE + 2 * ENTRY || length & 3 || length > whole - at || ++tables > NCM_BLOCK / 16) {
                return -1;
            }
            for (; i < length; i += ENTRY) {
                int from = get16(block + at + i), n = get16(block + at + i + 2);
                if (!from || !n) {
                    break;                          /* the end of the table; what is behind it means nothing */
                }
                if (pass) {
                    frame(block + from, n);
                } else if (from < HEADER || n < FRAME_MIN || n > FRAME_MAX || n > whole - from || (total += n) > whole) {
                    return -1;
                } else {
                    count++;
                }
            }
            if (i >= length) {
                return -1;                          /* a table without its end */
            }
        }
    }
    return count;
}

void ncm_begin(NcmBlock *b)
{
    b->size = HEADER;
    b->count = 0;
}

bool ncm_add(NcmBlock *b, const uint8_t *frame, int size, int room)
{
    int at = (b->size + 3) & ~3, table = TABLE + ENTRY * (b->count + 2);

    if (b->count == NCM_FRAMES || size < FRAME_MIN || size > FRAME_MAX || room > NCM_BLOCK ||
        ((at + size + 3) & ~3) + table > room) {
        return false;
    }
    memset(b->data + b->size, 0, at - b->size);
    memcpy(b->data + at, frame, size);
    b->frame[b->count].at = at;
    b->frame[b->count++].size = size;
    b->size = at + size;
    return true;
}

/* The table is behind the frames */
int ncm_end(NcmBlock *b, int number)
{
    int at = (b->size + 3) & ~3, table = TABLE + ENTRY * (b->count + 1);
    uint8_t *t = b->data + at;

    memset(b->data + b->size, 0, at + table - b->size);
    memcpy(b->data, "NCMH", 4);
    put16(b->data + 4, HEADER);
    put16(b->data + 6, number);
    put16(b->data + 8, at + table);
    put16(b->data + 10, at);
    memcpy(t, "NCM0", 4);
    put16(t + 4, table);
    put16(t + 6, 0);
    for (int i = 0; i < b->count; i++) {
        put16(t + TABLE + ENTRY * i, b->frame[i].at);
        put16(t + TABLE + ENTRY * i + 2, b->frame[i].size);
    }
    return b->size = at + table;
}
