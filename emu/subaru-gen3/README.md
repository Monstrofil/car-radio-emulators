# Subaru Starlink Gen 3.0 "High" head unit in QEMU

Machine `subaru-gen3` of the QEMU build in `../vp4r`: TI DRA74x, 2 GiB RAM,
eMMC, RH850 companion controller. The unit runs QNX 6.6. No firmware is in this
repository; the update package `Rel_A2.20.07.20_NAFTA_HIGH` supplies it.

**One step does not use unmodified firmware.** To prepare a blank eMMC, the stock
boot image is started once with one of its scripts, `/bin/boot.sh`, replaced
(`host/factory-ifs.py`, "factory bench"). This image runs from RAM and is never
installed. Everything after it is unmodified and not hooked: boot loader, boot
image, updater, and the system that the updater writes and that then starts from
the eMMC.

Why there is no unmodified way from the package to a blank unit:

- The updater needs a partitioned eMMC, a request for an update in the data
  partition, a vehicle code and an installed version. Without the first two it
  does not start, without the others it refuses.
- The boot image does hold the scripts for that: `/bin/init.sh` partitions and
  formats, `/bin/startUpdate.sh` asks for the update stick. Nothing starts them.
  A person would, at the serial console, but the image puts a login with a password
  in front of it. The password is not in the package in readable form, and it was
  not looked for.
- The boot loader has a USB mode in which a PC writes whole images to the eMMC
  (its answers are those of the fastboot protocol). Such images are not in
  the package. This may be how the factory does it (a guess).
- The boot loader's UART menu loads boot images and writes the QSPI flash; it does
  not partition the eMMC.

So the bench image runs the firmware's own `/bin/init.sh` without a login and
writes the vehicle code, a placeholder version and the update request.

The **boot ROM** is not in the package either: `../vp4r/machine/subaru_gen3.c`
finds a boot image in the enabled eMMC boot partition, on the SD card or on
UART3, copies it to on-chip RAM and starts it with the ROM's parameter block.

## Files

| File | Purpose |
|---|---|
| `subaru-vm` | starts QEMU in a sandbox; eMMC and logs per `--name` |
| `host/bench.py` | sends a boot image through the boot loader's UART menu |
| `host/factory-ifs.py` | makes the factory bench image |
| `host/ioc.py` | the RH850: update protocol, identity, car state, CAN frames with the market, front panel; logs all messages |
| `host/tuner.py` | one Si479xx tuner chip: start-up, tuning, signal, RDS, audio set-up |
| `host/air.py` | the stations that the tuners receive, from a file as for the VP4R |

`SUBARU_HOME` (default `~/.cache/subaru-gen3`) holds `cache` (build), `vm`,
`scratch` (logs) and `media` with, all from the package:
`mlo`, `ifs-dra74x-subaru.bin`, `factory.ifs` and `usb.img`, a FAT32 stick with
the package's files in `update/KaliSWDL/`.

## Run

    export VP4R_VM_HOME=$SUBARU_HOME/cache VP4R_VM_NAME=subaru
    ../vp4r/vp4r-vm build
    python3 host/factory-ifs.py ifs-dra74x-subaru.bin factory.ifs [VEHICLE]

    # 1. factory bench on a blank eMMC, 2. the stock update from USB
    ./subaru-vm run --uart-boot mlo &
    host/ioc.py $SUBARU_HOME/vm/main/ioc ioc.log ioc.json &
    host/bench.py $SUBARU_HOME/vm/main/console --send-ifs factory.ifs
    # ... "factory bench: done" on the console, stop, then again with
    ./subaru-vm run --uart-boot mlo --usb usb.img ...
    host/bench.py ... --send-ifs ifs-dra74x-subaru.bin

    # later: cold boot from the eMMC
    ./subaru-vm run --host-time --monitor &
    host/ioc.py $SUBARU_HOME/vm/main/ioc ioc.log ioc.json [MARKET] &
    for n in 0 1 2; do host/tuner.py --air ../vp4r/guest/air-eu.ini $SUBARU_HOME/vm/main/tuner$n tuner$n.log & done

Before step 2 the IOC has to be in its boot loader, as the car's own
`startUpdate.sh` leaves it: `{"mode": 1, "bolo": "00113415"}` in `ioc.json`.
Install without `--host-time`: the updater's drivers have limits of 1 ms.

Without it the guest's time follows its instructions, and QEMU runs the two
processors in turn, 2000 instructions each (`../vp4r/patches/0008`): with longer
turns the idle loop of QNX overflowed its stack and wrote over the kernel's heap.

With the first version of 0008 (10000 instructions) the complete installation from a
blank eMMC was repeated on a shared, busy host: five of six runs went through, each
with "Update completed successfully", three return values of 0, the RH850 application
downloaded and no kernel crash. The bench takes 206 to 243 s, the update 1107 to
1192 s. The disk of the last run was cold booted to the home page and the radio.
Later one cold start with that version ended in a kernel crash after the telephone
was paired: an entry of a kernel list had been given out again and held a file name.
With the present version a cold start, pairing and playback went through once, without
a crash, and later the update as well: 1461 s on a host busy with other virtual
machines, the same three return values, and the disk that it wrote started to the home
page.

With `--host-time` on a busy host (load 25 on 20 threads) a start stayed black for
more than ten minutes; the reason is not known.

The sixth run (the third in order) hung in the bench, before the update: the boot
loader waited for the end of the image. The fault was in `host/bench.py`, not in the
firmware or 0008: it left half a second after its last write, and QEMU drops what it
has not yet read from a socket that is closed while the UART is full. Leaving at
once gave the hang in two of two trials. The tool now stays until the loader
confirms the image; the three runs since then were good.

The picture and the touch panel are those of any QEMU display (`-display` after
`--`, or screendump and input-send-event on the QMP socket). Drawing is done by
the renderer of `../vp4r/docs/gpu-renderer.md`, on the CPU.

MARKET is what the instrument cluster says the car was built for: 2 United States
(default), 3 Canada, 4 Europe, 1 Japan ...; the list is in `ioc.py`.

For a bench image on a unit that already has a boot loader add `--uart-first`.

The VM has no network: `subaru-vm` gives QEMU `-nic none` and the sandbox a network
namespace of its own, so a WLAN or USB network model cannot reach the host by
accident. It has no capabilities and no user namespaces, its `/proc` is read-only
(as uid 0 of the host it could otherwise change the host's kernel settings), and it
gets only named variables of the caller's environment (`tests/sandbox.py`). A display after `--` therefore needs a UNIX socket
too, such as `-vnc unix:/vm/vnc`; a TCP port would not be reachable.

Tests, all without firmware: `tests/links.py` (a program at the other side of a tuner
or RH850 link that ends, does not read or closes only its ear neither stops nor hangs QEMU),
`tests/devices.py` (Bluetooth chip and telephone, touch panel, PMIC, video decoder, tuners),
`tests/host.py` (wrong lengths in the links' programs), `tests/sandbox.py`.

Keep the logs and `ioc.json` of the programs in `host/` out of `vm` and `scratch`: the
sandbox can write there, and could put a link in the place of a file.

## FM: what the market changes

The firmware is one for all markets. Until the cluster has named a market on the
CAN bus the tuner application does nothing. Measured on the tuners' SPI bus:

| | United States (2) | Europe (4) |
|---|---|---|
| FM scan | 87.7 to 107.9 MHz, 200 kHz steps | 87.5 to 108.0 MHz, 100 kHz steps |
| AM scan | from 530 kHz, 10 kHz steps | from 522 kHz, 9 kHz steps |
| Chip property 2400, `DemodDeemphasis` | 0 | 1 |
| Chip property 2600, probably `HdChannelFilter` | 1 | 0 |
| Radio page | HD Radio, Scan | AF, TA, Station List, Autostore |

### The same invented stations in both markets

`../vp4r/guest/air-eu.ini`: FM 87.5, 94.3, 98.4, 102.2 and 108.0 MHz, AM 999 and
1008 kHz. Used through the unit's own pages and front panel; frequencies from the
tuner's log, texts from the screen.

| | United States (2) | Europe (4) |
|---|---|---|
| FM seek stops at | 94.3 only | all five, 98.4 too; wraps at both ends |
| FM tuning knob | 200 kHz | not tried |
| AM seek | 530 to 1710 kHz, step 10: stops at neither station | 522 to 1629 kHz, step 9: stops at both |
| Direct Tune (keypad) | not on the radio page | yes; 98.4 works |
| ... digits it accepts | - | FM 87.5 to 108.0 in tenths; AM 522 to 1629 in steps of 9 |
| RDS name and text | shown | shown |
| RDS programme type 3 | "Sport" (the American list) | "Information" (the European list) |

With `air-us.ini` the US seek stops at 88.5, 94.7, 98.5 and 101.1: it is the
raster that hides 98.4 there, not the reception. The model gives a station only on its
own frequency. A real tuner can also hear one that is 100 kHz off, so a car may stop
beside it (not tested).

### Market 0 and the stored region

| Cluster | `/fs/data/dest` | Radio |
|---|---|---|
| 0 | missing | the page stays empty, no tuner gets a frequency (one boot) |
| 0 | `Europe` | as Europe: 87.5, 87.6, 87.7 ..., AF/TA, Direct Tune |
| 2 | `Europe` | as the United States; the file stays as it is |

The file was written by a bench image run from RAM (`uart-first`), not by the unit
itself. On the first US start after European use the page stayed empty at the
stored 87.5 and seek did nothing; from the next start on it was normal.
By its code, the "Set Destination" page in a service menu writes this file, so a
valid market from the cluster overrides what is chosen there. The page itself was
not reached in the emulator: the menu asks for permissions that come from data
which is not modelled.

Band and step are in `sys1/etc/tuner/tuner.json`, the chip's settings in
`dev-tuner-amfm_<vehicle>_settings.xml`. The names of the two properties come from
comparing the values: de-emphasis is the only FM setting that goes from 0 to 1, but
three go from 1 to 0. That 0 is 75 us and 1 is 50 us follows
from the regions that use them; no file says it.

## Sound

`--audio` writes what each McASP sends into `audio/mcaspN-RUN.wav` in the VM's log
folder. A file begins when the firmware starts the port: after a cold start there
is none until something plays.

Measured with a WAV file (40 s, 48 kHz, 16 bit, stereo) on a USB stick, played by
the unit's own media page: McASP1 sends 8 slots of 16 bit at 48 kHz, the left
channel in slot 0, the right one in slot 2, the others are zero. In two runs the
time from 0.1 to 4.0 s was the same as the file, sample by sample, and in one of them
a piece of 3 s near the end. In a third, on a busier host, the longest such piece had
0.99 s. In between the player runs up to 0.6 % faster than the port, one sample at a time, as if
to catch up, and then is exact again; nothing is missing. Most of that is ours: with
`--audio` the port's clock stands still when the guest or the host is late. In one run
with a counter it lost 3907 frames and the player made up 5055 (105 ms); the rest is
not explained.

The radio makes no sound here. The tuner model has no audio, and no port of the
SoC was seen to start while the radio plays, so the WAV files say nothing about it.
Volume, balance and equaliser are probably in the amplifier or the tuner's DSP;
neither is modelled: the WAV file is what the SoC sends, not what is heard.

## Bluetooth and a telephone

The services for Bluetooth, telephone and projection wait for the sound devices
and for the chip. With McASP, UART10 and the BCM4339 model they all start. The
firmware loads its patches (43559 bytes) into the chip and sets it up.

`-- -machine telephone=on` puts an invented telephone into the chip's virtual room
(`../vp4r/machine/bt_phone.c`). It is software only and reaches no radio. When the
unit's "Add Device" makes the car visible, the telephone calls after 5 s.

Seen on the unit's own pages (pairing in four runs, the call in one):

- "Please confirm below PIN matches on your device" with "Virtual Phone" and six
  digits, then "Connected"; the unit opens hands-free by itself.
- "Phone Ready", battery, signal and the operator "Virtual".
- 555-0100 typed on the keypad: "Calling", then the page of a running call with its
  time, Mute, Hold and Transfer. "End" hangs up: "Call Ended".

The telephone does what a person would do with it, on its own: it finds the car,
says yes, and each number that the car dials is answered after 7 s. A call has no
sound: the firmware asks for a speech channel (HCI 0428 and 043d) and the chip
model refuses, as unknown. There is no phone book, no messages, no incoming call
and no music from the telephone.

The telephone also asks for the car's Bluetooth services. In this firmware there is
no "Android Auto Wireless" (4de17a00-52cb-11e6-bdf4-0800200c9a66) among them; there
is a "WIRELESS_IAP". So this unit does not offer Android Auto without a cable in
the way that telephones look for.

## Android Auto by cable

`-- -device accessory-phone,bus=usb-bus.0,vendorid=0x18d1` adds the virtual
telephone of the Ford machine; `devConMgr` knows a fixed list of makers, hence
`vendorid`. The unit asks for the accessory protocol, names itself "Android",
"Android Auto", and sends the first packet of the projection, the version request
`00 03 00 06 00 01 00 01 00 03`. The virtual telephone does not answer it, so there is no
picture. It has no CarPlay side.

## Known from the firmware (F), measured in the VM (M), guessed (G)

| Fact | |
|---|---|
| MLO loads at 0x40300008, reads the boot device from byte 8 of the ROM's parameter block | F, M |
| Order in which the boot ROM tries devices | G |
| eMMC boot partitions of 4 MiB | G |
| PMIC TPS659038 at I2C1 0x58..0x5b; what its registers read after reset | F; G (zero, logged) |
| RH850 on McSPI2, J6 is master; IPC_REQ GPIO5_31, IPC_ACK GPIO5_0 | F, M |
| Link frames `A2 n`, `A1 00`, one ACK after every transfer | F, M |
| Polarity and length of the two pulses | G |
| A repeated header `A2 n` starts the message again (the driver does so after 1 ms without an ACK) | M; that the RH850 takes it so: G |
| KWP requests of installer and `changeIOC` | F, M |
| Block size of the RH850's download, and that a flashed application runs at once | G |
| PVR driver is DDK build 1.9@2291151, as in VP4R, plus active power management | F, M |
| Cluster's frame 282, byte 6 bits 7-4: market (BC7 cars); 390, byte 2 bits 6-3 (HR3) | F; first one M |
| How often the frame comes, and zero for its other signals | G |
| Same byte, bits 3-1: series of the car; audio waits for it | F |
| Vehicle BC7, series B; the values of the car state and when it is sent | G |
| Tuners on McSPI1: main CS0, phase diversity CS1, background CS3, with reset pins | F; main and background M |
| Tuner commands and lengths of the replies | F, M |
| Which bytes of the tuner's replies are frequency, signal, noise, "valid" and RDS | F, and M by their effect |
| AM reply byte 20 (`iqsnr`) equals the signal-to-noise ratio; with 0 the AM seek never stops | G |
| Part number, power-up state | G |
| Front panel: home, up, down, apps, radio, media, map, tuning knob | M; power, volume knob, eject F |
| Bluetooth address 02:00:00:00:00:01 | invented |
| EDMA interrupt 49 for McSPI1 | G, works |
| Touch panel: 1024 columns, 780 rows (640 with `/fs/data/flags/touch_h640`) | F |
| Bluetooth chip on UART10, reset GPIO 113, CTS GPIO 101 | F, M |
| Camera's video decoder TW9990 at I2C1 0x45, reset GPIO 157; register 1 says "no camera" | F, M |
| Its other registers after a reset (zero, logged), and silence while in reset | G |
| Chip's version, features and buffer sizes | G |
| Broadcom's commands for baud rate, clock, sleep, PCM, wide band speech: accepted, without effect | not from hardware |
| Link key and the six digits: random numbers, not computed | not from hardware |
| The telephone: its name, address, network, and that it always says yes | invented |

Not modelled: a camera and its picture, the video decoder's interrupt, a device at I2C5, 0x18 that is
not identified, Wi-Fi (BCM4339 on SDIO, by its firmware file), Bluetooth LE and
speech over Bluetooth, the satellite radio, the amplifier, the DSPs. The unit goes on
without them. The IPU2 runs the package's own program on both cores. The phase diversity tuner stays off:
`tuner.json` says so.
