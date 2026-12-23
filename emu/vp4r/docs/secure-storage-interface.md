# Secure storage and the secure world interface

Raw findings from firmware USA QR40.1. Sources: `libsy_secure_storage.so` (cited
as `ss @ addr`, Ghidra image base 0x10000), `libsy_secure_storage_c.so`,
`nv_navigation`, and logs of the firmware running in `emu/vp4r`.
Unconfirmed points say "not recovered". No key values are recorded here.
State of 2026-12-23; see "Open" at the end.

## Path from a service to the secure world

    service (nv_navigation, vs_can, ...)
      -> libsy_secure_storage.so   pas::sy::unlockDomain / persistKey / openR / openW
         (libsy_secure_storage_c.so wraps it as sy_* for C callers)
      -> the same library, pas::sy::SecureConnection (secure_access.cpp)
      -> a QNX message to a thread of the same process
      -> SEC_ENTRY_Pub2SecBridgeEntry, "smc #1"
      -> secure world

There is no driver and no resource manager: each process makes the SMC itself.

- `SecureConnection::SecureConnection` (ss @ 0x987a8) creates a channel, a
  connection to itself and a thread.
- `SecureConnection::sendMessage(service, phys, 0)` (ss @ 0x8fca0) is a
  `MsgSend` of 12 bytes. The reply status of the message is the result.
- The thread (ss @ 0x8afbc) raises its I/O privilege with `ThreadCtl`, receives,
  and calls `SEC_ENTRY_Pub2SecBridgeEntry(service, 0, 0, phys, 0)`.
- The bridge (ss @ 0x8afec): `r6 = 0xff`, `r12 = 0`, cache maintenance,
  `smc #1`; a second `smc #1` with `r12 = 0xfe` resumes a call that was
  interrupted. r0 = service, r3 = physical address of the parameters,
  r0 on return = result, 0 = success. Other result codes: not recovered.

## Parameter block

The caller maps one physically contiguous, uncached region (`mmap` with
`MAP_PHYS|MAP_ANON`, `mem_offset64`): a 4 KiB parameter page, then one buffer per
data argument, each rounded to 4 KiB. The parameter page is 32-bit words: the
number of parameters, then that many words, each a physical address of a buffer
or a size by value. Builders: ss @ 0x932f4 (ciphers), 0x93874, 0x93b5c, 0x93fc8,
0x9418c, 0x93a44, 0x93ed8, 0x94504, 0x94760, 0x943bc, 0x931c4.

## Services

| number | function (ss) | parameters | notes |
|---|---|---|---|
| 0x00b | queryPublicID (0x94284) | out | queryHUID reads its first word; full size not recovered |
| 0x014 | getRandomBytes (0x9636c) | out, length | |
| 0x015 | initPRNG (0x96630) | one buffer | content not recovered |
| 0x017 | getPseudoRandomBytes (0x967d4) | out, length | |
| 0x401 | queryMPKHash (0x93c64) | out, 0x20 | `detectMasterKey` (0x93d34) compares the hash with four built-in ones: key type 0..3, else 4 |
| 0x402 | decryptWithCEK_AESCTR (0x93768) | in, out, input length | out = input length - 16 |
| 0x403 | encryptWithCEK_AESCTR (0x9365c) | in, out, input length | out = input length + 16 |
| 0x404 | decryptEFWEK (0x93978) | in (32 bytes), out | output format not recovered; no caller found |
| 0x405 | decryptWithKEK_AESCTR (0x93550) | in, out, input length | out = input length - 16 |
| 0x406 | encryptWithKEK_AESCTR (0x93444) | in, out, input length | out = input length + 16 |
| 0x409 | queryIfSWKEK (0x940c0) | out | true when the word is 1 |
| 0x40a | genEncryptionKeys (0x94898) | three: 0x3d0 bytes out, a length word, up to 0x400 bytes out | makes an RSA key: wrapped private key and certificate request; layout of the first not recovered |
| 0x40b | decryptCredFile (0x94658) | wrapped private key, input (256 bytes), out | |
| 0x40d | tlsSignDigest (0x96ea4) | wrapped private key, digest, digest algorithm (0..5, by value), out (256 bytes) | |
| 0x40e | deriveDSK (0x97214) | four: 48, 17 and 22 byte inputs, out (32 bytes) | |

### Services that stay unimplemented

Some programs contain a static copy of the library's code. They were found by its
strings in all component IFS and both boot areas, and then searched for the
service numbers (Thumb `movw` constants, so another way of loading the number would
be missed). None of the five was called in any boot.

| number | caller | what a true answer needs |
|---|---|---|
| 0x404 | none found. The updaters unwrap the EFWEK themselves (`decryptEFWEK_HiddenPair`) with data they decrypt with the CEK | the format, and the vendor's key |
| 0x40a | `vs_vp4_diag`, `ecu_cert_impl::generateCSR`, on a diagnostic request | a real RSA key and a PKCS#10 request that `X509_REQ_verify` accepts. A VM key could do that, but the request's subject and the layout of the wrapped key are not recovered |
| 0x40b | none found | the private key that the credential file was encrypted for |
| 0x40d | none found | a private key whose certificate the TLS peer accepts |
| 0x40e | `nw_modem`, `DeriveDSKForCoral`: a key for encrypted SMS from an encrypted master key file, IMEI and ICCID | the master key; the other end derives the same DSK |

A made-up answer with "success" would move the error to a place where nobody
looks for it. The stand-in logs the call and fails.

The log text **"Could not decryp with CEK" also comes from the KEK decrypt**
(ss @ 0x93550 throws the same string as 0x93768). No boot of the VM with the
stand-in made a CEK call (0x402, 0x403; VM `devices.log`), so the earlier
messages in the VM were very likely KEK decrypts inside `unlockDomain` (inferred,
not traced per process). Calls seen: 0x014, 0x405, 0x406.

## Algorithms and key hierarchy

- The names say AES-CTR; the ciphertext is 16 bytes longer than the plaintext.
  That the extra 16 bytes are the IV at the front, and the key size, are **not
  recovered**: the cipher runs in the secure world. The firmware only needs a
  decrypt to reverse an encrypt of the same processor.
- KEK and CEK are keys of the secure world. How they derive from the fused key,
  which of them is unique per unit, and what MPK and SWKEK stand for: not
  recovered. EFWEK: only the decrypt call is known.
- KEK wraps the domain key files (below). CEK is used by `getCredFile`
  (ss @ 0x98844) on credential blobs built into the library.
- Whether the real cipher authenticates its data is not recovered. The library
  adds its own SHA-512 check to the domain key blob. With the VM's stand-in, a
  wrong KEK gives a successful decrypt of garbage, which `unlockDomain` rejects.

## Domains, files and partitions

Mounts (`mount` in the VM): `/secure_storage` is `/dev/sd1t177.13` (qnx6), the
key files are on `/datastore`, `/dev/sd1t177.10`. The mount options and the
fs-crypto on-disk format are not recovered.

- `/secure_storage/` (ss @ 0x89250) is a QNX6 volume with fs-crypto. A "domain"
  is a QNX fs-crypto domain (1 to 0x76, `nextDomain`) with a 64-byte key and one
  folder. `checkSecureStorageSupported` wants `fs_crypto_check` to report the
  volume as encrypted ("check encrypt=enabled in mount command").
- `/secure_storage/storage_id`: 64 random bytes in the clear, created on first
  use (ss @ 0x87f60, storage_id.cpp).
- A service keeps one **domain key file** of 420 (0x1a4) bytes in its own data
  directory: the KEK encryption of a 0x194-byte blob (`newSecureStorageDomain`,
  ss @ 0x7d880; checks in `unlockDomain`, ss @ 0x7ec98):

  | offset | size | content |
  |---|---|---|
  | 0x000 | 8 | magic |
  | 0x008 | 4 | domain number |
  | 0x00c | 64 | storage_id of the volume |
  | 0x04c | 4 x 64 | random values, among them the masked domain key and the folder name |
  | 0x14c | 8 | magic |
  | 0x154 | 64 | SHA-512 of bytes 0..0x153 |

  The fs-crypto domain key is one random value XOR SHA-512 of a 64-byte seed
  that the service passes in (`KeyBLOB`). The order of the four random values in
  the blob is not confirmed.
- `unlockDomain` fails with `corrupt_key_blob` (magic or hash wrong),
  `storage_id_match` (blob of another volume), `file_size_mismatch`, or
  `unlock_domain` (fs-crypto refused). `retrieveKey` (ss @ 0x75ff4) says "No
  existing key found." when the file is missing or not 420 bytes (then it deletes
  it). It does not look at the content: a file that cannot be decrypted passes.
  `persistKey` (ss @ 0x7e16c) writes a new domain over the file.

Key files seen on the dumped unit:

| file under `/datastore` | owner |
|---|---|
| `Navigation/NaviSecureKey` | nv_navigation |
| `Vehicle/UserPINSecureKey` | vs_can |
| `coral_dr/DrSecureKey`, `coral_dr/VstSecureKey` | Positioning.exe |
| `networking/Phonebookkey` | nw_phone_book |
| `networking/bt_encryption_key` | BtStack |
| `wlan/WlanSecureKey` | Wi-Fi settings (writer not recovered) |

`af_app_manager` uses `/fs/etfs/am_key_blob` and `af_aggregator`
`/fs/etfs/key_blob`, which are on another eMMC partition (fdisk number 13).

## When the keys do not match

A radio's eMMC dump booted in the VM, whose stand-in has other keys. Measured
with `vp4r-vm fresh-secrets`, a first boot of 14 minutes and a **cold second boot**
of 6 minutes on the same `state.qcow2` (PAS log, `devices.log`, and the key files
on the disk before and after each boot). `test --resume` is not a second boot: it
continues a snapshot.

| service | first boot | key file after it | second boot |
|---|---|---|---|
| nv_navigation | ten `key blob exception` (`RetrieveSecurePersistanceData/841`), "recreate new persistKey" (`/893`) | new | key works; "Failed to Load Secure Storage DATA": no archive was ever saved |
| af_app_manager | exception (`RetrieveToken/2048`), "Reinitialize secure storage" | new | silent |
| af_aggregator | exception (`ReadSecureData/1104`) | new | silent |
| Positioning.exe | "Could not unlock domain", "Removing old key" for both files | `DrSecureKey` new, `VstSecureKey` deleted | silent; makes the new `VstSecureKey` |
| BtStack | "Read from Secure Storage Error : 3" (`BTStack_BackUpInit/1317`) | deleted | makes a new key; "Error : 4" (`/1333`): no data file yet |
| nw_phone_book | corrupt_key_blob (`StartupHandling/812`), once | **unchanged** | the same again |
| vs_can | empty "exception::" (`AfterSessionCreated/37957`), 17 times | **unchanged** | the same again, 15 times |

`WlanSecureKey` stayed unchanged too; no log line about it was found.

### Why two services never recover

This is how the firmware is written, not a fault of the stand-in. From the
decompiled programs:

- **vs_can**: `LoadData` calls only `retrieveKey`, and makes a new key only when
  that throws. A 420-byte file with foreign content passes. The unlock comes later,
  in `AfterSessionCreated`, once per session; its handler logs the exception (whose
  text is empty) and goes on with zeros.
- **nw_phone_book**: a `security_exception` such as corrupt_key_blob is logged and
  nothing else. Only the `runtime_error` "No existing key found." leads to a new
  key.
- **BtStack** differs: when the unlock fails it deletes the key file, so the next
  boot makes a new one. Error 3 is the failed unlock. Error 4 is the failed open of
  its data file, which `BTStackAdapter_persistent_write` first creates when the
  stack has something to save. That Error 4 ends after a pairing is expected, not
  tried.

Counter-test: with `UserPINSecureKey` and `Phonebookkey` deleted from the VM's disk
in a root shell, the next boot made both anew (vs_can: "No existing key found.",
"Creating new file", "Created"), and in the cold boot after it both services were
silent. So a key made with the VM's KEK works across boots, and only the old
files are in the way. The launcher does not delete them: by the same code, a radio
whose processor was replaced should show the same errors (not tried).

What was in the old domains is lost: their domain keys are only in the blobs.

When the SMC fails instead (the VM before the stand-in), `nv_navigation` aborts
at every start (`RetrieveSecurePersistanceData/874`, "raising sigabort") and the
system manager asks for a reset after the last relaunch (RH850 log). The likely
reason is that the decrypt then throws `runtime_error` rather than
`corrupt_key_blob`; this is inferred.

`nv_navigation` has one more `raise(SIGABRT)` in `RetrieveSecurePersistanceData`
(lines `0x2f9`..`0x307`): the key unlocks but the domain's folder is missing. It
removes the domain and the key file first.

## The VM's stand-in

`machine/vp4r_secure.c`, reached from the SMC vector in
`machine/bootrom.S`. AES-256-CTR with a 16-byte IV before the ciphertext (our
choice, not the chip's), KEK and CEK from the VM's `disks/secure.key`; random
services; public id "VP4R"; MPK hash of zeros (key type "unknown"); SWKEK false.
0x404, 0x40a, 0x40b, 0x40d and 0x40e are logged as not implemented and fail.

## The navigation watchdog

`nv_navigation` still aborts in every launch, from `OnNavRecoveryTimerExpiry`, the
120 s watchdog of the navigation core. **Secure storage is not the cause**: it is
finished ("Success to Load Secure Storage DATA", or "Failed ..." without an archive)
and "NaviCore connected successfully" is logged before the core starts, and the
stall is the same in both cases.

Measured:

- The core goes through its phases up to 5, "Startup", and then logs nothing until
  the watchdog fires. It reached "Startup" 24 to 93 s after the timer started.
- During the stall its thread `main` is not stuck in one call: in six samples over
  a minute it was ready four times and waiting for a reply of `screen` twice, as
  was `touch_screen`. The process used about 11 s of processor time in 2 minutes.
- After three relaunches (guest log 00:02:52, 00:05:44, 00:08:36) the system manager
  says "No relaunches remain. System will reset." (00:11:27), then "OnModuleExited()
  failed with status: 41/'ContainerEmpty'". The virtual RH850 got no reset request
  in the 2.5 minutes until the VM was stopped, and nothing was reset.

Guess: the core waits for something from `screen` or the GPU stand-in, like the
HMI. Why the reset does not follow is not recovered.

## Open

- What the navigation core waits for (above).
- The callers of the public id, MPK hash and SWKEK services were not seen in any
  boot, so these answers are untested; so is a run without `secure-key`.
- `BtStack` after its first save, and `nv_navigation` after a clean shutdown, when
  it would save its archive.
- `nw_phone_book` can also delete its domain when it stops for one particular
  shutdown reason (probably a factory reset). Not tried, and it needs the unlock
  that fails here.
