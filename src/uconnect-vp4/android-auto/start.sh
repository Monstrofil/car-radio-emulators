#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in the radio from its start on: keeps aa-receiver going. overlay.sh puts it there
here=${0%/*}
export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-/proc/boot:/lib:/usr/lib:/lib/dll}
# overlay.sh puts one of the two there; without phone-ca.pem the receiver would not start by itself
if [ -e "$here/insecure" ]; then set -- --insecure; else set -- --phone-ca "$here/phone-ca.pem"; fi
while :; do
    # needs the compositor, the sound and USB, which start at about the same time
    [ -e /dev/screen ] && [ -e /dev/snd/pcmPreferredp ] && [ -e /dev/io-usb/io-usb ] &&
        "$here/aa-receiver" --cert "$here/radio.pem" --key "$here/radio.key" "$@" --hook "$here/hook.sh" --bluetooth /dev/mmap/BT_ID > /tmp/aa.log 2>&1
    sleep 3
done
