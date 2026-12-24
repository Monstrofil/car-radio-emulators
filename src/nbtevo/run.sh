#!/bin/bash
#
# Run the unmodified NBT EVO firmware in QEMU (-M nbtevo), in a sandbox without
# network. It can read the emulator's directory, SYSROOT, /usr and the two images,
# and write to $LOGS/guest only.
#
#   NOR       flash image made by mknor.py; never written to
#   EMMC      eMMC image made by mkemmc.py; never written to
#   LOGS      directory for the logs. Its subdirectories guest (for the guest's
#             writes while it runs) and v850 are made anew by each run
#   WORK      directory of build_qemu.sh, default ~/.cache/nbtevo-qemu
#   QEMU      emulator binary, default the one in WORK
#   SYSROOT   its libraries and bubblewrap, default $WORK/sysroot
#   LOG_MAX   bytes that each log may get, default 256 MiB; the rest is dropped
#   TRACE=1   log each unmodelled register once, to $LOGS/errors.log
#   KEYS      file whose lines are typed on the console, one every KEYS_DELAY
#             seconds (default 1), after KEYS_START seconds (default 0)
#   V850      options of the vehicle controller's program, see v850.py --help;
#             "none": there is no such program, and the controller is silent
#
# The run ends with Ctrl-C or SIGTERM, or after TIME seconds, if that is set. The
# monitor is the UNIX socket $LOGS/guest/monitor.sock.
set -euo pipefail

# Start a program with standard input and output, and nothing else that the
# caller or this script has open
only() {
    local fd
    for fd in /proc/self/fd/*; do
        fd=${fd##*/}
        if [ "$fd" -gt 2 ] && [ "$fd" != 255 ]; then    # 255: this script
            eval "exec $fd>&-"
        fi
    done
    exec "$@"
}

here=$(cd "$(dirname "$0")" && pwd)
NOR=$(realpath "${NOR:-$here/images/nor.bin}")
EMMC=$(realpath "${EMMC:-$here/images/emmc.img}")
LOGS=${LOGS:-$here/logs}
LOG_MAX=${LOG_MAX:-268435456}
WORK=${WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/nbtevo-qemu}
QEMU=$(realpath "${QEMU:-$WORK/qemu/build/qemu-system-arm}")
SYSROOT=$(realpath "${SYSROOT:-$WORK/sysroot}")
mkdir -p "$LOGS"
LOGS=$(realpath "$LOGS")
build=$(dirname "$QEMU")

# Write standard input to a file, but not without end
limited() {
    trap '' INT
    stdbuf -o0 head -c "$LOG_MAX" > "$1" || true
    cat > /dev/null
}

nap() {
    sleep "$1" &
    asleep=$!
    wait "$asleep"
}

type_keys() {
    asleep=
    trap 'kill $asleep 2> /dev/null; exit' TERM
    nap "${KEYS_START:-0}"
    while IFS= read -r line; do
        printf '%s\r' "$line"
        nap "${KEYS_DELAY:-1}"
    done < "$KEYS"
    nap infinity                            # the console stays open
}

# No network, no capabilities, no other user, nothing writable in /proc (root's
# sandbox could otherwise open /proc/sys/kernel/core_pattern), and of the
# caller's environment only what is named here. bwrap itself gets none of it: it is
# process 1 of the sandbox, where /proc/1/environ shows what it was started with
jail=(
    /usr/bin/env -i "$SYSROOT/usr/bin/bwrap" --unshare-all --unshare-user --disable-userns
    --die-with-parent --new-session
    --cap-drop ALL --uid 1000 --gid 1000 --hostname nbtevo --clearenv
    --tmpfs / --ro-bind /usr /usr
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64
    --proc /proc --remount-ro /proc --dev /dev --tmpfs /tmp
    --setenv PATH /usr/bin:/bin --setenv HOME /tmp
)
for name in LANG ASAN_OPTIONS UBSAN_OPTIONS; do
    if [ -n "${!name:-}" ]; then
        jail+=(--setenv "$name" "${!name}")
    fi
done
link=
if [ "${V850:-}" != none ]; then
    link=,v850=v850
fi
sandbox=(
    "${jail[@]}"
    --ro-bind "$SYSROOT" "$SYSROOT" --ro-bind "$build" /qemu
    --ro-bind "$NOR" /nor.bin --ro-bind "$EMMC" /emmc.img --bind "$LOGS/guest" /logs
    --ro-bind "$LOGS/v850" /v850
    --setenv LD_LIBRARY_PATH "$SYSROOT/usr/lib/x86_64-linux-gnu"
    --setenv TMPDIR /logs --
)
args=(
    -M "nbtevo$link" -display none -nic none
    -drive if=mtd,format=raw,readonly=on,file=/nor.bin
    -drive if=sd,format=raw,snapshot=on,file=/emmc.img
    -monitor unix:/logs/monitor.sock,server=on,wait=off
    -serial stdio                           # UART3, the console
)
if [ "${TRACE:-0}" = 1 ]; then
    args+=(-d unimp,guest_errors)
fi
if [ -n "${TIME:-}" ]; then
    sandbox=(timeout --foreground "$TIME" "${sandbox[@]}")
fi

# What the sandbox can write to is apart from the files that are opened here: it
# could put links in their place
rm -rf "$LOGS/guest" "$LOGS/v850"
rm -f "$LOGS"/{console,errors,v850}.log
mkdir "$LOGS/guest" "$LOGS/v850"

helpers=()
trap 'kill "${helpers[@]}" 2> /dev/null || true' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [ "${V850:-}" != none ]; then
    read -ra options <<< "${V850:-}"
    only "${jail[@]}" --ro-bind "$here/v850.py" /v850.py --bind "$LOGS/v850" /run -- \
        /usr/bin/python3 -I /v850.py /run/socket "${options[@]}" \
        < /dev/null > "$LOGS/v850.log" 2>&1 &
    helpers+=($!)
    until [ -S "$LOGS/v850/socket" ]; do
        kill -0 "${helpers[0]}" 2> /dev/null || { cat "$LOGS/v850.log"; exit 1; }
        sleep 0.1
    done
    args+=(-chardev socket,id=v850,path=/v850/socket)
fi

echo "console: $LOGS/console.log"
exec {keys}< /dev/null
if [ -n "${KEYS:-}" ]; then
    exec {keys}< <(type_keys)
    helpers+=($!)
fi
(only "${sandbox[@]}" "/qemu/$(basename "$QEMU")" "${args[@]}" "$@") <&"$keys" \
    2> >(limited "$LOGS/errors.log") > >(limited "$LOGS/console.log") &
helpers+=($!)
wait "$!"
