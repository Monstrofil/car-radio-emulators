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
| `VARIANT` | board variant straps, default 3: MY17, no navigation, 1 GiB, 8 GB eMMC |
| `TRACE=1` | log unmodelled registers to `logs/registers.log` |
| `GDB=1` | wait for a debugger on 127.0.0.1 |

Everything that listens does so on 127.0.0.1 or a UNIX socket.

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
| GPU SGX544 | `omap5_sgx.c`, `sgx/` | see below |
| Power CPLD | `sync3_cpld.c` | `dev-cpld` |
| FPD-Link and display module | `sync3_display.c` | `disp_rsrmgr`, TI data sheets |
| Touch controller mXT641T | `sync3_touch.c` | its driver, `mxt-app`, Linux |
| Vehicle microcontroller and its clock | `sync3_vmcu.c` | the services that talk to it |
| The car: configuration, CAN frames | `sync3_vehicle.c`, `vehicles/` | `VS_DiagService`, `VS_CANShadow`, `HMI_AL` |
| Radio: audio control module on the CAN bus | `sync3_acm.c` | `docs/acm.md` |
| Radio chip WL18xx, Bluetooth, with a virtual telephone | `sync3_bluetooth.c` | its driver and script files, Bluetooth specification |
| Radio chip WL18xx, WLAN, with a virtual access point | `sync3_wlan.c` | `devnp-ti18xx_omap5.so`, Linux `wlcore` |

The GPU model takes the place of the microkernel, not of the driver: it runs the
command queues of Imagination's own driver, reads its control streams and
executes the guest's shader programs instruction by instruction in a software
rasteriser. The instruction decoder, interpreter and front end come from the
vp4r project. Not done, and logged when used: stencil, depth bias, lines and
points, clipping at the near plane, colour masks. It draws in a thread and takes
0.1 to 0.5 s for a full screen, so animations are not smooth and a tap should
wait for the picture before it. `machine/sgx/README.md` has the origin of each
file.

The time comes from the microcontroller, which sends its clock once a second
(`-rtc` sets it). The HMI shows it as UTC until an offset is set in it.

No radio, no host adapter and no network is behind the radio chip. The telephone
can be found and has a name; pairing ends with "did not receive response", since
it accepts no connection. The access point "Virtual WLAN" appears in the list of
networks; joining it does not succeed, since the model answers no
authentication. The chip's own WLAN firmware is loaded but not executed: the
model takes its place.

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
  chip's own addresses, place of the event mailbox, number of transmit blocks.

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

Joining a WLAN, sound (McBSP, amplifier, DSP), climate control and the
other ECUs, GNSS, USB devices, the video codec processor (IPU). The services for
these run and report errors. The climate page opens and sends its requests, but
nobody answers them.

`parse_ifs.py QNX-IFS` prints the headers of the boot image.
