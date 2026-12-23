#!/bin/sh
# Build QEMU 10.0.16 with the SYNC 3 machine model (-M sync3).
# Reuses the VP4R sysroot and patches; builds in /srv/ford-build/.
set -e
here=$(cd "$(dirname "$0")" && pwd)

VP4R_HOME=${VP4R_HOME:-/srv/vp4r/cache}
VP4R_REPO=${VP4R_REPO:-/srv/vp4r/repo/emu/vp4r}
BUILD_TREE=${BUILD_TREE:-/srv/ford-build}
root=$VP4R_HOME/sysroot
libs=$root/usr/lib/x86_64-linux-gnu

if [ ! -d "$root" ]; then
    echo "VP4R sysroot not found at $root."
    echo "Run: cd $VP4R_REPO && ./vp4r-vm build"
    exit 1
fi

# Create build tree from VP4R base (with QNX patches) if missing
base=$VP4R_HOME/base
if [ ! -d "$BUILD_TREE" ]; then
    echo "Creating SYNC 3 build tree at $BUILD_TREE ..."
    cp -a "$base" "$BUILD_TREE"
    for p in "$VP4R_REPO/patches"/*.patch; do
        [ -f "$p" ] && patch -d "$BUILD_TREE" -p1 < "$p"
    done
fi

# Install machine files
dest=$BUILD_TREE/hw/arm/vp4r
mkdir -p "$dest"
cp "$here/machine/sync3.c"        "$dest/"
cp "$here/machine/dra7_devices.c"  "$dest/"
cp "$here/machine/dra7_devices.h"  "$dest/"
cp "$VP4R_REPO/machine/vp4r_bootrom.h" "$dest/"

# Ensure meson.build and Kconfig include SYNC3
grep -q CONFIG_SYNC3 "$BUILD_TREE/hw/arm/meson.build" || \
    sed -i "/hw_arch += {'arm': arm_ss}/i arm_ss.add(when: 'CONFIG_SYNC3', if_true: files('vp4r/sync3.c'))" \
        "$BUILD_TREE/hw/arm/meson.build"

grep -q 'config SYNC3' "$BUILD_TREE/hw/arm/Kconfig" || \
    cat "$here/machine/Kconfig" >> "$BUILD_TREE/hw/arm/Kconfig"

echo "Building QEMU (bwrap sandbox) ..."
"$root/usr/bin/bwrap" \
    --unshare-user --unshare-pid --unshare-ipc --die-with-parent \
    --tmpfs / --ro-bind /usr /usr --ro-bind /etc /etc \
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64 \
    --proc /proc --dev /dev --tmpfs /tmp \
    --ro-bind "$root" "$root" --bind "$BUILD_TREE" /src \
    --setenv HOME /tmp --setenv LD_LIBRARY_PATH "$libs" \
    --setenv PATH "$root/usr/bin:$root/usr/lib/ccache:/usr/bin:/bin" \
    --chdir /src/build \
    -- ninja -j"${JOBS:-$(nproc)}" qemu-system-arm

echo
echo "Built: $BUILD_TREE/build/qemu-system-arm"
"$BUILD_TREE/build/qemu-system-arm" -M help 2>/dev/null | grep -i sync || true
