#!/usr/bin/python3 -I
"""Lay the files of a stock CMU150 update package out on empty flash images.

usage: make_storage.py [--fail-safe | --factory] PACKAGE_DIR OUTPUT_DIR

nor.img   8 MiB SPI NOR. The partition table is the one that is built into the
          stock kernel (mx6q_nor_flash_partitions). Files are copied unchanged;
          everything the package does not contain stays erased (0xff):
          boot-select, nv-config, config, jci-boot-diag and update.
nand.img  raw NAND, erased. 2048 blocks x 128 pages x (4096 + 224) bytes.
emmc.img  eMMC, empty except for the partition table: partition 1 is the
          resources volume, partition 2 the persistent data. The kernel and
          the scripts name both; their sizes are a guess.

--fail-safe writes 00 into the first byte of boot-select. The stock boot loader
reads ff there as "start from NAND" and anything else as "start the fail-safe
system from NOR"; it is the request the running system leaves for an update.

--factory is the same, but the fail-safe system starts a shell on the serial
console instead of its init (rdinit=/bin/busybox sh in its command line). For
the one job that the update package leaves to the factory: the partition table on
the FlashFX disk, see provision.py. Use --nor-only afterwards.

--nor-only leaves nand.img and emmc.img alone.

The NAND and the eMMC get their content from the stock fail-safe system and the
stock update scripts, which run inside the emulator: FlashFX and Reliance Nitro
are proprietary formats that only the stock drivers write.
"""
import gzip
import os
import struct
import sys

NOR = {
    "bootstrap": (0x000000, 0x10000),
    "boot-select": (0x010000, 0x10000),
    "ibc1": (0x020000, 0x20000),
    "ibc2": (0x040000, 0x20000),
    "nv-config": (0x060000, 0x10000),
    "config": (0x070000, 0x60000),
    "jci-boot-diag": (0x0D0000, 0x10000),
    "fail-safe": (0x0E0000, 0x700000),
    "update": (0x7E0000, 0x20000),
}
FILES = {
    "bootstrap": ["bootstrap/e0000000002.dat.gz"],
    "ibc1": ["ibc1/00000000.dat.gz", "ibc1/00010000.dat.gz"],
    "ibc2": ["ibc2/00000000.dat.gz"],
    "fail-safe": ["fail-safe/00000000.dat.gz"],
}
NAND_SIZE = 2048 * 128 * (4096 + 224)
EMMC_SIZE = 8 << 30
PERSIST_SIZE = 2 << 30


def partition_table():
    first, end = 2048, EMMC_SIZE // 512
    persist = end - PERSIST_SIZE // 512
    mbr = bytearray(512)
    for i, (start, stop) in enumerate(((first, persist), (persist, end))):
        struct.pack_into("<B3sB3sII", mbr, 446 + 16 * i, 0, b"\xfe\xff\xff",
                         0x83, b"\xfe\xff\xff", start, stop - start)
    mbr[510:] = b"\x55\xaa"
    return mbr


def main():
    options = {a for a in sys.argv[1:] if a.startswith("--")}
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 2 or options - {"--fail-safe", "--factory", "--nor-only"}:
        sys.exit(__doc__)
    package, out = args
    os.makedirs(out, exist_ok=True)

    nor = bytearray(b"\xff" * (8 << 20))
    for part, names in FILES.items():
        offset, size = NOR[part]
        data = b"".join(gzip.open(os.path.join(package, n)).read() for n in names)
        if part == "fail-safe" and "--factory" in options:
            old = b"rdinit=/sbin/init ldb=sin0 quiet"
            new = b"rdinit=/bin/busybox ldb=sin0 sh "
            if data.count(old) != 1:
                sys.exit("fail-safe: command line not found")
            data = data.replace(old, new)
        if len(data) > size:
            sys.exit(f"{part}: {len(data)} bytes do not fit into {size}")
        nor[offset:offset + len(data)] = data
        print(f"nor {part:12} 0x{offset:06x} {len(data)} bytes")
    if options & {"--fail-safe", "--factory"}:
        nor[NOR["boot-select"][0]] = 0
    with open(os.path.join(out, "nor.img"), "wb") as f:
        f.write(nor)
    if "--nor-only" in options:
        return

    block = b"\xff" * (1 << 20)
    with open(os.path.join(out, "nand.img"), "wb") as f:
        left = NAND_SIZE
        while left:
            left -= f.write(block[:min(left, len(block))])
    with open(os.path.join(out, "emmc.img"), "wb") as f:
        f.truncate(EMMC_SIZE)
        f.write(partition_table())
    print("nand: erased, emmc: empty volumes")


main()
