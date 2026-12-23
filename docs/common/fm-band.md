# FM Band: US vs EU Differences

## Frequency Grids

| Region | Range | Step | Total Frequencies | De-emphasis | RDS Standard |
|--------|-------|------|-------------------|-------------|--------------|
| US | 87.9–107.9 MHz | 200 kHz | 101 | 75 µs | RBDS |
| EU | 87.5–108.0 MHz | 100 kHz | 206 | 50 µs | RDS |
| Japan | 76.0–95.0 MHz | 100 kHz | 191 | 50 µs | — |

## The Core Problem

A US-spec radio tunes in 200 kHz steps starting at 87.9 MHz. An EU radio tunes in 100 kHz steps starting at 87.5 MHz. Of the 206 EU frequencies, **only 101 overlap** with the US grid — the remaining **105 EU frequencies are unreachable** on a US radio without modification.

### Why This Matters

- Moving a US-spec car to Europe = missing over half the FM stations
- De-emphasis mismatch (75µs vs 50µs) causes audible treble distortion even on reachable frequencies
- RBDS vs RDS: some station metadata won't decode correctly

### Sample Unreachable EU Frequencies

87.5, 87.6, 87.7, 87.8, 88.0, 88.2, 88.4, 88.6, 88.8, 89.0, 89.2, 89.4, 89.6, 89.8, 90.0, 90.2, 90.4, 90.6, 90.8, 91.0, 91.2, 91.4, 91.6, 91.8, 92.0 ...

(every even-tenth MHz from 87.5–108.0 that doesn't land on a US odd-tenth)

## Hardware Reality

Most modern tuner chips (NXP TEF668x, Silicon Labs Si4769) support the full 65–108 MHz range worldwide. The 200 kHz vs 100 kHz step is **purely a software/configuration issue**, not a hardware limitation.

**Exception:** Mazda Connect CMU v1 — the tuner board (TAU) itself differs between US and EU regions. Software-only fix is not enough; physical TAU swap required.

## Fix Methods by Platform

| Platform | Fix Method | Reliable? | Tool |
|----------|------------|-----------|------|
| Ford SYNC 3 | APIM As-Built data change | Yes | FORScan |
| Mazda CMU v1 | TAU hardware swap + software | Partial | MZD-AIO-TI |
| Mazda CMU v2 | Software region config | Yes | Dealer tool |
| VW MIB2/MIB3 | Region coding | Yes | ODIS / VCP |
| Stellantis UC3/UC3C | Country of Destination coding | **No** — audio may go silent | AlfaOBD |
| Stellantis UC4 | Firmware flash | Yes | Dealer / firmware |
| Stellantis UC5 | OTA or firmware | Yes | OTA / dealer |
| Stellantis VPR4 | Already EU-configured | N/A | — |
| GM IO6 / IOS | No known fix | — | — |
| Toyota Entune 3.0 | No known fix | — | — |
| Hyundai Gen5W | Unknown | — | — |
| Subaru Starlink | Closed system, no known fix | — | — |
