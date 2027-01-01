# The Harman VP4 (CMC board) radio in QEMU

A QEMU 10.0 machine, `harman-cmc`, that boots the unmodified VP4 firmware (tested with 18.45.01 NA):
IPL from NAND, QNX 6.5, all services, and the Uconnect HMI with a working touch screen.

## Run it

```
cd src/uconnect-vp4
./cmc-vm run            # the terminal is the radio's serial console; Ctrl-A X quits
```

The radio's screen opens in a window (WSLg or a Linux desktop; it may be resized). The mouse is the finger.
Closing the window switches the radio off hard. Without a desktop the screen is a VNC server on a UNIX socket that
`run` names, never a network port: `vncviewer SOCKET` there, or `ssh -L 5905:SOCKET host` from elsewhere.
The splash comes after half a minute, the HMI in about two minutes on a busy PC.
`./cmc-vm shutdown` switches the radio off as the car does, and only that keeps everything: some services, the
tuner with its last station for example, save their state only then. `run -n` throws all changes away. From another terminal:

```
./cmc-vm shot radio.png       ./cmc-vm touch 230 435
./cmc-vm key-off              ./cmc-vm key-on              ./cmc-vm shutdown
./cmc-vm volume 20            # the volume knob; it starts at 0, 38 is full
./cmc-vm tune 1               # the knob for stations and songs
./cmc-vm monitor 'drive_add 0 if=none,id=stick,format=raw,file=/path/usb.img'
./cmc-vm monitor 'device_add usb-storage,id=u1,drive=stick'      # USB stick: /fs/usb0
./cmc-vm monitor 'device_add usb-storage,id=u1,drive=stick,bus=otg.0,port=otg'     # the same at the other USB controller
```

The radio has two USB controllers. Which one a car's socket is on is not known; it is probably the second, "OTG", which can also be a
USB device. Options for it when the radio starts: `CMC_HUB=yes`, `CMC_OTG_ID=high`, and `CMC_CHIP=FOLDER` for an authentication chip with
a key of your own. All are off by default. [HARDWARE.md](HARDWARE.md) says what they do.

QEMU runs in a sandbox made with bubblewrap (package `bubblewrap`): no network, no capabilities, limited memory, and of
your files only the images. The desktop is a gap in it. An X server (also the XWayland of a Wayland desktop) lets every
program that may open a window read the keyboard, see the other windows and send them input. PulseAudio lets one that
may play sound also record from the microphone and load modules. If you run software in the radio that you do not trust,
take both away: `CMC_DISPLAY=vnc CMC_AUDIO=none`. bubblewrap must be 0.8 or newer. Name other files when you start it: `CMC_FILES=/path/usb.img ./cmc-vm run`. The sockets are in a
folder of the VM that only you can open, and a VM that already runs does not start again. `qemu.log` and `ioc.log`
in the folder of the images start again at 16 MB, with the previous part in `*.old`.

Snapshots (`savevm`) and migration are refused: the state of the devices is not described. `run -n` is the way to try
something and forget it.

The images (`nand.img`, `emmc.qcow2`, `fram.img`), QEMU and everything else made from the firmware are in
`emu/uconnect-vp4/`, outside git: this repository holds no firmware. You need your own update package,
unpacked, and a QNX SDK (for `mkqnx6fsimg`). To make the images, with a fresh radio state:

```
E=../../emu/uconnect-vp4
export QNX_SDK=$E/qnx/qnx660-sdk QNX_LIBS=$E/qnx/qnx-host-libs
rm -f $E/vm/fram.img
./cmc-vm create $E/update        # the folder with installer/ primary/ secondary/
```

After a change in `hw/`, `./build.sh` builds QEMU (it lists the packages it needs).

## Try a modification

Make a folder that mirrors the card and pass it with `--overlay`; it adds to or replaces the stock files:

```
mymod/mmc0/app/share/hmi_rov/...      -> /fs/mmc0/app/share/hmi_rov/...   (mmc0 = apps, HMI; mmc1 = xlets)
CMC_VM=../../emu/uconnect-vp4/vm-mod ./cmc-vm create UPDATE_DIR --no-speech --overlay mymod
CMC_VM=../../emu/uconnect-vp4/vm-mod ./cmc-vm run
```

**Root shell:** `--overlay examples/debug-shell` gives a `cmc#` prompt on the console. It uses a developer
hook of the stock `boot.sh` (`/fs/mmc0/debugAudioPAL`). The shell shares the console with boot messages.
Keep such a machine in its own folder, for example `CMC_VM=../../emu/uconnect-vp4/vm-debug`.
`sloginfo -w >/tmp/log` in it shows what the services and the HMI (`flqnx`) do. Many usual tools
(`sed`, `head`, `wc`) are not on the radio.

Files in the IFS (`/bin`, `/usr/bin`, `/etc`, `boot.sh`) are in `ifs-cmc.bin` on NAND, not on the card.
An overlay cannot change them: rebuild the IFS and pass it to `mknand.py --ifs`. Not tried yet.

A change that works here is not proof that it is safe on the car's radio. Nothing here tests the
update package signature, the V850 or the real NAND.

## Tests

```
for t in tests/test_*.py; do python3 $t; done       # CMC_QEMU=... for another QEMU than that of build.sh
```

They need no firmware: made-up register accesses and a few ARM instructions, through QEMU's qtest protocol.

## What is emulated

The full list, with what was tested, is in [HARDWARE.md](HARDWARE.md). In short:

| Part | State |
|---|---|
| OMAP3730 CPU, interrupts, timers, DMA, clocks, GPIO, I2C, UART | works. The clocks keep the time of the PC as long as its CPU is fast enough |
| NAND with ECC, ETFS on it | works; `mknand.py` formats ETFS and makes the installer's folders |
| eMMC, 4 partitions | works |
| FRAM | works; `mkfram.py` writes an invented product id, serial and part number, and the sockets of the car |
| Display, SGX530 2D | works: the driver's 2D programs for the shader core are executed (`gpu/`), the rest of the GPU is a replacement in C. 3D is not emulated |
| Touch | works (mouse, `cmc-vm touch`) |
| V850 | ignition (key-off can take more than 15 s to blank the screen), power mode, touch, clock, reset. Everything else through `cmc-vm ipc 'CHANNEL HEX'`; the radio's messages are in `ioc.log` |
| USB host | works: stick mounted and indexed by the media engine |
| Serial console | works both ways |
| CAN / vehicle data | none: temperatures show `--`, climate is off. `mkfram.py --ports` sets the USB, SD and AUX sockets; the rest of the vehicle configuration has the firmware's defaults |
| Audio output | works: the stock player plays a USB stick chosen on the screen. Compared as a WAV file; live playback was not tried. The first second after a boot can stumble (`TODO.md`). The microphone works too: `cmc-vm mic FILE.wav`. The audio DSP works too, so **the volume starts at 0**: turn it up with `./cmc-vm volume 20`. Bass, middle and treble need `mkfram.py --cabin`: [AUDIO.md](AUDIO.md) |
| Tuner | AM and FM with RDS from made-up stations in a text file (`CMC_AIR`), as a US or a European radio, with sound: [TUNER.md](TUNER.md). To store a preset hold it for 3 s: `cmc-vm touch 320 68 3` |
| SiriusXM, HD Radio | no reception |
| Bluetooth, Wi-Fi, modem, GPS, camera, network | not present. The phone page says for ever that hands-free is still loading |

**Android Auto and CarPlay** by cable can be added to a copy of the firmware, both in one image. They run in the emulated radio with stand-ins for the
telephones and for Apple's chip; no genuine phone has had a session. [ANDROID-AUTO.md](ANDROID-AUTO.md) has what both share (building an image, the radio's interface,
the picture, the sound), [CARPLAY.md](CARPLAY.md) what is different with an iPhone, and what happens with both kinds of phone at one radio.

Not tested: the SD slot, installing an update from USB, the `hmi_ru` HMI, other firmware versions. An update of a US unit
needs `CMC_HD=yes`: its step HD_FIRMWARE asks the HD Radio processor for its version and fails without an answer. With that
stand-in the 18.45.01 update ran to "Software Update successfully completed" on an older, simpler form of this machine
(no tuners, no sandbox); on this one it was not tried ([HARDWARE.md](HARDWARE.md)).

## Speed

Emulation of the CPU sets the pace; other work on the PC slows it down directly. `qemu.log` holds only errors by
default: `CMC_LOG=unimp,guest_errors` is for work on `hw/` and slows the radio. `apply.sh` also patches QEMU's
SD card (`sd-read-ahead.patch`): 64 KiB host reads instead of 512 bytes, and makes the CPU sleep in the QNX
kernel's idle loop (`idle-branch.patch`), which otherwise keeps a host CPU at 100 %. `tlb-jump-cache.patch` is an upstream fix. Older images
have a card of 16 GiB (`qemu-img info`), larger than the real one; the firmware's `antiReadDisturbService` then reads
it without a pause. Make them again with `cmc-vm create`. Under WSL keep the images on a Linux drive,
not on a Windows one.

Open work and unfinished drafts: `TODO.md`. What is emulated: `HARDWARE.md`. US and European FM: `TUNER.md`.

## Facts found on the way

- In firmware 18.45.01 the board is a TI OMAP3730 (Cortex-A8, SGX530) with a 640x480 screen and a Marvell 88W8688 for
  Wi-Fi and Bluetooth. `docs/uconnect/vp3-vp4-vpr4-harman.md` names other parts (i.MX53, 800x480, BCM4330);
  that was not reconciled.
- Blank FRAM gives an endless "Loading...": without a `productid` `variant export` prints nothing, and
  `hmiGateway` (HMI to D-Bus bridge) dies in `strlen(getenv(...))`.
- FRAM fields (`fram.conf`) are followed by a CRC-16/CCITT-FALSE, little endian.
- `/usr/var` is a link into ETFS. If `/fs/etfs/usr/var` is missing, `qdb` does not start and nothing is saved.
- The ETFS format is in `mknand.py`, the V850 messages at the top of `hw/cmc_ioc.c`.
