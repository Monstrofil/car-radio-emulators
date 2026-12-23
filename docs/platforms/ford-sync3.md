# Ford SYNC 3

## Variants

### APIM 3.4 (2019+, wireless AA capable)

| Spec | Value |
|------|-------|
| SoC | TI DRA7xx (Jacinto 6) |
| Architecture | Dual ARM Cortex-A15 @ 1.5GHz |
| OS | QNX 6.6 |
| Storage | 32GB eMMC |
| RAM | 2GB DDR3 |
| Display | 8-inch, 800x480 |
| FM Tuner | NXP TEF6686 |
| Bluetooth | QCA6174A (BT 4.2) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6174A — 802.11ac, WiFi Direct, 5 GHz |
| Wireless AA | **Yes** |

### APIM 2.0 (2016-2018, no wireless AA)

Same hardware except:
- Earlier firmware without wireless AA protocol support
- WiFi Direct capable in hardware but not activated in firmware

## Models Affected

- Ford Focus 2016-2018
- Ford Fusion 2016-2020
- Ford Escape 2017-2019
- Ford Edge 2016-2020
- Ford Explorer 2016-2020
- Ford Mustang 2016-2020
- Ford F-150 2016-2020
- Ford Ranger 2019-2020
- Lincoln MKZ/Continental 2017-2020

## FM Region Fix

**Tool:** FORScan
**Reliability:** High

Steps:
1. Connect OBD2 adapter
2. FORScan → APIM (7D0)
3. As-Built data → Block 7D0-02-01
4. Change market byte to EU value
5. This updates: FM step (200→100 kHz), de-emphasis (75→50 µs), RDS mode

**Alternative:** CyanLabs Syn3 Updater for full EU firmware flash (also cross-region).

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| SYNC3-FM-001 | High | US FM odd-only frequencies (200kHz step) | FORScan As-Built or CyanLabs EU firmware |
| SYNC3-WAA-001 | Medium | APIM 2.0 lacks wireless AA despite capable hardware | Firmware update to 3.4 build (may require newer APIM module) |

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| 3.0.19205 | US | 2016-01 | Early SYNC 3 |
| 3.4.20196 | US | 2020-01 | Adds wireless AA |
| 3.4.21194 | US | 2021-06 | Final SYNC 3 build |
| 3.4.21194_EU | EU | 2021-06 | EU build, fixes FM |

Sources: [ford.com/support](https://www.ford.com/support/), [CyanLabs](https://cyanlabs.net/)
