#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh DIR: build the CarPlay receiver for the radio in DIR, as far as it goes: cp-bench, for the emulated radio.
# It takes the phone by the radio's own USB port and signs with the radio's chip; the picture is decoded but not shown,
# see ../tests/cp_radio.c and ../tests/cp_bench.py.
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
$QNX_RUN ${cross}gcc $flags -Wall -Wno-parentheses -g -DCP_NO_FILES -Iffmpeg -Idecoder -o cp-bench.debug "$here"/../tests/cp_radio.c \
    "$here"/{main,host,session,media,info,plist,pair,crypto,accessory,iap2,chip,chip_qnx,role,gadget,ncm,net_usb,mdns,musb,port_qnx}.c \
    "$here"/monocypher/*.c lwip/*.o decoder/libavcodec/libavcodec.a decoder/libavutil/libavutil.a -lusbdi -lsocket -lcrypto -lm
$QNX_RUN ${cross}strip -o cp-bench cp-bench.debug
echo "built $PWD/cp-bench"
