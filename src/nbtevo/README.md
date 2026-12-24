# BMW NBT EVO in QEMU

`-M nbtevo` is a QEMU 10.0.16 machine for the main board of the NBT EVO head
unit: TI OMAP5432 ES2.0 with the companion chip that holds the boot flash. It
starts the stock firmware (loader IPL 17193A, QNX 6.5 SP1) from the first
instruction in NOR flash. No firmware file is changed and no code is skipped. The
SoC code is that of the SYNC 3 machine in `../ford`.

This is the loader, the operating system and the start of the application. The
V850 vehicle controller is a small program, `v850.py`: it answers the two requests
of the start with invented settings and is then the other end of the driver
`io-ipc`. There is no picture: the second processor (Jacinto), PCIe, GPU, display
and DSP are not there.

No firmware is in this repository. You need the unpacked boot loader package and,
for the application system, the application package.

## Use

```bash
./build_qemu.sh                 # needs what ../ford/build_qemu.sh needs
python3 -I mknor.py IPL_RECORD images/nor.bin
python3 -I mkemmc.py BOOTLOADER/fs/Omap/fs images/emmc.img \
    --application APPLICATION/fs/Omap/fs
TIME=120 ./run.sh               # console in logs/console.log
```

`run.sh` lists its variables at the top. `V850` has the options of `v850.py`, for
example `V850=--boot-loader` for the boot loader system instead of the application;
`V850=none` runs without a vehicle controller. The guest runs in a sandbox without
network, and what it writes is thrown away. Builds go to `~/.cache/nbtevo-qemu`, not
to the folder of the SYNC 3 machine. Everything is made for one build of the
firmware; another loader may ask the companion chip for more.

## How far it gets

1. The loader runs in place in NOR, trains the RAM, wakes the chip-to-chip link,
   finds the companion chip and prints its banner on UART3.
2. It gets the boot mode and the boot info from the V850 (`v850.py`), loads
   `boot1.ifs` from the FAT partition and checks its CRC.
3. QNX starts on both CPUs; the script of the image starts the console, the eMMC
   driver and `sysinit`, which mounts all partitions.
4. `gs` starts the C64x DSP, which is not there, and gives up after about 50 s.
5. The stock `starter` runs. Its plugin gets the system settings from the V850,
   accepts their checksum and version, and puts them where the programs read them.
6. `starter` starts its processes in stages and stays alive. `io-ipc` and the V850
   exchange messages: how many programs have opened each channel, and the
   registration and heartbeats of the firmware's watchdog.
7. `OnOffHuOmapApp` goes through its stages to `Normal`: after 175 s of guest time
   in a run of 420 s, after 205 to 225 s in runs without the IPC. On a busy host it
   had only come to the stage before `Normal` after 208 s, and nothing later was seen
   in 400 s. Programs that need the other processor, the network, a disk, the DSP or
   a display run without them or end. `tiler` stays alive, and the display server
   sets up registers of a display and a GPU that are not there.
8. In that run the heartbeats of the firmware's watchdog went on to the end. But
   `TunerApp` uses most of one CPU while it waits for the DSP, and on the busy host
   some programs answered the watchdog too late: it asked the V850 for a reset
   (after 227 s) and sent no more heartbeats. `v850.py` only logs that; a real V850
   would probably restart the head unit. In a run of 850 s in
   which the IPC had not started, `OnOffHuOmapApp` was killed after 829 s, and the
   programs under it ended; why is not known.

The console has a login with a password; there is no shell.

With `V850=--boot-loader` the boot loader system starts instead and
`OnOffHuOmapApp` reports `BootLoader` after about 85 s.

With `V850=none` the loader takes its own default after a time limit, the plugin
takes default settings after its own, and `starter` stays alive, too.

An earlier version of this machine made `starter` end with SIGSEGV. The cause was
the model of McSPI2: it had no FIFO flags, so the plugin's reader thread never left
a loop, and the plugin was unloaded while it ran. The page fault was an instruction
fetch from the plugin's old address. The firmware does unload the plugin when a
wait for the thread times out, so the hazard is its own, but the reason is gone.

## What is modelled

| Part | Where |
|---|---|
| CPU, GIC, clocks, UART, I2C, GPIO, eMMC, DMA, PMIC, temperature | `../ford/machine` |
| boot ROM: start in NOR, monitor services 0x102, 0x104 to 0x107 | `../ford/machine/bootrom.S` |
| C2C link: wake and standby handshake, window | `machine/omap5_c2c.c` |
| companion chip: flash window and manual read, clock meter, GPIO, PHY ports | `machine/nbtevo_iohub.c` |
| McSPI2: slave with both FIFOs and DMA requests | `machine/omap5_mcspi.c` |
| V850: SPI clock and the lines SRQ, SACK and TXDONE; QEMU's side of the link | `machine/nbtevo_v850.c`, `chr_queue.c` |
| V850: boot info, system settings, messages of the IPC | `v850.py`, a program of its own |
| straps, ID codes, memory, drives | `machine/nbtevo.c` |

`-d unimp` (`TRACE=1`) logs the first access to each register without a model.

## Answers that are inferred

Nobody has published a description of the companion chip or of the C2C registers.
These answers are what the stock code accepts, not readings from a unit:

- Companion chip: revision 0, type 1 (ASIC), version 0x01000000; clock meter
  results equal to the loader's own table; "ready" at once for the flash
  controller, the meter and the PHY ports; PHY registers start at 0; the GPIO set
  and clear registers read 0. The two PCIe controllers, the SATA controller and
  the interrupt registers only keep what is written.
- C2C: the other end answers a wake or standby request at once; both "reset
  detected" bits are clear.
- SoC: SYS_BOOT pins 0xf; a temperature result of 45 degrees without a start of
  conversion; EMIF PHY status "locked"; levelling, SATA PLL and soft resets finish
  at once.
- Board: number 8 ("D1", ASIC), 2 GiB. The loader's table has others.
- Flash controller, second set of registers at +0x100, used by `devf-spi`: always
  ready, and no chip answers its request for an ID. The type of the chip is not
  known, so the driver ends.
- UART at 0x40a000 (`devc-ser8250bs`): a 16550 with nobody at the other end, no
  interrupt.
- V850: a falling edge on the line is a request; two edges before the answer is
  complete are one request; 100 ms of high level end it; the clock is 1 MHz; the
  first request after a reset is the loader's and all others are for the settings;
  the message is filled up to a multiple of 512 bytes; IPC version 2.
- V850, after the start: the line is SRQ of the IPC once it has been high for 100 ms
  after the settings; the V850 reacts to a line after 100 us and gives a frame up
  after 1 s. That it waits for a slave that is not ready is an assumption, too: the
  real clock does not stop, so an overrun or underrun of the real link would not show
  here. A slave that only receives has no underflow. The V850 says once
  that each channel takes messages. `machine/nbtevo_v850.c` and `v850.py` say where
  each of these comes from.
- ROM service 0x105 does nothing: we do not know what it is.
- The flash window moves in steps of 4 KiB.
- Images: 16 MiB of flash (the loader uses the first 768 KiB), the 8 GB eMMC, the
  order of partitions 3 and 4, identical boot loader partitions, the number of inodes
  of three file systems, and hard links from the
  package to the live tree for every file (see `mkemmc.py`).

## Settings that are invented

No value of a real unit is in here. `v850.py` lists those that are not 0:

- Boot info: boot mode "1", application system, hardware index 5 (the first that
  the plugin calls "D1 sample or higher"), IPC version 2, wake-up reason 0.
- Car coding: 8 groups, all 0 except where the plugin or `start_screen.sh` has a
  default (country unknown, display 1280x480, tracing external and so on) or a
  field has only one known value. The car's model is "unknown".
- Adjustment data: an empty EEPROM, all 0xff. There is no serial number, part
  number or variant. Set are only the versions, the checksum, "not in production"
  and four locally administered addresses, 02:00:00:00:00:01 to :04.
- No key data. Coding files, activation and signature checks are not touched: what
  the firmware refuses without them stays refused.

## What is missing

- V850: messages about ignition, keys and CAN. In the stock configuration they go to
  the Jacinto; the channels to the OMAP are only those of `most`, the watchdog, the
  touch controller and a spare one. A request for a reset is not carried out.
- "Resets have been deactivated" in the log: that is the firmware's default while
  the service that reports the state of the head unit is absent. It runs on the
  Jacinto. With it, and in a normal state, the firmware would reset itself when an
  essential program ends.
- `NavNBTEvoController` ends with SIGBUS in some runs. From its code, this is a race
  in the firmware: it reads a shared memory object that another program has created
  but not yet given a size. A slow host makes it more likely.
- Interrupts of the C2C link and the companion chip (startup cascades 0x200, 0x220
  and 0x240).
- Function of PCIe (the driver reports a link timeout), SATA, Ethernet, C64x DSP,
  Jacinto, GPU and display.
- 3 and 4 GiB boards.

## What a picture would need

From reading the files only; nothing of this is modelled.

- The OMAP draws and puts out the picture: tiler (DMM), Cortex-M4 subsystem ("ducati"),
  QNX screen with SGX544 and a Vivante GC320, DSS with HDMI. The SYNC 3 machine has
  models of the DMM, DISPC and SGX; GC320, HDMI and the M4 subsystem are missing.
- The Jacinto is a DRA6xx ("Jacinto 5", DM814x family): Cortex-A8 and C674x DSP. It
  starts from a NOR flash of its own, with its own loader and QNX; PCIe is only the
  link to the OMAP, which is the root complex, and carries a virtual Ethernet. Tuner,
  audio, MOST, the display link's transmitter and the state of the head unit are its
  work. Loader, system and application are in the packages; the sound data were not
  found, and what a unit has stored is not there. The exact revision is not known.
- Order that seems best: display path of the OMAP first, then the Jacinto as a second
  machine with PCIe between them. Risks: QEMU has no C674x, which takes part in the
  Jacinto's start; HDMI hot plug is the Jacinto's work; and the services that the user
  interface waits for run there.
- Real time: the loader says "Unusual delay in ipl startup" and prints its time
  stamps because emulated code in flash is slower than its limit.

## Tests

`SANITIZE=1 ./build_qemu.sh` makes a second build in `build-asan`; with `QEMU` set to
it, `test_machine.py` fails on each report about the files of the machine.

```bash
python3 -I tests/test_machine.py        # devices; WORK, QEMU, SYSROOT as above
python3 -I tests/test_v850.py           # v850.py, taken apart as the firmware does it
python3 -I tests/test_run.py            # what can be reached from run.sh's sandboxes
python3 -I tests/test_images.py         # what the image tools write, read back
```
