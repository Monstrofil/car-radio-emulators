#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in place of io-fs-media and io-audio when an iPhone is plugged in as an iPod, under their names, and then starts them: see
# start.sh. They keep the phone for themselves. So cp-receiver asks first; a phone with CarPlay is gone from this address then
n=0
while [ ! -e /tmp/cp-waits ] && [ ! -e /tmp/cp-none ] && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done
[ -e /tmp/cp-none ] || sleep 3
exec ${0##*/} "$@"
