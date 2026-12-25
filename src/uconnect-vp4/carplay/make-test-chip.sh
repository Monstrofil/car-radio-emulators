#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# make-test-chip.sh DIR [rsa|ec]: a new key and a certificate signed with itself for the test chip: DIR/test.key, DIR/test.pem.
# rsa: like protocol 2 (default), ec: like protocol 3. Never commit them. No iPhone takes them, only stand_in_iphone.py.
set -e
umask 077
mkdir -p "$1"
case ${2:-rsa} in
rsa) key="rsa:1024"; hash=sha1 ;;
ec) key="ec -pkeyopt ec_paramgen_curve:prime256v1 -pkeyopt ec_param_enc:named_curve"; hash=sha256 ;;
*) exit 2 ;;
esac
openssl req -x509 -newkey $key -$hash -nodes -days 3650 -subj "/CN=TEST CHIP - NOT APPLE" \
    -keyout "$1/test.key" -out "$1/test.pem" 2>/dev/null
echo "$1/test.key $1/test.pem"
