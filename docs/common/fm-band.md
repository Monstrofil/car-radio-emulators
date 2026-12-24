# FM Band: US vs EU Differences

## Frequency Grids

| Region | Range | Step | Total Frequencies | De-emphasis | RDS Standard |
|--------|-------|------|-------------------|-------------|--------------|
| US | 87.9–107.9 MHz | 200 kHz | 101 | 75 µs | RBDS |
| EU | 87.5–108.0 MHz | 100 kHz | 206 | 50 µs | RDS |
| Japan | 76.0–95.0 MHz | 100 kHz | 191 | 50 µs | — |

These are the general broadcast rules, not measurements of a radio. A radio's own limits can differ a little: the VP4 firmware sets 87.7–107.9 MHz for the US, and allows 50 kHz steps in the EU area.

## The Core Problem

A US-spec radio tunes in 200 kHz steps starting at 87.9 MHz. An EU radio tunes in 100 kHz steps starting at 87.5 MHz. Of the 206 EU frequencies, **only 101 overlap** with the US grid — the remaining **105 EU frequencies are unreachable** on a US radio without modification.

### Why This Matters

- Moving a US-spec car to Europe = missing over half the FM stations
- De-emphasis mismatch (75 µs in the radio, 50 µs at the station) makes the sound duller even on reachable frequencies: about 3 dB less from 5 kHz up (−2.8 dB at 5 kHz, −3.5 dB at 15 kHz, [measured for the VP4 in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue)). It is a change of level, not distortion
- RBDS vs RDS: some station metadata won't decode correctly

### Sample Unreachable EU Frequencies

87.5, 87.6, 87.7, 87.8, 88.0, 88.2, 88.4, 88.6, 88.8, 89.0, 89.2, 89.4, 89.6, 89.8, 90.0, 90.2, 90.4, 90.6, 90.8, 91.0, 91.2, 91.4, 91.6, 91.8, 92.0 ...

(every even-tenth MHz from 87.5–108.0 that doesn't land on a US odd-tenth)

## Hardware Reality

Worldwide tuner chips can usually do both steps, so the step is often set by software. That is a general statement, **not verified** for the radios here: which tuner chip a radio has is confirmed only for the Uconnect VP4 (Silicon Labs Si4761 and Si4769) and VP4R (NXP SAF775x). The VP4's firmware has tuning tables for both areas, 100 kHz for ECE and 200 kHz for the US.

For the VP4 the choice is made by software. The unit's factory market code and the car's destination code together select one complete set: band, step, de-emphasis, AM step and programme type table. If the two disagree the radio does not work properly. This was [measured in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue), not on a car.

The Uconnect VP4R (Panasonic, NXP SAF775x tuner) is different: there the car's country code alone selects band, step, AM step, programme type table and, by inference, the de-emphasis. With Germany as the country, the USA build received 98.4 MHz with its station name. The 50 kHz steps, traffic announcements and some other European functions stay off, and the station list and DAB do not work. Also [measured in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#vp4r), not on a car.

In Ford SYNC 3 and Mazda CMU v1 the tuner is not in the head unit computer but in a separate audio unit (from the firmware of both), so firmware for the head unit alone may not change the FM step.

**Unverified:** for the Mazda CMU v1, whether the tuner units (TAU) of US and EU cars differ in hardware or only in coding ([details](../platforms/mazda-connect.md)).

## Fix Methods by Platform

"Sourced" says whether a public source for the method was found, not that it works. None of these methods has been tested on a car in this project.

| Platform | Fix Method | Reliable? | Tool | Sourced? |
|----------|------------|-----------|------|----------|
| Ford SYNC 3 | None known. Three separate settings, two in the APIM and one in the ACM, which has the tuner | The APIM's two measured in an emulator, not on a car; the ACM's effect not verified | — | See [SYNC 3](../platforms/ford-sync3.md#fm-three-separate-settings) |
| Mazda CMU v1 | None known: CMU and TAU have to match | Not verified | MZD-AIO-TI | No |
| Mazda CMU v2 | Software region config | Not verified | Dealer tool | No |
| VW MIB2/MIB3 | Region coding | Not verified | ODIS / VCP | No |
| Stellantis UC3/UC3C | Country of Destination coding | Silent FM reported by a user, radio model unclear | AlfaOBD | User report only ([RamForum](https://www.ramforum.com/threads/alfaobd.123982/page-705), read as a search extract) |
| Stellantis VP4 | None known. Country of Destination coding alone does not work: the tuner software does not start on a US unit | Measured in an emulator, not on a car | — | See [VP3/VP4](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue) |
| Stellantis UC4 | Firmware flash | Not verified | Dealer / firmware | No |
| Stellantis UC5 | OTA or firmware | Not verified | OTA / dealer | No |
| Stellantis VP4R | None known for a car. The software takes the region from the car's country code, also in the USA build; no method to change it is described here | Measured in an emulator, not on a car | — | See [VP4R](../uconnect/vp3-vp4-vpr4-harman.md#vp4r) |
| GM IO6 / IOS | No known fix | — | — | No |
| Toyota Entune 3.0 | No known fix | — | — | No |
| Hyundai Gen5W | Unknown | — | — | No |
| Subaru Starlink Gen 3.0 High | One firmware for all markets; the market comes from the car. No known fix for a car | De-emphasis inferred | — | In an emulator only, see [Subaru](../platforms/subaru-starlink.md#fm-region) |

### Claims withdrawn

- "VPR4 is the only UC3-era unit with correct EU FM": no source. The unit meant, the VP4R, is a Panasonic radio with separate USA, Canada and Europe builds.
- "40.01.01_EU fixes FM" and similar EU builds in the version tables: no source.

### Other tools

JScan documents a [radio region conversion](https://jscan-docs.readthedocs.io/en/latest/general/radio.html) for Panasonic and Delphi radios in Stellantis cars, marked as work in progress. It says that the needs differ by year and model, and has a step for missing sound. It does not state the FM step that results.
