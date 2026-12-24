#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Press the buttons and turn the knobs of a running VM's front panel: runs in
its sandbox, talks to QEMU.

It moves the pointer of the panel's console to the control and clicks or turns
the wheel there, so that everything goes the way of a click in the window. The
panel says itself where its controls are.
"""
import argparse
import sys
import time

from boot import INPUT_QMP, PANEL, Qmp

KNOBS = ("volume", "tune", "fan")
ABS_MAX = 0x7fff            # QEMU's range for an absolute pointer axis
STEP = 0.03                 # seconds from one step of a knob to the next


def controls(qmp):
    """The picture's size and {name: (x, y)}"""
    lines = qmp("qom-get", path="/machine/peripheral/" + PANEL,
                property="controls").splitlines()
    fields = {name: (int(x), int(y)) for name, x, y in map(str.split, lines)}
    return fields.pop("size"), fields


def main():
    parser = argparse.ArgumentParser(prog="vp4r-vm")
    commands = parser.add_subparsers(dest="command", required=True)
    key = commands.add_parser("key")
    key.add_argument("name", nargs="?", help="without it: list them")
    key.add_argument("--hold", type=float, default=0.2, metavar="S",
                     help="seconds that it stays pressed (default 0.2)")
    knob = commands.add_parser("knob")
    knob.add_argument("name", choices=KNOBS)
    knob.add_argument("steps", type=int, help="above 0: clockwise")
    args = parser.parse_args()
    if args.command == "knob" and not 0 < abs(args.steps) < 128:
        parser.error("1 to 127 steps, or -1 to -127")
    qmp = Qmp(INPUT_QMP)
    size, places = controls(qmp)
    keys = [name for name in places if name not in KNOBS]
    if args.command == "key" and args.name not in keys:
        print("\n".join(keys))
        sys.exit("vp4r-vm: no button %s" % args.name if args.name else 0)

    def send(*events):
        qmp("input-send-event", device=PANEL, events=list(events))

    def button(name, down):
        return {"type": "btn", "data": {"button": name, "down": down}}

    pointer = [{"type": "abs", "data": {
                    "axis": axis,
                    "value": round((pixel + 0.5) * ABS_MAX / length)}}
               for axis, pixel, length in zip("xy", places[args.name], size)]
    if args.command == "key":
        send(*pointer, button("left", True))
        time.sleep(args.hold)
        send(button("left", False))
        return
    wheel = "wheel-up" if args.steps > 0 else "wheel-down"
    for _ in range(abs(args.steps)):
        send(*pointer, button(wheel, True))
        send(button(wheel, False))
        time.sleep(STEP)


if __name__ == "__main__":
    main()
