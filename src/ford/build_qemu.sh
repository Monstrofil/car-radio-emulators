#!/bin/sh
# Build QEMU 10.0.16 with the SYNC 3 machine (-M sync3).
#
#   WORK      where everything goes, default ~/.cache/sync3-qemu:
#             sysroot/ build tools and libraries, qemu/ the patched source with
#             the result in build/
#   SYSROOT   use this sysroot instead of making $WORK/sysroot
#   SANITIZE=1  a second build in qemu/build-asan with ASan and UBSan
#   JOBS      parallel jobs, default 4
#   EXTRA     directory with another board's machine for the same SoC, which is
#             built in as hw/arm/NAME; its Kconfig defines CONFIG_NAME
#             (src/nbtevo/build_qemu.sh uses it with NAME=nbtevo)
#
# Nothing is installed and no root is needed. Two things are downloaded once:
# QEMU's release archive (checksum below) from download.qemu.org, and the
# distribution's packages listed below with "apt-get download", which checks
# them against the signed package lists. This needs Debian or Ubuntu on x86-64;
# written on Ubuntu 24.04. The compiler, python3, rsync and pkg-config are the
# host's. The build itself runs in a sandbox without network.
set -e
here=$(cd "$(dirname "$0")" && pwd)

version=10.0.16
sha256=6b7fb4f4b68a5c499daf711ef5f73e6a0577f050ab95d49377459e67bbb41812
packages="bubblewrap ninja-build flex bison m4 libfl-dev libfl2 python3-tomli
    python3-pip-whl libpixman-1-dev libpixman-1-0 libslirp-dev libslirp0
    libpng-dev libfdt-dev libfdt1 zlib1g-dev libvulkan-dev libvulkan1"

WORK=${WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/sync3-qemu}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
root=${SYSROOT:-$WORK/sysroot}
libs=$root/usr/lib/x86_64-linux-gnu
tree=$WORK/qemu
if [ "${SANITIZE:-0}" = 1 ]; then
    build=build-asan
    options="--enable-asan --enable-ubsan"
else
    build=build
    options=
fi

if [ -z "$SYSROOT" ] && [ ! -f "$root/.complete" ]; then
    rm -rf "$root" "$WORK/debs"
    mkdir -p "$root" "$WORK/debs"
    png=libpng16-16t64                          # its name since Ubuntu 24.04
    apt-cache show $png >/dev/null 2>&1 || png=libpng16-16
    # shellcheck disable=SC2086
    (cd "$WORK/debs" && apt-get download $packages $png)
    for deb in "$WORK"/debs/*.deb; do dpkg -x "$deb" "$root"; done
    sed -i "s#^prefix=/usr#prefix=$root/usr#; s#=/usr/#=$root/usr/#" \
        "$libs"/pkgconfig/*.pc
    touch "$root/.complete"
fi
if [ ! -x "$root/usr/bin/bwrap" ]; then
    echo "No build tools in $root" >&2
    exit 1
fi

# Like the cage of run.sh: no network, no capabilities, nothing of the caller's
# environment, and no way to the host's kernel settings, not even for root.
sandbox() {
    # bwrap stays as process 1 and shows its own environment there: none
    nice env -i "$root/usr/bin/bwrap" \
        --unshare-all --unshare-user --disable-userns \
        --die-with-parent --new-session --cap-drop ALL \
        --uid 1000 --gid 1000 --clearenv \
        --tmpfs / --ro-bind /usr /usr \
        --ro-bind-try /etc/ld.so.cache /etc/ld.so.cache \
        --ro-bind-try /etc/alternatives /etc/alternatives \
        --symlink usr/bin /bin --symlink usr/lib /lib \
        --symlink usr/lib64 /lib64 --proc /proc --remount-ro /proc \
        --dev /dev --tmpfs /tmp \
        --ro-bind "$root" "$root" --bind "$tree" /src \
        --setenv HOME /tmp --setenv LD_LIBRARY_PATH "$libs" \
        --setenv PKG_CONFIG_PATH "$libs/pkgconfig" \
        --setenv PATH "$root/usr/bin:/usr/bin:/bin" \
        --chdir "/src/$build" -- "$@"
}

# The source tree belongs to one release and one set of patches. It gets its
# name only when it is complete, and is made anew when either changes.
stamp="$version $sha256 $(cat "$here"/patches/*.patch | sha256sum | cut -d' ' -f1)"
if [ -e "$tree" ] && [ "$(cat "$tree/.sync3-stamp" 2>/dev/null)" != "$stamp" ]; then
    if [ ! -f "$tree/.sync3-stamp" ]; then
        echo "$tree was not made by this script: move it away" >&2
        exit 1
    fi
    echo "The patches have changed: starting again from QEMU's archive"
    rm -rf "$tree"
fi
if [ ! -e "$tree" ]; then
    archive=$WORK/qemu-$version.tar.xz
    if [ ! -f "$archive" ]; then
        curl -fSLo "$archive.part" "https://download.qemu.org/qemu-$version.tar.xz"
        mv "$archive.part" "$archive"
    fi
    echo "$sha256  $archive" | sha256sum -c - || exit 1
    rm -rf "$tree.new"
    mkdir -p "$tree.new"
    # the firmware sources in roms/ are half of the archive and not used
    tar -xf "$archive" --no-same-owner -C "$tree.new" --strip-components=1 \
        --exclude='qemu-*/roms/*/*'
    [ "$(cat "$tree.new/VERSION")" = $version ]
    for p in "$here"/patches/*.patch; do
        patch -d "$tree.new" -p1 --fuzz=0 < "$p"
    done
    cp "$tree.new/hw/arm/meson.build" "$tree.new/hw/arm/meson.plain"
    cp "$tree.new/hw/arm/Kconfig" "$tree.new/hw/arm/Kconfig.plain"
    echo "$stamp" > "$tree.new/.sync3-stamp"
    mv "$tree.new" "$tree"
fi

arm=$tree/hw/arm
mkdir -p "$arm/sync3"
# tests/ has a device that only a SANITIZE=1 build compiles to something
rsync -rc --delete --include='*.[ch]' --exclude='*' \
    "$here/machine/" "$here/tests/" "$arm/sync3/"
rsync -rc --delete --exclude=build --exclude=tests --exclude=tools \
    "$here/gpu/" "$arm/sync3-gpu/"
files=$(cd "$arm/sync3" && printf "'sync3/%s', " *.c)
extra=
if [ -n "$EXTRA" ]; then
    mkdir -p "$arm/$NAME"
    rsync -rc --delete --include='*.[ch]' --exclude='*' "$EXTRA/" "$arm/$NAME/"
    extra=$(cd "$arm/$NAME" && printf "'$NAME/%s', " *.c)
    extra="\\narm_ss.add(when: 'CONFIG_$(echo "$NAME" | tr a-z A-Z)', if_true: files($extra))"
fi
sed "/^hw_arch += {'arm': arm_ss}/i subdir('sync3-gpu')\narm_ss.add(when: 'CONFIG_SYNC3', if_true: [files($files), vp4r_gpu])$extra" \
    "$arm/meson.plain" > "$arm/meson.new"
cat "$arm/Kconfig.plain" "$here/machine/Kconfig" ${EXTRA:+"$EXTRA/Kconfig"} \
    > "$arm/Kconfig.new"
for f in meson.build Kconfig; do            # only a real change is a new time
    cmp -s "$arm/${f%.build}.new" "$arm/$f" || cp "$arm/${f%.build}.new" "$arm/$f"
done

mkdir -p "$tree/$build"
if [ ! -f "$tree/$build/build.ninja" ]; then
    # shellcheck disable=SC2086
    sandbox ../configure --target-list=arm-softmmu $options \
        --enable-slirp --enable-vnc --enable-fdt=system --enable-png \
        --disable-docs --disable-werror --disable-user --disable-containers \
        --extra-cflags="-I$root/usr/include" --extra-ldflags="-L$libs"
fi
sandbox ninja -j"${JOBS:-4}" qemu-system-arm qemu-img hw/arm/sync3-gpu/sgx-vulkan

# the process that draws: looked for beside QEMU
cp -u "$tree/$build/hw/arm/sync3-gpu/sgx-vulkan" "$tree/$build/"
echo "Built: $tree/$build/qemu-system-arm"
