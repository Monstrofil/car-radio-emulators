#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Derive a VM-only boot IFS that opens a root shell on the console UART.

Reads the stock boot IFS (from an eMMC image or a carved file), decompresses it,
replaces a comment block of the startup script in place and fixes the checksums.
With --marker the same block also makes a link in QNX's path manager, which is
gone at the next start, so that a file seems to be there: see docs/displays.md.
The result has no valid signature: it runs in the VM, never on a radio.
"""
import argparse
import re
import struct
import sys

STARTUP_MAGIC = 0x00FF7EEB
HEADER = 8                      # two-word entry stub before the startup header
FLAG_COMPRESS_MASK = 0x1C
FLAG_COMPRESS_UCL = 0x0C
EMMC_AREAS = {1: 0xA00000, 2: 0x1100000}
EMMC_NVM_BOOT_AREA = 0x1700000 + 0x2B * 4
BOOT_AREA_SIZE = 7 << 20
# A comment the script passes once the root is mounted; most others are dead code
LIVE_COMMENT = b"#Launching the Uart4 from BUILD.bare file"
SHELL_LINE = b"on -t /dev/ser3 -p 45 ksh -i &\n"
MARKER_LINE = "ln -sP /dev/null /etc/system/config/%s\n"


def ucl_nrv2b_decompress(src):
    """UCL NRV2B, 8-bit bit buffer (what mkifs +compress uses)."""
    out = bytearray()
    pos = 0
    bits = 0
    last_offset = 1

    def bit():
        nonlocal bits, pos
        if bits & 0x7F:
            bits = (bits << 1) & 0x1FF
        else:
            bits = src[pos] * 2 + 1
            pos += 1
        return (bits >> 8) & 1

    while True:
        while bit():
            out.append(src[pos])
            pos += 1
        offset = 1
        while True:
            offset = offset * 2 + bit()
            if bit():
                break
        if offset == 2:
            offset = last_offset
        else:
            offset = (offset - 3) * 256 + src[pos]
            pos += 1
            if offset == 0xFFFFFFFF:
                return bytes(out)
            offset += 1
            last_offset = offset
        length = bit()
        length = length * 2 + bit()
        if length == 0:
            length = 1
            while True:
                length = length * 2 + bit()
                if bit():
                    break
            length += 2
        length += offset > 0xD00
        start = len(out) - offset
        for i in range(length + 1):
            out.append(out[start + i])


def unpack(data):
    """Return (stub + startup, imagefs) with the imagefs decompressed."""
    header = struct.unpack_from("<IHBBHHIIIIIIIII", data, HEADER)
    if header[0] != STARTUP_MAGIC:
        sys.exit("no QNX startup header at offset 8")
    flags, startup_size, imagefs_size = header[2], header[11], header[14]
    pos = HEADER + startup_size
    startup = bytearray(data[:pos])
    if flags & FLAG_COMPRESS_MASK == 0:
        return startup, bytearray(data[pos:pos + imagefs_size])
    if flags & FLAG_COMPRESS_MASK != FLAG_COMPRESS_UCL:
        sys.exit("unsupported IFS compression, flags %#x" % flags)
    image = bytearray()
    while True:
        size = struct.unpack_from(">H", data, pos)[0]
        pos += 2
        if size == 0:
            break
        image += ucl_nrv2b_decompress(data[pos:pos + size])
        pos += size
    if len(image) != imagefs_size:
        sys.exit("decompressed %#x bytes, header says %#x"
                 % (len(image), imagefs_size))
    return startup, image


def fix_checksum(buf, start, end):
    """The last word makes the 32-bit sum of [start, end) zero."""
    struct.pack_into("<I", buf, end - 4, 0)
    total = sum(struct.unpack("<%dI" % ((end - start) // 4), buf[start:end]))
    struct.pack_into("<I", buf, end - 4, -total & 0xFFFFFFFF)


def word_sum(buf):
    return sum(struct.unpack("<%dI" % (len(buf) // 4), buf)) & 0xFFFFFFFF


def add_lines(image, lines):
    script = image.index(LIVE_COMMENT)
    for match in re.compile(rb"(?:^[ \t]*#[^\n]*\n)+", re.M).finditer(image, script):
        room = match.end() - match.start()
        if room >= len(lines) + 2:
            pad = room - len(lines)
            comment = bytes(match.group())
            image[match.start():match.end()] = (
                lines + b"#" * (pad - 1) + b"\n")
            return comment
    sys.exit("no comment block long enough for the new lines")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", help="eMMC image or carved boot IFS")
    parser.add_argument("output")
    parser.add_argument("--marker", help="file name in /etc/system/config")
    args = parser.parse_args()

    with open(args.source, "rb") as f:
        head = f.read(BOOT_AREA_SIZE)
        if struct.unpack_from("<I", head, HEADER)[0] != STARTUP_MAGIC:
            f.seek(EMMC_NVM_BOOT_AREA)
            area = struct.unpack("<I", f.read(4))[0]
            f.seek(EMMC_AREAS[2 if area == 2 else 1])
            head = f.read(BOOT_AREA_SIZE)
    startup, image = unpack(head)
    if word_sum(startup[HEADER:]) or word_sum(image):
        sys.exit("checksum mismatch in the source image")
    lines = SHELL_LINE
    if args.marker:
        lines = (MARKER_LINE % args.marker).encode() + lines
    replaced = add_lines(image, lines)
    fix_checksum(image, 0, len(image))
    startup[HEADER + 6] &= ~FLAG_COMPRESS_MASK
    struct.pack_into("<I", startup, HEADER + 0x24, len(startup) - HEADER + len(image))
    fix_checksum(startup, HEADER, len(startup))
    with open(args.output, "wb") as f:
        f.write(startup + image)
    print("replaced %r" % replaced[:100].decode("latin-1"))


if __name__ == "__main__":
    main()
