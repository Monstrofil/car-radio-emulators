# Volkswagen Infotainment Firmware

## Platforms Found

### VW Up! Radio (MEN2 / LG)

| Property | Value |
|----------|-------|
| Platform | MEN2 (Main Entertainment Unit 2) |
| Manufacturer | LG Electronics |
| Train | MEN2_WW_VWPQm_P2210L |
| Latest Version | 7500 |
| Part Number | 3G0919360SK |
| Region | Europe (facelift Up!) |
| Source | [archive.org/details/vwup7500](https://archive.org/details/vwup7500) |

#### Firmware Structure

The update is an SD card image with this layout:

```
3G0919360SK/
├── metainfo2.txt              -- INI-format manifest with checksums
├── script/
│   └── finalUpdateScript.sh   -- Post-update script
├── BT/                        -- Bluetooth module
│   ├── preUpdateScript.sh
│   ├── postUpdateScript.sh
│   └── BT/019/default/
│       └── bt.bin             (1.2MB, v3140)
├── MU/                        -- Main Unit
│   ├── CPU/019/default/
│   │   ├── mu_cpu_app.bin     (40MB, v7500) -- main CPU application
│   │   ├── nandboot.bin       (17KB) -- NAND bootloader
│   │   └── nandboot2.bin      (15KB) -- secondary bootloader
│   ├── DAB/019/default/
│   │   └── dab_app.bin        (593KB, v0828) -- DAB radio app
│   ├── PIC/019/default/
│   │   └── pic_app.bin        (766KB, v7500) -- PIC microcontroller
│   └── TNR/019/default/
│       └── tnrref.csv         -- tuner reference (part number mapping)
└── ENGECU/                    -- Engineering ECU
    └── ENGECU/019/default/
        └── EngineeringECU.txt -- engineering sample config
```

Region variants: 019, 038, 058, 059, 068, 069, 070, 080 (all share same binaries via links in metainfo2.txt)

#### Signing

Each section in `metainfo2.txt` has SHA-1 checksums (`Checksum` field).
Global signatures are 128-bit MD5 hashes (`signature1` through `signature8`).

#### Installation

Extract to FAT32-formatted SD card root, insert into head unit.

### VW MIB2 Standard (Technisat/Preh)

No firmware files could be downloaded directly. All known sources:
- **mibvault.com**: Behind Vercel security checkpoint (rate-limited, requires JS)
- **mibsolution.one**: Intermittent availability, users report Error 1033
- **mib-helper.com**: Does not host firmware ("We are not hosting firmwares"), links to mibvault.com

#### Known Firmware Trains

| Train | Description | MU Version |
|-------|-------------|------------|
| MST2_EU_VW_PQ_P0480T | VW Composition / Discover Media, Production | 0480 |
| MST2_EU_VW_PQ_R0604T | Latest possible update | 0604 |

#### RSDB (Radio Station Database)

Downloaded: `emu/vw/MIB2/MQB2_Europe_RSDB_v1.10.52.zip` (4KB compressed)
Source: [phonostar.de](https://www.phonostar.de/download/vw/MQB2_Europe_v1.10.52.zip) (97MB expected, got 4KB — may be redirect/error)

#### Community Tools

- [mib-std2-pq-zr-toolbox](https://github.com/olli991/mib-std2-pq-zr-toolbox) — MIB2 Standard PQ/ZR toolbox
- [M.I.B._More-Incredible-Bash](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash) — Advanced MIB2 toolbox
- [jilleb/mib2-toolbox](https://github.com/jilleb/mib2-toolbox) — MIB2 HIGH toolbox

### VW MIB3 (LG)

| Property | Value |
|----------|-------|
| Platform | MOI3 (LG-manufactured) |
| Latest Version | R9690L (MU1969) |
| Train | MOI3_EU_VW |
| Source | [archive.org/details/20250106_20250106_0443](https://archive.org/details/20250106_20250106_0443) |
| Note | Archive.org item has guide only, no firmware files hosted |

Normally delivered via OTA (Car-Net). Sideload guide available at the archive.org link.

### VW RNS-510 (Legacy)

| Item | Version | Archive.org ID |
|------|---------|----------------|
| RNS-510 Map V17 | 8557 | `west-europe-map-8557-rns-510` |
| RNS-510 SW | 4366 | `rns-510-4366` |
| RNS-510 MOD C 14 | 6276 | `rns-510-6276-mod-c-14` |

## Local Files

```
emu/vw/MIB2/
├── MQB2_Europe_RSDB_v1.10.52.zip     (4KB)
├── VW_Up_7500_MEN2_WW_VWPQm_P2210L.zip (29MB)
└── VW_Up_7500/
    └── 3G0919360SK/                   (44MB extracted)
        ├── metainfo2.txt
        ├── BT/, MU/, ENGECU/, script/
        └── (see structure above)
```
