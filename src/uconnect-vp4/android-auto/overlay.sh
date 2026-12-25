#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# overlay.sh UPDATE_DIR AA_RECEIVER CERT KEY PHONE_CA|--insecure [--cropped] OUT: a folder for "cmc-vm create UPDATE_DIR
# --overlay OUT", which makes an eMMC image with Android Auto. OUT holds files of the maker's and your key: do not pass it on.
# --cropped: Android Auto's picture dot by dot, only its middle; otherwise all of it, scaled.
set -e
cropped=
[ "$6" != --cropped ] || { cropped=1; set -- "${@:1:5}" "${@:7}"; }
[ $# = 6 ] || { sed -n '3,5s/^# //p' "$0" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
script=$1/primary/usr/share/MMC_IFS_EXTENSION/bin/enum_devices.lua to=$6/mmc0/app
[ -f "$script" ] || { echo "no $script" >&2; exit 1; }
# The only version that this is made for. ../platform/flash/build.py looks at the others
echo "9ecfd96486821287ff44e1e3f7c3e1b97c120b44a73983a9e9ead08f81c4bb83  $script" | sha256sum -c --status ||
    { echo "$script: not the version that this program knows" >&2; exit 1; }
umask 077
# The radio's interface: its films, changed and with Android Auto's page. Stops if they are of another version
films=share/hmi_rov
"$here/../platform/flash/build.py" "$1/primary/usr/share/MMC_IFS_EXTENSION/$films" "$to/$films"
find "$to/share" -type d -exec chmod 755 {} + -o -type f -exec chmod 644 {} +
mkdir -p "$to/bin" "$to/android-auto"
# The radio runs this script right before it looks for USB devices
{ printf 'os.execute("sh /fs/mmc0/app/android-auto/start.sh")\n'; cat "$script"; } > "$to/bin/enum_devices.lua"
install -m 755 "$2" "$to/android-auto/aa-receiver"
install -m 755 "$here"/{start,files}.sh "$here/../platform/hook.sh" "$to/android-auto"
install -m 644 "$here"/../platform/{radio,car}.lua "$to/android-auto"
install -m 644 "$3" "$to/android-auto/radio.pem"
install -m 600 "$4" "$to/android-auto/radio.key"
# whom the radio trusts with a phone's certificate. --insecure is for tests: it takes every phone
rm -f "$to/android-auto/insecure" "$to/android-auto/phone-ca.pem"
if [ "$5" = --insecure ]; then : > "$to/android-auto/insecure"
else install -m 644 "$5" "$to/android-auto/phone-ca.pem"; fi
rm -f "$to/android-auto/cropped"
[ -z "$cropped" ] || : > "$to/android-auto/cropped"
chmod 755 "$to/bin/enum_devices.lua"
