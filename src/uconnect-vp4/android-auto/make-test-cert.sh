#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# make-test-cert.sh DIR: a new key and a certificate signed with itself, for tests: DIR/radio.key, DIR/radio.pem.
# Never commit them. Google's app will probably refuse them; the stand-in app takes them.
set -e
umask 077
mkdir -p "$1"
openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 3650 -subj "/CN=Test radio" \
    -keyout "$1/radio.key" -out "$1/radio.pem" 2>/dev/null
echo "$1/radio.key $1/radio.pem"
