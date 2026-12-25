#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The --hook of aa-receiver: radio.lua beside it does the work
here=${0%/*}
case $1 in
listen) exec /usr/bin/lua -d /usr/bin -s "$here/radio.lua" "$@" ;;
*) exec /usr/bin/lua -d /usr/bin "$here/radio.lua" "$@" ;;
esac
