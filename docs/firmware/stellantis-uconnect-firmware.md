# Stellantis Uconnect — Firmware Updates

## Uconnect 5 (UC5) — Latest: U33.43

### TSB 08-067-25 (March 15, 2025)

| Item | Value |
|------|-------|
| Target version | **U33.43** |
| Applies to | 2024 Jeep Wrangler (JL), 2024 Jeep Gladiator (JT) |
| Radio | Uconnect 5 Nav W 12.3" Display (Sales Code **UQX**) |
| Update method | USB flash drive |
| USB requirements | 8GB+ FAT32, single update per drive |
| Labor time | 0.5h (create USB) + 0.6h (perform update) |

### Symptoms Fixed by U33.43

- Unable to select Turn-by-Turn Navigation
- Blank Performance Pages
- Android Auto voice recognition inoperative
- Media tuner delayed
- Charge Schedule not accepting updates via phone
- Ambient light inoperative
- IPC map inoperative
- Media Widget blank
- Navigation map black
- Off-Road Pages inoperative
- Incorrect song title (CarPlay only)
- Radio display switching from Media to Home
- Ghost touch on Navigation screen
- Widgets missing
- New User Profile doesn't load

### Download

**Dealer-only** via DealerCONNECT → Uconnect Command Center → Dealer Software Downloads.

Community-sourced firmware has been found on enthusiast forums:

| Version | File | Source |
|---------|------|--------|
| T27.46 (MY22-23/24) | `UCONNECT_R1HIGH_T27.46_MY22-23DT_MY22-24HDCC.zip` (2.2 GB) | [5thgenrams.com](https://5thgenrams.com/community/threads/new-uconnect-firmware-31-42.63025/) |

### UC5 Firmware Structure (T27.46 analyzed)

| Item | Value |
|------|-------|
| Platform | Harman FCA DV2 (from the package metadata; the SoC is not named, "SA8155P" is unverified) |
| OS | Android 8.1.0 (Oreo) |
| Build | `FCA-MY23.T27.46-PROD` |
| Update scheme | A/B (seamless) |
| Signing | S/MIME + RSA per-partition |
| Encryption | AES with RSA-wrapped per-part keys |
| Install time | ~800 seconds estimated |

**Partitions:**

| Payload | Type | Size | Description |
|---------|------|------|-------------|
| `payload.bin` | SOC/APP | 1.50 GB | Main Android system (boot, system, vendor) |
| `resources_payload.bin` | RESOURCE | 751 MB | Maps, media, TTS resources |
| `sam_payload.bin` | SAM | 1 MB | Secure Access Module firmware |
| `peripherals_upd_pkg.zip` | PERIPHERALS | 13 MB | MCU/DSP/tuner peripheral firmware |

**Key Android HALs (names from vendor_manifest.xml; the descriptions are interpretation):**
- `android.hardware.broadcastradio` — FM/AM/DAB/SXM tuner
- `android.hardware.bluetooth` — Bluetooth (chip not named)
- `android.hardware.wifi` / `wifi.supplicant` — WiFi (chip not named)
- `android.hardware.automotive.vehicle` — CAN bus vehicle interface
- `android.hardware.automotive.evs` — surround view cameras
- `android.hardware.gnss` — GPS/GLONASS
- `android.hardware.camera.provider` — cabin camera
- `vendor.harman.hardware.tuner` — Harman-specific tuner control
- `vendor.harman.hardware.iap2` — Apple CarPlay (iAP2 protocol)
- `vendor.harman.hardware.carentertainment` — media/entertainment manager
- `vendor.harman.hardware.ClusterHal` — instrument cluster display
- `vendor.harman.hardware.etcdsrc` — DSRC / V2X communications
- `vendor.harman.fca.hardware.diagnostics` — OBD diagnostics
- `vendor.harman.fca.hardware.tbm` — telematics (TBM) module

---

## Uconnect 4 (UC4) — Latest: 23.04.17.01

### TSB 08-038-24 Rev. A (November 23, 2024)

| Item | Value |
|------|-------|
| Target version | **23.04.17.01** |
| Applies to | 2019–2023 Jeep Renegade (BV) |
| Radio sales codes | **UGG, ULG, UJG, UMG** (7" display), **UGM, UJM** (8.4" display), **UCG, UAG** (7" display) |
| Market | NA (North America) + other markets |
| Update method | USB flash drive |
| USB requirements | 8GB FAT32 |
| Labor time | 0.5h (create USB) + 0.4h (perform update) |

### Symptoms Fixed

- Sporadic Electronic Parking Brake (EPB) setting lost
- Sporadic Rearview Camera image active while driving forward (non-NA markets)
- Sporadic wireless disconnects while TomTom services + native nav + wireless music streaming

### USB Update Procedure

1. Install battery charger (13.2–13.5V during flash)
2. Create USB: download firmware from DealerCONNECT Uconnect site
3. Format 8GB USB as FAT32, copy update file
4. Turn ignition ON, wait for radio to boot
5. Insert USB into media USB port
6. Screen shows "Available System Update" → press **Update Now**
7. Accept Software License Agreement
8. Update progress shown → ~15-25 minutes
9. When "Update successful" appears, remove USB
10. Re-insert USB to verify: both "Current" and "Update" should show **23.04.17.01**
11. Press Cancel, remove USB
12. Perform "Restore Apps" via Settings menu

### Download

**Dealer-only** via DealerCONNECT → Uconnect Command Center.

---

## Uconnect 3/3C (VP3/VP4)

### No TSB — End of Life

The latest version is not verified. The newest one examined for the VP4 is **18.45.01** (North America, built 2019-09). The former entries 40.01.01 (US) and 40.01.01_EU ("100kHz FM step") have no source; QR40.1 is a version of the [VP4R](uconnect-vp4r-firmware.md), a different radio.

### AlfaOBD Alternative (Region Coding Only)

For VP3/VP4, AlfaOBD can change BodyComputer → ECUConfig 3 → Country of Destination without a full firmware flash. **Warning:** on a US VP4 this change alone stops the tuner software, because the unit's factory market code no longer agrees with it (measured in an emulator, not on a car). A user reports silent FM after such a change, radio model unclear. Changing vehicle configuration can also have legal and safety effects. See [VP3/VP4 docs](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue).

---

## Summary: Where to Get Firmware

| Generation | Latest Version | Public Download? | How to Get |
|------------|---------------|------------------|------------|
| UC5 (UBD/UBL/UBN/UBQ/UQX) | U33.43 | Community | Dealer (DealerCONNECT), OTA, or community forums |
| UC4 (UAG/UAS/UAQ/etc.) | 23.04.17.01 | No | Dealer (DealerCONNECT) |
| UC3C (VP3/VP4) | Not verified (18.45.01 examined) | No | Dealer or aftermarket |
| UC3 (VP2/RE2/RB5) | Varies | No | Dealer |

### Sources

- [NHTSA TSB 08-067-25 (UC5 U33.43)](https://static.nhtsa.gov/odi/tsbs/2025/MC-11015656-0001.pdf)
- [NHTSA TSB 08-038-24 Rev A (UC4 23.04.17.01)](https://static.nhtsa.gov/odi/tsbs/2024/MC-11010779-0001.pdf)
- [iFixit: Fiat 500 Uconnect 5" firmware upgrade](https://www.ifixit.com/Guide/How+to+Upgrade+the+Fiat+500+Uconnect+5-Inch+Firmware/141498)
