#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in the radio from its start on: keeps aa-receiver going. overlay.sh puts it there
here=${0%/*}
export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-/proc/boot:/lib:/usr/lib:/lib/dll}
# The radio starts to look for USB devices right after this. ../platform/later.c, under the driver's name, is to come before
# its driver for the files of a phone
rules=/etc/system/enum/devices/usb/mtp
while IFS= read -r line; do
    case $line in *"driver(io-fs-media "*) line="${line%%io-fs-media *}$here/io-fs-media ${line#*io-fs-media }" ;; esac
    print -r -- "$line"
done < $rules > /tmp/aa-mtp && ln -sP /tmp/aa-mtp $rules
# overlay.sh puts one of the two there; without phone-ca.pem the receiver would not start by itself
if [ -e "$here/insecure" ]; then set -- --insecure; else set -- --phone-ca "$here/phone-ca.pem"; fi
if [ -e "$here/cropped" ]; then set -- "$@" --cropped; fi
while :; do
    # One step before the usual priority, as boot.sh starts the radio's own interface: its last services need all of the processor
    # for a while after a start, and pictures and touches would wait for them.
    # needs the compositor, the sound and USB, which start at about the same time
    [ -e /dev/screen ] && [ -e /dev/snd/pcmPreferredp ] && [ -e /dev/io-usb/io-usb ] &&
        nice -n-1 "$here/aa-receiver" --cert "$here/radio.pem" --key "$here/radio.key" "$@" --hook "$here/hook.sh" --turns /tmp --bluetooth /dev/mmap/BT_ID > /tmp/aa.log 2>&1
    "$here/hook.sh" after android
    sleep 3
done &
