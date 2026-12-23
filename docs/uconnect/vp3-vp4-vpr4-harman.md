# Uconnect 3C — VP3 / VP4 / VPR4 (Harman)

Harman-manufactured 8.4-inch units that replaced the Delphi RE2/RB5. Same i.MX53 SoC across all three; VP3 lacks nav, VP4 has nav, VPR4 is the EU/ROW variant of VP4.

> A VP4 firmware (18.45.01 NA) runs in QEMU: [src/uconnect-vp4](../../src/uconnect-vp4/README.md). It is built for a
> TI OMAP3730 board with a 640x480 screen and a Marvell 88W8688, which differs from the tables below.

## VP3 (RA3) — 8.4-inch, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | VP3 / RA3 |
| Manufacturer | Harman |
| SoC | Freescale i.MX53 |
| Architecture | ARM Cortex-A8 @ 1GHz |
| OS | QNX 6.5 (Harman) |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct |
| Android Auto | **None** |
| CarPlay | **None** |

### Models
- Jeep Grand Cherokee WK2 2014-2021 (non-nav)
- Jeep Cherokee KL 2014-2018 (mid)
- Jeep Wrangler JK 2014-2018
- Dodge Charger 2015-2018
- Dodge Challenger 2015-2018
- Dodge Durango 2014-2018
- Chrysler 300 2015-2018
- RAM 1500 2014-2018

## VP4 (RA4) — 8.4-inch, With Navigation

| Spec | Value |
|------|-------|
| Sales Code | VP4 / RA4 |
| Manufacturer | Harman |
| SoC | Freescale i.MX53 |
| Architecture | ARM Cortex-A8 @ 1GHz |
| OS | QNX 6.5 (Harman) |
| Storage | 16GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 + HD Radio |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct |
| Android Auto | **None** |
| CarPlay | **None** |

### Models
- Jeep Grand Cherokee WK2 2014-2021 (nav)
- Jeep Cherokee KL 2014-2018 (nav)
- Dodge Charger 2015-2018 (nav)
- Dodge Challenger 2015-2018 (nav)
- Chrysler 300 2015-2018 (nav)
- RAM 1500 2014-2018 (nav)
- Dodge Durango 2014-2018 (nav)

## VPR4 — 8.4-inch, ROW (Rest of World) Variant

| Spec | Value |
|------|-------|
| Sales Code | VPR4 |
| Manufacturer | Harman |
| SoC | Freescale i.MX53 |
| Architecture | ARM Cortex-A8 @ 1GHz |
| OS | QNX 6.5 (Harman) |
| Storage | 16GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 (**EU config: 100kHz step, RDS, 50µs**) |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct |
| Android Auto | **None** |
| CarPlay | **None** |

### Models
- Jeep Grand Cherokee WK2 2014-2021 (EU/ROW nav)
- Jeep Renegade 2015-2018 (EU nav)
- Fiat Freemont 2014-2016 (EU)
- Fiat 500X 2016-2018 (EU)
- Alfa Romeo Giulia 2017-2018 (early EU)
- Dodge Journey 2014-2018 (EU/MX markets)

**VPR4 is the only UC3-era unit with correct EU FM band configuration out of the box.**

## FM Region Issue

### VP3 / VP4 (US-spec)

AlfaOBD region change:
- Path: BodyComputer (BCM) → ECUConfig 3 → Country of Destination → Germany
- Effect: Unlocks 100kHz FM step

**Known critical bug:** FM audio may go completely SILENT after region change. Station names and RDS data display correctly but no audio output. Reported on JeepForum, DodgeJourneyForum, 5thGenRams.

- Workaround: Revert Country of Destination back to USA to restore audio
- Recommendation: Flash full EU firmware instead, or hardware-swap to VPR4

### VPR4

Already EU-configured — no fix needed.

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| 14.05.03 | US | 2015-01 | Early build |
| 17.43.01 | US | 2017-04 | Mid-life update |
| 22.06.01 | US | 2018-06 | Performance |
| 28.03.02 | US | 2019-03 | Security update |
| 40.01.01 | US | 2020-01 | Final VP3/VP4 build |
| 40.01.01_EU | EU | 2020-01 | EU/ROW build, fixes FM |

## Upgrade Path

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| VP3 | UAS/UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5) |
| VP4 | UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5), better nav |
| VPR4 | UAQ (UC4 EU) or UBL (UC5 EU) | CarPlay/AA + EU band already correct |
