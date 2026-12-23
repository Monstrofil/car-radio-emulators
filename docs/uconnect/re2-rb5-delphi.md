# Uconnect 3 — RE2 / RB5 (Delphi/Aptiv)

The earliest 8.4-inch Uconnect units, manufactured by Delphi (now Aptiv). Predates Android Auto and CarPlay entirely.

## RE2 — 8.4-inch, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | RE2 |
| Manufacturer | Delphi/Aptiv |
| SoC | TI OMAP DM8148 |
| Architecture | ARM Cortex-A8 @ 1GHz + DSP C674x |
| OS | QNX (Delphi) |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct |
| Android Auto | **None** |
| CarPlay | **None** |

### Models

- Jeep Grand Cherokee WK2 2011-2013 (non-nav)
- Dodge Charger 2011-2014 (non-nav)
- Dodge Challenger 2011-2014 (non-nav)
- Chrysler 300 2011-2014 (non-nav)
- Dodge Durango 2011-2013 (non-nav)
- RAM 1500 2013 (non-nav, early)

## RB5 — 8.4-inch, Garmin Navigation

| Spec | Value |
|------|-------|
| Sales Code | RB5 |
| Manufacturer | Delphi/Aptiv |
| SoC | TI OMAP DM8148 |
| Architecture | ARM Cortex-A8 @ 1GHz + DSP C674x |
| OS | QNX (Delphi) + Garmin navigation engine |
| Storage | 16GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | NXP TEF6686 + HD Radio |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct |
| Android Auto | **None** |
| CarPlay | **None** |

### Models

- Jeep Grand Cherokee WK2 2011-2013 (Garmin nav)
- Dodge Charger 2011-2014 (Garmin nav)
- Dodge Challenger 2011-2014 (Garmin nav)
- Chrysler 300 2011-2014 (Garmin nav)
- Dodge Durango 2011-2013 (Garmin nav)
- RAM 1500 2013 (Garmin nav, early)

## FM Region Issue

US-spec RE2/RB5 uses 200kHz FM step. AlfaOBD region change via BodyComputer → ECUConfig 3 → Country of Destination is possible but **unreliable** — FM audio may go completely silent despite correct RDS display.

**Recommendation:** Flash full EU firmware or swap to VPR4 hardware.

## Upgrade Path

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| RE2 | VP3/UAG (UC4) or UBD (UC5) | CarPlay/AA + newer SoC + WiFi |
| RB5 | VP4/UAQ (UC4) or UBL (UC5) | CarPlay/AA + newer nav + WiFi |
