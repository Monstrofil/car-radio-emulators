# SPDX-License-Identifier: GPL-2.0-or-later
"""What a reset of the machine or of a module reaches"""
import struct, time, unittest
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

    def exchange(self, m, *data):
        """With the companion"""
        got = []
        for b in data:
            m.write(SPI3 + 0x38, b)
            got.append(m.read(SPI3 + 0x3C))
        return got

    def send(self, m, *message):
        self.exchange(m, 0xA2, len(message), *message)

    def link(self, m):
        m.write(SPI3 + 0x2C, 7 << 7 | 1 << 20)
        m.write(SPI3 + 0x34, 1)
        self.exchange(m, 0x5E)

    def message(self, m, channel):
        """The next one on a channel, without the channel; None if there is none"""
        while True:
            self.exchange(m, 0xA1, 0)
            size = self.exchange(m, 0, 0)[1]
            data = self.exchange(m, *[0] * size)
            if not data or data[0] == channel:
                return data[1:] if data else None

    def test_companion(self):
        """What the radio asks of the V850 on channel 4: a reset, which reaches the board, and what it runs"""
        def mode(m):
            self.link(m)
            self.send(m, 0, 1, 5, *[0x81] * 5)                  # flow control: the link is up
            self.send(m, 4, 0x21, 0xFE)
            return self.message(m, 4)

        def marker(m):
            return m.read(0x48002270) == 0x5555

        m = self.machine("-no-shutdown")
        self.assertEqual(mode(m), [0x61, 0xFE, 2])
        for request, after in ([0x21, 0xFD], 1), ([0x11], 2):
            m.write(0x48002270, 0x5555)
            self.send(m, 4, *request)
            time.sleep(.3)
            self.assertFalse(marker(m))
            self.assertEqual(mode(m), [0x61, 0xFE, after])
        m.write(0x48002270, 0x5555)
        for other in [0x12], [0x21, 0xFC], [0x11, 0], []:
            self.send(m, 4, *other)
        time.sleep(.3)
        self.assertTrue(marker(m))
        self.assertTrue(m.qmp("query-status")["running"])
        self.send(m, 4, 0x13)
        time.sleep(.3)
        self.assertEqual(m.qmp("query-status")["status"], "shutdown")

    def test_companion_clock(self):
        """Channel 9: the V850 tells the time to who opens it, takes a new one, and keeps it over a reset"""
        def opened(m):
            self.link(m)
            for clients in 0x80, 0x81, 0x81, 0x80:
                self.send(m, 0, 1, 12, *[0x81] * 9, clients, 0x81, 0x81)
            first = self.message(m, 9)
            self.assertIsNone(self.message(m, 9))               # only once
            return first

        def form(seconds):
            t = time.gmtime(seconds)
            return [*struct.pack("<IH", seconds, t.tm_year), *t[1:6]]

        m = self.machine("-rtc", "base=2024-02-29T23:59:30,clock=vm")
        start = 1709251170
        self.assertEqual(opened(m), form(start))
        m.step(40 * 10**9)
        self.assertEqual(opened(m), form(start + 40))
        self.send(m, 9, *form(1500000000))
        m.step(5 * 10**9)
        m.reset()
        self.assertEqual(opened(m), form(1500000005))

    def test_companion_cluster(self):
        """Channel 18: texts for the instrument cluster; a wrong length is found, the boot loader says nothing"""
        m = self.machine("-no-shutdown")
        self.link(m)
        self.send(m, 0, 1, 18, *[0x81] * 18)
        for message, answer in (([0x4A], 5), ([0x49, 1, 3, 0, 65], 1), ([0x49, 0, 3], 1), ([0x49, 2, 3, 0, 65], 3),
                                ([0x49, 1, 3, 0, 65, 0], 3)):
            self.send(m, 18, *message)
            self.assertEqual(self.message(m, 18), [0x80, 1, answer], message)
        for other in [], [0x49], [0x49, 0], [0x4A, 0], [0x4B]:
            self.send(m, 18, *other)
            self.assertIsNone(self.message(m, 18), other)
        self.send(m, 4, 0x21, 0xFD)
        time.sleep(.3)
        self.link(m)
        self.send(m, 0, 1, 18, *[0x81] * 18)
        self.send(m, 18, 0x4A)
        self.assertIsNone(self.message(m, 18))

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
