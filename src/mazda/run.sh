#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Run the stock CMU150 firmware on the emulated Mazda Connect CMU.
#
# usage: run.sh [--persist] [--headless] [--log FILE] STORAGE_DIR [QEMU options]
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
# No network port is opened, and the guest has no network.
set -eu
QEMU=${QEMU:-${MAZDA_BUILD:-/srv/mazda-build}/base/build/qemu-system-arm}
snapshot=on
icount='-icount shift=0'
display=sdl
log=
unit=
air=
sound=
wav=
usb=
while [ $# -gt 0 ]; do
    case $1 in
    --persist)  snapshot=off ;;
    --headless) display=none ;;
    --realtime) icount='-global imx6-gc.threaded=on' ;;
    --unit|--air)
        [ -f "${2:-}" ] || { echo "$1: no file ${2:-}" >&2; exit 2; }
        case $1 in
        --unit) unit=$(realpath "$2") ;;
        --air)  air=$(realpath "$2") ;;
        esac
        shift ;;
    --sound)    sound=$2; shift ;;
    --wav)      wav=$(realpath "$2"); shift ;;
    --usb)      usb=$(realpath "$2"); shift ;;
    --log)      log=$2; shift ;;
    -h|--help)  sed -n '3,/^set/s/^# \{0,1\}//p' "$0"; exit ;;
    -*)         echo "unknown option $1" >&2; exit 2 ;;
    *)          break ;;
    esac
    shift
done
[ $# -gt 0 ] || { echo "usage: $0 [options] STORAGE_DIR" >&2; exit 2; }
dir=$1
shift
for f in nor nand emmc; do
    [ -f "$dir/$f.img" ] || { echo "$dir/$f.img is missing" >&2; exit 1; }
done
case $dir in *,*) echo "STORAGE_DIR: no commas in the path" >&2; exit 2 ;; esac
case $usb in *,*) echo "--usb: no commas in the path" >&2; exit 2 ;; esac
# "-global DRIVER.PROPERTY=VALUE" takes the value as it is, commas and all
[ -z "$unit" ] || set -- -global "cmu-vip.unit=$unit" "$@"
[ -z "$air" ] || set -- -global "cmu-vip.air=$air" "$@"
[ -z "$sound" ] || set -- -audiodev "$sound,id=cmu" \
    -global tlv320aic310x.audiodev=cmu "$@"
[ -z "$wav" ] || set -- -global "tlv320aic310x.capture=$wav" "$@"
[ -z "$usb" ] || set -- -drive "if=none,id=stick,format=raw,readonly=on,file=$usb" \
    -device usb-hub,bus=usb-bus.1,port=1,ports=3,high-speed=on,vendor=0x0424,product=0x2640 \
    -device "usb-storage,drive=stick,bus=usb-bus.1,port=1.2" "$@"
if [ -n "$log" ]; then
    # the guest decides how much there is to log, so it goes through a limit
    pipe=$log.pipe
    rm -f "$pipe"
    mkfifo "$pipe"
    head -c 67108864 < "$pipe" > "$log" &
    exec 9> "$pipe"
    rm -f "$pipe"
    set -- -d guest_errors,unimp -D /dev/fd/9 "$@"
fi
# UART1 is wired to the display unit inside the machine, so the first -serial
# is not used.
exec nice "$QEMU" -M mazda-cmu -nic none $icount -display "$display" \
    -drive "if=mtd,index=0,format=raw,file=$dir/nor.img,snapshot=$snapshot" \
    -drive "if=mtd,index=1,format=raw,file=$dir/nand.img,snapshot=$snapshot" \
    -drive "if=sd,index=0,format=raw,file=$dir/emmc.img,snapshot=$snapshot" \
    -serial null -serial mon:stdio "$@"
