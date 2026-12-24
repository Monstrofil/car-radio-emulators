#!/usr/bin/env python3
"""The devices of the NBT EVO machine that the SYNC 3 one does not have.

    WORK=... python3 -I tests/test_machine.py [-v] [Class.test ...]

No firmware is needed: the tests write to the registers themselves (QEMU's
"qtest" accelerator), on images made here. Where the CPU has to run, it runs a
few instructions from the flash.

A build of "SANITIZE=1 ./build_qemu.sh" finds more: each report of ASan and UBSan
about the files of the machine is a failure.

    QEMU     the emulator, default $WORK/qemu/build/qemu-system-arm
    SYSROOT  its libraries, default $WORK/sysroot if there is one
    SLOW     factor for the time limits, default 1, and 10 for build-asan
    TESTDIR  where the images and sockets go, default $WORK/tests
"""
import fcntl
import json
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import termios
import time
import unittest

WORK = os.environ.get('WORK') or os.path.join(
    os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'),
    'nbtevo-qemu')
QEMU = os.environ.get('QEMU') or WORK + '/qemu/build/qemu-system-arm'
LIBS = (os.environ.get('SYSROOT') or
        WORK + '/sysroot') + '/usr/lib/x86_64-linux-gnu'
SLOW = float(os.environ.get('SLOW') or (10 if 'asan' in QEMU else 1))
TESTDIR = os.environ.get('TESTDIR') or WORK + '/tests'

MIB = 1 << 20
BUS, WINDOW = 0x08000000, 0x5e000000        # the companion chip, seen twice
LINK, FAR = 0x5c000000, 0x5d000000
WAKE, WAKE_ACK, STANDBY, STANDBY_ACK, WAIT = 0x50, 0x54, 0x60, 0x64, 0x68
EVENTS = 0x1c
SPI, GPIO, METER, SYSTEM = 0x404000, 0x40c000, 0x40e800, 0x40f000
SATA_PHY, ETHERNET_PHY = 0x406178, 0x40f0d4
MCSPI2 = 0x4809a000
EMIF = 0x4c000000, 0x4d000000
RAM = 0x80000000


def flash_image():
    """16 MiB in which every word says where it is"""
    return b''.join(struct.pack('<I', 0xf1000000 | i)
                    for i in range(0, 16 * MIB, 4))


class Machine:
    flash = None

    def __init__(self, directory, *arguments, accel='qtest', flash=None):
        self.directory = directory
        nor, emmc = (os.path.join(directory, n) for n in ('nor', 'emmc'))
        with open(nor, 'wb') as f:
            f.write(flash or self.default_flash())
        with open(emmc, 'wb') as f:
            f.truncate(16 * MIB)
        listeners = []
        paths = [os.path.join(directory, n) for n in ('qtest', 'qmp')]
        for path in paths:
            listener = socket.socket(socket.AF_UNIX)
            listener.bind(path)
            listener.listen(1)
            listener.settimeout(30 * SLOW)
            listeners.append(listener)
        environment = dict(os.environ, TMPDIR=directory, UBSAN_OPTIONS='',
                           ASAN_OPTIONS='detect_leaks=0:quarantine_size_mb=16')
        if os.path.isdir(LIBS):
            environment['LD_LIBRARY_PATH'] = LIBS
        self.errors = open(os.path.join(directory, 'stderr'), 'w+')
        self.process = subprocess.Popen(
            [QEMU, '-accel', accel, '-qtest-log', 'none', '-display', 'none',
             '-nic', 'none', '-M', 'nbtevo',
             '-drive', 'if=mtd,format=raw,readonly=on,file=' + nor,
             '-drive', 'if=sd,format=raw,file=' + emmc,
             '-qtest', 'unix:' + paths[0], '-qmp', 'unix:' + paths[1],
             *arguments], env=environment, stdin=subprocess.DEVNULL,
            stdout=self.errors, stderr=self.errors)
        self.qtest = self.monitor = self.answers = self.lines = None
        try:
            self.qtest = listeners[0].accept()[0]
            self.monitor = listeners[1].accept()[0]
        except socket.timeout:
            report = self.report()
            self.end()
            raise AssertionError(report) from None
        finally:
            for listener, path in zip(listeners, paths):
                listener.close()
                os.unlink(path)
        for s in (self.qtest, self.monitor):
            s.settimeout(30 * SLOW)
        self.answers, self.lines = (s.makefile('r')
                                    for s in (self.qtest, self.monitor))
        self.events = []
        self.lines_high = {}                    # see watch()
        try:
            self.lines.readline()
            self.qmp('qmp_capabilities')
        except BaseException:
            self.end()
            raise

    @classmethod
    def default_flash(cls):
        if cls.flash is None:
            cls.flash = flash_image()
        return cls.flash

    def report(self):
        self.errors.seek(0)
        return 'exit status %s\n%s' % (self.process.poll(), self.errors.read())

    def end(self):
        self.process.kill()
        self.process.wait()
        for s in (self.qtest, self.monitor, self.answers, self.lines,
                  self.errors):
            if s:
                s.close()

    def message(self):
        try:
            line = self.lines.readline()
        except ConnectionResetError:
            line = ''
        if not line:
            raise AssertionError(self.report())
        return json.loads(line)

    def qmp(self, command, **arguments):
        self.monitor.sendall(json.dumps(
            {'execute': command, 'arguments': arguments}).encode() + b'\n')
        while True:
            message = self.message()
            if 'event' not in message:
                return message
            self.events.append(message['event'])

    def reset(self):
        self.events = []
        self.qmp('system_reset')
        while 'RESET' not in self.events:
            self.events.append(self.message().get('event'))

    def migrate(self, path, other):
        """To another machine, which waits for it"""
        self.qmp('stop')
        assert 'return' in self.qmp('migrate', uri='file:' + path)
        while True:
            status = self.qmp('query-migrate')['return'].get('status')
            if status in ('completed', 'failed'):
                break
            time.sleep(0.05)
        assert status == 'completed'
        assert 'return' in other.qmp('migrate-incoming', uri='file:' + path)
        while other.qmp('query-status')['return']['status'] == 'inmigrate':
            time.sleep(0.05)

    def command(self, text):
        self.qtest.sendall(text.encode() + b'\n')
        answer = self.answers.readline()
        while answer.startswith('IRQ '):
            _, change, number = answer.split()
            self.lines_high[int(number)] = change == 'raise'
            answer = self.answers.readline()
        if not answer.startswith('OK'):
            raise AssertionError(text + ': ' + answer + self.report())
        return answer[3:]

    def write(self, address, value, size='l'):
        self.command('write%s %#x %#x' % (size, address, value))

    def read(self, address, size='l'):
        return int(self.command('read%s %#x' % (size, address)), 16)

    def step(self, microseconds):
        self.command('clock_step %d' % (microseconds * 1000))

    def watch(self):
        """From now on interrupts come here and not to the GIC"""
        self.command('irq_intercept_in /machine/mpcore')

    def link_up(self):
        self.write(LINK + WAKE, 1)
        self.write(LINK + STANDBY, 0)


class Case(unittest.TestCase):
    def machine(self, *arguments, **options):
        directory = tempfile.mkdtemp(dir=TESTDIR)
        self.addCleanup(shutil.rmtree, directory)
        m = Machine(directory, *arguments, **options)
        self.addCleanup(self.finish, m)
        return m

    def finish(self, m):
        m.errors.seek(0)
        text = m.errors.read()
        m.end()
        for block in re.split(r'\n(?=\S+ runtime error:|=+$)', text):
            if (('runtime error:' in block or 'AddressSanitizer' in block) and
                    re.search(r'hw/arm/(nbtevo|sync3)/', block)):
                self.fail(block[:3000])

    def is_word(self, m, address, value):
        self.assertEqual(hex(m.read(address)), hex(value))


class Link(Case):
    def test_starts_in_standby(self):
        m = self.machine()
        for end in LINK, FAR:
            self.is_word(m, end + WAKE_ACK, 0)
            self.is_word(m, end + STANDBY_ACK, 1)

    def test_handshake(self):
        m = self.machine()
        m.write(LINK + WAKE, 1)
        self.is_word(m, LINK + WAKE_ACK, 1)
        self.is_word(m, LINK + EVENTS, 1 << 2)
        m.write(LINK + EVENTS, 1 << 2)
        self.is_word(m, LINK + EVENTS, 0)
        m.write(LINK + STANDBY, 0)
        self.is_word(m, LINK + STANDBY_ACK, 0)
        self.is_word(m, LINK + WAIT, 0)
        self.is_word(m, LINK + EVENTS, 1 << 3)

    def test_window_needs_the_link(self):
        m = self.machine()
        self.assertNotEqual(m.read(WINDOW + 0x100), 0xf1000100)
        m.write(LINK + WAKE, 1)
        self.assertNotEqual(m.read(WINDOW + 0x100), 0xf1000100)
        m.write(LINK + STANDBY, 0)
        self.is_word(m, WINDOW + 0x100, 0xf1000100)
        m.write(LINK + STANDBY, 1)
        self.assertNotEqual(m.read(WINDOW + 0x100), 0xf1000100)

    def test_far_end_does_not_switch_the_window(self):
        m = self.machine()
        m.link_up()
        m.write(FAR + STANDBY, 1)
        self.is_word(m, FAR + STANDBY_ACK, 1)
        self.is_word(m, WINDOW + 0x100, 0xf1000100)

    def test_parts_of_a_word(self):
        m = self.machine()
        m.write(LINK + 0x40, 0x11223344)
        m.write(LINK + 0x42, 0xabcd, 'w')
        m.write(LINK + 0x41, 0x99, 'b')
        self.is_word(m, LINK + 0x40, 0xabcd9944)
        self.assertEqual(m.read(LINK + 0x42, 'w'), 0xabcd)
        m.write(LINK + WAKE, 1)
        m.write(LINK + EVENTS + 1, 0xff, 'b')           # clears another byte
        self.is_word(m, LINK + EVENTS, 1 << 2)


class Flash(Case):
    def test_window(self):
        m = self.machine()
        self.is_word(m, BUS, 0xf1000000)
        self.is_word(m, BUS + 0x1ffffc, 0xf11ffffc)
        m.write(BUS + 0x100, 0)                         # a ROM
        self.is_word(m, BUS + 0x100, 0xf1000100)

    def test_window_moves(self):
        m = self.machine()
        m.write(BUS + SPI + 0xa0, 0x300000)
        self.is_word(m, BUS + 4, 0xf1300004)
        for beyond in 0xe00004, 0x1000000, 0xffffffff:
            m.write(BUS + SPI + 0xa0, beyond)
            self.is_word(m, BUS, 0xf1000000)

    def test_read_by_command(self):
        m = self.machine()
        m.write(BUS + SPI + 0x80, 0)
        m.write(BUS + SPI + 0x30, 0x41000 << 8)
        m.write(BUS + SPI + 0x50, 12 * 4 - 1)           # 12 bytes
        self.assertEqual(m.read(BUS + SPI + 0x14) & 1, 1)
        m.write(BUS + SPI + 0x20, 0x3b00)
        # data come in order, wherever they are read
        self.is_word(m, BUS + 0x41000, 0xf1041000)
        self.is_word(m, BUS, 0xf1041004)
        self.assertEqual(m.read(BUS + 2, 'w'), 0x1008)
        self.assertEqual(m.read(BUS, 'w'), 0xf104)
        self.is_word(m, BUS, 0xffffffff)                # no more
        m.write(BUS + SPI + 0x80, 1)
        self.is_word(m, BUS, 0xf1000000)

    def test_second_registers(self):
        m = self.machine()
        self.assertEqual(m.read(BUS + SPI + 0x114) & 0x10001, 1)
        m.write(BUS + SPI + 0x150, 23)
        m.write(BUS + SPI + 0x120, 0x9f00)              # who is there?
        self.is_word(m, BUS + SPI + 0x15c, 0xffffffff)
        self.is_word(m, BUS + 4, 0xf1000004)            # the window stays

    def test_idle_uart(self):
        m = self.machine()
        uart = BUS + 0x40a000
        m.write(uart + 0xc, 0x80)
        m.write(uart, 0x34)
        self.is_word(m, uart, 0x34)                     # the divisor
        m.write(uart + 0xc, 3)
        m.write(uart, 0x55)
        self.is_word(m, uart, 0)                        # that was sent
        for _ in range(2):
            self.is_word(m, uart + 0x14, 0x60)
            self.is_word(m, uart + 8, 1)
            m.write(uart + 0x14, 0)
            m.write(uart + 8, 7)

    def test_bad_images(self):
        for size in 1 * MIB, 3 * MIB:
            with self.assertRaisesRegex(AssertionError, 'power of two'):
                self.machine(flash=bytes(size))


class Companion(Case):
    def test_clock_meter(self):
        m = self.machine()
        meter = BUS + METER
        m.write(meter + 4, 0x800)
        m.write(meter, 0x801)
        self.is_word(m, meter, 0)
        self.is_word(m, meter + 0x10, 200 * 0x800 // 25)
        self.is_word(m, meter + 0x170, 0x2800)          # 125 MHz
        self.is_word(m, meter + 0x30, 0)                # was not asked for
        m.write(meter + 4, 0xf000)
        m.write(meter, 0x1fff)
        self.is_word(m, meter + 0x70, 400 * 0xf000 // 25)

    def phy(self, m, port, word):
        m.write(port, word)
        answer = m.read(port + 4)
        m.write(port, 0)
        self.assertEqual(m.read(port + 4) >> 16, 0)
        self.assertEqual(answer >> 16, 1)
        return answer & 0xffff

    def test_phy_ports(self):
        m = self.machine()
        for port, value in (BUS + SATA_PHY, 0x202), (BUS + ETHERNET_PHY, 0xbeef):
            self.phy(m, port, 1 << 16 | 19)
            self.phy(m, port, 1 << 17 | value)
            self.phy(m, port, 1 << 18)
        for port, value in (BUS + SATA_PHY, 0x202), (BUS + ETHERNET_PHY, 0xbeef):
            self.assertEqual(self.phy(m, port, 1 << 19), value)
            self.phy(m, port, 1 << 16 | 18)
            self.assertEqual(self.phy(m, port, 1 << 19), 0)
        self.phy(m, port, 1 << 16 | 0xffff)             # none such
        self.assertEqual(self.phy(m, port, 1 << 19), 0)

    def test_gpio(self):
        m = self.machine()
        for bank in BUS + GPIO, BUS + GPIO + 0x100:
            m.write(bank + 0x8, 0x00ff)
            m.write(bank + 0x2c, 0x1010)
            m.write(bank + 0x2d, 0x01, 'b')
            self.is_word(m, bank + 4, 0x1110)
            self.is_word(m, bank, 0x0010)
            m.write(bank + 0x31, 0x10, 'b')
            self.is_word(m, bank + 4, 0x0110)
            self.is_word(m, bank + 0x30, 0)

    def test_identity(self):
        m = self.machine()
        for offset in 0x8, 0x18:
            before = m.read(BUS + SYSTEM + offset)
            m.write(BUS + SYSTEM + offset, 0x55)
            self.is_word(m, BUS + SYSTEM + offset, before)
        self.assertEqual(m.read(BUS + SYSTEM + 8) & 1, 1)

    def test_one_chip_behind_both_buses(self):
        m = self.machine()
        m.link_up()
        m.write(WINDOW + GPIO + 4, 0x1234)
        self.is_word(m, BUS + GPIO + 4, 0x1234)


class Mcspi(Case):
    def test_slave_without_a_master(self):
        m = self.machine()
        m.write(MCSPI2 + 0x110, 2)
        self.is_word(m, MCSPI2 + 0x110, 0)
        self.assertEqual(m.read(MCSPI2 + 0x114) & 1, 1)
        m.write(MCSPI2 + 0x128, 4)
        self.is_word(m, MCSPI2 + 0x118, 0)
        m.write(MCSPI2 + 0x134, 1)
        self.is_word(m, MCSPI2 + 0x118, 1)              # transmitter empty
        m.write(MCSPI2 + 0x138, 0x82)
        m.write(MCSPI2 + 0x118, 1)
        self.is_word(m, MCSPI2 + 0x118, 0)
        self.is_word(m, MCSPI2 + 0x130, 0)              # it stays full
        m.step(1000000)
        self.is_word(m, MCSPI2 + 0x130, 0)
        self.is_word(m, MCSPI2 + 0x118, 0)

    def test_flags(self):
        m = self.machine()
        m.write(MCSPI2 + 0x134, 1)
        self.is_word(m, MCSPI2 + 0x130, 6)              # room to send
        m.write(MCSPI2 + 0x12c, 0x180103c0)             # both FIFOs, 8 bits
        self.is_word(m, MCSPI2 + 0x130, 0x2e)           # both empty
        m.write(MCSPI2 + 0x138, 1)
        self.is_word(m, MCSPI2 + 0x130, 0x22)
        for _ in range(31):
            m.write(MCSPI2 + 0x138, 1)
        self.is_word(m, MCSPI2 + 0x130, 0x30)           # sender full
        m.write(MCSPI2 + 0x12c, 0x100103c0)             # the FIFO changes
        self.is_word(m, MCSPI2 + 0x130, 0x22)

    def test_enable_empties_the_fifo(self):
        m = self.machine()
        m.write(MCSPI2 + 0x12c, 0x180103c0)
        m.write(MCSPI2 + 0x134, 1)
        m.write(MCSPI2 + 0x138, 1)
        self.is_word(m, MCSPI2 + 0x130, 0x22)
        m.write(MCSPI2 + 0x134, 0)
        m.write(MCSPI2 + 0x134, 1)
        self.is_word(m, MCSPI2 + 0x130, 0x2e)

    def test_no_dma_while_it_is_off(self):
        m = self.machine()
        m.write(MCSPI2 + 0x17c, 0xf0f)
        m.write(MCSPI2 + 0x12c, 0x1801c3c0)
        dma(m, 3, RAM, MCSPI2 + 0x138, 16, 43, to_memory=False)
        m.step(1000)
        self.assertEqual(m.read(DMA(3)) & 1 << 7, 1 << 7)
        m.write(MCSPI2 + 0x134, 1)
        m.step(1000)
        self.assertEqual(m.read(DMA(3)) & 1 << 7, 0)

    def test_interrupt(self):
        m = self.machine()
        m.watch()
        m.write(MCSPI2 + 0x134, 1)
        self.assertFalse(m.lines_high.get(66))
        m.write(MCSPI2 + 0x11c, 1)
        self.assertTrue(m.lines_high.get(66))
        m.write(MCSPI2 + 0x118, 1)
        self.assertFalse(m.lines_high[66])


class Controller:
    """The program at the other end of the V850's link, here the test"""

    def __init__(self, case, *arguments):
        directory = tempfile.mkdtemp(dir=TESTDIR)
        case.addCleanup(shutil.rmtree, directory)
        self.path = os.path.join(directory, 'v850')
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(self.path)
            listener.listen(1)
            listener.settimeout(30 * SLOW)
            self.machine = case.machine(
                '-chardev', 'socket,id=v850,path=' + self.path,
                '-machine', 'v850=v850', *arguments)
            self.socket = listener.accept()[0]
        case.addCleanup(self.socket.close)
        self.socket.settimeout(10 * SLOW)

    def requests(self):
        """Numbers of the requests that have come"""
        self.machine.read(MCSPI2)               # QEMU has done what it was told
        numbers = []
        self.socket.setblocking(False)
        time.sleep(0.05)
        try:
            data = self.socket.recv(1 << 20)
        except BlockingIOError:
            data = b''
        self.socket.settimeout(10 * SLOW)
        while data:
            length, number = struct.unpack_from('<HH', data)
            assert length == 2
            numbers.append(number)
            data = data[4:]
        return numbers

    def message(self, seconds=0.05):
        """The next one, or None"""
        self.machine.read(MCSPI2)
        self.socket.settimeout(seconds * SLOW)
        try:
            length, = struct.unpack('<H', self.socket.recv(2, socket.MSG_WAITALL))
            return self.socket.recv(length, socket.MSG_WAITALL)
        except socket.timeout:
            return None
        finally:
            self.socket.settimeout(10 * SLOW)

    def answer(self, number, data):
        self.socket.sendall(struct.pack('<HH', 2 + len(data), number) + data)
        end = time.monotonic() + 10 * SLOW
        while struct.unpack('i', fcntl.ioctl(self.socket, termios.TIOCOUTQ,
                                             bytes(4)))[0]:
            assert time.monotonic() < end, 'QEMU does not read'
            time.sleep(0.001)
        self.machine.read(MCSPI2)               # and has done with it


LINE = BUS + GPIO
GPIO8 = 0x48053000
LAST = 1 << 15                                          # of an answer's number


def frame(data):
    """A message on channel 26, as io-ipc makes it"""
    return struct.pack('<HBB', len(data) << 4 | 1, 26, 0) + data


def request(m):
    """As the loader does it: high, then an output, then low"""
    m.write(LINE + 4, m.read(LINE + 4) | 2)
    m.write(LINE + 8, m.read(LINE + 8) | 2)
    m.write(LINE + 4, m.read(LINE + 4) & ~2)


def withdraw(m):
    """High, and for long enough"""
    m.write(LINE + 4, m.read(LINE + 4) | 2)
    m.step(101000)


def listen(m):
    """A slave that polls, as the loader has it"""
    m.write(MCSPI2 + 0x110, 2)
    m.write(MCSPI2 + 0x128, 4)
    m.write(MCSPI2 + 0x12c, 0x13c2)
    m.write(MCSPI2 + 0x134, 1)
    m.write(MCSPI2 + 0x118, 0xffffffff)


def poll(m, count, step=8):
    """Up to count bytes, each cleared as the loader does it"""
    data = b''
    for _ in range(count):
        for _ in range(20):
            if m.read(MCSPI2 + 0x118) & 4:
                break
            m.step(step)
        else:
            break
        data += bytes([m.read(MCSPI2 + 0x13c)])
        m.write(MCSPI2 + 0x118, 4)
    return data


SDMA, DMA_CHANNEL, DMA_LINE = 0x4a056000, 8, 44


def listen_with_dma(m, length):
    """A ring filled in packets of 16 bytes, as the starter's plugin has it"""
    channel = SDMA + 0x80 + DMA_CHANNEL * 0x60
    for offset, value in ((0x10, 0), (0x14, 512), (0x18, length // 512),
                          (0x1c, MCSPI2 + 0x13c), (0x20, RAM), (0x28, 16),
                          (0x08, 1 << 3), (0x04, 1 << 15 | DMA_CHANNEL),
                          (0x00, 1 << 24 | 1 << 18 | 1 << 14 | 1 << 7 | 1 << 5 |
                           DMA_LINE >> 5 << 19 | DMA_LINE & 31)):
        m.write(channel + offset, value)
    m.write(MCSPI2 + 0x110, 2)
    m.write(MCSPI2 + 0x128, 4)
    m.write(MCSPI2 + 0x17c, 0xf0f)
    m.write(MCSPI2 + 0x12c, 0x1801d3c2)
    m.write(MCSPI2 + 0x134, 1)


def DMA(channel):
    return SDMA + 0x80 + channel * 0x60


def dma(m, channel, source, target, length, line, to_memory):
    """Packets of 16 bytes, as io-ipc has them"""
    base = DMA(channel)
    m.write(base, 0)
    for offset, value in ((0x10, 0), (0x14, length), (0x18, 1), (0x1c, source),
                          (0x20, target), (0x28, 16), (0x30, 16),
                          (0x00, 1 << 18 | 1 << 7 | 1 << 5 | line >> 5 << 19 |
                           line & 31 | (1 << 24 | 1 << 14 if to_memory else
                                        1 << 12))):
        m.write(base + offset, value)


def memory(m, length):
    return bytes.fromhex(m.command('read %#x %#x' % (RAM, length)).strip()[2:])


class V850(Case):
    def test_request_line(self):
        c = Controller(self)
        m = c.machine
        self.assertEqual(c.requests(), [])
        request(m)
        self.assertEqual(c.requests(), [1])
        m.write(LINE + 4, 0)                            # low already
        self.assertEqual(c.requests(), [])
        for low, high in (LINE + 0x30, LINE + 0x2c), (LINE + 8, LINE + 8):
            m.write(high, 0 if high == LINE + 8 else 2)
            m.step(101000)
            m.write(low, 2)
        self.assertEqual(c.requests(), [2, 3])
        m.write(LINE + 0x104, 2)                        # not in this bank
        m.write(LINE + 0x104, 0)
        m.write(LINE + 4, 4)                            # another pin
        self.assertEqual(c.requests(), [])
        m.reset()
        self.assertEqual(c.requests(), [])
        request(m)
        self.assertEqual(c.requests(), [1])

    def test_slave_that_polls(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        c.answer(1, bytes(range(1, 17)))
        self.is_word(m, MCSPI2 + 0x118, 0)              # no time has passed
        m.step(8)
        self.is_word(m, MCSPI2 + 0x118, 5)
        self.is_word(m, MCSPI2 + 0x130, 7)
        self.assertEqual(poll(m, 20), bytes(range(1, 17)))

    def test_next_byte_waits_for_the_slave(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        c.answer(1, b'\x11\x22')
        m.step(1000)
        self.is_word(m, MCSPI2 + 0x13c, 0x11)
        m.step(1000)
        self.is_word(m, MCSPI2 + 0x130, 6)              # event not cleared yet
        m.write(MCSPI2 + 0x118, 4)
        m.step(200)
        self.is_word(m, MCSPI2 + 0x13c, 0x22)

    def test_slave_that_does_not_listen(self):
        c = Controller(self)
        m = c.machine
        request(m)
        c.answer(1, b'\x11\x22')
        m.step(1000)
        listen(m)
        self.assertEqual(poll(m, 1), b'')

    def test_end_of_a_request(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        c.answer(1, b'\x11\x22\x33')
        self.assertEqual(poll(m, 1), b'\x11')
        withdraw(m)
        # the next one was in the slave already; the rest does not come
        self.assertEqual(poll(m, 3), b'\x22')
        c.answer(1, b'\x44')
        self.assertEqual(poll(m, 1), b'')               # too late
        request(m)
        c.answer(1, b'\x44')
        self.assertEqual(poll(m, 1), b'')               # not to this one
        c.answer(2, b'\x55')
        c.answer(2, b'\x66')                            # one answer each
        self.assertEqual(poll(m, 2), b'\x55')

    def test_two_edges_are_one_request(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        m.write(LINE + 8, 2)                            # low at once
        for _ in range(2):
            m.write(LINE + 0x2c, 2)
            m.write(LINE + 0x30, 2)
        self.assertEqual(c.requests(), [1])
        c.answer(1, b'\x11\x22\x33')
        self.assertEqual(poll(m, 1), b'\x11')
        m.write(LINE + 0x2c, 2)                         # the answer has begun
        m.step(99000)
        m.write(LINE + 0x30, 2)
        m.step(200000)
        self.assertEqual(poll(m, 5), b'\x22\x33')
        self.assertEqual(c.requests(), [])
        m.write(LINE + 0x2c, 2)                         # it is complete
        m.write(LINE + 0x30, 2)
        self.assertEqual(c.requests(), [2])
        c.answer(2, b'\x44')
        self.assertEqual(poll(m, 5), b'\x44')

    def test_slave_with_dma(self):
        c = Controller(self)
        m = c.machine
        m.watch()
        listen_with_dma(m, 8192)
        m.write(SDMA + 0x18, 1 << DMA_CHANNEL)
        request(m)
        sent = random.Random(2).randbytes(8192 + 512)   # once round the ring
        c.answer(1, sent)
        m.step(8 * 500)
        self.assertFalse(m.lines_high.get(12))
        for _ in range(20):         # sDMA pauses for 250 us when the host is busy
            m.step(100)
            if m.lines_high.get(12):
                break
        self.assertTrue(m.lines_high.get(12))           # the first 512
        self.assertEqual(memory(m, 512), sent[:512])
        for _ in range(9700 * 8 // 100):
            m.step(100)
        got = memory(m, 8192)
        self.assertEqual(got, sent[8192:] + sent[512:8192])
        self.is_word(m, MCSPI2 + 0x130, 0x2e)

    def test_word_is_cut_to_its_length(self):
        c = Controller(self)
        m = c.machine
        m.write(MCSPI2 + 0x12c, 0x180111c0)             # 4 bits
        m.write(MCSPI2 + 0x134, 1)
        request(m)
        c.requests()
        c.answer(1, b'\xa5')
        m.step(100)
        self.is_word(m, MCSPI2 + 0x13c, 5)

    def test_fifo_loses_nothing(self):
        c = Controller(self)
        m = c.machine
        m.write(MCSPI2 + 0x128, 4)
        m.write(MCSPI2 + 0x17c, 0xf00)
        m.write(MCSPI2 + 0x12c, 0x100103c0)             # receiving FIFO, polled
        m.write(MCSPI2 + 0x134, 1)
        m.write(MCSPI2 + 0x118, 1)
        request(m)
        sent = bytes(range(200))
        c.answer(1, sent)
        m.step(8 * 15)
        self.is_word(m, MCSPI2 + 0x118, 1)              # below its level
        m.step(8 * 300)
        self.is_word(m, MCSPI2 + 0x118, 5)
        self.is_word(m, MCSPI2 + 0x130, 0x47)           # full
        got = b''
        while not m.read(MCSPI2 + 0x130) & 0x20:
            got += bytes([m.read(MCSPI2 + 0x13c)])
            m.step(8)
        self.assertEqual(got, sent)

    def test_program_that_does_not_read(self):
        c = Controller(self)
        m = c.machine
        m.write(LINE + 8, 2)
        start = time.monotonic()
        for _ in range(70000):                          # QEMU must not wait
            m.write(LINE + 0x2c, 2)
            m.step(101000)
            m.write(LINE + 0x30, 2)
        self.is_word(m, LINE + 4, 0)
        self.assertLess(time.monotonic() - start, 120 * SLOW)
        numbers = c.requests()
        self.assertEqual(numbers[0], 1)
        while more := c.requests():
            numbers += more
        self.assertEqual(sorted(numbers), numbers)
        self.assertLess(len(numbers), 20000)            # the others are dropped
        withdraw(m)
        m.write(LINE + 0x30, 2)
        self.assertEqual(c.requests(), [32767])         # does not start again

    def test_program_that_has_shut_its_ear(self):
        """Each write is an error then, but the connection does not end"""
        c = Controller(self)
        m = c.machine
        c.socket.shutdown(socket.SHUT_RD)
        for _ in range(3):
            request(m)
            withdraw(m)
        request(m)
        m.read(MCSPI2)

        def used():
            with open('/proc/%d/stat' % m.process.pid) as f:
                return sum(map(int, f.read().rsplit(')')[1].split()[11:13]))
        before = used()
        time.sleep(1)
        self.assertLess(used() - before, 0.3 * os.sysconf('SC_CLK_TCK'))
        listen(m)
        c.answer(4, b'\x11')                            # it can still speak
        self.assertEqual(poll(m, 1), b'\x11')

    def test_dma_reaches_ports_and_ram_only(self):
        """The GIC, for one, wants to know which CPU asks: there is none here"""
        m = self.machine()
        channel = SDMA + 0x80 + DMA_CHANNEL * 0x60
        for bad in (0x48211100, 0x48212000, 0x4a056080, 0x30000000, BUS + GPIO,
                    MCSPI2 + 0x134):
            for source, target in (bad, RAM), (RAM, bad):
                for offset, value in ((0x0c, 0xffff), (8, 1 << 8),
                                      (0x10, 2), (0x14, 1),
                                      (0x18, 1), (0x1c, source), (0x20, target),
                                      (0, 1 << 14 | 1 << 12 | 1 << 7)):
                    m.write(channel + offset, value)
                m.step(1000)
                self.assertEqual(m.read(channel) & 1 << 7, 0)
                self.assertTrue(m.read(channel + 0x0c) & 1 << 8, hex(bad))

    def test_bad_messages(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        for bad in b'\0\0', b'\1\0x', b'\2\0\1\0', b'\xff\xff\1\0':
            c.socket.sendall(bad)
            time.sleep(0.05 * SLOW)
        self.assertEqual(poll(m, 1), b'')
        c.answer(1, bytes([7]) * 16384)                 # the longest
        self.assertEqual(poll(m, 3), b'\7\7\7')

    def test_message_in_parts(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        for part in b'\4', b'\0\1':
            c.socket.sendall(part)
            time.sleep(0.05 * SLOW)
        m.reset()                                       # does not lose its place
        listen(m)
        request(m)
        c.socket.sendall(b'\0\x11\x22')
        time.sleep(0.05 * SLOW)
        self.assertEqual(poll(m, 2), b'\x11\x22')

    def test_reset(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        c.answer(1, b'\x11\x22')
        m.step(20)
        m.reset()
        self.is_word(m, MCSPI2 + 0x118, 0)
        self.is_word(m, MCSPI2 + 0x130, 2)
        listen(m)
        self.assertEqual(poll(m, 1), b'')

    def test_snapshot(self):
        c = Controller(self)
        m = c.machine
        listen(m)
        request(m)
        self.assertEqual(c.requests(), [1])
        c.answer(1, b'\x11\x22\x33')
        self.assertEqual(poll(m, 1), b'\x11')
        path = os.path.join(m.directory, 'state')
        d = Controller(self, '-incoming', 'defer')
        m.migrate(path, d.machine)
        self.assertEqual(d.requests(), [])              # it has been answered
        self.assertEqual(poll(d.machine, 3), b'\x22\x33')

        withdraw(d.machine)
        request(d.machine)
        self.assertEqual(d.requests(), [2])
        e = Controller(self, '-incoming', 'defer')
        d.machine.migrate(path + '2', e.machine)
        e.machine.qmp('cont')
        self.assertEqual(e.requests(), [2])             # once more
        e.answer(2, b'\x44')
        self.assertEqual(poll(e.machine, 1), b'\x44')

    # The IPC after the start: SRQ, SACK and TXDONE, see machine/nbtevo_v850.c

    def ipc(self, *arguments):
        """After the last request: a slave with DMA, as io-ipc has it"""
        c = Controller(self, *arguments)
        m = c.machine
        m.write(GPIO8 + 0x134, 0xffffffef)              # TXDONE is an output
        m.write(GPIO8 + 0x148, 1 << 6)                  # SACK: rising edge
        listen(m)
        request(m)
        self.assertEqual(c.requests(), [1])
        c.answer(1 | LAST, b'\x11')
        self.assertEqual(poll(m, 1), b'\x11')
        m.write(MCSPI2 + 0x110, 2)
        m.write(MCSPI2 + 0x128, 4)
        m.write(MCSPI2 + 0x17c, 0xf0f)
        m.write(MCSPI2 + 0x12c, 0x1801c3c3)
        m.write(MCSPI2 + 0x134, 1)
        m.write(MCSPI2 + 0x118, 1)
        dma(m, 4, MCSPI2 + 0x13c, RAM, 65536, 44, to_memory=True)
        m.write(LINE + 0x2c, 2)
        m.step(100000)                                  # high for long enough
        self.srq(m, False)                              # but no SRQ for long
        self.assertEqual(self.sack(m), (0, 0))
        return c, m

    def srq(self, m, level):
        m.write(LINE + (0x2c if level else 0x30), 2)
        m.step(110)

    def sack(self, m):
        """Its level, and if it has gone high since the last look"""
        edge = m.read(GPIO8 + 0x24) >> 6 & 1
        m.write(GPIO8 + 0x2c, 1 << 6)
        return m.read(GPIO8 + 0x138) >> 6 & 1, edge

    def wait_for_sack(self, m):
        """It rises when the frame is over; on a busy host the DMA pauses"""
        for _ in range(2000):
            m.step(100)
            if self.sack(m)[1]:
                break
        else:
            self.fail('no SACK')
        self.assertEqual(self.sack(m), (1, 0))

    def done(self, m):
        """The slave has taken the frame"""
        m.write(GPIO8 + 0x190, 1 << 4)
        m.write(GPIO8 + 0x194, 1 << 4)

    def send(self, c, frame):
        """What the OMAP gets of a frame of the V850, but for its TXDONE"""
        m = c.machine
        c.answer(0, frame)
        self.wait_for_sack(m)

    def say(self, c, data):
        """A frame of the OMAP, up to the V850's second SACK"""
        m = c.machine
        self.srq(m, True)
        self.assertEqual(self.sack(m), (1, 1))
        length = (len(data) + 15) & ~15
        m.command('write %#x %#x 0x%s' % (RAM + 0x4000, length,
                                          data.ljust(length, b'\xee').hex()))
        dma(m, 3, RAM + 0x4000, MCSPI2 + 0x138, length, 43, to_memory=False)
        m.step(1)
        self.assertEqual(m.read(MCSPI2 + 0x130) & 8, 0)
        self.assertEqual(self.sack(m), (1, 0))
        m.write(LINE + 0x30, 2)
        self.wait_for_sack(m)
        self.assertEqual(m.read(DMA(3)) & 1 << 7, 0)    # the DMA has ended
        self.assertEqual(m.read(MCSPI2 + 0x130) & 8, 8)
        return data.ljust(length, b'\xee')

    def test_ipc_from_the_omap(self):
        c, m = self.ipc()
        choice = random.Random(3)
        for length in 1, 12, 13, 500, 4095:
            data = frame(choice.randbytes(length))
            sent = self.say(c, data)
            self.assertEqual(c.message(), b'\0\0' + sent)
            self.assertEqual(self.sack(m), (1, 0))      # until TXDONE
            m.step(5000)
            self.assertEqual(self.sack(m), (1, 0))
            self.done(m)
            m.step(110)
            self.assertEqual(self.sack(m), (0, 0))
            m.step(110)

    def test_ipc_waits_for_each_word(self):
        """Without DMA, and with a slave that is late: nothing is made up"""
        c, m = self.ipc()
        m.write(MCSPI2 + 0x12c, 0x180183c3)
        data = frame(bytes(range(1, 13)))
        self.srq(m, True)
        for value in data[:3]:
            m.write(MCSPI2 + 0x138, value)
        self.srq(m, False)
        for count in range(3, 16):
            self.assertIsNone(c.message(0.01))
            m.write(MCSPI2 + 0x138, data[count])
            m.step(100)
        m.step(200)
        self.assertEqual(c.message(), b'\0\0' + data)
        self.assertEqual(self.sack(m), (1, 1))

    def test_loader_writes_one_word(self):
        """and takes an underflow for an error; its channel only receives"""
        c = Controller(self)
        m = c.machine
        listen(m)
        m.write(MCSPI2 + 0x138, 0x82)
        m.write(MCSPI2 + 0x118, 1)
        request(m)
        c.answer(1, bytes(range(16)))
        for i in range(16):
            m.step(8)
            self.assertEqual(m.read(MCSPI2 + 0x118) & ~1, 4)
            self.assertEqual(m.read(MCSPI2 + 0x13c), i)
            m.write(MCSPI2 + 0x118, 5)

    def test_ipc_underflow(self):
        """A slave that has nothing to send says so, but only once it has begun"""
        c, m = self.ipc()
        self.send(c, frame(b'\x11'))
        self.assertEqual(m.read(MCSPI2 + 0x118) & 2, 0)
        for _ in range(2):
            self.done(m)
            m.step(220)
            self.say(c, frame(b'\x22'))
            self.assertEqual(m.read(MCSPI2 + 0x118) & 2, 0)
            self.done(m)
            m.step(220)
            self.send(c, frame(b'\x33'))
            self.assertEqual(m.read(MCSPI2 + 0x118) & 2, 2)
            m.write(MCSPI2 + 0x118, 2)

    def test_ipc_checksum_makes_it_longer(self):
        c, m = self.ipc()
        data = struct.pack('<HBBI', 9 << 4, 26, 0x40, 0) + bytes(9)
        self.assertEqual(len(self.say(c, data)), 32)
        self.assertEqual(len(c.message()), 34)

    def test_ipc_to_the_omap(self):
        c, m = self.ipc()
        first, second = frame(b'\x55' * 500), frame(b'\x66')
        c.answer(0, first)
        c.answer(0, second)                             # has to wait
        m.step(8 * 512)
        self.assertEqual(self.sack(m), (0, 0))          # not faster than 1 MHz
        self.wait_for_sack(m)
        self.assertEqual(m.read(DMA(4) + 0x3c), 65536 - 512)
        self.assertEqual(memory(m, 512), first.ljust(512, b'\0'))
        for _ in range(20):
            m.step(100)
        self.assertEqual(m.read(DMA(4) + 0x3c), 65536 - 512)
        dma(m, 4, MCSPI2 + 0x13c, RAM, 65536, 44, to_memory=True)
        self.done(m)
        self.wait_for_sack(m)
        self.assertEqual(memory(m, 16), second.ljust(16, b'\0'))

    def test_ipc_frame_waits_for_the_other_end(self):
        """SRQ rises while the V850 sends; its SACK for it is the second"""
        c, m = self.ipc()
        c.answer(0, frame(bytes(100)))
        m.step(300)
        self.srq(m, True)
        self.assertEqual(self.sack(m), (0, 0))
        self.wait_for_sack(m)
        self.assertEqual(m.read(DMA(4) + 0x3c), 65536 - 112)
        self.done(m)
        m.step(110)
        self.assertEqual(self.sack(m), (0, 0))
        m.step(110)
        self.assertEqual(self.sack(m), (1, 1))

    def test_ipc_begins_after_the_last_request(self):
        c = Controller(self)
        m = c.machine
        m.write(GPIO8 + 0x148, 1 << 6)
        listen(m)
        request(m)
        c.answer(1, b'\x11')
        self.assertEqual(poll(m, 1), b'\x11')
        c.answer(0, frame(b'\x22'))                    # too early: dropped
        withdraw(m)
        self.assertEqual(self.sack(m), (0, 0))
        m.write(LINE + 0x30, 2)
        c.answer(2 | LAST, b'\x33')
        self.assertEqual(poll(m, 1), b'\x33')
        self.assertEqual(c.requests(), [1, 2])
        for _ in range(2):                              # a short one is a request
            m.write(LINE + 0x2c, 2)
            m.step(99000)
            self.assertEqual(self.sack(m), (0, 0))
            m.write(LINE + 0x30, 2)
        self.assertEqual(c.requests(), [3])
        c.answer(3 | LAST, b'\x44')
        self.assertEqual(poll(m, 1), b'\x44')
        withdraw(m)
        m.step(110)
        self.assertEqual(self.sack(m), (1, 1))
        self.assertEqual(c.requests(), [])
        self.assertEqual(poll(m, 1), b'')

    def test_ipc_gives_up(self):
        """An OMAP that stops in the middle does not stop the V850"""
        c, m = self.ipc()
        self.srq(m, True)
        self.assertEqual(self.sack(m), (1, 1))
        m.step(900000)
        self.assertEqual(self.sack(m), (1, 0))
        m.step(200000)                                  # and once more
        self.assertEqual(self.sack(m), (1, 1))
        self.srq(m, False)                              # but it sends nothing
        m.step(1100000)
        self.assertEqual(self.sack(m), (0, 0))
        self.assertIsNone(c.message())
        self.send(c, frame(b'\x11'))                   # but no TXDONE
        m.step(1100000)
        self.assertEqual(self.sack(m), (0, 0))
        self.send(c, frame(b'\x22'))

    def test_ipc_frame_outlives_the_other_way(self):
        """The V850 gives up what the OMAP sends, not what itself has to send"""
        c, m = self.ipc()
        self.srq(m, True)
        self.assertEqual(self.sack(m), (1, 1))
        c.answer(0, frame(b'\x33'))
        self.srq(m, False)
        self.assertEqual(self.sack(m), (0, 0))
        m.step(1100000)
        self.wait_for_sack(m)
        self.assertEqual(memory(m, 16), frame(b'\x33').ljust(16, b'\0'))

    def test_ipc_ends_with_a_reset(self):
        c, m = self.ipc()
        self.send(c, frame(b'\x11'))
        c.answer(0, frame(b'\x22'))
        c.answer(0, frame(b'\x33'))
        m.reset()
        m.write(GPIO8 + 0x148, 1 << 6)
        self.assertEqual(self.sack(m), (0, 0))
        listen(m)
        m.step(2000)
        self.assertEqual(poll(m, 1), b'')
        request(m)
        self.assertEqual(c.requests(), [1])
        c.answer(1, b'\x44')
        self.assertEqual(poll(m, 1), b'\x44')

    def test_ipc_program_with_bad_frames(self):
        c, m = self.ipc()
        c.answer(0, bytes(4113))                        # longer than there are
        m.step(2000)
        self.assertEqual(self.sack(m), (0, 0))
        self.send(c, bytes(4112))
        self.done(m)

    def test_ipc_snapshot(self):
        """In the middle of a frame, each way"""
        c, m = self.ipc()
        data = frame(b'\x55' * 200)
        c.answer(0, data)
        for _ in range(9):
            now = m.command('clock_step 100000')
        d = Controller(self, '-incoming', 'defer')
        m.migrate(os.path.join(m.directory, 'state'), d.machine)
        m = d.machine
        m.qmp('cont')
        m.command('clock_set ' + now.strip())  # not in a snapshot
        self.wait_for_sack(m)
        self.assertEqual(memory(m, 208), data.ljust(208, b'\0'))
        self.done(m)
        m.step(220)
        self.assertEqual(self.say(d, data), data.ljust(208, b'\xee'))
        self.assertEqual(d.message(), b'\0\0' + data.ljust(208, b'\xee'))

    def test_no_such_chardev(self):
        with self.assertRaisesRegex(AssertionError, "no chardev with the ID 'x'"):
            self.machine('-machine', 'v850=x')


class Soc(Case):
    def test_board(self):
        m = self.machine()
        self.is_word(m, 0x4a002204, 0x1b99802f)
        self.is_word(m, 0x4ae0c204, 0x1b99802f)
        gpio4, gpio8 = m.read(0x48059138), m.read(0x48053138)
        board = (gpio4 >> 4 & 1 | gpio4 & 2 | gpio8 & 4 | gpio4 & 8)
        self.assertEqual(board, 8)

    def test_temperature(self):
        m = self.machine()
        for sensor in 0x4a00232c, 0x4a002330, 0x4a002334:
            code = m.read(sensor) & 0x3ff       # -40..125 degrees Celsius
            self.assertTrue(540 <= code <= 945)

    def test_memory_controller(self):
        m = self.machine()
        for emif in EMIF:
            self.assertEqual(m.read(emif + 0x140) & 0x3f, 0x3f)
            m.write(emif + 0xdc, 0x80000000)
            self.assertEqual(m.read(emif + 0xdc) >> 31, 0)
            m.write(emif + 0x94, 1)
            self.is_word(m, emif + 0x94, 0)

    def run_code(self, *words, size=2 * MIB):
        flash = struct.pack('<%dI' % len(words), *words).ljust(size, b'\xff')
        m = self.machine(accel='tcg', flash=flash)
        end = time.monotonic() + 20 * SLOW
        while m.read(RAM + 4) != 1 and time.monotonic() < end:
            time.sleep(0.02)
        self.is_word(m, RAM + 4, 1)
        return m

    def test_window_moves_under_a_program(self):
        """QEMU cannot map a part of a page, and the program is in the window"""
        m = self.run_code(
            0xe3a04102,                     # mov r4, #0x80000000
            0xe30410a0,                     # movw r1, #0x40a0
            0xe3401840,                     # movt r1, #0x0840
            0xe3a00c02,                     # mov r0, #0x200
            0xe5810000,                     # str r0, [r1]
            0xf57ff06f,                     # isb: QEMU looks at its map again
            0xe3a03302,                     # mov r3, #0x08000000
            0xe2833a01,                     # add r3, r3, #0x1000
            0xe5932000,                     # ldr r2, [r3]
            0xe5842000,                     # str r2, [r4]
            0xe3a00001,                     # mov r0, #1
            0xe5840004,                     # str r0, [r4, #4]
            0xeafffffe,                     # b .
            size=4 * MIB)
        self.is_word(m, RAM, 0xffffffff)

    def test_starts_in_the_flash_and_changes_to_hyp(self):
        m = self.run_code(
            0xe3a04102,                     # mov r4, #0x80000000
            0xe10f0000,                     # mrs r0, cpsr
            0xe5840008,                     # str r0, [r4, #8]
            0xe28f0008,                     # add r0, pc, #8
            0xe300c102,                     # movw r12, #0x102
            0xe1600071,                     # smc #1
            0xeafffffe,                     # b .
            0xe10f0000,                     # mrs r0, cpsr
            0xe5840000,                     # str r0, [r4]
            0xe3a00001,                     # mov r0, #1
            0xe5840004,                     # str r0, [r4, #4]
            0xeafffffe)                     # b .
        self.assertEqual(m.read(RAM + 8) & 0x1f, 0x13)
        self.assertEqual(m.read(RAM) & 0x1f, 0x1a)


STATE = (LINK + 0x40, LINK + WAKE_ACK, FAR + 0x44, BUS, BUS + GPIO + 4,
         BUS + SPI + 0xa0, BUS + METER + 0x170, BUS + 0x200010,
         BUS + 0x41fffc, WINDOW + SYSTEM + 0x280, MCSPI2 + 0x118,
         MCSPI2 + 0x12c)


def change_state(m):
    m.link_up()
    m.write(LINK + 0x40, 0x163)
    m.write(FAR + 0x44, 0x190)
    m.write(BUS + SPI + 0xa0, 0x300000)
    m.write(BUS + GPIO + 4, 0x77)
    m.write(BUS + METER + 4, 0x800)
    m.write(BUS + METER, 0x800)
    m.write(BUS + 0x200010, 0x5555)
    m.write(BUS + 0x41fffc, 0x6666)
    m.write(BUS + SYSTEM + 0x280, 0x11021222)
    m.write(MCSPI2 + 0x134, 1)
    m.write(MCSPI2 + 0x12c, 0x113c2)


class Whole(Case):
    def test_reset(self):
        m = self.machine()
        before = [m.read(a) for a in STATE]
        change_state(m)
        after = [m.read(a) for a in STATE]
        for address, x, y in zip(STATE, before, after):
            self.assertNotEqual(x, y, hex(address))
        m.reset()
        self.assertEqual([m.read(a) for a in STATE], before)

    def test_snapshot(self):
        m = self.machine()
        change_state(m)
        m.write(BUS + SPI + 0x80, 0)                    # in a manual read
        m.write(BUS + SPI + 0x50, 63)
        m.write(BUS + SPI + 0x20, 0x3b00)
        m.read(BUS)
        m.write(BUS + ETHERNET_PHY, 1 << 16 | 7)
        m.write(BUS + ETHERNET_PHY, 1 << 17 | 0x1234)
        m.write(BUS + ETHERNET_PHY, 1 << 18)
        addresses = [a for a in STATE if a != BUS]
        before = [m.read(a) for a in addresses]
        path = os.path.join(m.directory, 'state')
        n = self.machine('-incoming', 'defer')
        m.migrate(path, n)
        self.assertEqual([n.read(a) for a in addresses], before)
        self.is_word(n, BUS, 0xf1000004)                # the read goes on
        n.write(BUS + ETHERNET_PHY, 1 << 19)
        self.is_word(n, BUS + ETHERNET_PHY + 4, 0x11234)

    def test_random_accesses(self):
        m = self.machine()
        m.link_up()
        choice = random.Random(1)
        ranges = ((BUS, 16 * MIB), (WINDOW, 16 * MIB), (LINK, 0x1000),
                  (FAR, 0x1000), (MCSPI2, 0x1000), (BUS + SPI, 0x100),
                  (BUS + METER, 0x200), (BUS + SYSTEM, 0x100),
                  (BUS + SATA_PHY, 8))
        for _ in range(20000):
            base, length = choice.choice(ranges)
            size, step = choice.choice((('b', 1), ('w', 2), ('l', 4), ('q', 8)))
            address = base + choice.randrange(length) // step * step
            if choice.random() < 0.6:
                m.write(address, choice.choice(
                    (0, 1, choice.getrandbits(8 * step), (1 << 8 * step) - 1)),
                    size)
            else:
                m.read(address, size)
        m.reset()
        self.is_word(m, BUS, 0xf1000000)


if __name__ == '__main__':
    os.makedirs(TESTDIR, exist_ok=True)
    unittest.main()
