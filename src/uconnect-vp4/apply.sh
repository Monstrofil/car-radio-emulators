#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Add the harman-cmc machine to a QEMU source tree. usage: apply.sh QEMU_SRC (safe to repeat)
set -e
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1/hw/arm/cmc/usse"
for f in "$here"/hw/*; do
    cmp -s "$f" "$1/hw/arm/cmc/$(basename "$f")" || cp "$f" "$1/hw/arm/cmc/"
done
# the interpreter of the GPU's shader programs
for f in "$here"/gpu/usse/*.[ch]; do
    cmp -s "$f" "$1/hw/arm/cmc/usse/$(basename "$f")" || cp "$f" "$1/hw/arm/cmc/usse/"
done
# shared with the VP4R's emulator: the Android telephone on USB, and the queue for programs that read slowly
for f in usb_accessory_phone.c phone_mtp.c phone_mtp.h chr_queue.c chr_queue.h; do
    cmp -s "$here/../../emu/vp4r/machine/$f" "$1/hw/arm/cmc/$f" || cp "$here/../../emu/vp4r/machine/$f" "$1/hw/arm/cmc/"
done
grep -q HARMAN_CMC "$1/hw/arm/Kconfig" || cat >> "$1/hw/arm/Kconfig" <<'EOF'

config HARMAN_CMC
    bool
    default y
    depends on TCG && ARM
    select AT24C
    select I2C
    select SD
    select SSI
    select USB_EHCI_SYSBUS
EOF
sed -n '/^config HARMAN_CMC/,$p' "$1/hw/arm/Kconfig" | grep -q USB_OHCI_SYSBUS ||
    sed -i '/^config HARMAN_CMC/,$ s/^    select USB_EHCI_SYSBUS$/&\n    select USB_OHCI_SYSBUS/' "$1/hw/arm/Kconfig"
grep -q "subdir('cmc')" "$1/hw/arm/meson.build" || echo "subdir('cmc')" >> "$1/hw/arm/meson.build"
# faster card reads: host requests of 64 KiB, no drive check for every byte
grep -q SD_READ_AHEAD "$1/hw/sd/sd.c" || patch -d "$1" -p1 < "$here/sd-read-ahead.patch"
# cards of a real size, not only powers of two
grep -q SD_ANY_SIZE "$1/hw/sd/sd.c" || patch -d "$1" -p1 < "$here/sd-any-size.patch"
# sleep in the QNX kernel's idle loop, which has no WFI, instead of using a whole host CPU
grep -q IDLE_BRANCH "$1/target/arm/tcg/translate.c" || patch -d "$1" -p1 < "$here/idle-branch.patch"
# after a large page flush QEMU could still run the code of a library that is no longer mapped there
grep -q "flush_all |= tlb_flush_page_locked" "$1/accel/tcg/cputlb.c" || patch -d "$1" -p1 < "$here/tlb-jump-cache.patch"
