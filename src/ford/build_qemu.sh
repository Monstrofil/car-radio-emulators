#!/bin/sh
# Build QEMU 10.0.16 with the SYNC 3 machine (-M sync3).
#
#   BUILD_TREE   QEMU source tree to build in; created from QEMU_BASE if missing
#   QEMU_BASE    configured, unpatched QEMU 10.0.16 tree
#   SYSROOT      libraries and build tools (bwrap, ninja) for the build sandbox
#   JOBS         parallel jobs, default 4 (the build host is shared)
set -e
here=$(cd "$(dirname "$0")" && pwd)

BUILD_TREE=${BUILD_TREE:-/srv/ford-build}
QEMU_BASE=${QEMU_BASE:-/srv/vp4r/cache/base}
SYSROOT=${SYSROOT:-/srv/vp4r/cache/sysroot}
libs=$SYSROOT/usr/lib/x86_64-linux-gnu

if [ ! -x "$SYSROOT/usr/bin/bwrap" ]; then
    echo "No build sysroot at $SYSROOT (set SYSROOT)." >&2
    exit 1
fi

if [ ! -f "$BUILD_TREE/meson.build" ]; then
    echo "Creating the build tree $BUILD_TREE from $QEMU_BASE ..."
    mkdir -p "$BUILD_TREE"
    cp -a "$QEMU_BASE/." "$BUILD_TREE/"
    for p in "$here"/patches/*.patch; do
        patch -d "$BUILD_TREE" -p1 < "$p"
    done
fi

# Machine sources. The base tree may carry the VP4R machine: take it out.
arm=$BUILD_TREE/hw/arm
mkdir -p "$arm/sync3"
rsync -rc --delete --include='*.[ch]' --exclude='*' "$here/machine/" "$arm/sync3/"
rsync -rc --delete --exclude=build --exclude=tests --exclude=tools \
    "$here/gpu/" "$arm/sync3-gpu/"
sources=$(cd "$here/machine" && ls ./*.c | sed "s|^\./\(.*\)|'sync3/\1'|" | paste -sd, -)
line="arm_ss.add(when: 'CONFIG_SYNC3', if_true: [files($sources), vp4r_gpu])"
if ! grep -qxF "$line" "$arm/meson.build"; then
    sed -i "/CONFIG_SYNC3\|CONFIG_VP4R\|^subdir('sync3-gpu')/d" "$arm/meson.build"
    sed -i "/^hw_arch += {'arm': arm_ss}/i subdir('sync3-gpu')\n$line" "$arm/meson.build"
fi
if ! grep -q '^config SYNC3' "$arm/Kconfig"; then
    cat "$here/machine/Kconfig" >> "$arm/Kconfig"
fi

nice "$SYSROOT/usr/bin/bwrap" \
    --unshare-user --unshare-pid --unshare-ipc --die-with-parent \
    --tmpfs / --ro-bind /usr /usr --ro-bind /etc /etc \
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64 \
    --proc /proc --dev /dev --tmpfs /tmp \
    --ro-bind "$SYSROOT" "$SYSROOT" --bind "$BUILD_TREE" /src \
    --setenv HOME /tmp --setenv LD_LIBRARY_PATH "$libs" \
    --setenv PATH "$SYSROOT/usr/bin:$SYSROOT/usr/lib/ccache:/usr/bin:/bin" \
    --chdir /src/build \
    -- ninja -j"${JOBS:-4}" qemu-system-arm hw/arm/sync3-gpu/sgx-vulkan

# the process that draws: looked for beside QEMU
cp -u "$BUILD_TREE/build/hw/arm/sync3-gpu/sgx-vulkan" "$BUILD_TREE/build/"
echo "Built: $BUILD_TREE/build/qemu-system-arm"
