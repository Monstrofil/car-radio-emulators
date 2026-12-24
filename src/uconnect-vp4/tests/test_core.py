# SPDX-License-Identifier: GPL-2.0-or-later
"""Interrupt controller, timers, UART and the link to the companion controller"""
import re, shutil, socket, tempfile, time, unittest
from cmc import *

US, MS = 1000, 1000000
TISR, TIER, TCLR, TCRR, TLDR, TTGR, TMAR = 0x18, 0x1C, 0x24, 0x28, 0x2C, 0x30, 0x38
TIMER2, TIMER3, CLKSEL_PER = 0x49032000, 0x49034000, CM + 0x1040
SIR_IRQ, CONTROL = INTC + 0x40, INTC + 0x48


def soft(m, *numbers):
    for n in numbers:
        m.write(INTC + 0x88 + n // 32 * 0x20, 1 << n % 32)
        m.write(INTC + 0x90 + n // 32 * 0x20, 1 << n % 32)


class Interrupts(Test):
    def test_equal_priority(self):
        """TRM 12.4.1.3: of simultaneous interrupts with one priority the highest number is served first"""
        m = self.machine()
        soft(m, 10, 20, 70)
        self.assertEqual(m.read(SIR_IRQ), 70)
        m.write(INTC + 0x100 + 4 * 10, 5 << 2)
        m.write(INTC + 0x100 + 4 * 20, 5 << 2)
        m.write(INTC + 0x100 + 4 * 70, 6 << 2)
        m.write(CONTROL, 1)
        self.assertEqual(m.read(SIR_IRQ), 20)

    def test_lowest_priority(self):
        m = self.machine()
        soft(m, 10)
        m.write(INTC + 0x100 + 4 * 10, 63 << 2)
        self.assertEqual(m.read(SIR_IRQ), 10)


class SlowReader(Test):
    """A program that connects to a socket and does not read must not stop the machine"""
    def connected(self, *args):
        folder = tempfile.mkdtemp(prefix="cmc-test-")
        self.addCleanup(shutil.rmtree, folder)
        m = self.machine(*(a.replace("SOCKET", folder + "/s") for a in args), timeout=20)
        c = m.connect(folder + "/s")
        c.settimeout(3)
        self.addCleanup(c.close)
        m.qmp("query-status")
        return m, c

    def test_uart(self):
        m, c = self.connected("-serial", "unix:SOCKET,server=on,wait=off")
        m.write(UART3 + 0x20, 0)
        sent = 0
        while not m.read(UART3 + 0x44) & 1:         # until the transmit FIFO is full
            m.write(UART3, 0x41 + sent % 26)
            sent += 1
            self.assertLess(sent, 1000000)
        self.assertEqual(m.read(UART3 + 0x68), 64)
        self.assertEqual(m.read(UART3 + 0x14) & 0x60, 0)
        got = b""
        while len(got) < sent:
            got += c.recv(65536)
        self.assertEqual(got, bytes(0x41 + i % 26 for i in range(sent)))
        self.assertEqual(m.read(UART3 + 0x14) & 0x60, 0x60)

    def test_companion(self):
        m, c = self.connected("-chardev", "socket,id=ioc,path=SOCKET,server=on,wait=off")
        m.write(SPI3 + 0x2C, 7 << 7 | 1 << 20)
        m.write(SPI3 + 0x34, 1)
        for n in range(500):
            for b in [0xA2, 254, 12, n & 255] + [0x55] * 252:
                m.write(SPI3 + 0x38, b)
        got = b""
        while True:
            try:
                got += c.recv(65536)
            except TimeoutError:
                break
        lines = got.decode().split("\n")
        self.assertEqual(lines.pop(), "")           # whole messages only, the first ones, in order
        self.assertGreater(len(lines), 60)
        for n, line in enumerate(lines):
            self.assertEqual(line, "> 12 %02x" % (n & 255) + "55" * 252)
        self.assertIn("dropped", m.logged())


if __name__ == "__main__":
    unittest.main()
