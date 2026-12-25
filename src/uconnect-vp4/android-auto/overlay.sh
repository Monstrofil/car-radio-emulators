#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# overlay.sh UPDATE_DIR AA_RECEIVER CERT KEY PHONE_CA|--insecure OUT: a folder for "cmc-vm create UPDATE_DIR
# --overlay OUT", which makes an eMMC image with Android Auto. OUT holds the maker's file enum_devices.lua and your key: do not pass it on.
set -e
[ $# = 6 ] || { sed -n '3,4s/^# //p' "$0" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
script=$1/primary/usr/share/MMC_IFS_EXTENSION/bin/enum_devices.lua to=$6/mmc0/app
[ -f "$script" ] || { echo "no $script" >&2; exit 1; }
umask 077
mkdir -p "$to/bin" "$to/android-auto"
# The radio runs this script right before it looks for USB devices
{ printf 'os.execute("sh /fs/mmc0/app/android-auto/start.sh &")\n'; cat "$script"; } > "$to/bin/enum_devices.lua"
install -m 755 "$2" "$to/android-auto/aa-receiver"
install -m 755 "$here"/{start,hook}.sh "$to/android-auto"
install -m 644 "$here"/{radio,car}.lua "$to/android-auto"
install -m 644 "$3" "$to/android-auto/radio.pem"
install -m 600 "$4" "$to/android-auto/radio.key"
# whom the radio trusts with a phone's certificate. --insecure is for tests: it takes every phone
rm -f "$to/android-auto/insecure" "$to/android-auto/phone-ca.pem"
if [ "$5" = --insecure ]; then : > "$to/android-auto/insecure"
else install -m 644 "$5" "$to/android-auto/phone-ca.pem"; fi
chmod 755 "$to/bin/enum_devices.lua"
