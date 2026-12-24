# The European build

What runs is **Europe 39.2.0**, from the published eMMC image of a real unit from
which its owner had removed the private data
(`uconnect-vp4r-emmc-europe-qr39.2-sanitized` at archive.org). That is how the
American image was made too: read from a unit. The update package of
**39.5.0 is not installed**, see below.

```sh
./vp4r-vm run --dump EUROPE-ASO-8.4-QR-39.2.0 --board-info 0x02000303 --air guest/air-eu.ini
```

The first start installs the built-in apps and shows a message for each, for about
ten minutes.

## Preparing the image

The donor had wiped `/fota` and `/secure_storage`, and the image had no file
systems on them. The stock tools of the firmware made them again, in the VM in
flashloader mode (`--boot-mode 1 --shell`): `/proc/boot/mkqnx6fs -q` on the
partitions 11 to 17, for 15 (`/secure_storage`) with `-b4096 -g1 -i9600`.
`ss_update_manager` then finished an update that the unit had left open
("Roll-back Success") and asked for the reset into the application. This state
is the base image.

## Per-unit data

A radio has data of its own. Nothing was copied from the American unit.

| data | here |
|---|---|
| secure storage and its keys | new, made by the services with the VM's own `secure.key` |
| die id, MAC address, serial number | none: they read as zero or empty |
| NOR flash | none |
| calibration (`vs_calibration.cfg`) | the factory file of the build: country 7 |
| board strap | area code 3, display 3: chosen, the unit's own is not known |
| navigation map and voice data | empty; the navigation has no map |
| radio presets, station list, phones | factory state |

## The update package 39.5.0

`ss_download_controller` accepts it from a virtual USB stick ("new firmware
market :: EUROPE") and "Update now" restarts into flashloader mode. There it ends
with `m_Decrypter_Compression is NULL` and `Image Extraction Failed`, after the
secure world's service 0x402 failed. The package is encrypted, and its key can only
be unwrapped with a key inside the real chip (inferred from that order of events;
the exception's text is empty). This is where the VM ends: that key is not
extracted, and the check is not bypassed.

Against the American package 40.1.0: a segment `saturn` (DAB) instead of
`cellmodem` and `sdars`, and `natp` (speech and navigation programs) with 1.45 GB
instead of 438 MB. Both have `bm_app`, `bm_flash`, `bm_boot`, `header`, `app`,
`flash`, `hmi`, `nor`, `j6installer` and `audio_dsp`. The two eMMC images have the same
partition table.

| version | Europe 39.2.0 | USA 40.1.0 |
|---|---|---|
| head unit | 20.40.27 | 22.34.11 |
| RH850 | 20.36.02 | 22.16.01 |
| Dirana3 | 06.00.05 | 06.00.05 |

How the radio differs: [tuner.md](tuner.md).
