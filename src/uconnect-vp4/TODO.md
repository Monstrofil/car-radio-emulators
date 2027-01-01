# Open work on the emulated radio

State of 2026-12-26. `HARDWARE.md` lists what works. This file lists what is missing, and where unfinished
work was left when it was stopped. Android Auto and CarPlay have their own lists: "Open" in `ANDROID-AUTO.md`, and "Where the sources end"
and "What a real iPhone on a real radio still needs" in `CARPLAY.md`.

## Started, not merged

The drafts are not in git. They are one folder per topic in `emu/uconnect-vp4/drafts/` on the work server:
`hw/` is a full copy of this folder's `hw/` with the draft in it. They were stopped in the
middle and **not reviewed**. They were copied while the speed changes were being made, so compare each file with
`hw/` here before merging. All of them change `cmc.c`, `omap3.h` or `meson.build` a little; merge one at a time.
`BRIEF.md` there has the working rules.

### Sound output: merged (`hw/omap3_mcbsp.c`)
- All five McBSP ports; McBSP2 feeds the audio DSP, which drives a QEMU audio backend (`CMC_AUDIO` in `cmc-vm`). The tests
  in this section were made before the DSP was there, straight from McBSP2.
- Tested by content: a 40 s track on a USB stick, chosen by touch in the stock player, recorded as WAV. At 48 kHz
  each sample is the source's, but for 40 ms of fading in and out by the player. A 44.1 kHz track runs 0.085 % slow,
  because the radio's mixer takes 705 frames, not 705.6, for each 16 ms.
- Holes of 16 to 460 ms in the last 0.64 s of `tones` are not the model's: `underruns` and `late` stay 0, and the zeros
  are in the radio's memory. `snd_pcm_plugin_flush` makes io-audio blank fragments that are still to be played (it
  seems to test the "filled" flag of the wrong fragment; computing that gives the measured holes). The player is not affected.
- After a stall of the PC the model makes up 4 ms and holds the sound up for the rest (`late` counts those frames). With
  16 ms, a DMA interrupt could get lost and the rest of the track was damaged. A run with 18 provoked stalls is now
  clean. No sample is lost in the WAV; live sound may break up.
- **Open: the first play after a boot can stumble.** In 2 of 10 boots the player ran dry within the first 1.2 s and part of the
  DMA ring was heard twice; once the track then ran 0.67 s late and lost its last 0.64 s. 14 restarts of the
  track in one boot were clean. For 2 to 3 s after the touch the emulated CPU is at 95-99 % and hardly waits for the PC (seen in
  four clean boots), so a too slow CPU is the likely cause; the two bad boots were not measured.
  Since the tuner is emulated: 9 first plays in 9 boots clean (6 of them with another `tb-size`, see below). That does not prove it gone (at 2 in 10, nine clean ones
  happen by chance in 13 % of cases). The CPU is still full for about 1.4 s after the touch. A host profile of that time: looking up translated
  code 30 %, running it 23 %, devices and the rest of QEMU 21 %, address translation 15 %, translating new code 7 %; a later play in
  the same boot looks the same. So no single cost to remove.
- **A full buffer for translated code goes with a repeated piece of sound.** QEMU then drops all its translated code. With `tb-size=256`
  that came in 5 of 6 boots within 32 s after the first play, and in these 5 the player repeated or skipped 0.67 s (the DMA ring)
  once, 19 to 32 s into the track; the sixth had neither. The size is now 512: 4 boots, no drop, no jump. The moment of the drop
  was not recorded, so the cause is likely, not proven. An earlier test (3 boots, `tb-size=232`) had heard nothing.
  The buffer is 60 % full after the first track and grows with each new function used, so in long use this can come back.
- `tlb-jump-cache.patch` (upstream c885271538b4) and 4 KiB pages: without them QEMU could run the code of a library that is no longer
  mapped. This machine did run with 1 KiB pages; no crash from it was ever seen here. Three boots each with and without:
  CPU time in the 3 s after the first touch 2.1-2.2 s against 2.0-2.7 s, after the first play 1.9-2.6 s against 1.8-2.2 s. No
  difference to be seen, and the first seconds of all these plays were clean.
- Seen once with the 16 ms version: 26 ms of silence with 1254 `underruns` while a track was repeated. Not explained, not seen again.
- Left: live playback (PulseAudio, SDL, ALSA) was never heard; Bluetooth voice McBSP4/5 records silence. The microphone (McBSP2 receiver) now works: `hw/cmc_mic.c`, `cmc-vm mic`, `CMC_MIC=live`.
- Tools: `drafts/audio/test/an.py` (frequency, level, gaps of a WAV), `drafts/audio/test/tones.c` (tone per voice, in the radio).

### Audio DSP: works (`hw/adau144x.c`, `hw/adau144x_core.h`, `AUDIO.md`)
- Left: a few instructions of its program without a known effect; chimes and prompts were not heard; outputs 8 and 9 were silent in
  all tests, their use is unknown; the 44.1 kHz and stall tests of McBSP2 were not repeated behind the DSP.

### Tuner: works (`hw/si476x.c`, `TUNER.md`)
- Left: the HD Radio processor; commands 0x1E and 0xF1; markets other than NA and EU were not run.

### 2D graphics modes: done but for palettes and video (`sgx2d/test/`, `hw/omap3_sgx.c`, `gpu/`)
- A test program (`test/blt.c`, run in the radio with the stock PVR2D library) compares each mode with its own
  reference. Fills, copies, raster operations, colour keys, blending, rotations, moves within a picture agree.
- Straight alpha: the test expects `a * a + b * (1 - a)` for the alpha of the result. The driver's program computes
  `a + b * (1 - a)`: the test is at fault.
- Scaling to a smaller size without a filter: where the exact place is the border between two texels, this takes the one
  before, the test the one behind. What the GPU does is not known.
- Changed after the last run in the radio, and only covered by `tests/`: rotated copies without blending, palettes of 256
  colours, the order of the bytes in YUY2 and UYVY.
- Not drawn: palettes of 2 and 16 colours, and video through `PVR2DBlt3DExt` (NV12, I420, YV12, YUY2 and UYVY with a matrix).
  Their programs need float instructions of the SGX530, which `gpu/` does not know. The draft in `sgx2d/` replaces them in C.
- The `libscreen` blits of the test do not reach the GPU: the library draws them itself. "Not enough memory" for its NV12
  pictures is not explained.
- Speed on a busy server, 320x240, before -> now: copy 16 -> 4-16 ms, fill 4-17 -> 3-6 ms, blending 32-41 -> 55-80 ms, raster
  operation 14-43 -> 78-159 ms. The screens of the radio were as before. The rate of the menu's pictures was not measured.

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

Done before: timer clock, card read-ahead, less logging, faster interrupt lookup (menu after 74 s instead of 100 s, one run of each,
side by side on a busy PC).

- `idle-branch.patch`: the QNX kernel idles in a branch to itself, without WFI. QEMU now sleeps there.
- The card had 16 GiB instead of 15007 MiB, and `antiReadDisturbService` read it without a pause. Fixed in `mkemmc.py`.
- Measured on the busy work server, two boots each, before and after these two: the last service starts after 57 and
  55 s before, 58 and 60 s after, so booting is not faster. The CPU thread at rest took 97-99 % of a core before and takes
  25-30 % after. That state comes about 200 s after the start; until then the firmware still starts services.
- What is left at rest: about 1750 interrupts and 3900 system calls a second. The programs in
  the radio use about 3 % of the time. Booting is limited by the emulation of the CPU, 80-100 % for the first 40 s.
- Memory was about 630 MB with `tb-size=256`. With 512 it was 550 MB 2 minutes after the start and grows with the translated code, by up to 512 MB in all. The firmware's start code also accepts 256 MB and 128 MB of RAM; the model would have to report that
  in its SDRC registers, not only pass `-m`. How much the real radio has is not recovered. A smaller `tb-size`
  (128) saved about 235 MB in one test; its cost in speed is unknown.
- The cost of the window itself (SDL through WSLg) was never measured.
- The timers do not lose ticks any more, up to 5 s of them. The guest's clock therefore keeps the time of the PC, and every
  timeout in the firmware lasts as long as on the radio. Before, on a busy PC, the guest's clock ran at a third of that
  speed, which hid how slow the CPU was: a PC that is too slow shows it in timeouts now. Measured over a boot on a busy
  server: 160284 ticks raised, 160284 taken, none lost, at most 3.2 s behind for a moment. A `date` that seems to lose
  time in the boot does not: the clock service sets it, from the V850's clock.
- The test pair is `tools/ab.sh` and `abstat.sh` (paths in them need adapting).

## Not started

- The window in the sandbox was tried on an X server (picture, mouse), not on WSLg or Wayland. PulseAudio in the sandbox: not tried.
- Vehicle data: gear, speed and day/night on V850 channel 6 are modelled (`cmc-vm car`, for Android Auto). Left: other CAN signals, the rest of the vehicle configuration in FRAM, a real reversing-camera trigger.
- HD Radio processor (I2C1, 0x17) beyond the version answer for updates (`CMC_HD=yes`), satellite radio, GPS (UART2), cellular modem, Apple authentication chip (a stand-in
  with a key of your own is there for tests), camera input.
- 3D graphics (OpenGL ES), needed for maps: the vertex and pixel programs of the SGX530 need its float instructions, which
  `gpu/` does not know.
- USB network adapter: the firmware has `devn-asix` and `devn-rtl8150`; maybe the shortest way to a network.
- The boot loader of the V850 (`reset` into it, version), which an update uses.
- Snapshots: no device describes its state (`cmc_no_vmstate`).
- Never tried: SD card slot, installing an update over USB, other firmware versions.
