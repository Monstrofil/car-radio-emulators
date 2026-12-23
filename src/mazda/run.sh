#!/bin/bash
# run.sh — Launch the Mazda CMU v1 emulator in QEMU
#
# Mazda Connect CMU v1 (cmu150_NA_74.00.324)
# SoC: Freescale i.MX6Q (Cortex-A9) → emulated as ARM virt (Cortex-A9)
# Firmware: Linux 3.0.35 / JCI service framework / Opera-based GUI
#
# Usage:
#   ./run.sh              # Normal boot (serial console)
#   ./run.sh --vnc        # Boot with VNC display on :0 (port 5900)
#   ./run.sh --graphic    # Boot with SDL window (needs X/Wayland)
#   ./run.sh --debug      # Boot with GDB server on port 1234
#   ./run.sh --help       # Show this help

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# --- Configuration ---
KERNEL="${SCRIPT_DIR}/zImage"
ROOTFS="${SCRIPT_DIR}/rootfs.img"
MEMORY="512"  # MB — original CMU has 512MB DDR3
CPU="cortex-a15"  # QEMU virt requires Cortex-A15 (original i.MX6Q was Cortex-A9)
SMP="4"           # i.MX6Q is quad-core

# Kernel command line matching original + QEMU adjustments
# Original: console=ttymxc1,115200 lpj=8495104 ldb=sin0 loglevel=3
#           usbcore.authorized_default=0 panic=23 mxc_vpu_mempool.max_instances=3
# QEMU:    console=ttyAMA0 (PL011 UART) + init=/sbin/init
CMDLINE="console=ttyAMA0,115200 root=/dev/vda rw rootfstype=ext4 rootwait init=/sbin/init loglevel=7 panic=23"

# Parse arguments
DISPLAY_OPT="-nographic"
EXTRA_OPTS=""
VNC_PORT=""

for arg in "$@"; do
    case "$arg" in
        --vnc)
            DISPLAY_OPT="-display vnc=:0"
            VNC_PORT="5900"
            ;;
        --vnc=*)
            VNC_NUM="${arg#--vnc=}"
            DISPLAY_OPT="-display vnc=:${VNC_NUM}"
            VNC_PORT=$((5900 + VNC_NUM))
            ;;
        --graphic|--sdl)
            DISPLAY_OPT="-display sdl"
            ;;
        --debug)
            EXTRA_OPTS="${EXTRA_OPTS} -s -S"
            echo "GDB server listening on localhost:1234"
            echo "Connect with: arm-linux-gnueabihf-gdb -ex 'target remote :1234'"
            ;;
        --help|-h)
            echo "Mazda CMU v1 Emulator"
            echo ""
            echo "Usage: $0 [options]"
            echo ""
            echo "Options:"
            echo "  --vnc[=N]   Enable VNC display on port 5900+N (default N=0)"
            echo "  --graphic   Use SDL display window (needs X/Wayland)"
            echo "  --debug     Enable GDB server on port 1234"
            echo "  --help      Show this help"
            echo ""
            echo "The emulator provides:"
            echo "  - Serial console on stdin/stdout (or via telnet on serial port)"
            echo "  - Network via QEMU user-mode (10.0.2.x, host SSH on port 2222)"
            echo "  - VNC display on port 5900 (with --vnc)"
            echo ""
            echo "Firmware: MAZ_CMU-150_74.00.324 (NA)"
            echo "Kernel:   Linux 4.19.x for QEMU ARM virt"
            echo "Machine:  ARM virt (Cortex-A9 quad-core, 512MB RAM)"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg"
            echo "Use --help for usage information"
            exit 1
            ;;
    esac
done

# --- Verify files exist ---
if [ ! -f "$KERNEL" ]; then
    echo "ERROR: Kernel not found: $KERNEL"
    echo "Build the kernel first (see README.md)."
    exit 1
fi
if [ ! -f "$ROOTFS" ]; then
    echo "ERROR: Rootfs image not found: $ROOTFS"
    echo "Create it from the firmware (see README.md)."
    exit 1
fi

# --- Print banner ---
echo "╔══════════════════════════════════════════════╗"
echo "║   Mazda Connect CMU v1 — QEMU Emulator      ║"
echo "║   Firmware: MAZ_CMU-150_74.00.324 (NA)       ║"
echo "║   SoC: i.MX6Q → ARM virt (Cortex-A9 × 4)    ║"
echo "╚══════════════════════════════════════════════╝"
echo ""
echo "Machine:  ARM virt, ${CPU} × ${SMP}, ${MEMORY}MB RAM"
echo "Kernel:   ${KERNEL}"
echo "Rootfs:   ${ROOTFS}"
echo "Display:  ${DISPLAY_OPT}"
[ -n "$VNC_PORT" ] && echo "VNC:      localhost:${VNC_PORT}"
echo "Network:  10.0.2.x (host SSH: localhost:2222)"
echo ""
echo "Press Ctrl-A X to exit QEMU"
echo "==========================================="
echo ""

# --- Launch QEMU ---
exec qemu-system-arm \
    -M virt \
    -cpu "${CPU}" \
    -smp "${SMP}" \
    -m "${MEMORY}" \
    -kernel "${KERNEL}" \
    -append "${CMDLINE}" \
    \
    -drive file="${ROOTFS}",format=raw,if=none,id=rootdisk \
    -device virtio-blk-device,drive=rootdisk \
    \
    -netdev user,id=net0,hostfwd=tcp::2222-:22,hostfwd=tcp::9091-:9091 \
    -device virtio-net-device,netdev=net0 \
    \
    ${DISPLAY_OPT} \
    -serial mon:stdio \
    \
    ${EXTRA_OPTS}
