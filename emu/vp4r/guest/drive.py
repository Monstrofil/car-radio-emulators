#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Drive the car of a running VM: gear, speed, day or night, and the telephone's
cable. Runs in the VM's sandbox. It tells the virtual RH850, which passes it to the
radio; the cable is a property of the telephone in QEMU."""
import argparse
import socket
import sys

from boot import INPUT_QMP, RH850_CONTROL, TELEPHONE, Qmp
from rh850 import GEARS, drive_signal


def main():
    parser = argparse.ArgumentParser(prog="vp4r-vm car")
    commands = parser.add_subparsers(dest="name", required=True)
    commands.add_parser("gear").add_argument("value", choices=GEARS)
    commands.add_parser("speed").add_argument("value", metavar="KMH")
    commands.add_parser("light").add_argument("value", choices=("day", "night"))
    commands.add_parser("cable").add_argument("value", choices=("out", "in"))
    args = parser.parse_args()
    if args.name == "cable":
        Qmp(INPUT_QMP)("qom-set", path=TELEPHONE, property="unplugged",
                       value=args.value == "out")
        return
    try:
        drive_signal(args.name, args.value)
    except ValueError:
        parser.error("no speed of a car: " + args.value)
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as control:
        try:
            control.connect(RH850_CONTROL)
        except OSError:
            sys.exit("vp4r-vm: this VM is not running")
        control.send(("%s %s" % (args.name, args.value)).encode())


if __name__ == "__main__":
    main()
