/*
 * Software MFi authentication backend: implements the Apple Auth Coprocessor
 * register interface (Chip/Bus) backed by user-supplied certificate.p7b (DER
 * PKCS#7) and identity.pk8 (DER PKCS#8 private key) files.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs7.h>
#include <openssl/x509.h>
#include <stdio.h>
#include <string.h>
#include "cp.h"

enum { DEV_VERSION_CP2 = 0x05, DEV_VERSION_CP3 = 0x07 };

static struct {
    EVP_PKEY *key;
    int version, protocol, number;
    uint8_t certificate[1280], challenge[128], signature[128], control, error;
    int size, challenge_size, signature_size;
} m;

static int read_file_bytes(const char *path, uint8_t *buf, int max_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    size_t n = fread(buf, 1, (size_t)max_size + 1, f);
    int err = ferror(f);
    fclose(f);
    if (err || n == 0 || n > (size_t)max_size) {
        return -1;
    }
    return (int)n;
}

static EVP_PKEY *load_key(const char *path)
{
    uint8_t buf[4096];
    int n = read_file_bytes(path, buf, (int)sizeof(buf));
    if (n > 0) {
        const unsigned char *p = buf;
        PKCS8_PRIV_KEY_INFO *p8 = d2i_PKCS8_PRIV_KEY_INFO(NULL, &p, n);
        if (p8) {
            EVP_PKEY *k = EVP_PKCS82PKEY(p8);
            PKCS8_PRIV_KEY_INFO_free(p8);
            if (k) {
                return k;
            }
        }
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    EVP_PKEY *k = PEM_read_PrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    return k;
}

static bool load_mfi(const char *folder)
{
    char path[300];
    const unsigned char *p;
    PKCS7 *p7;
    X509 *leaf;
    EVP_PKEY *cert_pub;

    if (m.key) {
        EVP_PKEY_free(m.key);
        m.key = NULL;
    }
    memset(&m, 0, sizeof(m));
    OpenSSL_add_all_digests();

    snprintf(path, sizeof(path), "%s/certificate.p7b", folder);
    m.size = read_file_bytes(path, m.certificate, (int)sizeof(m.certificate));
    if (m.size < 1) {
        say("mfi: cannot read %s (or larger than %d bytes)", path, (int)sizeof(m.certificate));
        return false;
    }
    p = m.certificate;
    p7 = d2i_PKCS7(NULL, &p, m.size);
    if (!p7 || !PKCS7_type_is_signed(p7) || !p7->d.sign || !p7->d.sign->cert || sk_X509_num(p7->d.sign->cert) < 1) {
        say("mfi: %s is not a valid DER PKCS#7 certificate container", path);
        if (p7) {
            PKCS7_free(p7);
        }
        return false;
    }
    leaf = sk_X509_value(p7->d.sign->cert, 0);
    cert_pub = X509_get_pubkey(leaf);
    PKCS7_free(p7);
    if (!cert_pub) {
        say("mfi: cannot extract public key from %s", path);
        return false;
    }

    snprintf(path, sizeof(path), "%s/identity.pk8", folder);
    m.key = load_key(path);
    if (!m.key) {
        say("mfi: cannot read private key %s", path);
        EVP_PKEY_free(cert_pub);
        return false;
    }
    if (EVP_PKEY_cmp(m.key, cert_pub) != 1) {
        say("mfi: private key does not match certificate in %s", folder);
        EVP_PKEY_free(cert_pub);
        EVP_PKEY_free(m.key);
        m.key = NULL;
        return false;
    }
    EVP_PKEY_free(cert_pub);

    int type = EVP_PKEY_base_id(m.key);
    int sig_max = EVP_PKEY_size(m.key);
    if (type == EVP_PKEY_EC && sig_max > 0 && sig_max <= 72) {
        m.protocol = 3;
        m.version = DEV_VERSION_CP3;
    } else if (type == EVP_PKEY_RSA && sig_max == 128) {
        m.protocol = 2;
        m.version = DEV_VERSION_CP2;
    } else {
        say("mfi: unsupported key type %d (sig size %d)", type, sig_max);
        EVP_PKEY_free(m.key);
        m.key = NULL;
        return false;
    }
    say("mfi: loaded software identity from %s (protocol %d, cert %d bytes)", folder, m.protocol, m.size);
    return true;
}

static bool sign_challenge(void)
{
    uint8_t der[256];
    size_t n = sizeof(der);
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new(m.key, NULL);
    const EVP_MD *hash = m.protocol == 2 ? EVP_sha1() : EVP_sha256();
    bool ok = c &&
              EVP_PKEY_sign_init(c) == 1 &&
              EVP_PKEY_CTX_set_signature_md(c, (void *)hash) == 1 &&
              EVP_PKEY_sign(c, der, &n, m.challenge, m.challenge_size) == 1;

    if (c) {
        EVP_PKEY_CTX_free(c);
    }
    if (!ok) {
        return false;
    }
    if (m.protocol == 2) {
        if (n > sizeof(m.signature)) {
            return false;
        }
        memcpy(m.signature, der, m.signature_size = (int)n);
        return true;
    }
    /* Convert ASN.1 DER ECDSA signature (SEQUENCE { INTEGER r, INTEGER s }) to raw 64-byte r||s */
    if (n < 8 || der[0] != 0x30) {
        return false;
    }
    const uint8_t *at = der + 2;
    const uint8_t *end = der + n;
    memset(m.signature, 0, 64);
    for (int i = 0; i < 2; i++) {
        if (at + 2 > end || at[0] != 0x02) {
            return false;
        }
        int len = at[1];
        const uint8_t *v = at + 2;
        if (v + len > end) {
            return false;
        }
        at = v + len;
        while (len > 32 && *v == 0) {
            v++;
            len--;
        }
        if (len < 1 || len > 32) {
            return false;
        }
        memcpy(m.signature + 32 * i + (32 - len), v, len);
    }
    m.signature_size = 64;
    return true;
}

static bool mfi_write(Bus *b, const uint8_t *data, int size)
{
    (void)b;
    if (size < 1) {
        return false;
    }
    m.number = *data++;
    if (!--size) {
        return true;
    }
    if (m.number == 0x20 && size == 2) {
        m.challenge_size = data[0] << 8 | data[1];
    } else if (m.number == 0x21 && size <= (int)sizeof(m.challenge)) {
        memcpy(m.challenge, data, size);
        if (m.protocol == 3) {
            m.challenge_size = size;
        }
    } else if (m.number == 0x10 && *data == 1) {
        m.control = 0x80;
        m.error = 0;
        session_lock(true);                         /* OpenSSL 1.0 takes one thread at a time */
        if (m.challenge_size != (m.protocol == 2 ? 20 : 32) || !sign_challenge()) {
            m.error = 1;
        } else {
            m.control = 0x10;
        }
        session_lock(false);
    }
    return true;
}

static bool mfi_read(Bus *b, uint8_t *data, int size)
{
    uint8_t small[2] = { 0 };
    const uint8_t *from = small;
    int have = 2, n = m.number;

    (void)b;
    if (n == 0x00) {
        small[0] = m.version;
    } else if (n == 0x02) {
        small[0] = m.protocol;
    } else if (n == 0x05) {
        small[0] = m.error;
        m.error = 0;
    } else if (n == 0x10) {
        small[0] = m.control;
    } else if (n == 0x11) {
        small[0] = m.signature_size >> 8;
        small[1] = m.signature_size;
    } else if (n == 0x12) {
        from = m.signature;
        have = sizeof(m.signature);
    } else if (n == 0x30) {
        small[0] = m.size >> 8;
        small[1] = m.size;
    } else if (n >= 0x31 && n < 0x3b) {
        from = m.certificate + (n - 0x31) * 128;
        have = 128;
    }
    memset(data, 0, size);
    memcpy(data, from, size < have ? size : have);
    return true;
}

static bool mfi_lock(Bus *b, bool on) { (void)b; (void)on; return true; }
static void mfi_wait(Bus *b, int milliseconds) { (void)b; (void)milliseconds; }

Bus *mfi_bus_open(const char *folder)
{
    static Bus b = { mfi_write, mfi_read, mfi_lock, mfi_wait };
    return load_mfi(folder) ? &b : NULL;
}
