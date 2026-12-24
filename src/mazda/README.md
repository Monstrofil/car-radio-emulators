# Mazda Connect CMU, type CMU150

QEMU machine `mazda-cmu` for the head unit computer of the Mazda Connect
system (Visteon/JCI, first generation). It runs the firmware of the update
package `cmu150_NA_74.00.324` as it is: stock boot loader, stock kernel with
its stock command line, stock init and stock programs from emulated flash
chips. Nothing in the firmware is changed, and none of it is in this
repository.

An earlier version of this directory booted QEMU's `virt` machine with a
kernel of our own, a replaced init and fake graphics libraries. It is gone.

## Use

    ./build_qemu.sh                               # QEMU 10.0.16 + machine/ + patches/
    ./make_storage.py QEMU PACKAGE_DIR STORAGE_DIR    # once, about 20 minutes
    ./run.sh STORAGE_DIR                          # window with the panel

`build_qemu.sh` builds outside of the repository, in `$MAZDA_BUILD` (default
`~/.cache/mazda-cmu`), and prints the path of the emulator. `PACKAGE_DIR` is the
unpacked update package. `run.sh --help` lists the options. Changes to the
flash chips are dropped at exit unless `--persist` is given. No network port
is opened, and the guest has no network: the Ethernet controller is there, but
nothing is connected to it.

The mouse is the touch screen. The console of the firmware is on the terminal;
it asks for a login.

### A car around the unit

    ./run.sh --unit unit-us.ini --air air-us.ini STORAGE_DIR

`--unit` connects a vehicle bus with a tuner and amplifier unit (TAU), `--air`
says which stations it receives. Both files explain their keys and mark each
value as known or chosen; a value that is not understood stops the start.
Without `--unit` the vehicle bus sleeps: no speed, no ignition, no radio.

For a European unit the storage needs another region setting, once, before the
first start with `--persist`:

    ./make_storage.py --region 1 QEMU PACKAGE_DIR STORAGE_DIR
    ./run.sh --unit unit-eu.ini --air air-eu.ini STORAGE_DIR

This is a change to the storage, not to the firmware: for this one session the
defaults file of the stock settings service is covered by a copy with the other
region, and the service itself stores it. How a factory sets the region is not
known, so the result was not compared with that of a real European unit.

### Sound and USB

`--sound DRV` plays what the audio codec puts out, `--wav FILE` writes it to a
file. FM is not in there: the TAU plays it in the car, the CMU never has it.
`--usb FILE` puts a stick with this image into "USB 1".

### Time

By default guest time is counted in instructions (`-icount shift=0`, one per
nanosecond, about what a 1 GHz Cortex-A9 does), and both processors take turns.
How fast the host is does not change what the guest sees. Two runs are still not
identical: the clock starts at the host's time and the random numbers are the
host's. The menu comes after about 32 s of guest time. On our
server that takes 134 to 143 s, about 125 to 134 s of it for the two
processors.

With `--realtime` guest time is wall time, the processors run in parallel, and
each GPU core has a thread. The menu came after 98, 113 and 114 s in three
starts. Before the GPU had threads, drawing kept QEMU's main lock for much of
the start, and services missed their limit of 45 s; without any drawing they
did not. In the three starts none was missed, but there is no guarantee on a
slower or busier host. The guest can also stop for up to 24 minutes: the stock
kernel programs its timer without a check for "too late", which a suspended
emulator is.

### The sandbox

The guest is software that nobody here has checked, and an emulator can have
faults. So `run.sh` and `make_storage.py` run QEMU through `cage.sh`, and so
does `run.sh` with the program that writes the log. It needs
[bubblewrap](https://github.com/containers/bubblewrap), from the PATH or named
in `BWRAP`. Inside there are

- no network, not even the host's own, no other process, no capabilities and
  no new user namespaces; `/proc` is read only, because uid 0 of the host could
  write to `/proc/sys` otherwise;
- of the files `/usr`, four names of `/etc`, the emulator, the images (read only
  without `--persist`), what the options of `run.sh` name, and a folder for
  the changes that are dropped at the end;
- of the environment only `LANG LC_ALL TERM TZ` and what the display and the
  sound need; of the open files only the standard ones and the log;
- the socket of the display only if there is a window, those of the sound
  server and `/dev/snd` only with `--sound`. Whoever has these can do what any
  program on that desktop can, listen to the microphone for example.
  `--headless` without `--sound` gives none of them;
- 4 GB of memory at most (`CAGE_MEMORY`), where systemd can set the limit. A
  start to the menu takes 1.3 GB. Without systemd there is no limit.

A display on another host, also one of `ssh -X`, cannot be reached from there.
QEMU options behind `STORAGE_DIR` see the paths of the sandbox; `--allow DIR`
adds a folder at its own path, for a monitor socket or a screendump for
example. `--no-sandbox` turns all this off.

## How the machine starts

1. The mask ROM is not in any package. `mazda_cmu.c` does its job in C: it
   reads the image vector table in the SPI NOR flash, copies the image to
   internal RAM and jumps to it.
2. Stock `bootstrap`, then stock IBC ("embedded bootloader 1.68.21"). The byte
   at NOR offset 0x10000 selects the main system (0xff) or the fail-safe
   system (0).
3. Main system: the loader reads the kernel from NAND through FlashFX. The
   kernel is 3.0.35 with ATAGs, no device tree. Its root file system is
   Reliance Nitro on FlashFX.

`make_storage.py` installs the package with the package's own scripts, inside
the emulator, in the stock fail-safe system. Its docstring names the three
differences from an update in the car.

## What is modelled

| Part | File | Source of the behaviour |
|---|---|---|
| i.MX6 Quad: CPU, GIC, timers, UART, I2C, eCSPI, uSDHC, USB, FEC | QEMU | QEMU, with `patches/` |
| Vehicle bus, tuner and amplifier unit, virtual stations | `cmu_tau.c` `radio_air.c` | the CMU's side of the protocol, firmware of the vehicle interface processor |
| Raw NAND 1 GiB, GPMI, BCH, APBH DMA | `nand_onfi.c` `imx6_gpmi.c` `bch_ecc.c` | reference manual, Linux |
| Pin mux, power, fuses, SDMA, CAAM | `imx6_iomuxc.c` `imx6_gpc.c` `imx6_ocotp.c` `imx6_sdma.c` `imx6_caam.c` | reference manual, Linux |
| IPUv3 scan-out, 800x480 panel | `imx6_ipu.c` `cmu_panel.c` | reference manual, Linux |
| GPU front end, MMU, events (GC2000, GC320, GC355) | `imx6_gc.c` | Freescale's GPL driver, etnaviv |
| GC320 2D engine (used by the compositor) | `imx6_gc2d.c` | etnaviv |
| GC2000 3D engine (used by the browser) | `imx6_gc3d.c` | etnaviv, trace of the command stream |
| Video decoder (VPU), VP8 only | `imx6_vpu.c` | Linux coda driver, the player in the firmware |
| Vehicle interface processor on eCSPI2 | `cmu_vip.c` | both sides of the firmware |
| Display unit: GMSL link, brightness, touch on UART1 | `cmu_display.c` | the host side in the firmware |
| Sound output: SDMA script, SSI, AUDMUX, codec | `imx6_sdma.c` `imx6_ssi.c` `tlv320aic310x.c` | reference manual, data sheet, Linux, the script in the kernel |
| Bluetooth controller with nobody around | `cmu_bt.c` | Bluetooth specification, scripts in the firmware |
| Apple authentication chip without certificate and key | `mfi_auth.c` | driver in the firmware, public descriptions |

Each file says at its top what it covers and what in it is guessed. Accesses
to anything else are logged and not answered with invented values:
`run.sh --log FILE` shows them.

Patch 0007 ties the private timers of the CPUs to the clock controller. With
QEMU's fixed 100 MHz one installation stopped for good in an `umount`, waiting
for the kernel's RCU; the next one with the patch went through. That the clock
was wrong is measured, that it caused the stop is a conclusion.

## Open fault

One start of the European unit ended with a black screen (busy host, counted
clock). The menu came, but 81 s after the start, in guest time, the firmware's
service manager found that several of its programs had not answered its heartbeat
since second 60, and ended them; at 124 s the user interface was gone. The guest's
clock had not jumped. Why the answers were missing is not known, nor how often
this happens.

## What is missing

- Sound input (microphone), and the analog part of the codec: levels, mixers,
  filters.
- Video decoder: other codecs than VP8. The decoder's own firmware is loaded
  but not executed; libvpx does its work.
- The vehicle interface processor's own firmware is not run. What it sends by
  itself is there as far as this vehicle has the units for it: `cmu_vip.c` lists
  it. Missing are about 100 reports that each need a message of another unit
  (climate, doors, tyres, driver assistance, ...), and one with its own load.
  Messages of the CMU that it does not know are logged with their numbers.
- Tuner: HD Radio, DAB, traffic announcements, the switch to an alternative
  frequency.
- Phones: no Bluetooth device is ever found, and an Apple device would refuse
  the unit, as nobody but Apple can make the certificate. Android Auto was not
  tried.
- Wi-Fi, GNSS, video input (ADV7182), the IPU's image converter, the vector
  graphics core.
- 3D: only what the GUI uses. Depth and stencil tests, mip maps, branches in
  shaders, multisampling and compressed textures are reported in the log and
  the draw is skipped.

## Tests

    tests/test_abuse.py [--qemu FILE] [--threads] [--fuzz ROUNDS] [TEST...]

They need no firmware and run no guest code. Each writes registers and memory
as a wrong or hostile driver would (descriptor rings that point to themselves,
sizes at the end of their field, addresses that are not memory, resets in the
middle of work) and demands that the emulator answers within 2 s, stays alive,
does not grow without limit and does the right thing afterwards. The 2 s are
measured twice: as the time that the emulator computes, and as the time that it
sleeps, less what it waited for a CPU of the host. `sound_works`
and `gc_draw_works` check the good case. `bch_corrects` compares the parity on
the flash with a second implementation, written in the test from the definition
of the code, and puts every number of wrong bits up to the limit into a page.
`run_sh_cage` puts a program in the place of QEMU that looks for ways out of
the sandbox; it and two others need bubblewrap. Four tests are called guards:
they pass on all earlier versions, so they have not found a fault yet.

## Measured, and guessed

Measured (from the firmware or from a run): boot chain, partitions of NOR and
NAND, 1 GiB of RAM (a strap pin that the boot loader reads), board code,
console on UART2, all wiring named in the source files, the protocols on
eCSPI2 and UART1 as far as they are answered. A sound file from a USB stick
came out of the codec with a constant level and an error of at most one step of
16 bits, after the player's own fade-in.

Guessed: silicon revision TO1.2, sizes of the two eMMC partitions, type of the
deserializer (one without HDCP), period of the touch interrupt (the firmware
only demands less than 100 ms), and what else is marked GUESSED in the
sources. No real CMU was compared.

### Chosen to satisfy the software

These values and behaviours are here because the firmware needs some answer.
None was compared with a real unit.

| Where | Choice | Why |
|---|---|---|
| Fuses | all 0, except a made-up calibration of the temperature sensor | the kernel's thermal driver reads it |
| GPC, VPU, IPU, SDMA, GPMI, GPU | resets and power switches are done at once | drivers poll for the end |
| CAAM | block versions: one engine of each kind; no ciphers: such a job ends with an error, and the kernel uses its own code | the driver reads the versions and tests itself |
| NAND, eMMC | one of the two chip types that the boot loader accepts; an operation takes the typical time of its data sheet; the chip makes no bit errors and no bad blocks of its own; an erased eMMC reads as zeros | FlashFX formats what it finds |
| NAND at a reset | the chip has its power-on state when the emulator starts. A warm reset does not reach it, as it has no reset pin: it keeps its feature settings until the software sends command 0xff | the power stays on in a warm reset. Whether the CMU cuts the power of the chip then is not known |
| GPU | an engine is done with the end of its command. "Idle" is shown unless work goes on. Idle queue looked at every 20 us, later every 500 us | the driver waits for both |
| IPU | 60 pictures per second, whatever the timing registers say | the display software waits for the interrupts |
| Video decoder | time per command, number of picture buffers. Its firmware is loaded, not executed; the version that it would report is taken from the loaded code, at an instruction that sets it | the player asks |
| Temperature | always 40 degrees | the kernel's thermal driver reads it |
| AIPSTZ, MMDC, USB non-core | registers that read back what was written, and do nothing | drivers change single bits in them |
| Vehicle link | a transfer is offered every 10 ms; the heartbeat clock starts with the first message of the host | the host drops its queue after 500 ms without an offer |
| Vehicle | that 10000 means standstill, in steps of 0.01 km/h, is from the public opendbc project, not from the firmware | the wheel speeds, every 100 ms |
| Vehicle | the ignition switch is in position 5 (`ignition` in the unit file). Gear, parking brake and key are 0, which is "not reverse" | both processors take 4 and 5 for "on" |
| Vehicle interface processor | its storage is empty: it reports the settings that its firmware then starts with, and 0xff for units that have said nothing. The supplies for microphone, camera and USB have no faults | the CMU asks for the settings and shows them |
| Vehicle | its lights are off, so it is day (`night` in the unit file) | the interface processor reports it after the host's first message |
| Tuner | 50 ms to tune, RDS from 18 dBuV, seek starts again at the other end of the band, 32 stations in the list, spectrum losses next to a station | only a real TAU would show it |
| Display unit | type of the deserializer, the contents of its registers after power-on, status bytes, touch interrupt every 50 ms | see `cmu_display.c` |
| Bluetooth | address 02:00:00:00:00:01, version 4.0, buffer sizes, feature bits; vendor commands and patches are acknowledged and ignored | the start scripts want an answer |
| Authentication chip | version 5, no certificate, signing fails | without the chip no service for USB media starts |
| USB | with `--usb`: hub 0424:2640, stick in port 2 | the firmware tells the model year by its hub: this one is "Desay MY14" |
| SDMA script | known by its checksum. A descriptor without the "done" bit stops the channel; what the ROM of the block does there is concluded from the driver | the ROM is in no package |

The emulator also has limits that no chip has, so that a guest cannot stop or
fill the host. Work is cut into turns: GPU 2,000,000 units, then a pause of
200 us; NAND chain 64 commands or 1 ms of
the chip's work, then as long as that would take, all channels together, as
they share the chip; CAAM 16 jobs or 1 MiB, then
100 us; SDMA 8
bursts and 4 descriptors each; codec 256 frames. One draw may use 256 MB of
textures. Log lines of one kind end after 64 (Bluetooth) or 200 (3D), the log
file at 64 MiB, the sound file at 128 MiB. DMA reaches memory, and the
SDMA the transmit registers of the three SSIs besides, never other registers.

A page takes its time on the bus, 25 ns per byte of the layout, and on top what
the host needs for a strong code (more than 208 bits of parity per chunk) and
for correcting errors: 4 ns for each step of the search. The real unit is
faster there.

Snapshots and migration are refused, as the state of the devices is not saved.

## A dump of a real chip

`nand.img` has the order of a raw dump: each page 4096 bytes and then its 224
spare bytes. Such a dump has bit errors, and the BCH unit corrects them as the
i.MX6 does: up to the limit of the layout, with the number of corrected bits in
the status of each chunk. The firmware uses chunks of 512 bytes with 16
correctable bits, over GF(2^13). Its field polynomial and the order of the bits
are those of Freescale's flashing tool (imx-kobs), and the results are the same
as those of `lib/bch.c` in Linux. Not confirmed is the polynomial for
GF(2^14), 0x4443; the firmware does not use that field.

No dump of a real chip was at hand. Instead a tenth of all chunks of an
installed image got 1 to 16 wrong bits each, at random places: the unmodified
firmware starts from it to the home menu, and no chunk is uncorrectable.

A chunk counts as erased when it has no more zero bits than BCH_MODE allows.
The firmware leaves that at 0. An erased chunk with a flipped bit is then an
uncorrectable one, and its data go to memory as they are on the chip.

## What the log says about the picture

The two GPU engines know which bits of their states they carry out. Any other
bit that the guest sets is logged once ("have no effect here"), and a drawing
that needs something missing is logged and left out ("not carried out"). There
are two exceptions, which are logged with the same words but drawn: without
dithering, when a 16 bit surface asks for it, and without the clip
rectangle in a filter blit, about which the sources disagree. Transparency and
raster operations other than a copy are left out in filter blits.

In a tour through the menus, the settings and the FM radio the stock software
caused no line "not carried out" of a GPU. Of the first kind there were ten, for
eight states: two of the 2D engine (0x1234 bit 31 and 0x1324) and six of the 3D
engine (0x0a80, 0x0a84, 0x0a8c, 0x14a4, 0x1654, 0x2080). Their meaning is not in
the public register lists, so whether they change the picture is not known. Not
every page was opened, and no picture was compared with a real unit.

The GPUs have a memory base and a page table for each of their units. The driver
gives all units the same ones; the model uses those of the front end for all, and
says so in the log when another unit has a different one.

The display processor of the IPU lays two planes over each other and converts
colours with the coefficients that the software loads, by the formula of
Freescale's reference manuals. The stock software uses that for its videos.

Gamma correction is not carried out, and the log says so once. The software
switches it on during the start and leaves it on, so a real panel shows other
levels than the window. What is known:

- The table is a contrast setting. The display service has the driver load it.
  The firmware's own function gives exactly the values that are in the
  registers: 54 of 100 by day, 60 by night, 50 would change nothing. Day or
  night comes from the vehicle (`night` in the unit file).
- That function follows the manuals of i.MX53 and i.MX6: 16 pieces that begin at
  input 0, 2, 4, 8, 16, 32, 64, 96 and so on to 352, and an input that ends at
  383. Read so, with the level times 1.5 as input, the night table makes
  levels up to 21 black and levels from 235 white, with 1.25 times the contrast
  between.
- The same manuals say in the formula above that table that the input is twice
  the level, so it ends at 511, beyond the last piece. The manual of the i.MX51
  has the same input, but 16 pieces of equal length. Read that way, levels up
  to 80 would be black.

The readings give very different pictures, and nothing here can tell which one
the chip follows. Grey levels measured at the output of an i.MX6 with a known
table would.

Of the SDMA, the override of request lines (EVTOVR) is only stored. The log says
so when a channel other than 0 is started with it.

## Origin and licence

GPL-2.0-or-later, as each file says; the patches have the licence of the QEMU
files that they change. Names and meaning of the GPU's registers come from the
etnaviv project's rnndb (MIT licence, The Etnaviv Project).
