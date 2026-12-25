#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The --hook of the receivers: radio.lua and car.lua beside it do the work
here=${0%/*}
case $1 in
listen) exec /usr/bin/lua -d /usr/bin -s "$here/radio.lua" "$@" ;;
car) exec /usr/bin/lua -d /usr/bin "$here/car.lua" ;;
free)   # BUS:DEVICE: ends the radio's driver for the files of that phone, see usb_qnx.c
    pidin ar | while read -r pid what; do
        case $what in *"io-fs-media -dpfs,device=$2:"*) kill "$pid" ;; esac
    done ;;
*) exec /usr/bin/lua -d /usr/bin "$here/radio.lua" "$@" ;;
esac
