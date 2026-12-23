# Secure storage: how it works and how the firmware uses it

Firmware USA QR40.1 (QNX 6.6, TI DRA74x). State of 2026-12-23. This is the
explanation; addresses, offsets and the source of each fact are in
[`secure-storage-interface.md`](secure-storage-interface.md).
From reading the libraries and from logs of the firmware in the VM
(`emu/vp4r`). No key values are recorded. Points marked
**not recovered** are open, not assumed.

## In short

Some services keep private data (navigation state, vehicle PIN, phone book,
app tokens) in encrypted folders on the eMMC. The key of each folder lies next to
the service's data, but wrapped with a key that only the processor's secure world
can use. A copy of the eMMC therefore holds the data and the wrapped keys, but
cannot be opened on another processor or in a VM.

## The path of a request

```
service (nv_navigation, vs_can, Positioning.exe, ...)
  | links
libsy_secure_storage.so          C programs use libsy_secure_storage_c.so (sy_*)
  | QNX message to a thread of the same process
"smc #1"                         r0 = service number, r3 = physical address of the parameters
  |
secure world of the processor    r0 on return: 0 = success
```

There is no driver and no central key service: every process makes the call
itself, from a thread that raises its own I/O privilege. The parameters are a
page of 32-bit words: a count, then physical buffer addresses and sizes.

The services that matter for storage:

| number | purpose |
|---|---|
| 0x014 | random bytes |
| 0x405 / 0x406 | decrypt / encrypt with the KEK |
| 0x402 / 0x403 | decrypt / encrypt with the CEK |

The others (public ID, key hash, key generation, credential file, TLS signing,
DSK) are listed in the contract. In the VM only 0x014, 0x405 and 0x406 were seen.

## The keys

```
key inside the processor          (how KEK and CEK derive from it: not recovered)
  |-- KEK  wraps -->  domain key file, one per service, on /datastore
  |                     | with a seed from the service
  |                     v
  |                   fs-crypto domain key  -->  one folder in /secure_storage
  `-- CEK  wraps -->  credential blobs built into the library
```

- **KEK and CEK** never leave the secure world. The names say AES-CTR; the result
  is 16 bytes longer than the input. Key size, the meaning of the 16 bytes and
  which of the keys is unique per unit: not recovered.
- **Domain key file**: 420 bytes, the KEK encryption of a 404-byte block with a
  magic at both ends, the domain number, the volume's `storage_id`, four random
  values and a SHA-512 over it all.
- **Folder key**: one of the random values XOR the SHA-512 of a 64-byte seed that
  the service passes in. The file alone is not enough, even after unwrapping.

## Files and partitions

| path | partition | content |
|---|---|---|
| `/secure_storage` | `/dev/sd1t177.13`, QNX6 with fs-crypto | one encrypted folder per domain |
| `/secure_storage/storage_id` | same | 64 random bytes, not secret; ties key files to this volume |
| the key files below | `/datastore`, `/dev/sd1t177.10` | wrapped domain keys |

| key file under `/datastore` | service |
|---|---|
| `Navigation/NaviSecureKey` | `nv_navigation` |
| `Vehicle/UserPINSecureKey` | `vs_can` |
| `coral_dr/DrSecureKey`, `coral_dr/VstSecureKey` | `Positioning.exe` |
| `networking/Phonebookkey` | `nw_phone_book` |
| `networking/bt_encryption_key` | `BtStack` |
| `wlan/WlanSecureKey` | Wi-Fi settings (which program writes it: not recovered) |

`af_app_manager` and `af_aggregator` keep theirs in `/fs/etfs` (`am_key_blob`,
`key_blob`), on another eMMC partition.

## Opening a folder, step by step

1. The service reads its 420-byte key file. Missing or of another size: "No
   existing key found".
2. The library has the secure world decrypt it with the KEK (0x405).
3. It checks magic and SHA-512 (else `corrupt_key_blob`) and compares the
   `storage_id` with the volume's (else `storage_id_match`).
4. It computes the folder key and unlocks the QNX fs-crypto domain with it.
5. The service uses normal file calls; the file system encrypts and decrypts.

A new key goes the other way: random values, a new domain and folder, then the
block is encrypted with the KEK (0x406) and written over the old key file.

## When it fails

Two failures look alike but end differently:

| what happens | result |
|---|---|
| **The secure call itself fails.** Error "Could not decryp with CEK" (the library uses this text for the KEK too) | `nv_navigation` aborts at every start. When no relaunch is left, the system manager asks the RH850 for a reset. |
| **The call succeeds with another key**, so the block is garbage: `corrupt_key_blob` | It depends on the service, see below. |

In the second case (measured over a first and a cold second boot):

- `nv_navigation`, `af_app_manager`, `af_aggregator` and `Positioning.exe` replace
  their keys and have no key error on the second boot.
- `BtStack` deletes its key file and makes a new one on the second boot. It then
  reports another error, because it has not saved any data yet.
- **`vs_can` and `nw_phone_book` never recover.** They make a new key only when the
  file is missing or has the wrong size, and here it is present but unreadable. They
  log the error on every boot and work without their stored data. This is how the
  firmware is written; with the two files deleted, both made new keys, and the boot
  after that was free of errors.

**Data behind a
replaced key is lost for good**, because the folder key existed only in the old
file. Consequence for a real radio (derived from the above, not tried): moving an
eMMC or its image to another processor loses this data, and nothing else restores
it than the original processor with the original key file.

## In the VM

The real KEK is not in a dump and was not looked for. On the branch
`qemu-vm` the secure call does no work, so the first row above
applies. The branch `qemu-vm-secure` has a stand-in with keys that belong to the
VM, so the second row applies: the firmware behaves like a radio whose keys were
replaced. It uses AES-256-CTR by our choice; it says nothing about the real
cipher. Services whose result is not understood, or is checked by somebody outside
the VM (key generation, credential file, TLS signing, DSK, EFWEK), are logged and
fail.

The VM's keys are in `secure.key`, next to `state.qcow2`; what the guest wrote with
them is useless without them. `vp4r-vm reset` forgets the disk and keeps the keys.
`vp4r-vm fresh-secrets` forgets the keys, the disk and the snapshots of this
`VP4R_VM_NAME` and dump, and nothing else; it refuses while that VM runs. The next
boot is a first boot again, with the radio's own key files from the read-only dump,
so the errors above return.
