# SPDX-License-Identifier: GPL-2.0-or-later
"""The transfer commands of the SGX model. The pixel programs are single "load immediate" fills or made-up words."""
import struct, time, unittest
from cmc import *

DIRECTORY, TABLE, MEMORY = 0x80100000, 0x80101000, 0x80400000     # GPU address v is MEMORY + v below 8 MiB
CONTROL, HOST, CTL, CCB, CONTEXT, POINTERS, CODE, EVENT, VERTEX, PDS = (i * 0x1000 for i in range(1, 11))
RING, TARGET, SYNC = 0x20000, 0x400000, 0x30000
COLOUR = 0x12345678


def immediate(v):
    return [v & 0x1FFFFF, 0xFCA00000 | (v >> 21 & 0x1F) << 4 | (v >> 26 & 0x3F) << 12]


def corner(x, y):
    return (x + 0x400) << 20 | (y + 0x400) << 4


class Gpu:
    """A ring with one command that fills the first width * height pixels of the target"""
    def __init__(self, m, layers=0, width=16, height=16, size=0x128, program=None, commands=1):
        self.m = m
        entries = [MEMORY + i * 4096 | 1 for i in range(2048)]
        m.words(TABLE, *entries)
        m.words(DIRECTORY, TABLE | 1, TABLE + 0x1000 | 1)
        self.put(CONTROL, CONTROL, HOST, CTL)
        self.put(CONTROL + 0x68, CCB)
        self.put(CTL, commands, 0)
        for i in range(commands):
            self.put(CCB + i * 32, 0x20D, 0, 0, CONTEXT, 0, 0, 0, 0)
        self.put(CONTEXT, 0, DIRECTORY, 0, RING, POINTERS)
        self.put(POINTERS, size, 0)
        command = [0] * 0x4A
        command[0], command[0xF], command[0x1A] = VERTEX >> 4 | layers << 25, EVENT, size
        command[0x3E], command[0x3F], command[0x40] = 1, SYNC, 0x600D
        self.put(RING, *command)
        self.put(EVENT, 0, 0, 0, 0)
        last = (width - 1) | (height - 1) << 12
        self.put(CODE, *sum(map(immediate, (0, last, 0, TARGET, 0x3FFF & (width + 1) // 2 - 1)), []), 0, 0, 0, 0)
        self.put(CODE + 0x100, *(program or immediate(COLOUR)), 0, 0)
        self.put(PDS, 0x1000, *[0] * 23)
        self.put(VERTEX, 0, 0, 0, *[0x41414141] * 6 * layers, 0, 0,
                 corner(0, 0), 0, corner(width, 0), 0, corner(0, height), 0, *[0x42424242] * 8)
        for register, value in ((0xC84, DIRECTORY), (0xAB8, PDS), (0xA0C, CODE >> 8), (0xAC4, CONTROL)):
            m.write(SGX + register, value)

    def put(self, address, *values):
        self.m.words(MEMORY + address, *values)

    def get(self, address):
        return self.m.read(MEMORY + address)

    def kick(self):
        self.m.write(SGX + 0xAC8, 1)

    def finished(self, seconds=30):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if self.get(SYNC) == 0x600D:
                return True
            time.sleep(.02)
        return False


class Sgx(Test):
    def test_three_layers(self):
        """The vertex data of three layers, the most that a command can name, has to fit"""
        for layers in range(4):
            gpu = Gpu(self.machine(), layers)
            gpu.kick()
            self.assertTrue(gpu.finished(), layers)
            self.assertEqual(gpu.get(TARGET), COLOUR, layers)


if __name__ == "__main__":
    unittest.main()
