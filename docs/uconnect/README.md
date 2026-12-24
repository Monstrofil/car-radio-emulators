# Stellantis Uconnect — Complete Family Reference

**Reliability.** Only the VP4 and the VP4R were checked against firmware, and UC5 in part (package metadata). SoCs marked *unverified*, and most model years, come from early web research without a source.

## Generations

### Uconnect 3 / 3C (2011-2018)

Several manufacturers competed for FCA radio contracts in this era:

| Sales Code | Screen | Manufacturer | Nav | SoC | Notes |
|------------|--------|-------------|-----|-----|-------|
| **RE2** | 8.4" | Delphi/Aptiv | No | TI DM8148 (*unverified*) | First 8.4" Uconnect |
| **RB5** | 8.4" | Delphi/Aptiv | Yes (Garmin) | TI DM8148 (*unverified*) | Garmin navigation |
| **VP2 (RA2)** | 5.0" | Continental | No | Freescale i.MX515 (*unverified*) | Base/entry level |
| **VP3 (RA3)** | 8.4" | Harman | No | Probably TI OMAP3730 (inferred) | Replaced RE2; shares its software with the VP4 |
| **VP4 (RA4)** | 8.4" | Harman | Yes | TI OMAP3730 (firmware) | Replaced RB5 |
| **VP4R** | 8.4" | Panasonic | Yes | TI DRA74x (firmware) | Later platform, USA/Canada/Europe builds; formerly listed here as "VPR4". 2017-2022, so perhaps UC4 (not confirmed) |

**No Android Auto or CarPlay on any UC3/UC3C unit** (unverified; does not cover the VP4R).

### Uconnect 4 / 4C (2017-2023)

| Sales Code | Screen | Manufacturer | Nav | SoC | Notes |
|------------|--------|-------------|-----|-----|-------|
| **UAG** | 7.0" | Harman | No | NXP i.MX6 Solo (*unverified*) | Base, wired AA/CP |
| **UAS** | 8.4" | Panasonic | No | Renesas SH-4A (*unverified*) | Mid, wired AA/CP, no nav activation possible |
| **UAQ** | 8.4" | Harman | Yes | NXP i.MX6 DualLite (*unverified, doubtful*) | Nav, wired AA/CP |

**Wired Android Auto and CarPlay only. WiFi is 2.4 GHz without WiFi Direct.** (unverified)

### Uconnect 5 (2021+)

| Sales Code | Screen | Nav | SoC | Notes |
|------------|--------|-----|-----|-------|
| **UBD** | 8.4" | No | Not verified | Base UC5 |
| **UBL** | 8.4" | Yes | Not verified | Nav UC5 |
| **UBN** | 10.1" | Yes | Not verified | Main mid/high trim |
| **UBQ** | 12.0" | Yes | Not verified | Flagship (Wagoneer) |

Manufactured by Harman (from the firmware metadata of one package). **Wireless Android Auto and CarPlay.** The SoC was given as SA8155P and WiFi 6 with WiFi Direct as QCA6390; both are unverified.

## Upgrade Paths

| From | To | What You Gain |
|------|----|---------------|
| RE2 (Delphi) | VP3/UAG (UC4) or UBD (UC5) | CarPlay/AA + newer SoC + WiFi |
| RB5 (Delphi/Garmin) | VP4/UAQ (UC4) or UBL (UC5) | CarPlay/AA + newer nav + WiFi |
| VP2 (Continental) | UAG (UC4) or UBD (UC5) | CarPlay/AA + 7"/8.4" screen + WiFi |
| VP3 (Harman) | UAS/UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5) |
| VP4 (Harman) | UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5), better nav |
| VP4R (Panasonic) | UBL (UC5) | Not verified |
| UAG (UC4) | UBD/UBL (UC5) | Wireless AA/CP + larger screen option |
| UAS (UC4 Panasonic) | UAQ (UC4 nav) or UBN (UC5) | Navigation + wireless on UC5 |
| UAQ (UC4C) | UBL/UBN (UC5) | Wireless AA/CP + potential screen upgrade |
| UBD (UC5 base) | UBN/UBQ (UC5) | Larger screen + navigation |

## FM Region Status

Nothing in this table is tested on a car. "Reported" means user reports; "unverified" means that no source was found. The default of 200 kHz is that of US-spec units.

| Variant | Default FM Config | Fix Method | Reliable? |
|---------|-------------------|------------|-----------|
| RE2 | US 200kHz | AlfaOBD | Unverified |
| RB5 | US 200kHz | AlfaOBD | Unverified |
| VP2 | US 200kHz | None known | Unverified |
| VP3 | US 200kHz | AlfaOBD | Silent FM reported for a Uconnect radio of unknown model |
| VP4 | US 200kHz | None known. Changing only the destination code (AlfaOBD) stops the tuner software | [Measured in an emulator](vp3-vp4-vpr4-harman.md#fm-region-issue), not on a car |
| VP4R | Follows the car's country code: USA 200 kHz, Germany 100 kHz (USA build) or 50 kHz (Europe build) | None described | [Measured in an emulator](vp3-vp4-vpr4-harman.md#vp4r), not on a car |
| UAG | US 200kHz | Firmware flash | Unverified |
| UAS | US 200kHz | Firmware flash | Unverified |
| UAQ | US 200kHz | Firmware flash | Unverified |
| UBD | US 200kHz | OTA / firmware | Unverified |
| UBL | US 200kHz | OTA / firmware | Unverified |
| UBN | US 200kHz | OTA / firmware | Unverified |
| UBQ | US 200kHz | OTA / firmware | Unverified |

## Detailed Pages

- [RE2 / RB5 — Delphi/Aptiv](re2-rb5-delphi.md)
- [VP2 — Continental](vp2-continental.md)
- [VP3 / VP4 — Harman, VP4R — Panasonic](vp3-vp4-vpr4-harman.md)
- [UC4 — UAG / UAS / UAQ](uc4-uag-uas-uaq.md)
- [UC5 — UBD / UBL / UBN / UBQ](uc5-ubd-ubl-ubn-ubq.md)
