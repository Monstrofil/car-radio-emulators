# SPDX-License-Identifier: GPL-2.0-or-later
"""What a reset of the machine or of a module reaches"""
import time, unittest
from cmc import *

BANK, DSP_PIN, TUNER_PIN = GPIO[2], 1 << 28, 1 << 27          # GPIO 92 and 91
OE, DATAOUT, SETDATAOUT = 0x34, 0x3C, 0x94
I2C1 = 0x48070000


class Reset(Test):
    def release(self, m, pin):
        """The usual order of a driver: low, output, high"""
        m.write(BANK + DATAOUT, 0)
        m.write(BANK + OE, 0xFFFFFFFF & ~pin)
        m.write(BANK + SETDATAOUT, pin)

    def spi(self, m, *data):
        """To the audio DSP, chip select 1 of SPI3"""
        m.write(SPI3 + 0x40, 7 << 7 | 1 << 20)
        m.write(SPI3 + 0x48, 1)
        got = []
        for b in data:
            m.write(SPI3 + 0x4C, b)
            got.append(m.read(SPI3 + 0x50))
        m.write(SPI3 + 0x40, 7 << 7)
        m.write(SPI3 + 0x48, 0)
        return got

    def register(self, m, address, size=2):
        return int.from_bytes(self.spi(m, 1, address >> 8, address & 0xFF, *[0] * size)[3:], "big")

    def test_dsp(self):
        """The registers of the DSP go back to their defaults with the reset line, which a reset of the SoC pulls"""
        for how in "machine", "module", "line":
            m = self.machine()
            self.release(m, DSP_PIN)
            self.assertEqual(self.register(m, 0xE21F), 0x1F00)
            self.spi(m, 0, 0xE2, 0x1F, 0x12, 0x34)
            self.spi(m, 0, 0x20, 0x00, 1, 2, 3, 4, 5, 6)
            self.assertEqual((self.register(m, 0xE21F), self.register(m, 0x2000, 6)), (0x1234, 0x010203040506))
            if how == "machine":
                m.reset()
            elif how == "module":
                m.write(BANK + 0x10, 2)
            else:
                m.write(BANK + DATAOUT, 0)
            self.assertEqual(self.register(m, 0xE21F), 0x1F00, how)
            self.assertEqual(self.register(m, 0x2000, 6), 0 if how == "machine" else 0x010203040506, how)
            self.release(m, DSP_PIN)
            self.assertEqual(self.register(m, 0xE21F), 0x1F00, how)

    def test_tuner_line(self):
        """The tuners answer once the radio's software has released their reset line, and not after a reset"""
        def answers(m):
            m.write(I2C1 + 0x24, 0x8000, 2)
            m.write(I2C1 + 0x08, 0xFFFF, 2)
            m.write(I2C1 + 0x2C, 0x62, 2)
            m.write(I2C1 + 0x18, 1, 2)
            m.write(I2C1 + 0x24, 0x8403, 2)                     # master, receive, start, stop
            got = m.read(I2C1 + 0x1C, 2) if not m.read(I2C1 + 0x08, 2) & 2 else None
            return got == 0x80                                  # clear to send
        m = self.machine()
        self.assertFalse(answers(m))
        self.release(m, TUNER_PIN)
        self.assertTrue(answers(m))
        m.reset()
        self.assertFalse(answers(m))
        self.release(m, TUNER_PIN)
        self.assertTrue(answers(m))

    def test_companion(self):
        """What the radio asks of the V850 on channel 4: a reset, which reaches the board, and what it runs"""
        def exchange(m, *data):
            got = []
            for b in data:
                m.write(SPI3 + 0x38, b)
                got.append(m.read(SPI3 + 0x3C))
            return got

        def send(m, *message):
            exchange(m, 0xA2, len(message), *message)

        def mode(m):
            m.write(SPI3 + 0x2C, 7 << 7 | 1 << 20)
            m.write(SPI3 + 0x34, 1)
            exchange(m, 0x5E)
            send(m, 0, 1, 5, *[0x81] * 5)                       # flow control: the link is up
            send(m, 4, 0x21, 0xFE)
            for _ in range(10):
                exchange(m, 0xA1, 0)
                data = exchange(m, *[0] * exchange(m, 0, 0)[1])
                if data and data[0] == 4:
                    return data[1:]

        def marker(m):
            return m.read(0x48002270) == 0x5555

        m = self.machine("-no-shutdown")
        self.assertEqual(mode(m), [0x61, 0xFE, 2])
        for request, after in ([0x21, 0xFD], 1), ([0x11], 2):
            m.write(0x48002270, 0x5555)
            send(m, 4, *request)
            time.sleep(.3)
            self.assertFalse(marker(m))
            self.assertEqual(mode(m), [0x61, 0xFE, after])
        m.write(0x48002270, 0x5555)
        for other in [0x12], [0x21, 0xFC], [0x11, 0], []:
            send(m, 4, *other)
        time.sleep(.3)
        self.assertTrue(marker(m))
        self.assertTrue(m.qmp("query-status")["running"])
        send(m, 4, 0x13)
        time.sleep(.3)
        self.assertEqual(m.qmp("query-status")["status"], "shutdown")

    def test_gpio_module(self):
        """SYSCONFIG bit 1, and all registers"""
        for how in "machine", "module":
            m = self.machine()
            defaults = {r: m.read(BANK + r) for r in (0x10, 0x20, 0x30, 0x34, 0x3C, 0x48, 0x50, 0x54)}
            for r in defaults:
                m.write(BANK + r, 0x55)
            if how == "machine":
                m.reset()
            else:
                m.write(BANK + 0x10, 2)
            self.assertEqual({r: m.read(BANK + r) for r in defaults}, defaults, how)

    def test_unmodelled(self):
        """Registers without a model, and what the boot ROM leaves in them"""
        m = self.machine()
        before = m.read(0x480022F0), m.read(0x48002270), m.read(0x6D000080)
        self.assertEqual(before[0], 0x30F)
        for a in 0x480022F0, 0x48002270, 0x6D000080:
            m.write(a, 0x5555)
        m.reset()
        self.assertEqual((m.read(0x480022F0), m.read(0x48002270), m.read(0x6D000080)), before)


if __name__ == "__main__":
    unittest.main()
