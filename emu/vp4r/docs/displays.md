# Other screens and their touch drivers

The built-in 8.4 inch screen is only one of the screens that the firmware can
drive. `--display NAME` connects another one:

```sh
./vp4r-vm run --display external-10
./vp4r-vm run --shell --display mobis
```

| NAME | picture | touch | graphics file of the firmware | start |
|---|---|---|---|---|
| `built-in` (default) | 1024x768 | Atmel maXTouch on I2C ([touch-controller.md](touch-controller.md)) | `lg/graphics_5s.conf` | normal |
| `external-10` | 1024x768 | USB, `devi-hid` | `lilliput/graphics_sbx_1s.conf` | normal |
| `external-12` | 1280x800, mounted turned | USB, `devi-hid` | `lilliput/graphics_sbx_1s_1280x800.conf` | normal |
| `mobis` | 1024x768 | behind the video link, `dcsd-vp4` version 1 | `mobis/graphics_sbx_mobis_pp0.conf` | only with `--shell` |
| `melco` | 800x1280 | behind the video link, `dcsd-vp4` version 2 | `melco/graphics_sbx_melco_pp0.conf` | only with `--shell` |

`tap`, `--vnc`, `--sdl` and screenshots use the size of the chosen picture; `tap`
takes the pixels of that picture. A snapshot for `--resume` belongs to the screen
it was taken with: another `--display` makes a new one.

All facts are from USA QR40.1, from its start script, the decompiled programs and
the running guest (2026-12-24). None was compared with a physical radio.

Seen on the running guest: the disclaimer and the menu on all of them, and each touch
opened what it was meant for:

| | touched |
|---|---|
| `external-10` | Accept, Controls, Media, Apps, Wi-Fi Hotspot |
| `external-12` | Accept, Media, Climate, Controls |
| `mobis` | Accept, Settings, Controls, Media |
| `melco` | Accept, Phone, Climate |

The front panel ([front-panel.md](front-panel.md)) goes with every screen.

## How the firmware chooses

`Init_BoardVariant` takes four numbers out of the strap word that the IPL leaves
in the startup header (`-machine vp4r,board-info=`): model year, build status, area
and display type. The start script takes the external path for display types 0 and
2, and there looks at

1. `DISPLAY_SIZE`, the level of GPIO2 pin 27, which `Init_BoardVariant` reads only
   for types 0 and 2: high is the 12 inch screen (used with build status 0);
2. marker files in `/etc/system/config`: `12INCHDISP`, `MOBISDISP`, `MELCODISP`.
   Without one it is the 10 inch screen;
3. the build status, for which there are different files: 0 uses the video port
   LCD1 for the 10 and 12 inch screens; 3 uses LCD3 and has a file for each screen.

`--display` sets the word, the pin and the devices together. `--board-info` still
wins over the word.

### The markers cannot come from this firmware

No program or script in the two dumps (USA QR40.1, Europe 39.2.0) creates one of the
markers: a search of both eMMC images and the American NOR image finds only the places that read
them. `/etc/system/config` is in an image that is mounted read only. So a unit needs
another image, or something that the dumps do not have. How a car with such a screen
gets the marker stays open. Compressed images were searched only as far as they
were unpacked, so "no program" holds for those.

Because of that `mobis` and `melco` are **diagnostic starts**: they need `--shell`,
whose boot image already has one changed comment. The same place then makes a link in
QNX's path manager (`ln -sP /dev/null /etc/system/config/MOBISDISP`), before the
script looks for it. It is not a file, nothing is written to the flash, and it is gone
at the next start. Everything after that is the stock software. `run` refuses these
two without `--shell`.

## External screens: USB touch

The script starts `io-hid` and `devi-hid ... touch abs`, and `screen` loads the
mtouch driver `devi`. `devi-hid` wants a digitizer (usage page 0x0D, usage 4) with a tip
switch and X and Y; QEMU's `usb-tablet` is a mouse and does not fit. The model is
`usb-touchscreen` (`machine/usb_touch.c`), with one finger, on the second USB
controller. It is a plain QEMU device: `max-x` and `max-y` are what the panel reports
at the right and the lower edge.

### Calibration

The script also names a calibration file and starts `calib-touch`. That program is
in none of the images ("Failed to create the process" on the console), and what
remains is this:

- **10 inch.** `devi-hid` reads `-R1024,768` but never uses the two numbers. It
  looks in the calibration file for a line for its default, 640x480, and the file has
  only one for 1024x768. So it scales without a calibration, `raw * 639 / 1023` across
  and `raw * 479 / 1023` down, whatever range the panel states. A panel that reports
  0 to 1639 across and 0 to 1640 down gives 1024x768 that way, and this is what the VM's panel does.
  Checked in the running guest: with other raw values the taps landed
  where this formula says.
- The file in the firmware was made for a panel with other raw values, about 109 to 2430
  across and 112 to 1859 down. With the programs in these dumps such a panel would be
  wrong; that `calib-touch` would hand the numbers to `devi-hid`, which has a
  command for it, is inferred.
- **12 inch.** `-c` turns the scaling off, the named file does not exist, and the
  `devi` driver is told 4095x4095. A panel with 0 to 4095 on both axes is right.

### The 12 inch picture

The screen is driven as 1280x800 with `rotation = 270`: the panel is mounted
upright, turned by a quarter. The VM shows what goes over the cable, so the picture lies on its side;
taps are in that picture's pixels as well. The HMI of this firmware still draws its
1024x768 pages, at the bottom of an 800x1280 area: the top stays black and 224 pixels at
the right are cut off, among them Settings and Controls. That is the stock software's doing,
and the same on the upright `melco` screen.

## Screens behind the video link

I2C5 (`/dev/pasi2c4`), the bus of the built-in touch controller, has instead of it:

| address | chip | model |
|---|---|---|
| 0x0C (0x0D for build status 1 and 2) | TI DS90UH925Q serializer | `machine/fpdlink.c`, from the data sheet SNLS336J |
| 0x2C, through the link | TI DS90UH926Q deserializer | the same, SNLS337M |
| 0x70, through the link | touch controller of the screen | `machine/dcsd_touch.c`, from what the stock drivers do |

The interrupt goes from the touch controller through both chips to GPIO3 pin 9.
A transfer to an address behind the link reaches it only if the serializer lets it
pass (register 0x03 bit 3 with an alias, or 0x17 bit 7), and the interrupt only if
0xC6 enables it; reading 0xC7 releases the line. Not modelled: HDCP (its keys read as
zero), an unplugged cable, the screen's power and backlight.

What the driver `libmtouch-dcsd-vp4` does:

1. serializer: 0x03 = 0xDA, 0x17 = 0xDE, 0xC6 = 0x21, 0x04 = 0x82, then reads 0xC7;
2. writes 5 to 0x70 and reads the version message, again every 50 ms until its
   checksum is right;
3. after each interrupt: reads 0xC7, writes 1 to 0x70 and reads a touch.

| message | bytes |
|---|---|
| 5, version | error, software version (3), kind of touch message, touches in a message, 2 unused, CRC |
| 1, touch, version 1 (Mobis) | sequence, error, unused, x9..6 in bits 7..4 and "down" in bit 0, y9..8 in bits 7..6 and x5..0, y7..0, CRC |
| 1, touch, version 2 (Melco) | the same with x10..5 in bits 7..2, y10..8 in bits 7..5 and x4..0 |

The CRC is CRC-16 with polynomial 0x1021 and start value 0xFFFF, high byte first.
`libwfdcfg-Mobis` also reads the version message, before the picture is switched on, to know
whether a screen is there. The meaning of the bytes marked unused and the
version numbers a real screen sends are not known; the model says 1.0.0. The driver
also knows two messages with two touches; the model has one finger.
