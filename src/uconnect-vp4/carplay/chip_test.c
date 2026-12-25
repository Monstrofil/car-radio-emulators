/*
 * A chip that is none: the registers that chip.c uses, with a key made by make-test-chip.sh. Only for tests against
 * stand_in_iphone.py. An iPhone refuses it, since Apple did not sign its certificate.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It must not be taken for a genuine one, and nobody shall put the key of a genuine one here. So this file is only in
 * programs built with CP_TEST_CHIP, needs an option at the start, says so in the log, reports a device version that no
 * source gives for a real chip, and loads nothing but a certificate signed with itself whose name is MARK.
 */
#ifndef CP_TEST_CHIP
#error "the test chip does not belong into this program"
#endif
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs7.h>
#include <openssl/rsa.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cp.h"

#define MARK "TEST CHIP - NOT APPLE"
enum { NO_REAL_VERSION = 0xee };

static struct {
    EVP_PKEY *key;
    int protocol, number, busy;
    uint8_t certificate[1280], challenge[128], signature[128], control, error;
    int size, challenge_size, signature_size;
    int slow;                                       /* so many refusals after each challenge, with a wait after each */
} t;

static bool named(X509_NAME *name)
{
    char text[80] = "";

    return X509_NAME_entry_count(name) == 1 && X509_NAME_get_text_by_NID(name, NID_commonName, text, sizeof(text)) > 0 &&
           !strcmp(text, MARK);
}

static bool load(const char *folder)
{
    char path[300];
    FILE *f;
    X509 *x = NULL;
    PKCS7 *p = PKCS7_new();
    uint8_t *at = t.certificate;
    int n;

    OpenSSL_add_all_digests();                      /* 1.0 needs that to check a certificate */
    snprintf(path, sizeof(path), "%s/test.pem", folder);
    if ((f = fopen(path, "r"))) {
        x = PEM_read_X509(f, NULL, NULL, NULL);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s/test.key", folder);
    if ((f = fopen(path, "r"))) {
        t.key = PEM_read_PrivateKey(f, NULL, NULL, NULL);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s/slow", folder);    /* for tests of what waits for the chip: a number, 1 for 50 ms */
    if ((f = fopen(path, "r"))) {
        t.slow = fscanf(f, "%d", &n) == 1 && n > 0 && n < 40 ? n : 0;
        fclose(f);
    }
    if (!x || !t.key || !p) {
        say("test chip: no test.pem and test.key in %s", folder);
        return false;
    }
    if (EVP_PKEY_size(t.key) != 128 && EVP_PKEY_size(t.key) != 72) {
        say("test chip: the key is neither RSA with 1024 bits nor P-256");
        return false;
    }
    if (!named(X509_get_subject_name(x)) || !named(X509_get_issuer_name(x)) || X509_verify(x, t.key) != 1) {
        say("test chip: this is not a certificate made for tests. Refused");
        return false;
    }
    /* A chip gives its certificate inside of a PKCS#7 container without a signature */
    PKCS7_set_type(p, NID_pkcs7_signed);
    PKCS7_content_new(p, NID_pkcs7_data);
    PKCS7_set_detached(p, 1);
    PKCS7_add_certificate(p, x);
    n = i2d_PKCS7(p, NULL);
    if (n < 1 || n > (int)sizeof(t.certificate)) {
        say("test chip: the certificate has %d bytes", n);
        return false;
    }
    t.size = i2d_PKCS7(p, &at);
    t.protocol = EVP_PKEY_size(t.key) == 128 ? 2 : 3;       /* RSA with 1024 bits, or else P-256 */
    PKCS7_free(p);
    X509_free(x);
    return true;
}

static bool sign(void)
{
    uint8_t der[256];
    const uint8_t *at = der;
    size_t n = sizeof(der);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new(t.key, NULL);
    const EVP_MD *hash = t.protocol == 2 ? EVP_sha1() : EVP_sha256();   /* the macro below is a trap in OpenSSL 1.0 */
    bool ok = EVP_PKEY_sign_init(c) == 1 &&
              EVP_PKEY_CTX_set_signature_md(c, (void *)hash) == 1 &&
              EVP_PKEY_sign(c, der, &n, t.challenge, t.challenge_size) == 1;

    EVP_PKEY_CTX_free(c);
    if (ok && t.protocol == 2) {
        memcpy(t.signature, der, t.signature_size = n);
    } else if (ok) {                                /* two numbers of 32 bytes, not DER: 30 n 02 n1 r 02 n2 s */
        memset(t.signature, 0, 64);
        at += 2;
        for (int i = 0; i < 2; i++) {
            int size = at[1];
            const uint8_t *v = at + 2;
            at = v + size;
            for (; size > 32; size--) {
                v++;
            }
            memcpy(t.signature + 32 * i + 32 - size, v, size);
        }
        t.signature_size = 64;
    }
    return ok;
}

static bool chip_write(Bus *b, const uint8_t *data, int size)
{
    if (t.busy > 0) {
        t.busy--;
        return false;
    }
    t.number = *data++;
    if (!--size) {
        return true;
    }
    if (t.number == 0x20 && size == 2) {
        t.challenge_size = data[0] << 8 | data[1];
    } else if (t.number == 0x21 && size <= (int)sizeof(t.challenge)) {
        memcpy(t.challenge, data, size);
        if (t.protocol == 3) {
            t.challenge_size = size;
        }
    } else if (t.number == 0x10 && *data == 1) {
        t.busy = t.slow ? t.slow : 3;               /* it does not answer for a while */
        t.control = 0x80;
        t.error = 0;
        session_lock(true);                         /* OpenSSL 1.0 takes one thread at a time */
        if (t.challenge_size != (t.protocol == 2 ? 20 : 32) || !sign()) {
            t.error = 1;
        } else {
            t.control = 0x10;
        }
        session_lock(false);
    }
    return true;
}

static bool chip_read(Bus *b, uint8_t *data, int size)
{
    uint8_t small[2] = { 0 };
    const uint8_t *from = small;
    int have = 2, n = t.number;

    if (t.busy > 0) {
        t.busy--;
        return false;
    }
    if (n == 0x00) {
        small[0] = NO_REAL_VERSION;
    } else if (n == 0x02) {
        small[0] = t.protocol;
    } else if (n == 0x05) {
        small[0] = t.error;
        t.error = 0;
    } else if (n == 0x10) {
        small[0] = t.control;
    } else if (n == 0x11) {
        small[0] = t.signature_size >> 8;
        small[1] = t.signature_size;
    } else if (n == 0x12) {
        from = t.signature;
        have = sizeof(t.signature);
    } else if (n == 0x30) {
        small[0] = t.size >> 8;
        small[1] = t.size;
    } else if (n >= 0x31 && n < 0x3b) {
        from = t.certificate + (n - 0x31) * 128;
        have = 128;
    }
    memset(data, 0, size);
    memcpy(data, from, size < have ? size : have);
    return true;
}

static bool chip_lock(Bus *b, bool on) { return true; }

static void chip_wait(Bus *b, int milliseconds)
{
    if (t.slow) {
        usleep(milliseconds * 1000);
    }
}

Bus *bus_open(void)
{
    static Bus b = { chip_write, chip_read, chip_lock, chip_wait };

    if (!config.test_chip) {
        say("this program was built for tests: it needs --test-chip");
        return NULL;
    }
    say("*** TEST CHIP - NOT APPLE: only the stand-in iPhone accepts this radio ***");
    return load(config.test_chip) ? &b : NULL;
}
