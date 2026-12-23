#!/bin/bash
#
# Ford SYNC 3 Emulator — boots the unmodified QNX 6.5.0 IFS in QEMU.
#
# Machine: -M sync3 (custom OMAP5432 board in QEMU 10.0.16)
# Firmware: original QNX-IFS from /root/radios/emu/ford/SYNC3/build_26057/
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
LOG_DIR="$SCRIPT_DIR/logs"
mkdir -p "$LOG_DIR"

# QEMU binary (custom build with -M sync3 support)
QEMU="${QEMU:-/srv/ford-build/build/qemu-system-arm}"
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-/srv/vp4r/cache/sysroot/usr/lib/x86_64-linux-gnu}"

# Firmware IFS — MUST be the original, unmodified file
IFS_FILE="${IFS_FILE:-/root/radios/emu/ford/SYNC3/build_26057/QNX-IFS}"

if [ ! -x "$QEMU" ]; then
    echo "ERROR: QEMU binary not found at $QEMU"
    echo "Build it: cd /srv/ford-build/build && ninja qemu-system-arm"
    exit 1
fi
if [ ! -f "$IFS_FILE" ]; then
    echo "ERROR: QNX IFS not found at $IFS_FILE"
    exit 1
fi

# Display: prefer SDL/GTK when DISPLAY is set, otherwise headless
if [ -n "${DISPLAY:-}" ]; then
    DISPLAY_FLAG="${DISPLAY_MODE:-sdl}"
else
    DISPLAY_FLAG="none"
fi

SERIAL_LOG="$LOG_DIR/serial.log"
: > "$SERIAL_LOG"

echo "Ford SYNC 3 Emulator"
echo "  SoC:     TI OMAP5432 (QEMU -M sync3)"
echo "  OS:      QNX 6.5.0 Neutrino"
echo "  IFS:     $IFS_FILE"
echo "  Serial:  $SERIAL_LOG"
echo "  Display: $DISPLAY_FLAG"
echo

QEMU_ARGS=(
    -M sync3 -smp 2 -m 1G
    -kernel "$IFS_FILE"
    -serial "file:$SERIAL_LOG"
    -serial mon:stdio
    -display "$DISPLAY_FLAG"
    -monitor telnet:127.0.0.1:4444,server,nowait
)

# Optional GDB
if [ "${GDB:-0}" = "1" ]; then
    QEMU_ARGS+=(-gdb "tcp::${GDB_PORT:-1234}" -S)
    echo "GDB: waiting on port ${GDB_PORT:-1234}"
fi

exec "$QEMU" "${QEMU_ARGS[@]}"
