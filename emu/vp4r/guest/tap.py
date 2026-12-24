#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Touch the screen of a running VM: runs in its sandbox, talks to QEMU.

Coordinates are pixels of the picture the VM shows (a screenshot, a VNC
window), from the top left corner.
"""
import argparse
import sys
import time

from boot import INPUT_QMP, Qmp

SCREEN = "/tmp/tap-screen.ppm"
STEP = 0.02                 # seconds between two positions of a drag
ABS_MAX = 0x7fff            # QEMU's range for an absolute pointer axis


def screen_size(qmp):
    qmp("screendump", filename=SCREEN)
    with open(SCREEN, "rb") as picture:
        magic, width, height = picture.read(32).split()[:3]
    if magic != b"P6":
        sys.exit("vp4r-vm: unexpected screendump format")
    return int(width), int(height)


def main():
    parser = argparse.ArgumentParser(prog="vp4r-vm tap")
    parser.add_argument("x", type=int)
    parser.add_argument("y", type=int)
    parser.add_argument("--hold", type=float, default=0.2,
                        help="seconds the finger stays down (default 0.2)")
    parser.add_argument("--to", type=int, nargs=2, metavar=("X", "Y"),
                        help="drag there; --hold is the time of the way")
    args = parser.parse_args()
    qmp = Qmp(INPUT_QMP)
    width, height = screen_size(qmp)
    end_x, end_y = args.to or (args.x, args.y)
    if not (0 <= args.x < width and 0 <= args.y < height and
            0 <= end_x < width and 0 <= end_y < height):
        sys.exit("vp4r-vm: the screen is %d x %d" % (width, height))

    def axis(name, pixel, size):
        return {"type": "abs", "data": {
            "axis": name, "value": round((pixel + 0.5) * ABS_MAX / size)}}

    def button(down):
        return {"type": "btn", "data": {"button": "left", "down": down}}

    qmp("input-send-event", events=[axis("x", args.x, width),
                                    axis("y", args.y, height), button(True)])
    steps = max(1, round(args.hold / STEP)) if args.to else 1
    for step in range(1, steps + 1):
        time.sleep(args.hold / steps)
        if args.to:
            qmp("input-send-event", events=[
                axis("x", args.x + (end_x - args.x) * step / steps, width),
                axis("y", args.y + (end_y - args.y) * step / steps, height)])
    if args.to:
        time.sleep(STEP)
    qmp("input-send-event", events=[button(False)])
    print("%s %d,%d of %d x %d" % ("dragged from" if args.to else "tapped",
                                   args.x, args.y, width, height))


if __name__ == "__main__":
    main()
