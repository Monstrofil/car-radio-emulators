# Uconnect 4 / 4C — UAG / UAS / UAQ

The first Uconnect generation with Android Auto and CarPlay (wired only). Two manufacturers: Harman (UAG, UAQ) and Panasonic (UAS), both unverified.

> **Unverified page.** UAG, UAS and UAQ come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess. The UAQ entry is doubtful: FCA calls UAQ "Uconnect 4C NAV With 8.4 Display" ([NHTSA MC-10198456](https://static.nhtsa.gov/odi/tsbs/2021/MC-10198456-9999.pdf)), and the Panasonic [VP4R](vp3-vp4-vpr4-harman.md#vp4r--84-inch-panasonic-with-navigation), an 8.4-inch navigation unit of 2017-2022, may be that radio (not confirmed). Its firmware shows a TI DRA74x and 1024x768, not an i.MX6 and 800x480.

## UAG — 7-inch, Harman, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | UAG |
| Manufacturer | Harman |
| SoC | NXP i.MX6 Solo (*unverified*) |
| Architecture | ARM Cortex-A9 @ 1GHz |
| OS | QNX 6.6 (Harman) |
| Storage | 8GB eMMC |
| RAM | 1GB DDR3 |
| Display | 7.0-inch capacitive, **800x480** |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | Broadcom BCM43438 — BT 4.2, BLE, A2DP/HFP/AVRCP/PBAP, SBC/AAC |
| WiFi | Broadcom BCM43438 — 802.11n, 2.4 GHz only, no WiFi Direct (*unverified*) |
| Android Auto | **Wired only** |
| CarPlay | **Wired only** |

### Models
- Jeep Wrangler JL 2018-2023 (base)
- Jeep Gladiator JT 2020-2023 (base)
- RAM 1500 2019-2023 (base)
- RAM 2500/3500 2019-2023 (base)
- Dodge Durango 2019-2023 (base)

## UAS — 8.4-inch, Panasonic, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | UAS |
| Manufacturer | Panasonic |
| SoC | Renesas SH-4A (SH7269) (*unverified*) |
| Architecture | SH-4A @ 400MHz |
| OS | QNX (Panasonic) |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | Alps UGXZC — BT 4.1, BLE, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Alps UGXZC — 802.11n, 2.4 GHz only, no WiFi Direct (*unverified*) |
| Android Auto | **Wired only** |
| CarPlay | **Wired only** |

**UAS-specific limitation:** Cannot be dealer-activated for navigation. Only the Harman UAQ supports built-in nav.

### Models
- Jeep Grand Cherokee WK2 2018-2021 (mid, non-nav)
- Jeep Cherokee KL 2019-2023 (mid)
- Dodge Charger 2019-2023 (mid)
- Dodge Challenger 2019-2023 (mid)
- Chrysler 300 2019-2023 (mid)
- RAM 1500 2019-2023 (mid, non-nav)

## UAQ — 8.4-inch, Harman, With Navigation

| Spec | Value |
|------|-------|
| Sales Code | UAQ |
| Manufacturer | Harman |
| SoC | NXP i.MX6 DualLite (*unverified, doubtful, see above*) |
| Architecture | Dual ARM Cortex-A9 @ 1GHz |
| OS | QNX 6.6 (Harman) |
| Storage | 16GB eMMC |
| RAM | 1GB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | Not verified (was "NXP TEF6686 + HD Radio", no source) |
| Bluetooth | Broadcom BCM43438 — BT 4.2, BLE, A2DP/HFP/AVRCP/PBAP/MAP, SBC/AAC |
| WiFi | Broadcom BCM43438 — 802.11n, 2.4 GHz only, no WiFi Direct (*unverified*) |
| Android Auto | **Wired only** |
| CarPlay | **Wired only** |

### Models
- Jeep Wrangler JL 2018-2023 (nav)
- Jeep Gladiator JT 2020-2023 (nav)
- Jeep Grand Cherokee WK2 2018-2021 (nav)
- Dodge Charger 2019-2023 (nav)
- Dodge Challenger 2019-2023 (nav)
- Chrysler 300 2019-2023 (nav)
- RAM 1500 2019-2023 (nav)

## Why No Wireless AA/CarPlay?

Unverified, it depends on the chips above: all UC4 units use 2.4 GHz-only WiFi chips (BCM43438 or Alps UGXZC) without WiFi Direct support. Wireless AA requires WiFi Direct on 5 GHz — impossible on this hardware.

## FM Region Fix

**Unverified.** Early research says "firmware flash to the EU version, more reliable than AlfaOBD"; no source or test supports either half.

## Firmware

The versions in this table have no source. A sourced UC4 version, 23.04.17.01, is in [Uconnect firmware](../firmware/stellantis-uconnect-firmware.md).

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| UC4_1801 | US | 2018-01 | Initial UC4 with wired AA/CP |
| UC4_1906 | US | 2019-06 | Performance and BT updates |
| UC4_2103 | US | 2021-03 | Final UC4 update |
| UC4_2103_EU | EU | 2021-03 | EU build, fixes FM |

## Upgrade Path

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| UAG | UBD/UBL (UC5) | Wireless AA/CP + larger screen option |
| UAS | UAQ (UC4 nav) or UBN (UC5) | Navigation + wireless on UC5 |
| UAQ | UBL/UBN (UC5) | Wireless AA/CP + potential screen upgrade |
