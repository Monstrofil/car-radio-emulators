#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the raw NAND image (2048 blocks x 64 pages x 2048+64 bytes) of a CMC radio.

  mknand.py --ipl nand-ipl-omap3730cmc.bin --ifs ifs-cmc.bin \\
            --postinstall system_etfs_postinstall.txt OUT

Partitions (nand_partition.txt): IPL0-3 = blocks 0-3, IFS0-2 = 4/388/772 (384 blocks each), ETFS from
1156 (formatted, with the installer's empty folders; --no-etfs leaves it erased).
Page format, from the IPL, memifs2 and update_nand: spare bytes 0-15 are four protected words (bad block marker, page number inside the section, 2 unused), bytes 16-43 the BCH4 code
of each 512-byte sector plus its 4 spare bytes (a zero nibble, then 13 nibbles, most significant first).
"""
import argparse
import struct
from pathlib import Path

import numpy as np

DATA, SPARE, PAGES, BLOCKS = 2048, 64, 64, 2048
RAW = DATA + SPARE
BLOCK_DATA = DATA * PAGES
IFS_START, IFS_BLOCKS, ETFS_START = (4, 388, 772), 384, 1156
PRIMARY, SECTION = struct.pack("<I", 0x00FF7EEB), b"hbcifs\0\0"
MASK52 = (1 << 52) - 1


def generator():
    """g(x) of the binary BCH code, m = 13, t = 4, primitive polynomial 0x201b (52 low bits)."""
    alog, log, x = [0] * 8191, {}, 1
    for i in range(8191):
        alog[i], log[x] = x, i
        x <<= 1
        if x & 0x2000:
            x ^= 0x201B
    g = [1]
    for j in (1, 3, 5, 7):
        r = j
        while True:
            scaled = [alog[(log[c] + r) % 8191] if c else 0 for c in g] + [0]
            g = [a ^ b for a, b in zip([0] + g, scaled)]
            r = r * 2 % 8191
            if r == j:
                break
    assert len(g) == 53 and set(g) <= {0, 1}
    return sum(bit << i for i, bit in enumerate(g[:52]))


def byte_table():
    g, table = generator(), []
    for value in range(256):
        rem = value << 44
        for _ in range(8):
            rem = ((rem << 1) & MASK52) ^ (g if rem >> 51 & 1 else 0)
        table.append(rem)
    return np.array(table, dtype=np.uint64)


def ecc(words, table):
    """words: (n, 516) bytes -> (n, 7) ECC bytes."""
    rem = np.zeros(len(words), dtype=np.uint64)
    for column in words.T:
        top = (rem >> np.uint64(44)).astype(np.uint8) ^ column
        rem = ((rem << np.uint64(8)) & np.uint64(MASK52)) ^ table[top]
    return rem.astype(">u8").view(np.uint8).reshape(-1, 8)[:, 1:]


def pages(data, sequence, table):
    """Raw pages for data (padded to whole pages); sequence = page number per page."""
    n = len(sequence)
    body = np.frombuffer(data.ljust(n * DATA, b"\xff"), dtype=np.uint8).reshape(n, DATA)
    raw = np.full((n, RAW), 0xFF, dtype=np.uint8)
    raw[:, :DATA] = body
    raw[:, DATA + 4:DATA + 8] = np.asarray(sequence, dtype="<u4").view(np.uint8).reshape(n, 4)
    for i in range(4):
        sector = np.concatenate([body[:, 512 * i:512 * (i + 1)],
                                 raw[:, DATA + 4 * i:DATA + 4 * (i + 1)]], axis=1)
        raw[:, DATA + 16 + 7 * i:DATA + 23 + 7 * i] = ecc(sector, table)
    return raw.tobytes()


def sections(image):
    """Start of every section: the QNX startup image, then block-aligned hbcifs sections."""
    if image[8:12] != PRIMARY:
        raise SystemExit("not a CMC ifs-cmc.bin: no QNX startup header at offset 8")
    return [0] + [at for at in range(BLOCK_DATA, len(image), BLOCK_DATA)
                  if image[at:at + 8] == SECTION]


def crc32(data):
    rem = 0
    for byte in data:
        rem ^= byte << 24
        for _ in range(8):
            rem = ((rem << 1) ^ (0x04C11DB7 if rem >> 31 else 0)) & 0xFFFFFFFF
    return rem


def directories(postinstall):
    """The folders the installer creates: the [create] section of system_etfs_postinstall.txt."""
    wanted, section = [], None
    for line in postinstall.read_text(errors="replace").splitlines():
        line = line.strip()
        if line.startswith("["):
            section = line
        elif section == "[create]" and line.startswith("/fs/etfs/") and line.endswith("/"):
            wanted.append(line[len("/fs/etfs/"):-1])
    return wanted


def etfs(table, folders):
    """(page number, raw page) pairs of an ETFS that holds only empty folders.

    Without folders this is byte for byte what `fs-etfs-omap3530_micron -e` leaves. Block 1156 holds
    the file table (file 0): 64-byte entries of extension, parent, mode, uid, gid, three times, size and name;
    the index of an entry is its file id. Spare bytes 0-15 are the transaction: clusters still to
    follow counting this one, file, cluster, sequence. 16-43 are the ECC, 48-55 the mark of an erased
    block (in its first page), 56-59 a CRC of spare bytes 0-55.
    """
    marker = b"iwlufmbp"
    entries = [(0, 0x41FD, 0, ""), (0, 0x8124, 2048, ".filetable"), (0, 0x8124, 2048, ".badblks"),
               (0, 0x8124, 8192, ".counts"), (0, 0x41FD, 0, ".lost+found"), (0, 0x8124, 0, ".reserved")]
    known = {"": 0}
    for folder in folders:
        parent = 0
        for depth in range(1, folder.count("/") + 2):
            path = "/".join(folder.split("/")[:depth])
            if path not in known:
                known[path] = len(entries)
                entries.append((parent, 0x41FF, 0, path.split("/")[-1]))
            parent = known[path]
    if any(len(name) > 31 for *_, name in entries):
        raise SystemExit("ETFS: folder name longer than 31 characters")
    count = -(-len(entries) * 64 // DATA)
    entries[1] = (0, 0x8124, count * DATA, ".filetable")
    body = b"".join((struct.pack("<2H7I", 0, parent, mode, 0, 0, 0x2D, 0x2D, 0x2D, size) + name.encode() + b"\0")
                    .ljust(64, b"\xff") for parent, mode, size, name in entries).ljust(count * DATA, b"\xff")
    for cluster in range(count):
        data = body[cluster * DATA:(cluster + 1) * DATA].ljust(RAW, b"\xff")
        raw = np.frombuffer(data, dtype=np.uint8).copy()
        raw[DATA:DATA + 16] = np.frombuffer(
            struct.pack("<HHIIHH", 0xFFFF, count - cluster, 0, cluster, 1, 0xFFFF), dtype=np.uint8)
        for i in range(4):
            sector = np.concatenate([raw[512 * i:512 * (i + 1)], raw[DATA + 4 * i:DATA + 4 * (i + 1)]])
            raw[DATA + 16 + 7 * i:DATA + 23 + 7 * i] = ecc(sector[None], table)[0]
        raw[DATA + 48:DATA + 56] = np.frombuffer(marker, dtype=np.uint8)
        raw[DATA + 56:DATA + 60] = np.frombuffer(
            struct.pack("<I", crc32(raw[DATA:DATA + 56].tobytes())), dtype=np.uint8)
        yield ETFS_START * PAGES + cluster, raw.tobytes()
    for block in range(ETFS_START + 1, BLOCKS):
        yield block * PAGES, (b"\xff" * (DATA + 48) + marker).ljust(RAW, b"\xff")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ipl", type=Path)
    parser.add_argument("--ifs", type=Path, required=True)
    parser.add_argument("--postinstall", type=Path, metavar="system_etfs_postinstall.txt",
                        help="create the folders of this list in ETFS, as the installer does")
    parser.add_argument("--no-etfs", action="store_true", help="leave the ETFS partition erased")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()

    folders = directories(args.postinstall) if args.postinstall else []
    table, image = byte_table(), args.ifs.read_bytes()
    count = -(-len(image) // DATA)
    if count > IFS_BLOCKS * PAGES:
        raise SystemExit("image does not fit an IFS partition")
    starts = [at // DATA for at in sections(image)]
    sequence = [page - max(s for s in starts if s <= page) for page in range(count)]
    print(f"{args.ifs.name}: {len(image)} bytes, sections at {[hex(s * DATA) for s in starts]}")
    ifs = pages(image, sequence, table)

    erased = b"\xff" * (RAW * PAGES)
    with args.out.open("wb") as out:
        for _ in range(BLOCKS):
            out.write(erased)
        if args.ipl:
            ipl = args.ipl.read_bytes()
            raw = pages(ipl, range(-(-len(ipl) // DATA)), table)
            for block in range(4):
                out.seek(block * PAGES * RAW)
                out.write(raw)
        for start in IFS_START:
            out.seek(start * PAGES * RAW)
            out.write(ifs)
        for page, raw in () if args.no_etfs else etfs(table, folders):
            out.seek(page * RAW)
            out.write(raw)


if __name__ == "__main__":
    main()
