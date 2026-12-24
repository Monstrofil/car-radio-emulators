#!/bin/bash
#
# Run the unmodified SYNC 3 firmware in QEMU (-M sync3).
#
#   EMMC      eMMC image made by mkemmc.py; never written to
#   STATE     overlay that takes the guest's writes; empty = throw them away
#   LOGS      directory for the serial and register logs
#   QEMU      emulator binary made by build_qemu.sh
#   DISPLAY_MODE  sdl or none (default: sdl when DISPLAY is set)
#   VEHICLE   the car: configuration and CAN frames, default vehicles/us.conf
#   VARIANT   board variant straps (see README), default 3
#   AUDIO     path prefix of WAV files with what the sound links send
#   TRACE=1   log each unmodelled register once to $LOGS/registers.log
#   GDB=1     wait for a debugger on 127.0.0.1:$GDB_PORT (1234)
#
# Everything that listens does so on 127.0.0.1 or a UNIX socket only.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
EMMC=${EMMC:-$here/images/emmc.img}
STATE=${STATE-$here/images/state.qcow2}
LOGS=${LOGS:-$here/logs}
QEMU=${QEMU:-/srv/ford-build/build/qemu-system-arm}
SYSROOT=${SYSROOT:-/srv/vp4r/cache/sysroot}
export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-$SYSROOT/usr/lib/x86_64-linux-gnu}

[ -x "$QEMU" ] || { echo "No emulator at $QEMU: run build_qemu.sh" >&2; exit 1; }
[ -f "$EMMC" ] || { echo "No eMMC image at $EMMC: run mkemmc.py" >&2; exit 1; }
mkdir -p "$LOGS"

if [ -n "${DISPLAY:-}" ]; then
    display=${DISPLAY_MODE:-sdl}
else
    display=${DISPLAY_MODE:-none}
fi

drive=if=sd,format=raw,file=$EMMC,snapshot=on
if [ -n "$STATE" ]; then
    if [ ! -f "$STATE" ]; then
        "$(dirname "$QEMU")/qemu-img" create -q -f qcow2 -F raw \
            -b "$(realpath "$EMMC")" "$STATE"
    fi
    drive=if=sd,format=qcow2,file=$STATE
fi

args=(
    -M "sync3,variant=${VARIANT:-3},vehicle=${VEHICLE:-$here/vehicles/us.conf}${AUDIO:+,audio-capture=$AUDIO}"
    -drive "$drive"
    -display "$display"
    -serial "file:$LOGS/console.log"        # UART3: loader and boot messages
    -serial "file:$LOGS/uart1.log"
    -serial "file:$LOGS/console2.log"       # UART2: /dev/console later on
    -serial "file:$LOGS/uart4.log"
    -serial "file:$LOGS/uart5.log"          # not used: Bluetooth is there
    -serial "file:$LOGS/uart6.log"
    -monitor "unix:$LOGS/monitor.sock,server=on,wait=off"
    -nic none                               # no way to the host's network
)
if [ "${TRACE:-0}" = 1 ]; then
    args+=(-d unimp,guest_errors -D "$LOGS/registers.log")
fi
if [ "${GDB:-0}" = 1 ]; then
    args+=(-gdb "tcp:127.0.0.1:${GDB_PORT:-1234}" -S)
    echo "GDB: waiting on 127.0.0.1:${GDB_PORT:-1234}"
fi

echo "console: $LOGS/console.log, then $LOGS/console2.log"
exec "$QEMU" "${args[@]}" "$@"
