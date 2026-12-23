#!/bin/bash
#
# Ford SYNC 3 Emulator - Preparation Script
#
# Extracts and prepares firmware images for QEMU emulation.
# Must be run before run.sh.
#
# What this does:
#   1. Extracts apps.img from apps.tar.gz if not present
#   2. Creates a combined disk image (apps.img as partition)
#   3. Creates a writable overlay for /fs/rwdata (persistent storage)
#   4. Parses the QNX-IFS and extracts the startup header info
#   5. Verifies all required files are present
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
FW_DIR="/root/radios/emu/ford/SYNC3/build_26057"
WORK_DIR="$SCRIPT_DIR/work"
IMAGES_DIR="$SCRIPT_DIR/images"

echo "=========================================="
echo "Ford SYNC 3 Emulator - Preparation"
echo "=========================================="
echo

# Create directories
mkdir -p "$WORK_DIR" "$IMAGES_DIR"

# Step 1: Extract apps.img if needed
echo "[1/5] Checking apps.img..."
if [ -f "$FW_DIR/apps/apps.img" ]; then
    echo "  apps.img already extracted ($(du -h "$FW_DIR/apps/apps.img" | cut -f1))"
else
    echo "  Extracting apps.img from apps.tar.gz..."
    cd "$FW_DIR/apps"
    tar xzf "$FW_DIR/apps.tar.gz"
    echo "  Done: $(du -h "$FW_DIR/apps/apps.img" | cut -f1)"
fi
APPS_IMG="$FW_DIR/apps/apps.img"
echo

# Step 2: Verify QNX-IFS
echo "[2/5] Analyzing QNX-IFS..."
QNX_IFS="$FW_DIR/QNX-IFS"
if [ ! -f "$QNX_IFS" ]; then
    echo "ERROR: QNX-IFS not found at $QNX_IFS"
    exit 1
fi

python3 "$SCRIPT_DIR/parse_ifs.py" "$QNX_IFS" > "$WORK_DIR/ifs_analysis.txt" 2>&1
echo "  IFS analysis saved to $WORK_DIR/ifs_analysis.txt"

# Extract key parameters
IFS_SIZE=$(stat -c %s "$QNX_IFS")
echo "  QNX-IFS size: $IFS_SIZE bytes"
echo "  Platform: TI OMAP5432 (ARM Cortex-A15)"
echo "  OS: QNX 6.5.0 Neutrino"
echo "  Startup: startup-pasa-ford-sync3"
echo

# Step 3: Create QEMU disk image with apps partition
echo "[3/5] Creating QEMU disk image..."
DISK_IMG="$IMAGES_DIR/sync3_disk.img"
APPS_SIZE=$(stat -c %s "$APPS_IMG")
# Disk = 2GB (enough for apps.img + overhead)
DISK_SIZE_MB=2048

if [ -f "$DISK_IMG" ] && [ "$(stat -c %s "$DISK_IMG")" -gt 0 ]; then
    echo "  Disk image already exists: $DISK_IMG"
    echo "  To recreate, delete it and run prepare.sh again"
else
    echo "  Creating ${DISK_SIZE_MB}MB raw disk image..."
    qemu-img create -f raw "$DISK_IMG" ${DISK_SIZE_MB}M

    echo "  Writing apps.img into disk image at offset 1MB..."
    # Place apps.img at 1MB offset (sector 2048) to leave room for partition table
    dd if="$APPS_IMG" of="$DISK_IMG" bs=1M seek=1 conv=notrunc status=progress 2>&1

    echo "  Disk image created: $(du -h "$DISK_IMG" | cut -f1)"
fi
echo

# Step 4: Create writable overlay (rwdata partition)
echo "[4/5] Creating rwdata overlay image..."
RWDATA_IMG="$IMAGES_DIR/sync3_rwdata.img"
if [ ! -f "$RWDATA_IMG" ]; then
    # 256MB for persistent data (logs, settings, etc.)
    qemu-img create -f raw "$RWDATA_IMG" 256M
    echo "  Created 256MB rwdata image"
else
    echo "  rwdata image already exists"
fi
echo

# Step 5: Copy QNX-IFS and MLO for direct loading
echo "[5/5] Preparing boot images..."
cp -v "$QNX_IFS" "$IMAGES_DIR/qnx-ifs.bin"
cp -v "$FW_DIR/MLO" "$IMAGES_DIR/mlo.bin"

# Create a flash image combining MLO + QNX-IFS for QEMU
# In real hardware: MLO is at sector 0x100 of eMMC, QNX-IFS follows
FLASH_IMG="$IMAGES_DIR/sync3_flash.img"
echo "  Creating combined flash image (MLO + QNX-IFS)..."
dd if=/dev/zero of="$FLASH_IMG" bs=1M count=16 2>/dev/null
# MLO at offset 0 (QEMU loads from start of pflash)
dd if="$FW_DIR/MLO" of="$FLASH_IMG" bs=512 conv=notrunc 2>/dev/null
# QNX-IFS at 128KB offset (after MLO)
dd if="$QNX_IFS" of="$FLASH_IMG" bs=512 seek=256 conv=notrunc 2>/dev/null
echo "  Flash image: $(du -h "$FLASH_IMG" | cut -f1)"
echo

# Summary
echo "=========================================="
echo "Preparation Complete"
echo "=========================================="
echo
echo "Files created:"
echo "  $IMAGES_DIR/qnx-ifs.bin     - QNX IFS (kernel + early filesystem)"
echo "  $IMAGES_DIR/mlo.bin         - TI first-stage bootloader"
echo "  $IMAGES_DIR/sync3_flash.img - Combined flash (MLO + IFS)"
echo "  $IMAGES_DIR/sync3_disk.img  - Disk with apps.img partition"
echo "  $IMAGES_DIR/sync3_rwdata.img - Writable persistent storage"
echo "  $WORK_DIR/ifs_analysis.txt  - IFS structure analysis"
echo
echo "Firmware details:"
echo "  SYNC version:  3.4.26057"
echo "  Part number:   NU5T-14G381-AE"
echo "  Build:         jenkins-QNX_Full_System_Build-1359"
echo "  SoC:           TI OMAP5432 / DRA7xx"
echo "  CPU:           Dual ARM Cortex-A15"
echo "  OS:            QNX 6.5.0 Neutrino RTOS"
echo
echo "Next: run ./run.sh to start the emulator"
