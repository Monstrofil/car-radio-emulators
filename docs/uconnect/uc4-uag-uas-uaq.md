# Uconnect 4 / 4C — UAG / UAS / UAQ

The first Uconnect generation with Android Auto and CarPlay (wired only). Two manufacturers: Harman (UAG, UAQ) and Panasonic (UAS).

## UAG — 7-inch, Harman, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | UAG |
| Manufacturer | Harman |
| SoC | NXP i.MX6 Solo |
| Architecture | ARM Cortex-A9 @ 1GHz |
| OS | QNX 6.6 (Harman) |
| Storage | 8GB eMMC |
| RAM | 1GB DDR3 |
| Display | 7.0-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 |
| Bluetooth | Broadcom BCM43438 — BT 4.2, BLE, A2DP/HFP/AVRCP/PBAP, SBC/AAC |
| WiFi | Broadcom BCM43438 — 802.11n, 2.4 GHz only, no WiFi Direct |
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
| SoC | Renesas SH-4A (SH7269) |
| Architecture | SH-4A @ 400MHz |
| OS | QNX (Panasonic) |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 |
| Bluetooth | Alps UGXZC — BT 4.1, BLE, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Alps UGXZC — 802.11n, 2.4 GHz only, no WiFi Direct |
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
| SoC | NXP i.MX6 DualLite |
| Architecture | Dual ARM Cortex-A9 @ 1GHz |
| OS | QNX 6.6 (Harman) |
| Storage | 16GB eMMC |
| RAM | 1GB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 + HD Radio |
| Bluetooth | Broadcom BCM43438 — BT 4.2, BLE, A2DP/HFP/AVRCP/PBAP/MAP, SBC/AAC |
| WiFi | Broadcom BCM43438 — 802.11n, 2.4 GHz only, no WiFi Direct |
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

All UC4 units use 2.4 GHz-only WiFi chips (BCM43438 or Alps UGXZC) without WiFi Direct support. Wireless AA requires WiFi Direct on 5 GHz — impossible on this hardware.

## FM Region Fix

Firmware flash to EU version. More reliable than the AlfaOBD method used on UC3/UC3C.

## Firmware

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
