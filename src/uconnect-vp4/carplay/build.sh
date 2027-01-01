#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh DIR: build the CarPlay receiver for the radio in DIR. It takes the phone by the radio's own USB port and signs with the
# radio's chip. ../android-auto/overlay.sh puts it into an image.
# Also cp-bench, for tests: the same, but picture and sound are only summed up. See ../tests/cp_radio.c and ../tests/cp_bench.py.
#
# The decoder is the one of the Android Auto receiver: ../android-auto/build.sh makes it, also in DIR, unless it is there.
# QNX_SDK, QNX_LIBS, QNX_RUN: as for that script
set -e
here=$(cd "$(dirname "$0")" && pwd)
[ $# = 1 ] && [ -n "$QNX_SDK$QNX_RUN" ] || { sed -n '3,8s/^# \{0,1\}//p' "$0" >&2; exit 2; }
mkdir -p "$1"; cd "$1"
[ -f decoder/libavcodec/libavcodec.a ] && [ -f decoder/libavutil/libavutil.a ] || "$here/../android-auto/build.sh" .
if [ -n "$QNX_SDK" ]; then
    export QNX_HOST=$QNX_SDK/host/linux/x86 QNX_TARGET=$QNX_SDK/target/qnx6 PATH=$QNX_SDK/host/linux/x86/usr/bin:$PATH
    [ -z "$QNX_LIBS" ] || export LD_LIBRARY_PATH=$QNX_LIBS
fi
cross=arm-unknown-nto-qnx6.6.0eabi-
flags="-std=gnu99 -D_QNX_SOURCE -O2 -marm -mcpu=cortex-a8 -mfpu=neon -mfloat-abi=softfp -fno-stack-protector -mno-unaligned-access"
flags+=" -I$here -I$here/lwip/src/include"
rm -rf lwip; mkdir lwip; cd lwip
$QNX_RUN ${cross}gcc $flags -w -c $(find "$here/lwip" -name '*.c')
cd ..
build() {        # NAME FILES LIBRARIES
    $QNX_RUN ${cross}gcc $flags -Wall -Wno-parentheses -g -DCP_NO_FILES -Iffmpeg -Idecoder -o $1.debug $2 \
    "$here"/{main,loop,session,media,info,plist,pair,crypto,accessory,iap2,chip,chip_mfi,chip_qnx,role,gadget,ncm,net_usb,mdns,musb,port_qnx}.c \
    "$here"/monocypher/*.c lwip/*.o decoder/libavcodec/libavcodec.a decoder/libavutil/libavutil.a -lusbdi -lsocket -lcrypto -lm $3
    # see ../android-auto/build.sh
    if $QNX_RUN ${cross}nm $1.debug | grep -q " U __stack_chk"; then echo "$1: uses functions that the radio does not have" >&2; exit 1; fi
    $QNX_RUN ${cross}strip -o $1 $1.debug
    echo "built $PWD/$1"
}
build cp-receiver "$(echo "$here"/radio_qnx.c "$here"/../platform/{control,show,turn,video_qnx,sound_qnx}.c)" "-lscreen -lasound"
build cp-bench "$(echo "$here"/host.c "$here"/../tests/cp_radio.c "$here"/../platform/turn.c)"
