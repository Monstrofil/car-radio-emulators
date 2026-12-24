# Ford SYNC 3 in QEMU

`-M sync3` is a QEMU 10.0.16 machine that models the SYNC 3 head unit: TI
OMAP5432 ES2.0 and the chips around it. It runs the stock firmware (3.4 build
26057, QNX 6.5.0) from the first loader to the HMI on the display. No firmware
file is changed and no code is hooked. The only stand-in for code is the SoC's
boot ROM, which is not part of an update package.

By default the guest's time is counted in its own instructions, not taken from the
host's clock. That is slower than real time, but a busy host does no harm: the few
starts tried with it all reached the home screen. `ICOUNT= ./run.sh` gives the
guest the host's clock. Then a start on a busy host can end with a black screen
for good (see "Black screen in real time").

No firmware is in this repository. You need an update package of your own with
`MLO`, `QNX-IFS` and `apps.img`.

## Use

```bash
./build_qemu.sh                          # builds ~/.cache/sync3-qemu/qemu/build/qemu-system-arm
python3 -I mkemmc.py PACKAGE_DIR images/emmc.img
./run.sh                                 # SDL window when DISPLAY is set
```

`build_qemu.sh` downloads QEMU's release (its checksum is in the script) and
packages of the distribution, needs no root and installs nothing; `WORK` is where
all of it goes, for `run.sh` too. A change of `patches/` starts again from the
release.

The left mouse button is the finger. In real time the home screen takes about
75 s to appear on the build host when that is not busy, then the firmware asks
its first-start question. `run.sh`
and `build_qemu.sh` list their variables at the top; the ones used most:

| Variable | Meaning |
|---|---|
| `EMMC` | image from `mkemmc.py`; never written to |
| `STATE` | overlay for the guest's writes; empty = throw them away |
| `DISPLAY_MODE` | `sdl` or `none` |
| `VEHICLE` | the car, default `vehicles/us.conf` |
| `AUDIO` | path prefix of WAV files with what the sound links send, in a directory of their own |
| `ICOUNT` | default 0, the counted clock: slower than real time, but the guest's own time limits hold and the sound has no gaps (see below); empty: the host's clock |
| `VARIANT` | board variant straps, default 3: MY17, no navigation, 1 GiB, 8 GB eMMC |
| `TRACE=1` | log unmodelled registers to `logs/registers.log` |
| `GDB=1` | wait for a debugger on the socket `logs/cage/gdb.sock` |
| `FILES` | files that further arguments for QEMU name, separated by `:` |
| `CAGE=0` | run QEMU without the cage (see below) |
| `LOG_MAX` | bytes for each log, default 256 MiB; what comes after is dropped |

The machine cannot be saved: `savevm` is refused, because the WLAN chip and the
virtual telephones have state that no snapshot would hold. `STATE` keeps what is
on the eMMC.

### The cage

The firmware is untrusted code, and an emulator can have faults that let it out.
So `run.sh` starts QEMU, and with it the process that draws, with bubblewrap in
namespaces of their own: no network, no capabilities, no other processes, a
read-only `/proc` (root could write the kernel's settings there otherwise), and
an environment of the few variables that the script names. Of the host's files it
sees `/usr`, a few of `/etc` for the libraries, the emulator, the image, the
vehicle and `FILES`, all read-only, and to write the overlay `STATE`, the
directory `LOGS/cage` and that of `AUDIO`. The logs beside it are written from
outside, so that nothing in the cage can put a link in the place of one. Open
files of the caller are closed. Root on
a host with systemd also sets a limit for the memory (`MEMORY`, 6 GiB). A signal to
`run.sh` goes on to QEMU, which writes what is left to `STATE` before it ends.

What listens is a UNIX socket in `LOGS/cage`; `-vnc` and `-qmp` can use one there, too
(`-vnc unix:$PWD/logs/cage/vnc.sock`). A window gets the socket of the X display, and
an X client can watch and control the others on the same display: use
`DISPLAY_MODE=none` or a display of its own if that matters. `build_qemu.sh` builds
in a similar cage; `tests/test_machine.py` runs QEMU without one, with programs of
its own and no firmware.

USB devices are given to `run.sh` as QEMU arguments. The firmware expects them
behind a hub at the root port, as the car's media hub is; ports 2 and 3 of the
hub are those where a telephone may start a projection:

```bash
hub="-device usb-hub,id=mcm,port=1"
FILES=stick.img \
./run.sh $hub -drive if=none,id=stick,format=raw,readonly=on,file=stick.img \
              -device usb-storage,drive=stick,port=1.1
./run.sh $hub -device accessory-phone,port=1.2
```

## Boot path

1. ROM stand-in (`machine/bootrom.S`): loads MLO from the eMMC's boot area.
2. Ford's MLO: checks the chip ID, sets PLLs and voltages (PMIC over I2C1),
   loads QNX-IFS of the active slot.
3. QNX startup and kernel; the boot script mounts partitions 177/178
   (`/fs/mp`), 180 (`/fs/images`) and 181 (`/fs/rwdata`).
4. `SS_PowerManager` links up with the vehicle microcontroller on UART1 and is
   told to run; the launcher starts the services.
5. `disp_rsrmgr` finds the display module over I2C3, finds a blank touch
   controller, loads its configuration file and starts the touch driver.
6. Screen, the SGX driver and the Qt HMI draw.

The eMMC layout and where it comes from is described in `mkemmc.py`.

## What is modelled

| Part | File in `machine/` | Source of the facts |
|---|---|---|
| Machine, addresses, interrupts | `sync3.c` | Linux `omap5*.dtsi` |
| Clocks, PLLs, resets, control module | `omap5_regs.c` | Linux, U-Boot, Ford's MLO |
| UART, I2C, GPIO, timers | `omap5_periph.c` | Linux drivers, firmware drivers |
| Palmas PMIC | `palmas.c` | Linux, U-Boot |
| eMMC controller, DMA | `omap5_mmchs.c`, `omap5_sdma.c` | Linux, `devb-sdmmc-omap5evm` |
| DMM/TILER, display controller | `omap5_dmm.c`, `omap5_dispc.c` | Linux omapdrm |
| GPU SGX544 | `omap5_sgx.c`, `omap5_sgx_gpu.c`, `../gpu/` | see below |
| Sound: McBSP links, codec CS4234 | `omap5_mcbsp.c`, `sync3_codec.c` | Linux, data sheet, `io-audio` drivers |
| USB host (DWC3, xHCI) | `sync3_usb.c` | Linux, `io-usb` drivers |
| Apple authentication chip: version register only | `sync3_appleic.c` | its driver |
| A telephone on USB with accessory mode | `usb_accessory_phone.c` | Google's AOA documentation |
| Power CPLD | `sync3_cpld.c` | `dev-cpld` |
| FPD-Link and display module | `sync3_display.c` | `disp_rsrmgr`, TI data sheets |
| Touch controller mXT641T | `sync3_touch.c` | its driver, `mxt-app`, Linux |
| Vehicle microcontroller and its clock | `sync3_vmcu.c` | the services that talk to it |
| The car: configuration, CAN frames | `sync3_vehicle.c`, `vehicles/` | `VS_DiagService`, `VS_CANShadow`, `HMI_AL` |
| Radio: audio control module on the CAN bus | `sync3_acm.c` | `docs/acm.md` |
| Radio chip WL18xx, Bluetooth, with a virtual telephone | `sync3_bluetooth.c`, `sync3_phone.c`, `sync3_handsfree.c` | its driver and script files, Bluetooth specification |
| Radio chip WL18xx, WLAN, with a virtual access point | `sync3_wlan.c`, `sync3_router.c` | `devnp-ti18xx_omap5.so`, Linux `wlcore` |

The GPU model takes the place of the microkernel, not of the driver: it runs the
command queues of Imagination's own driver and hands each scene to a process of
its own, `sgx-vulkan`, which translates the guest's shader programs and draws
with Vulkan. Here it draws on the CPU only (lavapipe) and opens no graphics card.
`gpu/` is an unchanged copy of the VP4R machine's renderer (`import_gpu.sh`,
commit in `gpu/ORIGIN`); fixes belong there. `omap5_sgx*.c` and patches 0006 and
0007 began as copies from the same machine (commit 1b7e273). What the renderer
does not know it leaves out and logs ("left out"): nothing in the starts, the tour
of the pages and the pairing that were tried.

Measured over 15 taps on the bottom bar, build host busy with other work:

| | Software rasteriser before | Now |
|---|---|---|
| A scene, median | 119 to 155 ms | 10 to 13 ms |
| A scene, longest | 205 to 257 ms | 54 to 72 ms |
| Tap to the end of the first new scene, median | 203 to 274 ms | 84 to 173 ms |
| Scenes in 47 s | 172 to 195 | 359 to 647 |

The first opening of a page can take 1 to 2.5 s with either: the guest loads it.

The time comes from the microcontroller, which sends its clock once a second
(`-rtc` sets it; with `ICOUNT` it goes with the guest's time). The HMI shows it as UTC until an offset is set in it.

No radio, no host adapter and no network is behind the radio chip; its peers are
part of the model:

- "Virtual WLAN" is an open access point. The radio joins it and gets an address.
  Its router has no line: names cannot be found out, other packets end there.
- "Virtual Phone" can be found and paired; the six digits appear on the screen,
  and the telephone always says yes. It offers hands-free, without which the
  stock software does not pair, but has no mobile network, music or contacts. It
  forgets the pairing when the emulator ends; the radio does not.

The chip's own WLAN firmware is loaded but not executed: the model takes its
place.

A stick with music plays in the stock player. The sound leaves the SoC on McBSP3
(48 kHz, 2 x 16 bit) and `AUDIO` writes it to a file: apart from the player's own
fades at begin and end, and gaps when the emulated CPU falls behind, it is the
file's content bit for bit. The other two links are modelled but were never used
by the firmware here. The radio's own sound is not among them: it stays in the
ACM (`docs/acm.md`).

### Black screen in real time

Open. With the build host at a load of 17 to 55 (20 processors, fast and slow
ones), no real-time start from an untouched image reached the home screen; most
were watched for a few minutes, the longest for more than ten. The guest waits
then for something that does not come any more. Whether that is a fault of this
machine is not decided. With a `STATE` from earlier the display came on alike in
this version and two older ones, 15 of 15 times at a load of 22 to 32; whether the
older ones get further in a first start is not known. With the counted clock, one
first start at such a load and two with a `STATE` from earlier reached the home
screen. Three things are known:

- `SS_SCM_IPC`, the firmware's program for the link to the vehicle
  microcontroller, had ended in the two failed starts whose memory was examined,
  and ended early in three more that were traced. In the traces no other program
  sent it a signal, and none of its own accesses failed; the kernel seems to end
  it, **why is not known**. Without it `SS_PowerManager` gives up after about 7.5 s ("Max retry
  of wakeup requests has been exceeded for IPC Link setup"), does not try again,
  and the HMI never gets the power state in which it shows its pages.
- `disp_rsrmgr` asks the display's serializer 100 times, 50 ms apart, for the
  pixel clock. If the display controller is switched on later than that, it gives
  up for good, and the display module stays off. This alone is not the cause: one
  start passed it and still stayed black.
- The model of the microcontroller has two weak points when the guest is late. It
  does not repeat a message that the firmware has not acknowledged, so after one
  that the firmware dropped, all later ones of that channel are refused
  ("Sequence # incorrect"). And it answers each repeated request for the link with
  a new identifier, so that the set-up took about 100 messages once.

No time limit of the firmware has been lengthened to hide this.

### Gaps in the sound and taps without effect

Both come from the speed of the emulated processors, not from a device. The
firmware mixes sound in blocks of 16 ms and is only one block ahead. On a busy
host (20 processors, load 8 to 15) QEMU's threads waited up to 114 ms for a host
processor; each gap followed an interrupt that was answered 13 ms late or more.
On the same host at a load of 4 to 8 a capture of 98 s had no gap, and the guest
was idle for about half of the time. A tap has no effect if it comes while the
page of the one before is still being made for the first time: on the busy host
3 of 100, all of them at the first two pages; in shorter tours of 19 taps 1 to 3,
the last one among them once.

With the counted clock (`ICOUNT=0`, the default) the processors get the time they
need however busy the host is. The drawing alone still takes the host's time, so two
starts are not alike to the last instruction. Two captures (98 and 139 s, 4 and 6 repeats of the file) have no gap but
the player's own pause of about 720 frames between two repeats, and each of 50
taps had its effect. (With `ICOUNT=2`, processors of a quarter of the speed, 5 of
50 had none.) The price is time: the guest runs at about 0.3 to 0.45 of real
time, the start to the first page takes five to seven minutes, and the sound is
only right in the file.

`accessory-phone` shows what the stock software does with a telephone that knows
Android's accessory mode: it asks for the protocol, names itself, starts the
mode, opens the pipes and sends the first packet of Android Auto. There it ends,
since the device has no such application.

`patches/` holds changes to QEMU itself.

## Tests

```bash
python3 -I tests/test_machine.py                    # no firmware needed
python3 -I tests/test_scripts.py
SANITIZE=1 ./build_qemu.sh                          # a second build in build-asan,
                                                    # with a USB device for tests
QEMU=~/.cache/sync3-qemu/qemu/build-asan/qemu-system-arm \
    python3 -I tests/test_machine.py                # finds more
```

They write to the registers as a hostile or broken guest might, and check what
memory, disk and time it can take from the host, and what a reset leaves behind.

## Accommodations

Where the model answers something other than what a chip would work out. The
firmware does not notice, but nobody should learn the hardware from these:

| What | Where |
|---|---|
| The GPU's microkernel is not executed. Its work is done by the model, which knows the five entry points of this build's program by number, as the driver puts them into its commands, and finds the control blocks by a search of the driver's heap. | `omap5_sgx.c` |
| The driver compares structure sizes, version and build options with the microkernel's: the model answers with those of this build of the driver. | `omap5_sgx.c`, `sgx_misc_info()` |
| The counter by which the driver sees that the microkernel lives goes up with each read, whatever it does. | `omap5_sgx.c`, `CR_EDM_TASKS0` |
| Registers without a model of their own return what was written to them, or 0. The first access to each is logged. | `omap5_regs.c` |
| PLLs lock at once, power domains and voltages change at once, and some "reset done" and "locked" bits are constant. | `omap5_regs.c`, `ready[]` |
| The clock state of the GPU's domain is the one value for which its driver waits, 0x702; other domains report all clocks as running. | `omap5_regs.c`, `CM_GPU_CLKSTCTRL` |
| The chip's temperature is always 45 degrees. | `omap5_regs.c` |
| The DMA masters (sDMA, the card controllers' ADMA, xHCI, display, DMM refill) reach memory only, and the sDMA the data registers of the card controllers and sound links and the registers of the DMM besides (the tiler server of the BMW NBT EVO, which has the same chip, uses these through the sDMA only). Which other registers the interconnect of the chip lets them reach is in its manual, which we do not have. A channel that tries stops with the chip's "transaction error", ADMA with an ADMA error; both are logged. | `sync3.c`, `sync3_create_dma_space()` |
| When a card takes no part in a data transfer, the controller reports its data timeout at once, not after the time that was set. | `omap5_mmchs.c` |
| A warm reset resets the whole SoC. The chip spares parts of its power management and the memory controller then. | `omap5_regs.c`, `sync3.c` |
| After the end of a block, the DMA controller's frame counter stays 0 until the event is cleared; in the chip it is loaded again soon after. The sound driver has to see the 0, and the emulated processor can be too slow for that. | `omap5_sdma.c`, `CCFN` |
| It never reports the events "half of a frame", "synchronised" and "end of packet". | `omap5_sdma.c` |
| The DMM fills its table before the write that starts it returns, and has no interrupt: the status bit is there, the line is not. | `omap5_dmm.c` |
| Timer overflows that the guest is too slow for are not lost, as they are in the chip, but delivered later, one for each that is cleared. Otherwise the guest's clock runs slow. This ends when the timer is stopped or set, or its interrupt disabled. | `omap5_periph.c`, `owed` |
| The sound link sends a little faster after the host was late, up to 100 ms, instead of dropping. A frame of more than 128 words, which two phases can make, does not fit into the FIFO here and never goes. | `omap5_mcbsp.c` |
| The clock input CLKS of the sound links always has 12.288 MHz, with which the driver's dividers give 48 kHz, and port 3 drives the clock pins of port 2. Both are inferred from the drivers' settings, not seen on a board. | `omap5_mcbsp.c`, `sync3_create_sound()` |
| The runtime registers and doorbells of the USB controller are at 0x480 and 0x500: free places in the one page that its driver maps. The driver takes them from the registers that tell the offsets; the chip's own are not known. | `sync3_usb.c` |
| When the output is off the last picture stays. The colour around and behind the pictures is always black, not the one that the guest sets. | `omap5_dispc.c` |
| The picture always comes 60 times a second, whatever the pixel clock says. The display controller has no colour keys, colour phase rotation, gamma tables, writeback, rotation or interlacing, and scales by taking the nearest pixel. A guest that sets one of them is logged ("which is not modelled"), except for interlacing. | `omap5_dispc.c` |
| The microcontroller reports the number of the firmware's own CAN signal database (0x031b). A different one would be logged as an error. | `sync3_vmcu.c`, `CAN_DATABASE` |
| When the link is set up, it returns the signature that the SoC has sent, and so has the board type that the SoC expects. | `sync3_vmcu.c`, `vmcu_link()` |
| It says yes to configuration values that the SoC stores in it, and to CAN signals for ECUs that are not there, and does nothing with them (logged as "not kept", "CAN signals", "not done"). | `sync3_vmcu.c` |
| The Bluetooth controller reports the ROM version 10.28, so that the firmware loads a script that it has. Which one a real unit has is not known. The script's vendor commands are all answered with "done" and only logged. | `sync3_bluetooth.c` |
| The WLAN chip's firmware is loaded, not executed. It would tell its versions; the model finds the two texts that begin with "Rev " in the image that the driver loads. | `sync3_wlan.c`, `wlan_find_version()` |
| Apple's authentication chip has a version and nothing else. | `sync3_appleic.c` |
| The bit of the CPLD that enables Bluetooth is stored and does nothing: the chip is always there. | `sync3_cpld.c` |
| The power chip does not switch off when it is told to. | `palmas.c` |
| Without a first loader on the eMMC QEMU does not start; if the guest has destroyed it, the processor stays in the boot ROM after the next reset. The real one looks for other boot devices. | `sync3.c`, `bootrom.S` |

Limits that a real unit does not have, and that a guest meets only if it runs
wild: 4 MiB of memory in the WLAN chip and 32 packets that wait, 65536 registers
without a model, 1024 links in a chain of DMM refills, 50 microseconds between
two interrupts of a timer and 5000 that wait, 50 microseconds between two steps
of a sound link, 100 files and 2 GiB of captured sound for each link, 64 bytes
from one pixel to the next, 2097152 accesses to the DMM's tiles for a picture, a
pause after one that took 100 ms of the host's time, 4096 groups of CAN signals, 32 graphics contexts with
commands, and for the UARTs 64 KiB that wait in the microcontroller, 16 KiB in
the Bluetooth controller, 1024 bytes in the virtual telephone and 1 MiB for the
reader of a serial port. QEMU says once on its standard error when one is met
("limit of the model", or for the sound files "capture").

Long DMA and eMMC transfers are done in parts, so that the emulator stays usable
meanwhile, and the DMA's channels take turns. That is no limit and is not said.
How busy the host is can change where a part ends, but not what is moved.

## Chosen, not measured

- eMMC: start of the first partition, partition order, sizes of 180 and 181.
- Board variant and revision straps, CPLD version, PMIC fuse values.
- Display module type 0x0c (8 inch, 800x480); its part and serial numbers are
  unknown and read as 0xff.
- Touch controller: how many report IDs each object has. The table is one that
  gives the checksum named in the firmware's configuration files.
- The microcontroller's vehicle state: ignition on, nothing else. After a reboot
  that the firmware asked for it says so, with "reboot" as the reason of the
  start; which number a real one gives for the source of that reboot is not known
  (0 here: the firmware only asks whether it was "power").
- What the ACM does (`docs/acm.md`).
- Radio chip: addresses, names and signal strength of the virtual peers, the
  chip's own addresses, place of the event mailbox, number of transmit blocks,
  features of the Bluetooth controller.
- Apple authentication chip: its version. It holds no key and signs nothing.
- The telephones: names, numbers, what they offer.

## What an update package lacks

A dump of a real unit would be needed for:

- `/fs/images`: voice, maps, Gracenote, station logos, overlays (it stays
  empty; voice control reports its language as not supported);
- `/fs/rwdata`: settings, pairing data, logs;
- raw blocks between the MBR and the first partition: region, part numbers,
  software variant;
- SoC fuses: per-chip voltages (they read 0, the firmware takes its defaults);
- Bluetooth and WLAN address, module serial numbers, Apple authentication chip;
- the microcontroller's vehicle configuration and CAN signals: those in
  `vehicles/` are chosen;
- the ACM: its region, tuning step, de-emphasis and presets.

## Not emulated yet

The amplifier behind the codec, Bluetooth audio, climate control and the other
ECUs, GNSS, the video codec processor (IPU). The services for
these run and report errors. The climate page opens and sends its requests, but
nobody answers them.

`parse_ifs.py QNX-IFS` prints the headers of the boot image.
