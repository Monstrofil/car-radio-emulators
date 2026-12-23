# Stellantis (FCA) Uconnect — Overview

Full family documentation: [uconnect/README.md](../uconnect/README.md)

## Family at a Glance

| Gen | Sales Code | Screen | Manufacturer | Nav | AA/CarPlay | WiFi | Era |
|-----|------------|--------|-------------|-----|------------|------|-----|
| UC3 | RE2 | 8.4" | Delphi/Aptiv | No | None | 2.4 GHz | 2011-2017 |
| UC3C | RB5 | 8.4" | Delphi/Aptiv | Yes (Garmin) | None | 2.4 GHz | 2011-2017 |
| UC3 | VP2 (RA2) | 5.0" | Continental | No | None | None | 2013-2018 |
| UC3C | VP3 (RA3) | 8.4" | Harman | No | None | 2.4 GHz | 2013-2018 |
| UC3C | VP4 (RA4) | 8.4" | Harman | Yes | None | 2.4 GHz | 2013-2018 |
| UC3C | VPR4 | 8.4" | Harman | Yes | None | 2.4 GHz | 2014-2018 (ROW) |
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
| RE2/RB5 (Delphi/Aptiv) | TI OMAP DM8148 | 512MB DDR3 | QNX (Delphi) |
| VP2 (Continental) | Freescale i.MX515 | 256MB DDR2 | QNX (Continental) |
| VP3/VP4/VPR4 (Harman) | Freescale i.MX53 | 512MB DDR3 | QNX 6.5 (Harman) |
| UAS (Panasonic) | Renesas SH-4A | 512MB DDR3 | QNX (Panasonic) |
| UAG/UAQ (Harman) | NXP i.MX6 Solo/DualLite | 1GB DDR3 | QNX 6.6 (Harman) |
| UBD/UBL/UBN/UBQ (Harman) | Qualcomm SA8155P | 6GB LPDDR4X | Android Automotive |

## Detailed Pages

- [RE2 / RB5 — Delphi/Aptiv](../uconnect/re2-rb5-delphi.md)
- [VP2 — Continental](../uconnect/vp2-continental.md)
- [VP3 / VP4 / VPR4 — Harman](../uconnect/vp3-vp4-vpr4-harman.md)
- [UC4 — UAG / UAS / UAQ](../uconnect/uc4-uag-uas-uaq.md)
- [UC5 — UBD / UBL / UBN / UBQ](../uconnect/uc5-ubd-ubl-ubn-ubq.md)

## Key Issues

1. **No AA/CarPlay at all** on RE2, RB5, VP2, VP3, VP4, VPR4 (pre-2018)
2. **Wired-only AA/CarPlay** on UAG, UAS, UAQ (UC4, 2018-2023)
3. **US FM 200kHz step** — AlfaOBD region change is unreliable on VP3/VP4 (audio may go silent)
4. **VPR4 is the only UC3-era unit with EU FM config** (Rest of World variant)
5. **VP2 has no WiFi at all** — no connected services, no OTA
