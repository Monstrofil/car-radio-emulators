#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# cp_bench.sh DIR [Class[.test]] ...: CarPlay in the emulated radio with one command, 15 minutes. Builds the receiver in DIR, starts
# radios one after the other, plugs the stand-in iPhone into them, compares and measures. Nothing of it needs or makes an iPhone's or a
# maker's file but the radio's own images.
#
# CMC_VM        images of a radio with a root shell on its console (../README.md, "Root shell"); they are not changed.
#               They must not have our receivers in them: those would take the port and the phone
# QNX_SDK or QNX_RUN, QNX_LIBS: as for ../android-auto/build.sh
# CMC_QEMU      as for cmc-vm
# QEMU_SRC      QEMU's source, to count instructions by function (cp_profile.c); without it that part is left out
# FFMPEG, CP_KEEP: see cp_bench.py
set -e
here=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 1 ] && [ -n "$CMC_VM" ] || { sed -n '3,14s/^# \{0,1\}//p' "$0" >&2; exit 2; }
mkdir -p "$1"; dir=$(cd "$1" && pwd); shift
"$here/../carplay/build.sh" "$dir"
if [ -n "$QEMU_SRC" ]; then
    gcc -Wall -shared -fPIC -O2 -I"$QEMU_SRC/include/qemu" $(pkg-config --cflags glib-2.0) -o "$dir/cp_profile.so" "$here/cp_profile.c"
    export CP_PROFILE=$dir/cp_profile.so
fi
CP_BENCH=$dir exec python3 -u "$here/cp_bench.py" "$@"
