#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Turn a knob of a running VM's front panel: runs in its sandbox, talks to
rh850.py, because in the unit the RH850 reads the knobs.

The numbers are those of the table in the HMI's libui_gtf_plugin.so.
"""
import argparse
import socket
import struct
import sys

from boot import RH850_KNOBS

KNOBS = {"volume": 9000, "tune": 9001, "9002": 9002}

parser = argparse.ArgumentParser(prog="vp4r-vm knob")
parser.add_argument("knob", choices=KNOBS)
parser.add_argument("steps", type=int, help="above 0: clockwise")
args = parser.parse_args()
if not 0 < abs(args.steps) < 128:
    parser.error("1 to 127 steps, or -1 to -127")
with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as out:
    try:
        out.sendto(struct.pack("<Hb", KNOBS[args.knob], args.steps), RH850_KNOBS)
    except OSError:
        sys.exit("vp4r-vm: no VM is running")
