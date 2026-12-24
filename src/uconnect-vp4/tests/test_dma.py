# SPDX-License-Identifier: GPL-2.0-or-later
"""System DMA: what it reaches, how long it holds the machine up, linked lists. TRM chapter 11"""
import time, unittest
from cmc import *

CCR, CLNK, CICR, CSR, CSDP, CEN, CFN, CSSA, CDSA = range(0, 0x24, 4)
CSEI, CSFI, CDEI, CDFI, COLOR, CDP, CNDP, CCDN = 0x24, 0x28, 0x2C, 0x30, 0x44, 0x50, 0x54, 0x58
ENABLE, POST_INC, END = 1 << 7, 1 << 12 | 1 << 14, 0xFFFFFFFC
LISTED, FAST = 1 << 8, 1 << 10
BOTH, NONE, AGAIN = 0b0101, 0b0000, 0b1010                      # address modes in CDP[3:0]
A, B, LIST = RAM + 0x1000, RAM + 0x8000, RAM + 0x100
BLOCK, SUPER, ERROR = 1 << 5, 1 << 14, 1 << 8


def count(elements, type=1, sv=1, dv=1, block_irq=0):
    """Word 1 of a descriptor: element count, then type and address modes of the next descriptor"""
    return type << 29 | block_irq << 28 | dv << 26 | sv << 24 | elements


class Dma(Test):
    def setUp(self):
        self.m = self.machine()
        self.data = bytes(range(1, 65))
        self.m.store(A, self.data)
        self.m.store(B, bytes(256))

    def set(self, n=0, **registers):
        for name, value in registers.items():
            self.m.write(SDMA + 0x80 + 0x60 * n + globals()[name], value)

    def get(self, name, n=0):
        return self.m.read(SDMA + 0x80 + 0x60 * n + globals()[name])

    def copy(self, source, target, elements=4, frames=1, n=0, size=2, ccr=ENABLE | POST_INC, **more):
        self.set(n, CSDP=size, CEN=elements, CFN=frames, CSSA=source, CDSA=target, **more)
        self.set(n, CCR=ccr)

    def test_reach(self):
        """Table 9-14: memories and peripherals, the GPU too, but not the interrupt controller of the CPU nor the boot ROM"""
        self.m.words(A, 0xFC, 0x12345678)
        for target, reached in ((SRAM + 0x8000, True), (SCM + 0x270, True), (INTC + 0x100 + 4 * 30, False),
                                (0x40000100, False), (SGX + 0xAC4, True)):
            self.set(CSR=0xFFFF)
            before = self.m.read(target)
            self.copy(A, target, 1)
            self.assertEqual(self.m.read(target), 0xFC if reached else before, hex(target))
            self.assertEqual(bool(self.get("CSR") & ERROR), not reached, hex(target))
            self.assertFalse(self.get("CCR") & ENABLE)
        self.m.write(INTC + 0x100 + 4 * 30, 0x20)
        self.copy(INTC + 0x100 + 4 * 30, B, 1)
        self.assertEqual(self.m.read(B), 0)

    def test_endless(self):
        """32 channels that never end leave the guest and the monitor room; a storage transfer still gets its turn"""
        for n in range(32):
            self.set(n, CSDP=0, CEN=0xFFFFFF, CFN=0xFFFF, CSSA=DISPC, CDSA=0x480AB000, CLNK=1 << 15 | n)
        for n in range(1, 32):
            self.set(n, CCR=ENABLE)
        worst = 0
        for _ in range(20):
            start = time.monotonic()
            self.m.read(INTC)
            self.m.step(1000000)
            worst = max(worst, time.monotonic() - start)
        self.assertLess(worst, 1)
        start = time.monotonic()
        self.m.hmp("info status")
        self.assertLess(time.monotonic() - start, 2)
        self.copy(A, B, 16)
        end = time.monotonic() + 20
        while self.get("CCR") & ENABLE and time.monotonic() < end:
            self.m.step(1000000)
        self.assertEqual(self.m.load(B, 64), self.data)
        self.assertGreater(int(self.m.hmp("qom-get %s continued" % self.path())), 0)

    def test_stopped(self):
        """After the monitor's stop no memory changes, and cont goes on with the rest"""
        self.set(CSDP=2, CEN=0xFFFFFF, CFN=2, CSSA=DISPC, CDSA=B, CLNK=1 << 15)
        self.set(CCR=ENABLE)
        self.m.qmp("stop")
        place = self.m.read(SDMA + 0x80 + 0x3C)
        self.assertGreater(place, 0)
        time.sleep(.3)
        self.assertEqual(self.m.read(SDMA + 0x80 + 0x3C), place)
        self.m.qmp("cont")
        self.m.step(1000000)
        self.assertGreater(self.m.read(SDMA + 0x80 + 0x3C), place)

    def path(self):
        tree = self.m.hmp("info qom-tree").split()
        return next("/machine/unattached/" + x.strip("/") for x in tree if x.startswith("/device") and
                    "omap3-sdma" in tree[tree.index(x) + 1])

    def test_one_access(self):
        """A copy of 1 MiB and a transfer of 64 KiB element by element are over when the register write returns"""
        self.m.store(RAM + 0x100000, bytes(range(256)) * 4096)
        self.copy(RAM + 0x100000, RAM + 0x400000, 0x40000)
        self.assertEqual(self.m.load(RAM + 0x400000 + (1 << 20) - 256, 256), bytes(range(256)))
        self.copy(DISPC, RAM + 0x600000, 0x4000, ccr=ENABLE | 1 << 14)
        self.assertFalse(self.get("CCR") & ENABLE)

    def list(self, mode, cndp=LIST, type=1, **more):
        self.set(CDP=LISTED | type << 4 | mode, CNDP=cndp, CCDN=0, CSR=0xFFFF, **more)

    def test_type_1(self):
        """All registers come from the descriptor: element size, colour, link, control"""
        ccr = ENABLE | POST_INC
        self.m.words(LIST, END | 1, count(4), A + 0x10, B + 0x40, 0x20 << 16 | 1, 0, 1, 1, 0x123456, 0, 0, ccr | 1 << 6)
        self.list(BOTH)
        self.copy(A, B)
        self.assertEqual(self.m.load(B, 0x60), self.data[:16] + bytes(48) + bytes(32))
        self.assertEqual((self.get("CSDP"), self.get("COLOR"), self.get("CCDN")), (0, 0x123456, 1))
        self.assertEqual(self.get("CCR"), ccr | 1 << 6)
        self.assertEqual(self.get("CDP"), LISTED | 1 << 7 | 1 << 4 | BOTH)  # bit 0 of word 0 suspends the list
        self.set(CDP=LISTED | 1 << 4 | BOTH)
        self.assertEqual(self.m.load(B, 0x60), self.data[:16] + bytes(48) + self.data[16:20] + bytes(28))
        self.assertEqual(self.get("CSR") & (BLOCK | SUPER | ERROR), BLOCK | SUPER)
        self.assertFalse(self.get("CCR") & ENABLE)

    def test_fast_start(self):
        """The first block is that of the descriptor, not that of the registers"""
        self.m.words(LIST, END, count(4), A, B + 0x40, 1, 0, 1, 1, 0, 0, 0, ENABLE | POST_INC)
        self.list(BOTH | FAST)
        self.copy(A, B)
        self.assertEqual(self.m.load(B, 0x60), bytes(64) + self.data[:4] + bytes(28))

    def test_type_2_and_3(self):
        """Descriptors that leave registers alone, and the ways to go on with an address"""
        self.m.words(LIST, LIST + 0x40, count(2, type=3, sv=0, dv=1), A + 0x20, 0x4020 << 16 | 1, 0, 1, 1)
        self.m.words(LIST + 0x40, LIST + 0x80, count(1, type=3, sv=2, dv=0, block_irq=1), B + 0x20)
        self.m.words(LIST + 0x80, END, count(1))
        self.list(0b0100, type=2)                       # source loaded, target goes on
        self.copy(A, B)
        #      block 0           block 1: from A + 0x20          block 2: source goes on, target loaded; 3: source again
        self.assertEqual(self.m.load(B, 0x30), self.data[:16] + self.data[0x20:0x28] + bytes(8) +
                         self.data[0x28:0x2C] + self.data[0x20:0x24] + bytes(8))
        self.assertEqual((self.get("CCDN"), self.get("CSDP")), (3, 2))
        self.assertEqual(self.get("CICR"), 0x4000)      # bit 28 of the last descriptor of type 3 was 0

    def test_transparent_copy(self):
        """Elements of the key colour are left out, 11.5.8"""
        self.m.words(A, 0x00020001, 0x00030002)
        self.m.words(B, 0xAAAAAAAA, 0xBBBBBBBB)
        self.copy(A, B, 4, size=1, ccr=ENABLE | POST_INC | 1 << 17, COLOR=2)
        self.assertEqual((self.m.read(B), self.m.read(B + 4)), (0xAAAA0001, 0x0003BBBB))
        self.copy(A, B, 2, ccr=ENABLE | POST_INC | 1 << 16, COLOR=0x556677)
        self.assertEqual(self.m.read(B + 4), 0x556677)


class Masters(Test):
    def test_gpu(self):
        """The GPU cannot write registers: it has the memories only"""
        import test_sgx
        m = self.machine()
        gpu = test_sgx.Gpu(m)
        m.words(test_sgx.TABLE + 4 * (0x300000 >> 12), INTC | 1)
        gpu.put(test_sgx.RING + 0x41 * 4, 0x300068, 0x13)       # second status word: priority threshold
        gpu.put(test_sgx.RING + 0x3E * 4, 2)
        gpu.kick()
        self.assertTrue(gpu.finished())
        time.sleep(.3)
        self.assertEqual(m.read(INTC + 0x68), 0xFF)

    def test_display(self):
        """The display does not read registers either: outside of the memories there is nothing"""
        m = self.machine()
        m.write(SCM + 0x270, 0x00FFFFFF)
        for register, value in ((0x7C, 479 << 16 | 639), (0x80, SCM + 0x270), (0x8C, 0), (0xAC, 1), (0xB0, 1),
                                (0xA0, 8 << 1 | 1), (0x40, 1 << 5 | 1)):
            m.write(DISPC + register, value)
        m.step(20000000)
        m.hmp("screendump %s" % m.path("s.ppm"))
        with open(m.path("s.ppm"), "rb") as f:
            self.assertEqual(f.read()[15:18], bytes(3))


if __name__ == "__main__":
    unittest.main()
