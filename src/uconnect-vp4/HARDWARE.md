# Emulated hardware

What the QEMU machine `harman-cmc` implements of the Harman CMC board (Uconnect VP4), as of 2026-12-24
with firmware 18.45.01 NA. Part names of the real board come from the firmware (`gpio.conf`, `boot.sh`,
driver command lines), not from a board inspection.

- **Tested**: seen working in the running radio.
- **Used**: the firmware boots and runs on it, but it was not tested by itself.
- **Written, not tested**: code exists; nothing exercised it.
- **Stub**: registers can be read and written, nothing happens.
- **Missing**: no answer, as if the chip was not fitted.

## Implemented

| Hardware | State | Notes |
|---|---|---|
| CPU: OMAP3730, Cortex-A8 | Tested | QEMU's own core. Not cycle accurate |
| RAM | Tested | 512 MiB. The IPL writes the SDRC for this size (register MCFG_0 = 0x03690019: 14 row and 11 column bits, two banks), and the start program of the IFS reads that size back, accepting also 256 and 128 MiB (`startup-omap3730cmc`, the error "failed to init RAM"). A real 2014 Jeep unit showed `FreeMem:91Mb/512Mb` in the published IOActive research (`pidin info`). See the memory note below |
| Boot ROM | Tested | small stand-in that starts the IPL in SRAM; no boot device search |
| Interrupt controller, 11 timers, 32 kHz counter | Tested | |
| Clocks and power (PRCM) | Used | enough for the drivers; no real power saving |
| System DMA | Tested | the firmware uses it for the card, the NAND and the sound. Descriptor lists of all types, transparent copy and fill are only covered by `tests/`. No bursts, no channel priorities; it reaches what the manual gives it, not the interrupt controller |
| UART3, console | Tested | both directions |
| UART1, UART2, UART4 | Used | the ports work, nothing is connected to them |
| GPIO, 6 banks | Used | the V850 lines and the tuner and audio DSP resets are wired; the other resets and LEDs go nowhere |
| I2C, 3 buses | Tested | the tuners, the FRAM and the voltage chip answer; the authentication chip if it is asked for, see below |
| SPI, 4 controllers | Tested | only SPI3 has devices: the V850 and the audio DSP |
| NAND, 256 MiB | Tested | read, program, erase, prefetch, Hamming and BCH ECC. No bad blocks, no wear |
| eMMC, 15007 MiB | Tested | the size of the Micron part named in the firmware's `mmc.sh`. The model is QEMU's `emmc`, which shares most of its code with the SD card. It knows no 1.8 V supply, so the host controller adds that bit to the card's answer to CMD1 |
| SD card slot | Written, not tested | `-drive if=sd,index=1` |
| FRAM, 8 KiB | Tested | filled with an invented identity by `mkfram.py` |
| Core voltage chip | Used | stores its registers only |
| LCD output | Tested | 640x480, graphics and two video layers, scaling, alpha. The picture comes at the rate that the firmware sets with clocks and blanking. No brightness or backlight |
| SGX530 graphics, 2D | in part | the driver's own programs run, for the data sequencer (PDS) and for the shader core (USSE), in the interpreter of `gpu/`. The microkernel, the rasterizer and the pixel back end are replaced in C; the version numbers and structure sizes are those that this firmware's driver expects. Fill, copy, all formats of colour, raster operations, colour keys, blending, scaling up, overlapping copies: compared in the radio with a second implementation. Rotation without blending, palettes of 256 colours, YUY2 and UYVY: only in `tests/`. What is not known is not drawn and is in `qemu.log`, once each: palettes of 2 and 16 colours, YUV with a matrix (`PVR2DBlt3DExt`), YUV in planes (`TODO.md`) |
| Sound from the CPU (McBSP2, DMA) | Tested | eight slots at 48 kHz, to the audio DSP |
| Audio DSP (ADAU1442, 1445 or 1446) | Tested | `hw/adau144x.c`: runs the program that the radio loads into it. Volume, balance, fader, tone, loudness and the choice of the source work and were measured, see [AUDIO.md](AUDIO.md). The instruction set is not public; it was derived. The PC plays the front pair; only the `wav` backend was tried, not PulseAudio, SDL or ALSA |
| AM/FM tuners (Si4761 and Si4769; EU: two Si4766 and Si4769) | Tested | `hw/si476x.c`: power-up, patch, properties, tuning, signal quality, RDS. The stations come from a text file (`air-us.ini`). Seek, RDS name, text and type, presets work. Their sound goes through the audio DSP, see [TUNER.md](TUNER.md) |
| Touch panel | Tested | one finger; mouse, VNC or `cmc-vm touch` |
| USB host (EHCI, OHCI) | Tested | a USB stick and a virtual phone (`cmc-vm phone`), hot plugged. Slow devices go to the OHCI companion, which the firmware was not seen to use |
| USB OTG port, both roles | Tested | `hw/omap3_musb.c`, see below. As a device it needs a program at the other end of the cable |
| V850 controller ("IOC") | in part | see below |

### V850 messages

The V850 connects the radio to the car. The link itself works on all channels; the content is implemented
only for these:

| Channel | Use | State |
|---|---|---|
| 0, 1 | flow control, watchdog | Tested |
| 2 | ignition, power mode, anti-theft state, shutdown request | Tested (`key-on`, `key-off`, `shutdown`) |
| 3 | touch | Tested |
| 4 | reset, which software the V850 runs, power off | Tested; its boot loader, which an update uses, has no model |
| 9 | the clock, which the V850 keeps while the radio is off | Tested. It starts with the PC's local time; what is set on the radio is lost when QEMU ends |
| 18 | texts for the instrument cluster: which source, title, caller | Tested. Each text is taken and logged, `cluster.py` makes it readable, and the navigation's fields on channel 6 too. What a car shows is not modelled |
| 5 GPS and dead reckoning, 6 CAN (the two knobs, buttons beside the screen and the steering wheel buttons can be sent, `cmc-vm volume`, `tune`, `button` and `wheel`), 10 hardware control, 11 diagnostics, 12 emergency call, 13 display, 15 modem | | Missing: the radio's messages are logged and not answered |

Any message can be sent by hand with `./cmc-vm ipc 'CHANNEL HEX...'`.

### Memory size

A real VP4 board has **512 MiB**, on this evidence:

- The initial program loader (`nand-ipl-omap3730cmc.bin`) writes the SDRC controller for one chip select with
  `MCFG_0 = 0x03690019`: RAM size field 0x369 (two 2-MiB-per-bit halves giving 512 MiB over two internal banks), 14 row and
  11 column address bits. That describes a 512 MiB low-power DDR part.
- The IFS start program (`startup-omap3730cmc`, source path `.../boards/omap3730cmc/init_hwinfo.c` in its strings) branches on
  a stored size and accepts only 128, 256 or 512 MiB, printing "ERROR: failed to init RAM -- invalid size specified." otherwise.
  So the family has board variants, but this image's IPL sets up 512 MiB.
- Published security research on a 2014 Jeep Uconnect of this family (IOActive, Miller and Valasek) shows `pidin info` with
  `FreeMem:91Mb/512Mb` on the real unit.

The model sets the same `MCFG_0` and has 512 MiB. The Android Auto receiver with a running session uses about 8 MiB and the
system leaves over 300 MiB free, so there was no reason to trim it for a smaller board.

### USB OTG port

The OMAP3730's second USB controller, a dual role core by Mentor at 0x480ab000 (interrupts 92 and 93), from TI's public manuals
SPRUGN4 (DM37x) and SPRUH77 (OMAP-L138, which has the same core and describes it better) and from what the Linux driver
`drivers/usb/musb` knows about its DMA registers and role changes. All registers of the common, indexed and per-endpoint banks,
15 + 15 endpoints with 16 KiB of FIFOs of any size, double buffers, splitting and joining of bulk packets, eight DMA channels in both
modes, high and full speed, suspend, sessions with ID and VBUS. Not there: isochronous endpoints, the electrical test modes, split
transactions, and wrong data toggles, which QEMU's devices do not know. Which PHY the board has is not known: its ID registers
read 0.

**The ID pin** decides the role when the software begins a session. Its level on the real board is not known, so it is an option:
`-M harman-cmc,otg-id=low` (the default: host), `high` (device), or `open` (reads high only while the software has switched on the
PHY's pull-up `IdPullup`). In a running machine: `qom-set /machine/otg id-pin high`.

**As a host** it is the QEMU bus `otg.0` with one port: `device_add usb-storage,drive=stick,bus=otg.0,port=otg`. Always give the port: without
it QEMU puts a hub of its own in between. Devices without `bus=` go to the other controller (EHCI), as before.

**As a device** its host is a program outside QEMU, at `-chardev socket,id=otg,path=FILE,server=on,wait=off`. One at a time; closing the
socket is pulling the plug. Messages, little endian: u32 length of the rest (4 to 65536), u8 kind, u8 endpoint (bit 7: IN), u16 tag, data.

| To QEMU | | From QEMU | |
|---|---|---|---|
| 1 | attached, VBUS on; u8 speed: 0 full, 1 high | 0x81 | pull-up; u8 on or off, u8 speed. Again after a reset if the speed is lower than hoped |
| 2 | detached | 0x82 | answer to 4: u8 status, IN data |
| 3 | bus reset | 0x83 | answer to 5: u8 status |
| 4 | control transfer: 8 bytes, then the OUT data. It asks for 65531 bytes at most | 0x84 | answer to 6: u8 status, data |
| 5 | OUT transfer, a multiple of the packet size has no end mark; empty: an empty packet | 0x85 | the device asks to be woken |
| 6 | IN transfer; u32 most bytes (up to 65531). Ends with them or with a short packet | | |
| 7 | cancel the transfer with this tag | | |
| 8, 9 | suspend, resume the bus | | |

Status: 0 done, 1 stall, 2 no device, 3 cancelled (also by a bus reset), 4 the device sent more than asked, what fits follows. While the
device says NAK there is no answer. Like a real device it has to be found at the address that SET_ADDRESS gave it: if the
software does not write FADDR, transfers fail with 2 after 5 ms.

The same program can begin as an ordinary device, for a phone that changes its role: kinds with bit 4 set, roles exchanged. It sends
0x91 (on or off, speed), which plugs a device into `otg.0`; it gets 0x13 reset, 0x14 SETUP, 0x15 OUT, 0x16 IN, 0x17 cancel, and answers 0x92 to
0x94 as above.

**With a hub** between the port and the user's socket, which some cars are said to have: `-device cmc-usb-hub,bus=otg.0,port=otg`, and
the devices then at `port=otg.1` to `otg.4`. It is a high speed hub with QEMU's own numbers; nothing is known of a real one. A program at the
socket that begins as a device appears behind it, and the radio can use it. When it then turns into the host nothing reaches the
radio, because a hub passes no host upwards: that is why a phone that changes its role does not work there. QEMU's `usb-hub` is full
speed only, and the radio does not notice what is plugged into it later: it announces two bytes for a report of one, and the stock driver
drops such reports.

**Which port a user's socket is on** in a real radio is not known; probably this one, with the built-in modem at the EHCI. For it: the tool
`usbPowerSwitch` switches the power of this controller's PHY only. In the emulator devices go to the EHCI unless `bus=otg.0` is given.

**Tried with the stock software**, whose driver `devu-omap3530-mg` is a host only:

- Sticks, read and written, and the virtual Android phone with a whole session work, also behind the hub, also plugged and pulled while it
  runs. A full speed keyboard is recognized. `usbPowerSwitch -p0` and `-p1` take the stick away and bring it back.
- The stock driver never reads ID. With ID high and a stick nothing is found; a phone that attaches as a host gets a pull-up, since the
  driver leaves SOFTCONN on, but no answer to its first request.
- `umount /dev/io-usb/devu-omap3530-mg.so` ends the driver for this controller alone; the EHCI's goes on. It clears DEVCTL and POWER, and
  other software can have the registers and the interrupt. `mount(2)` of the driver to the name `/dev/io-usb/io-usb`, with the flag `_MFLAG_OCB`,
  brings it back; the radio's `mount` command said "Invalid argument". But it leaves its handler for the DMA interrupt (93) behind when
  it goes: when it was ended and loaded twice with its old options and used in between, the radio's kernel stopped and the radio started anew.
  With the option `nodma` it can come and go. No program may be at a device then: `io-usb` never frees what it keeps for it, and in the end
  lists no device here any more ([CARPLAY.md](CARPLAY.md), "Which phone").
- A device pulled out in the middle of a transfer: the core reports the error of three tries without an answer (bulk and control), then the
  disconnect. Without the first the stock driver waits for ever and finds no device any more.

**When software gets the device role** (the stock driver gone; the receiver's driver `carplay/musb.c` does it for "open" and "low"):

| ID | |
|---|---|
| high | at once: a session and SOFTCONN, and the host outside sees the pull-up |
| open | the same, as long as `IdPullup` in the PHY is on. Without it ID reads low |
| low | not by a session: that makes a host with VBUS on, and an attached host sees nothing. But by the role change of USB OTG: host first, the phone as a device; the radio suspends the bus (SUSPENDM), the phone lets go, and the core is the device with ID still low. When the phone detaches it is the host again |

The last line is as the Linux driver describes the core. Whether a real phone and the real board do it is not known.

### Authentication chip

Off by default: nothing answers at 0x10 on I2C2, as if it was not fitted. `CMC_CHIP=FOLDER ./cmc-vm run`, or `-M harman-cmc,test-chip=FOLDER`,
adds a stand-in (`hw/cmc_auth_chip.c`) with the `test.key` and `test.pem` that `carplay/make-test-chip.sh` makes: with an RSA key it speaks
protocol 2, with a P-256 key protocol 3. **It is not Apple's and cannot be taken for it**: its device version is 0xEE, which no source gives
for a real one, and it takes only a certificate that "TEST CHIP - NOT APPLE" gave itself. No iPhone accepts it.

The registers are those that Apple's open HomeKitADK lists for a signature and the certificate, with their sizes, access, errors and values
after a reset. Others give error 1 or 2. While it works, and for a moment after each transfer, it does not answer. **These times are made up**: 400 ms
and 0.5 ms, `-global cmc-auth-chip.sign-ms=N` and `.access-us=N`. Which chip a real radio has, what the reset line (GPIO 162) does and how long
a real chip takes is not known.

Seen in the radio:

- The receiver's code (`carplay/chip.c`, `chip_qnx.c`, run by `tests/cp_chip.c`) reads the certificate in 0.3 to 0.8 s and signs with both kinds, 0.6 to
  0.8 s each. All signatures were good.
- Two such programs at once: 48 of 48 good, each about twice as slow. The I2C driver's lock keeps those apart that take it, as the
  stock iPod driver does too. It does not stop others: 400 reads of the FRAM during it were right and took 39 ms at most.
- The stock iPod driver, started by hand with the chip settings of its rule, refuses it at once ("Not supported"). Without a chip it goes on asking. With a
  version that it accepts it was not tried, since that would mean to pretend to be a real one.

### State that can not be saved

Only the OTG controller and the chip for tests describe their state for QEMU. `savevm`, `loadvm` and migration are refused.

## Not implemented

| Hardware | State | What you see |
|---|---|---|
| CAN and vehicle data: temperatures, climate, its buttons beside the screen, camera trigger | Missing | temperatures `--`, climate off |
| CAN gear, speed, day/night (V850 channel 6) | in part | `cmc-vm car` sends a made-up car's gear, speed and light; the radio's own services read them (used for Android Auto's driving state). Other CAN signals on the channel are logged and not answered |
| Vehicle configuration in FRAM | in part | `mkfram.py` stores the sockets (USB, SD, AUX) and the default car line; the rest is the firmware's defaults |
| Microphone (McBSP2 receiver) | in part | the audio DSP copies serial input 0 to McBSP2's receiver; `hw/cmc_mic.c` feeds that input from a WAV file or the PC's microphone, so the speech software and Android Auto hear it. The level of a real microphone is not known. Bluetooth voice (McBSP4/5) still records silence |
| Amplifier, and the DSP's analogue side | Missing | what the DSP sends out is what you hear |
| C64x+ DSP inside the OMAP (IVA2) | Stub | no code runs on it |
| HD Radio processor (I2C1, 0x17) | Stand-in, with `CMC_HD=yes` | only what an update asks: the step HD_FIRMWARE (`hdupdate`) asks for the chip's firmware version, and the stand-in gives the one in the name of the `hdcurrent.bin` of 18.45.01 (`STA680-51001569-0D000003-C0004.101`, not read from a chip), so nothing is written and the update completes. Without it the step fails and the update never ends. Programming is not modelled. Off by default: `dev-tuner` asks for the chip now and then, and what it does with an answer was not tried; HD stays off |
| Second DAB receiver | Missing | |
| SiriusXM / DAB receiver | Missing | the menus open, no channels |
| Bluetooth and Wi-Fi (Marvell 8688) | Missing | the phone page says for ever that hands-free is still loading |
| Cellular modem | Missing | no online services |
| GPS receiver, gyro | Missing | no position |
| Rear camera and video input | Missing | something asks I2C2 for 0x21 at the start: probably `isp-screen` looking for its ADV7180 video decoder (the driver is in it and the address fits; not traced) |
| Apple authentication chip | Missing | iPhone and iPod functions cannot work. A stand-in for tests of our own programs: see "Authentication chip" |
| SGX530 graphics, 3D (OpenGL ES) | Missing | reported in `qemu.log`, not drawn: 3D maps would stay blank |
| Network | Missing | no interface but loopback. USB network adapters were not tried |
| OMAP watchdog | Stub | a hung system is not reset |
| Reset by software | Written | the register is in `tests/`; the firmware's `reset` asks the V850 instead, which works |
| Deep sleep | Missing | |

## What this means for modifications

- **Good to test here:** HMI screens and themes, Lua and native services, boot scripts, settings and
  databases, files on USB.
- **Good to test here:** how the radio tunes, seeks and shows stations as a US or a European unit.
- **Needs the real radio:** real reception and the tuner's sound, Bluetooth, Wi-Fi, most of the car's CAN data, 3D maps,
  timing or speed, and installing an update. Sound output works (`CMC_AUDIO`, see `cmc-vm`).

Open work, with unfinished drafts for Wi-Fi and Bluetooth: `TODO.md`.
