# Open work on the emulated radio

State of 2026-12-23. `HARDWARE.md` lists what works. This file lists what is missing, and where unfinished
work was left when it was stopped.

## Started, not merged

The drafts are not in git. They are one folder per topic in `emu/uconnect-vp4/drafts/` on the work server:
`hw/` is a full copy of this folder's `hw/` with the draft in it. They were stopped in the
middle and **not reviewed**. They were copied while the speed changes were being made, so compare each file with
`hw/` here before merging. All of them change `cmc.c`, `omap3.h` or `meson.build` a little; merge one at a time.
`BRIEF.md` there has the working rules.

### Sound output: nearly done (`audio/`, new `hw/omap3_mcbsp.c`)
- Seen: a 40 s two-tone WAV on a USB stick, played by the stock media player (`mmecli`), came out of QEMU's
  `wav` backend as 48 kHz stereo: 440 Hz left, 1000 Hz right, 40.06 s, one 13 ms gap at the very end.
  An earlier run with several test programs had about 50 gaps; whether pauses between tests or dropouts was not settled.
- Left: review and merge; real playback (PulseAudio of WSLg, or SDL) was never tried; a switch in `cmc-vm`;
  boot with and without a sound device; the Bluetooth ports McBSP4/5; the microphone delivers silence.
- The Sigma DSP is not emulated, so volume, tone and balance are not expected to work. Its SPI traffic was
  recorded in `audio/test/spi.txt`, not evaluated here.
- Tools: `audio/test/an.py` (frequency, level, gaps of a WAV), `audio/test/tones.c` (tone per voice, in the radio).

### 2D graphics modes: mostly done (`sgx2d/`, `hw/omap3_sgx.c`, `hw/omap3_dss.c`)
- A test program (`test/blt.c`, run in the radio with the stock PVR2D library) compares each mode with its own
  reference. Last full run of the draft: 343 passed, 26 failed. Work went on after it, with partial runs only.
- Wrong in the version in git, by the same tests: YUV sources, 1555 and 4444 with raster operations and
  colour keys, raster operation 0x55, palettes, scaling down, a clip rectangle with rotation. The normal screens do not use
  them visibly.
- Still failing in the draft's last runs: palettes, point-sampled scaling to a smaller size, small YUV differences (up
  to 3 of 255; they match the matrix in the driver, so the test's reference may be at fault), some `libscreen` blits.
  The YUV test also crashed once with a bus error, and `libscreen` tests reported "Not enough memory". Not explained.
- Left: these failures, a full test run of the final draft, comparison of the normal screens, speed before and after.

### Wi-Fi: the driver talks to the chip, no network yet (`wifi/`, new `hw/mv8688.c`, SDIO in `hw/omap3_io.c`)
- Seen: the stock driver accepts the emulated 88W8688 far enough to send commands (0x00b0, 0x00ae, 0x00e0), and
  `WifiSvc` starts.
- Next obstacle: the driver repeats the same group of commands, `ifconfig` shows only `lo0`, and no
  packet was captured. Probably an answer to one of those commands is not what it expects; not confirmed.

### Bluetooth: written, not proven (`bt/`, new `hw/cmc_bt.c`)
- A controller model for HCI over UART1 with DMA exists and compiles. The last trace file was empty, so there is no
  evidence yet that the stock software talks to it.
- `WicomeSCP` and `btservice` do run in the radio without it, so the services are not switched off.
- `bt/combo/` was the beginning of a build with Wi-Fi and Bluetooth together.
- Left: get a first HCI exchange, then the phone page; later a virtual phone through a chardev, call audio, A2DP.

## Speed and memory

Done: timer clock, card read-ahead, less logging, faster interrupt lookup (menu after 74 s instead of 100 s, one run of each,
side by side on a busy PC).

- After start-up a full CPU core stays busy. The largest known part is `dev-tuner` asking for the missing tuner
  at I2C 0x62: try a simple stand-in. `ReadDisturbService` also costs time.
- Memory is about 630 MB. The firmware's start code also accepts 256 MB and 128 MB of RAM; the model would have to report that
  in its SDRC registers, not only pass `-m`. How much the real radio has is not recovered. A smaller `tb-size`
  (128) saved about 235 MB in one test; its cost in speed is unknown.
- The cost of the window itself (SDL through WSLg) was never measured.
- The test pair is `tools/ab.sh` and `abstat.sh` (paths in them need adapting).

## Not started

- Clicking in the SDL window is not confirmed by a test (VNC and `cmc-vm touch` are).
- Vehicle data: CAN on V850 channel 6, buttons, climate, vehicle configuration in FRAM.
- Tuner, satellite radio, GPS (UART2), cellular modem, Apple authentication chip, camera input.
- 3D graphics (OpenGL ES), needed for maps.
- USB network adapter: the firmware has `devn-asix` and `devn-rtl8150`; maybe the shortest way to a network.
- Date and time across power off; reset by the V850.
- Never tried: SD card slot, reset by software, installing an update over USB, other firmware versions.
