#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run a program that handles what an untrusted guest says in a sandbox.
#
# usage: cage.sh [--keep-fd N]... [BWRAP ARGS] -- COMMAND
#
# The command has no network, no capabilities and no way to get any, no other
# process in sight, of the files only /usr and what the bubblewrap arguments
# name, of /etc only what the libraries read, of the environment only the names
# below, and no open file but its standard ones and those named with --keep-fd.
#
# BWRAP         the bubblewrap program, if it is not in the PATH
# CAGE_MEMORY   the most memory, default 4G. It takes systemd to set this limit;
#               without it there is none
set -eu
bwrap=$(command -v "${BWRAP:-bwrap}") || {
    echo "cage.sh: no bubblewrap (install it, or name it in BWRAP)" >&2
    exit 1; }

keep=' 0 1 2 255 '                      # 255: this script, closed by exec
while [ "${1:-}" = --keep-fd ]; do
    keep+="$2 "; shift 2
done
args=()
while [ $# -gt 0 ] && [ "$1" != -- ]; do
    args+=("$1"); shift
done
[ $# -gt 1 ] || { echo "usage: cage.sh [BWRAP ARGS] -- COMMAND" >&2; exit 2; }

for f in /etc/ld.so.cache /etc/alternatives /etc/fonts /etc/localtime; do
    args=(--ro-bind-try "$f" "$f" "${args[@]}")
done
for v in LANG LC_ALL TERM TZ; do
    [ -z "${!v+x}" ] || args=(--setenv "$v" "${!v}" "${args[@]}")
done

limit=()
if [ -d /run/systemd/system ] && command -v systemd-run >/dev/null; then
    limit=(systemd-run --quiet --scope --collect
           -p "MemoryMax=${CAGE_MEMORY:-4G}" -p MemorySwapMax=0 -p TasksMax=300)
    [ "$(id -u)" = 0 ] || limit+=(--user)
    "${limit[@]}" -- true 2>/dev/null || limit=()
fi

# what the caller has open is not for the command
for f in /proc/self/fd/*; do
    n=${f##*/}
    [[ $keep = *" $n "* ]] || exec {n}>&-
done
# /proc is read only: uid 0 of the host could write to /proc/sys otherwise. The
# command is process 1, so there is no program of the host in /proc/1/exe.
exec "${limit[@]}" "$bwrap" \
    --unshare-all --unshare-user --disable-userns --die-with-parent \
    --as-pid-1 --new-session --cap-drop ALL --uid 1000 --gid 1000 --clearenv \
    --setenv HOME /tmp --setenv PATH /usr/bin:/bin \
    --tmpfs / --ro-bind /usr /usr \
    --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib64 /lib64 \
    --proc /proc --remount-ro /proc --dev /dev --tmpfs /tmp \
    "${args[@]}" --remount-ro / "$@"
