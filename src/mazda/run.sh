#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run the stock CMU150 firmware on the emulated Mazda Connect CMU.
#
# usage: run.sh [OPTION]... [--] STORAGE_DIR [QEMU options]
#
# STORAGE_DIR holds nor.img, nand.img and emmc.img from make_storage.py.
# The window shows the panel, the mouse is the touch screen. The console of
# the firmware (UART2) is on this terminal; Ctrl-A X ends the emulator.
#
# --persist   write to the images; without it all changes are dropped at exit
# --headless  no window (the QEMU monitor, Ctrl-A C, can take a screendump)
# --realtime  guest time is wall time, not counted in instructions, and each GPU
#             core draws in a thread of its own: the menu comes sooner, but how
#             the start goes depends on the load of the host (see README.md)
# --unit FILE the car around the CMU: vehicle bus, tuner and amplifier unit; see
#             unit-us.ini. Without it there is no vehicle bus
# --air FILE  what the tuner receives, see air-us.ini; needs --unit
# --sound DRV play what the codec puts out: sdl, alsa, pa, ..., with options of
#             that driver after commas (qemu -audiodev). The guest runs slower
#             than real time, so this has gaps on most hosts
# --wav FILE  write what the codec puts out to FILE, without gaps; the file
#             ends at 128 MiB
# --usb FILE  a USB stick with this image (raw), read only, in socket "USB 1" of
#             a hub as in the 2014 model year
# --log FILE  write accesses to hardware that is not modelled to FILE; it
#             ends at 64 MiB
#
# --allow DIR let the emulator read and write in DIR, at the same path: for
#             sockets and files that are named in the QEMU options
# --no-sandbox  run the emulator with all rights of the caller
#
# The guest is software that nobody here has checked, so QEMU runs in a
# sandbox (cage.sh, needs bubblewrap): no network, only the files named above,
# the sockets of display and sound only if there is a window or --sound.
# No network port is opened, and the guest has no network.
[ -n "${BASH_VERSION:-}" ] || exec bash "$0" "$@"
set -eu
here=$(cd -- "$(dirname -- "$0")" && pwd)
QEMU=${QEMU:-${MAZDA_BUILD:-${XDG_CACHE_HOME:-$HOME/.cache}/mazda-cmu}/base/build/qemu-system-arm}
snapshot=on
time=(-icount shift=0)
display=sdl
caged=1
log= unit= air= sound= wav= usb=
allow=()
need() { [ -f "$2" ] || { echo "$1: no file $2" >&2; exit 2; }; }
while [ $# -gt 0 ]; do
    case $1 in
    --unit|--air|--sound|--wav|--usb|--log|--allow)
        [ $# -gt 1 ] || { echo "$1 needs a value" >&2; exit 2; } ;;
    esac
    case $1 in
    --persist)  snapshot=off ;;
    --headless) display=none ;;
    --realtime) time=(-global imx6-gc.threaded=on) ;;
    --unit)     need "$1" "$2"; unit=$(realpath -- "$2"); shift ;;
    --air)      need "$1" "$2"; air=$(realpath -- "$2"); shift ;;
    --usb)      need "$1" "$2"; usb=$(realpath -- "$2"); shift ;;
    --sound)    sound=$2; shift ;;
    --wav)      wav=$(realpath -- "$2"); shift ;;
    --log)      log=$(realpath -- "$2"); shift ;;
    --allow)    allow+=("$(cd -- "$2" && pwd -P)"); shift ;;
    --no-sandbox) caged= ;;
    -h|--help)  sed -n '3,/^\[/s/^# \{0,1\}//p' "$0"; exit ;;
    --)         shift; break ;;
    -*)         echo "unknown option $1" >&2; exit 2 ;;
    *)          break ;;
    esac
    shift
done
[ $# -gt 0 ] || { echo "usage: $0 [options] STORAGE_DIR" >&2; exit 2; }
# an absolute path: QEMU takes what is before a colon for a protocol
dir=$(realpath -- "$1")
shift
for f in nor nand emmc; do
    [ -f "$dir/$f.img" ] || { echo "$dir/$f.img is missing" >&2; exit 1; }
done
QEMU=$(command -v -- "$QEMU") || { echo "no emulator: see build_qemu.sh" >&2; exit 1; }

# QEMU deletes its overlays for the images as soon as they are open
tmp=$(mktemp -d "${TMPDIR:-/var/tmp}/mazda-cmu.XXXXXX")
child=
tty=$(stty -g 2>/dev/null) || tty=       # QEMU cannot put it back if it is killed
finish() { rm -rf -- "$tmp"; [ -z "$tty" ] || stty "$tty" 2>/dev/null || :; }
stop() { [ -z "$child" ] || kill "$child" 2>/dev/null || :; }
trap finish EXIT
trap stop TERM INT HUP

# file VARIABLE HOW PATH NAME: the emulator gets PATH, in the sandbox as NAME
cage=()
file() {
    if [ "$caged" ]; then
        cage+=("$2" "$3" "$4")
        printf -v "$1" %s "$4"
    else
        printf -v "$1" %s "$3"
    fi
}
how=--ro-bind
[ $snapshot = on ] || how=--bind
file emulator --ro-bind "$(realpath -- "$QEMU")" /cmu/qemu-system-arm
file work --bind "$tmp" /work
file nor $how "$dir/nor.img" /cmu/nor.img
file nand $how "$dir/nand.img" /cmu/nand.img
file emmc $how "$dir/emmc.img" /cmu/emmc.img
options=()
# "-global DRIVER.PROPERTY=VALUE" takes the value as it is, commas and all
if [ "$unit" ]; then
    file unit --ro-bind "$unit" /cmu/unit.ini
    options+=(-global "cmu-vip.unit=$unit")
fi
if [ "$air" ]; then
    file air --ro-bind "$air" /cmu/air.ini
    options+=(-global "cmu-vip.air=$air")
fi
if [ "$wav" ]; then
    : >> "$wav"
    file wav --bind "$wav" /cmu/codec.wav
    options+=(-global "tlv320aic310x.capture=$wav")
fi
[ -z "$sound" ] || options+=(-audiodev "$sound,id=cmu"
                             -global tlv320aic310x.audiodev=cmu)
if [ "$usb" ]; then
    file usb --ro-bind "$usb" /cmu/stick.img
    options+=(-drive "if=none,id=stick,format=raw,readonly=on,file=${usb//,/,,}"
        -device usb-hub,bus=usb-bus.1,port=1,ports=3,high-speed=on,vendor=0x0424,product=0x2640
        -device usb-storage,drive=stick,bus=usb-bus.1,port=1.2)
fi

# The sockets of the desktop. XDG_RUNTIME_DIR is /run/user in the sandbox.
runtime=${XDG_RUNTIME_DIR:-/nonexistent}
if [ "$caged" ] && [ $display != none ]; then
    case ${DISPLAY:-} in
    :*|unix:*)
        n=${DISPLAY#*:}
        cage+=(--ro-bind-try "/tmp/.X11-unix/X${n%%.*}" "/tmp/.X11-unix/X${n%%.*}"
               --ro-bind-try "${XAUTHORITY:-$HOME/.Xauthority}" /cmu/xauthority
               --setenv XAUTHORITY /cmu/xauthority --setenv DISPLAY ":$n") ;;
    ?*)
        echo "run.sh: display $DISPLAY is on a network, and the sandbox has none:" \
             "use --no-sandbox or --headless" >&2
        exit 1 ;;
    esac
    if [ "${WAYLAND_DISPLAY:-}" ]; then
        case $WAYLAND_DISPLAY in
        /*) from=$WAYLAND_DISPLAY ;;
        *)  from=$runtime/$WAYLAND_DISPLAY ;;
        esac
        cage+=(--ro-bind-try "$from" /run/user/wayland
               --setenv WAYLAND_DISPLAY wayland)
    fi
    [ -z "${SDL_VIDEODRIVER:-}" ] ||
        cage+=(--setenv SDL_VIDEODRIVER "$SDL_VIDEODRIVER")
fi
case ${caged:+${sound%%,*}} in
''|none|wav) ;;
*)
    pulse=${PULSE_SERVER:-unix:$runtime/pulse/native}
    case ,$sound, in *,server=*)
        pulse=${sound#*,server=} pulse=${pulse%%,*}
        cage+=(--ro-bind-try "${pulse#unix:}" "${pulse#unix:}") ;;
    esac
    cage+=(--ro-bind-try "${pulse#unix:}" /run/user/pulse/native
           --ro-bind-try "${PULSE_COOKIE:-$HOME/.config/pulse/cookie}" /cmu/cookie
           --setenv PULSE_COOKIE /cmu/cookie
           --setenv PULSE_SERVER unix:/run/user/pulse/native
           --ro-bind-try /etc/pulse /etc/pulse)
    if [ "${sound%%,*}" != pa ]; then
        cage+=(--dev-bind-try /dev/snd /dev/snd
               --ro-bind-try "$runtime/pipewire-0" /run/user/pipewire-0
               --ro-bind-try /etc/alsa /etc/alsa
               --ro-bind-try /etc/asound.conf /etc/asound.conf
               --ro-bind-try "$HOME/.asoundrc" /tmp/.asoundrc)
    fi
    [ -z "${SDL_AUDIODRIVER:-}" ] ||
        cage+=(--setenv SDL_AUDIODRIVER "$SDL_AUDIODRIVER") ;;
esac
for d in "${allow[@]}"; do
    cage+=(--bind "$d" "$d")
done

run=(nice)
fds=()
if [ "$caged" ]; then
    run+=("$here/cage.sh")
    cage+=(--setenv TMPDIR /work --setenv XDG_RUNTIME_DIR /run/user
           --chdir /work --)
else
    export TMPDIR=$work
fi
if [ "$log" ]; then
    # the guest decides how much there is to log, so it goes through a limit
    mkfifo -- "$tmp/pipe"
    "${run[@]}" ${caged:+--} head -c 67108864 < "$tmp/pipe" > "$log" &
    exec 9> "$tmp/pipe"
    rm -f -- "$tmp/pipe"
    options+=(-d guest_errors,unimp -D /dev/fd/9)
    [ -z "$caged" ] || fds=(--keep-fd 9)
fi
# UART1 is wired to the display unit inside the machine, so the first -serial
# is not used. A program in the background needs its standard input named.
"${run[@]}" "${fds[@]}" "${cage[@]}" "$emulator" \
    -M mazda-cmu -nic none "${time[@]}" -display $display \
    -drive "if=mtd,index=0,format=raw,file=${nor//,/,,},snapshot=$snapshot" \
    -drive "if=mtd,index=1,format=raw,file=${nand//,/,,},snapshot=$snapshot" \
    -drive "if=sd,index=0,format=raw,file=${emmc//,/,,},snapshot=$snapshot" \
    -serial null -serial mon:stdio "${options[@]}" "$@" <&0 &
child=$!
exec 9>&-
status=0
while :; do                             # a signal ends the first wait
    wait "$child" && status=0 || status=$?
    kill -0 "$child" 2>/dev/null || break
done
wait
exit $status
