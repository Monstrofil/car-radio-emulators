# Mazda Connect

**Sources.** CMU v1: "firmware" means the kernel, boot loader, drivers and configuration of the North America package 74.00.324A (hardware type `cmu150`). No board was opened. CMU v2: nothing was examined.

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
| FM Tuner | Not in the CMU but in a separate unit (TAU); chip not verified | firmware: the radio service exchanges requests with the TAU |
| Bluetooth | TI WiLink 7 (WL128x; the audio driver names WL1285Q) — A2DP, HFP, AVRCP | firmware: `TIInit_10.6.15.bts`, `snd-soc-wl1285q`; BT version and profiles not verified |
| WiFi | TI WiLink 7 (WL128x) | firmware: `wl12xx_sdio` driver with `wl128x-fw` files; bands and WiFi Direct not verified |
| Wireless AA | **No** (unverified) | — |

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

## Models Affected (unverified)

- Mazda3 2014-2018 (v1), 2019+ (v2)
- Mazda6 2014-2018 (v1), 2019+ (v2)
- Mazda CX-5 2016-2018 (v1), 2019+ (v2)
- Mazda CX-9 2016-2018 (v1), 2019+ (v2)
- Mazda MX-5 Miata 2016-2018 (v1), 2019+ (v2)

## FM Region Fix

### CMU v1

**Unverified: hardware + software fix required.**

The firmware confirms that the tuner is outside the CMU, in the tuner and amplifier unit (TAU), and that the radio service asks the car for its destination. That the US and EU TAU differ, and everything below, comes from early research without a source; no report of a completed swap was found.

- MZD-AIO-TI can change software region settings, which would not change the tuner hardware
- Full fix requires swapping the TAU board to EU part number
- De-emphasis and RDS also require the EU TAU

### CMU v2

**Unverified:** "software-configurable via dealer tool". No source was found. On an owners' forum, someone with a Japanese CX-5 of 2024 [asks about changing the TAU](https://mazdas247.com/forum/goto/post?id=6823295) for the frequencies of their region; the thread has no confirmed result.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| MZD-FM-001 | High | CMU v1 US FM step, said to require a TAU hardware swap (unverified) | Physical TAU swap + MZD-AIO software (unverified) |
| MZD-WAA-001 | Critical | CMU v1 has no wireless AA (WiFi Direct not verified) | Upgrade head unit or use external dongle |

## Firmware

Sources: [Mazda updates](https://www.mazda.com/), [MZD-AIO-TI](https://mazdatweaks.com/), [miatafy.com](https://miatafy.com/)
