# The touch panel controller, as the stock driver uses it

USA QR40.1 (`USA-ASO-8.4-QR-40.1.0-20220821-Q0J0`), from
`/proc/boot/lib/dll/libmtouch-atmel-vp4.so.1` (Ghidra decompilation, image base
0x10000), `i2c_lib.so`, and the running guest in `emu/vp4r`
(2026-12-23). Not checked on a physical radio.

## Wiring

| What | Value | Where from |
|---|---|---|
| Driver | mtouch module `atmel-vp4`, loaded by `screen` | `graphics.conf`, `/usr/lib/graphics/jacinto6` |
| Bus | `/dev/pasi2c4` = `i2c_rm -u4` = I2C5, 0x4807c000, SPI 60; 400 kHz | `i2c_lib.so` base table (file offset 0x279c, units from 0), `pidin irqs` |
| Address | 0x4a | `graphics.conf` |
| CHG (interrupt) | GPIO3 (0x48057000) pin 9, falling edge; QNX vector 1073 | `atmel_platform_tp_init` (0x17528), `FALLINGDETECT` |
| Reset | GPIO2 (0x48055000) pin 30, pulsed low | same function. Not modelled: the driver also resets through T6 |
| Sensor | 1024x768, the size of the display | `graphics.conf` |

## Protocol (maXTouch object protocol)

- Register addresses are 16 bit, little endian. Information block of 7 bytes at
  0 (byte 6: object count), then 6 bytes per object: type, address, size - 1,
  instances - 1, report ids per instance.
- Start (`0x14758`): reads both, requires T5, T6 and T9 or T100, writes 4 to
  T18, writes 1 to T6 byte 0 (reset), sleeps, reads messages until report id
  0xff.
- It takes the configuration checksum from the T6 message (bytes 2-4, little
  endian; handler `0x13054`, status bit 7 = reset) and compares it with
  `CHECKSUM` of `/etc/system/config/mtouch.conf` (0x87E6CD on this build). Equal:
  nothing is written. Unequal: it writes the file's objects and backs them up
  (T6 byte 1 = 0x55).
- Per interrupt: reads T5 messages of `size - 1` bytes and the T44 count.
- T100 touch message (handler `0x13004`, installed for T100): report id, status,
  x, y (both 16 bit, little endian). Finger = report id - first id of T100 - 2,
  at most 4 fingers. Status bit 7 = contact; bits 6:4 must not be zero.
- The T9 path (handler `0x14200`, 12-bit packed coordinates) is not used by
  the model.

## Also seen

`i2c_lib.so` writes the first transmit bytes into the controller's FIFO before it
sets the start bit.

## Not recovered

What the T7/T8/T9 power-state writes of `0x13560` do on a real panel; the meaning
of `mtouch.conf`'s objects; the real panel's object table.

## State of the work in the VM (stopped 2026-12-23, work in progress)

### Observed

- With the model, `screen` loads the driver and initialisation completes (the
  only `atmel` errors are two "Failed to get object table element" lines,
  probably the look-up of the absent T9).
- Each tap is read by the driver (trace in the model: down 0x94 and up 0x15 at
  the tapped sensor position).
- `screen` counts the events on the HMI's window: in
  `/dev/screen/<GtfStatic pid>/win-4/win-4`, `metrics.total.events` was 34 after
  17 taps and 36 after one more.
- `GtfStatic` logs nothing for the taps. Its threads 1 and 2 were REPLY-blocked
  on `screen` in all samples but the first, its window had 2 posts and no more,
  and its thread 3 had logged `PVRSRVModifyCompleteSyncOps: Bad Synchronisation
  State`.

### Guesses

- That the HMI ignores the taps because its main thread is blocked, and that it
  is blocked because the GPU stand-in does not complete its sync objects.
- The ACCEPT button's position. The display still shows "Loading...", although
  `GtfStatic` logged `ACCEPT_button_displayed`; the button was never seen and its
  layout was not looked up.

### Tested and not

- `vp4r-vm test` passed every stage with the final code (1 cold boot).
- Touch was seen working in 2 `run --net` boots; the second had temporary trace
  lines in the model, otherwise the same code.
- `vp4r-vm test --resume` was stopped after "snapshot resumed": **not verified**,
  so neither are the new vmstate fields (touch, I2C FIFO, GPIO inputs).
- Not tried: `tap --hold`, VNC, the monitor's `mouse_move`/`mouse_button`, a tap
  on a resumed VM.

### Next

1. Run `vp4r-vm test --resume`.
2. With the branch that draws the HMI, tap ACCEPT and check that `GtfStatic`
   logs a reaction. If its main thread is still blocked, look at the sync
   objects in `machine/vp4r_sgx.c` first.
3. Only then try to reach the add-phone screen.

## Dragging a list (2026-12-24, European build, Settings)

`tap X Y --to X Y --hold S`, compared by the pixels of the list area:

| way | moved the list | did nothing |
|---|---|---|
| 320 px | in 1.5 s | in 1.0, 0.8, 0.6, 0.3 s |
| 150 px | in 1.0, 0.6 s | in 0.3 s |
| 60 px | in 0.6, 0.2 s | - |

Slower than about 250 px/s a list follows the finger, in both directions; faster
moves of 150 px and more do nothing. One position every 5, 20 or 80 ms gives the same result, so
the model's reports are not the reason. The scroll bar and its arrow work. The HMI's
toolkit has a flick gesture with a longest time and a shortest way (`flickMaxTime`,
`flickMinLength` in `GtfStatic`); that a fast drag is taken for a flick, for which
this list has no reaction, is inferred. No change to the model was needed.
