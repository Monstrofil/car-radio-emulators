#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Assemble bootrom.S into dra7_bootrom.h with GNU binutils.
set -e
cd "$(dirname "$0")"
cross=${CROSS:-arm-none-eabi-}          # any ARMv7 binutils
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
"${cross}as" -mfpu=neon -o "$t/o" bootrom.S
"${cross}ld" -Ttext=0x40000000 -e _start -o "$t/elf" "$t/o"
"${cross}objcopy" -O binary -j .text "$t/elf" "$t/bin"
{
    echo "/* Generated from bootrom.S by gen-bootrom.sh; linked at 0x40000000. */"
    echo "static const uint32_t dra7_bootrom[] = {"
    od -An -v -tx4 -w16 "$t/bin" | sed 's/ \([0-9a-f]\{8\}\)/ 0x\1,/g; s/^/   /'
    echo "};"
} > dra7_bootrom.h
