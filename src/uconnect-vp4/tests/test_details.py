# SPDX-License-Identifier: GPL-2.0-or-later
"""Single registers and small rules that differed from the manual"""
import shutil, tempfile, unittest
from cmc import *

SIR_IRQ, SIR_FIQ, AGREE, IRQ_PRIORITY, FIQ_PRIORITY = 0x40, 0x44, 0x48, 0x60, 0x64
SYNC, MMC1, I2C1, EHCI, OHCI = 0x48320000, 0x4809C000, 0x48070000, 0x48064800, 0x48064400


class Details(Test):
    def test_fast_interrupt(self):
        """FIQ and IRQ are latched and released each for itself"""
        m = self.machine()
        for n, ilr in ((3, 5 << 2 | 1), (4, 6 << 2)):
            m.write(INTC + 0x100 + 4 * n, ilr)
        m.write(INTC + 0x88, 1 << 3 | 1 << 4)
        m.write(INTC + 0x90, 1 << 3 | 1 << 4)
        self.assertEqual(m.read(INTC + SIR_IRQ), 4)
        self.assertEqual(m.read(INTC + SIR_FIQ), 3)
        self.assertEqual((m.read(INTC + IRQ_PRIORITY), m.read(INTC + FIQ_PRIORITY)), (6, 5))
        m.write(INTC + 0x94, 1 << 3 | 1 << 4)                   # no more requests: a priority would be that of a new one
        m.write(INTC + AGREE, 1)
        self.assertEqual((m.read(INTC + IRQ_PRIORITY), m.read(INTC + FIQ_PRIORITY)), (0xFFFFFFC0, 5))
        m.write(INTC + AGREE, 2)
        self.assertEqual(m.read(INTC + FIQ_PRIORITY), 0xFFFFFFC0)

    def test_sync_counter(self):
        """32 kHz since the reset, which starts it at 3"""
        m = self.machine()
        first = m.read(SYNC + 0x10)
        m.step(10**9)
        self.assertEqual((first, m.read(SYNC + 0x10)), (3, 3 + 32768))

    def test_reset_cause(self):
        m = self.machine()
        self.assertEqual(m.read(PRM + 0x1258), 1)
        for ask, cause in (2, 2), (4, 1):
            m.write(PRM + 0x1250, ask)
            time.sleep(.3)
            self.assertEqual(m.read(PRM + 0x1258), cause)

    def test_i2c_off(self):
        """I2C_EN = 0 resets the state of the controller but not its settings"""
        m = self.machine()
        for register, value in ((0x30, 5), (0x34, 0xD), (0x38, 0xF), (0x04, 0x1F), (0x14, 0x505)):
            m.write(I2C1 + register, value, 2)
        m.write(I2C1 + 0x24, 0x8000, 2)
        m.write(I2C1 + 0x24, 0, 2)
        self.assertEqual([m.read(I2C1 + r, 2) for r in (0x30, 0x34, 0x38, 0x04)], [5, 0xD, 0xF, 0x1F])
        m.write(I2C1 + 0x20, 2, 2)
        self.assertEqual(m.read(I2C1 + 0x30, 2), 0)

    def test_usb_host(self):
        """Three ports and the companion for slow devices"""
        m = self.machine("-device", "usb-kbd,usb_version=1")
        self.assertEqual(m.read(EHCI + 4) & 0xFFFF, 0x1313)
        self.assertEqual(m.read(OHCI) & 0xFF, 0x10)
        self.assertEqual(m.read(OHCI + 0x48) & 0xFF, 3)
        self.assertEqual(sum(m.read(OHCI + 0x54 + 4 * n) & 1 for n in range(3)), 1)

    def test_card_silent(self):
        """A read from a card that sends nothing ends with a data timeout, not with old data"""
        m = self.machine()
        m.write(MMC1 + 0x12C, 0xE << 16 | 5 | 2 << 6)
        m.write(MMC1 + 0x134, 0xFFFFFFFF)
        m.write(MMC1 + 0x104, 1 << 16 | 512)
        m.write(MMC1 + 0x10C, 17 << 24 | 1 << 21 | 1 << 4)
        m.step(10**6)
        self.assertEqual(m.read(MMC1 + 0x130) & (1 << 20 | 1 << 5), 0)
        self.assertEqual(m.read(MMC1 + 0x124) & 1 << 11, 0)
        m.step(3 * 10**9)
        self.assertEqual(m.read(MMC1 + 0x130) & (1 << 20 | 1 << 5), 1 << 20)

    def test_ignition(self):
        """The reset of the radio does not turn the key of the car"""
        folder = tempfile.mkdtemp(prefix="cmc-test-")
        self.addCleanup(shutil.rmtree, folder)
        m = self.machine("-chardev", "socket,id=ioc,path=%s/s,server=on,wait=off" % folder)
        off = bytes.fromhex("0201000100000300000001")
        m.connect(folder + "/s").sendall(b"2 " + off.hex().encode() + b"\n")
        time.sleep(.3)
        m.reset()

        def spi(*data):
            got = []
            for b in data:
                m.write(SPI3 + 0x38, b)
                got.append(m.read(SPI3 + 0x3C))
            return bytes(got)
        m.write(SPI3 + 0x2C, 7 << 7 | 1 << 20)
        m.write(SPI3 + 0x34, 1)
        spi(0xA2, 3, 2, 1, 1)                                   # any message on the power channel is answered
        spi(0xA1, 0)
        self.assertEqual(spi(0, 0), bytes([0xA1, 12]))
        self.assertEqual(spi(*[0] * 12), b"\2" + off)


if __name__ == "__main__":
    unittest.main()
