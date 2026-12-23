# Uconnect 3C — VP3 / VP4 (Harman) and VP4R (Panasonic)

Three 8.4-inch units with similar names and two different platforms. VP3 and VP4 are Harman's "CMC" board. VP4R is a later Panasonic unit with other hardware; earlier versions of this page called it "VPR4" and described it as the EU variant of the VP4, which the firmware contradicts.

**Sources.** "Firmware" below means driver names, driver command lines, configuration files and start scripts of VP4 software 18.45.01 (North America) and VP4R software QR40.1 (USA). No board was opened. *Not verified* means that nothing reliable was found; *unverified* marks a value from early web research without a source.

## VP3 (RA3) — 8.4-inch, No Navigation

No VP3 was examined. The VP4 package is built for both models: its package list has a VP3 navigation database next to the VP4 one, and its single-tuner configuration says it is used by the VP3 for North America. So the same CMC board family is likely, but the values below are only what the shared software shows.

| Spec | Value | Source |
|------|-------|--------|
| Sales Code | VP3 / RA3 | unverified |
| Manufacturer | Harman | shared CMC software |
| SoC | Probably TI OMAP3730, as in the VP4 | inferred, not verified on a VP3 |
| OS | QNX 6.5 | shared CMC software |
| Storage | Not verified | the shared `mmc.sh` handles 8 GB and 16 GB eMMC |
| RAM | Not verified | — |
| Display | 8.4-inch; resolution not verified | — |
| FM Tuner | One Silicon Labs Si476x | firmware: `single_tuner_*.conf` |
| Bluetooth / WiFi | Not verified | — |
| Android Auto | **None** (unverified) | — |
| CarPlay | **None** (unverified) | — |

### Models (unverified)
- Jeep Grand Cherokee WK2 2014-2021 (non-nav)
- Jeep Cherokee KL 2014-2018 (mid)
- Jeep Wrangler JK 2014-2018
- Dodge Charger 2015-2018
- Dodge Challenger 2015-2018
- Dodge Durango 2014-2018
- Chrysler 300 2015-2018
- RAM 1500 2014-2018

## VP4 (RA4) — 8.4-inch, With Navigation

| Spec | Value | Source |
|------|-------|--------|
| Sales Code | VP4 / RA4 | model VP4: firmware `version.txt`; RA4: unverified |
| Manufacturer | Harman (board "CMC") | firmware: `version.txt` |
| SoC | TI OMAP3730 | firmware: `graphics/omap3730`, OMAP35xx drivers |
| Architecture | ARM Cortex-A8; clock not verified | follows from the SoC |
| GPU | PowerVR SGX530 | firmware: `graphics.conf` |
| OS | QNX 6.5 | firmware: package list |
| Storage | eMMC of 8 or 16 GB class, plus raw NAND | firmware: `mmc.sh`, NAND file system driver `fs-etfs-omap3530_micron` |
| RAM | Not verified (the start code accepts 128, 256 and 512 MB) | firmware: start code |
| Display | 8.4-inch, **640x480** | firmware: `graphics.conf`; the package also serves a 6.5-inch VP4 |
| FM Tuner | Silicon Labs Si4761 (main) and Si4769 (second) | firmware: `dev-tuner`, tuner configuration for Si476x |
| HD Radio / DAB | Separate receiver, depends on the variant | firmware: `gpio.conf` |
| Bluetooth | Marvell 88W8688 — HFP, A2DP, AVRCP, MAP, SPP, PAN, DUN | firmware: `gpio.conf`, Bluetooth services; BT version and codecs not verified |
| WiFi | Marvell 88W8688; the stock hotspot uses 2.4 GHz only | firmware: `devnp-mv8688uap`, `WifiSvc`; WiFi Direct not verified |
| Cellular | Sierra Wireless AR5550, only in some variants | firmware: modem update package |
| Android Auto | **None** (unverified) | — |
| CarPlay | **None** (unverified) | — |

### Models (unverified)
- Jeep Grand Cherokee WK2 2014-2021 (nav)
- Jeep Cherokee KL 2014-2018 (nav)
- Dodge Charger 2015-2018 (nav)
- Dodge Challenger 2015-2018 (nav)
- Chrysler 300 2015-2018 (nav)
- RAM 1500 2014-2018 (nav)
- Dodge Durango 2014-2018 (nav)

## VP4R — 8.4-inch, Panasonic, With Navigation

Not a variant of the VP4: another manufacturer, SoC, QNX version and display. It is not an EU unit either. Update packages exist for the USA, Canada and Europe (see [VP4R firmware](../firmware/uconnect-vp4r-firmware.md)); the one examined is the USA build. The model years (2017-2022), the screen size and the navigation would fit the "Uconnect 4C NAV With 8.4 Display", sales codes UAQ, UCQ, UAV and UCV ([NHTSA MC-10198456](https://static.nhtsa.gov/odi/tsbs/2021/MC-10198456-9999.pdf)), of the [UC4 generation](uc4-uag-uas-uaq.md). This is a guess: no source linking the VP4R to that name or to a sales code was found.

| Spec | Value | Source |
|------|-------|--------|
| Sales Code | Not verified ("VPR4" has no source) | — |
| Manufacturer | Panasonic | [archive.org](https://archive.org/details/uconnect-vp4r-firmware-index) |
| SoC | TI DRA74x (Jacinto 6) | firmware: `startup-dra74x-vp4-4s`, `graphics/jacinto6` |
| Architecture | Dual ARM Cortex-A15; clock not verified | firmware: boot message, SMP kernel |
| GPU | PowerVR SGX544 | part of the SoC; stock PowerVR driver |
| Companion controller | Renesas RH850 | firmware: update package segments |
| OS | QNX 6.6 | firmware: boot message |
| Storage | 32 GB eMMC plus 8 MB NOR | flash images |
| RAM | 2 GB (value used by the emulator, not checked on a board) | — |
| Display | 8.4-inch, **1024x768** | firmware: `graphics.conf`, touch configuration |
| FM Tuner | Not verified | — |
| Bluetooth | Qualcomm ROME family (QCA6174 class) | firmware: `devc-seromap_hci-qcabt` and its chip table; exact part not verified |
| WiFi | Qualcomm, same class | firmware: `devnp-qcwlan-j6`; bands and WiFi Direct on the real unit not verified |
| Android Auto | Not verified | — |
| CarPlay | Not verified | — |

### Models (unverified)

Archive.org gives "2017-2022 Chrysler, Dodge, Jeep, Ram". The list that this page used to give for a "VPR4" EU variant of the VP4 has no source, and it is not known which radio those cars have:

- Jeep Grand Cherokee WK2 2014-2021 (EU/ROW nav)
- Jeep Renegade 2015-2018 (EU nav)
- Fiat Freemont 2014-2016 (EU)
- Fiat 500X 2016-2018 (EU)
- Alfa Romeo Giulia 2017-2018 (early EU)
- Dodge Journey 2014-2018 (EU/MX markets)

## FM Region Issue

### VP3 / VP4

What the firmware shows (18.45.01, North America package): the tuner configuration has band tables for several areas, among them ECE (87.5–108.0 MHz, 100 kHz and 50 kHz steps) and US (87.7–107.9 MHz, 200 kHz). The start script says that the tuner service uses the destination code of the car. **What the radio really does after a region change is being measured**; until then nothing here says that a change works or fails.

AlfaOBD region change, as reported by users:
- Path: BodyComputer (BCM) → ECUConfig 3 → Country of Destination → Germany (path unverified)
- Effect: EU frequencies can be tuned and station names appear, but FM is **silent**; setting the country back to USA restores the sound
- Source: search extract of the [RamForum AlfaOBD thread](https://www.ramforum.com/threads/alfaobd.123982/page-705). The page could not be opened to check it, and the radio model is not clear, so this is not evidence about the VP4 in particular.
- On the [Dodge Journey forum](https://dodgejourneyforum.com/topic/7999-radio-frequency-from-us-eu) a region change by a dealer did not change the frequencies; nobody there reports silent FM.

"Flash full EU firmware" as a remedy is unverified.

### VP4R

The boot configuration holds an area code, and there are separate USA, Canada and Europe packages. How the area code affects FM is not verified. The former statement that this unit "is the only UC3-era unit with correct EU FM" had no source and is withdrawn.

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| 18.45.01 | North America | 2019-09 (build date) | VP4, marked MY17; examined. Source: `version.txt` |

An earlier version of this table listed 14.05.03, 17.43.01, 22.06.01, 28.03.02, 40.01.01 and "40.01.01_EU" for VP3/VP4. None has a source. 28.3 and 40.1 are version numbers of the VP4R (MR28.3, QR40.1), so at least those two were probably mixed up.

## Upgrade Path (unverified)

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| VP3 | UAS/UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5) |
| VP4 | UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5), better nav |
| VP4R | UBL (UC5) | Not verified |
