# qemu-vm: the VP4R firmware in QEMU

To continue the work, read [HANDOFF.md](HANDOFF.md).

A QEMU machine (`-M vp4r`) for the head unit's TI DRA74x SoC. It boots the stock
QNX boot IFS from an eMMC dump, and the firmware mounts its own partitions and
starts its own services. No radio is needed.

```sh
./vp4r-vm build                         # first build downloads and compiles QEMU, a few minutes
./vp4r-vm run                           # unmodified firmware, console on the terminal
./vp4r-vm run --shell                   # the same with a root shell on the console
./vp4r-vm run --net                     # with a USB Ethernet adapter, see Network below
./vp4r-vm run --vnc                     # the head unit's screen on 127.0.0.1:5900
./vp4r-vm run --sdl                     # a window with the screen and the front panel, for the mouse
./vp4r-vm tap 512 471                   # second terminal: touch the screen
./vp4r-vm key mute                      # second terminal: press a button of the front panel
./vp4r-vm knob volume 3                 # second terminal: turn a knob
./vp4r-vm run --display external-10     # another screen, with its own touch driver
./vp4r-vm run --android-auto stand-in   # an Android telephone in the car's USB socket
./vp4r-vm car speed 50                  # second terminal: drive; also gear, light and the telephone's cable
./vp4r-vm mic hello.wav                 # second terminal: say it into the microphone; also run --mic
./vp4r-vm check                         # what no guest may do to QEMU; needs no firmware
./vp4r-vm test                          # display check, then the unmodified firmware, stage by stage
./vp4r-vm speed                         # how fast this VM is or was, for a report
./vp4r-vm run --resume                  # continue from a snapshot of a booted system, seconds
./vp4r-vm phone pair                    # second terminal: drive the virtual phone
./vp4r-vm reset                         # forget everything the guest wrote
./vp4r-vm fresh-secrets                 # the same, and also the VM's keys and snapshots
```

Ctrl-A X quits. `--dump NAME` picks another folder of `firmware/` that has
`raw/emmc_sd1.img`; `--gdb` opens a gdb stub on `localhost:1234`; `--snapshot`
throws away this run's writes. Logs go to `scratch/qemu-vm/<dump>-<name>/`: `console.log`,
`devices.log` with the first access to each register that has no model, and
`rh850.log` with what was said on the RH850 links.

The VM shows the chip identity of the dumped unit (DIE_ID and MAC fuses) if
`firmware/<dump>/die-id` exists.

The guest's graphics are drawn with Vulkan on the host's CPU, with lavapipe (package
`mesa-vulkan-drivers`), or with `VP4R_GPU=gpu` on its GPU: `docs/gpu-renderer.md`.

The radio's time follows what its processors have done, 2 ns for each instruction. On
a slow or busy computer the radio gets slower and does not notice. `--clock host`
gives it the computer's time: faster, if the computer is fast and has nothing else to
do; see [below](#what-does-not).

`VP4R_VM_NAME=foo` gives a separate QEMU build, disks and log folder, so several
copies can be developed and run side by side. `VP4R_VM_JOBS` limits the compiler
jobs (default 4). `./vp4r-vm exec COMMAND` runs a command beside a running VM: it
sees the same `/tmp` (sockets), `/work` (logs) and `/src` (QEMU source and build).

Everything runs directly in WSL or Linux (built on Ubuntu 22.04), without Docker and
without root: the build tools are unpacked into `~/.cache/vp4r-vm`, and `bubblewrap`
gives QEMU a file system that holds only what it needs, the dump read-only.
Building runs in a sandbox that keeps the host's files as they are. Everything
that a guest talks to (`run`, `test`, `check` and the rest) runs in a stricter
one: no network, no capabilities, another user id, of `/etc` only what the
libraries read, and QEMU itself read-only. `--net`, `--vnc`, `--gdb`, and `--sdl`
with a display that is not local, need the host's network for a port on
`127.0.0.1`, and then get all of it. Where systemd runs and root starts the VM, all
its programs together get at most 10 GB of memory (`VP4R_VM_MEMORY`); there is
no limit for the disk and no filter for system calls.

## What works

Checked with `USA-ASO-8.4-QR-40.1.0`:

- QNX startup, SMP kernel on two Cortex-A15, 2 GiB RAM, the stock boot script;
- the eMMC driver, all nine partitions (also the encrypted `/secure_storage`) and
  the hash-verified component IFS chain;
- `startup_4s_my18.sh` through `*** Launch System Manager ***`, then PAS services;
- both USB 3 (xHCI) controllers with the stock `io-usb-otg`, and with `--net`
  a USB Ethernet adapter, see Network below;
- a virtual RH850 (below): it keeps the clock (the host's local time), the door status
  is answered, `ss_power` gets its startup confirmation, power request, ignition,
  voltage and heartbeats, and answers the heartbeats;
- Bluetooth: a virtual controller and phone, see below;
- a display controller with a QEMU console, and TILER page remapping (checked
  with a test picture);
- `screen` and its PowerVR driver run against a stand-in for the GPU's microkernel;
  the guest's own shaders are translated and run with Vulkan on the host. Seen
  right in the running VM: the disclaimer and the pages Apps, Climate, Controls,
  Media, Phone, Settings and Nav, and the navigation map;
- the HMI (`GtfStatic`) on the unmodified image: the disclaimer about a minute
  after the start, then the home screen; it reacts to touches;
- the front panel under the screen: volume, tuning, mute, screen off, climate. Click
  it in the window of `--sdl`, or use `key` and `knob`:
  [docs/front-panel.md](docs/front-panel.md);
- video: the firmware's codec decodes H.264 with a model of the chip's decoder, and the
  start animation plays: [docs/video-decoder.md](docs/video-decoder.md);
- the other screens that the firmware can drive, each with the touch driver that goes with
  it: 10 and 12 inch with USB touch; two of them behind a video cable, only in diagnostic
  starts: [docs/displays.md](docs/displays.md);
- Android Auto by cable with the genuine app: picture, touch, buttons, sound, microphone,
  day and night, driving, unplugging: [docs/android-auto.md](docs/android-auto.md).

## Answers that do not come from the hardware

The machine is made for one firmware build and one unit's strapping. These answers
are there because a program wants them, and tell nothing about a real radio:

| Where | What the guest sees |
|---|---|
| Clock domains | always "functional"; the one of the GPU reads `0x702`, the value its driver compares with |
| PLLs | locked, as the replaced IPL would leave them |
| Reset cause (`RSTST`) | always a cold reset, also after the guest's own restart |
| Touch sensor | the configuration checksum that the unit's `mtouch.conf` names, so its driver never writes a configuration |
| General purpose timers, with `--clock host` | up to 5000 overflows that a busy host delayed are delivered later, one by one; a real timer loses them |
| GPU microkernel | not run: the entry points of this build are recognised, see [docs/graphics.md](docs/graphics.md) |
| Secure world | a stand-in with keys of its own, see [docs/secure-storage.md](docs/secure-storage.md) |
| Sound clock, only with `--audio` or, for the microphone, `--mic` | waits up to 250 ms for a guest that is late; the number of waits is printed at the end, see [docs/sound.md](docs/sound.md) |
| Climate unit, ESC and stop-start buttons | a stand-in that follows the buttons and the Climate page; there is no air and no engine, see [docs/front-panel.md](docs/front-panel.md) |
| Reset request of an IPU2 core | starts that core again; how far it reaches in the chip is not known |

The files here are GPL-2.0-or-later, the patches under the licence of the QEMU
files that they change.

## What does not

- **The GPU leaves out what it does not know**, and logs it, once each: see
  [the list](docs/gpu-renderer.md#not-supported-and-reported). Nothing was left out
  on the pages above.
- **Data a radio encrypted stays unreadable.** The secure world is a stand-in with
  keys of the VM, so most services replace their key files. `vs_can` and
  `nw_phone_book` never do and log an error on every boot; that is how the
  firmware is written. See
  [docs/secure-storage.md](docs/secure-storage.md).
- **An "App Update Failed" window can appear** some minutes into the boot; Cancel
  closes it. Two different things lead there:
  - **An installation takes more than the 2 minutes the app manager allows**
    ("InstallUpgrade TimedOut", seen with the largest file, 20 MB). The Java service
    `af_ams` is bound to CPU 0, which it keeps fully busy; smaller files took 53 to
    125 s. The cause is the speed of the emulation, see
    [what keeps CPU 0 busy](#what-keeps-cpu-0-busy). Not explained: twice its log
    stood still for 76 s.
  - **`af_ams` ends at its start** (all 7 boots logged early on 2026-12-24, 1 of 16 later) and
    the app manager then clears its cache. It ends like that when
    `/fs/tmpfs/Logs/Appfw`, its log folder, is missing: removing only the folder in
    the VM gave the same end. The start script makes the folder after `waitfor
    /dev/rpmsg-dce`, a device that IPU2's program announces. Without a model of
    IPU2 that wait ran its full 5 s. Since the program runs (see
    [IPU2](#ipu2-and-dsp1)) the folder exists before the unit has set its clock, and
    `af_ams` stayed alive in both boots looked at. That the delay was the cause in
    the boots that failed by themselves is inferred.
- **Most of the RH850's protocol is missing.** Requests from `vs_can`,
  `ss_logger`, diagnostics and others are logged as `UNKNOWN` and not answered.
- **With `--clock host` early boot can miss its answer on a heavily loaded host**:
  `UpdateRTC` and `quickci_app` wait less than a second. In some boots `quickci_app`
  starts its door update and never completes it, with no error on the console. One
  cause was the page table engine's shared budget (fixed). In 1 of 130 starts since
  then `quickci_app` was not started at all, after an unusually slow mount of the
  eMMC; the cause is not known. Holding QEMU for 12 s during the mount did not bring
  it back.
- **With `--clock host` the menu may never come on a busy computer.** The firmware
  gives up on programs that are too slow for it. On a server with a load of 30 to 50 on
  20 processors 6 of 8 complete starts ended after the first picture. With the counted
  clock (the default) all 5 starts passed, in 6 to 9 minutes, and in one of them the
  menus answered 37 taps after 0.2 s (median), at most 1.1 s.
- **Kernel crashes with the counted clock (fixed).** One host thread runs all
  processors in turn. While one CPU waits for the other, QNX's idle loop calls itself,
  128 bytes deeper each time. With turns of up to 10000 instructions a dump had 101 such
  frames, 5 KiB beyond the end of the 8 KiB stack, and 2 of 11 starts ended in a crash
  of the kernel. A turn is now 2000 instructions, also if a timer interrupts it (patch
  0008, test `icount_turns`). With `--clock host` the computer can stop one CPU's thread
  as well, for much longer; whether that explains the rare hang above is not known.
- **The console went silent in one `--shell` run** while the guest went on
  running; the cause is not known.
- No Wi-Fi, sound of the radio stations ([docs/sound.md](docs/sound.md)), DAB or NOR flash. USB has only the Ethernet adapter
  and what QEMU itself offers; device (gadget) mode is not modelled. The tuner is
  the only device on the I2C buses besides the touch controller; `devices.log`
  names the addresses that nothing answers.
- Flashloader mode (`--boot-mode 1`) starts, but cannot install an update package:
  its key is unwrapped inside the real chip ([docs/europe.md](docs/europe.md)).
- The tiled (8/16/32-bit) TILER views are plain RAM; only page mode remaps.
- The video decoder takes a shortcut inside, and knows only progressive H.264
  ([docs/video-decoder.md](docs/video-decoder.md)).
- Timing is not the radio's. Do not measure performance here.

## What is missing

The unmodified firmware boots, runs its services and shows its HMI, which can be
operated by touch (2026-12-23). The parts below are merged; `test` covers the
display, the RH850 heartbeats, the Bluetooth chip's start and the HMI's first
pictures, nothing else of them.

| part | works | missing |
|---|---|---|
| HMI and touch | the disclaimer, home (Apps), Settings, Media, Climate, Controls, Phone and the navigation's loading page appear and react to taps; four images compared with their files are identical | camera layer not seen; video from the Media page not tried |
| Secure storage | stand-in with keys of the VM; five of seven services replace their keys, and the new keys work after a cold boot | services 0x404, 0x40a, 0x40b, 0x40d and 0x40e fail on purpose, see [the findings](docs/secure-storage-interface.md#services-that-stay-unimplemented) |
| Navigation | starts, reports ready to the HMI after about 100 s, and draws; no abort in 12 minutes, 8 of them with the page open. Without GPS the map opens in the centre of San Antonio: a preset of the software, which stays the same when the unit's navigation files are deleted | GPS |
| Bluetooth pairing | controller and pairing path, with `--rh850=--no-startup` | stock software takes a new phone only after "add phone" and a confirmation on the screen. Both should be possible now, not tried |
| Radio | FM and AM tuning, seek, RDS, from a file of made-up stations; American and European region, see [docs/tuner.md](docs/tuner.md) | sound of the stations, HD Radio, DAB, traffic messages |
| European build | Europe 39.2.0 boots, `test` passes, see [docs/europe.md](docs/europe.md) | its navigation map; 39.5.0 |
| Android Auto | by cable, a session with the genuine app 18.1 on a virtual telephone, see [docs/android-auto.md](docs/android-auto.md) | slow with the counted clock, breaks off under load with `--clock host`; Google Maps, calls and everything that needs an account; without a cable |
| RH850 | clock, doors, power, ignition, heartbeats | most other requests are logged as `UNKNOWN` |
| Sound | `run --audio`: the firmware's own samples of each serial port as WAV files, and an approximation of the loudspeakers, with source and volume; media from a USB stick through the HMI; `run --mic`: a WAV file for the microphone, see [docs/sound.md](docs/sound.md) | the exact Dirana3 (its program is in no dump), navigation voice and phone in the approximation; `--mic` was not tried with the genuine Android Auto app |
| IPU2 | its two Cortex-M4 cores run the stock program, which decodes H.264 with IVA-HD, see [docs/video-decoder.md](docs/video-decoder.md) | codecs other than H.264, the encoder |
| Others | - | Wi-Fi, DSP1, NOR flash, dumps other than these two |

Suggested order:

1. Pair the virtual phone through the HMI (Phone, "Do you want to pair a phone?").

How secure storage works: `docs/secure-storage.md`.

## How it fits together

| File | Purpose |
|---|---|
| `machine/vp4r.c` | the board: memory map, interrupts, IPL stand-in |
| `machine/dra7_devices.c` | UART, GPIO, I2C, HSMMC, timer; a register file for the rest |
| `machine/dra7_ipu.c`, `dra7_mailbox.c`, `dra7_xbar.c` | IPU2 and what joins it to the main CPU, see [below](#ipu2-and-dsp1) |
| `machine/dra7_iva.c`, `dra7_iva_h264.c`, `h264_mb.c` | the video decoder IVA-HD: its two cores and what joins them, the accelerators as one block, the H.264 macroblock decoder: `docs/video-decoder.md` |
| `machine/vp4r_secure.c` | secure world services of secure storage (keys in the VM's `secure.key`) |
| `machine/bootrom.S` | secure setup and CPU1 parking; `gen-bootrom.sh` makes the header |
| `machine/vp4r_dmm.c`, `vp4r_dss.c`, `vp4r_sgx*.c` | TILER, display controller, GPU |
| `gpu/vk/`, `gpu/usse/` | the GPU's drawing with Vulkan, and the translator for the guest's shaders: `docs/gpu-renderer.md`, `docs/usse.md` |
| `machine/vp4r_usb.c` | the two xHCI controllers, in the register layout the guest expects |
| `machine/usb_asix.c` | QEMU device `usb-asix`: an ASIX AX88772 Ethernet adapter |
| `machine/dirana3.c`, `radio_air.c` | the AM/FM tuner chip, and the stations it hears: `docs/tuner.md`; its approximated sound |
| `machine/dra7_mcasp.c`, `wav_file.c`, `wav_sound.c` | the serial audio ports, the files they write, and the one that the microphone hears: `docs/sound.md` |
| `guest/air-*.ini` | the stations, for `--air` |
| `guest/scanout_test.py` | display check without firmware, part of `test` |
| `patches/` | changes to QEMU itself: SD/eMMC read-ahead and block transfers and `cps` without a hflags rebuild (speed); two xHCI behaviours the QNX driver needs; two faults of QEMU, see [below](#faults-found-in-qemu); short turns of the CPUs with `-icount`, the counted clock (`0008`); failed stores of the Cortex-A15; small cores beside it, Cortex-M4 and ARM9 (`0010` to `0012`); an SDL window for one console, and the right pointer in a resized one (`0013`); the order of interrupts and device accesses on a Cortex-M (`0014`); address translations and code lookups kept across process switches, and less work with the counted clock, at device accesses and at writes beside code (`0015` to `0019`, [speed](#what-keeps-cpu-0-busy)); the window drawn without the global lock (`0020`, [speed](#the-start-animation-and-the-window)) |
| `ifs-shell.py` | derives the `--shell` boot IFS |
| `machine/dra7_edma.c` | the EDMA3 |
| `machine/rh850_spi.c` | McSPI1 as SPI slave, the RH850 is the master |
| `guest/rh850.py` | the virtual RH850: its two protocols and what it answers |
| `guest/boot.py` | runs in the sandbox: disks, QEMU command line, smoke test |
| `machine/vp4r_touch.c` | the touch panel controller, fed by QEMU's pointer |
| `machine/vp4r_panel.c`, `panel_draw.c` | the front panel: picture, buttons, knobs, lamps |
| `guest/car.py` | stand-in for the climate unit and what else the panel's buttons reach |
| `guest/tap.py`, `panel.py` | `vp4r-vm tap`, `key` and `knob` |
| `guest/mic.py` | `vp4r-vm mic` |
| `guest/speed.py` | `vp4r-vm speed` |
| `guest/drive.py` | `vp4r-vm car`: gear, speed, day or night, the telephone's cable |
| `machine/fpdlink.c`, `dcsd_touch.c`, `usb_touch.c`, `touch_pointer.c` | the other screens: the chips at both ends of the video cable, and the touch panels: `docs/displays.md` |
| `machine/usb_accessory_phone.c`, `phone_mtp.c`, `chr_queue.c` | an Android telephone on USB: `docs/android-auto.md` |
| `guest/aa_phone.py`, `aa_relay.py` | a stand-in for its Android Auto app, and the way to a genuine one |
| `phone/` | a virtual Android telephone in a machine of its own, for the genuine Android Auto app: `docs/android-phone.md` |
| `guest/bt_*.py` | the virtual Bluetooth controller and phone |

The boot ROM and the IPL are replaced, not emulated. The machine reads NVM word
0x2B from the eMMC, loads boot area A or B, and writes the strap word into the
startup header where the IPL puts it. It never loads the NOR copy, which the real
IPL prefers, and it does not check the boot IFS signature.

`--vnc` serves the display on `127.0.0.1` only (port 5900, or
`VP4R_VM_VNC_PORT`). `--sdl` opens a window on the X display of the caller; it
needs a QEMU that was configured with the SDL 2 development files installed
(`libsdl2-dev`), which `build` does not fetch; without them `--sdl` says so and
stops. The window and the mouse in it were tried on a virtual X display (Xvfb), not
yet on a real one. `--no-panel` leaves the front panel out. `VP4R_SGX_CAPTURE=1` records every GPU command with the GPU's
memory in the log folder; those files hold firmware content.

`--board-info` sets the strap word: `model_year<<24 | build_status<<16 |
area_code<<8 | display`. The default `0x02000003` is a USA unit; a European dump
needs `0x02000303`, because the area code selects the hash key of one component IFS.

`--shell` changes the boot IFS in memory: `ifs-shell.py` replaces a comment in the
startup script with `ksh` on the console. That image has no valid signature and is
only for the VM.

The dump is mounted read-only. Guest writes go to `state.qcow2` in
`~/.cache/vp4r-vm/vm/<name>/disks/<dump>/`, next to a cache of the dump blocks
already read. They are outside the workspace because QEMU is several times slower on
the Windows drive. They hold firmware content and the unit's identity, so do not
share them.

## Network

`run --net` plugs a USB ASIX AX88772 (`0b95:7720`) into the first controller,
behind QEMU user networking. The guest's port 22 is on `127.0.0.1:2222`
(`VP4R_VM_SSH_PORT` changes it); nothing else is reachable, and `restrict=on`
keeps the guest from connecting to the host or anywhere else.

```sh
./vp4r-vm run --net
ssh -p 2222 -i <unit key> -oHostKeyAlgorithms=+ssh-dss \
    -oPubkeyAcceptedAlgorithms=+ssh-rsa -oStrictHostKeyChecking=no \
    -oUserKnownHostsFile=/dev/null root@127.0.0.1
./vp4r-vm test --net          # also waits for the SSH banner
```

`--net` cannot be combined with `--resume`: `usb-asix` saves no device state.

**What this needs from the dump.** The image is unmodified, but the interface is
brought up by programs that were added to the unit of this dump; a plain stock
image has none of them:

| Stock firmware | Added in this dump |
|---|---|
| `io-usb-otg` and its xHCI driver enumerate the adapter | `devnp-asix.so` |
| `usblauncher` has a rule for `0b95:7720` | a second `io-pkt` (`-i1 prefix=/alt`) with `ax0` at `192.168.2.8/24` |
| `ssh` client; no `sshd` and no `devnp-asix.so` found | `sshd` and its keys, `pf` disabled |

So a stock dump gets no interface: its rule would mount a `devnp-asix.so` that was
found neither in its file systems nor in the 40.1 update segments 1-4. This was
concluded from the files, not run. Stock does have `devnp-usbnet`/`ncm`/`ecm`
drivers, with rules for the TBM modem (`2be9:0110`) and a Sierra modem
(`1199:68c0`); neither device is modelled here, and stock would still have no
`sshd`.

In the guest, `ax0` belongs to the second stack: `SOCK=/alt ifconfig ax0`.

**Limits.**

- **The whole guest sometimes hung** after about a minute, in 1 of 8 `test --net` runs
  on an idle host and more often on a loaded one (2026-12-23). It did not come back on
  2026-12-24 in 31 boots with `--net` of the QEMU before the fixes below, nor in 24
  boots after them, so neither the cause nor a cure is known. Both CPUs stand at
  `0xfc409984`: that is the instruction after `wfi` in the kernel's idle routine, so
  they are idle and wait for an interrupt that does not come. When it happens, look
  at the timer at 0x48032000 and the GIC with a debugger attached to QEMU; reading
  GIC registers with the monitor's `xp` crashes QEMU.

Measured on an idle host, 2026-12-23: `run --net` answered SSH in 12 of 12 boots,
20 to 33 s after the start.

## Touch

The panel's controller is an Atmel maXTouch at address `0x4a` on I2C5
(`/dev/pasi2c4`), with its interrupt line on GPIO3 pin 9 (vector 1073). The
model (`machine/vp4r_touch.c`, facts in
`docs/touch-controller.md`) takes QEMU's pointer, one
finger:

```sh
./vp4r-vm tap 512 600            # pixels of the VM's picture, of a running VM
./vp4r-vm tap 512 600 --hold 1.5 # a long press
./vp4r-vm tap 480 560 --to 480 240 --hold 2   # drag a list, 2 s for the way
./vp4r-vm run --vnc              # the left mouse button is the finger (also --sdl)
```

QMP `input-send-event` works the same way, and so do the monitor's `mouse_move`
(relative, in sensor units of 1024x768) and `mouse_button`. `run` serves QMP for
`tap` on a socket inside the sandbox.

In the first minutes the HMI is busy: a page can take 10 to 20 s to appear after
the tap. The disclaimer goes away by itself after about 10 s.

The guest side to look at is `screen`'s own view over SSH:
`cat /dev/screen/<pid of GtfStatic>/win-*/win-*` counts the input events of the
HMI's window in `metrics.total.events`, two per tap.

## Bluetooth

The radio's Bluetooth chip (Qualcomm ROME family, as in the QCA6174) is
emulated on the host side, inside the VM's sandbox. Nothing on the host or in the
guest is needed: no adapter, no passthrough, no file in the image.

```
devc-seromap_hci-qcabt, BtStack      stock, in the guest
  | UART8 0x48422000                 -chardev socket, id vp4r-bt
bt_vm.py   vendor commands (bt_qca.py) -> Bumble controller (bt_controller.py)
                                             | virtual air (Bumble LocalLink)
                                 virtual phone (bt_phone.py, Bumble host)
```

[Bumble](https://github.com/google/bumble) (Apache-2.0; `build` installs a pinned version
into `~/.cache/vp4r-vm/bt`, bound at `/opt/bt`)
supplies the controller's paging, pairing and data paths and the whole phone.
Inquiry, encryption, the vendor commands and the commands the stock stack needs
on top are ours. BlueZ `btvirt` (GPL) would still have needed a separate phone
stack.

The HCI traffic is in `bt-hci.log` and `bt-hci.btsnoop` (Wireshark) next to
`console.log`. With a VM running:

```sh
./vp4r-vm phone status | inquiry | name | pair | disconnect
./vp4r-vm phone force on     # page the radio although its page scan is off
./vp4r-vm phone io none      # a phone without screen: "just works" pairing
./vp4r-vm phone services     # SDP query of the radio
```

How the firmware drives the chip:

| | |
|---|---|
| UART | UART8 `0x48422000`, IRQ 103 (`devc-seromap_hci-qcabt -u8`, `/dev/serbt8`) |
| Framing | H4; no in-band sleep bytes were seen and the driver does not parse them |
| Baud | 115200, then 3000000 (`-B`), changed by vendor command `0xFC48` |
| Flow control | hardware (RTS/CTS) on the radio; the socket's back pressure here |
| Enable | GPIO6_10 (`-g 0x4805d000,170`), low 50 ms to reset; not modelled |
| Chip init | HCI Reset, `FC48`, SoC version, rampatch and NVM from `/etc/bluetooth`, HCI Reset |

The details and their sources are in
`docs/bluetooth-uart.md`.

**What the stock firmware does with it** (unmodified image, the dump above):

- The driver finishes chip initialisation; its log ends with `BT initialization
  complete`, and BtStack reaches `ME_GetStackInitState():INITIALIZED`.
  `nw_bluetooth` then enables the profiles (name `Uconnect`, their SDP records).
- **A phone cannot pair.** The radio is neither discoverable nor connectable
  (scan enable `00`), and with `phone force on` it rejects the connection
  (reason `0x0e`). This is the stock policy, not a fault of the model:
  `nw_bluetooth` accepts a new phone only while its requested scan mode is
  "inquiry and page", and only the HMI's "add phone" request
  (`SetDiscoveryModeRequest`) sets that. The HMI can be operated now
  ([Touch](#touch)), but this was not tried. Past that step, `nw_bluetooth` would also wait for the user to confirm
  the pairing code, and rejects it after about 30 s.
- With `--rh850=--no-startup` the radio never gets past waiting for its
  companion controller, and `nw_bluetooth` does not take these decisions. The
  stack then accepts and pairs by itself. This is a test of the controller and
  the pairing path, **not** how a radio behaves; it has no profiles:

```sh
./vp4r-vm run --rh850=--no-startup
./vp4r-vm phone force on      # second terminal: page although page scan is off
./vp4r-vm phone io none
./vp4r-vm phone pair          # paired with 02:56:50:34:52:00/P, link encrypted
```

The addresses and the evidence are in
`docs/bluetooth-uart.md`.

**Limits.**

- The stack is up minutes after the start (3 to 7 in the runs so far, depending
  on host load). The radio does not answer before that.
- The radio cannot start an inquiry or pairing: nothing in the VM asks for it.
- Profiles (hands-free, audio, phonebook) and SCO audio are untested; the phone
  offers none.
- In one run of the unmodified image on a loaded host, the firmware switched
  Bluetooth off and on every few seconds from 83 s to 330 s. Not reproduced, the
  cause is not known.
- The radio's address is `02:56:50:34:52:00` unless its NVM settings carry
  another one (the file has a placeholder; the real chip has it in OTP).
- The SoC version answered is 3.2 (`bt_vm.py serve --soc`); which one the radio
  has, and the chip's feature bits, are not recovered.
- BT_EN (GPIO) and the baud rate do not affect the model.

## Snapshots

`--resume` (with `run` or `test`, alone or with `--shell`) does not boot: it loads
the RAM and device state saved after an earlier boot. The first use makes the
snapshot, which takes one boot plus `--settle` seconds (default 30) after the system
manager. It is made again when the QEMU binary (so any change to `machine/` or
`patches/`), `boot.py`, the options or the dump change. It has its own disk; what the
guest writes after resuming is discarded, and `state.qcow2` is neither used nor
changed. The guest clock continues from the moment of the snapshot. It takes up to a
few GB next to the other disks and holds firmware content and the unit's identity.

A device model with state needs a `VMStateDescription`, or resuming loses it.
The Bluetooth controller and phone run outside QEMU and are not saved: Bluetooth does
not work after `--resume`. The virtual RH850 starts anew and reconnects.

## Boot time

Unmodified image to the system manager, `vp4r-vm run`, WSL2 on a 24-thread host at
load 6 to 8, three back-to-back pairs (2026-12-23, before the display, GPU and
Bluetooth models were added):

| seconds after QEMU starts | before | now |
|---|---|---|
| eMMC root mounted | 1.6 1.5 1.4 | 1.4 1.5 1.5 |
| `startup_4s_my18.sh` running | 36.4 24.2 25.4 | 3.6 4.1 5.0 |
| system manager launched | 75.0 63.6 68.4 | 32.4 35.3 34.7 |
| QEMU CPU seconds | 89 90 97 | 25 30 30 |

With the display, GPU and Bluetooth models merged: system manager at 36.1, 34.1 and
33.9 s (31 to 34 CPU seconds).

What was slow:

- the SD model asked the block layer on every byte of every transfer
  (`patches/0002`);
- two guest drivers spun on soft-reset bits that never cleared. The mailbox one had no
  timeout: it was 92 of the 105 million MMIO reads of a boot and kept a CPU busy for
  ever. McSPI gave up after 12 million reads, and `spi-dm814xslave` then crashed;
- `cps`, which the QNX kernel runs in its spin loops, rebuilt QEMU's translation
  flags each time (`patches/0003`).

What remains is mostly the firmware waiting: from `startup_4s_my18.sh` to the system
manager each CPU is idle about two thirds of the time, in steps of about 5 s at
`Error in Execution cmd = 49`, waits for the screen and other missing hardware.

A loaded host is much slower, and the load average does not predict by how much:
the same build took from 39 to 221 s at load 25 to 40. Compare two builds only back
to back, several times. The first boot of a new `VP4R_VM_NAME` also fills the block
cache (about 6 s more). LTO was tried: no clear gain, and every relink took 9 minutes.

### What keeps CPU 0 busy

Measured two to four minutes into a boot, while apps were installed.

- **In the guest** (34 s): `af_ams`, a Java VM without a just-in-time compiler, 19 s;
  `nv_navigation` 17 s on both CPUs; the eMMC driver 10 s; the kernel's process
  8 s. In 1205 samples CPU 0 ran user code in 39 % and the kernel in the rest,
  mostly for messages, mutexes and condition variables between processes.
- **On the host** (3775 samples of the thread): translated guest code is only 28 %.
  About as much goes into finding the next block of code, because every change of
  the process empties QEMU's TLB and jump cache (43,000 flushes a second); the
  short blocks (14 bytes on average) make it worse. The rest is mainly page table
  walks and refilling the TLB.

So it is no fault of a device model, but many process switches, which are cheap on
the real CPU and dear in QEMU. Looked at more closely (2026-12-24, on a host with more
load, 5300 to 9000 switches a second on both CPUs):

- **QEMU empties the TLB 3.9 times for each switch.** Two are the context number,
  which QNX sets to 0 and then to the new process. One is QNX's `TLBIASID` for number 0
  after that: on the real CPU it finds nothing, QEMU empties everything. The rest are the
  domain register, which the kernel switches between two values, and a `TLBIALL` (about
  one in four switches), the only one that empties the real TLB as well.
- Share of the CPU threads' time: emptying 5 to 6 %, refilling 15 %, finding blocks 26 %
  (10 % the slow search after a miss in the jump cache, which is emptied as well), guest
  code 30 %.
- In a trace of 2008 switches and 240,000 refills, 43 % of the refills would not have
  been needed if QEMU kept the entries of 8 or more processes, and up to 63 % if the
  kernel's pages were kept across processes.

So a CPU now keeps a TLB and a jump cache for each of the last 16 pairs of context number
and domain value (`patches/0015`), and the guest's invalidations reach all of them;
`check` has a test for each kind (`tlb_*`). Four smaller changes followed: the next timer
is found without a lock (`0016`), a CPU's turn ends between two blocks and the next is
longer by the rest (`0017`), an instruction that has accessed a device gets a block of
its own at once (`0018`), and a write to data beside code no longer goes through all
blocks of the page (`0019`).

Measured 2026-12-25 with the counted clock, cold boots in turn, on the same 6 fast cores of
a loaded host. The CPU seconds are those of all QEMU threads:

| until | | before | with `0015` | with all |
|---|---|---|---|---|
| guest second 100 | CPU seconds | 364 301 336 | 309 293 308 | 250 277 245 |
| | seconds | 355 293 327 | 302 285 301 | 242 269 229 |
| | host instructions, 10^12 | 2.32 | 2.08 | 1.77 |
| guest second 200 | CPU seconds | 602 614 | | 477 414 441 511 |
| | seconds | 588 599 | | 465 401 429 496 |
| | host instructions, 10^12 | 4.42 | | 3.44 |

That is 9 % less CPU time with the first change, not the 15 to 20 % that the numbers above
had suggested, and 23 to 24 % with all. The host's load moves the seconds by 20 %; the
instructions differ by less than 1 % between runs of the same build. Two more boots of
each to guest second 100, after corrections of `0015` and with more load on the host, took
352 and 398 CPU seconds before and 346 and 295 with all; the instructions were as in the
table. QEMU emptied 7.3 million TLB tables in the first 100 guest seconds, now 0.64
million (one for each mmu index), most of them for a context that is not kept; 84 % of the
2 million changes of the context find entries of before. Near guest second 55 there were
about 135 refills for each process switch, now 68 (one sample of about a second each).
The process needs about as much memory as before (2.3 GB resident at guest second 100).

In a profile of these 100 s the CPU threads now spend 34 % in guest code, 26 % on finding
blocks, 11 % on refills, 6 % on turns and the clock, 5 % on translation and 1 % on
emptying. `--clock host` was tried for errors, but not measured against the state before.

### The start animation and the window

The first moving picture after the start is an H.264 film of about 3 s, 73 pictures at
23 to 24 a second, drawn through the GPU. The radio decodes and draws it at that rate by
its own clock. With the counted clock that clock runs at about a quarter of real time
while everything else starts as well, so one sees 4 to 6 pictures a second.

With `--sdl` it could be far slower, below one picture a second. The window was drawn,
33 times a second and also when nothing had changed, with QEMU's global lock, which
the guest's CPUs need at each access to a device. How long a window takes depends on the
desktop. Now the picture is composed and drawn without the lock (`machine/vp4r_dss.c`,
`patches/0020`), and only when it has changed.

Measured 2026-12-25, `--sdl` on a virtual X display (Xvfb), on a server with other work (load 4
to 11), before and after in turn; pictures a second. The delay was added to each drawing
of the window by a test, to imitate a slow desktop:

| CPUs | delay | before | after |
|---|---|---|---|
| 8 threads (4 cores) | none | 4.4 4.8 3.8 | 4.7 6.1 5.2 |
| | 100 ms | 1.4 1.4 | 5.0 5.0 |
| | 300 ms | 0.45 | 3.3 |
| 4 cores | none | 3.8 3.7 4.3 | 6.3 5.2 6.3 |
| | 30 ms | 2.4 2.6 | 6.6 6.4 |
| 2 cores | none | 4.1 | 4.7 |

Without a window it was 5 to 6. `--clock host` was no faster (6.1, one run). WSL itself was not
measured, so how long its window takes is not known here. With a long delay the radio
leaves out pictures of the film (39 of 73 drawn at 300 ms), because the end of each
drawing on the GPU still has to wait for the window: both are in QEMU's main thread.

`./vp4r-vm speed`, in a second terminal or after the run, prints what this computer does:
CPUs, system, Vulkan device, pictures a second, the radio's clock against real time, time
to draw a picture and to show it. Here the radio's clock went at 19 to 28 % of real time
during the animation. "last minute" counts drawn pictures: a page that stands still has none.

What is left is the emulation of the CPUs: one host thread, always busy, a quarter of it in
translated code, and no single function above 6 %.

## IPU2 and DSP1

`ipc` loads two programs of the firmware: TI's video codec server into IPU2 (two
Cortex-M4 cores) and the HD Radio and DAB decoder into DSP1 (C66x).

- **IPU2 runs** (`machine/dra7_ipu.c`): both cores with their shared memory, the
  region table of the cache and the MMU whose page table `ipc` writes, joined to the
  Cortex-A15 by the mailboxes (`dra7_mailbox.c`) and the interrupt crossbar
  (`dra7_xbar.c`). `/dev/rpmsg-dce` exists because the program announces that
  channel. `cat /dev/ipc-trace1` in the VM shows its own log. The file names what
  is guessed. For video it starts two more cores, in the decoder IVA-HD:
  [docs/video-decoder.md](docs/video-decoder.md).
- **DSP1 has no model**: QEMU has no C66x core. `ipc` loads it, starts it and never
  hears from it, as `devices.log` says. The mailbox to it fills up, and `sloginfo`
  gets about 70 `MessageQCopy_send` errors a second.
- Before, `ipc` died with `SIGBUS`. That was a fault of QEMU, not of missing memory:
  the program clears 288 KiB at physical address 0, where nothing answers, because
  it uses an address that it never set. On a Cortex-A15 a failed *store* does not
  abort; it only sets a bit in L2ECTLR (ARM DDI 0438I, 7.6). `patches/0009` does that.

## The virtual RH850

The RH850 companion controller is not emulated; `guest/rh850.py` imitates what it
says. Two links, each a unix socket between QEMU and that process:

- **UART4**, early boot. `UpdateRTC` asks for the time, `quickci_app` for the
  doors. Frame `a5 38 <~sum> <len> payload`.
- **McSPI1**, the IPC behind `ps_ipc`. The J6 is the SPI slave and EDMA moves the
  64-byte frames. The GPIO handshake lines are not modelled: the master clocks a
  frame once the slave is armed.

What it answers is in `UART_REPLIES` and `IPC_REPLIES`; add an entry there for a
new request. `grep UNKNOWN rh850.log` shows what is still unanswered. The message
layouts come from the firmware's own parsers (addresses are in the comments);
fields marked "not recovered" are guesses or zero.

### Clock

`UpdateRTC` sets the time in early boot, but `startup_4s_my18.sh` then writes a
fake date (2015-07-23 23:59). The real one comes later from the RH850 to `vs_can`,
in message 0x350, which sets the system clock (UTC) and what the HMI shows. The
HMI does not count by itself: without the message it stands at 20:35, with a single
one at that minute. The virtual RH850 sends it when `vs_can` reports ready and at
every new minute; how often the real one does is not known.

The other way, message 0x310, was read while operating Settings > Clock: kind 0
sets the time, 2 the format (0 = 12, 1 = 24 hours), 3 the mode (0 = sync with GPS,
1 = by hand), 5 the time zone from the navigation when sync is switched on. Kind 1
(date) and 4 (GPS time, all zeros without a fix) come from the disassembly. The
virtual RH850 starts with "by hand", because the VM has no GPS and the navigation
would set the time zone of its default position. What the user sets lasts until the
VM ends.

### CAN

`--rh850=--can=FILE` follows a candump-style file: lines with a time, a name, the id, the
length and the bytes. `FILE` is a path in the sandbox; the log folder is `/work` there.

```sh
./vp4r-vm run --rh850=--can=/work/can.log
# second terminal: the driver's door is open, and closed again
echo '(0) can0 2FA [8] 01 00 00 00 00 00 00 00' >> <log folder>/can.log
echo '(0) can0 2FA [8] 00 00 00 00 00 00 00 00' >> <log folder>/can.log
```

Only two things are translated (`CAN_SIGNALS`): ignition (0x122 `CmdIgnStat`),
sent to `ss_power` as ignition status, and the door-ajar bits (0x2FA), used in the
door answer of early boot. `vs_can` takes its signals in IPC message 0x97 (signal
number, length, value); `--rh850=--signal=3=01000000` sends number 3
(`USMetricSts`, 1 = metric) every 10 s. The CAN frames behind the signal numbers
are not mapped, so no CAN frame reaches `vs_can` yet.

`vp4r-vm car` sends three signals to a running VM. Their numbers are from the
firmware's tables:

| command | signal | |
|---|---|---|
| `car gear P\|R\|N\|D` | 385 | 0, 1, 2, 4 |
| `car speed KMH` | 55 | bytes 2 and 3 of a CAN frame, 1/128 km/h |
| `car light day\|night` | 391 | 1 is day, 0 is night: seen in what the radio then tells Android Auto |

## Faults found in QEMU

They looked like faults of the guest and came and went from boot to boot.

- **The TLB of the other CPU was flushed from the wrong thread** (`patches/0005`).
  The DMM is a QEMU IOMMU; when the guest refills it, QEMU flushes the TLBs of all
  CPUs, and did it directly. The running CPU lost an entry between filling and using
  it. Seen as an abort about 20 s into the boot, `S1_ptw_translate: Assertion
  'fi->type != ARMFault_None'`, in 2 of the first 10 cold boots, but in none of 31
  later ones with the same code, so its absence since proves little. That the wrong
  thread did it was seen with a log line; no page table of the guest is involved.
  Upstream master of 2026-12-23 still has it.
- **Code of an unmapped library kept running** (`patches/0006`, a backport of
  upstream c885271538b4). When a large page is invalidated QEMU flushes the whole TLB,
  but cleared its jump cache for one of its own pages only. This machine did not
  declare its page size, so QEMU worked with 1 KiB pages and every guest page counted as
  large. `usblauncher_otg` loads one plug-in after another at the same address; the
  CPU ran a block of `pp-audiocd.so` inside `pp-dvd.so`, and the process crashed in
  about half of the boots (SIGSEGV, `ip=78011a6e`, `ref=4809b11c`: exactly what the
  old instruction computes from the new library's data). `minimum_page_bits` is
  now set as well.

- **A Cortex-M took an interrupt after a device access instead of before it**
  (`patches/0014`, only with `--clock host`). Each CPU has a thread, and waits for QEMU's
  global lock at every access to a device. An interrupt that came meanwhile was taken
  after the access. IPU2's second core stops its watchdog (GPTimer 4) and then sleeps, and an
  interrupt starts the watchdog again. In the wrong order the core slept with the watchdog
  running, and 5 s later the radio restarted IPU2 ("GPTimer 4 expired!"). In a test program with the
  same steps (`check ipu2_interrupt_before_access`) 7 to 10 % of the interrupts came in
  a gap of one instruction, now 0.3 %. The gap in the radio's program is longer and has two
  accesses to the core's own registers in it, so it can still happen, and did once.
  Instructions with more than one access (LDM, STM) are left out, because they would be
  repeated from their first access; there an interrupt still comes after the last one.

The effect of the first two:

| cold boots, 2026-12-24 | before | after |
|---|---|---|
| on all host cores | 24 | 17 |
| ... with a crash of `usblauncher_otg` | 12 | 0 |
| ... with a crash of another program (`mm-renderer`; `ipc` always crashes, not counted) | 1 | 0 |
| QEMU held to two host cores | 5, 1 crash | 7, no crash |

## Adding a device

Boot with `--shell`, find the last lines of `devices.log` when the guest hangs, and
look at the program counter with `--gdb`. Most drivers only wait for a reset-done or
lock bit: preset it in `vp4r_init()`. A real device gets a model in
`dra7_devices.c`.
