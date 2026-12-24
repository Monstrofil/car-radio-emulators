# SPDX-License-Identifier: GPL-2.0-or-later
"""The transfer commands of the SGX model. The pixel programs are single "load immediate" fills or made-up words."""
import struct, time, unittest
from cmc import *

DIRECTORY, TABLE, MEMORY = 0x80100000, 0x80101000, 0x80400000     # GPU address v is MEMORY + v below 8 MiB
CONTROL, HOST, CTL, CCB, CONTEXT, POINTERS, CODE, EVENT, VERTEX, PDS = (i * 0x1000 for i in range(1, 11))
RING, TARGET, SYNC = 0x20000, 0x400000, 0x40000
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
        self.put(CTL, 1, 0)
        self.put(CCB, 0x20D, 0, 0, CONTEXT, 0, 0, 0, 0)
        self.put(CONTEXT, 0, DIRECTORY, 0, RING, POINTERS)
        self.put(POINTERS, size * commands, 0)
        command = [0] * 0x4A
        command[0], command[0xF], command[0x1A] = VERTEX >> 4 | layers << 25, EVENT, size
        command[0x3E], command[0x3F], command[0x40] = 1, SYNC, 0x600D
        for i in range(commands):
            self.put(RING + i * size, *command)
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

    def test_beside_the_cpu(self):
        """A kick returns at once, the interrupt comes at the end, and a soft reset or a reset ends the work"""
        for end in "soft", "reset":
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024, commands=200)
            gpu.kick()
            self.assertNotEqual(gpu.get(POINTERS), gpu.get(POINTERS + 4), "the register write did all the work")
            self.assertFalse(m.read(INTC + 0x80) & 1 << 21)
            if end == "soft":
                m.write(SGX + 0x80, 1)
                m.write(SGX + 0x80, 0)
            else:
                m.reset()
            left = gpu.get(POINTERS + 4)
            time.sleep(.5)
            self.assertEqual(gpu.get(POINTERS + 4), left, "goes on after the reset")
            self.works(m)

    def test_no_memory(self):
        """Addresses behind which there is no RAM: a reset, which holds the main lock and waits, does not hang"""
        pages = lambda m, target: m.words(TABLE + (TARGET >> 12) * 4, *[target | 1] * 1024)
        for name, change in (("target, nothing there", lambda m: pages(m, 0xC0000000)),
                             ("target, a device", lambda m: pages(m, INTC)),
                             ("page table", lambda m: m.words(DIRECTORY + 4, 0xC0000000 | 1))):
            for end in "soft", "reset":
                with self.subTest(name, end=end):
                    m = self.machine(timeout=10)
                    gpu = Gpu(m, width=1024, height=1024, commands=200)
                    change(m)
                    gpu.kick()
                    time.sleep(.2)
                    if end == "soft":
                        m.write(SGX + 0x80, 1)
                        m.write(SGX + 0x80, 0)
                    else:
                        m.reset()
                    self.works(m)

    def test_stopped(self):
        """After the monitor's stop the GPU writes nothing, cont goes on with the rest, and a reset still ends it"""
        for end in "cont", "reset":
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024, commands=40)
            gpu.kick()
            m.qmp("stop")
            seen = [gpu.get(TARGET + 4 * i) for i in range(0, 1 << 20, 4099)], gpu.get(POINTERS + 4)
            self.assertNotEqual(gpu.get(POINTERS), seen[1], "all done before the stop")
            time.sleep(.5)
            self.assertEqual(([gpu.get(TARGET + 4 * i) for i in range(0, 1 << 20, 4099)], gpu.get(POINTERS + 4)), seen)
            if end == "reset":
                m.reset()
            m.qmp("cont")
            finish = time.monotonic() + 30
            while end == "cont" and gpu.get(POINTERS) != gpu.get(POINTERS + 4):
                self.assertLess(time.monotonic(), finish)
                time.sleep(.05)
            self.works(m)
        m = self.machine()                                      # a kick while it is stopped
        gpu = Gpu(m)
        m.qmp("stop")
        gpu.kick()
        time.sleep(.3)
        self.assertEqual(gpu.get(POINTERS + 4), 0)
        m.qmp("cont")
        self.assertTrue(gpu.finished())

    def test_bad_sizes(self):
        """Commands whose sizes never lead to the write pointer"""
        for size in 0, 0x12A, 0x10000:
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024)
            gpu.put(RING + 0x1A * 4, size)
            gpu.kick()
            end = time.monotonic() + 10
            while gpu.get(POINTERS) != gpu.get(POINTERS + 4) and time.monotonic() < end:
                time.sleep(.05)
            self.assertEqual(gpu.get(POINTERS), gpu.get(POINTERS + 4), hex(size))
            self.assertIn("ring dropped", m.logged())
            self.works(m)

    def test_task_counter(self):
        """It stands still before the first kick and after a reset, and else follows the work and the time"""
        m = self.machine()
        count = lambda: m.read(SGX + 0xB10)
        m.step(10**8)
        self.assertEqual({count() for _ in range(5)}, {0})
        self.works(m)
        time.sleep(.1)
        before = count()
        self.assertGreater(before, 0)
        self.assertEqual({count() for _ in range(5)}, {before})     # reading is no work
        m.step(10**8)
        self.assertEqual(count(), before + 100)
        m.write(SGX + 0x80, 1)
        before = count()
        m.step(10**8)
        self.assertEqual(count(), before)

    def test_unknown_program(self):
        """What the model does not know is in the default log, once"""
        m = self.machine()
        gpu = Gpu(m, layers=1, program=[0x00C0FFEE, 0x00000BAD], commands=5)
        gpu.kick()
        self.assertTrue(gpu.finished())
        time.sleep(.3)
        self.assertEqual(m.logged().count("pixel program not known"), 1)
        self.assertIn("00c0ffee 00000bad", m.logged())

    def works(self, m):
        gpu = Gpu(m)
        gpu.put(SYNC, 0)
        gpu.put(TARGET, 0)
        m.write(SGX + 0x130, 0x4000)
        gpu.kick()
        self.assertTrue(gpu.finished())
        self.assertEqual(gpu.get(TARGET), COLOUR)
        for _ in range(100):                                    # the interrupt follows
            if m.read(INTC + 0x80) & 1 << 21:
                break
            time.sleep(.05)
        self.assertTrue(m.read(INTC + 0x80) & 1 << 21)
        m.write(SGX + 0x134, 0x4000)
        self.assertFalse(m.read(INTC + 0x80) & 1 << 21)


if __name__ == "__main__":
    unittest.main()
