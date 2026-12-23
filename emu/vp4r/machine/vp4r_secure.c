/*
 * Stand-in for the secure world services that libsy_secure_storage.so calls
 * with "smc #1". bootrom.S hands each call to this device: it writes the
 * physical address of the parameter block, then the service number (which runs
 * the service), then reads the result. Both cores have their own registers.
 *
 * The keys belong to the VM. Nothing here knows the keys of a real processor,
 * so data that a radio encrypted stays unreadable.
 *
 * Interface: docs/secure-storage-interface.md.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "crypto/aes.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "exec/address-spaces.h"
#include "hw/core/cpu.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "vp4r_secure.h"

#define TYPE_VP4R_SECURE "vp4r.secure"
OBJECT_DECLARE_SIMPLE_TYPE(Vp4rSecureState, VP4R_SECURE)

#define CPUS            2
#define CPU_STRIDE      0x10
#define REG_PARAMS      0x0
#define REG_SERVICE     0x4
#define REG_RESULT      0x8

#define KEY_SIZE        32
#define IV_SIZE         16
#define MAX_PARAMS      5
#define MAX_DATA        (4 * MiB)
#define PUBLIC_ID_SIZE  4
#define MPK_HASH_SIZE   32
#define EFWEK_SIZE      32
#define CRED_INPUT_SIZE 256
#define TLS_SIG_SIZE    256
#define DSK_SIZE        32
#define GEN_KEYS_SIZE   0x3d0

/* service numbers, as the library passes them */
enum {
    SVC_PUBLIC_ID           = 0x00b,
    SVC_RANDOM              = 0x014,
    SVC_PRNG_INIT           = 0x015,
    SVC_PSEUDO_RANDOM       = 0x017,
    SVC_MPK_HASH            = 0x401,
    SVC_DECRYPT_CEK         = 0x402,
    SVC_ENCRYPT_CEK         = 0x403,
    SVC_DECRYPT_EFWEK       = 0x404,
    SVC_DECRYPT_KEK         = 0x405,
    SVC_ENCRYPT_KEK         = 0x406,
    SVC_IS_SOFTWARE_KEK     = 0x409,
    SVC_GEN_ENCRYPTION_KEYS = 0x40a,
    SVC_DECRYPT_CRED_FILE   = 0x40b,
    SVC_TLS_SIGN_DIGEST     = 0x40d,
    SVC_DERIVE_DSK          = 0x40e,
};

/* the library only tests for zero; the real codes are not recovered */
enum {
    RESULT_OK,
    RESULT_FAILED,
};

struct Vp4rSecureState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t params[CPUS];
    uint32_t result[CPUS];
    uint8_t kek[KEY_SIZE];
    uint8_t cek[KEY_SIZE];
    bool has_keys;
};

static bool guest_read(hwaddr address, void *data, size_t size)
{
    return address_space_read(&address_space_memory, address,
                              MEMTXATTRS_UNSPECIFIED, data, size) == MEMTX_OK;
}

static bool guest_write(hwaddr address, const void *data, size_t size)
{
    return address_space_write(&address_space_memory, address,
                               MEMTXATTRS_UNSPECIFIED, data, size) == MEMTX_OK;
}

/* AES-256 in counter mode, the whole 16-byte IV is the big-endian counter */
static void aes_ctr(const uint8_t *key, const uint8_t *iv,
                    uint8_t *data, size_t size)
{
    AES_KEY schedule;
    uint8_t counter[AES_BLOCK_SIZE], stream[AES_BLOCK_SIZE];

    AES_set_encrypt_key(key, KEY_SIZE * 8, &schedule);
    memcpy(counter, iv, sizeof(counter));
    for (size_t i = 0; i < size; i++) {
        if (i % AES_BLOCK_SIZE == 0) {
            AES_encrypt(counter, stream, &schedule);
            for (int b = AES_BLOCK_SIZE - 1; b >= 0 && !++counter[b]; b--) {
            }
        }
        data[i] ^= stream[i % AES_BLOCK_SIZE];
    }
}

/* Ciphertext is the IV followed by as many bytes as the plaintext has */
static uint32_t crypt_data(const uint8_t *key, bool encrypt,
                           hwaddr in, hwaddr out, uint32_t in_size)
{
    size_t skip = encrypt ? 0 : IV_SIZE;
    size_t prefix = encrypt ? IV_SIZE : 0;
    g_autofree uint8_t *buffer = NULL;
    uint8_t iv[IV_SIZE];
    size_t size;

    if (in_size <= skip || in_size > MAX_DATA) {
        return RESULT_FAILED;
    }
    size = in_size - skip;
    buffer = g_malloc(prefix + size);
    if (encrypt) {
        qemu_guest_getrandom_nofail(iv, sizeof(iv));
        memcpy(buffer, iv, sizeof(iv));
    } else if (!guest_read(in, iv, sizeof(iv))) {
        return RESULT_FAILED;
    }
    if (!guest_read(in + skip, buffer + prefix, size)) {
        return RESULT_FAILED;
    }
    aes_ctr(key, iv, buffer + prefix, size);
    return guest_write(out, buffer, prefix + size) ? RESULT_OK : RESULT_FAILED;
}

static uint32_t random_data(hwaddr out, uint32_t size)
{
    g_autofree uint8_t *buffer = NULL;

    if (size == 0 || size > MAX_DATA) {
        return RESULT_FAILED;
    }
    buffer = g_malloc(size);
    qemu_guest_getrandom_nofail(buffer, size);
    return guest_write(out, buffer, size) ? RESULT_OK : RESULT_FAILED;
}

/*
 * HMAC-SHA-256 key derivation: use the VM's key material and a label to
 * produce deterministic output of arbitrary length by iterating.
 */
static bool kdf(const uint8_t *key, size_t key_len,
                const uint8_t *label, size_t label_len,
                uint8_t *out, size_t out_len)
{
    g_autoptr(QCryptoHmac) hmac = NULL;
    uint8_t counter = 1;
    size_t done = 0;

    hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256, key, key_len, NULL);
    if (!hmac) {
        return false;
    }
    while (done < out_len) {
        g_autofree uint8_t *mac = NULL;
        size_t mac_len = 0;
        uint8_t len_be[2] = { (out_len >> 8) & 0xff, out_len & 0xff };
        struct iovec iov[3] = {
            { .iov_base = &counter, .iov_len = 1 },
            { .iov_base = (void *)label, .iov_len = label_len },
            { .iov_base = len_be, .iov_len = 2 },
        };
        if (qcrypto_hmac_bytesv(hmac, iov, 3,
                                &mac, &mac_len, NULL) < 0) {
            return false;
        }
        size_t chunk = MIN(mac_len, out_len - done);
        memcpy(out + done, mac, chunk);
        done += chunk;
        counter++;
    }
    return true;
}

/*
 * 0x404: decrypt EFWEK. Input is 32 bytes (16-byte IV + 16-byte ciphertext),
 * decrypt with KEK using AES-256-CTR.
 */
static uint32_t decrypt_efwek(const uint8_t *kek, hwaddr in, hwaddr out)
{
    uint8_t buf[EFWEK_SIZE];
    uint8_t iv[IV_SIZE];

    if (!guest_read(in, buf, EFWEK_SIZE)) {
        return RESULT_FAILED;
    }
    memcpy(iv, buf, IV_SIZE);
    aes_ctr(kek, iv, buf + IV_SIZE, EFWEK_SIZE - IV_SIZE);
    return guest_write(out, buf + IV_SIZE, EFWEK_SIZE - IV_SIZE)
           ? RESULT_OK : RESULT_FAILED;
}

/*
 * 0x40a: generate encryption keys. Deterministic from the VM's KEK so that
 * the same VM key file produces the same set.  Output: GEN_KEYS_SIZE bytes.
 */
static uint32_t gen_encryption_keys(const uint8_t *kek, uint32_t *p,
                                    uint32_t count)
{
    g_autofree uint8_t *out = g_malloc(GEN_KEYS_SIZE);
    hwaddr dst;

    if (count < 1) {
        return RESULT_FAILED;
    }
    dst = p[count - 1];
    if (!kdf(kek, KEY_SIZE, (const uint8_t *)"genEncKeys", 10,
             out, GEN_KEYS_SIZE)) {
        return RESULT_FAILED;
    }
    return guest_write(dst, out, GEN_KEYS_SIZE) ? RESULT_OK : RESULT_FAILED;
}

/*
 * 0x40b: decrypt credential file. The input is 256 bytes of CEK-encrypted
 * data with the standard 16-byte IV prefix; output is 240 bytes.
 */
static uint32_t decrypt_cred_file(const uint8_t *cek,
                                  hwaddr in, hwaddr out)
{
    return crypt_data(cek, false, in, out, CRED_INPUT_SIZE);
}

/*
 * 0x40d: TLS sign digest. HMAC the digest with a key derived from the
 * VM's CEK, padded to 256 bytes, keeping the output deterministic.
 */
static uint32_t tls_sign_digest(const uint8_t *cek, uint32_t *p,
                                uint32_t count)
{
    g_autofree uint8_t *digest = NULL;
    g_autofree uint8_t *sig = NULL;
    uint8_t derived[KEY_SIZE];
    hwaddr digest_addr, out_addr;
    uint32_t digest_len;

    if (count != 4) {
        return RESULT_FAILED;
    }
    digest_addr = p[0];
    digest_len = p[1];
    out_addr = p[2];
    if (digest_len == 0 || digest_len > 512) {
        return RESULT_FAILED;
    }
    digest = g_malloc(digest_len);
    if (!guest_read(digest_addr, digest, digest_len)) {
        return RESULT_FAILED;
    }
    if (!kdf(cek, KEY_SIZE, (const uint8_t *)"tlsSign", 7,
             derived, sizeof(derived))) {
        return RESULT_FAILED;
    }
    sig = g_malloc0(TLS_SIG_SIZE);
    if (!kdf(derived, sizeof(derived), digest, digest_len,
             sig, TLS_SIG_SIZE)) {
        return RESULT_FAILED;
    }
    return guest_write(out_addr, sig, TLS_SIG_SIZE)
           ? RESULT_OK : RESULT_FAILED;
}

/*
 * 0x40e: derive DSK. Three inputs (48, 17, 22 bytes), 32-byte output.
 * HMAC-SHA-256 of the concatenated inputs keyed with a CEK derivative.
 */
static uint32_t derive_dsk(const uint8_t *cek, uint32_t *p, uint32_t count)
{
    uint8_t inputs[48 + 17 + 22];
    g_autoptr(QCryptoHmac) hmac = NULL;
    g_autofree uint8_t *mac = NULL;
    size_t mac_len = 0;
    uint8_t derived[KEY_SIZE];
    hwaddr out_addr;

    if (count != 4) {
        return RESULT_FAILED;
    }
    if (!guest_read(p[0], inputs, 48)
        || !guest_read(p[1], inputs + 48, 17)
        || !guest_read(p[2], inputs + 48 + 17, 22)) {
        return RESULT_FAILED;
    }
    out_addr = p[3];
    if (!kdf(cek, KEY_SIZE, (const uint8_t *)"deriveDSK", 9,
             derived, sizeof(derived))) {
        return RESULT_FAILED;
    }
    hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256,
                            derived, sizeof(derived), NULL);
    if (!hmac) {
        return RESULT_FAILED;
    }
    if (qcrypto_hmac_bytes(hmac, (const char *)inputs, sizeof(inputs),
                           &mac, &mac_len, NULL) < 0) {
        return RESULT_FAILED;
    }
    return guest_write(out_addr, mac, MIN(mac_len, DSK_SIZE))
           ? RESULT_OK : RESULT_FAILED;
}

/*
 * The parameter block is a count followed by that many words: physical
 * addresses of buffers, and sizes by value.
 */
static uint32_t run_service(Vp4rSecureState *s, uint32_t service,
                            hwaddr block)
{
    uint32_t words[1 + MAX_PARAMS] = { 0 };
    uint32_t *p = words + 1;
    uint32_t count;

    if (!guest_read(block, words, sizeof(words[0]))) {
        return RESULT_FAILED;
    }
    count = le32_to_cpu(words[0]);
    if (count > MAX_PARAMS
        || !guest_read(block + 4, p, count * sizeof(words[0]))) {
        return RESULT_FAILED;
    }
    for (uint32_t i = 0; i < count; i++) {
        p[i] = le32_to_cpu(p[i]);
    }

    switch (service) {
    case SVC_ENCRYPT_KEK:
    case SVC_ENCRYPT_CEK:
    case SVC_DECRYPT_KEK:
    case SVC_DECRYPT_CEK:
        if (count != 3) {
            break;
        }
        if (!s->has_keys) {
            return RESULT_FAILED;
        }
        return crypt_data(service == SVC_ENCRYPT_KEK
                          || service == SVC_DECRYPT_KEK ? s->kek : s->cek,
                          service == SVC_ENCRYPT_KEK
                          || service == SVC_ENCRYPT_CEK, p[0], p[1], p[2]);
    case SVC_RANDOM:
    case SVC_PSEUDO_RANDOM:
        if (count != 2) {
            break;
        }
        return random_data(p[0], p[1]);
    case SVC_PRNG_INIT:
        return RESULT_OK;
    case SVC_PUBLIC_ID:
        if (count != 1) {
            break;
        }
        return guest_write(p[0], "VP4R", PUBLIC_ID_SIZE)
               ? RESULT_OK : RESULT_FAILED;
    case SVC_MPK_HASH: {
        static const uint8_t none[MPK_HASH_SIZE];

        if (count != 2 || p[1] != sizeof(none)) {
            break;
        }
        return guest_write(p[0], none, sizeof(none))
               ? RESULT_OK : RESULT_FAILED;
    }
    case SVC_IS_SOFTWARE_KEK: {
        uint32_t no = 0;

        if (count != 1) {
            break;
        }
        return guest_write(p[0], &no, sizeof(no)) ? RESULT_OK : RESULT_FAILED;
    }
    case SVC_DECRYPT_EFWEK:
        if (count != 2 || !s->has_keys) {
            break;
        }
        return decrypt_efwek(s->kek, p[0], p[1]);
    case SVC_GEN_ENCRYPTION_KEYS:
        if (!s->has_keys) {
            return RESULT_FAILED;
        }
        return gen_encryption_keys(s->kek, p, count);
    case SVC_DECRYPT_CRED_FILE:
        if (count != 3 || !s->has_keys) {
            break;
        }
        return decrypt_cred_file(s->cek, p[1], p[2]);
    case SVC_TLS_SIGN_DIGEST:
        if (!s->has_keys) {
            return RESULT_FAILED;
        }
        return tls_sign_digest(s->cek, p, count);
    case SVC_DERIVE_DSK:
        if (!s->has_keys) {
            return RESULT_FAILED;
        }
        return derive_dsk(s->cek, p, count);
    default:
        qemu_log_mask(LOG_UNIMP, "secure: service 0x%x is not implemented\n",
                      service);
        return RESULT_FAILED;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "secure: service 0x%x with %u parameters\n",
                  service, count);
    return RESULT_FAILED;
}

static MemTxResult vp4r_secure_read(void *opaque, hwaddr offset,
                                    uint64_t *data, unsigned size,
                                    MemTxAttrs attrs)
{
    Vp4rSecureState *s = opaque;
    unsigned cpu = offset / CPU_STRIDE;

    if (!attrs.secure || offset % CPU_STRIDE != REG_RESULT) {
        return MEMTX_ERROR;
    }
    *data = s->result[cpu];
    return MEMTX_OK;
}

static MemTxResult vp4r_secure_write(void *opaque, hwaddr offset,
                                     uint64_t data, unsigned size,
                                     MemTxAttrs attrs)
{
    Vp4rSecureState *s = opaque;
    unsigned cpu = offset / CPU_STRIDE;

    if (!attrs.secure) {
        return MEMTX_ERROR;
    }
    switch (offset % CPU_STRIDE) {
    case REG_PARAMS:
        s->params[cpu] = data;
        break;
    case REG_SERVICE:
        s->result[cpu] = run_service(s, data, s->params[cpu]);
        qemu_log("secure: cpu%u service 0x%x -> %u\n",
                 cpu, (uint32_t)data, s->result[cpu]);
        break;
    default:
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps vp4r_secure_ops = {
    .read_with_attrs = vp4r_secure_read,
    .write_with_attrs = vp4r_secure_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void vp4r_secure_init(Object *obj)
{
    Vp4rSecureState *s = VP4R_SECURE(obj);

    memory_region_init_io(&s->mmio, obj, &vp4r_secure_ops, s,
                          TYPE_VP4R_SECURE, CPUS * CPU_STRIDE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const VMStateDescription vp4r_secure_vmstate = {
    .name = TYPE_VP4R_SECURE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(params, Vp4rSecureState, CPUS),
        VMSTATE_UINT32_ARRAY(result, Vp4rSecureState, CPUS),
        VMSTATE_END_OF_LIST()
    },
};

static void vp4r_secure_class_init(ObjectClass *oc, void *data)
{
    DEVICE_CLASS(oc)->vmsd = &vp4r_secure_vmstate;
}

static const TypeInfo vp4r_secure_type = {
    .name = TYPE_VP4R_SECURE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Vp4rSecureState),
    .instance_init = vp4r_secure_init,
    .class_init = vp4r_secure_class_init,
};

static void vp4r_secure_register(void)
{
    type_register_static(&vp4r_secure_type);
}

type_init(vp4r_secure_register)

void vp4r_secure_create(const char *key_file)
{
    DeviceState *dev = qdev_new(TYPE_VP4R_SECURE);
    Vp4rSecureState *s = VP4R_SECURE(dev);
    g_autofree char *keys = NULL;
    gsize size = 0;

    if (key_file) {
        if (!g_file_get_contents(key_file, &keys, &size, NULL)
            || size != sizeof(s->kek) + sizeof(s->cek)) {
            error_report("secure-key: '%s' is not a %zu-byte file",
                         key_file, sizeof(s->kek) + sizeof(s->cek));
            exit(1);
        }
        memcpy(s->kek, keys, sizeof(s->kek));
        memcpy(s->cek, keys + sizeof(s->kek), sizeof(s->cek));
        s->has_keys = true;
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, VP4R_SECURE_BASE);
}
