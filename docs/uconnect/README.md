# Stellantis Uconnect — Complete Family Reference

## Generations

### Uconnect 3 / 3C (2011-2018)

Three manufacturers competed for FCA radio contracts in this era:

| Sales Code | Screen | Manufacturer | Nav | SoC | Notes |
|------------|--------|-------------|-----|-----|-------|
| **RE2** | 8.4" | Delphi/Aptiv | No | TI OMAP DM8148 | First 8.4" Uconnect |
| **RB5** | 8.4" | Delphi/Aptiv | Yes (Garmin) | TI OMAP DM8148 | Garmin navigation |
| **VP2 (RA2)** | 5.0" | Continental | No | Freescale i.MX515 | Base/entry level |
| **VP3 (RA3)** | 8.4" | Harman | No | Freescale i.MX53 | Replaced RE2 |
| **VP4 (RA4)** | 8.4" | Harman | Yes | Freescale i.MX53 | Replaced RB5 |
| **VPR4** | 8.4" | Harman | Yes | Freescale i.MX53 | ROW/EU variant of VP4 |

**No Android Auto or CarPlay on any UC3/UC3C unit.**

### Uconnect 4 / 4C (2017-2023)

| Sales Code | Screen | Manufacturer | Nav | SoC | Notes |
|------------|--------|-------------|-----|-----|-------|
| **UAG** | 7.0" | Harman | No | NXP i.MX6 Solo | Base, wired AA/CP |
| **UAS** | 8.4" | Panasonic | No | Renesas SH-4A | Mid, wired AA/CP, no nav activation possible |
| **UAQ** | 8.4" | Harman | Yes | NXP i.MX6 DualLite | Nav, wired AA/CP |

**Wired Android Auto and CarPlay only. WiFi is 2.4 GHz without WiFi Direct.**

### Uconnect 5 (2021+)

| Sales Code | Screen | Nav | SoC | Notes |
|------------|--------|-----|-----|-------|
| **UBD** | 8.4" | No | Qualcomm SA8155P | Base UC5 |
| **UBL** | 8.4" | Yes | Qualcomm SA8155P | Nav UC5 |
| **UBN** | 10.1" | Yes | Qualcomm SA8155P | Main mid/high trim |
| **UBQ** | 12.0" | Yes | Qualcomm SA8155P | Flagship (Wagoneer) |

All manufactured by Harman. **Wireless Android Auto and CarPlay.** WiFi 6, 5 GHz, WiFi Direct via QCA6390.

## Upgrade Paths

| From | To | What You Gain |
|------|----|---------------|
| RE2 (Delphi) | VP3/UAG (UC4) or UBD (UC5) | CarPlay/AA + newer SoC + WiFi |
| RB5 (Delphi/Garmin) | VP4/UAQ (UC4) or UBL (UC5) | CarPlay/AA + newer nav + WiFi |
| VP2 (Continental) | UAG (UC4) or UBD (UC5) | CarPlay/AA + 7"/8.4" screen + WiFi |
| VP3 (Harman) | UAS/UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5) |
| VP4 (Harman) | UAQ (UC4) or UBL (UC5) | CarPlay/AA (+ wireless on UC5), better nav |
| VPR4 (ROW) | UAQ (UC4 EU) or UBL (UC5 EU) | CarPlay/AA + EU band already correct |
| UAG (UC4) | UBD/UBL (UC5) | Wireless AA/CP + larger screen option |
| UAS (UC4 Panasonic) | UAQ (UC4 nav) or UBN (UC5) | Navigation + wireless on UC5 |
| UAQ (UC4C) | UBL/UBN (UC5) | Wireless AA/CP + potential screen upgrade |
| UBD (UC5 base) | UBN/UBQ (UC5) | Larger screen + navigation |

## FM Region Status

| Variant | Default FM Config | Fix Method | Reliable? |
|---------|-------------------|------------|-----------|
| RE2 | US 200kHz | AlfaOBD | **No** — audio may go silent |
| RB5 | US 200kHz | AlfaOBD | **No** — audio may go silent |
| VP2 | US 200kHz | N/A (no WiFi, limited tools) | — |
| VP3 | US 200kHz | AlfaOBD | **No** — audio may go silent |
| VP4 | US 200kHz | AlfaOBD | **No** — audio may go silent |
| VPR4 | **EU 100kHz** | Already correct | N/A |
| UAG | US 200kHz | Firmware flash | Yes |
| UAS | US 200kHz | Firmware flash | Yes |
| UAQ | US 200kHz | Firmware flash | Yes |
| UBD | US 200kHz | OTA / firmware | Yes |
| UBL | US 200kHz | OTA / firmware | Yes |
| UBN | US 200kHz | OTA / firmware | Yes |
| UBQ | US 200kHz | OTA / firmware | Yes |

## Detailed Pages

- [RE2 / RB5 — Delphi/Aptiv](re2-rb5-delphi.md)
- [VP2 — Continental](vp2-continental.md)
- [VP3 / VP4 / VPR4 — Harman](vp3-vp4-vpr4-harman.md)
- [UC4 — UAG / UAS / UAQ](uc4-uag-uas-uaq.md)
- [UC5 — UBD / UBL / UBN / UBQ](uc5-ubd-ubl-ubn-ubq.md)
