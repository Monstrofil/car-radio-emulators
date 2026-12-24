#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Copy logical partitions out of an Android emulator's system.img.

usage: super-extract.py system.img OUTPUT-FOLDER PARTITION...

The image is a disk with a GPT; its partition "super" holds the others, described by
Android's "liblp" metadata. The file is somebody else's data: every number is checked
against the size of the file by reading and writing no more than there is.
"""
import os
import struct
import sys

SECTOR = 512


def find_super(f):
    f.seek(SECTOR)
    header = f.read(92)
    if header[:8] != b"EFI PART":
        sys.exit("no GPT in this image")
    first, count, size = struct.unpack_from("<QII", header, 72)
    if size < 128 or count > 1024:
        sys.exit("strange GPT")
    f.seek(first * SECTOR)
    table = f.read(count * size)
    for at in range(0, len(table) - size + 1, size):
        name = table[at + 56:at + 128].decode("utf-16le", "replace").rstrip("\0")
        if name == "super":
            return struct.unpack_from("<Q", table, at + 32)[0] * SECTOR
    sys.exit("no partition 'super'")


def read_tables(f, start):
    f.seek(start + 4096)                        # after the reserved first block
    if f.read(4) != struct.pack("<I", 0x616C4467):
        sys.exit("no liblp geometry")
    at = start + 4096 * 3                       # two copies of the geometry
    f.seek(at)
    header = f.read(128)
    if header[:4] != struct.pack("<I", 0x414C5030):
        sys.exit("no liblp metadata")
    header_size = struct.unpack_from("<I", header, 8)[0]
    tables_size = struct.unpack_from("<I", header, 44)[0]
    if tables_size > 1 << 20:
        sys.exit("strange liblp metadata")
    f.seek(at + header_size)
    tables = f.read(tables_size)

    def rows(index):
        offset, count, size = struct.unpack_from("<III", header, 80 + 12 * index)
        return [tables[offset + i * size:offset + (i + 1) * size] for i in range(count)]
    extents = [struct.unpack_from("<QIQI", r) for r in rows(1)]
    for r in rows(0):
        first, count = struct.unpack_from("<II", r, 40)
        yield r[:36].rstrip(b"\0").decode("ascii"), extents[first:first + count]


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__.split("\n\n")[1])
    wanted = set(sys.argv[3:])
    with open(sys.argv[1], "rb") as f:
        start = find_super(f)
        for name, extents in list(read_tables(f, start)):
            if name not in wanted:
                continue
            wanted.remove(name)
            with open(os.path.join(sys.argv[2], name + ".img"), "wb") as out:
                for sectors, kind, data, _ in extents:
                    if kind != 0:
                        sys.exit(name + ": not a linear extent")
                    f.seek(start + data * SECTOR)
                    left = sectors * SECTOR
                    while left:
                        block = f.read(min(left, 1 << 22))
                        if not block:
                            sys.exit(name + ": the image ends too early")
                        out.write(block)
                        left -= len(block)
    if wanted:
        sys.exit("not in the image: " + ", ".join(sorted(wanted)))


if __name__ == "__main__":
    main()
