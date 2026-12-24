"""Write a QNX6 file system (as mkqnx6fs makes it) with a tree of files in it.

Format: Linux fs/qnx6, and what the firmware's fs-qnx6.so checks: the bitmap and
the inode table with their pointer blocks come first, then as much room again for
their next version, and nothing else may be in this area.
"""
import os
import struct
import time

SECTOR = 512
MAGIC = 0x68191122
HEAD, TAIL = 0x3000, 0x1000                 # boot and super block; last copy
NONE = 0xffffffff
POINTERS = 16
SHORT_NAME, LONG_NAME = 27, 510
S_IFDIR, S_IFREG = 0o040000, 0o100000


def crc32_be(data):
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04c11db7 if crc & 0x80000000 else crc << 1)
            crc &= 0xffffffff
    return crc


def name_checksum(name):
    crc = 0
    for byte in name:
        crc = ((crc >> 1) + byte) ^ (0x80000000 if crc & 1 else 0)
        crc &= 0xffffffff
    return crc


class Directory:
    def __init__(self, mode=0o775):
        self.mode, self.entries = mode, {}


class File:
    """`path` on the host; read only while the image is written.

    The same object in several directories is one file with several links.
    """
    def __init__(self, path, mode=0o664):
        self.path, self.mode = path, mode
        self.size = os.path.getsize(path)


def write(image, offset, size, root, inodes, block_size=4096):
    """Put a file system of `size` bytes with tree `root` at `offset`."""
    bs, per = block_size, block_size // 4
    blocks = (size - HEAD - TAIL) // bs
    now = int(time.time())
    used = 0

    def allocate(n):
        nonlocal used
        used += n
        if used > blocks:
            raise ValueError('%d MiB are too small for the files' % (size >> 20))
        return list(range(used - n, used))

    def put(block, data):
        image.seek(offset + HEAD + block * bs)
        image.write(data)

    def node(length):
        """Allocate a file; return (length, pointers, levels), data blocks."""
        count = (length + bs - 1) // bs
        levels = 0
        while POINTERS * per ** levels < count:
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
        pointers = plan[0] + [NONE] * (POINTERS - len(plan[0]))
        return (length, pointers, levels), plan[-1]

    def pack_node(n, mode):
        return struct.pack('<Q16IBB6x', n[0], *n[1], n[2], mode)

    # number everything: 1 is the root, 2 is /.boot
    boot = Directory(0o700)
    number, order, long_names = {id(root): 1, id(boot): 2}, [root, boot], {}
    children = {id(root): dict(root.entries, **{'.boot': boot}), id(boot): {}}
    parent = {id(root): root, id(boot): root}
    links = {}
    for item in order:
        if not isinstance(item, Directory):
            continue
        for name, child in sorted(children.setdefault(
                id(item), item.entries).items()):
            encoded = name.encode()
            if len(encoded) > LONG_NAME:
                raise ValueError('name too long: ' + name)
            if len(encoded) > SHORT_NAME:
                long_names.setdefault(encoded, len(long_names))
            links[id(child)] = links.get(id(child), 0) + 1
            if id(child) not in number:
                order.append(child)
                number[id(child)] = len(order)
                parent[id(child)] = item
    if len(order) > inodes:
        raise ValueError('%d files, but only %d inodes' % (len(order), inodes))

    bitmap_node, bitmap_blocks = node((blocks + 7) // 8)
    inode_node, inode_blocks = node(inodes * 128)
    allocate(used)
    names_node, names_blocks = node(len(long_names) * bs)
    for name, i in long_names.items():
        put(names_blocks[i],
            (struct.pack('<H', len(name)) + name).ljust(bs, b'\0'))

    def entry(inode, name):
        if len(name) <= SHORT_NAME:
            return struct.pack('<IB27s', inode, len(name), name)
        return struct.pack('<IB3xII16x', inode, 0xff, long_names[name],
                           name_checksum(name))

    table = bytearray(inodes * 128)
    for i, item in enumerate(order):
        if isinstance(item, Directory):
            below = children[id(item)]
            data = entry(i + 1, b'.') + entry(number[id(parent[id(item)])], b'..')
            for name, child in sorted(below.items()):
                data += entry(number[id(child)], name.encode())
            data = data.ljust((len(data) + bs - 1) // bs * bs, b'\0')
            where, targets = node(len(data))
            for k, block in enumerate(targets):
                put(block, data[k * bs:(k + 1) * bs])
            mode = S_IFDIR | item.mode
            count = 2 + sum(isinstance(c, Directory) for c in below.values())
        else:
            where, targets = node(item.size)
            with open(item.path, 'rb') as f:
                for block in targets:
                    data = f.read(bs)
                    if data.count(0) != len(data):
                        put(block, data)
            mode, count = S_IFREG | item.mode, links[id(item)]
        struct.pack_into('<QII4IHH16IBB26x', table, i * 128, where[0], 0, 0,
                         now, now, now, now, mode, count, *where[1], where[2], 1)
    for k, block in enumerate(inode_blocks):
        put(block, bytes(table[k * bs:(k + 1) * bs]))

    bitmap = bytearray(len(bitmap_blocks) * bs)
    for i in range(used // 8):
        bitmap[i] = 0xff
    for i in range(used // 8 * 8, used):
        bitmap[i // 8] |= 1 << i % 8
    for i in range(blocks, len(bitmap) * 8):
        bitmap[i // 8] |= 1 << i % 8
    for k, block in enumerate(bitmap_blocks):
        put(block, bytes(bitmap[k * bs:(k + 1) * bs]))

    # fs-qnx6.so mounts nothing that has more allocation groups than blocks of
    # the bitmap or of the inode table
    groups = min(16, len(bitmap_blocks), len(inode_blocks))
    volume = os.urandom(16)
    second = HEAD + blocks * bs
    for serial, at in ((1, second), (2, 0x2000)):
        body = struct.pack('<QIIIHH16s6I', serial, now, now, 0x102, 4, 3,
                           volume, bs, inodes, inodes - len(order), blocks,
                           blocks - used, groups)
        body += (pack_node(inode_node, 1) + pack_node(bitmap_node, 1) +
                 pack_node(names_node, 1) +
                 pack_node((0, [NONE] * POINTERS, 0), 0))
        body = body.ljust(504, b'\0')
        image.seek(offset + at)
        image.write(struct.pack('<II', MAGIC, crc32_be(body)) + body)
    # boot block: magic and the sectors of the two super blocks
    image.seek(offset)
    image.write(struct.pack('<IIII', 0x009010eb, 0, 0x10, second // SECTOR))
