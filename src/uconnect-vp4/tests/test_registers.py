# SPDX-License-Identifier: GPL-2.0-or-later
"""Register accesses of 8 and 16 bits, which the interconnect of the chip allows for most modules"""
import unittest
from cmc import *


class Narrow(Test):
    def test_plain(self):
        """A narrow write replaces its part of the word, a narrow read gives its part"""
        m = self.machine()
        for name, address in {
                "pad configuration": SCM + 0x30, "clock enable": CM + 0xA10, "power management": PRM + 0xA48,
                "interrupt mask": INTC + 0x84, "timer load": 0x49032000 + 0x2C, "timer match": 0x49032000 + 0x38,
                "GPIO rising": GPIO[1] + 0x48, "GPIO falling": GPIO[4] + 0x4C, "DMA source": SDMA + 0x80 + 0x1C,
                "MMC argument": 0x4809C108, "SPI transfer level": SPI3 + 0x7C, "display timing": DISPC + 0x64,
                "GPMC timing": GPMC + 0x90, "McBSP frame sync": 0x49022000 + 0x28, "USB host debug": 0x48064044,
                "stub": 0x48002270}.items():
            with self.subTest(name):
                m.write(address, 0x44332211)
                self.assertEqual(m.read(address), 0x44332211)
                self.assertEqual([m.read(address + i, 1) for i in range(4)], [0x11, 0x22, 0x33, 0x44])
                self.assertEqual([m.read(address + i, 2) for i in (0, 2)], [0x2211, 0x4433])
                m.write(address + 1, 0xAA, 1)
                self.assertEqual(m.read(address), 0x4433AA11)
                m.write(address + 2, 0x5566, 2)
                self.assertEqual(m.read(address), 0x5566AA11)
                m.write(address, 0x7788, 2)
                self.assertEqual(m.read(address), 0x55667788)

    def test_ones_act(self):
        """Set, clear and write-1-to-clear registers: the bytes that are not written do nothing"""
        m = self.machine()
        m.write(INTC + 0x84, 0)
        m.write(INTC + 0x8C + 1, 0x81, 1)           # MIR_SET
        self.assertEqual(m.read(INTC + 0x84), 0x8100)
        m.write(INTC + 0x88 + 1, 0x80, 1)           # MIR_CLEAR
        self.assertEqual(m.read(INTC + 0x84), 0x0100)
        m.write(GPIO[1] + 0x3C, 0)
        m.write(GPIO[1] + 0x94 + 2, 0x8001, 2)      # SETDATAOUT
        self.assertEqual(m.read(GPIO[1] + 0x3C), 0x80010000)
        m.write(GPIO[1] + 0x90 + 3, 0x80, 1)        # CLEARDATAOUT
        self.assertEqual(m.read(GPIO[1] + 0x3C), 0x00010000)
        m.write(GPIO[1] + 0x40, 0xFFFFFFFF)         # both level interrupts: every line, status bits all set
        m.write(GPIO[1] + 0x44, 0xFFFFFFFF)
        m.write(GPIO[1] + 0x40, 0)
        m.write(GPIO[1] + 0x44, 0)
        self.assertEqual(m.read(GPIO[1] + 0x18), 0xFFFFFFFF)
        m.write(GPIO[1] + 0x18 + 1, 0x0F, 1)        # IRQSTATUS
        self.assertEqual(m.read(GPIO[1] + 0x18), 0xFFFFF0FF)

    def test_data_ports(self):
        """The ports of the NAND take commands and addresses of 8 and 16 bits as they are"""
        m = self.machine()
        for size in 1, 2:
            m.write(GPMC + 0x7C, 0x90, size)        # read ID
            m.write(GPMC + 0x80, 0, size)
            self.assertEqual(m.read(GPMC + 0x84, 2) & 0xFF, 0x2C)


if __name__ == "__main__":
    unittest.main()
