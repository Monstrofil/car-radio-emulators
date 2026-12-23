# Car Head Unit Research: 2014+ Models with WiFi/BT and US→EU Issues

## Summary of Affected Platforms

The following platforms have documented issues when US-spec vehicles are used in Europe:
incorrect FM tuning steps (200 kHz US vs 100 kHz EU), missing/broken RDS/DAB, incorrect
region codes, and absent wireless Android Auto.

---

## 1. Ford SYNC 3 (2016–2023)

### Hardware
| Component | Detail |
|-----------|--------|
| **SoC** | TI OMAP5432 — dual-core ARM Cortex-A15 @ 1.7 GHz |
| **OS** | QNX |
| **WiFi/BT** | TI WiLink 8Q (WiFi b/g/n/ac + BT 4.0 + GNSS) |
| **Storage** | eMMC flash |
| **Display** | FPD-Link III SerDes |
| **CAN** | Separate CPLD + MCU board (OMAP5 lacks CAN) |
| **FM Tuner** | In ACM (Audio Control Module), separate from APIM |
| **Debug** | UART console available; FORScan OBD-II for as-built data |

### US→EU Issues
- **FM steps**: US ACM tunes 200 kHz (odd tenths: 87.9, 88.1…). EU needs 100 kHz (or 50 kHz in Italy).
  Fix: Change ACM as-built parameter `727-04-01` region digit to `3` (Europe) via FORScan.
  Trade-off: **loses RDS**. Full RDS/DAB requires a European ACM part.
- **Wireless Android Auto**: Not natively supported on most SYNC 3 units (requires SYNC 4).
- **Region logos**: CyanLabs community has conversion guides for station logos.

### Firmware
- **Latest**: SYNC 3.4 (build ~23188 or 20282 depending on train)
- **Tool**: [CyanLabs Syn3 Updater](https://cyanlabs.net/) — downloads and prepares USB
- **Official**: Ford owner portal, but may not offer 3.4 for all models
- **Caution**: ESN-locked maps on MY20+ can brick if wrong version applied

---

## 2. Mazda Connect CMU (2014–2021, Gen 6)

### Hardware
| Component | Detail |
|-----------|--------|
| **SoC** | NXP (Freescale) i.MX6 — ARM Cortex-A9 |
| **OS** | Linux (Yocto-based, custom Mazda stack) |
| **WiFi/BT** | Unknown chip, 2.4 GHz b/g/n only (unconfirmed) |
| **Storage** | NAND flash (OS) + SPI NOR flash (bootloader: Spansion S25FL064A or Macronix MX25L6445E) |
| **CAN** | Separate VIP MCU for CAN/LIN |
| **Boot security** | HABv4 NOT enabled — no authentication between boot stages |
| **Debug** | UART serial console; USB update mechanism |

### US→EU Issues
- **FM tuner**: US and EU tuners are **physically different hardware**. US tunes 200 kHz odd steps.
  Flashing EU firmware on US CMU works for everything *except* FM radio.
  Region code change in XML config possible but doesn't fix tuner hardware.
- **Android Auto**: Requires correct firmware version + genuine AUX hub module.
  Parts must be installed in correct order or CarPlay/AA will never work.
- **Region codes**: NA_N, EU_N, 4A_N visible on touchscreen or via diagnostic code 53.

### Firmware
- **Gen 6 latest**: 74.00.324A (EU version adds CarPlay/AA)
- **Gen 7 latest**: 7230C1A-NA03_10022 (2024) or NA01_10014 (2025)
- **Source**: Mazda MGSS dealer portal; some files on community sites
- **Community**: [miatafy.com](https://miatafy.com/) has firmware region code documentation

---

## 3. VW MIB2 / MIB3 (2015–present)

### Hardware — MIB2
| Component | Detail |
|-----------|--------|
| **Main MCU** | TI Jacinto 5e (DRA623) — ARM Cortex-A8 + 2× Cortex-M3 |
| **HMI Processor** | NXP i.MX6 (graphics/UI) |
| **OS** | QNX (both processors) |
| **WiFi/BT** | Varies by variant |
| **CAN** | Integrated in Jacinto |

### Hardware — MIB3
| Component | Detail |
|-----------|--------|
| **SoC** | Renesas R-Car M3 — 4× Cortex-A53 + 2× Cortex-A57 |
| **RTOS core** | Cortex-R7 running CARCOM FreeRTOS |
| **Storage** | 64 GB eMMC |
| **OS** | Linux + FreeRTOS |

### US→EU Issues
- **FM**: Region coding via VCDS/OBD-LAP. US units tune 200 kHz.
  Coding change to EU region typically fixes FM steps.
- **DAB**: Requires DAB hardware module (not present on US units).
- **MIB3 updates**: USB updates no longer possible — must use online OTA service.

### Firmware
- **MIB2**: Software trains vary by hardware family (MST2, MHI2, etc.)
  Check "Installed SW Train Version" before updating. Latest ~MU1447 (2023 community patch)
- **MIB3**: Latest dealer level ~0890 (per 2026 NHTSA bulletin)
- **Tools**: [VAG-Coding.net](https://www.vag-coding.net/) has update guides
- **Caution**: Altered security levels block future OTA updates on MIB3

---

## 4. Stellantis Uconnect 4/5 (2015–present)

### Hardware — Uconnect 5
| Component | Detail |
|-----------|--------|
| **SoC** | Likely Qualcomm (Snapdragon S429/S439 — **unconfirmed**, from non-authoritative source) |
| **Performance** | 50K MIPS (Plus variant); 20K MIPS (base) |
| **RAM** | 6 GB |
| **Storage** | Up to 64 GB flash |
| **OS** | Android Automotive (unconfirmed) |

### US→EU Issues
- **FM**: Jeep Cherokee owner in Italy confirmed US firmware causes 200 kHz tuning.
  Region code change to "Europe" did NOT fix FM steps on some models.
  Some models require a European radio part entirely.
- **DAB**: Not present on US hardware.

### Firmware
- **Versions vary by model/year**: e.g., RAM 1500 → U35.26; Grand Cherokee → U33.43
- **Updates**: OTA (FOTA) or dealer tool (DealerCONNECT)
- **No public download portal** for owners

---

## 5. GM Intellilink / Google Built-In (2014–present)

### Hardware — Info 3.7/3.8 (current gen)
| Component | Detail |
|-----------|--------|
| **Main SoC** | Intel Atom x7-A3960 |
| **GPU** | Intel HD 500 |
| **VIP MCU** | Renesas TM52176 (RH850 family) — handles boot, CAN, power |
| **RAM** | 6 GB |
| **Storage** | 64 GB |
| **OS** | Green Hills INTEGRITY hypervisor + Android VM |

### US→EU Issues
- **FM**: US units tune 200 kHz. Region change possible via dealer tool.
- **Wireless Android Auto**: Built into Google Built-In system on newer models.

---

## 6. Hyundai/Kia Display Audio (2014–present)

### Hardware
| Component | Detail |
|-----------|--------|
| **Gen5 SoC** | Telechips TCC893X (ARM) |
| **ccNC SoC** | Possibly NVIDIA Tegra X2 (**unconfirmed**, NamuWiki only) |
| **OS** | Custom Linux-based (borrows Android framework) |
| **WiFi/BT** | Built-in on higher trims |

### US→EU Issues
- **Wireless Android Auto**: EU got wireless CarPlay/AA update in Oct 2023.
  US/Canada rollout was delayed. Gen2V Display Audio got wireless AA update June 2024.
- **FM**: No specific documentation found on US→EU FM issues.

### Firmware
- **Source**: [update.kia.com](https://update.kia.com/) and [update.hyundai.com](https://update.hyundai.com/)

---

## 7. Toyota Entune 3.0 / Audio Multimedia (2018–present)

### Hardware
| Component | Detail |
|-----------|--------|
| **SoC** | Renesas R-Car E2 (R8A7794) — ARM Cortex-A7 (Pioneer-built units) |
| **OS** | Linux (Yocto Project, kernel 3.10; not true AGL despite marketing) |
| **Manufacturers** | Pioneer (2019+), Panasonic (2016–2018) |

### US→EU Issues
- **Entune services**: Discontinued Oct 30, 2023.
- **FM**: No specific US→EU tuning documentation found.
- **Replacement**: Toyota Audio Multimedia (different hardware, newer platform).

---

## 8. Subaru Starlink (2016–present)

### Hardware
| Component | Detail |
|-----------|--------|
| **Gen 3 SoC** | NXP i.MX6 — ARM Cortex-A9 (Harman-built units, per serial boot log) |
| **OS** | QNX (Harman units) |
| **Suppliers** | Clarion, Fujitsu Ten/Denso Ten, Harman, Denso (varies by model/year) |

---

## 9. Honda Display Audio (2014–present)

### Hardware
| Component | Detail |
|-----------|--------|
| **Older SoC** | Renesas R8A77750 (SH-4A @ 400 MHz) with Alpine audio processor |
| **WiFi/BT module** | Alps UGKZ2-E06A combo module (recurs across Honda units) |
| **2023 Accord** | Cockpit Control Unit with WiFi 5, BT 5.1, GPS |

---

## 10. Nissan NissanConnect (2014–present)

### Hardware
| Component | Detail |
|-----------|--------|
| **Bosch unit SoC** | NXP i.MX6 Quad (MCIMX6QP6AVT8AB) |
| **WiFi/BT** | Separate NXP SoC (model unspecified) |
| **RAM/Flash** | Micron (3 of 4 packages) |
| **Newer units** | Possibly Qualcomm SA8155P (**unconfirmed**) |

---

## FM Tuner Chips (Common Across Platforms)

| Chip | Vendor | Bands | Notes |
|------|--------|-------|-------|
| **TEF6686HN** | NXP | AM (LW/MW/SW) + FM 65–108 MHz | Single-chip, AEC-Q100 qualified |
| **TEF6688** | NXP | Same + HD Radio/DRM (with SAF356x/360x coprocessor) | Digital radio capable |
| **TEF664x** | NXP | Lower-cost variant | Older generation |
| **Si4735** | Silicon Labs | AM/FM/SW | Popular in aftermarket; automotive use unclear |

The NXP TEF668x family covers the full worldwide FM range (65–108 MHz), so the 200 kHz vs 100 kHz
step limitation is typically a **software/configuration** issue, not a hardware one — the tuner IC
itself can do either stepping.

---

## Key Findings for Emulator Development

1. **Most common SoC families**: NXP i.MX6 (Mazda, VW MIB2, Subaru, Nissan), TI OMAP5 (Ford),
   Renesas R-Car (VW MIB3, Toyota, Honda), Intel Atom (GM), TI Jacinto (VW MIB2)

2. **Most common OS**: QNX (Ford, VW MIB2, Subaru), Linux (Mazda, VW MIB3, Toyota, Hyundai/Kia),
   Android/Green Hills (GM, Stellantis)

3. **FM tuning is software-controlled** on most platforms — the NXP TEF668x tuner supports
   worldwide bands. Region is set via:
   - As-built data (Ford: FORScan)
   - VCDS coding (VW)
   - Config XML (Mazda)
   - Dealer tool (GM, Stellantis, Toyota)

4. **Wireless Android Auto requires**:
   - WiFi hardware (5 GHz preferred)
   - Software support in head unit firmware
   - Many 2014–2019 units lack wireless AA entirely

5. **Best emulator targets** (most documentation, open communities):
   - Ford SYNC 3 (CyanLabs community, FORScan, QNX on OMAP5)
   - Mazda Connect CMU (Linux-based, open boot chain, miatafy.com community)
   - VW MIB2 (Hackaday RE project, VCDS tooling)
