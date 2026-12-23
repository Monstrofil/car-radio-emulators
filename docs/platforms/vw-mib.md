# VW / Audi / Skoda — MIB2 / MIB3

> **Unverified page.** MIB2 and MIB3 come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess. The MIB2 processor is inconsistent: "Jacinto 5e" and "DRA724" are different TI families, and an earlier research note (since removed) gives DRA623 with a Cortex-A8.

## Variants

### MIB2 Standard

| Spec | Value |
|------|-------|
| SoC | TI Jacinto 5e (DRA724) (*unverified, inconsistent, see above*) |
| Architecture | ARM Cortex-A15 |
| OS | QNX 6.5 |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 6.5-inch, 800x480 |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | TI WL1837MOD (BT 4.2) — A2DP, HFP, AVRCP, PBAP |
| WiFi | TI WL1837MOD — 802.11n, 2.4 GHz only, partial WiFi Direct |
| Wireless AA | **No** |

### MIB2 High (MHI2) — dual SoC

| Spec | Value |
|------|-------|
| SoC | NXP i.MX6Q + TI Jacinto 5e (*unverified*) |
| Architecture | Quad ARM Cortex-A9 (i.MX6) + ARM Cortex-A15 (Jacinto) |
| OS | QNX (dual partition) |
| Storage | 64GB eMMC |
| RAM | 2GB DDR3 (split between SoCs) |
| Display | 8-inch / 9.2-inch, 1280x640 |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | TI WL1837MOD (BT 4.2) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | TI WL1837MOD — 802.11n, 2.4 GHz only |
| Wireless AA | **No** |

### MIB3

| Spec | Value |
|------|-------|
| SoC | Renesas R-Car M3 (*unverified*) |
| Architecture | Dual ARM Cortex-A57 + Quad A53 |
| OS | Linux + QNX (hybrid) |
| Storage | 64GB eMMC |
| RAM | 4GB LPDDR4 |
| Display | 8-inch / 10-inch / 10.1-inch, 1280x640 or 1540x720 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | QCA6174 (BT 4.2) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6174 — 802.11ac, WiFi Direct, 5 GHz |
| Wireless AA | **Yes** (SFD feature-gated) |

## Models Affected

### MIB2 (2015-2020)
- VW Golf VII 2015-2020
- VW Passat B8 2015-2020
- VW Tiguan 2016-2020
- Audi A3/A4/A5/Q5 2016-2020
- Skoda Octavia/Superb 2015-2020
- SEAT Leon/Ateca 2016-2020

### MIB3 (2020+)
- VW Golf VIII 2020+
- VW ID.3/ID.4 2020+
- VW Tiguan 2021+
- Audi A3/Q3 2021+
- Skoda Octavia IV 2020+
- Skoda Enyaq 2021+

## FM Region Fix

**Tool:** ODIS (official dealer) or VCP (aftermarket)

MIB2 region coding:
- Adaptation channel → "Country"
- Change from US to target EU country
- Reliability **unverified**: no source and no test for the FM step or the audio

**MIB3 note:** Features gated by SFD (Software Feature Delivery). Some region features may require a paid license activation from VW.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| MIB-FM-001 | High | US FM 200kHz step on MIB2/MIB3 | ODIS/VCP region coding (unverified) |
| MIB-WAA-001 | Medium | MIB2 no wireless AA (2.4GHz WiFi only) | Upgrade to MIB3 or aftermarket |
| MIB-SFD-001 | Low | MIB3 wireless AA may be SFD-gated | SFD activation via dealer |

## Firmware Sources

- [mibvault.com](https://mibvault.com/) — community firmware archive
- [Mr-MIBonk M.I.B.](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki) — FEC analysis, tools
