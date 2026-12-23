#!/bin/bash
#
# Ford SYNC 3 Emulator - QEMU Launch Script
#
# Boots the SYNC 3 QNX 6.5.0 firmware in QEMU ARM emulation.
#
# QEMU Machine: vexpress-a15 (ARM Versatile Express, Cortex-A15)
#
# Architecture:
#   The SYNC 3 runs on TI OMAP5432/DRA7xx (dual Cortex-A15).
#   QEMU's vexpress-a15 provides the closest available match:
#     - Cortex-A15 CPU with NEON/VFPv4 ✓
#     - GIC interrupt controller (same as OMAP5) ✓
#     - RAM at 0x80000000 (same as OMAP5) ✓
#     - PL011 UART (OMAP uses 8250 at 0x48020000) ✗
#     - PL181 MMC (OMAP uses MMCHS) ✗
#     - PL111 LCD (OMAP uses DSS + SGX544 GPU) ✗
#
# Boot behavior:
#   The QNX-IFS is loaded at 0x80100000 (matching image_paddr from
#   the startup header). The IPL code at the start computes the
#   startup_vaddr (0x8010097C) and jumps there. The startup code
#   then initializes hardware — but because it targets OMAP5-specific
#   registers (DPLL, PRCM, CM_xxx), it enters infinite polling loops
#   waiting for hardware responses that never come on vexpress.
#
#   The CPU does execute real SYNC 3 startup code. With GDB attached,
#   the hardware init can be stepped through and analyzed.
#
# Boot modes (set via BOOT_MODE env var):
#   direct  - Load QNX-IFS at correct RAM address (default, recommended)
#   flash   - Load combined flash image (MLO + IFS) into pflash
#   gdb     - Like direct, but halts CPU for GDB attach
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMAGES_DIR="$SCRIPT_DIR/images"
LOG_DIR="$SCRIPT_DIR/logs"

# Configuration (override via environment)
BOOT_MODE="${BOOT_MODE:-direct}"
RAM_MB="${RAM_MB:-1024}"
SMP_CPUS="${SMP_CPUS:-2}"
DISPLAY_MODE="${DISPLAY_MODE:-none}"   # gtk, sdl, vnc, none
VNC_PORT="${VNC_PORT:-5900}"
GDB_PORT="${GDB_PORT:-1234}"
ENABLE_GDB="${ENABLE_GDB:-0}"

# Display resolution (SYNC 3: 800x480 nav, 800x384 base)
DISPLAY_W="${DISPLAY_W:-800}"
DISPLAY_H="${DISPLAY_H:-480}"

mkdir -p "$LOG_DIR"
SERIAL_LOG="$LOG_DIR/serial.log"

echo "=========================================="
echo "Ford SYNC 3 Emulator"
echo "=========================================="
echo "  Firmware:   SYNC 3.4.26057 (NU5T-14G381-AE)"
echo "  SoC:        TI OMAP5432 (emulated on vexpress-a15)"
echo "  OS:         QNX 6.5.0 Neutrino"
echo "  Boot mode:  $BOOT_MODE"
echo "  RAM:        ${RAM_MB}MB"
echo "  CPUs:       $SMP_CPUS (Cortex-A15)"
echo "  Display:    ${DISPLAY_W}x${DISPLAY_H} ($DISPLAY_MODE)"
echo "  Serial log: $SERIAL_LOG"
echo "=========================================="
echo

# Verify images exist
if [ ! -d "$IMAGES_DIR" ]; then
    echo "ERROR: Images not found. Run ./prepare.sh first."
    exit 1
fi

if [ ! -f "$IMAGES_DIR/qnx-ifs.bin" ]; then
    echo "ERROR: Missing $IMAGES_DIR/qnx-ifs.bin - run ./prepare.sh first"
    exit 1
fi

# QEMU binary
QEMU="qemu-system-arm"
if ! command -v "$QEMU" &>/dev/null; then
    echo "ERROR: $QEMU not found. Install with: apt-get install qemu-system-arm"
    exit 1
fi

# Build QEMU command line
QEMU_ARGS=(
    # Machine: Versatile Express with Cortex-A15 (closest to OMAP5432)
    -machine vexpress-a15
    -cpu cortex-a15
    -smp "$SMP_CPUS"
    -m "$RAM_MB"

    # Serial console
    # QNX startup outputs to OMAP UART (8250 at 0x48020000).
    # vexpress PL011 is at 0x1C090000 — no output until startup
    # reaches the kernel, which initializes the system page UART.
    -serial "file:$SERIAL_LOG"
    -serial mon:stdio

    # Network: user-mode with port forwards
    # QNX io-pkt can use virtio once drivers are loaded
    -netdev user,id=net0,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080
    -device virtio-net-device,netdev=net0

    # Storage: apps.img disk (QNX6 Power-safe filesystem)
    # Contains the full SYNC 3 application filesystem mounted at /fs/mp
    -drive "file=$IMAGES_DIR/sync3_disk.img,format=raw,if=sd"

    # USB: EHCI controller for phone/media connectivity
    -device usb-ehci,id=usb0
    -device usb-tablet,bus=usb0.0

    # RTC
    -rtc base=localtime

    # QEMU monitor on telnet
    -monitor telnet:127.0.0.1:4444,server,nowait
)

# Display configuration
case "$DISPLAY_MODE" in
    gtk)
        QEMU_ARGS+=(-display "gtk,zoom-to-fit=on,window-close=on")
        ;;
    sdl)
        QEMU_ARGS+=(-display sdl)
        ;;
    vnc)
        VNC_DISPLAY=$((VNC_PORT - 5900))
        QEMU_ARGS+=(-display "vnc=:$VNC_DISPLAY")
        echo "VNC server on port $VNC_PORT"
        ;;
    none)
        QEMU_ARGS+=(-display none)
        ;;
esac

# Boot mode specific options
case "$BOOT_MODE" in
    direct)
        # Load QNX-IFS at the physical address specified in the startup header.
        #
        # Startup header fields:
        #   image_paddr:   0x80100008  (image base in physical memory)
        #   startup_vaddr: 0x8010097C  (entry point for startup code)
        #   startup_size:  0x0001A108  (106,760 bytes of startup code)
        #   stored_size:   0x0034842C  (3,441,708 bytes total)
        #   imagefs_size:  0x009180B0  (9,535,664 bytes uncompressed IFS)
        #   preboot_size:  8           (IPL code before startup header)
        #
        # The -device loader places the IFS binary at exactly 0x80100000
        # and sets the CPU entry point. The IPL code at byte 0 of the file:
        #   add ip, pc, #12   → ip = 0x80100014 (startup_vaddr field)
        #   ldr pc, [ip]      → pc = 0x8010097C (jump to startup)
        QEMU_ARGS+=(
            -device loader,file="$IMAGES_DIR/qnx-ifs.bin",addr=0x80100000,cpu-num=0
        )
        echo "Loading QNX-IFS at 0x80100000 (direct RAM load)"
        echo "  Entry: 0x80100000 → IPL → startup at 0x8010097C"
        ;;

    flash)
        # Load combined flash image (MLO + QNX-IFS) into pflash
        if [ ! -f "$IMAGES_DIR/sync3_flash.img" ]; then
            echo "ERROR: Flash image not found. Run prepare.sh first."
            exit 1
        fi
        QEMU_ARGS+=(
            -drive "file=$IMAGES_DIR/sync3_flash.img,format=raw,if=pflash"
        )
        echo "Booting from flash image (MLO → QNX-IFS)"
        ;;

    gdb)
        # Load IFS and halt for GDB debugging
        QEMU_ARGS+=(
            -device loader,file="$IMAGES_DIR/qnx-ifs.bin",addr=0x80100000,cpu-num=0
            -gdb "tcp::$GDB_PORT"
            -S
        )
        ENABLE_GDB=1
        echo "Loading QNX-IFS at 0x80100000 (GDB debug mode)"
        echo "  CPU halted — connect GDB to continue"
        echo "  GDB: arm-none-eabi-gdb -ex 'target remote :$GDB_PORT'"
        echo "  Then: set \$pc = 0x80100000"
        echo "  Then: stepi  (to trace startup code)"
        ;;

    *)
        echo "ERROR: Unknown boot mode: $BOOT_MODE"
        echo "Valid modes: direct, flash, gdb"
        exit 1
        ;;
esac

# Extra GDB support for direct mode
if [ "$ENABLE_GDB" = "1" ] && [ "$BOOT_MODE" != "gdb" ]; then
    QEMU_ARGS+=(-gdb "tcp::$GDB_PORT" -S)
    echo "GDB server on port $GDB_PORT (CPU halted)"
fi

echo
echo "QEMU command:"
echo "  $QEMU \\"
for arg in "${QEMU_ARGS[@]}"; do
    echo "    $arg \\"
done
echo
echo "Serial log: $SERIAL_LOG"
echo "QEMU monitor: telnet 127.0.0.1 4444"
echo
echo "--- Starting QEMU ---"
echo
echo "NOTE: The QNX startup code targets OMAP5432 hardware registers."
echo "On vexpress-a15, it will enter polling loops for DPLL lock at"
echo "OMAP5 CM_xxx registers (0x4A00xxxx range). Use GDB mode to"
echo "step through startup or skip past hardware init loops."
echo

exec "$QEMU" "${QEMU_ARGS[@]}"
