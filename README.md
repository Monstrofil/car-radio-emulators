# Car radio emulators

Machines for QEMU 10.0.16 that run the unmodified firmware of car head units, and
[reference pages](docs/README.md) on such radios: which hardware they have, how they
count FM stations in the US and in Europe, and whether they know wireless Android Auto.

| Radio | Folder | Hardware, system | How far the stock firmware gets | What you need |
|---|---|---|---|---|
| Uconnect VP4R (Panasonic) | [emu/vp4r](emu/vp4r/README.md) | TI DRA74x, QNX 6.6 | the menus, with touch, the buttons and knobs under the screen, tuner, Bluetooth phone, an external screen, sound as files, H.264 video; Android Auto by cable up to the check of the phone's certificate | a dump of the eMMC |
| Subaru Starlink Gen 3.0 "High" | [emu/subaru-gen3](emu/subaru-gen3/README.md) | the same machine | installed by its own updater; the menus, with radio and Bluetooth phone | the update package |
| Ford SYNC 3 | [src/ford](src/ford/README.md) | TI OMAP5432, QNX 6.5 | the home screen, with touch, phones and sound as files | the update package |
| Mazda Connect CMU, first generation | [src/mazda](src/mazda/README.md) | NXP i.MX6 Quad, Linux 3.0 | the menus, with touch, FM as a US or European unit, music from USB | the update package |
| Uconnect VP4 (Harman) | [src/uconnect-vp4](src/uconnect-vp4/README.md) | TI OMAP3730, QNX 6.5 | the menus, with touch, tuner and sound | the update package and QNX tools |
| BMW NBT EVO | [src/nbtevo](src/nbtevo/README.md) | TI OMAP5432, QNX 6.5 | the loader, the system and the application up to its state `Normal`; no picture yet | the update packages |

What holds for all of them:

- **No firmware is in this repository**, and nothing that comes from a real unit: no
  dumps, keys, serial numbers or pictures.
- The firmware is not changed. What a radio expects around it is modelled in QEMU or
  by small programs beside it: vehicle controller, tuner, phones, stations. Values
  that nobody has measured on a real unit are invented, and each README lists them.
- On the VP4R, Subaru and Ford the firmware's own shaders are translated and drawn with
  Vulkan, by default on the processor.
- On the VP4R, Subaru, Ford and Mazda the radio's time follows what its processors have
  done, not the clock of your computer. A slow computer makes the radio slower, but its
  programs do not run into their time limits. On a busy server the first menu took 5 to
  10 minutes.
- QEMU runs in a sandbox, without network unless you ask for it, because the firmware
  is software that nobody here has checked.
- You need Linux on x86-64. Each folder has its own build script, which downloads
  QEMU's source; how to build and start is in its README, as is what does not work yet.

These are findings about software in an emulator, not instructions for a car.

## Licence

GNU General Public License, version 2 or (at your option) any later version
(`GPL-2.0-or-later`). Text: [LICENSE](LICENSE).
