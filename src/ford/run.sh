#!/bin/bash
#
# Run the unmodified SYNC 3 firmware in QEMU (-M sync3).
#
#   EMMC      eMMC image made by mkemmc.py; never written to
#   STATE     overlay that takes the guest's writes; empty = throw them away
#   LOGS      directory for the serial and register logs
#   LOG_MAX   bytes that each log may get, default 256 MiB; the rest is dropped
#   WORK      directory of build_qemu.sh, default ~/.cache/sync3-qemu
#   QEMU      emulator binary, default the one in WORK
#   SYSROOT   its libraries, default $WORK/sysroot if there is one
#   DISPLAY_MODE  sdl or none (default: sdl when DISPLAY is set)
#   VEHICLE   the car: configuration and CAN frames, default vehicles/us.conf
#   VARIANT   board variant straps (see README), default 3
#   AUDIO     path prefix of WAV files with what the sound links send; never
#             overwrites one, and ends at 2 GiB for each link
#   ICOUNT=0  counted clock: the guest's time follows its instructions, not the
#             host's clock. Slower than real time, but no gaps in the sound
#             (see README)
#   TRACE=1   log each unmodelled register once to $LOGS/registers.log
#   GDB=1     wait for a debugger on 127.0.0.1:$GDB_PORT (1234)
#
# Everything that listens does so on 127.0.0.1 or a UNIX socket only.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
EMMC=${EMMC:-$here/images/emmc.img}
STATE=${STATE-$here/images/state.qcow2}
LOGS=${LOGS:-$here/logs}
LOG_MAX=${LOG_MAX:-268435456}
WORK=${WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/sync3-qemu}
QEMU=${QEMU:-$WORK/qemu/build/qemu-system-arm}
SYSROOT=${SYSROOT:-$WORK/sysroot}
if [ -d "$SYSROOT/usr/lib/x86_64-linux-gnu" ]; then
    export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-$SYSROOT/usr/lib/x86_64-linux-gnu}
fi

[ -x "$QEMU" ] || { echo "No emulator at $QEMU: run build_qemu.sh" >&2; exit 1; }
[ -f "$EMMC" ] || { echo "No eMMC image at $EMMC: run mkemmc.py" >&2; exit 1; }
mkdir -p "$LOGS"

if [ -n "${DISPLAY:-}" ]; then
    display=${DISPLAY_MODE:-sdl}
else
    display=${DISPLAY_MODE:-none}
fi

# QEMU takes a comma in an option's value only when it is doubled
q() { printf %s "${1//,/,,}"; }

# Write standard input to a file, but not without end. What comes after the
# limit is read and dropped, so that the guest does not stop.
limited() {
    trap '' INT
    stdbuf -o0 head -c "$LOG_MAX" > "$1" || true
    cat > /dev/null
}

drive=if=sd,format=raw,file=$(q "$EMMC"),snapshot=on
if [ -n "$STATE" ]; then
    if [ ! -f "$STATE" ]; then
        "$(dirname "$QEMU")/qemu-img" create -q -f qcow2 -F raw \
            -b "$(realpath "$EMMC")" "$STATE"
    fi
    drive=if=sd,format=qcow2,file=$(q "$STATE")
fi
vehicle=$(q "${VEHICLE:-$here/vehicles/us.conf}")

args=(
    -M "sync3,variant=${VARIANT:-3},vehicle=$vehicle${AUDIO:+,audio-capture=$(q "$AUDIO")}"
    -drive "$drive"
    -display "$display"
    -monitor "unix:$(q "$LOGS/monitor.sock"),server=on,wait=off"
    -nic none                               # no way to the host's network
)
if [ -n "${ICOUNT:-}" ]; then
    # the car's clock, too, goes with the guest's time, not with the host's
    args+=(-icount "shift=$ICOUNT" -rtc clock=vm)
fi
# console: UART3, loader and boot messages; console2: UART2, /dev/console later
# on; uart1 and uart5 stay empty: the microcontroller and Bluetooth are there
for log in console uart1 console2 uart4 uart5 uart6; do
    exec {fd}> >(limited "$LOGS/$log.log")
    args+=(-serial "file:/dev/fd/$fd")
done
if [ "${TRACE:-0}" = 1 ]; then
    exec {fd}> >(limited "$LOGS/registers.log")
    args+=(-d unimp,guest_errors -D "/dev/fd/$fd")
fi
if [ "${GDB:-0}" = 1 ]; then
    args+=(-gdb "tcp:127.0.0.1:${GDB_PORT:-1234}" -S)
    echo "GDB: waiting on 127.0.0.1:${GDB_PORT:-1234}"
fi

echo "console: $LOGS/console.log, then $LOGS/console2.log"
exec "$QEMU" "${args[@]}" "$@"
