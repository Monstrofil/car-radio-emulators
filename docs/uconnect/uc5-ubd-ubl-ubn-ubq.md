# Uconnect 5 — UBD / UBL / UBN / UBQ

Current-generation Uconnect with wireless Android Auto and CarPlay.

> **Partly verified.** The metadata of one update package (R1 High, T27.46, model years 2022-24) was read; the system images in it are encrypted. It confirms Harman, the platform name `fca_dv2` and **Android 8.1.0**. It does not name the SoC, the tuner or the WiFi/BT chip, and does not say which sales codes it serves. Everything else on this page is from early web research without a source; the FM tuner (NXP TEF66xx nearly everywhere in it) looks like a repeated guess.

## Common Hardware (all UC5 variants)

| Spec | Value |
|------|-------|
| Manufacturer | Harman (from the firmware: build fingerprint) |
| SoC | Not verified (was "Qualcomm SA8155P", no source) |
| Architecture | Not verified |
| OS | Android 8.1.0 with Harman's vehicle, tuner and cluster interfaces (from the firmware: `metadata`, `vendor_manifest.xml`) |
| Storage | 64GB UFS 2.1 (*unverified*) |
| RAM | 6GB LPDDR4X (*unverified*) |
| FM Tuner | Not verified (was "NXP TEF668x + HD Radio", no source) |
| Bluetooth | Qualcomm QCA6390 — BT 5.1, BLE, A2DP/HFP/AVRCP/PBAP/MAP, SBC/AAC/aptX/aptX HD (*unverified*) |
| WiFi | Qualcomm QCA6390 — 802.11ax (WiFi 6), dual-band (2.4+5 GHz), WiFi Direct (*unverified*) |
| Android Auto | **Wireless** |
| CarPlay | **Wireless** |
| Max paired devices | 10 |
| Simultaneous BT connections | 3 |

## Variants

### UBD — 8.4-inch, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | UBD |
| Display | 8.4-inch capacitive, **800x480** |
| Navigation | No |

#### Models
- Jeep Wrangler JL 2021+ (base)
- Jeep Gladiator JT 2021+ (base)
- RAM 1500 2024+ (base)
- Dodge Hornet 2023+

### UBL — 8.4-inch, With Navigation

| Spec | Value |
|------|-------|
| Sales Code | UBL |
| Display | 8.4-inch capacitive, **800x480** |
| Navigation | Yes |

#### Models
- Jeep Wrangler JL 2021+ (nav)
- Jeep Gladiator JT 2021+ (nav)
- Jeep Grand Cherokee WK2 2021 (nav, final year)
- RAM 1500 2024+ (mid)

### UBN — 10.1-inch, With Navigation

| Spec | Value |
|------|-------|
| Sales Code | UBN |
| Display | 10.1-inch capacitive, **1920x1200** |
| Navigation | Yes |

#### Models
- Jeep Grand Cherokee L 2021+
- Jeep Grand Cherokee 2022+
- Chrysler 300 2023+ (upgraded)
- Chrysler Pacifica 2022+
- Dodge Hornet 2023+ (R/T)
- Alfa Romeo Tonale 2023+

### UBQ — 12-inch, With Navigation

| Spec | Value |
|------|-------|
| Sales Code | UBQ |
| Display | 12.0-inch capacitive, **1920x1200** |
| Navigation | Yes |

#### Models
- Jeep Wagoneer 2022+
- Jeep Grand Wagoneer 2022+
- RAM 1500 2025+ (top trim)

## FM Region Fix

**Unverified.** Early research says "OTA or firmware flash, reliable"; no source or test supports it, and the tuner chip that was given as the reason is itself unverified.

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| UC5_2109 | US | 2021-09 | Initial Uconnect 5 |
| UC5_2303 | US | 2023-03 | Wireless AA improvements |
| UC5_2406 | US | 2024-06 | Stability and BT fixes |
| UC5_2406_EU | EU | 2024-06 | EU build, fixes FM |

These versions could not be traced to the sources given; versions known from bulletins and packages are in [Uconnect firmware](../firmware/stellantis-uconnect-firmware.md).

Source given: [moparonlineparts.com](https://www.moparonlineparts.com/), [uconnect.com](https://www.driveuconnect.com/)

## Retrofit Kits

infotainment.com sells UC5 retrofit kits for older vehicles:

| Kit | Vehicles | Replaces | Price |
|-----|----------|----------|-------|
| UBL 8.4" retrofit | Jeep Grand Cherokee 2014-2022 | UC3/UC4 8.4" | ~$1,500-2,000 |
| UBN 10.1" retrofit | Chrysler 300 2015-2023 | UC3/UC4 | ~$1,800-2,200 |
| UBL 8.4" retrofit | Jeep Wrangler JK 2014-2018 | UC3/UC4 | ~$2,599.95 |
| UC5 upgrade | RAM 1500 2019-2023 | UC4 | ~$1,500-2,000 |
