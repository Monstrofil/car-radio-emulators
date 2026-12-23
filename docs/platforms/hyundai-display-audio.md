# Hyundai / Kia Display Audio

> **Unverified page.** Gen5W and ccNC come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess. For the ccNC, an earlier research note (since removed) names another possible SoC (NVIDIA Tegra X2, unconfirmed).

## Variants

### Gen5W (2016-2021)

| Spec | Value |
|------|-------|
| SoC | Telechips TCC8935 (*unverified*) |
| Architecture | ARM Cortex-A9 |
| OS | Linux (custom) |
| Storage | 16GB eMMC |
| RAM | 1GB DDR3 |
| Display | 8-inch / 10.25-inch, 1280x720 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | BCM4354 (BT 4.1) — A2DP, HFP, AVRCP, PBAP |
| WiFi | BCM4354 — 802.11ac, **hardware WiFi Direct capable but firmware-locked** |
| Wireless AA | **No** (hackable) |

### ccNC (2022+)

| Spec | Value |
|------|-------|
| SoC | Qualcomm SA8155P (*unverified*) |
| Architecture | ARM Cortex-A76 + A55 (Kryo 485) |
| OS | Android Automotive (ccOS) |
| Storage | 64GB UFS |
| RAM | 8GB LPDDR5 |
| Display | 12.3-inch, 1920x720 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | QCA6390 (BT 5.1) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6390 — 802.11ax (WiFi 6), WiFi Direct, dual-band |
| Wireless AA | **Yes** |

## Models Affected

### Gen5W
- Hyundai Tucson 2016-2021
- Hyundai Sonata 2016-2019
- Hyundai Santa Fe 2016-2021
- Kia Sportage 2016-2021
- Kia Sorento 2016-2021
- Genesis G80 2017-2020

### ccNC
- Hyundai Ioniq 5 2022+
- Hyundai Ioniq 6 2023+
- Hyundai Tucson 2022+
- Kia EV6 2022+
- Kia Sportage 2023+
- Genesis GV60/G80/G90 2022+

## Wireless AA Hack (Gen5W)

The BCM4354 WiFi chip supports WiFi Direct in hardware, but the firmware doesn't expose it. The [Open-HMG](https://github.com/Open-HMG/hmgapi-wireless-cp-aa) project provides a USB-based hack:

1. Prepare USB drive with exploit payload
2. Insert into head unit's USB port
3. Exploit enables WiFi Direct P2P mode
4. Wireless CarPlay/AA becomes available

**Risk:** May void warranty, could be patched in firmware updates.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| HYU-WAA-001 | High | Gen5W WiFi Direct firmware-locked despite capable hardware | Open-HMG USB hack |
| HYU-FM-001 | Medium | US FM step on Gen5W | Unknown fix path |
