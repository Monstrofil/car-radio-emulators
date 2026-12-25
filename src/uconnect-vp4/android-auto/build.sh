#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh DIR: download ffmpeg, build its H.264 decoder and aa-receiver for the radio in DIR.
#
# QNX_SDK       QNX 6.6 SDK (6.5 programs and libraries understand its output); its tools are 32-bit programs
# QNX_LIBS      32-bit libraries for them, where the system has none
# QNX_RUN       a command to put before each of its tools, e.g. a sandbox
set -e
here=$(cd "$(dirname "$0")" && pwd)
[ $# = 1 ] && [ -n "$QNX_SDK$QNX_RUN" ] || { sed -n '3,8s/^# \{0,1\}//p' "$0" >&2; exit 2; }
mkdir -p "$1"; cd "$1"; dir=$PWD
version=4.4.6
sha=2290461f467c08ab801731ed412d8e724a5511d6c33173654bd9c1d2e25d0617
if [ -n "$QNX_SDK" ]; then
    export QNX_HOST=$QNX_SDK/host/linux/x86 QNX_TARGET=$QNX_SDK/target/qnx6 PATH=$QNX_SDK/host/linux/x86/usr/bin:$PATH
    [ -z "$QNX_LIBS" ] || export LD_LIBRARY_PATH=$QNX_LIBS
fi
cross=arm-unknown-nto-qnx6.6.0eabi-
# No Thumb code: with it the first NEON instruction stops a program in the radio. No unaligned accesses: see the patch
flags="-D_QNX_SOURCE -marm -mfpu=neon -mfloat-abi=softfp -fno-stack-protector -mno-unaligned-access"
if [ ! -f ffmpeg/configure ]; then
    t=ffmpeg-$version.tar.xz
    [ -f $t ] || { curl -fL -o $t.part https://ffmpeg.org/releases/$t; mv $t.part $t; }
    echo "$sha  $t" | sha256sum -c -
    rm -rf new; mkdir new; tar xf $t -C new --strip-components=1
    patch -d new -p1 < "$here/ffmpeg-h264-aligned.patch"
    mv new ffmpeg
fi
mkdir -p decoder; cd decoder
[ -f config.h ] || $QNX_RUN ../ffmpeg/configure --enable-cross-compile --arch=arm --cpu=cortex-a8 --target-os=qnx \
    --cross-prefix=$cross --cc=${cross}gcc --disable-everything --disable-autodetect --disable-iconv --disable-programs \
    --disable-doc --disable-avdevice --disable-avformat --disable-swresample --disable-swscale --disable-postproc \
    --disable-avfilter --disable-network --disable-debug --enable-decoder=h264 --enable-parser=h264 \
    --disable-thumb --disable-fast-unaligned --extra-cflags="$flags" --extra-ldflags=-marm
$QNX_RUN make -s -j${JOBS:-4} libavcodec/libavcodec.a libavutil/libavutil.a
cd "$dir"
$QNX_RUN ${cross}gcc -std=gnu99 -O2 -Wall $flags -mcpu=cortex-a8 -Wno-parentheses -o aa-receiver \
    "$here"/{main,session,status,usb_qnx}.c "$here"/../platform/{control,show,turn,video_qnx,sound_qnx}.c -Iffmpeg -Idecoder \
    decoder/libavcodec/libavcodec.a decoder/libavutil/libavutil.a -lscreen -lusbdi -lasound -lssl -lcrypto -lm
# A function that the radio's libc does not have comes from the newer SDK's static one, with this symbol: it would not start
if $QNX_RUN ${cross}nm aa-receiver | grep -q " U __stack_chk"; then echo "aa-receiver: uses functions that the radio does not have" >&2; exit 1; fi
$QNX_RUN ${cross}strip aa-receiver
$QNX_RUN ${cross}gcc -std=gnu99 -O2 -Wall $flags -mcpu=cortex-a8 -s -o later "$here/../platform/later.c"
echo "built $dir/aa-receiver"
