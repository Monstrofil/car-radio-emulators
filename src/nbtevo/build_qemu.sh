#!/bin/sh
# Build QEMU with the NBT EVO machine (-M nbtevo) beside the SYNC 3 one, whose
# SoC code it shares. Options are those of ../ford/build_qemu.sh, but WORK is
# ~/.cache/nbtevo-qemu if it is not set.
WORK=${WORK:-${XDG_CACHE_HOME:-$HOME/.cache}/nbtevo-qemu}
export WORK
here=$(cd "$(dirname "$0")" && pwd)
export EXTRA="$here/machine" NAME=nbtevo
exec "$here/../ford/build_qemu.sh"
