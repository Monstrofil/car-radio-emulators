/*
 * Binary BCH encoder for the i.MX6 BCH unit.
 *
 * Field polynomials 0x201b (m = 13) and 0x4443 (m = 14), message and parity
 * least significant bit first: the convention that Freescale's own flashing
 * tools use when they compute the parity of this unit in software.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "bch_ecc.h"

#define MAX_T     40
#define MAX_WORDS ((14 * MAX_T + 31) / 32)

struct BchCode {
    unsigned m, t, bits, words;
    uint32_t table[256][MAX_WORDS]; /* remainder, highest power first */
    BchCode *next;
};

static uint8_t reverse8(uint8_t b)
{
    b = (b & 0xf0) >> 4 | (b & 0x0f) << 4;
    b = (b & 0xcc) >> 2 | (b & 0x33) << 2;
    return (b & 0xaa) >> 1 | (b & 0x55) << 1;
}

static void shift_left(uint32_t *r, unsigned words, unsigned n)
{
    for (unsigned i = 0; i < words; i++) {
        r[i] = r[i] << n | (i + 1 < words ? r[i + 1] >> (32 - n) : 0);
    }
}

static BchCode *make_code(unsigned m, unsigned t)
{
    unsigned n = (1u << m) - 1, prim = m == 13 ? 0x201b : 0x4443;
    g_autofree uint16_t *exp = g_new(uint16_t, 2 * n);
    g_autofree uint16_t *log = g_new0(uint16_t, n + 1);
    g_autofree uint8_t *seen = g_new0(uint8_t, n);
    uint16_t g[14 * MAX_T + 1] = { 1 };     /* g[i]: coefficient of x^i */
    uint32_t gen[MAX_WORDS] = { 0 };
    unsigned deg = 0, x = 1;
    BchCode *c = g_new0(BchCode, 1);

    for (unsigned i = 0; i < n; i++) {
        exp[i] = exp[i + n] = x;
        log[x] = i;
        x <<= 1;
        if (x & (1u << m)) {
            x ^= prim;
        }
    }
    /* product of (x - a^i) over the conjugates of a^1, a^3, ... */
    for (unsigned i = 1; i < 2 * t; i += 2) {
        for (unsigned r = i; !seen[r]; r = r * 2 % n) {
            seen[r] = 1;
            g[++deg] = 1;
            for (unsigned k = deg - 1; k > 0; k--) {
                g[k] = g[k - 1] ^ (g[k] ? exp[log[g[k]] + r] : 0);
            }
            g[0] = exp[log[g[0]] + r];
        }
    }
    c->m = m;
    c->t = t;
    c->bits = deg;
    c->words = DIV_ROUND_UP(deg, 32);
    for (unsigned i = 0; i < deg; i++) {    /* without the leading term */
        if (g[i]) {
            unsigned pos = deg - 1 - i;
            gen[pos / 32] |= 0x80000000u >> (pos % 32);
        }
    }
    for (unsigned b = 0; b < 256; b++) {
        uint32_t *r = c->table[b];

        r[0] = b << 24;
        for (unsigned k = 0; k < 8; k++) {
            bool top = r[0] >> 31;

            shift_left(r, c->words, 1);
            if (top) {
                for (unsigned w = 0; w < c->words; w++) {
                    r[w] ^= gen[w];
                }
            }
        }
    }
    return c;
}

const BchCode *bch_code(unsigned m, unsigned t)
{
    static BchCode *codes;

    assert((m == 13 || m == 14) && t > 0 && t <= MAX_T);
    for (BchCode *c = codes; c; c = c->next) {
        if (c->m == m && c->t == t) {
            return c;
        }
    }
    BchCode *c = make_code(m, t);
    c->next = codes;
    codes = c;
    return c;
}

unsigned bch_parity_bits(const BchCode *c)
{
    return c->bits;
}

void bch_encode(const BchCode *c, const uint8_t *msg, size_t len,
                uint8_t *parity)
{
    uint32_t r[MAX_WORDS] = { 0 };
    unsigned bytes = DIV_ROUND_UP(c->bits, 8);

    while (len--) {
        const uint32_t *t = c->table[r[0] >> 24 ^ reverse8(*msg++)];

        shift_left(r, c->words, 8);
        for (unsigned w = 0; w < c->words; w++) {
            r[w] ^= t[w];
        }
    }
    for (unsigned i = 0; i < bytes; i++) {
        parity[i] = reverse8(r[i / 4] >> (24 - 8 * (i % 4)));
    }
}
