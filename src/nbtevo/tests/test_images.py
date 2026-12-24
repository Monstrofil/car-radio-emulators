#!/usr/bin/env python3
"""What mknor.py and mkemmc.py write, read back by other code.

    python3 tests/test_images.py [-v]

The "packages" are made here. TESTDIR says where, default a directory beside
this file.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
TESTDIR = os.environ.get('TESTDIR') or HERE
MIB = 1 << 20
NONE = 0xffffffff


class Qnx6:
    """Reads as Linux fs/qnx6 does, with checks of the firmware's driver."""

    def __init__(self, image, offset, copy=0):
        self.image, self.offset = image, offset
        magic, _, _, second = struct.unpack('<4I', self.at(0, 16))
        assert magic == 0x009010eb
        self.count = 0
        self.head = self.at((0x2000, second * 512)[copy], 512)
        assert struct.unpack('<I', self.head[:4])[0] == 0x68191122
        assert self.crc(self.head[8:]) == struct.unpack('<I', self.head[4:8])[0]
        (self.block, self.inodes, self.free_inodes, self.blocks, self.free,
         groups) = struct.unpack('<6I', self.head[48:72])
        nodes = [self.head[72 + i * 80:152 + i * 80] for i in range(3)]
        self.system = 0, self.blocks
        self.table, self.bitmap = (self.system_file(n) for n in nodes[:2])
        self.system = 2 * self.count, self.blocks
        self.names = self.system_file(nodes[2])
        # what the firmware's fs-qnx6.so asks for, here and in content()
        assert self.free_inodes < self.inodes and self.free < self.blocks
        assert 0 < groups <= min(-(-len(data) // self.block)
                                 for data in (self.table, self.bitmap))

    @staticmethod
    def crc(data):
        crc = 0
        for bit in (b >> i & 1 for b in data for i in range(7, -1, -1)):
            top = crc >> 31 ^ bit
            crc = (crc << 1 & NONE) ^ (0x04c11db7 if top else 0)
        return crc

    def at(self, position, length):
        self.image.seek(self.offset + position)
        return self.image.read(length)

    def system_file(self, node):
        return self.content(struct.unpack('<Q', node[:8])[0],
                            struct.unpack('<16I', node[8:72]), node[72])

    def check(self, blocks):
        """no file in the room for bitmap and inode table"""
        for block in blocks:
            assert block == NONE or self.system[0] <= block < self.system[1]
            self.count += block != NONE

    def content(self, size, pointers, levels):
        blocks = [p for p in pointers]
        self.check(blocks)
        for _ in range(levels):
            blocks = [q for p in blocks if p != NONE for q in struct.unpack(
                '<%dI' % (self.block // 4),
                self.at(0x3000 + p * self.block, self.block))]
            self.check(blocks)
        need = (size + self.block - 1) // self.block
        self.last = blocks[:need]
        assert NONE not in self.last
        return b''.join(self.at(0x3000 + p * self.block, self.block)
                        for p in self.last)[:size]

    def inode(self, number):
        raw = self.table[(number - 1) * 128:number * 128]
        size = struct.unpack('<Q', raw[:8])[0]
        mode, links = struct.unpack('<HH', raw[32:36])
        data = self.content(size, struct.unpack('<16I', raw[36:100]), raw[100])
        for block in self.last:
            assert self.bitmap[block // 8] >> block % 8 & 1
        return mode, links, data

    def tree(self, number=1, path=''):
        mode, links, data = self.inode(number)
        result = {path: (mode, None if mode & 0o040000 else data)}
        if not mode & 0o040000:
            return result
        for i in range(0, len(data), 32):
            child, size = struct.unpack('<IB', data[i:i + 5])
            if not child:
                continue
            name = data[i + 5:i + 5 + size]
            if size == 0xff:
                at, check = struct.unpack('<II', data[i + 8:i + 16])
                long_name = self.names[at * self.block:(at + 1) * self.block]
                name = long_name[2:2 + struct.unpack('<H', long_name[:2])[0]]
                crc = 0
                for c in name:
                    crc = (((crc >> 1) + c) ^ (crc & 1) << 31) & NONE
                assert crc == check
            if name not in (b'.', b'..'):
                result.update(self.tree(child, path + '/' + name.decode()))
        return result


def fat16(image, offset):
    """{name: data} of the root directory"""
    def at(position, length):
        image.seek(offset + position)
        return image.read(length)

    sector, cluster, reserved, copies, entries = struct.unpack(
        '<HBHBH', at(11, 8))
    table_size = struct.unpack('<H', at(22, 2))[0]
    tables = [at((reserved + i * table_size) * sector, table_size * sector)
              for i in range(copies)]
    assert tables[0] == tables[1]
    root = (reserved + copies * table_size) * sector
    files = {}
    for i in range(entries):
        entry = at(root + i * 32, 32)
        if entry[0] in (0, 0xe5) or entry[11] == 0x0f:
            continue
        number, size = struct.unpack('<HI', entry[26:32])
        data = b''
        while number < 0xfff8:
            data += at(root + entries * 32 + (number - 2) * cluster * sector,
                       cluster * sector)
            number = struct.unpack('<H', tables[0][number * 2:][:2])[0]
        files[entry[:11]] = data[:size]
    return files


class Images(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.mkdtemp(dir=TESTDIR)
        self.addCleanup(shutil.rmtree, self.directory)

    def path(self, *names):
        return os.path.join(self.directory, *names)

    def store(self, name, data):
        os.makedirs(os.path.dirname(self.path(name)), exist_ok=True)
        with open(self.path(name), 'wb') as f:
            f.write(data)

    def run_tool(self, name, *arguments):
        return subprocess.run([sys.executable, '-I', os.path.join(TOOLS, name),
                               *arguments], capture_output=True, text=True)

    def test_flash(self):
        loader = bytearray(os.urandom(0xc0000))
        for copy in 0, 0x40000, 0x80000:
            loader[copy + 0x1e0:copy + 0x1e8] = b'ipl-o543'
        self.store('ipl', loader)
        done = self.run_tool('mknor.py', self.path('ipl'), self.path('nor'))
        self.assertEqual(done.returncode, 0, done.stderr)
        with open(self.path('nor'), 'rb') as f:
            data = f.read()
        self.assertEqual(len(data), 16 * MIB)
        self.assertEqual(data[:0xc0000], loader)
        self.assertEqual(data[0xc0000:].count(0xff), 16 * MIB - 0xc0000)
        done = self.run_tool('mknor.py', self.path('ipl'), self.path('ipl'))
        self.assertNotEqual(done.returncode, 0)
        self.assertEqual(os.path.getsize(self.path('ipl')), 0xc0000)
        self.store('ipl', loader[:-1])
        done = self.run_tool('mknor.py', self.path('ipl'), self.path('nor'))
        self.assertNotEqual(done.returncode, 0)

    def test_odd_packages(self):
        self.store('fs/sda2/boot1.ifs', b'\xeb\x7e\xff\x00')
        self.store('fs/sda2/boot2.ifs', b'\xeb\x7e\xff\x00')
        self.store('fs/sda3/file', b'x')
        self.store('app/sda0/repository/istep/opt/app', b'app')
        self.store('app/sda0/opt/app', b'another')

        def error():
            done = subprocess.run(
                [sys.executable, '-I', os.path.join(TOOLS, 'mkemmc.py'),
                 self.path('fs'), self.path('emmc'), '--application',
                 self.path('app')], capture_output=True, text=True, timeout=60)
            self.assertNotEqual(done.returncode, 0)
            return done.stderr
        self.assertIn('opt/app', error())
        os.mkfifo(self.path('fs/sda3/pipe'))
        self.assertIn('pipe', error())

    def test_emmc(self):
        ifs = [b'\xeb\x7e\xff\x00' + os.urandom(n) for n in (100000, 4092)]
        long_name = 'a_name_that_is_longer_than_27_characters.cfg'
        big = os.urandom(MIB) + bytes(66 * MIB) + os.urandom(12345)
        files = {'/bin/ksh': b'x' * 5000, '/bin/empty': b'',
                 '/etc/' + long_name: b'long', '/big': big}
        self.store('fs/sda2/boot1.ifs', ifs[0])
        self.store('fs/sda2/boot2.ifs', ifs[1])
        for name, data in files.items():
            self.store('fs/sda3' + name, data)
        for i in range(300):                    # a directory of many blocks
            self.store('fs/sda3/many/%d' % i, b'%d' % i)
        self.store('fs/sda3/info/manifest_x.xml', (
            '<L><dir name="bin" mod="755"><file name="ksh" mod="775"/></dir>'
            '<dir name="etc" mod="700"><file name="%s" mod="640"/></dir></L>'
            % long_name).encode())
        self.store('app/sda0/opt/own', b'own')
        self.store('app/sda0/repository/istep/opt/app', b'app')
        self.store('app/sda0/repository/istep/info/manifest_a.xml',
                   b'<L><dir name="opt"><file name="app" mod="755"/></dir></L>')
        done = self.run_tool('mkemmc.py', self.path('fs'), self.path('emmc'),
                             '--application', self.path('app'))
        self.assertEqual(done.returncode, 0, done.stderr)

        with open(self.path('emmc'), 'rb') as image:
            def table(sector):
                image.seek(sector * 512 + 446)
                raw = image.read(66)
                self.assertEqual(raw[64:], b'\x55\xaa')
                return [(raw[i], raw[i + 4], *struct.unpack(
                    '<II', raw[i + 8:i + 16])) for i in range(0, 64, 16)]

            primary = table(0)
            self.assertEqual([p[1] for p in primary], [4, 15, 101, 102])
            self.assertEqual([p[0] for p in primary], [0x80, 0, 0, 0])
            for a, b in zip(primary, primary[1:]):
                self.assertEqual(a[2] + a[3], b[2])
            boot = fat16(image, primary[0][2] * 512)
            self.assertEqual(boot, {b'BOOT1   IFS': ifs[0],
                                    b'BOOT2   IFS': ifs[1]})
            found, at, extended = {}, primary[1][2], primary[1][2]
            while True:
                here, following = table(at)[:2]
                found[here[1]] = at + here[2]
                if not following[1]:
                    break
                at = extended + following[2]
            self.assertEqual(list(found), [179, 177, 180, 178])

            fs = Qnx6(image, found[179] * 512)
            tree = fs.tree()
            self.assertEqual(fs.inodes, 95000)
            for top in '', '/repository/istep':
                self.assertEqual(tree[top + '/opt/app'], (0o100755, b'app'))
            self.assertIn('/repository/istep/info/manifest_a.xml', tree)
            self.assertNotIn('/info', tree)
            app, = (n for n in range(1, 100) if fs.table[n * 128 - 128:][:8]
                    == struct.pack('<Q', 3) and fs.inode(n)[2] == b'app')
            self.assertEqual(fs.inode(app)[1], 2)       # one file, two names
            self.assertEqual(fs.inodes - fs.free_inodes, 10)

            for kind in 177, 180:
                for copy in 0, 1:
                    tree = Qnx6(image, found[kind] * 512, copy).tree()
                    for name, data in files.items():
                        self.assertTrue(tree[name][1] == data, name)
                    self.assertEqual(tree['/many/299'][1], b'299')
                    self.assertEqual(tree['/bin'][0], 0o040755)
                    self.assertEqual(tree['/bin/ksh'][0], 0o100775)
                    self.assertEqual(tree['/bin/empty'][0], 0o100664)
                    self.assertEqual(tree['/etc/' + long_name][0], 0o100640)
            self.assertIn('/opt/sys', Qnx6(image, found[178] * 512).tree())


if __name__ == '__main__':
    unittest.main()
