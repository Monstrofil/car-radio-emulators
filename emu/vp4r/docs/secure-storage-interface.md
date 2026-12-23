# Secure storage and the secure world interface

Raw findings from firmware USA QR40.1. Sources: `libsy_secure_storage.so` (cited
as `ss @ addr`, Ghidra image base 0x10000), `libsy_secure_storage_c.so`,
`nv_navigation`, and logs of the firmware running in `emu/vp4r`.
Unconfirmed points say "not recovered". No key values are recorded here.
The work stopped on 2026-12-23 before it was finished; see "Open" at the end.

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
| 0x404 | decryptEFWEK (0x93978) | in (32 bytes), out | output format not recovered; no caller in this library |
| 0x405 | decryptWithKEK_AESCTR (0x93550) | in, out, input length | out = input length - 16 |
| 0x406 | encryptWithKEK_AESCTR (0x93444) | in, out, input length | out = input length + 16 |
| 0x409 | queryIfSWKEK (0x940c0) | out | true when the word is 1 |
| 0x40a | genEncryptionKeys (0x94898) | three | 0x3d0 bytes of output; layout not recovered |
| 0x40b | decryptCredFile (0x94658) | key, input (256 bytes), out | |
| 0x40d | tlsSignDigest (0x96ea4) | four | output 256 bytes |
| 0x40e | deriveDSK (0x97214) | four: 48, 17 and 22 byte inputs, out (32 bytes) | |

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
  existing key found." when the file is missing or not 420 bytes.
  `persistKey` (ss @ 0x7e16c) writes a new domain over the file.

Key files seen on the dumped unit:

| file under `/datastore` | owner |
|---|---|
| `Navigation/NaviSecureKey` | nv_navigation |
| `Vehicle/UserPINSecureKey` | vs_can |
| `coral_dr/DrSecureKey`, `coral_dr/VstSecureKey` | Positioning.exe |
| `networking/Phonebookkey` | nw_phone_book |
| `wlan/WlanSecureKey` | Wi-Fi settings (writer not recovered) |

`af_app_manager`, `af_aggregator` and `BtStack` also use secure storage; their
key file paths are not recovered.

## When the keys do not match

A radio's eMMC dump booted in the VM, whose stand-in has other keys. First boot
on a fresh disk (`pas_debug.log`):

- `nv_navigation`: ten `key blob exception` lines
  (`RetrieveSecurePersistanceData/841`; corrupt_key_blob), then "recreate new
  persistKey" (`/893`), then "Success to Load Secure Storage DATA"
  (`NaviCoreConnectingRequest/178`). No "Could not decryp" line.
- `af_app_manager`: exception at `RetrieveToken/2048`, then "Reinitialize secure
  storage" (`/2051`).
- `Positioning.exe`: "Could not unlock domain", "Removing old key: ..." for both
  of its files (`dr_backup_ReadAll/1102`, `VehicleSens_RegistNvTag/216`).
- `af_aggregator` (`ReadSecureData/1104`), `nw_phone_book`
  (`StartupHandling/812`): log the corrupt_key_blob exception.
- `vs_can`: repeated empty "exception::" (`AfterSessionCreated/37957`); that it
  is this error is inferred. `BtStack`: "Read from Secure Storage Error : 3"
  (`BTStack_BackUpInit`).

Second boot on the same disk (first 3 minutes only):

- No exception from `nv_navigation`'s key, `af_app_manager`, `af_aggregator` or
  `Positioning.exe`: their new keys work across boots.
- `nw_phone_book` and `vs_can` log the same exceptions again, and `BtStack` says
  "Error : 4". Why, and whether they ever write new keys, is not recovered.
- `nv_navigation` still says "Failed to Load Secure Storage DATA" /
  "Predictvie persistence ... doesn't exits" and `openF` exceptions
  (secure_storage.cpp(130)): the archive was never saved into the new domain
  (inferred from "navi_user.tar file not present").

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
0x404 and 0x40a..0x40e are not implemented and return failure.

## Open

- `nv_navigation` still aborts about every 2.7 minutes in the VM, now from
  `OnNavRecoveryTimerExpiry` (120 s watchdog of the navigation core), not from
  secure storage. Its cause is not recovered (the VM's graphics stand-in is a
  guess). Two relaunches were counted in one boot; no reset request was in the
  RH850 log when that boot ended after 15 minutes, and whether one comes later
  is not known.
- `vs_can`, `nw_phone_book`, `BtStack` on the second boot (above). A launcher
  option to remove old key files (`--fresh-secrets`) was not built. Candidates
  are the files in the table above, in the VM's overlay disk only.
- Not tested: `vp4r-vm test`, `run --resume` with the new device, a run without
  `secure-key`, the public id, MPK hash and SWKEK services (never called).
