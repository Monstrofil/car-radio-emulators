#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# build.sh [DIR]: download QEMU, add the harman-cmc machine and build it in DIR (default
# emu/uconnect-vp4/vm/qemu). Repeat it after changing hw/; only the changed files are compiled.
#
# Ubuntu packages: build-essential ninja-build pkg-config python3-venv python3-tomli
#   libglib2.0-dev libpixman-1-dev libfdt-dev libslirp-dev zlib1g-dev libpng-dev libsdl2-dev; bubblewrap to run it
# The window needs WSLg or a Linux desktop.
set -e
for tool in ninja pkg-config curl; do
    command -v $tool >/dev/null || { echo "missing: $tool (see the package list in $0)" >&2; exit 1; }
done
here=$(cd "$(dirname "$0")" && pwd)
dir=${1:-$here/../../emu/uconnect-vp4/vm/qemu}
version=10.0.16
sha=6b7fb4f4b68a5c499daf711ef5f73e6a0577f050ab95d49377459e67bbb41812
mkdir -p "$dir"; cd "$dir"
if [ ! -f src/configure ]; then
    t=qemu-$version.tar.xz
    [ -f $t ] || { curl -fL -o $t.part https://download.qemu.org/$t; mv $t.part $t; }
    echo "$sha  $t" | sha256sum -c -
    mkdir -p src; tar xf $t -C src --strip-components=1
fi
"$here/apply.sh" src
mkdir -p build; cd build
# without --disable-containers configure asks docker, and hangs with it
[ -f build.ninja ] || ../src/configure --target-list=arm-softmmu --enable-slirp --enable-vnc --enable-sdl \
    --enable-fdt=system --enable-png --disable-docs --disable-werror --disable-user \
    --disable-containers
ninja qemu-system-arm qemu-img pc-bios/keymaps/en-us
echo "built $PWD/qemu-system-arm"
