#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in the radio from its start on: keeps cp-receiver going. ../android-auto/overlay.sh puts it there
here=${0%/*}
export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-/proc/boot:/lib:/usr/lib:/lib/dll}
state=/fs/etfs/carplay                          # the radio's key and the phones it knows
# The radio starts to look for USB devices right after this. ../platform/later.c, under their
# names, is to come before its two programs for an iPod
rules=/etc/system/enum/devices/usb/ipod driver="driver(io-"
while IFS= read -r line; do
    case $line in *"$driver"*) line="${line%%$driver*}driver($here/io-${line#*$driver}" ;; esac
    print -r -- "$line"
done < $rules > /tmp/cp-ipod && ln -sP /tmp/cp-ipod $rules
[ ! -f "$here/components" ] || set -- --components "$here/components"
mfi_ready=/dev/i2c2
if [ -f "$here/mfi/certificate.p7b" ] && [ -f "$here/mfi/identity.pk8" ]; then
    set -- "$@" --mfi-dir "$here/mfi"
    mfi_ready="$here/mfi/identity.pk8"
fi
n=0
while [ $n -lt 3 ]; do
    # needs the compositor, the sound, USB and the chip (or software MFi dir), which start at about the same time
    if [ -e /dev/screen ] && [ -e /dev/snd/pcmPreferredp ] && [ -e /dev/io-usb/io-usb ] && [ -e "$mfi_ready" ] && [ -e /fs/etfs ]; then
        [ -d $state ] || mkdir -m 700 $state
        # One step before the usual priority, as boot.sh starts the radio's own interface: its last services need all of the
        # processor for a while after a start, and pictures, sound and touches would wait for them
        nice -n-1 "$here/cp-receiver" --state $state "$@" --hook "$here/../android-auto/hook.sh" --turns /tmp > /tmp/cp.log 2>&1
        if [ $? = 3 ]; then n=$((n + 1)); else n=0; fi      # 3: no chip
        "$here/../android-auto/hook.sh" after apple
    fi
    sleep 3
done && : > /tmp/cp-none &                      # an iPhone is an iPod from now on, as without all this
