# Stellantis (FCA) Uconnect — Overview

Full family documentation: [uconnect/README.md](../uconnect/README.md)

Only the VP4 and VP4R rows were checked against firmware, and UC5 in part. All other hardware values are **unverified** early research without a source.

## Family at a Glance

| Gen | Sales Code | Screen | Manufacturer | Nav | AA/CarPlay | WiFi | Era |
|-----|------------|--------|-------------|-----|------------|------|-----|
| UC3 | RE2 | 8.4" | Delphi/Aptiv | No | None | 2.4 GHz | 2011-2017 |
| UC3C | RB5 | 8.4" | Delphi/Aptiv | Yes (Garmin) | None | 2.4 GHz | 2011-2017 |
| UC3 | VP2 (RA2) | 5.0" | Continental | No | None | None | 2013-2018 |
| UC3C | VP3 (RA3) | 8.4" | Harman | No | None | 2.4 GHz | 2013-2018 |
| UC3C | VP4 (RA4) | 8.4" | Harman | Yes | None | 2.4 GHz | 2013-2018 |
| Not verified | VP4R | 8.4" | Panasonic | Yes | Not verified | Qualcomm, bands not verified | 2017-2022 |
| UC4 | UAG | 7.0" | Harman | No | Wired | 2.4 GHz | 2018-2023 |
| UC4 | UAS | 8.4" | Panasonic | No | Wired | 2.4 GHz | 2017-2023 |
| UC4C | UAQ | 8.4" | Harman | Yes | Wired | 2.4 GHz | 2018-2023 |
| UC5 | UBD | 8.4" | Harman | No | Wireless | WiFi 6 | 2021+ |
| UC5 | UBL | 8.4" | Harman | Yes | Wireless | WiFi 6 | 2021+ |
| UC5 | UBN | 10.1" | Harman | Yes | Wireless | WiFi 6 | 2021+ |
| UC5 | UBQ | 12.0" | Harman | Yes | Wireless | WiFi 6 | 2022+ |

## Hardware Platforms

| Platform | SoC | RAM | OS |
|----------|-----|-----|-----|
| RE2/RB5 (Delphi/Aptiv) | TI DM8148 (*unverified*) | 512MB DDR3 (*unverified*) | QNX (Delphi) |
| VP2 (Continental) | Freescale i.MX515 (*unverified*) | 256MB DDR2 (*unverified*) | QNX (Continental) |
| VP4 (Harman), VP3 probably the same | TI OMAP3730 (firmware) | Not verified | QNX 6.5 (firmware) |
| VP4R (Panasonic) | TI DRA74x (firmware) | 2GB (not checked on a board) | QNX 6.6 (firmware) |
| UAS (Panasonic) | Renesas SH-4A (*unverified*) | 512MB DDR3 (*unverified*) | QNX (Panasonic) |
| UAG/UAQ (Harman) | NXP i.MX6 Solo/DualLite (*unverified*) | 1GB DDR3 (*unverified*) | QNX 6.6 (Harman) |
| UBD/UBL/UBN/UBQ (Harman) | Not verified | 6GB LPDDR4X (*unverified*) | Android 8.1.0 (firmware metadata) |

## Detailed Pages

- [RE2 / RB5 — Delphi/Aptiv](../uconnect/re2-rb5-delphi.md)
- [VP2 — Continental](../uconnect/vp2-continental.md)
- [VP3 / VP4 — Harman, VP4R — Panasonic](../uconnect/vp3-vp4-vpr4-harman.md)
- [UC4 — UAG / UAS / UAQ](../uconnect/uc4-uag-uas-uaq.md)
- [UC5 — UBD / UBL / UBN / UBQ](../uconnect/uc5-ubd-ubl-ubn-ubq.md)

## Key Issues

1. **No AA/CarPlay at all** on RE2, RB5, VP2, VP3, VP4 (unverified)
2. **Wired-only AA/CarPlay** on UAG, UAS, UAQ (UC4, 2018-2023)
3. **US FM 200kHz step** — silent FM after an AlfaOBD region change is reported by a user, radio model unclear. On a US VP4 a changed destination code alone stops the tuner software ([measured in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue), not on a car)
4. **VP4R is not an EU variant of the VP4** — it is a Panasonic unit on another platform; the former claim that it alone has correct EU FM had no source. Its FM and AM region follows the car's country code, also in the USA build ([measured in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#vp4r), not on a car)
5. **VP2 has no WiFi at all** — no connected services, no OTA
