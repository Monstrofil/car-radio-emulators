#!/usr/bin/env python3
"""Build the SYNC 3 eMMC image from the stock files of an update package.

    mkemmc.py PACKAGE_DIR OUTPUT [--size GIB]

PACKAGE_DIR holds MLO, QNX-IFS and apps.img (or apps/apps.img, or apps.tar.gz
with apps.img in it). They go into the image unchanged. The layout is the one
that Ford's own tools use:

    LBA 0        MBR, four primary partitions
    LBA 2        active slot record, as "mmc_change_active -a" writes it
    LBA 3        image update record, as "update_images -a" writes it
    LBA 0x100    MLO                      (update_boot, libmmcfg-sync3.so)
    LBA 0x184    QNX-IFS, slot 0          (update_boot, MLO)
    LBA 0x7cd2   QNX-IFS, slot 1
    type 177     /fs/mp, slot A: apps.img (mmc_get_act; update_part insists
    type 178     /fs/mp, slot B: apps.img  that partition and image sizes match)
    type 180     /fs/images               (boot script)
    type 181     /fs/rwdata               (boot script)

Not known from the package, and chosen here: where the partitions start, their
order, and the sizes of types 180 and 181. Both get an EMPTY QNX6 file system.
A real unit has voice, map, gracenotes and logo images and overlays on 180, and
its own calibration, settings and logs on 181 and in raw blocks of the MBR gap;
none of that is in an update package and nothing is made up for it.
"""
import argparse
import os
import struct
import sys
import tarfile
import time

SECTOR = 512
LBA_ACTIVE, LBA_UPDATE = 2, 3
LBA_MLO, LBA_IFS = 0x100, (0x184, 0x7cd2)
LBA_FIRST_PARTITION = 0x20000               # 64 MiB, clear of the boot area
SIGNATURE = 0xdeadbeaf
CHUNK = 1 << 20

QNX6_MAGIC = 0x68191122
QNX6_BLOCK = 1024
QNX6_HEAD, QNX6_TAIL = 0x3000, 0x1000       # boot and super block; last copy
NONE = 0xffffffff


def crc32_be(data):
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04c11db7 if crc & 0x80000000 else crc << 1)
            crc &= 0xffffffff
    return crc


def qnx6_empty(size, inodes):
    """(offset, bytes) pieces of an empty QNX6 file system of `size` bytes.

    Same arrangement as mkqnx6fs leaves in apps.img: bitmap, inode table, then
    the directories / and /.boot; the long file name file is empty.
    """
    bs, per = QNX6_BLOCK, QNX6_BLOCK // 4
    blocks = (size - QNX6_HEAD - QNX6_TAIL) // bs
    now = int(time.time())
    pieces, used = [], 0

    def allocate(n):
        nonlocal used
        used += n
        return list(range(used - n, used))

    def put(block, data):
        pieces.append((QNX6_HEAD + block * bs, data))

    def node(length):
        """Allocate a file; return its root node fields and data blocks."""
        count = (length + bs - 1) // bs
        levels = 0
        while 16 * per ** levels < count:
            levels += 1
        plan, n = [], count
        for _ in range(levels):
            n = (n + per - 1) // per
            plan.insert(0, allocate(n))
        plan.append(allocate(count))
        for upper, lower in zip(plan, plan[1:]):
            for i, block in enumerate(upper):
                entries = lower[i * per:(i + 1) * per]
                entries += [NONE] * (per - len(entries))
                put(block, struct.pack('<%dI' % per, *entries))
        pointers = plan[0] + [NONE] * (16 - len(plan[0]))
        return (length, pointers, levels), plan[-1]

    def pack_node(n, mode):
        return struct.pack('<Q16IBB6x', n[0], *n[1], n[2], mode)

    bitmap_node, bitmap_blocks = node((blocks + 7) // 8)
    inode_node, inode_blocks = node(inodes * 128)
    empty = (0, [NONE] * 16, 0)
    # QNX6 flips between two copies of bitmap and inode table: every other block
    # lies behind the space for both (fs-qnx6.so calls the file system corrupted
    # otherwise), and the space counts as used
    allocate(used)
    root_block, boot_block = allocate(2)

    def entry(inode, name):
        return struct.pack('<IB27s', inode, len(name), name)

    put(root_block, (entry(1, b'.') + entry(1, b'..') +
                     entry(2, b'.boot')).ljust(bs, b'\0'))
    put(boot_block, (entry(2, b'.') + entry(1, b'..')).ljust(bs, b'\0'))

    def inode(mode, links, block):
        return struct.pack('<QII4IHH16IBB26x', bs, 0, 0, now, now, now, now,
                           mode, links, block, *[NONE] * 15, 0, 1)

    put(inode_blocks[0], (inode(0o40755, 3, root_block) +
                          inode(0o40700, 2, boot_block)).ljust(bs, b'\0'))
    bitmap = bytearray((blocks + 7) // 8)
    for i in range(used):
        bitmap[i // 8] |= 1 << (i % 8)
    for i in range(blocks, len(bitmap) * 8):
        bitmap[i // 8] |= 1 << (i % 8)
    for i, block in enumerate(bitmap_blocks[:used // 8 // bs + 1]):
        put(block, bytes(bitmap[i * bs:(i + 1) * bs]).ljust(bs, b'\0'))
    tail = len(bitmap_blocks) - 1
    put(bitmap_blocks[tail], bytes(bitmap[tail * bs:]).ljust(bs, b'\xff'))

    volume = os.urandom(16)
    sb2 = QNX6_HEAD + blocks * bs
    for serial, offset in ((1, sb2), (2, 0x2000)):
        body = struct.pack('<QIIIHH16s6I', serial, now, now, 0x102, 4, 3,
                           volume, bs, inodes, inodes - 2, blocks,
                           blocks - used, 16)
        body += (pack_node(inode_node, 1) + pack_node(bitmap_node, 1) +
                 pack_node(empty, 1) + pack_node(empty, 0))
        body = body.ljust(504, b'\0')
        pieces.append((offset, struct.pack('<II', QNX6_MAGIC, crc32_be(body)) +
                       body))
    # boot block: magic and the sectors of the two super blocks
    pieces.append((0, struct.pack('<IIII', 0x009010eb, 0, 0x10,
                                  sb2 // SECTOR)))
    return pieces


def find_apps(package):
    """Open apps.img; returns (file object, size)."""
    for path in ('apps.img', 'apps/apps.img'):
        path = os.path.join(package, path)
        if os.path.exists(path):
            return open(path, 'rb'), os.path.getsize(path)
    path = os.path.join(package, 'apps.tar.gz')
    if os.path.exists(path):
        archive = tarfile.open(path, 'r|gz')
        for member in archive:
            if member.name.endswith('.img'):
                return archive.extractfile(member), member.size
    sys.exit('no apps.img or apps.tar.gz in ' + package)


def copy_sparse(source, image, offsets):
    position = 0
    while True:
        data = source.read(CHUNK)
        if not data:
            return position
        if data.count(0) != len(data):
            for offset in offsets:
                image.seek(offset + position)
                image.write(data)
        position += len(data)


def main():
    parser = argparse.ArgumentParser(
        description='Build the SYNC 3 eMMC image from an update package.')
    parser.add_argument('package')
    parser.add_argument('output')
    parser.add_argument('--size', type=int, default=8,
                        help='eMMC size in GiB, a power of two (default 8)')
    args = parser.parse_args()
    if args.size < 1 or args.size & (args.size - 1):
        parser.error('--size must be a power of two')

    with open(os.path.join(args.package, 'MLO'), 'rb') as f:
        mlo = f.read()
    with open(os.path.join(args.package, 'QNX-IFS'), 'rb') as f:
        ifs = f.read()
    if mlo[0x14:0x1e] != b'CHSETTINGS':
        sys.exit('MLO has no CHSETTINGS header')
    if struct.unpack_from('<I', ifs, 8)[0] != 0x00ff7eeb:
        sys.exit('QNX-IFS has no startup header')
    if len(ifs) > (LBA_IFS[1] - LBA_IFS[0]) * SECTOR:
        sys.exit('QNX-IFS does not fit its slot')
    apps, apps_size = find_apps(args.package)

    total = args.size << 30
    apps_sectors = apps_size // SECTOR
    start = LBA_FIRST_PARTITION
    rest = total // SECTOR - start - 2 * apps_sectors
    if rest < 0x200000:
        sys.exit('eMMC too small')
    images = rest // 2 & ~0x7ff
    layout = [(177, apps_sectors), (178, apps_sectors), (180, images),
              (181, rest - images)]
    mbr = bytearray(SECTOR)
    starts = {}
    for i, (kind, sectors) in enumerate(layout):
        starts[kind] = start
        struct.pack_into('<8B2I', mbr, 446 + 16 * i, 0, 0xfe, 0xff, 0xff,
                         kind, 0xfe, 0xff, 0xff, start, sectors)
        print('type %d: LBA %#x, %d MiB' % (kind, start, sectors >> 11))
        start += sectors
    mbr[510:] = b'\x55\xaa'

    part = args.output + '.part'
    try:
        write_image(part, total, mbr, mlo, ifs, apps, apps_size, layout, starts)
        os.rename(part, args.output)
    except BaseException:                       # Ctrl-C too
        if os.path.exists(part):
            os.unlink(part)
        raise
    print('wrote', args.output)


def write_image(part, total, mbr, mlo, ifs, apps, apps_size, layout, starts):
    with open(part, 'wb') as image:
        image.truncate(total)
        for lba, data in ((0, bytes(mbr)),
                          (LBA_ACTIVE, struct.pack('<I', SIGNATURE)),
                          (LBA_UPDATE, struct.pack('<I', SIGNATURE)),
                          (LBA_MLO, mlo), (LBA_IFS[0], ifs), (LBA_IFS[1], ifs)):
            image.seek(lba * SECTOR)
            image.write(data)
        copied = copy_sparse(apps, image, [starts[177] * SECTOR,
                                           starts[178] * SECTOR])
        if copied != apps_size:
            sys.exit('apps.img is short')
        for kind, sectors in layout[2:]:
            for offset, data in qnx6_empty(sectors * SECTOR, 0x8000):
                image.seek(starts[kind] * SECTOR + offset)
                image.write(data)


if __name__ == '__main__':
    main()
