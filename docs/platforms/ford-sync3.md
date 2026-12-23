# Ford SYNC 3

**Sources.** "Firmware" means the boot loader, start scripts, drivers and configuration of the Ford package NU5T-14G381-AE (SYNC 3.4 build 26057). No board was opened. *Not verified* means that nothing reliable was found.

## Variants

The hardware variants are model-year generations of the APIM (the SYNC 3 computer). "3.4" is a software version, not a hardware version; earlier versions of this page used it, and "2.0", as names of two APIMs.

| Spec | Value | Source |
|------|-------|--------|
| Manufacturer | Panasonic | firmware: board name `Pasa-Ford-Sync3` |
| SoC | TI OMAP5432 (not a DRA7xx) | firmware: startup program, OMAP5 drivers, `graphics/omap5430ES2_0` |
| Architecture | Dual ARM Cortex-A15; 1.5 GHz in the variants marked so, 1.0 GHz reported at boot for a MY17 non-navigation variant | firmware: variant table of the boot loader, startup output in the emulator |
| GPU | PowerVR SGX544, plus a Vivante 2D core | part of the SoC; firmware: PowerVR and `vivante-omap5430` drivers |
| OS | QNX 6.5.0 | firmware: boot image |
| Storage | eMMC, 8, 16, 32 or 64 GB | firmware: variant table |
| RAM | 1 or 2 GB | firmware: variant table |
| Display | 8-inch module: 800x480. Other modules (6, 10 inch, also portrait) are supported, sizes not verified | firmware: picture size set by the stock driver in the emulator, touch configurations `SDM6`, `SDM8`, `SDM10` |
| FM Tuner | Not in the APIM. The tuner is in a separate audio unit (ACM) on the car's CAN bus; chip not verified | firmware: tuner requests and ACM status go over CAN (`VS_CANShadow`) |
| Bluetooth | TI WiLink 8 (WL1873) | firmware: Bluetooth scripts `WL1873_*.bts`; BT version not verified |
| WiFi | TI WiLink 8 (WL18xx), 2.4 GHz and 5 GHz configurations, WiFi Direct configuration present | firmware: `devnp-ti18xx_omap5`, `tiwlan_18xx_*.ini`, `p2p_ti18xx.conf`; whether 5 GHz is fitted on every unit is not verified |
| Wireless AA | **No** | Ford support describes a USB cable for SYNC 3 and wireless use for SYNC 4 ([FAQ](https://www.ford.com/support/how-tos/sync/getting-started-with-sync/android-auto-frequently-asked-questions/), read as a search extract, the page refused direct access) |

Variants in the boot loader's table:

| Generation | Without navigation (RAM/eMMC) | With navigation (RAM/eMMC) |
|------------|-------------------------------|----------------------------|
| MY16 | 1GB/8GB, 1GB/16GB, 2GB/8GB | 2GB/32GB, 2GB/64GB |
| MY17 | 1GB/8GB, 1GB/16GB | 2GB/32GB, 2GB/64GB |
| MY18.5 | 1GB/16GB, 2GB/16GB | 2GB/32GB, 2GB/64GB |

## Models Affected (unverified)

- Ford Focus 2016-2018
- Ford Fusion 2016-2020
- Ford Escape 2017-2019
- Ford Edge 2016-2020
- Ford Explorer 2016-2020
- Ford Mustang 2016-2020
- Ford F-150 2016-2020
- Ford Ranger 2019-2020
- Lincoln MKZ/Continental 2017-2020

## FM Region Fix

**Tool:** FORScan
**Reliability:** not verified. No test and no source for the FM result was found.

What is sourced: a [CyanLabs guide](https://community.cyanlabs.net/t/installation-of-row-nng-maps-on-na-32gb-sync-3-apim/3817) (written for map installation, it does not mention FM) names two fields:

| Module | Block | Field |
|--------|-------|-------|
| APIM (7D0) | 7D0-02-01 | Country code |
| ACM (727) | 727-04-01 | Tuner region: 0 North America, 1 GCC, 2 Japan, 3 Europe, 4 Asia Pacific |

Since the tuner is in the ACM, the ACM field is the likely one for the FM step. The former instruction here, to change only 7D0-02-01 and get 100 kHz steps, 50 µs and RDS, is unverified. An earlier research note (since removed) says that the ACM change loses RDS; that has no source either. Save the as-built data before any change.

**Alternative:** flashing EU firmware with Syn3 Updater. That this changes FM is unverified: the APIM firmware does not contain the tuner.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| SYNC3-FM-001 | High | US FM odd-only frequencies (200kHz step) | Unverified: tuner region in the ACM (FORScan) |
| SYNC3-WAA-001 | Medium | No wireless AA | Use external dongle |

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| 3.4.26057 | Not stated | 2026-02 (build date) | Examined; source: `Version.inf` |
| 3.0.19205 | US | 2016-01 | Early SYNC 3 |
| 3.4.20196 | US | 2020-01 | "Adds wireless AA" was claimed here; no source, see above |
| 3.4.21194 | US | 2021-06 | Not the final build (26057 is later) |
| 3.4.21194_EU | EU | 2021-06 | "Fixes FM" unverified |

All rows but the first are unverified.

Sources: [ford.com/support](https://www.ford.com/support/), [CyanLabs](https://cyanlabs.net/)
