# Uconnect VP4R Firmware (Panasonic / QNX)

## Platform

| Property | Value |
|----------|-------|
| Head Unit | Panasonic VP4R (8.4"; "Uconnect 4C NAV" is unverified) |
| SoC | TI DRA74x (Jacinto 6), dual Cortex-A15, SGX544 (firmware: `startup-dra74x-vp4-4s`) |
| OS | QNX Neutrino 6.6 (firmware: boot message) |
| Boot Micro | Renesas RH850 |
| eMMC | 32GB (31,268,536,320 bytes raw) |
| Display | 8.4" 1024×768 (firmware: `graphics.conf`) |
| Bluetooth / WiFi | Qualcomm ROME family, QCA6174 class (firmware: `devc-seromap_hci-qcabt`, `devnp-qcwlan-j6`) |
| FM Tuner | Not verified |
| Vehicles | 2017-2022 Chrysler, Dodge, Jeep, Ram |
| Signing | RSA-2048, SHA-256 (FCA_MPK2_ROOTCA_V2) |
| Sales Codes | Not verified ("VPR4, VP4" had no source); see [VP4R](../uconnect/vp3-vp4-vpr4-harman.md#vp4r--84-inch-panasonic-with-navigation) |

## Firmware Versions (from Internet Archive)

All firmware sourced from [archive.org/details/uconnect-vp4r-firmware-index](https://archive.org/details/uconnect-vp4r-firmware-index).

### USA

| Version | Date | Train | Size | Archive.org ID |
|---------|------|-------|------|----------------|
| QR40.1 | 2022-08-21 | ASO 8.4 | ~1.1GB | `uconnect-vp4r-update-usa-aso-8-4-qr-40-1-0-20220821-q0j0` |
| QR39.6 | 2021-04-05 | ASO 8.4 | ~1.1GB | `uconnect-vp4r-update-usa-aso-8-4-qr-39-6-0-20210405-q0h4` |
| QR39.5 | 2021-02-01 | ASO 8.4 | ~1.1GB | `uconnect-vp4r-update-usa-aso-8-4-qr-39-5-0-20210201-q0h0` |
| MR28.3 | 2019-03-14 | ASO 8.4 | ~1.0GB | `uconnect-vp4r-update-usa-aso-8-4-mr-28-3-0-20190314-m0g3` |
| ER18.14 | 2017-09-08 | ER | ~0.5GB | `uconnect-vp4r-update-usa-er-18-14-0-20170908-e06w` |

### Europe

| Version | Date | Train | Archive.org ID |
|---------|------|-------|----------------|
| QR39.5 | 2021-02-01 | ASO 8.4 | `uconnect-vp4r-update-europe-aso-8-4-qr-39-5-0-20210201-q0h0` |
| QR39.5 | 2021-02-01 | SBX 8.4 | `uconnect-vp4r-update-europe-sbx-8-4-qr-39-5-0-20210201-q0h0` |

### Canada

| Version | Date | Train | Archive.org ID |
|---------|------|-------|----------------|
| QR40.1 | 2022-08-21 | ASO 8.4 | `uconnect-vp4r-update-canada-aso-8-4-qr-40-1-0-20220821-q0j0` |
| QR40.1 | 2022-08-21 | SBX 12.1 | `uconnect-vp4r-update-canada-sbx-12-1-pr-40-1-0-20220821-p0j0` |

## eMMC Dumps (Sanitized)

Full raw eMMC images for reverse engineering. Unit data, logs, voice/TTS, and map partitions are zeroed.

| Region | Version | Compressed | Archive.org ID |
|--------|---------|------------|----------------|
| USA | QR39.5 | 1.4GB (.img.xz) | `uconnect-vp4r-emmc-usa-qr39.5-sanitized` |
| Europe | QR39.2 | 899MB (.img.xz) | `uconnect-vp4r-emmc-europe-qr39.2-sanitized` |

### eMMC Partition Layout (from README)

```
Partition  Offset         Size          Mount / Content
p04_08     4457512960     1048559616    /datastore (unit data, paired devices) [ZEROED]
p04_09     5506088960     3221209088    diagnostic archive (logs) [ZEROED]
p04_10     8727314432     2621423616    voice recognition / TTS data [ZEROED]
p04_12     11663327232    314556416     AR7/RH850 logs [ZEROED]
p04_13     11977900032    18874351616   maps and content [ZEROED]
```

## Update Package Structure

Each firmware update is a `VP4R_Update/` folder containing:

| File | Size (QR40.1 USA) | Content |
|------|-------------------|---------|
| `encrypted_app.tar.gz` | 317.5MB | Main QNX application |
| `encrypted_natp.tar.gz` | 437.8MB | Navigation + TP data |
| `encrypted_hmi.tar.gz` | 139.0MB | HMI / UI resources |
| `encrypted_cellmodem.tar.gz` | 133.3MB | Cellular modem firmware |
| `encrypted_flash.tar.gz` | 71.2MB | QNX kernel + OS flash |
| `encrypted_j6installer.tar.gz` | 18.9MB | TI Jacinto J6 installer |
| `encrypted_nor.tar.gz` | 3.7MB | NOR flash image |
| `encrypted_sdars.tar.gz` | 1.6MB | SiriusXM / SDARS |
| `encrypted_bm_app.tar.gz` | 0.6MB | RH850 boot micro app |
| `encrypted_bm_flash.tar.gz` | 0.2MB | RH850 boot micro flashloader |
| `encrypted_audio_dsp.tar.gz` | 0.4MB | Audio DSP firmware |
| `publickeycert.pem` | 1KB | RSA-2048 signing certificate |
| `ss_pasa_usb.metadata` | ~4KB | XML manifest with AES IVs + SHA-256 hashes |

### Signing Certificate

```
Issuer:  FCA US LLC / FCA_MPK2_ROOTCA_V2 (Auburn Hills, MI)
Subject: VP4R_FW_Signing
Key:     RSA 2048-bit
Valid:   2015-07-01 to 2048-04-23
```

### Metadata Format (ss_pasa_usb.metadata)

XML with per-segment entries containing:
- `ImageName`: Full version string (e.g., `USA-ASO-8.4-QR-40.1.0-20220821-Q0J0.bin`)
- `UpdateType`: `FULL_UPDATE`
- `BUILD_INFO`: Model (ASO), display size (8.4), area code (USA), connected/navi status
- Per-ECU segments with AES IV, SHA-256 hash, start/end addresses

## Local Files

Downloaded to `emu/uconnect/VP4R_QR40.1_USA/`:

```
VP4R_QR40.1_USA/
├── SHA256SUMS
├── ss_pasa_usb.metadata
├── publickeycert.pem
└── VP4R_Update/
    ├── encrypted_app.tar.gz        (318MB)
    ├── encrypted_audio_dsp.tar.gz  (384KB)
    ├── encrypted_bm_app.tar.gz     (614KB)
    ├── encrypted_flash.tar.gz      (71MB)
    ├── encrypted_hmi.tar.gz        (139MB)
    └── encrypted_nor.tar.gz        (3.7MB)
```
