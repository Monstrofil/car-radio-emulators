#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in place of the radio's driver for the files of a phone (MTP), and then starts it: see start.sh.
# That driver keeps the phone for itself. So aa-receiver asks first; a phone with Android Auto is gone from this address then
n=0
while [ ! -e /tmp/aa-waits ] && [ $n -lt 60 ]; do sleep 1; n=$((n + 1)); done       # until it runs, or never does
sleep 3
exec io-fs-media "$@"
