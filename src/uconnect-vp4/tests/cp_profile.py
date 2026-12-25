#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Makes a table of what cp_profile.c counted: cp_profile.py COUNTS PROGRAM.debug [FROM TO [PICTURES]]

FROM and TO are the numbers of two marks. As a library: symbols(FILE), parts(COUNTS), between(a, b, symbols)."""
import bisect
import collections
import os
import struct
import sys

# Whose work a function is, by the source file. Files that are not here belong to the decoder
GROUPS = {"cp_radio.c": "the test's own sums", "musb.c": "the port's driver", "port_qnx.c": "the port's driver", "net_usb.c": "connections, Bonjour",
          "mdns.c": "connections, Bonjour", "monocypher.c": "the seal", "monocypher-ed25519.c": "the seal"}
GROUPS.update({n + ".c": "USB device, network blocks" for n in ("gadget", "ncm", "role")})
GROUPS.update({n + ".c": "session" for n in ("main", "host", "loop", "session", "media", "info", "plist", "pair", "crypto", "accessory", "iap2", "chip", "chip_qnx")})


def lwip_files():
    for _, _, names in os.walk(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../carplay/lwip")):
        for n in names:
            if n != "mem.c":                        # the decoder has one too, and lwIP's is hardly used
                GROUPS[n] = "lwIP"


lwip_files()


def symbols(name):
    """(addresses, [(end, function, source file)])"""
    with open(name, "rb") as f:
        elf = f.read()
    at, size, count = struct.unpack_from("<I", elf, 32)[0], *struct.unpack_from("<HH", elf, 46)
    heads = [struct.unpack_from("<10I", elf, at + i * size) for i in range(count)]
    table = next(h for h in heads if h[1] == 2)
    names, file, found = heads[table[6]][4], "?", []
    for i in range(table[4], table[4] + table[5], 16):
        name, value, length, info, _, section = struct.unpack_from("<IIIBBH", elf, i)
        text = elf[names + name:elf.index(b"\0", names + name)].decode()
        if info & 15 == 4:
            file = text
        elif text[:1] != "$" and info & 15 in (0, 2) and 0 < section < count and heads[section][2] & 4:     # code; NEON code has no sizes
            found.append((value & ~1, length, text, file if info >> 4 == 0 else ""))
    found.sort()
    out, last = [], ""
    for i, (value, length, text, file) in enumerate(found):
        last = file = file or last                  # a function that others may call has no file: it is that of its neighbour
        if out and out[-1][0] == value:
            continue
        after = next((f[0] for f in found[i + 1:i + 9] if f[0] > value), value + 4)
        out.append((value, value + length if length else after, text, file))
    return [o[0] for o in out], [o[1:] for o in out]


def parts(name):
    """For each mark: ({address: instructions}, others, kernel for us, kernel else). One that QEMU is still writing does not count"""
    out = []
    with open(name) as f:
        text = f.read()
    whole = text.rfind("\nend\n")
    if whole >= 0:
        for line in text[:whole].split("\n"):
            w = line.split()
            if w[0] == "end":
                continue
            if w[0] == "mark":
                out.append([collections.Counter(), 0, 0, 0])
            elif w[0] == "other":
                out[-1][1] = int(w[1])
            elif w[0] == "kernel":
                out[-1][2:] = int(w[1]), int(w[2])
            else:
                out[-1][0][int(w[0], 16)] += int(w[1]) * int(w[2])
    return out


def between(a, b, syms, groups=False):
    """({function or group: instructions}, instructions of other programs, of the kernel while ours ran, of the kernel else)"""
    starts, rest = syms
    out = collections.Counter()
    for address, n in b[0].items():
        n -= a[0][address]
        if n:
            i = bisect.bisect_right(starts, address) - 1
            known = i >= 0 and address < rest[i][0]
            out[(GROUPS.get(rest[i][2], "the decoder") if groups else rest[i][1]) if known else "libraries of the radio" if not starts[0] <= address <= starts[-1] else "?"] += n
    return out, b[1] - a[1], b[2] - a[2], b[3] - a[3]


def table(got, pictures=1, most=25):
    own, others, kernel, kernel_else = got
    total = sum(own.values()) + kernel
    lines = ["%6.1f %%  %9.0f  %s" % (100 * n / total, n / pictures, name) for name, n in own.most_common(most)]
    lines += ["%6.1f %%  %9.0f  the kernel while our program ran" % (100 * kernel / total, kernel / pictures),
              "          %9.0f  all of our program with it" % (total / pictures),
              "          %9.0f  other programs" % (others / pictures), "          %9.0f  the kernel else" % (kernel_else / pictures)]
    return lines


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    marks = parts(sys.argv[1])
    a, b = (int(x) for x in sys.argv[3:5]) if len(sys.argv) > 4 else (0, len(marks) - 1)
    for g in True, False:
        print("\n".join(table(between(marks[a], marks[b], symbols(sys.argv[2]), g), int(sys.argv[5]) if len(sys.argv) > 5 else 1)) + "\n")
