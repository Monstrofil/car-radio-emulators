# SPDX-License-Identifier: GPL-2.0-or-later
"""Interrupt controller, timers, UART and the link to the companion controller"""
import os, re, shutil, socket, tempfile, time, unittest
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


    def test_preemption(self):
        """TRM 12.5.3: read the priority, write it to THRESHOLD, read the number, agree to a new one"""
        m = self.machine()
        soft(m, 20)
        m.write(INTC + 0x100 + 4 * 20, 5 << 2)
        self.assertEqual(m.read(INTC + 0x60), 5)
        m.write(INTC + 0x68, 5)
        self.assertEqual(m.read(SIR_IRQ), 20)
        m.write(CONTROL, 1)
        m.write(INTC + 0x100 + 4 * 30, 5 << 2)
        soft(m, 30)
        self.assertEqual(m.read(SIR_IRQ), 0xFFFFFF80)           # the same priority does not come between
        self.assertEqual(m.read(INTC + 0x60), 0xFFFFFFC0)
        m.write(INTC + 0x100 + 4 * 40, 4 << 2)
        soft(m, 40)
        self.assertEqual((m.read(INTC + 0x60), m.read(SIR_IRQ)), (4, 40))

    def test_threshold_zero(self):
        """TRM 12.4.1.2.2: it is as good as 1, for priority 0 is never masked"""
        m = self.machine()
        soft(m, 20)
        m.write(INTC + 0x68, 0)
        self.assertEqual(m.read(SIR_IRQ), 20)


class Sync(Test):
    def test_power_on_only(self):
        """TRM 16.6.1: the 32 kHz counter goes on through a reset that the software asks for"""
        for bits in 2, 4:
            m = self.machine()
            m.step(1000 * MS)
            m.write(PRM + 0x1250, bits)
            time.sleep(.5)
            m.step(1000 * MS)
            self.assertAlmostEqual(m.read(0x48320010), 65536, delta=10)
            m.reset()
            self.assertLess(m.read(0x48320010), 10)


class Timer(Test):
    def start(self, period=13000, enable=2):
        m = self.machine()
        m.write(CLKSEL_PER, 1)                      # 13 MHz
        m.write(TIMER2 + TIER, enable)
        m.write(TIMER2 + TLDR, -period)
        m.write(TIMER2 + TCRR, -period)
        m.write(TIMER2 + TCLR, 3)
        return m

    def late(self, m, ms, step=50 * US):
        """Goes on for a time and acknowledges each overflow at once. How many there were"""
        n = 0
        for _ in range(ms * MS // step):
            if m.read(TIMER2 + TISR) & 2:
                n += 1
                m.write(TIMER2 + TISR, 2)
                self.assertFalse(m.read(TIMER2 + TISR) & 2, "no time for anything else")
            m.step(step)
        return n

    def test_never_below_reload_value(self):
        """The counter goes from its highest value to that of TLDR, also when the host is late with the overflow"""
        # CM_CLKSEL_PER = 1, TLDR = TCRR = -13000 (1 ms), TCLR = 3; r4 counts how many of 400000 reads of TCRR give
        # less than -13000; [RAM + 4] = r4, [RAM] = 0x600d
        m = self.machine(code=[
            0xE59F104C, 0xE3A00001, 0xE5810000, 0xE59F1044, 0xE59F2044, 0xE581202C, 0xE5812028, 0xE3A00003, 0xE5810024,
            0xE59F3034, 0xE3A04000, 0xE5910028, 0xE1500002, 0x32844001, 0xE2533001, 0x1AFFFFFA, 0xE3A05102, 0xE5854004,
            0xE59F0014, 0xE5850000, 0xEAFFFFFE, 0x48005040, 0x49032000, 0xFFFFCD38, 0x00061A80, 0x0000600D])
        for _ in range(600):
            time.sleep(.2)
            done, wrong = (int(x, 16) for x in re.findall(r"0x(\w{8})", m.hmp("xp /2wx 0x80000000")))
            if done == 0x600D:
                break
        self.assertEqual((done, wrong), (0x600D, 0))

    def test_writes_do_not_cost_time(self):
        """TCLR and TMAR writes leave the counter alone, also the part of a tick that has passed"""
        m = self.machine()
        m.write(TIMER2 + TCLR, 1)                   # 32768 Hz: 30.5 us
        for i in range(500):
            m.step(20 * US)
            m.write(TIMER2 + (TMAR if i & 1 else TCLR), 1)
        self.assertAlmostEqual(m.read(TIMER2 + TCRR), 32768 * 500 * 20 // 1000000, delta=1)

    def test_late_overflows(self):
        """Overflows that the guest had no time for are delivered one after the other ..."""
        m = self.start()
        m.step(3500 * US)
        self.assertEqual(self.late(m, 5), 8)
        m.step(300 * MS)
        self.assertEqual(self.late(m, 150), 450)
        m.step(8000 * MS)
        self.assertEqual(self.late(m, 2500, 250 * US), 5001 + 2500)     # ... but not hours of them

    def test_late_overflows_dropped(self):
        """... and only while the guest still waits for them"""
        for how, register, value, left in (("disabled", TIER, 0, 6), ("stopped", TCLR, 2, 1), ("a single shot", TCLR, 1, 2),
                                           ("loaded", TCRR, -13000, 5), ("triggered", TTGR, 0, 5)):
            m = self.start()
            m.step(3500 * US)
            m.write(TIMER2 + register, value)
            self.assertEqual(self.late(m, 5), left, how)
        m = self.start(enable=0)
        m.step(3500 * US)
        self.assertEqual(self.late(m, 5), 6, "never enabled")

    def test_modes(self):
        """What the timer did right before: one shot, prescaler, match, phase after an overflow"""
        m = self.start()
        m.step(1250 * US)
        self.assertEqual(m.read(TIMER2 + TCRR), (1 << 32) - 13000 + 13 * 250)
        m.write(TIMER2 + TCLR, 0)
        m.step(5 * MS)
        self.assertEqual(m.read(TIMER2 + TCRR), (1 << 32) - 13000 + 13 * 250)
        m.write(TIMER2 + TISR, 7)
        m.write(TIMER2 + TIER, 7)
        m.write(TIMER2 + TMAR, -1300)
        m.write(TIMER2 + TCRR, -13000)
        m.write(TIMER2 + TCLR, 0x41 | 0x20)         # one shot, compare, divide by 2
        m.step(1700 * US)
        self.assertEqual(m.read(TIMER2 + TISR), 0)
        m.step(200 * US)
        self.assertEqual(m.read(TIMER2 + TISR), 1)
        m.step(200 * US)
        self.assertEqual((m.read(TIMER2 + TISR), m.read(TIMER2 + TCRR), m.read(TIMER2 + TCLR)), (3, 0, 0x60))
        m.write(TIMER2 + TISR, 3)
        m.write(TIMER2 + TLDR, -13000)
        m.write(TIMER2 + TCRR, -13000)
        m.write(TIMER2 + TCLR, 0x43)
        for _ in range(5):                          # a match in every period
            m.step(1 * MS)
            self.assertEqual(m.read(TIMER2 + TISR), 3)
            m.write(TIMER2 + TISR, 3)


class SlowReader(Test):
    """A program that connects to a socket and does not read must not stop the machine"""
    def connected(self, *args):
        folder = tempfile.mkdtemp(prefix="cmc-test-")
        self.addCleanup(shutil.rmtree, folder)
        m = self.machine(*(a.replace("SOCKET", folder + "/s") for a in args), timeout=20)
        c = m.connect(folder + "/s")
        c.settimeout(3)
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

    def test_reader_gone(self):
        """A pipe without a reader takes no more bytes: they are lost, and the machine has nothing to do for them"""
        for device in "console", "companion":
            r, w = os.pipe()
            m = self.machine(*(("-serial", "stdio") if device == "console" else ("-chardev", "stdio,id=ioc")), stdout=w)
            os.close(w)
            m.qmp("query-status")
            os.close(r)
            if device == "console":
                m.write(UART3 + 0x20, 0)
                for i in range(80):
                    m.write(UART3, 0x41)
                self.assertEqual((m.read(UART3 + 0x68), m.read(UART3 + 0x14) & 0x60), (0, 0x60))
            else:
                m.write(SPI3 + 0x2C, 7 << 7 | 1 << 20)
                m.write(SPI3 + 0x34, 1)
                for b in [0xA2, 254, 12, 0] + [0x55] * 252:
                    m.write(SPI3 + 0x38, b)
            m.step(1 * MS)                          # else the main loop waits for a timer in a clock that stands
            used = self.cpu(m)
            time.sleep(1)
            self.assertLess(self.cpu(m) - used, .3, device)

    def cpu(self, m):
        with open("/proc/%d/stat" % m.process.pid) as f:
            return sum(map(int, f.read().rsplit(")", 1)[1].split()[11:13])) / os.sysconf("SC_CLK_TCK")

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
