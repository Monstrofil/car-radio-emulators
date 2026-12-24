#!/usr/bin/env python3
"""v850.py: its messages, taken apart as the stock programs do it.

    python3 -I tests/test_v850.py [-v]

What is here is written from the receivers' side (lookup in the settings page,
the two checksums), and uses nothing of v850.py for that. No firmware is needed.
"""
import binascii
import importlib.util
import os
import random
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

PROGRAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..',
                       'v850.py')
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('v850', PROGRAM)
v850 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(v850)


def read_message(message):
    """The plugin of the starter: pieces of 512 bytes, header, checksum"""
    assert len(message) % 512 == 0
    assert message[0] == 0x81
    checksum, length = struct.unpack_from('<IH', message, 1)
    assert 0 < length <= 8192 and 7 + length <= len(message)
    assert binascii.crc32(message[5:7 + length]) == checksum
    return message[7:7 + length]


def table(page):
    version, length = struct.unpack_from('<BH', page)
    assert version == 1 and length % 6 == 0
    position = 3 + length
    for i in range(length // 6):
        ident, size = struct.unpack_from('<IH', page, 3 + 6 * i)
        yield ident, page[position:position + size]
        position += size
    assert position == len(page)


def lookup(page, ident):
    """(version of the data, value) or None, as SysetPageGet_getValue"""
    kind = ident >> 30
    for entry, data in table(page):
        if kind == 1 and entry == ident >> 23 & 0x3f:
            value = data[2 + (ident >> 11 & 0xfff)]
            mask = ident >> 3 & 0xff
            shift = next(i for i in range(8) if mask >> i & 1)
            return struct.unpack_from('<H', data)[0], (value & mask) >> shift
        if kind == 2 and entry >> 30 == 2:
            offset = ident >> 16 & 0x3fff
            return data[8], data[offset:offset + (ident & 0xffff)]
        if kind in (0, 3) and entry == ident:
            return struct.unpack_from('<H', data)[0], data[2:]
    return None


def bit_by_bit(data):
    """The remainder of the data alone, with the first 32 bits inverted"""
    value = int.from_bytes(data, 'big') ^ 0xffffffff << 8 * (len(data) - 4)
    for bit in range(8 * len(data) - 1, 31, -1):
        if value >> bit & 1:
            value ^= 0x104c11db7 << bit - 32
    return value ^ 0xffffffff


class Messages(unittest.TestCase):
    page = read_message(v850.settings_message(v850.settings_page()))

    def test_boot_info(self):
        info = v850.boot_info()
        self.assertEqual(len(info), 16)
        # sysinit turns the string into a number: nothing may follow the digit
        self.assertEqual(info[:info.index(0)], b'1')
        self.assertEqual(info[5] & 15, 0)               # the application
        self.assertGreaterEqual(info[5] >> 4, 3)        # not "no longer supported"
        info = v850.boot_info('2', True, 4, 1, 9)
        self.assertEqual(info.hex(), '32000000' '09410000' '01000000' '00000000')

    def test_car_coding(self):
        for ident, value in ((0x438429e0, 0), (0x41822838, 2), (0x448137f0, 12),
                             (0x408017f8, 250), (0x4280a0e0, 4), (0x46005ff8, 1)):
            self.assertEqual(lookup(self.page, ident), (0x621, value))
        self.assertIsNone(lookup(self.page, 0x40000008 | 0x3e << 23))

    def test_every_value(self):
        for ident, value in v850.CODING.items():
            self.assertEqual(lookup(self.page, ident)[1], value, hex(ident))

    def test_neighbours_in_one_byte(self):
        page = v850.settings_page(coding={0x40800038: 5, 0x408007c0: 0x1f})
        self.assertEqual(lookup(page, 0x40800038)[1], 5)
        self.assertEqual(lookup(page, 0x408007c0)[1], 0x1f)
        with self.assertRaises(AssertionError):
            v850.settings_page(coding={0x40800038: 8})

    def test_adjustment_data(self):
        self.assertEqual(lookup(self.page, 0x80cc0006),
                         (2, bytes.fromhex('020000000001')))
        data = next(d for i, d in table(self.page) if i >> 30 == 2)
        self.assertEqual(len(data), 0x7f4)
        self.assertEqual(int.from_bytes(data[:4], 'little'), bit_by_bit(data[4:]))

    def test_nothing_of_a_real_unit(self):
        for ident in (0x80500008, 0x8058000a, 0x80620002, 0x80640010, 0x804c0004,
                      0x81540008, 0x815c0008):
            self.assertEqual(set(lookup(self.page, ident)[1]), {0xff})
        for ident in 0x80cc0006, 0x80d20006, 0x80d80006, 0x80de0006:
            address = lookup(self.page, ident)[1]
            self.assertEqual(address[0] & 3, 2)         # locally administered

    def test_limits(self):
        self.assertEqual(len(read_message(v850.settings_message(bytes(8192)))),
                         8192)
        for size in 0, 8193:
            with self.assertRaises(ValueError):
                v850.settings_message(bytes(size))


def frame(channel, data, number=1, flags=0):
    """As io-ipc sends it, with what its DMA adds"""
    message = struct.pack('<HBB', len(data) << 4 | number, channel, flags) + data
    return message + b'\xee' * (-len(message) % 16)


def read_frames(frames):
    """What io-ipc takes out of frames: (channel, data)"""
    result = []
    for number, f in enumerate(frames):
        start, channel, flags = struct.unpack('<HBB', f[:4])
        assert start & 15 == number & 15
        assert flags == (0x80 if number & 1 else 0)
        assert len(f) == 4 + (start >> 4)
        result.append((channel, f[4:]))
    return result


class Frames(unittest.TestCase):
    def setUp(self):
        self.lines = []
        self.ipc = v850.Ipc(self.lines.append)

    def test_flow_control(self):
        """What the first message of a start is answered with, and only that"""
        opened = bytes([16, 4, 25, 0, 1, 0, 26, 1, 1, 0, 27, 0, 0, 0, 28, 0, 1, 0])
        (channel, data), = read_frames(self.ipc.receive(frame(0, opened)))
        self.assertEqual(channel, 0)
        self.assertEqual((data[0], data[1], len(data)), (16, 4, 18))
        self.assertEqual({data[i]: data[i + 2] for i in range(2, 18, 4)},
                         {25: 1, 26: 1, 27: 1, 28: 1})          # XON for all
        self.assertIn('26: 1 programs, 27: 0 programs, full', self.lines[0])
        self.assertEqual(self.ipc.receive(frame(0, opened, 2)), [])

    def test_watchdog(self):
        self.ipc.receive(frame(26, b'\2\1\0\0\x40\x1f\0\0'))
        self.assertEqual(self.ipc.receive(frame(26, b'\1\0\0\0' * 2)), [])
        self.assertIn('register', self.lines[0])
        self.assertIn('heartbeat', self.lines[1])

    def test_parts(self):
        for kind, data in (0, b'ab'), (1, b'cd'), (1, b'ef'), (2, b'g'):
            self.assertEqual(self.lines, [])
            self.ipc.receive(frame(27, data, flags=0x20 | kind))
        self.assertIn(b'abcdefg'.hex(' '), self.lines[0])
        self.ipc.receive(frame(27, b'x', flags=0x22))
        self.assertIn('belongs to nothing', self.lines[1])

    def test_checksum_and_idle(self):
        self.ipc.receive(frame(25, b'\0' * 4 + b'z' * 3)[:2] + b'\x19\x40' +
                         b'\0' * 4 + b'z' * 7 + b'\xee')
        self.assertIn('7a ' * 6 + '7a', self.lines[0])
        self.assertEqual(self.ipc.receive(bytes(16)), [])
        self.assertEqual(len(self.lines), 1)

    def test_any_frame(self):
        choice = random.Random(1)
        for _ in range(3000):
            self.ipc.receive(choice.randbytes(choice.randrange(4, 40)))


class Program(unittest.TestCase):
    def start(self, *options):
        directory = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, directory)
        path = os.path.join(directory, 'socket')
        process = subprocess.Popen(
            [sys.executable, '-I', PROGRAM, path, *options],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        while not os.path.exists(path):
            self.assertIsNone(process.poll())
            time.sleep(0.02)
        return process, path

    def connect(self, path):
        end = time.monotonic() + 10
        while True:
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(path)
                break
            except ConnectionRefusedError:              # not listening yet
                s.close()
                self.assertLess(time.monotonic(), end)
                time.sleep(0.02)
        s.settimeout(10)
        self.addCleanup(s.close)
        return s

    @staticmethod
    def ask(s, number):
        s.sendall(struct.pack('<HH', 2, number))
        data = b''
        while len(data) < 4 or len(data) < 2 + struct.unpack_from('<H', data)[0]:
            part = s.recv(65536)
            assert part
            data += part
        length, answered = struct.unpack_from('<HH', data)
        assert len(data) == 2 + length
        return answered, data[4:]

    def test_answers(self):
        process, path = self.start('--boot-loader', '--boot-mode', '2')
        s = self.connect(path)
        for _ in range(2):                              # after a reset
            number, info = self.ask(s, 1)
            self.assertEqual(number, 1)
            self.assertEqual((info[:2], info[5] & 15), (b'2\0', 1))
            for wanted in 2, 3, 32767:
                number, message = self.ask(s, wanted)
                self.assertEqual(number, 1 << 15 | wanted)      # the last one
                self.assertEqual(read_message(message), Messages.page)
        s.close()                                       # and another QEMU
        self.assertEqual(self.ask(self.connect(path), 2)[0], 1 << 15 | 2)

    def test_frames(self):
        """The second start is greeted as the first one"""
        process, path = self.start()
        s = self.connect(path)
        for _ in range(2):
            self.ask(s, 1)
            self.ask(s, 2)
            f = frame(26, b'\2\1\0\0\0\0\0\0')
            s.sendall(struct.pack('<HH', 2 + len(f), 0) + f)
            length, number = struct.unpack('<HH', s.recv(4, socket.MSG_WAITALL))
            self.assertEqual(number, 0)
            answer = s.recv(length - 2, socket.MSG_WAITALL)
            self.assertEqual(read_frames([answer])[0][0], 0)
        s.sendall(b'\3\0\0\0x')                         # no header
        self.assertEqual(self.ask(s, 1)[0], 1)

    def test_message_that_is_not_known(self):
        process, path = self.start()
        s = self.connect(path)
        s.sendall(b'\3\0abc\0\0')
        self.assertEqual(self.ask(s, 1)[1][:2], b'1\0')

    def test_ends_quietly(self):
        process, path = self.start()
        self.connect(path).close()
        process.send_signal(signal.SIGINT)
        output = process.stdout.read()
        self.assertNotIn(b'Traceback', output)


if __name__ == '__main__':
    unittest.main()
