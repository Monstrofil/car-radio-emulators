#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Build QEMU with the Mazda CMU machine (machine/) outside of this repository.
#   MAZDA_BUILD   build folder, default ~/.cache/mazda-cmu
#   QEMU_TARBALL  qemu-10.0.16.tar.xz; downloaded into the build folder if absent
# Needs the packages that QEMU needs: ninja, flex, bison, and the development
# files of glib, pixman, libfdt, libpng, SDL2 and libvpx (found through
# pkg-config; PKG_CONFIG_PATH may name an unpacked copy).
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${MAZDA_BUILD:-${XDG_CACHE_HOME:-$HOME/.cache}/mazda-cmu}
version=10.0.16
sha256=6b7fb4f4b68a5c499daf711ef5f73e6a0577f050ab95d49377459e67bbb41812
tarball=${QEMU_TARBALL:-$out/qemu-$version.tar.xz}
tree=$out/base
jobs=${JOBS:-4}

mkdir -p "$out"
if [ ! -f "$tree/build/build.ninja" ]; then
    [ -f "$tarball" ] || curl -fsSLo "$tarball" "https://download.qemu.org/qemu-$version.tar.xz"
    echo "$sha256  $tarball" | sha256sum -c -
    rm -rf "$tree"; mkdir -p "$tree/build"
    tar xf "$tarball" --no-same-owner -C "$tree" --strip-components=1 --exclude='qemu-*/roms/*/*'
fi
# Without slirp there is no user mode network that a guest could get by default.
if [ ! -f "$tree/build/build.ninja" ] || \
   grep -q '^#define CONFIG_SLIRP' "$tree/build/config-host.h"; then
    (cd "$tree/build" && nice ../configure --target-list=arm-softmmu --disable-slirp \
        --enable-sdl --enable-vnc --enable-fdt=system --enable-png --disable-docs \
        --disable-werror --disable-user --disable-containers)
fi
for f in Kconfig meson.build; do
    [ -f "$tree/hw/arm/$f.orig" ] || cp "$tree/hw/arm/$f" "$tree/hw/arm/$f.orig"
done
# local changes to QEMU's own files, each applied once
for p in "$here"/patches/*.patch; do
    [ -f "$p" ] || continue
    [ -f "$tree/.applied-$(basename "$p")" ] && continue
    patch -d "$tree" -p1 < "$p"
    touch "$tree/.applied-$(basename "$p")"
done
rsync -rc --delete "$here/machine/" "$tree/hw/arm/mazda/"
files=$(cd "$here/machine" && printf "'mazda/%s', " *.c)
pkg-config --exists vpx || { echo "libvpx (development files) is missing" >&2; exit 1; }
quoted() { for w in "$@"; do printf "'%s'," "$w"; done; }
vpx="declare_dependency(compile_args: [$(quoted $(pkg-config --cflags vpx))], link_args: [$(quoted $(pkg-config --libs vpx))])"
cat "$tree/hw/arm/Kconfig.orig" "$here/machine/Kconfig" > "$tree/Kconfig.new"
sed "/^hw_arch += {'arm': arm_ss}/i arm_ss.add(when: 'CONFIG_MAZDA_CMU', if_true: [files($files), $vpx])" \
    "$tree/hw/arm/meson.build.orig" > "$tree/meson.new"
cmp -s "$tree/Kconfig.new" "$tree/hw/arm/Kconfig" || cp "$tree/Kconfig.new" "$tree/hw/arm/Kconfig"
cmp -s "$tree/meson.new" "$tree/hw/arm/meson.build" || cp "$tree/meson.new" "$tree/hw/arm/meson.build"
cd "$tree/build" && nice ninja -j "$jobs" qemu-system-arm qemu-img
echo "$tree/build/qemu-system-arm"
