# Mazda Connect CMU v1 — Firmware Downloads

## Latest Version: 74.00.324A (NA N)

This is the **final free firmware update** for 1st-gen Mazda Connect (CMU v1). Fixes echoey calls, BT pairing, startup freezes, and backup camera issues.

## Direct Download (Mazda's S3 server)

### One-File Update (OS 55.00.650 through 73.x)

| Item | Value |
|------|-------|
| File name | `cmu150_NA_74.00.324A_update.up` |
| Download URL | https://s3.amazonaws.com/tsd.mazdausa.com/MAZDA_CONNECT/cmu150_NA_74.00.324A_update.up |
| File size | 1,003,179,676 bytes (~1 GB) |
| SHA-256 | `ffd04e2c8cfaf77388aacde0f9c1cddc17cb6b7f02d7caa2fe6ad39c0f40e787` |

### Three-File Update (OS 29.00.001 through 55.00.600)

Must install v70 intermediate first, then v74.

**Step 1: v70 failsafe**

| Item | Value |
|------|-------|
| File name | `cmu150_NA_70.00.100A_failsafe.up` |
| File size | 7,088,769 bytes (~7 MB) |
| SHA-256 | `ef9964509d81d47c1fcae35748096fe7021a9ea15b670acf5675a48679ddbccf` |

**Step 2: v70 reinstall**

| Item | Value |
|------|-------|
| File name | `cmu150_NA_70.00.100A_reinstall.up` |
| File size | 925,592,239 bytes (~925 MB) |
| SHA-256 | `5938019df7e333447c7bf60aa8f6a7e7f9cd50d6eeb7b6e33605800b85bd4ad0` |

**Step 3: v74 update** (use the one-file download above, on a freshly formatted USB)

Download URL pattern: `https://s3.amazonaws.com/tsd.mazdausa.com/MAZDA_CONNECT/<filename>`

## Verify Checksum

```bash
# Linux
sha256sum ~/Downloads/cmu150_NA_74.00.324A_update.up

# macOS
shasum -a 256 ~/Downloads/cmu150_NA_74.00.324A_update.up

# Windows PowerShell
Get-FileHash "$HOME\Downloads\cmu150_NA_74.00.324A_update.up" -Algorithm SHA256
```

If the hash doesn't match, delete and re-download.

## USB Preparation

1. **Drive:** empty 4–16 GB USB-A, preferably USB 2.0
2. **Format:** FAT32 with MBR partition table (not exFAT, not NTFS)
3. **Copy** only the `.up` file to the root of the drive
4. **macOS:** remove `._` metadata files (Miatafy offers a cleanup script)

## Update Procedure (In-Car)

1. Remove nav SD card, disconnect phones and USB accessories
2. Turn ignition to ACC (don't start engine)
3. Wait for home screen, select AM or FM radio
4. Hold **Music + Favorites (star) + Volume/Mute** for 3–5 seconds → "Test Screen" keypad appears
5. (Optional) Clear codes: enter `3`, Enter, Clear; then `2`, Enter, Clear, Exit
6. Turn ignition off. Lock car, keep keys 5m away for 3 minutes
7. Restore ACC power. Insert prepared USB into media USB port
8. Hold **Music + Favorites + Volume/Mute** again. Enter `99`, Enter, then **Search**
9. Select "Update Package" → confirm version → **Update**
10. **Do not touch anything.** Screen may go black, show 0%, pause, or reboot. Allow ~40 minutes.
11. When "Update successful" appears, turn ignition off and remove USB
12. Verify: Settings → System → About → should show `74.00.324A NA N`

## Applicability

| Current OS | Path |
|------------|------|
| 74.00.324 or 74.00.324A | Already up to date |
| 74.00.331 | Leave installed |
| 55.00.650 – 73.x | One-file update |
| 29.00.001 – 55.00.600 | Three-file path (v70 first, then v74) |
| 29.00.000 or older | Dealer update required |

**Region:** This is the NA N (North America) build. For EU N, 4A N, or JP M, use Mazda's regional sources.

**Cannot be rolled back.** From 74.00.311 onward, downgrade is blocked.

## Sources

- [Miatafy: Get to v74 guide](https://miatafy.com/firmware/get-to-v74/)
- [Miatafy: Update procedure](https://miatafy.com/firmware/update-procedure/)
- [Miatafy: Prepare USB](https://miatafy.com/firmware/prepare-usb/)
- [NHTSA TSB MC-10226834](https://static.nhtsa.gov/odi/tsbs/2022/MC-10226834-0001.pdf) — Mazda service bulletin
- [NHTSA TSB MC-11006998](https://static.nhtsa.gov/odi/tsbs/2024/MC-11006998-0001.pdf) — Mazda service bulletin
