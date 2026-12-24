#!/bin/bash
#
# Run the unmodified SYNC 3 firmware in QEMU (-M sync3), in a cage.
#
#   EMMC      eMMC image made by mkemmc.py; never written to
#   STATE     overlay that takes the guest's writes; empty = throw them away
#   LOGS      directory for the serial and register logs; the sockets are in
#             $LOGS/cage, the only part of it that the emulator can write to
#   LOG_MAX   bytes that each log may get, default 256 MiB; the rest is dropped
#   WORK      directory of build_qemu.sh, default ~/.cache/sync3-qemu
#   QEMU      emulator binary, default the one in WORK
#   SYSROOT   its libraries, default $WORK/sysroot if there is one
#   DISPLAY_MODE  sdl or none (default: sdl when DISPLAY is set)
#   VEHICLE   the car: configuration and CAN frames, default vehicles/us.conf
#   VARIANT   board variant straps (see README), default 3
#   AUDIO     path prefix of WAV files with what the sound links send; never
#             overwrites one, and ends at 2 GiB for each link. In a directory
#             of its own: only WAV files may be there
#   ICOUNT    counted clock, default 0 (1 ns for each instruction): the guest's
#             time follows its instructions, not the host's clock. Slower than
#             real time, but a busy host does no harm; empty = the host's clock
#             (see README)
#   TRACE=1   log each unmodelled register once to $LOGS/registers.log
#   GDB=1     wait for a debugger on $LOGS/cage/gdb.sock
#   FILES     files that further arguments for QEMU name, separated by ":";
#             the cage shows them, read-only
#   MEMORY    what all of it may use, default 6G; only where systemd can set it
#   CAGE=0    no cage: a guest that takes QEMU over can do what you can
#
# The guest is untrusted, and so is a QEMU that talks to it. The cage has no
# network, no capabilities and no other process, the environment that is named
# below, and of the host's files /usr, the emulator, the image, the overlay and
# LOGS/cage. Everything that listens is a UNIX socket there. The logs are written
# outside, by this script: nothing in the cage can put a link in their place.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
EMMC=${EMMC:-$here/images/emmc.img}
STATE=${STATE-$here/images/state.qcow2}
LOGS=${LOGS:-$here/logs}
LOG_MAX=${LOG_MAX:-268435456}
WORK=${WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/sync3-qemu}
QEMU=${QEMU:-$WORK/qemu/build/qemu-system-arm}
SYSROOT=${SYSROOT:-$WORK/sysroot}
VEHICLE=${VEHICLE:-$here/vehicles/us.conf}
AUDIO=${AUDIO:-}
CAGE=${CAGE:-1}
ICOUNT=${ICOUNT-0}
if [ -d "$SYSROOT/usr/lib/x86_64-linux-gnu" ]; then
    export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-$SYSROOT/usr/lib/x86_64-linux-gnu}
fi

stop() { echo "run.sh: $1" >&2; exit 1; }
[ -x "$QEMU" ] || stop "no emulator at $QEMU: run build_qemu.sh"
[ -f "$EMMC" ] || stop "no eMMC image at $EMMC: run mkemmc.py"
[ -f "$VEHICLE" ] || stop "no file $VEHICLE"
mkdir -p "$LOGS"
[ ! -L "$LOGS/cage" ] || stop "$LOGS/cage is a link"
mkdir -p "$LOGS/cage"

if [ -n "${DISPLAY:-}" ]; then
    display=${DISPLAY_MODE:-sdl}
else
    display=${DISPLAY_MODE:-none}
fi

if [ -n "$STATE" ] && [ ! -f "$STATE" ]; then
    "$(dirname "$QEMU")/qemu-img" create -q -f qcow2 -F raw \
        -b "$(realpath "$EMMC")" "$STATE"
fi

# The cage shows files under the same names as outside.
QEMU=$(realpath "$QEMU")
EMMC=$(realpath "$EMMC")
STATE=${STATE:+$(realpath "$STATE")}
LOGS=$(realpath "$LOGS")
VEHICLE=$(realpath "$VEHICLE")
if [ -n "$AUDIO" ]; then
    mkdir -p "$(dirname "$AUDIO")"
    AUDIO=$(realpath "$(dirname "$AUDIO")")/$(basename "$AUDIO")
fi

# QEMU takes a comma in an option's value only when it is doubled
q() { printf %s "${1//,/,,}"; }

# Write standard input to a file, but not without end. What comes after the
# limit is read and dropped, so that the guest does not stop. Always a new file,
# never through a link.
limited() {
    trap '' INT TERM HUP
    set -o noclobber
    rm -f -- "$1"
    stdbuf -o0 head -c "$LOG_MAX" > "$1" || true
    cat > /dev/null
}

drive=if=sd,format=raw,file=$(q "$EMMC"),snapshot=on
if [ -n "$STATE" ]; then
    drive=if=sd,format=qcow2,file=$(q "$STATE")
fi

args=(
    -M "sync3,variant=${VARIANT:-3},vehicle=$(q "$VEHICLE")${AUDIO:+,audio-capture=$(q "$AUDIO")}"
    -drive "$drive"
    -display "$display"
    -monitor "unix:$(q "$LOGS/cage/monitor.sock"),server=on,wait=off"
    -nic none                               # no way to the host's network
)
if [ -n "$ICOUNT" ]; then
    # the car's clock, too, goes with the guest's time, not with the host's
    args+=(-icount "shift=$ICOUNT" -rtc clock=vm)
fi
keep=()                                     # descriptors for the emulator
# console: UART3, loader and boot messages; console2: UART2, /dev/console later
# on; uart1 and uart5 stay empty: the microcontroller and Bluetooth are there
for log in console uart1 console2 uart4 uart5 uart6; do
    exec {fd}> >(limited "$LOGS/$log.log")
    keep+=("$fd")
    args+=(-serial "file:/dev/fd/$fd")
done
if [ "${TRACE:-0}" = 1 ]; then
    exec {fd}> >(limited "$LOGS/registers.log")
    keep+=("$fd")
    args+=(-d unimp,guest_errors -D "/dev/fd/$fd")
fi
if [ "${GDB:-0}" = 1 ]; then
    args+=(-gdb "unix:$(q "$LOGS/cage/gdb.sock"),server=on,wait=off" -S)
    echo "GDB: target remote $LOGS/cage/gdb.sock"
fi
echo "console: $LOGS/console.log, then $LOGS/console2.log"

if [ "$CAGE" = 0 ]; then
    echo "run.sh: CAGE=0: the guest's emulator runs with all your rights" >&2
    exec "$QEMU" "${args[@]}" "$@"
fi

bwrap=$SYSROOT/usr/bin/bwrap
[ -x "$bwrap" ] || bwrap=$(command -v bwrap) ||
    stop "no bwrap for the cage: install bubblewrap (or CAGE=0 to do without)"
cage=(
    "$bwrap" --unshare-all --unshare-user --disable-userns --die-with-parent
    --new-session --as-pid-1 --cap-drop ALL --uid 1000 --gid 1000
    --hostname sync3 --clearenv
    --tmpfs / --ro-bind /usr /usr
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64
    --proc /proc --remount-ro /proc --dev /dev --tmpfs /tmp
)
for f in ld.so.cache alternatives vulkan glvnd drirc fonts localtime; do
    cage+=(--ro-bind-try "/etc/$f" "/etc/$f")
done
# first what may be written to, so that nothing below lies in it unprotected
cage+=(--dir "$PWD" --chdir "$PWD" --bind "$LOGS/cage" "$LOGS/cage")
if [ -n "$AUDIO" ]; then
    f=$(dirname "$AUDIO")
    [ -z "$(find "$f" -mindepth 1 -maxdepth 1 ! -name '*.wav' -print -quit)" ] ||
        stop "$f: AUDIO needs a directory where only WAV files are"
    cage+=(--bind "$f" "$f")
fi
[ -z "$STATE" ] || cage+=(--bind "$STATE" "$STATE")
cage+=(--ro-bind "$EMMC" "$EMMC" --ro-bind "$VEHICLE" "$VEHICLE"
       --ro-bind "$QEMU" "$QEMU")
f=$(dirname "$QEMU")/sgx-vulkan             # the process that draws
[ ! -f "$f" ] || cage+=(--ro-bind "$f" "$f")
IFS=: read -r -a libraries <<< "${LD_LIBRARY_PATH:-}"
for f in ${libraries[@]+"${libraries[@]}"}; do
    [ ! -d "$f" ] || cage+=(--ro-bind "$f" "$f")
done
IFS=: read -r -a files <<< "${FILES:-}"
for f in ${files[@]+"${files[@]}"}; do
    [ -f "$f" ] || stop "no file $f"
    cage+=(--ro-bind "$(realpath "$f")" "$(realpath -s "$f")")
done
if [ "$display" != none ]; then             # a window: that X display alone
    [[ ${DISPLAY:-} =~ ^:([0-9]+) ]] ||
        stop "the cage has no network for DISPLAY=${DISPLAY:-}"
    f=/tmp/.X11-unix/X${BASH_REMATCH[1]}
    cage+=(--ro-bind "$f" "$f" --setenv DISPLAY "$DISPLAY"
           --ro-bind-try "${XAUTHORITY:-$HOME/.Xauthority}" /xauthority
           --setenv XAUTHORITY /xauthority)
fi
# TMPDIR: where QEMU puts what a guest without STATE writes, as nameless files
cage+=(--setenv HOME /tmp --setenv PATH /usr/bin:/bin --setenv TMPDIR "$LOGS/cage")
for v in LANG TZ LD_LIBRARY_PATH VK_ICD_FILENAMES VK_DRIVER_FILES \
         SDL_VIDEODRIVER SDL_RENDER_DRIVER SYNC3_SGX_CACHE SYNC3_SGX_CAPTURE \
         SYNC3_SGX_CAPTURE_MAX SYNC3_SGX_CAPTURE_SKIP ASAN_OPTIONS \
         UBSAN_OPTIONS; do
    [ -z "${!v:-}" ] || cage+=(--setenv "$v" "${!v}")
done
cage+=(--remount-ro / -- "$QEMU" "${args[@]}" "$@")
at=1                                        # where bwrap's options begin

# A limit for the memory of all of it together, where systemd can set one.
if [ "$(id -u)" = 0 ] && [ -d /run/systemd/system ] &&
   command -v systemd-run > /dev/null; then
    limit=(systemd-run --quiet --scope --collect -p "MemoryMax=${MEMORY:-6G}"
           -p MemorySwapMax=0 -p TasksMax=500 --)
    at=$((at + ${#limit[@]}))
    cage=("${limit[@]}" "${cage[@]}")
fi

# This shell stays, to hand a signal on: bwrap would end QEMU at once, with
# writes to the overlay still to do. bwrap tells the pid, not something inside.
exec {out}>&1
coproc CAGED {
    trap '' INT TERM HUP                    # for bwrap; QEMU sets its own
    exec {status}>&1 1>&"$out" < /dev/null
    for f in /proc/self/fd/*; do
        f=${f##*/}
        case " 0 1 2 $status ${keep[*]} " in
            *" $f "*) ;;
            *) exec {f}>&- ;;
        esac
    done
    exec "${cage[@]:0:at}" --json-status-fd "$status" "${cage[@]:at}"
}
caged=$CAGED_PID
for fd in "$out" "${keep[@]}"; do exec {fd}>&-; done
pid=
IFS= read -r line <&"${CAGED[0]}" || true
[[ ! ${line:-} =~ \"child-pid\":\ ([0-9]+) ]] || pid=${BASH_REMATCH[1]}
trap '[ -z "$pid" ] || kill -TERM "$pid" 2>/dev/null || true' INT TERM HUP
code=0
while true; do
    wait "$caged" && code=0 || code=$?
    kill -0 "$caged" 2>/dev/null || break
done
exit "$code"
