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
│   ├── vp3-vp4-vpr4-harman.md ← Harman 8.4" (UC3C era)
│   ├── uc4-uag-uas-uaq.md    ← Uconnect 4 family
│   └── uc5-ubd-ubl-ubn-ubq.md ← Uconnect 5 family
└── firmware/
    ├── sources.md             ← official + community firmware links
    └── retrofits.md           ← retrofit/upgrade kits (infotainment.com etc.)
```

## Quick Reference: All Platforms

| Platform | SoC | Display | Wireless AA | FM Fix Available |
|----------|-----|---------|-------------|------------------|
| Ford SYNC 3 (APIM 3.4) | TI DRA7xx | 8" 800x480 | Yes | FORScan / CyanLabs |
| Ford SYNC 3 (APIM 2.0) | TI DRA7xx | 8" 800x480 | No | FORScan / CyanLabs |
| Mazda Connect CMU v1 | i.MX6 | 7" 800x480 | No | MZD-AIO (sw only, hw TAU swap needed) |
| Mazda Connect CMU v2 | DRA821 | 8.8" 1280x480 | Yes | Software configurable |
| Hyundai Gen5W | TCC8935 | 8"/10.25" 1280x720 | No (hackable) | Unknown |
| Hyundai ccNC | SA8155P | 12.3" 1920x720 | Yes | Software configurable |
| Toyota Entune 3.0 | R-Car E2 | 8"/10.1" 1280x720 | No | No known fix |
| Toyota Audio Multimedia | SA8155P | 8-14" 1920x1080 | Yes | Software configurable |
| VW MIB2 Standard | Jacinto 5e | 6.5" 800x480 | No | ODIS region coding |
| VW MIB2 High | i.MX6Q + Jacinto 5e | 8-9.2" 1280x640 | No | ODIS region coding |
| VW MIB3 | R-Car M3 | 8-10.1" 1540x720 | Yes | SFD/ODIS (feature-gated) |
| GM IO6 | R-Car H3 | 8-10.2" 1280x720 | No | No known fix |
| GM IOS | Atom x7 | 11.3-13.4" 2560x1440 | Yes | No known fix |
| Stellantis UC RE2 | TI OMAP DM8148 | 8.4" 800x480 | No | AlfaOBD (unreliable) |
| Stellantis UC RB5 | TI OMAP DM8148 | 8.4" 800x480 | No | AlfaOBD (unreliable) |
| Stellantis UC VP2 | i.MX515 | 5" 400x240 | No | N/A (no WiFi) |
| Stellantis UC VP3 | i.MX53 | 8.4" 800x480 | No | AlfaOBD (unreliable) |
| Stellantis UC VP4 | i.MX53 | 8.4" 800x480 | No | AlfaOBD (unreliable) |
| Stellantis UC VPR4 | i.MX53 | 8.4" 800x480 | No | Already EU-configured |
| Stellantis UC UAG | i.MX6 Solo | 7" 800x480 | Wired only | Firmware flash |
| Stellantis UC UAS | SH-4A | 8.4" 800x480 | Wired only | Firmware flash |
| Stellantis UC UAQ | i.MX6 DualLite | 8.4" 800x480 | Wired only | Firmware flash |
| Stellantis UC UBD | SA8155P | 8.4" 800x480 | Yes | OTA / firmware |
| Stellantis UC UBL | SA8155P | 8.4" 800x480 | Yes | OTA / firmware |
| Stellantis UC UBN | SA8155P | 10.1" 1920x1200 | Yes | OTA / firmware |
| Stellantis UC UBQ | SA8155P | 12" 1920x1200 | Yes | OTA / firmware |
| Subaru Starlink Gen3 | i.MX6 | 6.5-8" 800x480 | No | Closed system |
| Subaru Starlink Gen4 | SA8155P | 11.6" 1920x1080 | Yes | Closed system |
