# Car Radio Emulator Suite — Documentation

Static reference docs for 2014+ head units with US/EU FM band issues, wireless Android Auto gaps, and BT/WiFi hardware details.

## Directory Structure

```
docs/
├── README.md                  ← you are here
├── common/
│   ├── fm-band.md             ← US vs EU FM band differences
│   ├── wireless-aa.md         ← wireless Android Auto requirements
│   └── tools.md               ← community tools (FORScan, AlfaOBD, etc.)
├── platforms/
│   ├── ford-sync3.md
│   ├── mazda-connect.md
│   ├── hyundai-display-audio.md
│   ├── toyota-entune.md
│   ├── vw-mib.md
│   ├── gm-mylink.md
│   ├── subaru-starlink.md
│   └── stellantis-uconnect.md → overview, links into uconnect/
├── uconnect/
│   ├── README.md              ← full Uconnect family tree
│   ├── re2-rb5-delphi.md      ← Delphi/Aptiv units
│   ├── vp2-continental.md     ← Continental 5-inch
│   ├── vp3-vp4-vpr4-harman.md ← Harman VP3/VP4 and Panasonic VP4R
│   ├── uc4-uag-uas-uaq.md    ← Uconnect 4 family
│   └── uc5-ubd-ubl-ubn-ubq.md ← Uconnect 5 family
└── firmware/
    ├── sources.md             ← official + community firmware links
    └── retrofits.md           ← retrofit/upgrade kits (infotainment.com etc.)
```

## Quick Reference: All Platforms

"Checked" says where the SoC and display come from: **firmware** = driver names, configuration and start scripts of a firmware package; **no** = early web research without a source, unverified. "Not verified" in a cell means that nothing reliable was found. FM fixes are untested everywhere.

| Platform | SoC | Display | Wireless AA | FM Fix Available | Checked |
|----------|-----|---------|-------------|------------------|---------|
| Ford SYNC 3 | TI OMAP5432 | 8" 800x480 (other modules exist) | No | Three separate settings, in the APIM and in the ACM; no known fix; measured in an emulator, not on a car | firmware |
| Mazda Connect CMU v1 | i.MX6 Quad | 7" 800x480 | No | None known | firmware |
| Mazda Connect CMU v2 | DRA821 | 8.8" 1280x480 | Yes | Unverified | no |
| Hyundai Gen5W | TCC8935 | 8"/10.25" 1280x720 | No (hackable) | Unknown | no |
| Hyundai ccNC | SA8155P | 12.3" 1920x720 | Yes | Unverified | no |
| Toyota Entune 3.0 | R-Car E2 | 8"/10.1" 1280x720 | No | No known fix | no |
| Toyota Audio Multimedia | SA8155P | 8-14" 1920x1080 | Yes | Unverified | no |
| VW MIB2 Standard | Jacinto 5e | 6.5" 800x480 | No | ODIS region coding (unverified) | no |
| VW MIB2 High | i.MX6Q + Jacinto 5e | 8-9.2" 1280x640 | No | ODIS region coding (unverified) | no |
| VW MIB3 | R-Car M3 | 8-10.1" 1540x720 | Yes | SFD/ODIS (unverified) | no |
| GM IO6 | R-Car H3 | 8-10.2" 1280x720 | No | No known fix | no |
| GM IOS | Atom x7 | 11.3-13.4" 2560x1440 | Yes | No known fix | no |
| Stellantis UC RE2 | TI DM8148 | 8.4" 800x480 | No | AlfaOBD (unverified) | no |
| Stellantis UC RB5 | TI DM8148 | 8.4" 800x480 | No | AlfaOBD (unverified) | no |
| Stellantis UC VP2 | i.MX515 | 5" 400x240 | No | None known | no |
| Stellantis UC VP3 | Probably OMAP3730 | 8.4", size not verified | No | AlfaOBD (unverified) | inferred from the VP4 software |
| Stellantis UC VP4 | TI OMAP3730 | 8.4" 640x480 | No | US units: 200 kHz step. No known fix; measured in an emulator, not on a car | firmware |
| Stellantis UC VP4R | TI DRA74x | 8.4" 1024x768 | Not verified | Step follows the car's country code: US 200 kHz, Germany 100 kHz with the USA build; measured in an emulator, not on a car | firmware |
| Stellantis UC UAG | i.MX6 Solo | 7" 800x480 | Wired only | Unverified | no |
| Stellantis UC UAS | SH-4A | 8.4" 800x480 | Wired only | Unverified | no |
| Stellantis UC UAQ | i.MX6 DualLite (doubtful) | 8.4" 800x480 (doubtful) | Wired only | Unverified | no |
| Stellantis UC UBD | Not verified | 8.4" 800x480 | Yes | Unverified | no |
| Stellantis UC UBL | Not verified | 8.4" 800x480 | Yes | Unverified | no |
| Stellantis UC UBN | Not verified | 10.1" 1920x1200 | Yes | Unverified | no |
| Stellantis UC UBQ | Not verified | 12" 1920x1200 | Yes | Unverified | no |
| Subaru Starlink Gen 3.0 High | TI DRA74x | 8" 800x480 | No | Market comes from the car, see [FM](platforms/subaru-starlink.md#fm-region) | no |
| Subaru Starlink Gen4 | SA8155P | 11.6" 1920x1080 | Yes | Closed system | no |

## Licence

GNU General Public License, version 2 or (at your option) any later version (`GPL-2.0-or-later`). Text: [LICENSE](../LICENSE).
