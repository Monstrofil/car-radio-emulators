#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The hook of aa-receiver: see radio.lua beside it
exec /usr/bin/lua "${0%/*}/radio.lua" "$@"
