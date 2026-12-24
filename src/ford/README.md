# Ford SYNC 3 in QEMU

`-M sync3` is a QEMU 10.0.16 machine that models the SYNC 3 head unit: TI
OMAP5432 ES2.0 and the chips around it. It runs the stock firmware (3.4 build
26057, QNX 6.5.0) from the first loader to the HMI on the display. No firmware
file is changed and no code is hooked. The only stand-in for code is the SoC's
boot ROM, which is not part of an update package.

No firmware is in this repository. You need an update package of your own with
`MLO`, `QNX-IFS` and `apps.img`.

## Use

```bash
./build_qemu.sh                          # builds /srv/ford-build/build/qemu-system-arm
python3 -I mkemmc.py PACKAGE_DIR images/emmc.img
./run.sh                                 # SDL window when DISPLAY is set
```

The left mouse button is the finger. The home screen takes about 75 s to appear
on the build host, then the firmware asks its first-start question. `run.sh`
and `build_qemu.sh` list their variables at the top; the ones used most:

| Variable | Meaning |
|---|---|
| `EMMC` | image from `mkemmc.py`; never written to |
| `STATE` | overlay for the guest's writes; empty = throw them away |
| `DISPLAY_MODE` | `sdl` or `none` |
| `VEHICLE` | the car, default `vehicles/us.conf` |
| `AUDIO` | path prefix of WAV files with what the sound links send |
| `VARIANT` | board variant straps, default 3: MY17, no navigation, 1 GiB, 8 GB eMMC |
| `TRACE=1` | log unmodelled registers to `logs/registers.log` |
| `GDB=1` | wait for a debugger on 127.0.0.1 |

Everything that listens does so on 127.0.0.1 or a UNIX socket. The guest has no
way to the host's network.

USB devices are given to `run.sh` as QEMU arguments. The firmware expects them
behind a hub at the root port, as the car's media hub is; ports 2 and 3 of the
hub are those where a telephone may start a projection:

```bash
hub="-device usb-hub,id=mcm,port=1"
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
does not know it leaves out and logs ("left out"): one draw in each start with
`de.conf` (a form of the texture instruction), none in the other runs.

Measured over 15 taps on the bottom bar, build host busy with other work:

| | Software rasteriser before | Now |
|---|---|---|
| A scene, median | 119 to 155 ms | 10 to 13 ms |
| A scene, longest | 205 to 257 ms | 54 to 72 ms |
| Tap to the end of the first new scene, median | 203 to 274 ms | 84 to 173 ms |
| Scenes in 47 s | 172 to 195 | 359 to 647 |

The first opening of a page can take 1 to 2.5 s with either: the guest loads it.

The time comes from the microcontroller, which sends its clock once a second
(`-rtc` sets it). The HMI shows it as UTC until an offset is set in it.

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

`accessory-phone` shows what the stock software does with a telephone that knows
Android's accessory mode: it asks for the protocol, names itself, starts the
mode, opens the pipes and sends the first packet of Android Auto. There it ends,
since the device has no such application.

`patches/` holds changes to QEMU itself.

## Chosen, not measured

- eMMC: start of the first partition, partition order, sizes of 180 and 181.
- Board variant and revision straps, CPLD version, PMIC fuse values.
- Display module type 0x0c (8 inch, 800x480); its part and serial numbers are
  unknown and read as 0xff.
- Touch controller: how many report IDs each object has. The table is one that
  gives the checksum named in the firmware's configuration files.
- The microcontroller's vehicle state: ignition on, nothing else.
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
