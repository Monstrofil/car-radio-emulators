#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The --hook of the receivers: radio.lua and car.lua beside it do the work
here=${0%/*}
case $1 in
listen) exec /usr/bin/lua -d /usr/bin -s "$here/radio.lua" "$@" ;;
car) exec /usr/bin/lua -d /usr/bin "$here/car.lua" ;;
free)   # BUS:DEVICE: ends the radio's own drivers for that phone: for its files, or the two for an iPod. See usb_qnx.c, port_qnx.c
    pidin ar | while read -r pid what; do
        case $what in
        *"io-fs-media -dpfs,device=$2:"* | *" -dipod"*"busno=${2%:*}"[,:]"devno=${2#*:}"[,:]*) kill "$pid" ;;
        esac
    done ;;
after)  # KIND: from start.sh, after a receiver has ended. Killed or crashed it leaves its turn behind, see turn.c, and maybe the radio's source
        # of sound or a voice's place in the mixer: the radio would stay silent. Without a turn that would be the other phone's
    if [ -e "/tmp/phone-turn-$2" ]; then export PHONE=$2; "$0" sound off || "$0" sound off; fi ;;
*) exec /usr/bin/lua -d /usr/bin "$here/radio.lua" "$@" ;;
esac
