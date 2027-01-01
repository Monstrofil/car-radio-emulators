#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# overlay.sh UPDATE_DIR AA_RECEIVER CERT KEY PHONE_CA|--insecure [--cropped] [--carplay CP_RECEIVER [--components FILE] [--mfi-dir DIR]] OUT:
# a folder for "cmc-vm create UPDATE_DIR --overlay OUT", which makes an eMMC image with Android Auto. OUT holds files of the
# maker's and your key: do not pass it on.
# --cropped: the picture of Android Auto dot by dot, only its middle; otherwise all of it, scaled, as an iPhone's always is.
# --carplay: CarPlay too, with the program that ../carplay/build.sh makes. --components: see ../CARPLAY.md. Without it an iPhone is
# an iPod for this radio, as ever.
usage() { sed -n '3,8s/^# //p' "$0" >&2; exit 2; }
set -e
cropped= carplay= components= mfi_dir=
[ $# -ge 6 ] || usage
update=$1 receiver=$2 cert=$3 key=$4 ca=$5; shift 5
while [ $# -gt 1 ]; do
    case $1 in
    --cropped) cropped=1; shift ;;
    --carplay) carplay=$2; shift 2 ;;
    --components) components=$2; shift 2 ;;
    --mfi-dir) mfi_dir=$2; shift 2 ;;
    *) usage ;;
    esac
done
[ $# = 1 ] && [ -z "$components" -o -n "$carplay" ] && [ -z "$mfi_dir" -o -n "$carplay" ] || usage
here=$(cd "$(dirname "$0")" && pwd)
script=$update/primary/usr/share/MMC_IFS_EXTENSION/bin/enum_devices.lua to=$1/mmc0/app
[ -f "$script" ] || { echo "no $script" >&2; exit 1; }
# The only version that this is made for. ../platform/flash/build.py looks at the others
echo "9ecfd96486821287ff44e1e3f7c3e1b97c120b44a73983a9e9ead08f81c4bb83  $script" | sha256sum -c --status ||
    { echo "$script: not the version that this program knows" >&2; exit 1; }
umask 077
# The radio's interface: its films, changed and with the page for phones. Stops if they are of another version
films=share/hmi_rov
"$here/../platform/flash/build.py" "$update/primary/usr/share/MMC_IFS_EXTENSION/$films" "$to/$films"
find "$to/share" -type d -exec chmod 755 {} + -o -type f -exec chmod 644 {} +
rm -rf "$to/carplay"
mkdir -p "$to/bin" "$to/android-auto" ${carplay:+"$to/carplay"}
# The radio runs this script right before it looks for USB devices
{
    printf 'os.execute("sh /fs/mmc0/app/%s/start.sh")\n' android-auto ${carplay:+carplay}
    cat "$script"
} > "$to/bin/enum_devices.lua"
install -m 755 "$receiver" "$to/android-auto/aa-receiver"
later=$(dirname "$receiver")/later                  # from the same build
install -m 755 "$here/start.sh" "$here/../platform/hook.sh" "$to/android-auto"
install -m 755 "$later" "$to/android-auto/io-fs-media"
install -m 644 "$here"/../platform/{radio,car}.lua "$to/android-auto"
install -m 644 "$cert" "$to/android-auto/radio.pem"
install -m 600 "$key" "$to/android-auto/radio.key"
# whom the radio trusts with a phone's certificate. --insecure is for tests: it takes every phone
rm -f "$to/android-auto/insecure" "$to/android-auto/phone-ca.pem"
if [ "$ca" = --insecure ]; then : > "$to/android-auto/insecure"
else install -m 644 "$ca" "$to/android-auto/phone-ca.pem"; fi
if [ -n "$carplay" ]; then
    install -m 755 "$carplay" "$to/carplay/cp-receiver"
    install -m 755 "$here/../carplay/start.sh" "$to/carplay"
    for name in io-fs-media io-audio; do install -m 755 "$later" "$to/carplay/$name"; done
    [ -z "$components" ] || install -m 644 "$components" "$to/carplay/components"
    if [ -n "$mfi_dir" ]; then
        install -d -m 700 "$to/carplay/mfi"
        install -m 600 "$mfi_dir/certificate.p7b" "$to/carplay/mfi/certificate.p7b"
        install -m 600 "$mfi_dir/identity.pk8" "$to/carplay/mfi/identity.pk8"
    fi
fi
rm -f "$to/android-auto/cropped"
[ -z "$cropped" ] || : > "$to/android-auto/cropped"
chmod 755 "$to/bin/enum_devices.lua"
