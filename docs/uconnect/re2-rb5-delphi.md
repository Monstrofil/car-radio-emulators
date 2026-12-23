# Uconnect 3 — RE2 / RB5 (Delphi/Aptiv)

The earliest 8.4-inch Uconnect units, manufactured by Delphi (now Aptiv). Predates Android Auto and CarPlay entirely.

> **Unverified page.** RE2 and RB5 come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess.

## RE2 — 8.4-inch, No Navigation

| Spec | Value |
|------|-------|
| Sales Code | RE2 |
| Manufacturer | Delphi/Aptiv |
| SoC | TI DM8148 (*unverified*) |
| Architecture | ARM Cortex-A8 @ 1GHz + DSP C674x |
| OS | QNX (Delphi) |
| Storage | 8GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only (*unverified*) |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct (*unverified*) |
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
| SoC | TI DM8148 (*unverified*) |
| Architecture | ARM Cortex-A8 @ 1GHz + DSP C674x |
| OS | QNX (Delphi) + Garmin navigation engine |
| Storage | 16GB eMMC |
| RAM | 512MB DDR3 |
| Display | 8.4-inch capacitive, **800x480** |
| FM Tuner | Not verified (was "NXP TEF6686 + HD Radio", no source) |
| Bluetooth | Broadcom BCM4330 — BT 4.0, A2DP/HFP/AVRCP/PBAP, SBC only (*unverified*) |
| WiFi | Broadcom BCM4330 — 802.11n, 2.4 GHz only, no WiFi Direct (*unverified*) |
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

US-spec RE2/RB5 uses 200kHz FM step. AlfaOBD region change via BodyComputer → ECUConfig 3 → Country of Destination is said to be possible but unreliable, with silent FM despite a correct RDS display. **Unverified for RE2/RB5:** the reports found do not name these radios (see [VP3/VP4](vp3-vp4-vpr4-harman.md#fm-region-issue)).

The former advice to flash EU firmware or to swap to "VPR4" hardware had no source and is withdrawn. JScan documents a [region conversion for Panasonic and Delphi radios](https://jscan-docs.readthedocs.io/en/latest/general/radio.html), marked there as work in progress; it does not name RE2 or RB5.

## Upgrade Path

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| RE2 | VP3/UAG (UC4) or UBD (UC5) | CarPlay/AA + newer SoC + WiFi |
| RB5 | VP4/UAQ (UC4) or UBL (UC5) | CarPlay/AA + newer nav + WiFi |
