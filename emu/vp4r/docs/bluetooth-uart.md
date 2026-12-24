# Bluetooth HCI UART: devc-seromap_hci-qcabt (QR40.1, USA-ASO-8.4)

Source: decompilation and disassembly of `devc-seromap_hci-qcabt` (IFS segment 2,
file of 2018-08-09, ELF base 0x08048000), and the HCI log of the firmware running
against the virtual controller in `emu/vp4r` (2026-12-23). Nothing
here was observed against the real chip.

## Start (startup_4s_my18.sh, pidin in the VM)

`devc-seromap_hci-qcabt -v -i0 -u8 -E -a -f -S -o priority=65 -I 9216 -B 3000000 -g 0x4805d000,170 0x48422000,103`

- UART8 `0x48422000`, IRQ 103; devices `/dev/serbt8`, `/dev/serfm8`, `/dev/sergps8`.
- `-g`: GPIO6 bank `0x4805d000`, gpio 170 = GPIO6_10, Bluetooth enable.
  `reset_device` (0x804b518): clear, 50 ms, set, 260 ms, host UART back to 115200.
- `-a -f`: hardware flow control with auto-RTS.

## Init sequence (0x804ced0)

The driver matches events by these bytes (from the event code, after `04`):

| Sent | Accepted answer | Check at |
|---|---|---|
| HCI Reset `0c03` | `0e 04 01 03 0c ..` | 0x804ccc8 |
| `FC48 <code of 115200>` | `ff 02 92 01` | 0x804cd10 |
| `FC48 <code of -B>` (if different) | `0e 04 01 00 00`, then at the new rate `ff 02 92 01` | 0x804cc24, 0x804cd10 |
| `FC00 19` (version) | `ff len>5 00 02`, rom_ver u16 at +0x0A, soc_id u32 at +0x0C | 0x804cdec |
| `FC00 1E len data` (TLV, up to 243 bytes) | `ff 03 00 04 <status 0>` | 0x804cc7c |
| HCI Reset | as above | |

- No answer is awaited for a patch segment when bit 0 of file byte 14 is set,
  except the last one (0x804cfde).
- The wait is 1 s ("Command Acknowledgment Timed out"), events that do not match
  are skipped (0x804ce74).
- Baud codes (table 0x8057540): 0=115200, 14=3000000, 15=4000000, 17=3200000,
  18=3500000, others standard.
- SoC table (0x80574f0): (soc_id, rom) (0x11, 0x0200)=2.1, (0x22, 0x0300)=3.0,
  (0x44, 0x0302)=3.2; files `/etc/bluetooth/rampatch_tlv_X.tlv`, `nvm_tlv_X.bin`.
- NVM tag 2 is the BD_ADDR; the driver overwrites it with the constant at
  0x805431c (`11 22 33 44 55 66`).
- Script: for boards without OTP address support (`bt_otp_support=0`) it writes
  `/dev/shmem/BTAddress` and `/etc/bluetooth/hci_reset` to `/dev/serbt8`.

## After init

H4 types 1-4, plus 8 (FM) and 9 (GPS) channels of the shared transport
(`parse_tx_packet` 0x804ad20). No in-band sleep (IBS) bytes.

## Not recovered

Which SoC version the radio carries; the real chip's version answer (product_id,
patch_ver), LMP features and OTP address; whether it sends more events than the
driver waits for; BtStack behaviour: it leaves scan enable at 0 without an HMI; it did not answer
IO Capability Request when the peer authenticated 50 ms after connecting, and
did when the peer waited 3 s; it answers with IO capability 0 (DisplayOnly), no
MITM, no bonding, and rejects numeric comparison with a DisplayYesNo peer.

## nw_bluetooth: who may connect (USA QR40.1, `nw_bluetooth`, base 0x08048000)

Seen in the QEMU VM, 2026-12-23.

| Address | What |
|---|---|
| `0x810f9ae` | incoming connection: reads `CSystemStatusHandling` byte +4 (getter `0x814fc5c`); at `0x810f9b2` accepts only if it is 3 |
| `0x814ffd4` | setter of byte +4, "SetRequestedScanMode"; values 0 `SCANMODE_ALL_INVALID`, 1 `VALID_INQUILY`, 2 `VALID_PAGE`, 3 `ALL_VALID` |
| `0x810e6b8`, `0x8121d2e` | the only places that set 3: `evSetDiscoveryModeRequest` in the Ready and Pairing states |
| `0x8157ee0` | `SendCommandSetScanMode` wrapper; callers pass 0 or the stored value |

- Guest log (`/dev/shmem/pas_debug.log.1`) at a refusal: `Device is not
  authorizing device(...)`, `Reject Connection from f0:f1:f2:f3:f4:f5`,
  `NG_REJECT_CONNECTION_LOCAL_DEV`.
- A breakpoint at `0x810f9b2` (gdb stub) read 0 there. With the register set to 3
  (diagnostic only) the stack accepted the connection, registered Handsfree,
  Generic Audio, Audio Sink, AVRCP and MNS records, answered IO capability
  DisplayYesNo with MITM, and about 30 s after User Confirmation Request, with
  nobody to confirm, sent the negative reply.
- Condition under which a paired phone is accepted: not recovered.

## BtStack and secure storage

`BtStack` links `libsy_secure_storage.so` and `libsy_secure_storage_c.so`
(`sy_openR`, `sy_read`, `sy_openW`, `sy_write`, `sy_retrieveKey`, ...). In the VM,
which cannot unlock the radio's secure storage, its backup read fails at start:
`#BTStack_BackUpInit# Read from Secure Storage Error : 3`. Meaning of error 3 and
what the backup holds (link keys are likely) are not recovered. `nw_bluetooth` and
`BT_Service` do not link the library directly.
