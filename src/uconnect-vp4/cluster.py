#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the radio sends to the instrument cluster, from the emulated V850's log (vm*/ioc.log): the texts of its channel 18
and the fields for navigation of its channel 6, one a line. What a car makes of them is not known here.

usage: cluster.py [LOG]     LOG "-" or none: the standard input, e.g. "tail -f vm/ioc.log | ./cluster.py" """
import sys

LINES = {0: "clear", 1: "sound 1", 2: "sound 2", 3: "sound 3", 4: "sound 4",
         5: "telephone 1", 6: "telephone 2", 7: "telephone 3", 8: "telephone 4"}
# identifier on channel 6: name in canservice's table, the names of its values
UNITS = {0: "-", 1: "mi", 2: "ft", 3: "km", 4: "m", 5: "yd"}
FIELDS = {0x044: ("NAV_GUIDANCE_MD", {0: "off", 1: "on"}), 0x016: ("T_BY_T_ON", {0: "off", 1: "on"}),
          0x017: ("TURN_COMP", {}), 0x018: ("NAV_ARROW", {}), 0x014: ("DIST_TO_TURN", {}), 0x015: ("UNITS", UNITS),
          0x120: ("DIST_TO_DEST", {}), 0x121: ("DIST_UNITS", UNITS), 0x036: ("NAV_GrpNum", {}), 0x037: ("NAV_GrpTyp", {}),
          0x038: ("NAV_HiGrpMark", {}), 0x039: ("NAV_TEXT", {})}


def can(data):
    """Channel 6: (name, bytes) of each field. A group is its length, 4 bits of length and 12 of identifier, data"""
    while data and 3 <= data[0] <= len(data):
        number = (data[1] & 0xf) << 8 | data[2]
        if number in FIELDS:
            yield number, data[3:data[0]]
        data = data[data[0]:]


def told(lines):
    """The texts for a person, one by one"""
    parts = {}
    for line in lines:
        words = line.split()
        if len(words) != 3 or words[0] != ">" or words[1] not in ("6", "18"):
            continue
        data = bytes.fromhex(words[2])
        if words[1] == "18":
            if data[0] == 0x49 and len(data) == 3 + 2 * data[1]:
                yield 'text %s: "%s"' % (LINES.get(data[2], data[2]), data[3:].decode("utf-16-be", "replace"))
            continue
        for number, value in can(data):
            name, words = FIELDS[number]
            if name.startswith("NAV_Grp") or name == "NAV_HiGrpMark":
                parts[name] = value[0]
            elif name == "NAV_TEXT":            # the last character first, each with its low byte first
                if parts.get("NAV_HiGrpMark"):
                    parts["text"] = ""
                parts["text"] = parts.get("text", "") + value.decode("utf-16-le", "replace")[::-1]
                if not parts.get("NAV_GrpNum"):
                    yield 'nav text %s: "%s"' % (parts.get("NAV_GrpTyp"), parts["text"].rstrip("\0 "))
            else:
                value = int.from_bytes(value, "big")
                yield "nav %s: %s" % (name, words.get(value, value))


if __name__ == "__main__":
    name = sys.argv[1] if len(sys.argv) > 1 else "-"
    with sys.stdin if name == "-" else open(name, errors="replace") as log:
        for text in told(iter(log.readline, "")):
            print(text, flush=True)
