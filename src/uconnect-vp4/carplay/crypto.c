/*
 * Keys and ciphers of the control connection. SHA-1, big numbers and AES come from OpenSSL (the radio has 1.0.1); that
 * version has no Curve25519, Ed25519 and ChaCha20-Poly1305, so those come from Monocypher, in monocypher/.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdlib.h>
#include <string.h>
#include "cp.h"
#include "monocypher/monocypher.h"
#include "monocypher/monocypher-ed25519.h"

#if OPENSSL_VERSION_NUMBER < 0x10100000L
#define BN_get_rfc3526_prime_3072 get_rfc3526_prime_3072
#endif

bool random_bytes(void *data, int size) { return RAND_bytes(data, size) == 1; }

/* HKDF with SHA-512 (RFC 5869) */
void hkdf(uint8_t out[32], const uint8_t *key, int size, const char *salt, const char *info)
{
    crypto_sha512_hkdf(out, 32, key, size, (const uint8_t *)salt, strlen(salt), (const uint8_t *)info, strlen(info));
}

/* Nonces have 12 bytes: 4 zeroes, then a text of 8 or a number, little endian */
void nonce_text(uint8_t nonce[12], const char *text)
{
    memset(nonce, 0, 4);
    memcpy(nonce + 4, text, 8);
}

void nonce_number(uint8_t nonce[12], uint64_t n)
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = n >> 8 * i;
    }
}

/* ChaCha20-Poly1305 as in RFC 8439. The sealed data is 16 bytes longer */
void seal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12], const void *more, int more_size, const uint8_t *in, int size)
{
    crypto_aead_ctx c;

    crypto_aead_init_ietf(&c, key, nonce);
    crypto_aead_write(&c, out, out + size, more, more_size, in, size);
    crypto_wipe(&c, sizeof(c));
}

/* @size without the 16 bytes behind the data. @out may be @in */
bool unseal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12], const void *more, int more_size, const uint8_t *in, int size)
{
    crypto_aead_ctx c;
    bool ok;

    crypto_aead_init_ietf(&c, key, nonce);
    ok = size >= 0 && crypto_aead_read(&c, out, in + size, more, more_size, in, size) == 0;
    crypto_wipe(&c, sizeof(c));
    return ok;
}

/* ---- SRP-6a with the 3072-bit group of RFC 5054 and SHA-512, as HomeKit uses it; the side that knows the verifier ---- */

enum { WIDE = 384 };

typedef struct Part { const void *data; int size; } Part;

static void hash(uint8_t out[64], const Part *part, int count)
{
    SHA512_CTX c;

    SHA512_Init(&c);
    for (int i = 0; i < count; i++) {
        SHA512_Update(&c, part[i].data, part[i].size);
    }
    SHA512_Final(out, &c);
}
#define HASH(out, ...) hash(out, (Part[]){ __VA_ARGS__ }, sizeof((Part[]){ __VA_ARGS__ }) / sizeof(Part))

static void to_wide(uint8_t out[WIDE], const BIGNUM *n)
{
    memset(out, 0, WIDE);
    BN_bn2bin(n, out + WIDE - BN_num_bytes(n));
}

static Part without_zeroes(const uint8_t *data, int size)
{
    for (; size && !*data; data++, size--) {
    }
    return (Part){ data, size };
}

typedef struct Group { BN_CTX *c; BIGNUM *N, *g, *k; uint8_t wide_n[WIDE], wide_g[WIDE]; } Group;

static bool group_start(Group *m)
{
    uint8_t h[64];

    m->c = BN_CTX_new();
    m->N = BN_get_rfc3526_prime_3072(NULL);         /* RFC 5054 takes the one of RFC 3526, with another generator */
    m->g = BN_new();
    m->k = BN_new();
    if (!m->c || !m->N || !m->g || !m->k || !BN_set_word(m->g, 5)) {
        return false;
    }
    to_wide(m->wide_n, m->N);
    to_wide(m->wide_g, m->g);
    HASH(h, { m->wide_n, WIDE }, { m->wide_g, WIDE });
    return BN_bin2bn(h, 64, m->k) != NULL;
}

static void group_end(Group *m)
{
    BN_free(m->N);
    BN_free(m->g);
    BN_free(m->k);
    BN_CTX_free(m->c);
}

bool srp_start(Srp *s, const char *user, const char *password)
{
    Group m;
    BIGNUM *x = BN_new(), *v = BN_new(), *b = BN_new(), *n = BN_new();
    uint8_t h[64];
    bool ok = group_start(&m) && x && v && b && n;

    do {
        ok = ok && random_bytes(s->salt, sizeof(s->salt)) && random_bytes(s->secret, sizeof(s->secret));
        if (ok) {
            HASH(h, { user, strlen(user) }, { ":", 1 }, { password, strlen(password) });
            HASH(h, { s->salt, sizeof(s->salt) }, { h, 64 });
            ok = BN_bin2bn(h, 64, x) && BN_mod_exp(v, m.g, x, m.N, m.c) && BN_bin2bn(s->secret, sizeof(s->secret), b);
        }
        if (ok) {
            BN_set_flags(b, BN_FLG_CONSTTIME);
            to_wide(s->verifier, v);
            ok = BN_mod_exp(n, m.g, b, m.N, m.c) && BN_mod_mul(x, m.k, v, m.N, m.c) && BN_mod_add(n, n, x, m.N, m.c);
        }
        if (ok) {
            to_wide(s->public, n);
        }
    } while (ok && !s->public[0]);                  /* then nobody can disagree about zeroes in front */
    BN_free(x);
    BN_free(v);
    BN_clear_free(b);
    BN_free(n);
    group_end(&m);
    return ok;
}

bool srp_check(Srp *s, const char *user, const uint8_t *peer, int size, const uint8_t proof[64], uint8_t answer[64])
{
    Group m;
    BIGNUM *a = BN_bin2bn(peer, size > WIDE ? 0 : size, NULL), *v = BN_bin2bn(s->verifier, WIDE, NULL),
           *b = BN_bin2bn(s->secret, sizeof(s->secret), NULL), *u = BN_new();
    uint8_t wide_a[WIDE], h[64], mix[64], n[WIDE];
    bool ok = group_start(&m) && size <= WIDE && a && v && b && u && BN_cmp(a, m.N) < 0 && !BN_is_zero(a);

    if (ok) {
        BN_set_flags(b, BN_FLG_CONSTTIME);
        to_wide(wide_a, a);
        HASH(h, { wide_a, WIDE }, { s->public, WIDE });
        ok = BN_bin2bn(h, 64, u) && !BN_is_zero(u) && BN_mod_exp(v, v, u, m.N, m.c) && BN_mod_mul(v, v, a, m.N, m.c) &&
             BN_mod_exp(v, v, b, m.N, m.c);
    }
    if (ok) {
        to_wide(n, v);
        hash(s->key, (Part[]){ without_zeroes(n, WIDE) }, 1);
        HASH(mix, { m.wide_n, WIDE });
        HASH(h, { "\5", 1 });
        for (int i = 0; i < 64; i++) {
            mix[i] ^= h[i];
        }
        HASH(h, { user, strlen(user) });
        /* Zeroes in front count in the first proof's keys not, in the second's they do: as in Apple's HomeKitADK */
        hash(h, (Part[]){ { mix, 64 }, { h, 64 }, { s->salt, sizeof(s->salt) }, without_zeroes(wide_a, WIDE),
                          without_zeroes(s->public, WIDE), { s->key, 64 } }, 6);
        ok = CRYPTO_memcmp(h, proof, 64) == 0;
        HASH(answer, { wide_a, WIDE }, { h, 64 }, { s->key, 64 });
    }
    crypto_wipe(n, sizeof(n));
    BN_free(a);
    BN_clear_free(v);
    BN_clear_free(b);
    BN_free(u);
    group_end(&m);
    return ok;
}

/* ---- sealed blocks: length (2, little endian), that many bytes and 16 more; the length is sealed with them ---- */

enum { BLOCK = 1024, BLOCK_MAX = 0xffff, TAG = 16 };

bool sealed_send(Sealed *s, Conn *c, const uint8_t *data, int size)
{
    uint8_t b[2 + BLOCK + TAG], nonce[12];

    if (!s->on) {
        return conn_send(c, data, size);
    }
    for (int n; size > 0; data += n, size -= n) {
        n = size < BLOCK ? size : BLOCK;
        b[0] = n;
        b[1] = n >> 8;
        nonce_number(nonce, s->went++);
        seal(b + 2, s->out, nonce, b, 2, data, n);
        if (!conn_send(c, b, 2 + n + TAG)) {
            return false;
        }
    }
    return true;
}

/* False: a block that was not made with this key, or @plain did not want it. The connection is worth nothing then */
bool sealed_input(Sealed *s, const uint8_t *data, int size, bool (*plain)(void *, const uint8_t *, int), void *user)
{
    uint8_t nonce[12];

    while (size > 0) {
        int want, n;
        if (!s->part && !(s->part = malloc(2 + BLOCK_MAX + TAG))) {
            return false;
        }
        want = s->have < 2 ? 2 : 2 + (s->part[0] | s->part[1] << 8) + TAG;
        n = size < want - s->have ? size : want - s->have;
        memcpy(s->part + s->have, data, n);
        s->have += n;
        data += n;
        size -= n;
        if (s->have < want || want == 2) {
            continue;
        }
        n = want - 2 - TAG;
        s->have = 0;
        nonce_number(nonce, s->came++);
        if (!unseal(s->part + 2, s->in, nonce, s->part, 2, s->part + 2, n)) {
            return false;
        }
        if (n && !plain(user, s->part + 2, n)) {
            return false;
        }
    }
    return true;
}

void sealed_free(Sealed *s)
{
    free(s->part);
    crypto_wipe(s, sizeof(*s));
}
