#!/usr/bin/env python3
"""Build the eMMC image of the NBT EVO's main processor from unpacked packages.

    mkemmc.py BOOTLOADER OUTPUT [--application DIR]

BOOTLOADER is the "Omap/fs" directory of the unpacked boot loader package: sda2
has boot1.ifs and boot2.ifs, sda3 the root file system of the boot loader system.
DIR is the same directory of the application package, with sda0. All files go in
unchanged. Owner and mode are those of the packages' own manifests; a file that
no manifest names becomes 0664.

Partitions, file systems and sizes are those of the stock script create_sdc.sh;
its cylinders are taken as 1 MiB:

    slot 1  type   4   32  FAT16   /fs/sda2   the two boot images; active
    slot 2  type  15       extended, with
            type 179 6500  QNX6    /fs/sda0   application
            type 177  200  QNX6    /fs/sda31  boot loader system
            type 180  200  QNX6    /fs/sda32  boot loader system, second copy
            type 178 rest  QNX6    /fs/sda1   persistence, with the directories
                                              that the script makes
    slot 3  type 101   16  raw
    slot 4  type 102   16  raw

The application package has its files below /fs/sda0/repository/istep. The system
runs from /fs/sda0/bin, lib, etc, opt and usr; the stock LinkManagerHU makes these
as hard links to the files of the package (its arguments --istep, --composition
and its call of link). Here they are made the same way, all of them: which ones
it leaves out for a car's variant is not known.

Not known from the packages and chosen here: the size of the eMMC, the order of
slots 3 and 4 on it, the number of inodes where the script takes the default, and
that both boot loader partitions have the same content (the stock flash.sh treats
them alike). Nothing is made up for data that a unit has got during its life.
"""
import argparse
import os
import struct
import sys
import xml.etree.ElementTree as ET

# also with python3 -I, which leaves this directory out
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qnx6                                 # noqa: E402

SECTOR = 512
CYLINDER = 1 << 20
TRACK = 32                                  # sectors before a partition
FAT_CYLINDERS, RAW, APPL, BOLO = 32, 16, 6500, 200
INODES = 32768
VAR_DIRS = ('log dump opt/car opt/conn opt/hmi opt/mm opt/nav opt/speech '
            'opt/sys').split()


def manifest_modes(top):
    """{path below the root: mode} from every manifest in `top`/info."""
    modes = {}

    def walk(element, path):
        for child in element:
            name = child.get('name')
            if child.tag in ('dir', 'file') and name:
                below = os.path.join(path, name)
                if child.get('mod'):
                    modes[below] = int(child.get('mod'), 8) & 0o7777
                walk(child, below)
            else:
                walk(child, path)

    info = os.path.join(top, 'info')
    for name in sorted(os.listdir(info)) if os.path.isdir(info) else []:
        if name.startswith('manifest') and name.endswith('.xml'):
            walk(ET.parse(os.path.join(info, name)).getroot(), '')
    return modes


def read_tree(top, modes, path=''):
    directory = qnx6.Directory(modes.get(path, 0o775))
    with os.scandir(os.path.join(top, path)) as entries:
        for item in entries:
            below = os.path.join(path, item.name)
            if item.is_symlink():
                sys.exit('unexpected link in the package: ' + below)
            if item.is_dir():
                directory.entries[item.name] = read_tree(top, modes, below)
            elif not item.is_file():
                sys.exit('neither file nor directory in the package: ' + below)
            else:
                directory.entries[item.name] = qnx6.File(
                    item.path, modes.get(below, 0o664))
    return directory


def linked(directory):
    """The same tree once more, with the same files in it"""
    copy = qnx6.Directory(directory.mode)
    for name, item in directory.entries.items():
        copy.entries[name] = (linked(item) if isinstance(item, qnx6.Directory)
                              else item)
    return copy


def merge(target, source, path=''):
    """Add what is in `source`; nothing may be there twice."""
    for name, item in source.entries.items():
        old = target.entries.setdefault(name, item)
        if old is item:
            continue
        below = os.path.join(path, name)
        if not (isinstance(old, qnx6.Directory) and
                isinstance(item, qnx6.Directory)):
            sys.exit('twice in the package: ' + below)
        merge(old, item, below)


def make_directory(root, path):
    for name in path.split('/'):
        root = root.entries.setdefault(name, qnx6.Directory())
    return root


def short_name(name):
    base, _, extension = name.upper().partition('.')
    if len(base) > 8 or len(extension) > 3:
        sys.exit('not an 8.3 name: ' + name)
    return base.ljust(8).encode() + extension.ljust(3).encode()


def fat_entries(name, cluster, size):
    """Directory entries of a file: the long name (lower case), then 8.3."""
    short = short_name(name)
    checksum = 0
    for byte in short:
        checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xff
    text = (name + '\0').encode('utf-16le')
    if len(name) > 12:
        sys.exit('name too long: ' + name)
    text = text.ljust(26, b'\xff')
    return (struct.pack('<B10sBBB12sH4s', 0x41, text[:10], 0x0f, 0, checksum,
                        text[10:22], 0, text[22:26]) +
            struct.pack('<11sB10xHHHI', short, 0x20, 0, 0x21, cluster, size))


def write_fat16(image, offset, sectors, files):
    """FAT16 with the numbers that create_sdc.sh gives: 4 KiB, 32 entries."""
    cluster, root_entries, reserved = 8, 32, 1
    fat_sectors = 1
    while True:
        first = reserved + 2 * fat_sectors + root_entries * 32 // SECTOR
        clusters = (sectors - first) // cluster
        need = ((clusters + 2) * 2 + SECTOR - 1) // SECTOR
        if need <= fat_sectors:
            break
        fat_sectors = need
    small, large = (sectors, 0) if sectors < 0x10000 else (0, sectors)
    boot = struct.pack('<3s8sHBHBHHBHHHIIBBBI11s8s', b'\xeb\x3c\x90', b'MSDOS5.0',
                       SECTOR, cluster, reserved, 2, root_entries, small, 0xf8,
                       fat_sectors, TRACK, 64, offset // SECTOR, large, 0x80, 0,
                       0x29, 0x4e425445, b'NO NAME    ', b'FAT16   ')
    fat, root = [0xfff8, 0xffff], b''
    image.seek(offset)
    image.write(boot.ljust(510, b'\0') + b'\x55\xaa')
    for name, path in files:
        with open(path, 'rb') as f:
            data = f.read()
        count = (len(data) + cluster * SECTOR - 1) // (cluster * SECTOR)
        start = len(fat)
        if not count or start + count > clusters + 2:
            sys.exit('%s does not fit the boot partition' % name)
        fat += [start + i + 1 for i in range(count - 1)] + [0xffff]
        root += fat_entries(name, start, len(data))
        image.seek(offset + (first + (start - 2) * cluster) * SECTOR)
        image.write(data)
    if len(root) > root_entries * 32:
        sys.exit('too many boot images')
    table = struct.pack('<%dH' % len(fat), *fat)
    for i in range(2):
        image.seek(offset + (reserved + i * fat_sectors) * SECTOR)
        image.write(table)
    image.seek(offset + (reserved + 2 * fat_sectors) * SECTOR)
    image.write(root)


def partition_table(entries):
    """512 bytes; entries: (active, type, first sector, sectors)."""
    table = bytearray(SECTOR)
    for i, (active, kind, start, sectors) in enumerate(entries):
        struct.pack_into('<8B2I', table, 446 + 16 * i, 0x80 if active else 0,
                         0xfe, 0xff, 0xff, kind, 0xfe, 0xff, 0xff, start, sectors)
    table[510:] = b'\x55\xaa'
    return bytes(table)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('bootloader')
    parser.add_argument('output')
    parser.add_argument('--application')
    parser.add_argument('--size', type=int, default=8,
                        help='eMMC size in GiB, a power of two (default 8)')
    args = parser.parse_args()
    if args.size < 8 or args.size & (args.size - 1):
        parser.error('--size must be a power of two, at least 8')

    boot = os.path.join(args.bootloader, 'sda2')
    images = [(n, os.path.join(boot, n)) for n in ('boot1.ifs', 'boot2.ifs')]
    for name, path in images:
        with open(path, 'rb') as f:
            if b'\xeb\x7e\xff\x00' not in f.read(4096):
                sys.exit('%s has no startup header' % name)
    bolo = os.path.join(args.bootloader, 'sda3')
    bolo = read_tree(bolo, manifest_modes(bolo))
    application = qnx6.Directory()
    if args.application:
        top = os.path.join(args.application, 'sda0')
        files = os.path.join(top, 'repository', 'istep')
        modes = {os.path.join('repository/istep', k): v
                 for k, v in manifest_modes(files).items()}
        application = read_tree(top, modes)
        package = application.entries['repository'].entries['istep']
        links = linked(package)
        links.entries.pop('info', None)         # the manifests
        merge(application, links)
    persistence = qnx6.Directory()
    for path in VAR_DIRS:
        make_directory(persistence, path)

    total = args.size << 30
    per = CYLINDER // SECTOR
    rest = (total // CYLINDER) - FAT_CYLINDERS - 2 * RAW - APPL - 2 * BOLO
    logical = [(179, APPL, application, 95000), (177, BOLO, bolo, INODES),
               (180, BOLO, bolo, INODES), (178, rest, persistence, INODES)]
    extended = FAT_CYLINDERS
    end = extended + APPL + 2 * BOLO + rest

    part = args.output + '.part'
    try:
        with open(part, 'wb') as image:
            image.truncate(total)
            image.write(partition_table([
                (True, 4, TRACK, FAT_CYLINDERS * per - TRACK),
                (False, 15, extended * per, (end - extended) * per),
                (False, 101, end * per, RAW * per),
                (False, 102, (end + RAW) * per, RAW * per)]))
            write_fat16(image, TRACK * SECTOR, FAT_CYLINDERS * per - TRACK,
                        images)
            at = extended
            for i, (kind, size, tree, inodes) in enumerate(logical):
                table = [(False, kind, TRACK, size * per - TRACK)]
                if i + 1 < len(logical):
                    table.append((False, 15, (at + size - extended) * per,
                                  logical[i + 1][1] * per))
                image.seek(at * CYLINDER)
                image.write(partition_table(table))
                print('type %d: sector %#x, %d MiB' %
                      (kind, at * per + TRACK, size))
                qnx6.write(image, at * CYLINDER + TRACK * SECTOR,
                           size * CYLINDER - TRACK * SECTOR, tree, inodes)
                at += size
        os.rename(part, args.output)
    except BaseException:                       # Ctrl-C too
        if os.path.exists(part):
            os.unlink(part)
        raise
    print('wrote', args.output)


if __name__ == '__main__':
    main()
