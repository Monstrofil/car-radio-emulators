# Subaru STARLINK

> **Unverified page.** Gen3 and Gen4 come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess.

## Variants

### Gen3 (2017-2022)

| Spec | Value |
|------|-------|
| SoC | Freescale/NXP i.MX6 (*unverified*) |
| Architecture | ARM Cortex-A9 |
| OS | QNX |
| Storage | 16GB eMMC |
| RAM | 1GB DDR3 |
| Display | 6.5-inch / 8-inch, 800x480 |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | BCM4356 (BT 4.1) — A2DP, HFP, AVRCP, PBAP |
| WiFi | BCM4356 — 802.11ac, **hardware WiFi Direct capable but firmware-locked** |
| Wireless AA | **No** |

### Gen4 (2023+)

| Spec | Value |
|------|-------|
| SoC | Qualcomm SA8155P (*unverified*) |
| Architecture | ARM Cortex-A76 + A55 |
| OS | Android Automotive (Subaru custom) |
| Storage | 64GB UFS |
| RAM | 6GB LPDDR4X |
| Display | 11.6-inch, 1920x1080 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | QCA6390 (BT 5.1) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6390 — 802.11ax, WiFi Direct, dual-band |
| Wireless AA | **Yes** |

## Models Affected

### Gen3
- Subaru Outback 2017-2022
- Subaru Forester 2019-2022
- Subaru Crosstrek 2018-2022
- Subaru Impreza 2017-2022
- Subaru Legacy 2018-2022
- Subaru Ascent 2019-2022

### Gen4
- Subaru Outback 2023+
- Subaru Crosstrek 2024+
- Subaru Impreza 2024+
- Subaru Forester 2025+

## FM Region Fix

**Closed system — no known fix** (nothing found, not proof that none exists).

Subaru STARLINK has no community tools, no documented coding paths, and no known way to change the FM region configuration.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| SUB-FM-001 | High | US FM step, closed system, no known fix | None |
| SUB-WAA-001 | Medium | Gen3 WiFi Direct firmware-locked | Upgrade to Gen4 or use external dongle |
