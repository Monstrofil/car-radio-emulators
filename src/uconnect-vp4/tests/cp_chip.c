/*
 * The receiver's code for the authentication chip, run alone on the radio: "cp_chip [ROUNDS] [FOLDER]" signs so many
 * random challenges and checks each with the public key of the chip's own certificate. FOLDER gets certificate.p7.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 *   qcc -o cp_chip tests/cp_chip.c carplay/chip.c carplay/chip_qnx.c -lcrypto
 */
#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pkcs7.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../carplay/cp.h"

Config config = { .i2c = "/dev/i2c2" };

void say(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}

int64_t clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static EVP_PKEY *public_key(const Chip *c)
{
    const uint8_t *at = c->certificate;
    PKCS7 *p = d2i_PKCS7(NULL, &at, c->size);

    return p && PKCS7_type_is_signed(p) ? X509_get_pubkey(sk_X509_value(p->d.sign->cert, 0)) : NULL;
}

static bool good(EVP_PKEY *key, const uint8_t *challenge, const uint8_t *signature, int size)
{
    if (size == 128) {
        return RSA_verify(NID_sha1, challenge, 20, signature, size, EVP_PKEY_get1_RSA(key)) == 1;
    }
    ECDSA_SIG *s = ECDSA_SIG_new();
    s->r = BN_bin2bn(signature, 32, NULL);
    s->s = BN_bin2bn(signature + 32, 32, NULL);
    return ECDSA_do_verify(challenge, 32, s, EVP_PKEY_get1_EC_KEY(key)) == 1;
}

int main(int argc, char **argv)
{
    static Chip c;
    int rounds = argc > 1 ? atoi(argv[1]) : 1, right = 0;
    int64_t start = clock_ms(), most = 0;
    Bus *bus = bus_open();
    EVP_PKEY *key;

    if (!bus || !chip_open(&c, bus)) {
        say("no chip after %d ms", (int)(clock_ms() - start));
        return 1;
    }
    say("opened in %d ms", (int)(clock_ms() - start));
    if (argc > 2) {
        char path[300];
        snprintf(path, sizeof(path), "%s/certificate.p7", argv[2]);
        FILE *f = fopen(path, "w");
        if (!f || fwrite(c.certificate, c.size, 1, f) != 1 || fclose(f)) {
            say("%s: not written", path);
        }
    }
    if (!(key = public_key(&c))) {
        say("the certificate cannot be read");
        return 1;
    }
    start = clock_ms();
    for (int i = 0; i < rounds; i++) {
        uint8_t challenge[32], signature[128];
        int64_t t = clock_ms();
        RAND_pseudo_bytes(challenge, sizeof(challenge));
        int n = chip_sign(&c, challenge, c.protocol == 2 ? 20 : 32, signature);
        right += n && good(key, challenge, signature, n);
        t = clock_ms() - t;
        most = t > most ? t : most;
    }
    say("%d of %d signatures good, %d ms each, %d at most", right, rounds, rounds ? (int)((clock_ms() - start) / rounds) : 0, (int)most);
    return right == rounds ? 0 : 1;
}
