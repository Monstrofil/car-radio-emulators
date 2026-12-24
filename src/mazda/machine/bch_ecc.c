/*
 * Binary BCH encoder and decoder for the i.MX6 BCH unit.
 *
 * Message and parity go least significant bit first, and the field polynomial
 * for m = 13 is 0x201b: so does Freescale's flashing tool (imx-kobs) when it
 * computes the parity of this unit in software. It has no case with m = 14.
 * 0x4443 there is not confirmed by a source that we could read.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "bch_ecc.h"

#define MAX_T     40
#define MAX_WORDS ((14 * MAX_T + 31) / 32)

/* GF(2^m): a^i, for i up to twice the order, and the logarithm */
typedef struct {
    uint16_t exp[2 << 14], log[1 << 14];
} Field;

struct BchCode {
    unsigned m, t, bits, words;
    const Field *f;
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

static const Field *field(unsigned m)
{
    static Field *fields[2];
    Field **f = &fields[m - 13];

    if (!*f) {
        unsigned n = (1u << m) - 1, prim = m == 13 ? 0x201b : 0x4443, x = 1;

        *f = g_new0(Field, 1);
        for (unsigned i = 0; i < n; i++) {
            (*f)->exp[i] = (*f)->exp[i + n] = x;
            (*f)->log[x] = i;
            x <<= 1;
            if (x & (1u << m)) {
                x ^= prim;
            }
        }
    }
    return *f;
}

static BchCode *make_code(unsigned m, unsigned t)
{
    unsigned n = (1u << m) - 1;
    const Field *f = field(m);
    const uint16_t *exp = f->exp, *log = f->log;
    g_autofree uint8_t *seen = g_new0(uint8_t, n);
    uint16_t g[14 * MAX_T + 1] = { 1 };     /* g[i]: coefficient of x^i */
    uint32_t gen[MAX_WORDS] = { 0 };
    unsigned deg = 0;
    BchCode *c = g_new0(BchCode, 1);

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
    c->f = f;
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

/* The remainder of message * x^bits, highest power first */
static void divide(const BchCode *c, const uint8_t *msg, size_t len,
                   uint32_t *r)
{
    unsigned words = c->words;

    memset(r, 0, (MAX_WORDS + 1) * sizeof(*r));
    while (len--) {
        const uint32_t *t = c->table[r[0] >> 24 ^ reverse8(*msg++)];

        for (unsigned w = 0; w < words; w++) {
            r[w] = (r[w] << 8 | r[w + 1] >> 24) ^ t[w];
        }
    }
}

void bch_encode(const BchCode *c, const uint8_t *msg, size_t len,
                uint8_t *parity)
{
    uint32_t r[MAX_WORDS + 1];

    divide(c, msg, len, r);
    for (unsigned i = 0; i < DIV_ROUND_UP(c->bits, 8); i++) {
        parity[i] = reverse8(r[i / 4] >> (24 - 8 * (i % 4)));
    }
}

static unsigned mul(const Field *f, unsigned a, unsigned b)
{
    return a && b ? f->exp[f->log[a] + f->log[b]] : 0;
}

/*
 * Berlekamp-Massey: the shortest polynomial sigma, sigma[0] = 1, that generates
 * the syndromes s[1] to s[2t]. Its roots are the inverses of the places of the
 * errors. In a binary code every second discrepancy is zero.
 */
static unsigned locator(const BchCode *c, const uint16_t *s, uint16_t *sigma)
{
    const Field *f = c->f;
    unsigned n = (1u << c->m) - 1, deg = 0, gap = 1, last = 1;
    uint16_t prev[2 * MAX_T + 2] = { 1 }, old[2 * MAX_T + 2];

    memset(sigma, 0, sizeof(old));
    sigma[0] = 1;
    for (unsigned k = 0; k < 2 * c->t; k += 2) {
        unsigned d = s[k + 1], scale;

        for (unsigned i = 1; i <= deg; i++) {
            d ^= mul(f, sigma[i], s[k + 1 - i]);
        }
        if (!d) {
            gap += 2;
            continue;
        }
        memcpy(old, sigma, sizeof(old));
        scale = f->exp[f->log[d] + n - f->log[last]];
        for (unsigned i = 0; i + gap < ARRAY_SIZE(old); i++) {
            sigma[i + gap] ^= mul(f, scale, prev[i]);
        }
        if (2 * deg <= k) {
            deg = k + 1 - deg;
            memcpy(prev, old, sizeof(old));
            last = d;
            gap = 2;
        } else {
            gap += 2;
        }
    }
    return deg;
}

int bch_decode(const BchCode *c, uint8_t *msg, size_t len,
               const uint8_t *parity, unsigned *steps)
{
    const Field *f = c->f;
    unsigned n = (1u << c->m) - 1, total = len * 8 + c->bits, deg, found = 0;
    uint32_t r[MAX_WORDS + 1];
    uint16_t s[2 * MAX_T + 1] = { 0 }, sigma[2 * MAX_T + 2];
    uint32_t term[MAX_T], place[MAX_T];
    bool good = true;

    *steps = 0;
    /* what the received word leaves modulo the generator */
    divide(c, msg, len, r);
    for (unsigned i = 0; i < c->bits; i++) {
        unsigned power = c->bits - 1 - i;

        if ((r[i / 32] >> (31 - i % 32) ^ parity[i / 8] >> (i % 8)) & 1) {
            good = false;
            for (unsigned j = 1, e = power; j < 2 * c->t; j += 2) {
                s[j] ^= f->exp[e];
                e += 2 * power;
                e -= e >= 2 * n ? 2 * n : 0;
                e -= e >= n ? n : 0;
            }
            *steps += c->t;
        }
    }
    if (good) {
        return 0;
    }
    if (total > n) {                    /* two bits share one place */
        return -1;
    }
    for (unsigned j = 2; j <= 2 * c->t; j += 2) {
        s[j] = mul(f, s[j / 2], s[j / 2]);
    }
    deg = locator(c, s, sigma);
    *steps += c->t * c->t * 2;
    if (deg > c->t) {
        return -1;
    }
    /* Chien search: try a^-power for every bit of the shortened code */
    *steps += total * deg;
    for (unsigned j = 1; j <= deg; j++) {
        term[j - 1] = sigma[j] ? f->log[sigma[j]] : UINT32_MAX;
    }
    for (unsigned power = 0; power < total && found < deg; power++) {
        unsigned sum = 1;

        for (unsigned j = 1; j <= deg; j++) {
            uint32_t e = term[j - 1];

            if (e != UINT32_MAX) {
                sum ^= f->exp[e];
                term[j - 1] = e >= j ? e - j : e + n - j;
            }
        }
        if (!sum) {
            place[found++] = total - 1 - power;
        }
    }
    if (found < deg) {
        return -1;
    }
    for (unsigned i = 0; i < found; i++) {
        if (place[i] < len * 8) {       /* the others are in the parity */
            msg[place[i] / 8] ^= 1u << place[i] % 8;
        }
    }
    return found;
}
