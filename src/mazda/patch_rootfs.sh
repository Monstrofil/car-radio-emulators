#!/bin/bash
# patch_rootfs.sh — Patch the Mazda CMU v1 rootfs for QEMU emulation
#
# This script modifies the rootfs ext4 image to boot under QEMU's ARM virt
# machine instead of the original i.MX6Q hardware. Changes are minimal and
# documented here.
#
# Usage: sudo ./patch_rootfs.sh rootfs.img

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IMG="${1:-$SCRIPT_DIR/rootfs.img}"
MNT="/tmp/mnt_mazda_patch"

if [ ! -f "$IMG" ]; then
    echo "ERROR: rootfs image not found: $IMG"
    exit 1
fi

echo "=== Patching rootfs image: $IMG ==="

mkdir -p "$MNT"
mount -o loop "$IMG" "$MNT"
trap "umount '$MNT' 2>/dev/null; rmdir '$MNT' 2>/dev/null" EXIT

# ---------------------------------------------------------------------------
# 1. Create a QEMU-compatible init wrapper
#    The original init_cmu binary has hardcoded i.MX6Q hardware access
#    (Vivante GPU insmod, mchpar1xxx touchscreen, LVDS, NV config, etc.)
#    that will crash/hang in QEMU. We replace init with a shell script that
#    replicates the essential boot sequence (mount, dbus, services) while
#    skipping hardware-specific steps.
# ---------------------------------------------------------------------------
echo "[1/6] Creating QEMU init wrapper..."

cat > "$MNT/sbin/init_qemu" << 'QEMU_INIT'
#!/bin/sh
# Mazda CMU v1 — QEMU-compatible init wrapper
# Replaces init_cmu to skip hardware-specific initialization

export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/jci/bin:/jci/scripts

echo "========================================"
echo " Mazda CMU v1 — QEMU Emulator Boot"
echo " Firmware: MAZ_CMU-150_74.00.324"
echo "========================================"

# --- Mount essential filesystems ---
echo "[init] Mounting filesystems..."
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t tmpfs tmpfs /tmp -o size=128m
mount -t tmpfs tmpfs /run -o size=32m
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mount -t tmpfs tmpfs /dev

# Create essential device nodes if devtmpfs didn't
[ -e /dev/null ]    || mknod /dev/null c 1 3
[ -e /dev/zero ]    || mknod /dev/zero c 1 5
[ -e /dev/console ] || mknod /dev/console c 5 1
[ -e /dev/tty ]     || mknod /dev/tty c 5 0
[ -e /dev/tty0 ]    || mknod /dev/tty0 c 4 0
[ -e /dev/tty1 ]    || mknod /dev/tty1 c 4 1
[ -e /dev/ptmx ]    || mknod /dev/ptmx c 5 2
[ -e /dev/random ]  || mknod /dev/random c 1 8
[ -e /dev/urandom ] || mknod /dev/urandom c 1 9
[ -e /dev/fb0 ]     || mknod /dev/fb0 c 29 0

mkdir -p /dev/pts /dev/shm /dev/mqueue /dev/input
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm

# Create input device symlinks expected by the compositor
# QEMU virt provides /dev/input/event0 (keyboard), event1 (mouse/tablet)
ln -sf /dev/input/event0 /dev/input/filtered-keyboard0 2>/dev/null
ln -sf /dev/input/event1 /dev/input/filtered-mouse0 2>/dev/null
ln -sf /dev/input/event1 /dev/input/filtered-touchscreen0 2>/dev/null

# --- Create required directory structure ---
# /var is a symlink to /tmp/var on this system, so create /tmp/var tree first
echo "[init] Creating directory structure..."
mkdir -p /tmp/var/run/dbus /tmp/var/lib/dbus /tmp/var/log/dumps /tmp/var/lock

# Other tmpfs directories
mkdir -p /tmp/mnt /tmp/mnt/tmp /tmp/mnt/tmp/race /tmp/mnt/data_persist
mkdir -p /tmp/root /tmp/user /tmp/media /tmp/redirlogs

# /data and /data_persist are normally separate eMMC partitions
# In QEMU they're directories in the rootfs
mkdir -p /data /data_persist /data/integration /data/natp/persistence /data/race

# Create data directories expected by services
touch /data/integration/cpugauge_off_flag

# --- Set up hostname ---
hostname mazda-cmu

# --- Network interface ---
echo "[init] Configuring network..."
ifconfig lo 127.0.0.1 up 2>/dev/null
ifconfig eth0 10.0.2.15 netmask 255.255.255.0 up 2>/dev/null

# --- D-Bus system bus ---
echo "[init] Starting D-Bus..."
# Ensure the messagebus user exists (create if missing for QEMU)
grep -q messagebus /etc/passwd || echo "messagebus:x:999:999::/var/run/dbus:/bin/false" >> /etc/passwd
grep -q messagebus /etc/group || echo "messagebus:x:999:" >> /etc/group

# Ensure hmi user exists
grep -q "^hmi:" /etc/passwd || echo "hmi:x:1000:1000::/home/hmi:/bin/sh" >> /etc/passwd
grep -q "^hmi:" /etc/group || echo "hmi:x:1000:" >> /etc/group

# Generate machine-id (/var -> /tmp/var already created above)
if [ ! -f /tmp/var/lib/dbus/machine-id ]; then
    cat /proc/sys/kernel/random/uuid | tr -d '-' > /tmp/var/lib/dbus/machine-id
fi
cp /tmp/var/lib/dbus/machine-id /etc/machine-id 2>/dev/null

# Start system D-Bus
dbus-daemon --system 2>/dev/null &
sleep 1

# Start HMI D-Bus (custom JCI bus for inter-process communication)
export JCI_HMI_BUS="unix:path=/tmp/dbus_hmi_socket"
dbus-daemon --config-file=/etc/dbus-1/hmi.conf 2>/dev/null &
export DBUS_SESSION_BUS_ADDRESS="$JCI_HMI_BUS"
sleep 1

# --- udev ---
echo "[init] Starting udev..."
/usr/sbin/udevd --daemon 2>/dev/null &
sleep 1

# --- Skip hardware-specific modules ---
# Original init_cmu loads these (not available in QEMU):
#   galcore.ko (Vivante GPU), mchpar1xxx.ko (touchscreen),
#   com.jci.cpp.drivers.GpioChip.ko, lvds_drv.ko, cmu_io.ko
# Instead we load generic input modules if available
insmod /lib/modules/*/kernel/drivers/input/evdev.ko 2>/dev/null
insmod /lib/modules/*/kernel/drivers/input/misc/uinput.ko 2>/dev/null

# --- Skip Wayland compositor ---
# The original winston/wayland-viv-compositor requires Vivante GPU EGL
# which cannot run in QEMU. We log this clearly.
echo "[init] NOTE: Wayland compositor (winston) requires Vivante GPU"
echo "[init] NOTE: GUI display is not available in QEMU emulation"
echo "[init] NOTE: All D-Bus services and backend processes will start"

# Create a fake wayland socket so services that check for it don't block
export XDG_RUNTIME_DIR="/tmp"
mkdir -p /tmp/.wayland
touch /tmp/wayland-0 2>/dev/null

# --- NativeGUI controller (D-Bus service for display management) ---
# Skip: requires the compositor
echo "[init] Skipping nativeguictrl (requires compositor)"
# Create its PID file so the service manager doesn't block waiting
echo "0" > /tmp/var/run/nativeguictrl.pid

# Create PID files for external services that init_cmu would start
echo "0" > /tmp/lvds_service.pid
echo "0" > /tmp/dbus_service.pid
echo "0" > /tmp/dbus_hmi.pid

# --- Start the autostart/service manager sequence ---
echo "[init] Starting JCI service manager..."

# Source the profile
[ -f /etc/profile ] && . /etc/profile 2>/dev/null

# Set up JCI environment
export LD_LIBRARY_PATH="/jci/lib:/usr/lib:/lib"
export JCI_HMI_BUS="unix:path=/tmp/dbus_hmi_socket"

# Start the logger
nice -n 19 /jci/jci -b=libjci.so -c=com.jci.cpp.common.logging.Logger \
    --args --config=/config/com/jci/cpp/common/logging/Logger.xml 2>/dev/null &

# Start the Service Manager (normal mode)
echo "[init] Starting Service Manager (sm.conf)..."
/jci/sm/sm -f /jci/sm/sm.conf -e /tmp/smevents.txt 2>/dev/null &

# --- Login console ---
echo ""
echo "========================================"
echo " Mazda CMU v1 Emulator Ready"
echo " Serial console active"
echo " Services starting in background..."
echo "========================================"
echo ""

# Provide a login shell on the serial console
exec /bin/sh
QEMU_INIT

chmod 755 "$MNT/sbin/init_qemu"

# ---------------------------------------------------------------------------
# 2. Set up init symlink
# ---------------------------------------------------------------------------
echo "[2/6] Redirecting init to QEMU wrapper..."

# Back up original
if [ -L "$MNT/sbin/init_target" ]; then
    cp -P "$MNT/sbin/init_target" "$MNT/sbin/init_target.orig" 2>/dev/null || true
fi

# Point init_target at our wrapper
ln -sf init_qemu "$MNT/sbin/init_target"

# ---------------------------------------------------------------------------
# 3. Fix passwd/group for QEMU boot
#    Original /etc/passwd -> /config-mfg/passwd (squashfs on /dev/mtdblock5)
#    That partition doesn't exist in QEMU; replace symlink with actual file.
# ---------------------------------------------------------------------------
echo "[3/6] Creating passwd/group files..."

# Remove the dangling symlink and create actual passwd
rm -f "$MNT/etc/passwd"
cat > "$MNT/etc/passwd" << 'EOF'
root:x:0:0:root:/root:/bin/sh
cmu:x:0:0:root:/root:/bin/sh
service:x:1001:1001:Service User:/root:/bin/false
hmi:x:1002:1002:HMI User:/root:/bin/false
browser:x:1003:1003:Browser User:/root:/bin/false
messagebus:x:999:999:D-Bus:/var/run/dbus:/bin/false
nobody:x:65534:65534:nobody:/nonexistent:/bin/false
EOF

# Create /config-mfg directory with essentials
mkdir -p "$MNT/config-mfg"
cp "$MNT/etc/passwd" "$MNT/config-mfg/passwd"

# Ensure group file exists and has needed groups
if [ ! -f "$MNT/etc/group" ] || [ -L "$MNT/etc/group" ]; then
    rm -f "$MNT/etc/group"
    cat > "$MNT/etc/group" << 'EOF'
root:x:0:
tty:x:5:
disk:x:6:
kmem:x:9:
cdrom:x:11:
dialout:x:18:
video:x:39:
audio:x:63:
user:x:1000:
service:x:1001:
hmi:x:1002:
browser:x:1003:
messagebus:x:999:
EOF
fi

# Create /etc/shadow (needed for login)
cat > "$MNT/etc/shadow" << 'EOF'
root::0:0:99999:7:::
cmu::0:0:99999:7:::
service:*:0:0:99999:7:::
hmi:*:0:0:99999:7:::
browser:*:0:0:99999:7:::
messagebus:*:0:0:99999:7:::
EOF
chmod 640 "$MNT/etc/shadow"

# ---------------------------------------------------------------------------
# 3b. Fix other dangling symlinks
# ---------------------------------------------------------------------------
echo "[3b/6] Fixing dangling symlinks..."

# /etc/resolv.conf -> /tmp/resolv.conf (tmpfs, won't exist at boot)
rm -f "$MNT/etc/resolv.conf"
echo "nameserver 10.0.2.3" > "$MNT/etc/resolv.conf"

# /etc/asound.conf -> /data/asound.conf (separate partition)
rm -f "$MNT/etc/asound.conf"
if [ -f "$MNT/etc/asound.conf.LHD" ]; then
    cp "$MNT/etc/asound.conf.LHD" "$MNT/etc/asound.conf"
fi

# Create /etc/hostname
echo "mazda-cmu" > "$MNT/etc/hostname"

# Create /etc/hosts
cat > "$MNT/etc/hosts" << 'EOF'
127.0.0.1 localhost mazda-cmu
EOF

# ---------------------------------------------------------------------------
# 4. Create a QEMU-specific Wayland compositor config (for future use)
# ---------------------------------------------------------------------------
echo "[4/6] Creating QEMU compositor config..."

cat > "$MNT/etc/wayland/compositor_qemu.conf" << 'EOF'
##############################
# Wayland Compositor Settings
# QEMU emulation mode
##############################

fb = /dev/fb0
background = /usr/share/wayland/wallpaper.png

# QEMU provides event devices for keyboard and mouse
input = /dev/input/event0, /dev/input/event1

geometry = 200, 120
initial-visibility = hide
picking-alpha = 1
xkbmap = /usr/share/wayland/evdev-pc105-us.xkm

# IVI plugin without Vivante-specific output
plugin = ivi, notify, xkb
EOF

# ---------------------------------------------------------------------------
# 5. Create /etc/fstab for QEMU
# ---------------------------------------------------------------------------
echo "[5/6] Creating fstab for QEMU..."

cat > "$MNT/etc/fstab" << 'EOF'
# /etc/fstab — Mazda CMU v1 QEMU
proc            /proc   proc    defaults        0 0
sysfs           /sys    sysfs   defaults        0 0
tmpfs           /tmp    tmpfs   size=128m       0 0
tmpfs           /run    tmpfs   size=32m        0 0
devpts          /dev/pts devpts defaults        0 0
EOF

# ---------------------------------------------------------------------------
# 6. Create helper scripts
# ---------------------------------------------------------------------------
echo "[6/6] Creating helper scripts..."

# Script that JCI checks for board type (return type 1 = standard CMU)
cat > "$MNT/jci/scripts/get_board_type.sh" << 'EOF'
#!/bin/sh
# QEMU emulation: return board type 1 (standard CMU-150)
echo "1"
exit 1
EOF
chmod 755 "$MNT/jci/scripts/get_board_type.sh"

# Ensure the sm binary and jci binary can find their libs
mkdir -p "$MNT/etc/ld.so.conf.d"
cat > "$MNT/etc/ld.so.conf.d/jci.conf" << 'EOF'
/jci/lib
/usr/lib
EOF

# Run ldconfig to update cache
# (Can't run cross-arch ldconfig here, but the wrapper script sets LD_LIBRARY_PATH)

echo ""
echo "=== Rootfs patched successfully ==="
echo "Changes:"
echo "  - /sbin/init_target -> init_qemu (custom QEMU init)"
echo "  - /sbin/init_qemu (new: QEMU-compatible init script)"
echo "  - /etc/wayland/compositor_qemu.conf (new: QEMU wayland config)"
echo "  - /etc/fstab (new: QEMU filesystem table)"
echo "  - /jci/scripts/get_board_type.sh (modified: returns type 1)"
echo "  - /etc/ld.so.conf.d/jci.conf (new: JCI library path)"
echo ""
echo "To restore original init: ln -sf init_cmu /sbin/init_target"
