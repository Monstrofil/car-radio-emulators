# Ford SYNC 3 — Firmware Downloads

## Latest Version: SYNC 3.4

### Official Tool: Syn3 Updater (CyanLabs)

The community-standard tool for SYNC 3 firmware updates, including cross-region flashing.

| Item | Value |
|------|-------|
| Current version | **Syn3 Updater 3.0.3** (November 13, 2026) |
| License | GPL v3 |
| Requirements | Windows 10+, macOS 15+, Linux |
| Supports | All SYNC 3 regions, NAV and non-NAV units |

### Download Links (GitHub releases)

| Platform | URL |
|----------|-----|
| Windows x64 | https://github.com/cyanlabs/Syn3Updater/releases/download/3.0.3.0/Syn3Updater-3.0.3-win-x64.zip |
| Windows ARM64 | https://github.com/cyanlabs/Syn3Updater/releases/download/3.0.3.0/Syn3Updater-3.0.3-win-arm64.zip |
| macOS ARM64 | https://github.com/cyanlabs/Syn3Updater/releases/download/3.0.3.0/Syn3Updater-3.0.3-macos-arm64.dmg |
| macOS x64 | https://github.com/cyanlabs/Syn3Updater/releases/download/3.0.3.0/Syn3Updater-3.0.3-macos-x64.dmg |
| Linux | .deb, .rpm, .pkg.tar.zst, .tar.gz — see [GitHub releases](https://github.com/cyanlabs/Syn3Updater/releases/tag/3.0.3.0) |
| Checksums | https://github.com/cyanlabs/Syn3Updater/releases/download/3.0.3.0/SHA256SUMS |

### How It Works

1. Download and run Syn3 Updater
2. Enter your VIN or select your vehicle manually
3. Tool detects current firmware version and APIM type (NAV/non-NAV)
4. Choose target region and firmware version
5. Tool downloads firmware packages and creates a USB drive
6. Insert USB into the car's USB port and follow on-screen instructions

### Install Modes

- **AutoInstall** — standard update to latest version
- **Reformat** — clean install (fixes corrupted systems)
- **Downgrade** — roll back to earlier version

### Cross-Region (US→EU) for FM Fix

The tool says "Supports all regions" and lets you "Choose your region, release and maps." The software database at https://cyanlabs.net/fhub/sync3/sw-db/ lists packages by region. **Unverified:** that this changes the FM band. The tuner is in the ACM, not in the APIM that this firmware runs on, and the claim "most reliable FM region change on any platform" had no source. See [Ford SYNC 3](../platforms/ford-sync3.md#fm-three-separate-settings).

### Documentation

- Tutorials: https://cyanlabs.net/tutorials/sync-3-automated-method-update-to-3-4/
- Docs: https://cyanlabs.net/docs/syn3updater/
- Software database: https://cyanlabs.net/fhub/sync3/sw-db/

## Direct Firmware Downloads (Ford IVSU Server)

Official Ford firmware packages are hosted on `ivsu.binaries.ford.com`. These are the same
files that the Syn3 Updater downloads automatically.

### Official Full Packages

| Build | URL | Size |
|-------|-----|------|
| 3.4.20136 | https://ivsu.binaries.ford.com/owner-package/7773052909818975042/SYNC3_2807651462_Update.zip | — |
| 3.4.21194 | https://ivsu.binaries.ford.com/owner-package/12381518037/SYNC3_1670612701_Update.zip | 1.7 GB |
| 3.4.22200 | https://ivsu.binaries.ford.com/owner-package/9296981635/NU5T-14G381-AA.zip | 2.4 GB |

### App Firmware Components

| Build | URL | Notes |
|-------|-----|-------|
| 3.4.23188 | https://ivsu.binaries.ford.com/swparts/NU5T-14G381-AD_1689364279000.TAR.GZ | Stable |
| 3.4.26057 | https://ivsu.binaries.ford.com/swparts/NU5T-14G381-AE_1778770590000.TAR.GZ | May 2026, latest |

### Voice / Logo Components (Build 26057)

| Component | URL |
|-----------|-----|
| System Voice | https://ivsu.binaries.ford.com/swparts/5U5T-14G391-AT_1660763323000.TAR.GZ |
| GraceNote | https://ivsu.binaries.ford.com/swparts/4U5T-14G423-AC_1615425645000.TAR.GZ |
| SXM/DAB/FM logos | https://ivsu.binaries.ford.com/swparts/1U5T-14G658-AH_1644006443000.TAR.GZ |

### Firmware Structure

Each `.TAR.GZ` app package extracts to:
- **MLO** — TI OMAP5432 first-stage bootloader (23 KB)
- **QNX-IFS** — QNX Image Filesystem / OS kernel (3.3 MB)
- **apps.tar.gz** → **apps.img** — QNX6 Power-safe filesystem containing the full SYNC 3 application suite (870 MB)
- **Version.der** — Signed version certificate

Apps include: `AudioDriver`, `BT_Service`, `HMI_AL`, `MM_MediaService`, `MM_ProjectionService` (AA/CP),
`NET_AAP_Service` (Android Auto Protocol), `FM_DispatchAndRouting`, `NAV_*` (navigation), and
the full Ford HMI with QML UI, fonts, keyboards, language bundles.

The package contains region and market property files for the user interface. Which region applies is as-built data; the tuner region is a field of the ACM ([CyanLabs guide](https://community.cyanlabs.net/t/installation-of-row-nng-maps-on-na-32gb-sync-3-apim/3817)).

### Sources

- [CyanLabs homepage](https://cyanlabs.net/)
- [Syn3 Updater application page](https://cyanlabs.net/applications/syn3updater/)
- [GitHub releases](https://github.com/cyanlabs/Syn3Updater/releases/tag/3.0.3.0)
- [my-ford-focus.de download links](https://my-ford-focus.de/en/sync-download-links-2/) — community-maintained link list
