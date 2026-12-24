# Uconnect 3C — VP3 / VP4 (Harman) and VP4R (Panasonic)

Three 8.4-inch units with similar names and two different platforms. VP3 and VP4 are Harman's "CMC" board. VP4R is a later Panasonic unit with other hardware; earlier versions of this page called it "VPR4" and described it as the EU variant of the VP4, which the firmware contradicts.

**Sources.** "Firmware" below means driver names, driver command lines, configuration files and start scripts of VP4 software 18.45.01 (North America) and VP4R software QR40.1 (USA; for the FM section also QR39.2, Europe). No board was opened. *Not verified* means that nothing reliable was found; *unverified* marks a value from early web research without a source.

> A VP4 firmware (18.45.01 NA) runs in QEMU: [src/uconnect-vp4](../../src/uconnect-vp4/README.md). It is built for a
> TI OMAP3730 board with a 640x480 screen and a Marvell 88W8688, which differs from the tables below.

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

Not a variant of the VP4: another manufacturer, SoC, QNX version and display. It is not an EU unit either. Update packages exist for the USA, Canada and Europe (see [VP4R firmware](../firmware/uconnect-vp4r-firmware.md)); the hardware values below are from the USA build. The model years (2017-2022), the screen size and the navigation would fit the "Uconnect 4C NAV With 8.4 Display", sales codes UAQ, UCQ, UAV and UCV ([NHTSA MC-10198456](https://static.nhtsa.gov/odi/tsbs/2021/MC-10198456-9999.pdf)), of the [UC4 generation](uc4-uag-uas-uaq.md). This is a guess: no source linking the VP4R to that name or to a sales code was found.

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
| FM Tuner | NXP SAF775x ("Dirana3"), two tuners and the audio DSP in one chip | firmware: `rs_radio`, `as_audio_service`; exact type not verified |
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

This section is about the VP4 with firmware 18.45.01 (North America package). The VP3 was not examined.

**How this was measured:** the unmodified firmware ran in an emulator, with emulated tuner chips and invented stations. It was started once as a US unit and once as a European unit; only the unit's identity data and the tuner chips fitted were different. **Nobody has tested any of this on a car or on a real radio.**

#### Two values choose the region

- The **market** is part of the unit's product id, which is written at the factory (`NA` for North America, `EU` for Europe).
- The **destination code** comes from the car (Country of Destination). 2 is the USA, 7 is Germany.

The radio's tuner software needs both, and they have to agree. Measured in the emulator:

| Market of the unit | Destination of the car | Result |
|---|---|---|
| North America | USA | US radio |
| Europe | Germany | European radio |
| North America | Germany | The tuner software does not start; FM and AM do not work |
| Europe | USA | European radio, but "Invalid Destination Code" on the screen in place of the station's name |

So **changing only the car's destination code does not turn a US unit into a European one**. It turns the tuner off.

#### US unit and European unit

| | US unit | European unit |
|---|---|---|
| FM band | 87.7–107.9 MHz | 87.5–108.0 MHz |
| FM seek step | 200 kHz | 100 kHz |
| FM direct entry | odd tenths only | every tenth, and 50 kHz steps |
| 98.4 MHz | cannot be tuned | tunes, station name shown |
| De-emphasis | 75 µs | 50 µs |
| AM | 530–1710 kHz, step 10 | 531–1611 kHz, step 9 |
| Programme type names | US table (RBDS) | European table (RDS) |
| Second antenna (phase diversity) | not used | used |
| HD Radio and SiriusXM buttons | yes | no |

#### A US unit with European stations

With invented stations on 87.5, 94.3, 98.4, 102.2 and 108.0 MHz:

- Seek found only 94.3. Stations on even tenths are stepped over and cannot be typed in; 87.5 and 108.0 are outside the band.
- Station name and radio text were right. The programme type was named from the wrong table: "Information" appeared as "Sports".
- The sound is duller, because of the 75 µs de-emphasis. At the emulated sound output, for a station with the European 50 µs: −0.5 dB at 1 kHz, −2.8 dB at 5 kHz, −3.35 dB at 10 kHz and −3.5 dB at 15 kHz. A European unit gives 0 dB at all of these.

#### What is fixed and what follows the configuration

The North America firmware holds the complete European tables too. With a European product id **and** a European destination it ran as a European radio, also with the US set of tuner chips. The step, band, de-emphasis and station tables belong together; there is no setting for "US radio with European steps", and no menu for the region.

This is a finding about the software in an emulator, **not a method for a car**. Not covered by the test: the tuner circuit and HD Radio path of a real US unit, the antenna, the real chips, and how the rest of the car reacts.

> **Warning.** The product id is the unit's factory identity. The destination code is part of the car's own configuration, and what else depends on it was not examined. Changing vehicle or immobiliser configuration can stop the car from starting, change safety functions, end the warranty or approval, and be illegal in some countries. This page describes no way to do it and does not recommend it.

#### User reports

AlfaOBD region change, as reported by users:
- Path: BodyComputer (BCM) → ECUConfig 3 → Country of Destination → Germany (path unverified)
- Effect: EU frequencies can be tuned and station names appear, but FM is **silent**; setting the country back to USA restores the sound
- Source: search extract of the [RamForum AlfaOBD thread](https://www.ramforum.com/threads/alfaobd.123982/page-705). The page could not be opened to check it, and the radio model is not clear, so this is not evidence about the VP4 in particular. It is also not what the emulator shows for a US VP4, where the tuner does not start at all and no EU frequency can be tuned; the report may be about another radio.
- On the [Dodge Journey forum](https://dodgejourneyforum.com/topic/7999-radio-frequency-from-us-eu) a region change by a dealer did not change the frequencies; nobody there reports silent FM.

"Flash full EU firmware" as a remedy is unverified.

### VP4R

This section is about the VP4R with the USA build QR40.1 and the Europe build QR39.2. The Canada build was not examined.

**How this was measured:** the unmodified firmware of both builds ran in an emulator, with an emulated tuner chip and invented stations. Each build ran with the USA and with Germany as the country of the car. **Nobody has tested any of this on a car or on a real radio.**

#### One value chooses the region

The VP4R has no factory market code that has to agree, as the VP4 has. It takes the **country code of the car** (2 is the USA, 7 is Germany; the meaning of 7 is taken from the VP4's table), stores it, and uses it from its next start. Both builds hold the same tables for all markets. So here, unlike on the VP4, the country code alone gives the European band and steps, also with the USA build:

| | USA build, USA | USA build, Germany | Europe build, Germany | Europe build, USA |
|---|---|---|---|---|
| FM band | 87.75–107.9 MHz | 87.5–108.0 MHz | 87.5–108.0 MHz | 87.75–107.9 MHz |
| FM manual step | 200 kHz | 100 kHz | 50 kHz | 50 kHz on the screen, 100 kHz at the tuner |
| 98.4 MHz | cannot be tuned | received, station name shown | received, station name shown | received, station name shown |
| AM | 530–1710 kHz, step 10 | 531–1611 kHz, step 9 | 531–1611 kHz, step 9 | 530–1710 kHz, step 10 |
| De-emphasis (inferred, see below) | 75 µs | 50 µs | 50 µs | 75 µs |
| Programme type names | US table (RBDS) | European table (RDS) | European table (RDS) | US table (RBDS) |
| Sources offered | AM, FM, SiriusXM, HD Radio | FM, AM | FM, AM, DAB | AM, FM, SiriusXM, HD Radio |

The **de-emphasis** was not heard or measured: the emulator has no sound. The software writes one setting of the tuner chip differently for North America, South America and Korea/Taiwan than for Europe, Japan, China and the rest, which fits the split between 75 and 50 µs. That setting follows the country code, not the build. That it is the de-emphasis is a conclusion from this pattern.

#### What stays American in the USA build

These are switched in read-only files of the firmware and do not follow the country code:

- no 50 kHz steps
- traffic announcements and TMC messages, the programme type alarm and RadioText Plus are off
- service following and phase diversity (second antenna) are off
- no stereo sign on the screen

#### What does not work in the USA build with Germany as the country

- **The station list** does not refresh: "Refresh" had not ended after 90 seconds, while the Europe build makes its list by itself. Seek follows the stored list, so stations stored elsewhere make it stop on empty channels.
- **DAB** does not work. The DAB button does not come from the country code but from the car's equipment data; when that data claims DAB, the button appears and does nothing. The software is told that there is no DAB receiver, and a US unit probably has none.
- **The language of the screen** can change. The radio normally takes the language from the car, which the emulator does not send. Another country selects another list of languages, and a language stored before can then come up as a different one. In the emulator this happened once, and deleting the stored screen settings ended it. What a real car does was not tested.

The country was sent together with equipment data chosen for the test. For the USA build with Germany as the country, two variants of that data were compared, and only the DAB button differed. Band, steps and the other rows were not compared for every variant.

Not covered by the test: the antenna and tuner circuit of a real unit, the sound, HD Radio and SiriusXM reception, the maps, and how the rest of the car reacts to another country code.

This is a finding about the software in an emulator, **not a method for a car**.

> **Warning.** The country code is part of the car's own configuration, and what else depends on it was not examined. Changing vehicle or immobiliser configuration can stop the car from starting, change safety functions, end the warranty or approval, and be illegal in some countries. This page describes no way to do it and does not recommend it.

The former statement that this unit "is the only UC3-era unit with correct EU FM" had no source and is withdrawn.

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
