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
`/srv/mazda-build`), and prints the path of the emulator. `PACKAGE_DIR` is the
unpacked update package. `run.sh --help` lists the options. Changes to the
flash chips are dropped at exit unless `--persist` is given. No network port
is opened.

The mouse is the touch screen. The console of the firmware is on the terminal;
it asks for a login.

By default guest time is counted in instructions (`-icount shift=0`, one per
nanosecond, about what a 1 GHz Cortex-A9 does). The service manager gives up
on the system when a service needs more than 45 s to start, and with real time
an emulated CPU does not make that limit. The price is that the boot takes
longer on the wall clock than in the guest. `--realtime` switches this off.
Then the guest can also stop for up to 24 minutes: the stock kernel programs
its timer without a check for "too late", which a suspended emulator is.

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
| Raw NAND 1 GiB, GPMI, BCH, APBH DMA | `nand_onfi.c` `imx6_gpmi.c` `bch_ecc.c` | reference manual, Linux |
| Pin mux, power, fuses, SDMA, CAAM | `imx6_iomuxc.c` `imx6_gpc.c` `imx6_ocotp.c` `imx6_sdma.c` `imx6_caam.c` | reference manual, Linux |
| IPUv3 scan-out, 800x480 panel | `imx6_ipu.c` `cmu_panel.c` | reference manual, Linux |
| GPU front end, MMU, events (GC2000, GC320, GC355) | `imx6_gc.c` | Freescale's GPL driver, etnaviv |
| GC320 2D engine (used by the compositor) | `imx6_gc2d.c` | etnaviv |
| GC2000 3D engine (used by the browser) | `imx6_gc3d.c` | etnaviv, trace of the command stream |
| Video decoder (VPU), VP8 only | `imx6_vpu.c` | Linux coda driver, the player in the firmware |
| Vehicle interface processor on eCSPI2 | `cmu_vip.c` | both sides of the firmware |
| Display unit: GMSL link, brightness, touch on UART1 | `cmu_display.c` | the host side in the firmware |
| Audio codec, registers only | `tlv320aic310x.c` | data sheet, Linux |

Each file says at its top what it covers and what in it is guessed. Accesses
to anything else are logged and not answered with invented values:
`run.sh --log FILE` shows them.

Patch 0007 ties the private timers of the CPUs to the clock controller. With
QEMU's fixed 100 MHz one installation stopped for good in an `umount`, waiting
for the kernel's RCU; the next one with the patch went through. That the clock
was wrong is measured, that it caused the stop is a conclusion.

## What is missing

- Sound: SSI is not modelled, so nothing plays.
- Video decoder: other codecs than VP8. The decoder's own firmware is loaded
  but not executed; libvpx does its work.
- The vehicle. Most messages to the vehicle interface processor get no answer
  (they are logged with their numbers). A real one also sends on its own; here
  it is silent once the start is over, so the firmware takes it for hung and
  resets it once a minute ("VIP Rebooted -- Missing Messages").
- Bluetooth, Wi-Fi, GNSS, radio tuner, video input (ADV7182), Apple
  authentication chip, the IPU's image converter, the vector graphics core.
- 3D: only what the GUI uses. Depth and stencil tests, mip maps, branches in
  shaders, multisampling and compressed textures are reported in the log and
  the draw is skipped.

## Measured, and guessed

Measured (from the firmware or from a run): boot chain, partitions of NOR and
NAND, 1 GiB of RAM (a strap pin that the boot loader reads), board code,
console on UART2, all wiring named in the source files, the protocols on
eCSPI2 and UART1 as far as they are answered.

Guessed: silicon revision TO1.2, sizes of the two eMMC partitions, type of the
deserializer (one without HDCP), period of the touch interrupt (the firmware
only demands less than 100 ms), and what else is marked GUESSED in the
sources. No real CMU was compared.
