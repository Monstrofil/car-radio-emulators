/*
 * Pairing, as HomeKit does it, and the second proof with Apple's chip.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Messages and names are those of Apple's open HomeKitADK (Apache-2.0); that ordinary AirPlay works the same, with the
 * fixed number 3939, says the unofficial AirPlay specification. The number is no secret: every receiver has it. The proof
 * with the chip ("auth-setup") is described there and in BertoldVdb/WACResearch. No code is from any of them.
 *
 * Each message is a row of: kind (1), size (1), data. Longer data goes on in the next one of the same kind.
 */
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cp.h"
#include "monocypher/monocypher.h"
#include "monocypher/monocypher-ed25519.h"

#define USER "Pair-Setup"
#define NUMBER "3939"
enum { METHOD = 0, NAME = 1, SALT, KEY, PROOF, SEALED, STATE, ERROR, SIGNATURE = 10 };
enum { WRONG = 2, TAG = 16, PHONES = 16, NAME_MAX_ = 64 };

static uint8_t secret[64], public[32];              /* Ed25519: the radio's own, made at the first start */
static char device[18];
static struct { uint8_t name[NAME_MAX_], key[32]; int size; } phones[PHONES];
static int known;

/* ---- the file with keys ---- */

static bool from_hex(uint8_t *out, int size, const char *text)
{
    unsigned v;

    for (int i = 0; i < size; i++) {
        if (sscanf(text + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        out[i] = v;
    }
    return !text[2 * size];
}

static void put_hex(FILE *f, const uint8_t *data, int size)
{
    while (size-- > 0) {
        fprintf(f, "%02x", *data++);
    }
}

static bool store(const uint8_t *seed)
{
    static uint8_t own[32];
    char path[300], new[310];
    FILE *f;
    bool ok;

    if (seed) {
        memcpy(own, seed, 32);
    }
    snprintf(path, sizeof(path), "%s/pairings", config.state);
    snprintf(new, sizeof(new), "%s.new", path);
    umask(077);
    if (!(f = fopen(new, "w"))) {
        say("%s cannot be written", new);
        return false;
    }
    fprintf(f, "radio %s ", device);
    put_hex(f, own, 32);
    for (int i = 0; i < known; i++) {
        fputs("\nphone ", f);
        put_hex(f, phones[i].name, phones[i].size);
        fputc(' ', f);
        put_hex(f, phones[i].key, 32);
    }
    fputc('\n', f);
    ok = !ferror(f);
    ok = !fclose(f) && ok && !rename(new, path);    /* not on the radio's /tmp: it has neither folders nor rename() */
    if (!ok) {
        say("%s cannot be kept", path);
    }
    return ok;
}

bool pair_init(void)
{
    char path[300], line[300], kind[8], name[2 * NAME_MAX_ + 1], key[65];
    uint8_t seed[32], copy[32];
    bool found = false;
    FILE *f;

    known = 0;
    mkdir(config.state, 0700);
    snprintf(path, sizeof(path), "%s/pairings", config.state);
    if ((f = fopen(path, "r"))) {
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "%7s %128s %64s", kind, name, key) != 3) {
                continue;
            }
            if (!strcmp(kind, "radio") && strlen(name) == 17 && from_hex(seed, 32, key)) {
                strcpy(device, name);
                found = true;
            } else if (!strcmp(kind, "phone") && known < PHONES && from_hex(phones[known].name, strlen(name) / 2, name) &&
                       from_hex(phones[known].key, 32, key)) {
                phones[known++].size = strlen(name) / 2;
            }
        }
        fclose(f);
    }
    if (!found) {
        uint8_t mac[6];
        if (!random_bytes(seed, 32) || !random_bytes(mac, 6)) {
            return false;
        }
        mac[0] = (mac[0] & 0xfc) | 2;               /* an address of nobody's */
        snprintf(device, sizeof(device), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    memcpy(copy, seed, 32);
    crypto_ed25519_key_pair(secret, public, copy);  /* wipes the copy */
    say("%d known phones", known);
    return store(seed);
}

const char *pair_device(void) { return device; }
const uint8_t *pair_public(void) { return public; }

static void remember(const uint8_t *name, int size, const uint8_t key[32])
{
    int i = 0;

    while (i < known && (phones[i].size != size || memcmp(phones[i].name, name, size))) {
        i++;
    }
    if (i == PHONES) {                              /* full: the oldest goes */
        memmove(phones, phones + 1, (PHONES - 1) * sizeof(*phones));
        known = i = PHONES - 1;
    }
    memcpy(phones[i].name, name, size);
    memcpy(phones[i].key, key, 32);
    phones[i].size = size;
    if (i == known) {
        known++;
    }
    store(NULL);
}

/* ---- messages ---- */

typedef struct Out { uint8_t *data; int size, room; } Out;

static void put(Out *o, int kind, const uint8_t *data, int size)
{
    do {
        int n = size > 255 ? 255 : size;
        if (o->room - o->size < n + 2) {
            abort();                                /* only our own, short messages are made here */
        }
        o->data[o->size++] = kind;
        o->data[o->size++] = n;
        memcpy(o->data + o->size, data, n);
        o->size += n;
        data += n;
        size -= n;
    } while (size > 0);
}

static void put_byte(Out *o, int kind, uint8_t v) { put(o, kind, &v, 1); }

/* The data of @kind, its size, or -1 if there is none, or more than @room */
static int get(const uint8_t *in, int size, int kind, uint8_t *out, int room)
{
    int have = -1;

    for (int at = 0; at + 2 <= size && at + 2 + in[at + 1] <= size; at += 2 + in[at + 1]) {
        if (in[at] == kind) {
            int n = in[at + 1];
            have = have < 0 ? 0 : have;
            if (n > room - have) {
                return -1;
            }
            memcpy(out + have, in + at + 2, n);
            have += n;
            if (n < 255) {
                break;
            }
        } else if (have >= 0) {
            break;
        }
    }
    return have;
}

static int get_byte(const uint8_t *in, int size, int kind)
{
    uint8_t v;
    return get(in, size, kind, &v, 1) == 1 ? v : -1;
}

static int refuse(Pair *p, Out *o, int state, const char *why)
{
    say("pairing: %s", why);
    p->step = 0;
    o->size = 0;
    put_byte(o, STATE, state);
    put_byte(o, ERROR, WRONG);
    return o->size;
}

/* Opens the sealed part of a message; the size, or -1 */
static int open_part(const uint8_t *in, int size, const uint8_t key[32], const char *name, uint8_t *out, int room)
{
    uint8_t nonce[12];
    int n = get(in, size, SEALED, out, room);

    nonce_text(nonce, name);
    return n >= TAG && unseal(out, key, nonce, NULL, 0, out, n - TAG) ? n - TAG : -1;
}

static void put_part(Out *o, const uint8_t key[32], const char *name, const Out *part)
{
    uint8_t nonce[12], b[512];

    nonce_text(nonce, name);
    seal(b, key, nonce, NULL, 0, part->data, part->size);
    put(o, SEALED, b, part->size + TAG);
}

/* Names and signature: the signed text is @before, the name, @after */
static int signed_text(uint8_t *out, const uint8_t before[32], const uint8_t *name, int size, const uint8_t after[32])
{
    memcpy(out, before, 32);
    memcpy(out + 32, name, size);
    memcpy(out + 32 + size, after, 32);
    return 64 + size;
}

static void put_signed(Out *o, const uint8_t before[32], const uint8_t after[32])
{
    uint8_t text[64 + NAME_MAX_], signature[64];

    crypto_ed25519_sign(signature, secret, text, signed_text(text, before, (uint8_t *)device, strlen(device), after));
    put(o, NAME, (uint8_t *)device, strlen(device));
    put(o, SIGNATURE, signature, 64);
}

/* ---- the first time: a common secret from the number, then each other's lasting key ---- */

int pair_setup(Pair *p, const uint8_t *in, int size, uint8_t *out, int room)
{
    Out o = { out, 0, room };
    int state = get_byte(in, size, STATE);
    uint8_t b[512], key[32], x[32];

    if (state == 1) {
        if (!p->srp && !(p->srp = malloc(sizeof(*p->srp)))) {
            return -1;
        }
        if (get_byte(in, size, METHOD) > 0 || !srp_start(p->srp, USER, NUMBER)) {
            return refuse(p, &o, 2, "the phone wants a kind of pairing that we do not have");
        }
        put_byte(&o, STATE, 2);
        put(&o, SALT, p->srp->salt, sizeof(p->srp->salt));
        put(&o, KEY, p->srp->public, sizeof(p->srp->public));
        p->step = 1;
        return o.size;
    }
    if (state == 3 && p->step == 1) {
        uint8_t proof[64], answer[64];
        int n = get(in, size, KEY, b, sizeof(b));
        if (n < 1 || get(in, size, PROOF, proof, 64) != 64 || !srp_check(p->srp, USER, b, n, proof, answer)) {
            return refuse(p, &o, 4, "the phone has another number");
        }
        put_byte(&o, STATE, 4);
        put(&o, PROOF, answer, 64);
        p->step = 2;
        return o.size;
    }
    if (state == 5 && p->step == 2) {
        uint8_t name[NAME_MAX_], theirs[32], signature[64], text[64 + NAME_MAX_], part[256];
        Out inner = { part, 0, sizeof(part) };
        int n, name_size;

        hkdf(key, p->srp->key, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info");
        n = open_part(in, size, key, "PS-Msg05", b, sizeof(b));
        name_size = n < 0 ? -1 : get(b, n, NAME, name, sizeof(name));
        hkdf(x, p->srp->key, 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info");
        if (name_size < 1 || get(b, n, KEY, theirs, 32) != 32 || get(b, n, SIGNATURE, signature, 64) != 64 ||
            crypto_ed25519_check(signature, theirs, text, signed_text(text, x, name, name_size, theirs))) {
            return refuse(p, &o, 6, "the phone's key is not signed as it should be");
        }
        remember(name, name_size, theirs);
        say("paired with a new phone");
        hkdf(x, p->srp->key, 64, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info");
        put_signed(&inner, x, public);
        put(&inner, KEY, public, 32);
        put_byte(&o, STATE, 6);
        put_part(&o, key, "PS-Msg06", &inner);
        p->step = 0;
        return o.size;
    }
    return state < 0 ? -1 : refuse(p, &o, state + 1, "a message out of order");
}

/* ---- each time: fresh keys, signed with the lasting ones ---- */

int pair_verify(Pair *p, const uint8_t *in, int size, uint8_t *out, int room)
{
    static const uint8_t zero[32];
    Out o = { out, 0, room };
    int state = get_byte(in, size, STATE);
    uint8_t key[32];

    if (state == 1) {
        uint8_t mine[32], part[256];
        Out inner = { part, 0, sizeof(part) };
        p->step = 0;
        p->verified = false;
        if (get(in, size, KEY, p->theirs, 32) != 32 || !random_bytes(mine, 32)) {
            return refuse(p, &o, 2, "no key from the phone");
        }
        crypto_x25519_public_key(p->ours, mine);
        crypto_x25519(p->shared, mine, p->theirs);
        crypto_wipe(mine, 32);
        if (!crypto_verify32(p->shared, zero)) {
            return refuse(p, &o, 2, "a key that gives no secret");
        }
        hkdf(key, p->shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");
        put_signed(&inner, p->ours, p->theirs);
        put_byte(&o, STATE, 2);
        put(&o, KEY, p->ours, 32);
        put_part(&o, key, "PV-Msg02", &inner);
        p->step = 3;
        return o.size;
    }
    if (state == 3 && p->step == 3) {
        uint8_t b[512], name[NAME_MAX_], signature[64], text[64 + NAME_MAX_];
        int n, name_size, i = 0;

        hkdf(key, p->shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");
        n = open_part(in, size, key, "PV-Msg03", b, sizeof(b));
        name_size = n < 0 ? -1 : get(b, n, NAME, name, sizeof(name));
        while (i < known && (phones[i].size != name_size || memcmp(phones[i].name, name, phones[i].size))) {
            i++;
        }
        if (name_size < 1 || i == known || get(b, n, SIGNATURE, signature, 64) != 64 ||
            crypto_ed25519_check(signature, phones[i].key, text, signed_text(text, p->theirs, name, name_size, p->ours))) {
            return refuse(p, &o, 4, "a phone that is not paired with this radio");
        }
        put_byte(&o, STATE, 4);
        p->step = 0;
        p->verified = true;
        return o.size;
    }
    return state < 0 ? -1 : refuse(p, &o, state + 1, "a message out of order");
}

void pair_free(Pair *p)
{
    if (p->srp) {
        crypto_wipe(p->srp, sizeof(*p->srp));
        free(p->srp);
    }
    crypto_wipe(p, sizeof(*p));
}

/* ---- the chip signs a key exchange ---- */

int auth_begin(Exchange *x, const uint8_t *in, int size, uint8_t digest[32])
{
    uint8_t mine[32], both[64];

    if (size != 33 || in[0] != 1 || !random_bytes(mine, 32)) {
        say("auth-setup: %d bytes, kind %d", size, size ? in[0] : -1);
        return -1;
    }
    crypto_x25519_public_key(x->ours, mine);
    crypto_x25519(x->shared, mine, in + 1);
    crypto_wipe(mine, 32);
    memcpy(both, x->ours, 32);
    memcpy(both + 32, in + 1, 32);
    if (chip.protocol == 2) {
        SHA1(both, 64, digest);
        return 20;
    }
    SHA256(both, 64, digest);
    return 32;
}

int auth_finish(const Exchange *x, const uint8_t *signature, int length, uint8_t *out, int room)
{
    uint8_t sealed[128], key[20], counter[20], text[7 + 32];
    EVP_CIPHER_CTX *c;
    int done = 0, at = 32;
    bool ok;

    if (length < 1 || length > (int)sizeof(sealed) || room < 32 + 8 + chip.size + length || !(c = EVP_CIPHER_CTX_new())) {
        return -1;
    }
    memcpy(text, "AES-KEY", 7);
    memcpy(text + 7, x->shared, 32);
    SHA1(text, 39, key);
    memcpy(text, "AES-IV", 6);
    memcpy(text + 6, x->shared, 32);
    SHA1(text, 38, counter);
    ok = EVP_EncryptInit_ex(c, EVP_aes_128_ctr(), NULL, key, counter) == 1 &&
         EVP_EncryptUpdate(c, sealed, &done, signature, length) == 1 && done == length;
    EVP_CIPHER_CTX_free(c);
    if (!ok) {
        return -1;
    }
    memcpy(out, x->ours, 32);
    for (int i = 0; i < 2; i++) {
        int size = i ? length : chip.size;
        out[at++] = size >> 24;
        out[at++] = size >> 16;
        out[at++] = size >> 8;
        out[at++] = size;
        memcpy(out + at, i ? sealed : chip.certificate, size);
        at += size;
    }
    return at;
}
