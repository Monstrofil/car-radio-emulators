# Mazda Connect

**Sources.** CMU v1: "firmware" means the kernel, boot loader, drivers and configuration of the North America package 74.00.324A (hardware type `cmu150`). "Emulator" means that this software ran unchanged in our emulator of the CMU, with a tuner unit that we wrote ourselves from the CMU's side of the protocol. No board was opened, no car and no real tuner unit was examined. CMU v2: nothing was examined.

## Variants

### CMU v1 (2014-2019)

| Spec | Value | Source |
|------|-------|--------|
| SoC | Freescale i.MX6 Quad | firmware: board code `mx6q_cmu` of the stock kernel. It also ships video firmware for the i.MX6 Dual, so other versions are possible |
| Architecture | Quad ARM Cortex-A9; clock not verified | follows from the SoC |
| GPU | Vivante GC2000 (3D), GC320 (2D), GC355 (vector) | part of the SoC; firmware: `galcore` driver |
| OS | Linux 3.0.35 | firmware: kernel version. "MontaVista" was not found |
| Storage | 1 GB raw NAND (system), 8 MB SPI NOR (boot), eMMC (resources, data; size not verified) | firmware: boot loader's NAND ID list, partition table and mount scripts |
| RAM | 1GB DDR3 (2GB also handled) | firmware: boot loader, `mem=950MB` on the kernel command line |
| Display | 7-inch, 800x480 | firmware: display mode set by the stock software in the emulator; 7-inch unverified |
| FM Tuner | Not in the CMU but in a separate tuner and amplifier unit (TAU) on the vehicle bus; chip not verified | firmware: the radio service exchanges requests with the TAU |
| Audio | Codec TI TLV320AIC310x for media and phone. Volume, tone and source selection are in the TAU, and FM audio never passes through the CMU | firmware: audio driver, commands to the TAU; playback confirmed in the emulator |
| Bluetooth | TI WiLink 7 (WL128x; the audio driver names WL1285Q) — A2DP, HFP, AVRCP | firmware: `TIInit_10.6.15.bts`, `snd-soc-wl1285q`; BT version and profiles not verified |
| WiFi | TI WiLink 7 (WL128x) | firmware: `wl12xx_sdio` driver with `wl128x-fw` files; bands and WiFi Direct not verified |
| Wired Android Auto | Yes, in this version | firmware: Android Auto service |
| Wireless AA | **No**, in this version | firmware: the Android Auto service accepts USB only and has no Wi-Fi part |
| Wired CarPlay | Yes, if the USB hub is the right type (see below) | firmware: CarPlay service, USB manager |
| Wireless CarPlay | Code is present, used only on some boards (see below) | firmware |

### CMU v2 (2019.5+)

> **Unverified.** Early web research without a source. The FM tuner (NXP TEF66xx nearly everywhere in it) looks like a repeated guess.

| Spec | Value |
|------|-------|
| SoC | TI DRA821 (Jacinto 7) (*unverified*) |
| Architecture | Dual ARM Cortex-A72 |
| OS | Linux (Yocto) |
| Storage | 32GB eMMC |
| RAM | 4GB LPDDR4 |
| Display | 8.8-inch, 1280x480 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | QCA6174A (BT 4.2) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6174A — 802.11ac, WiFi Direct, 5 GHz |
| Wireless AA | **Yes** |

## Phone Projection (CMU v1, version 74.00.324A)

All from the files of the package; no phone was connected.

- **Android Auto** works over USB only. The service refuses any other transport, and nothing in it refers to Wi-Fi. A CMU v1 with this version therefore has no wireless Android Auto, whatever its Wi-Fi chip could do.
- **CarPlay** depends on the USB hub in the car. The software knows three types of hub, which it calls "Desay MY14", "Desay MY15" and "Clarion MY15". It offers CarPlay only with the last one.
- **Wireless CarPlay**: the code is there. It is switched on only if test points on the CMU board mark a certain board type. Which cars have such a board is not known.
- CarPlay also needs an Apple authentication chip in the CMU. The firmware has a driver for it.

## Models Affected (unverified)

- Mazda3 2014-2018 (v1), 2019+ (v2)
- Mazda6 2014-2018 (v1), 2019+ (v2)
- Mazda CX-5 2016-2018 (v1), 2019+ (v2)
- Mazda CX-9 2016-2018 (v1), 2019+ (v2)
- Mazda MX-5 Miata 2016-2018 (v1), 2019+ (v2)

## FM Region Fix

### CMU v1

**No tested way to change the region is known.** This page used to say that the TAU has to be swapped. No source for that was found, and the firmware neither proves nor disproves it. What it does show is that two units have to agree.

**Confirmed (firmware, and a US and an EU unit in the emulator):**

- The CMU and the TAU never exchange a frequency. They exchange the number of a step in the band, counted from 1. Each has a table of its own that turns the number into a frequency.
- The CMU's table comes from its region setting: Europe, North America, "4A", China/Taiwan or Japan. The package for North America has North America as the default.

| Region setting of the CMU | FM as the CMU counts it | Also different |
|---|---|---|
| North America | 87.7-107.9 MHz, 200 kHz | HD Radio button, programme types with their RBDS names |
| Europe | 87.5-108.0 MHz, 100 kHz | buttons for traffic announcements and the station list, settings for alternative frequency and region lock, programme types with their RDS names |

- The CMU sends the TAU no region, band limits, step, de-emphasis or RDS/RBDS choice. Changing the CMU alone therefore does not tell the TAU anything.
- If the two do not match, the display is wrong. In the emulator, with a CMU set to Europe and a TAU that counts in US steps, the unit received a station on 94.3 MHz and showed 90.8 MHz.
- The settings service of the CMU refuses to change the region setting.

**Follows from this:** if a US TAU counts in 200 kHz steps, a changed CMU setting cannot make it receive the frequencies in between.

**Not known without a real TAU:**

- which step, band limits and de-emphasis a US or an EU TAU uses
- whether US and EU TAUs differ in hardware, or only in coding, or take the region from the car
- whether a TAU can be recoded
- whether a US TAU reads the programme types of RDS as RBDS

De-emphasis is entirely a matter of the TAU, as FM audio stays there.

### CMU v2

**Unverified:** "software-configurable via dealer tool". No source was found. On an owners' forum, someone with a Japanese CX-5 of 2024 [asks about changing the TAU](https://mazdas247.com/forum/goto/post?id=6823295) for the frequencies of their region; the thread has no confirmed result.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| MZD-FM-001 | High | CMU v1 US FM step: the region of the CMU and the step table of the TAU have to match; how a TAU gets its table is not known | None confirmed. An earlier version of this page named a TAU swap, without a source |
| MZD-WAA-001 | Critical | CMU v1 has no wireless AA (confirmed for version 74.00.324A) | Upgrade head unit or use external dongle (unverified) |

## Firmware

Sources: [Mazda updates](https://www.mazda.com/), [MZD-AIO-TI](https://mazdatweaks.com/), [miatafy.com](https://miatafy.com/)
