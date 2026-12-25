/*
 * A stand-in for the radio's authentication chip on I2C2, address 0x10, for tests. It is there only with a key and
 * certificate of the user: "-M harman-cmc,test-chip=FOLDER" with the test.key and test.pem of carplay/make-test-chip.sh.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It must not be taken for a genuine one, and nobody shall put the key of a genuine one here: its device version is one
 * that no source gives for a real chip, and it takes nothing but a certificate that MARK gave to MARK.
 *
 * Registers, their sizes, access and values after a reset: Apple's own open HomeKitADK (HAPMFiHWAuth+Types.h,
 * Apache-2.0; no code is from there). That one transfer goes on into the next register: from what the stock iPod driver
 * does. An RSA key makes the chip speak protocol 2, a P-256 key protocol 3. Which one a radio has is not known, nor are
 * the times for which a real chip does not answer: sign-ms and access-us are made up. Not there: self test, serial
 * number, sleep, the check of a phone's certificate (all give error 1 or 2), and the reset line, whose level is unknown.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "omap3.h"

#define MARK "TEST CHIP - NOT APPLE"

OBJECT_DECLARE_SIMPLE_TYPE(CmcAuthChip, CMC_AUTH_CHIP)

enum {
    DEVICE_VERSION = 0x00, FIRMWARE_VERSION = 0x01, PROTOCOL_MAJOR = 0x02, PROTOCOL_MINOR = 0x03, DEVICE_ID = 0x04, ERROR_CODE = 0x05,
    CONTROL = 0x10, SIGNATURE_SIZE = 0x11, SIGNATURE = 0x12,
    CHALLENGE_SIZE = 0x20, CHALLENGE = 0x21,
    CERTIFICATE_SIZE = 0x30, CERTIFICATE = 0x31, CERTIFICATE_END = 0x3b, PAGE = 128,
};
enum { NO_REAL_VERSION = 0xee, START = 1, SIGNED = 0x10, FAILED = 0x80 };
enum { E_READ = 1, E_WRITE = 2, E_SIGNATURE_SIZE = 3, E_CHALLENGE_SIZE = 4, E_SIGN = 6 };

/* ---- numbers of up to 1024 bits, 32 at a time, the lowest first. Slow and not secret enough for a real key. ---- */

#define WORDS 32
typedef uint32_t Num[WORDS];

typedef struct Mod {
    int n;
    Num m, r2;                          /* an odd modulus, and 2^(64n) modulo it */
    uint32_t inv;                       /* -1/m modulo 2^32 */
} Mod;

struct CmcAuthChip {
    I2CSlave parent_obj;
    char *key, *certificate;
    uint32_t sign_ms, access_us;

    int protocol;                       /* made from the files */
    uint8_t cert[(CERTIFICATE_END - CERTIFICATE) * PAGE];
    uint16_t cert_size;
    Mod mod;                            /* RSA: the modulus. P-256: the order of the curve */
    Num secret;

    int64_t busy;                       /* until then no answer */
    uint8_t number, control, error;
    uint16_t at;                        /* the byte of the register, or the bytes that came so far */
    bool numbered, start;
    uint16_t challenge_size, signature_size;
    uint8_t challenge[PAGE], signature[PAGE];
};

static void num_load(Num r, const uint8_t *d, int size)
{
    memset(r, 0, sizeof(Num));
    for (int i = 0; i < size && i < WORDS * 4; i++) {
        r[i / 4] |= (uint32_t)d[size - 1 - i] << i % 4 * 8;
    }
}

static void num_store(const Num a, uint8_t *d, int size)
{
    for (int i = 0; i < size; i++) {
        d[size - 1 - i] = a[i / 4] >> i % 4 * 8;
    }
}

static bool num_zero(const Num a, int n)
{
    return buffer_is_zero(a, n * 4);
}

static bool num_less(const uint32_t *a, const uint32_t *b, int n)
{
    while (n--) {
        if (a[n] != b[n]) {
            return a[n] < b[n];
        }
    }
    return false;
}

static uint32_t num_sub(uint32_t *r, const uint32_t *a, const uint32_t *b, int n)
{
    int64_t c = 0;

    for (int i = 0; i < n; i++) {
        c += (int64_t)a[i] - b[i];
        r[i] = c;
        c >>= 32;
    }
    return -c;
}

static uint32_t num_add(uint32_t *r, const uint32_t *a, const uint32_t *b, int n)
{
    uint64_t c = 0;

    for (int i = 0; i < n; i++) {
        c += (uint64_t)a[i] + b[i];
        r[i] = c;
        c >>= 32;
    }
    return c;
}

static void mod_add(const Mod *m, Num r, const Num a, const Num b)
{
    if (num_add(r, a, b, m->n) || !num_less(r, m->m, m->n)) {
        num_sub(r, r, m->m, m->n);
    }
}

static void mod_sub(const Mod *m, Num r, const Num a, const Num b)
{
    if (num_sub(r, a, b, m->n)) {
        num_add(r, r, m->m, m->n);
    }
}

/* Montgomery's product: a b / 2^(32n) */
static void mod_mul(const Mod *m, Num r, const Num a, const Num b)
{
    uint32_t t[WORDS + 2] = { 0 };

    for (int i = 0; i < m->n; i++) {
        uint64_t c = 0;
        uint32_t q;

        for (int j = 0; j < m->n; j++) {
            c += t[j] + (uint64_t)a[i] * b[j];
            t[j] = c;
            c >>= 32;
        }
        c += t[m->n];
        t[m->n] = c;
        t[m->n + 1] = c >> 32;
        q = t[0] * m->inv;
        c = (t[0] + (uint64_t)q * m->m[0]) >> 32;
        for (int j = 1; j < m->n; j++) {
            c += t[j] + (uint64_t)q * m->m[j];
            t[j - 1] = c;
            c >>= 32;
        }
        c += t[m->n];
        t[m->n - 1] = c;
        t[m->n] = t[m->n + 1] + (c >> 32);
    }
    if (t[m->n] || !num_less(t, m->m, m->n)) {
        num_sub(t, t, m->m, m->n);
    }
    memcpy(r, t, m->n * 4);
}

static void mod_in(const Mod *m, Num r, const Num a) { mod_mul(m, r, a, m->r2); }

static void mod_out(const Mod *m, Num r, const Num a)
{
    Num one = { 1 };
    mod_mul(m, r, a, one);
}

/* The highest bit of the modulus has to be set */
static void mod_init(Mod *m, const uint8_t *d, int size)
{
    m->n = size / 4;
    num_load(m->m, d, size);
    m->inv = 1;
    for (int i = 0; i < 5; i++) {
        m->inv *= 2 - m->m[0] * m->inv;
    }
    m->inv = -m->inv;
    memset(m->r2, 0, sizeof(m->r2));
    m->r2[0] = 1;
    for (int i = 0; i < size * 16; i++) {
        mod_add(m, m->r2, m->r2, m->r2);
    }
}

/* Base and result in Montgomery's form */
static void mod_pow(const Mod *m, Num r, const Num base, const Num e)
{
    Num one = { 1 }, b, t;

    memcpy(b, base, m->n * 4);
    mod_in(m, t, one);
    for (int i = m->n * 32 - 1; i >= 0; i--) {
        mod_mul(m, t, t, t);
        if (e[i / 32] >> i % 32 & 1) {
            mod_mul(m, t, t, b);
        }
    }
    memcpy(r, t, m->n * 4);
}

/* For a modulus that is a prime */
static void mod_invert(const Mod *m, Num r, const Num a)
{
    Num two = { 2 }, e;

    num_sub(e, m->m, two, m->n);
    mod_pow(m, r, a, e);
}

/* ---- the curve P-256 (FIPS 186): y^2 = x^3 - 3x + b ---- */

static const uint8_t p256_p[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
static const uint8_t p256_n[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51 };
static const uint8_t p256_g[64] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47, 0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0, 0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96,
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b, 0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce, 0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5 };

typedef struct Point { Num x, y, z; } Point;        /* x/z^2, y/z^3; z = 0 is the point at infinity */

static void point_double(const Mod *p, Point *a)
{
    Num d, g, b, l, t, u;

    mod_mul(p, d, a->z, a->z);
    mod_mul(p, g, a->y, a->y);
    mod_mul(p, b, a->x, g);
    mod_sub(p, t, a->x, d);
    mod_add(p, u, a->x, d);
    mod_mul(p, t, t, u);
    mod_add(p, l, t, t);
    mod_add(p, l, l, t);                            /* 3 (x - z^2) (x + z^2) */
    mod_mul(p, a->z, a->y, a->z);
    mod_add(p, a->z, a->z, a->z);                   /* 2 y z */
    mod_add(p, b, b, b);
    mod_add(p, b, b, b);                            /* 4 x y^2 */
    mod_mul(p, a->x, l, l);
    mod_sub(p, a->x, a->x, b);
    mod_sub(p, a->x, a->x, b);
    mod_mul(p, g, g, g);
    for (int i = 0; i < 3; i++) {
        mod_add(p, g, g, g);                        /* 8 y^4 */
    }
    mod_sub(p, t, b, a->x);
    mod_mul(p, a->y, l, t);
    mod_sub(p, a->y, a->y, g);
}

/* b has z = 1 and is not a or -a: true for the multiples below the order that point_mul() adds */
static void point_add(const Mod *p, Point *a, const Point *b)
{
    Num zz, h, r, hh, hhh, v, t;

    if (num_zero(a->z, p->n)) {
        *a = *b;
        return;
    }
    mod_mul(p, zz, a->z, a->z);
    mod_mul(p, h, b->x, zz);
    mod_sub(p, h, h, a->x);
    mod_mul(p, r, b->y, zz);
    mod_mul(p, r, r, a->z);
    mod_sub(p, r, r, a->y);
    mod_mul(p, a->z, a->z, h);
    mod_mul(p, hh, h, h);
    mod_mul(p, hhh, hh, h);
    mod_mul(p, v, a->x, hh);
    mod_mul(p, a->x, r, r);
    mod_sub(p, a->x, a->x, hhh);
    mod_sub(p, a->x, a->x, v);
    mod_sub(p, a->x, a->x, v);
    mod_sub(p, t, v, a->x);
    mod_mul(p, t, r, t);
    mod_mul(p, v, a->y, hhh);
    mod_sub(p, a->y, t, v);
}

/* k times the base point, as plain numbers */
static void point_mul(const Num k, Num x, Num y)
{
    Mod p;
    Point g, a = { 0 };
    Num one = { 1 }, i, ii;

    mod_init(&p, p256_p, 32);
    num_load(g.x, p256_g, 32);
    num_load(g.y, p256_g + 32, 32);
    mod_in(&p, g.x, g.x);
    mod_in(&p, g.y, g.y);
    memset(g.z, 0, sizeof(g.z));
    mod_in(&p, g.z, one);
    for (int bit = 255; bit >= 0; bit--) {
        point_double(&p, &a);
        if (k[bit / 32] >> bit % 32 & 1) {
            point_add(&p, &a, &g);
        }
    }
    mod_invert(&p, i, a.z);
    mod_mul(&p, ii, i, i);
    mod_mul(&p, x, a.x, ii);
    mod_out(&p, x, x);
    mod_mul(&p, ii, ii, i);
    mod_mul(&p, y, a.y, ii);
    mod_out(&p, y, y);
}

/* ---- signatures ---- */

/* PKCS#1 v1.5 with the challenge as the SHA-1 value */
static void sign_rsa(CmcAuthChip *s, const uint8_t *challenge, uint8_t *signature)
{
    static const uint8_t sha1[] = { 0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14 };
    uint8_t d[PAGE];
    Num a;

    memset(d, 0xff, sizeof(d));
    d[0] = 0;
    d[1] = 1;
    d[PAGE - 36] = 0;
    memcpy(d + PAGE - 35, sha1, sizeof(sha1));
    memcpy(d + PAGE - 20, challenge, 20);
    num_load(a, d, PAGE);
    mod_in(&s->mod, a, a);
    mod_pow(&s->mod, a, a, s->secret);
    mod_out(&s->mod, a, a);
    num_store(a, signature, PAGE);
}

/* ECDSA with the challenge as the SHA-256 value: r and s, 32 bytes each */
static void sign_p256(CmcAuthChip *s, const uint8_t *challenge, uint8_t *signature)
{
    const Mod *m = &s->mod;
    uint8_t d[32];
    Num k, x, y, r, e, t;

    do {
        do {
            qemu_guest_getrandom_nofail(d, sizeof(d));
            num_load(k, d, sizeof(d));
        } while (num_zero(k, m->n) || !num_less(k, m->m, m->n));
        point_mul(k, x, y);
        memcpy(r, x, sizeof(Num));
        if (!num_less(r, m->m, m->n)) {
            num_sub(r, r, m->m, m->n);
        }
        num_load(e, challenge, 32);
        if (!num_less(e, m->m, m->n)) {
            num_sub(e, e, m->m, m->n);
        }
        mod_in(m, t, r);
        mod_mul(m, t, t, s->secret);                /* r d, plain */
        mod_add(m, t, t, e);
        mod_in(m, k, k);
        mod_invert(m, k, k);                        /* 1/k in Montgomery's form */
        mod_mul(m, t, t, k);
    } while (num_zero(r, m->n) || num_zero(t, m->n));
    num_store(r, signature, 32);
    num_store(t, signature + 32, 32);
}

static uint16_t signature_length(CmcAuthChip *s) { return s->protocol == 2 ? 128 : 64; }
static uint16_t challenge_length(CmcAuthChip *s) { return s->protocol == 2 ? 20 : 32; }

static void sign(CmcAuthChip *s)
{
    s->control = FAILED;
    if (s->challenge_size != challenge_length(s)) {
        s->error = E_CHALLENGE_SIZE;
    } else if (s->protocol == 2 && s->signature_size < signature_length(s)) {
        s->error = E_SIGNATURE_SIZE;
    } else {
        s->error = 0;
        s->control = SIGNED;
        s->signature_size = signature_length(s);
        (s->protocol == 2 ? sign_rsa : sign_p256)(s, s->challenge, s->signature);
    }
}

/* ---- the files ---- */

typedef struct Der { const uint8_t *d; size_t size; } Der;

/* Takes the next element, which has to be of this kind, and gives its content */
static bool der_next(Der *from, int tag, Der *content)
{
    const uint8_t *d = from->d;
    size_t size, head = 2;

    if (from->size < 2 || d[0] != tag) {
        return false;
    }
    size = d[1];
    if (size & 0x80) {
        int n = size & 0x7f;
        if (n < 1 || n > 2 || from->size < 2 + n) {
            return false;
        }
        size = n == 1 ? d[2] : d[2] << 8 | d[3];
        head += n;
    }
    if (from->size - head < size) {
        return false;
    }
    *content = (Der) { d + head, size };
    from->d += head + size;
    from->size -= head + size;
    return true;
}

/* A number of at most this many bytes, without the zeros in front */
static bool der_number(Der *from, Num r, size_t most)
{
    Der n;

    if (!der_next(from, 2, &n)) {
        return false;
    }
    while (n.size && !*n.d) {
        n.d++;
        n.size--;
    }
    if (!n.size || n.size > most) {
        return false;
    }
    num_load(r, n.d, n.size);
    return true;
}

static uint8_t *pem_load(const char *path, const char *name, gsize *size, Error **errp)
{
    g_autofree char *text = NULL, *begin = g_strdup_printf("-----BEGIN %s-----", name);
    g_autofree char *end = g_strdup_printf("-----END %s-----", name);
    g_autoptr(GError) err = NULL;
    char *from, *to;
    struct stat st;

    if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size > 64 * KiB) {
        error_setg(errp, "%s: no file, or too long", path);
        return NULL;
    }
    if (!g_file_get_contents(path, &text, NULL, &err)) {
        error_setg(errp, "%s", err->message);
        return NULL;
    }
    from = strstr(text, begin);
    to = from ? strstr(from, end) : NULL;
    if (!to) {
        error_setg(errp, "%s: no \"%s\"", path, begin);
        return NULL;
    }
    *to = 0;
    return g_base64_decode(from + strlen(begin), size);
}

static const uint8_t *find(const uint8_t *d, size_t size, const void *what, size_t length)
{
    return memmem(d, size, what, length);
}

/* The key is one of the two kinds, and the certificate is that of this key and made for tests */
static bool chip_load(CmcAuthChip *s, Error **errp)
{
    static const uint8_t rsa[] = { 0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 1 };
    static const uint8_t p256[] = { 0x06, 7, 0x2a, 0x86, 0x48, 0xce, 0x3d, 2, 1, 0x06, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 3, 1, 7 };
    /* PKCS#7: signed data without data and signature, but with a certificate */
    static const uint8_t p7[] = { 0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 2 };
    static const uint8_t p7_begin[] = { 2, 1, 1, 0x31, 0, 0x30, 11, 0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 7, 1 };
    gsize key_size, size;
    g_autofree uint8_t *key = pem_load(s->key, "PRIVATE KEY", &key_size, errp), *cert = NULL;
    uint8_t public[PAGE], *p;
    const uint8_t *name;
    Der all, a, kind, k, version;
    Num e, t, u;
    bool ok = false;
    int n = 0;

    if (!key || !(cert = pem_load(s->certificate, "CERTIFICATE", &size, errp))) {
        return false;
    }
    all = (Der) { key, key_size };
    if (der_next(&all, 0x30, &a) && der_next(&a, 2, &version) && der_next(&a, 0x30, &kind) && der_next(&a, 4, &k) &&
        der_next(&k, 0x30, &a) && der_next(&a, 2, &version)) {
        if (kind.size >= sizeof(rsa) && !memcmp(kind.d, rsa, sizeof(rsa))) {
            if (der_number(&a, t, PAGE) && t[WORDS - 1] >> 31 && t[0] & 1 && der_number(&a, e, 4) &&
                der_number(&a, s->secret, PAGE)) {
                num_store(t, public, n = PAGE);
                mod_init(&s->mod, public, PAGE);
                s->protocol = 2;
                memset(t, 0, sizeof(t));
                t[0] = 2;                           /* 2^(d e) = 2? */
                mod_in(&s->mod, t, t);
                mod_pow(&s->mod, u, t, s->secret);
                mod_pow(&s->mod, u, u, e);
                ok = !memcmp(t, u, sizeof(t));
            }
        } else if (kind.size == sizeof(p256) && !memcmp(kind.d, p256, sizeof(p256)) &&
                   der_next(&a, 4, &k) && k.size == 32) {
            num_load(s->secret, k.d, 32);
            mod_init(&s->mod, p256_n, 32);
            s->protocol = 3;
            if (!num_zero(s->secret, s->mod.n) && num_less(s->secret, s->mod.m, s->mod.n)) {
                point_mul(s->secret, t, u);
                num_store(t, public, 32);
                num_store(u, public + 32, 32);
                n = 64;
                ok = true;
            }
        }
    }
    qemu_guest_getrandom_nofail(key, key_size);
    if (!ok) {
        error_setg(errp, "%s: neither an RSA key with 1024 bits nor one for P-256", s->key);
        return false;
    }
    all = (Der) { cert, size };
    name = find(cert, size, "\x0c\x15" MARK, 2 + strlen(MARK));
    if (!der_next(&all, 0x30, &a) || all.size || !find(cert, size, public, n) || !name ||
        !find(name + 1, size - (name + 1 - cert), "\x0c\x15" MARK, 2 + strlen(MARK))) {
        error_setg(errp, "%s: not a certificate of this key that %s gave to %s", s->certificate, MARK, MARK);
        return false;
    }
    /* Five heads of four bytes at most. A certificate has more than 255 bytes here, so all lengths have two bytes */
    n = size + 4 * 4 + sizeof(p7) + sizeof(p7_begin) + 2;
    if (size < 256 || n > sizeof(s->cert)) {
        error_setg(errp, "%s: a certificate of %d bytes", s->certificate, (int)size);
        return false;
    }
    p = s->cert;
#define HEAD(tag, length) (*p++ = (tag), *p++ = 0x82, stw_be_p(p, length), p += 2)
#define COPY(d, length) (memcpy(p, d, length), p += (length))
    HEAD(0x30, n - 4);
    COPY(p7, sizeof(p7));
    HEAD(0xa0, n - 8 - sizeof(p7));
    HEAD(0x30, n - 12 - sizeof(p7));
    COPY(p7_begin, sizeof(p7_begin));
    HEAD(0xa0, size);
    COPY(cert, size);
    *p++ = 0x31;                                    /* nobody signed */
    *p++ = 0;
    s->cert_size = p - s->cert;
    return true;
}

/* ---- registers ---- */

static bool in_certificate(int number) { return number >= CERTIFICATE && number < CERTIFICATE_END; }

static int register_size(CmcAuthChip *s, int number)
{
    switch (number) {
    case DEVICE_ID: return 4;
    case SIGNATURE_SIZE: case CHALLENGE_SIZE: case CERTIFICATE_SIZE: return 2;
    case SIGNATURE: case CHALLENGE: return PAGE;
    default: return in_certificate(number) ? PAGE : 1;
    }
}

static void next_byte(CmcAuthChip *s)
{
    if (++s->at >= register_size(s, s->number)) {
        s->number++;
        s->at = 0;
    }
}

static uint8_t chip_recv(I2CSlave *i2c)
{
    CmcAuthChip *s = CMC_AUTH_CHIP(i2c);
    int shift = 8 - 8 * s->at, at;
    uint8_t v = 0;

    switch (s->number) {
    case DEVICE_VERSION: v = NO_REAL_VERSION; break;
    case PROTOCOL_MAJOR: v = s->protocol; break;
    case FIRMWARE_VERSION: case PROTOCOL_MINOR: case DEVICE_ID: break;
    case ERROR_CODE:
        v = s->error;
        s->error = 0;
        break;
    case CONTROL: v = s->control; break;
    case SIGNATURE_SIZE: v = s->signature_size >> shift; break;
    case SIGNATURE: v = s->signature[s->at]; break;
    case CHALLENGE_SIZE: v = s->challenge_size >> shift; break;
    case CHALLENGE: v = s->challenge[s->at]; break;
    case CERTIFICATE_SIZE: v = s->cert_size >> shift; break;
    default:
        if (in_certificate(s->number)) {
            at = (s->number - CERTIFICATE) * PAGE + s->at;
            v = at < s->cert_size ? s->cert[at] : 0;
        } else {
            s->error = E_READ;
            return 0;
        }
    }
    next_byte(s);
    return v;
}

static int chip_send(I2CSlave *i2c, uint8_t v)
{
    CmcAuthChip *s = CMC_AUTH_CHIP(i2c);
    uint16_t *size = s->number == SIGNATURE_SIZE ? &s->signature_size : &s->challenge_size;

    if (!s->numbered) {
        s->numbered = true;
        s->number = v;
        s->at = 0;
        return 0;
    }
    if (s->number == CONTROL) {
        s->start = v == START;
    } else if (s->number == CHALLENGE) {
        s->challenge[s->at] = v;
        if (s->protocol == 3) {
            s->challenge_size = s->at + 1;          /* cannot be written there */
        }
    } else if (s->protocol == 2 && (s->number == SIGNATURE_SIZE || s->number == CHALLENGE_SIZE)) {
        *size = s->at ? (*size & 0xff00) | v : (*size & 0xff) | v << 8;
    } else {
        s->error = E_WRITE;
        return 0;
    }
    next_byte(s);
    return 0;
}

static int chip_event(I2CSlave *i2c, enum i2c_event event)
{
    CmcAuthChip *s = CMC_AUTH_CHIP(i2c);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (event == I2C_START_SEND || event == I2C_START_RECV) {
        s->start = s->numbered = false;             /* QEMU tells the end of a refused transfer too */
        if (now < s->busy) {
            return 1;
        }
        s->numbered = event == I2C_START_RECV;
    } else if (event == I2C_FINISH) {
        if (s->start) {
            s->start = false;
            sign(s);
            s->busy = now + s->sign_ms * (int64_t)SCALE_MS;
        } else if (s->numbered) {
            s->busy = now + s->access_us * (int64_t)SCALE_US;
        }
    }
    return 0;
}

static void chip_reset(DeviceState *dev)
{
    CmcAuthChip *s = CMC_AUTH_CHIP(dev);

    s->busy = 0;
    s->number = s->control = s->error = 0;
    s->at = 0;
    s->numbered = s->start = false;
    s->challenge_size = s->protocol == 2 ? challenge_length(s) : 0;
    s->signature_size = s->protocol == 2 ? signature_length(s) : 0;
    memset(s->challenge, 0, sizeof(s->challenge));
    memset(s->signature, 0, sizeof(s->signature));
}

static void chip_realize(DeviceState *dev, Error **errp)
{
    CmcAuthChip *s = CMC_AUTH_CHIP(dev);

    if (!s->key || !s->certificate) {
        error_setg(errp, "the chip needs a key and a certificate");
    } else if (chip_load(s, errp)) {
        warn_report("*** %s, protocol %d: only the stand-in iPhone accepts this radio ***", MARK, s->protocol);
    }
}

static int chip_post_load(void *opaque, int version)
{
    CmcAuthChip *s = opaque;

    return s->at < PAGE && (s->at < register_size(s, s->number) || !s->at) ? 0 : -EINVAL;
}

/* The key and certificate are the files', not state */
static const VMStateDescription chip_vmstate = {
    .name = TYPE_CMC_AUTH_CHIP, .version_id = 1, .minimum_version_id = 1, .post_load = chip_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, CmcAuthChip),
        VMSTATE_INT32_EQUAL(protocol, CmcAuthChip, NULL),
        VMSTATE_UINT16_EQUAL(cert_size, CmcAuthChip, NULL),
        VMSTATE_INT64(busy, CmcAuthChip),
        VMSTATE_UINT8(number, CmcAuthChip),
        VMSTATE_UINT8(control, CmcAuthChip),
        VMSTATE_UINT8(error, CmcAuthChip),
        VMSTATE_UINT16(at, CmcAuthChip),
        VMSTATE_BOOL(numbered, CmcAuthChip),
        VMSTATE_BOOL(start, CmcAuthChip),
        VMSTATE_UINT16(challenge_size, CmcAuthChip),
        VMSTATE_UINT16(signature_size, CmcAuthChip),
        VMSTATE_UINT8_ARRAY(challenge, CmcAuthChip, PAGE),
        VMSTATE_UINT8_ARRAY(signature, CmcAuthChip, PAGE),
        VMSTATE_END_OF_LIST()
    }
};

static const Property chip_props[] = {
    DEFINE_PROP_STRING("key", CmcAuthChip, key),
    DEFINE_PROP_STRING("certificate", CmcAuthChip, certificate),
    DEFINE_PROP_UINT32("sign-ms", CmcAuthChip, sign_ms, 400),
    DEFINE_PROP_UINT32("access-us", CmcAuthChip, access_us, 500),
};

static void chip_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);

    dc->desc = MARK;
    dc->realize = chip_realize;
    dc->vmsd = &chip_vmstate;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, chip_reset);
    device_class_set_props(dc, chip_props);
    sc->event = chip_event;
    sc->recv = chip_recv;
    sc->send = chip_send;
}

static const TypeInfo chip_types[] = {
    { .name = TYPE_CMC_AUTH_CHIP, .parent = TYPE_I2C_SLAVE, .instance_size = sizeof(CmcAuthChip), .class_init = chip_class_init },
};
DEFINE_TYPES(chip_types)
