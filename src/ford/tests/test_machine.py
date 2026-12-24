#!/usr/bin/env python3
"""What a guest must not be able to do to the emulator, and what a reset does.

    WORK=... python3 -I tests/test_machine.py [-v] [Class.test ...]

No firmware is needed: the tests write to the registers themselves (QEMU's
"qtest" accelerator) and use an empty eMMC image with just a boot header and a
loop. Where the CPU has to run (accelerator "tcg"), it runs that.

    QEMU     the emulator, default $WORK/qemu/build/qemu-system-arm
    SYSROOT  its libraries, default $WORK/sysroot if there is one
    SLOW     factor for the time limits, default 1, and 10 for build-asan
    ACCESSES how many the random tests make, default 20000
    SEED     the first of their four seeds, default 0

A build of "SANITIZE=1 ./build_qemu.sh" finds more: each report of ASan and
UBSan on the machine's own files fails the test that caused it.
"""
import fcntl
import glob
import json
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.environ.get('WORK') or os.path.join(
    os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'),
    'sync3-qemu')
QEMU = os.environ.get('QEMU') or WORK + '/qemu/build/qemu-system-arm'
LIBS = (os.environ.get('SYSROOT') or
        WORK + '/sysroot') + '/usr/lib/x86_64-linux-gnu'
SLOW = float(os.environ.get('SLOW') or (10 if 'asan' in QEMU else 1))
OWN_FILES = re.compile(r'(sync3|omap5)[/_]\S*\.[ch]|hw/sd/sd\.c|hcd-xhci')

SDMA, DMM, PAGE_VIEW = 0x4a056000, 0x4e000000, 0x78000000
EMMC, SDIO = 0x480b4000, 0x480ad000
I2C1, I2C4 = 0x48070000, 0x4807a000
UART1, UART3, UART5 = 0x4806a000, 0x48020000, 0x48066000
TIMER, GPIO, DISPC = 0x48032000, 0x4805d000, 0x58001000
MCBSP3 = 0x49026000
RSTCTRL, RSTST = 0x4ae07c00, 0x4ae07c04
RAM = 0x80000000


class Gone(Exception):
    """The emulator ended or does not answer."""


class Machine:
    def __init__(self, directory, *arguments, options='', log=False,
                 accel='qtest', loader=b'\xfe\xff\xff\xea'):     # b .
        self.directory = directory
        self.accel = accel
        self.log = os.path.join(directory, 'log')
        paths = [os.path.join(directory, n) for n in ('qtest', 'qmp')]
        listeners = []
        for path in paths:
            listener = socket.socket(socket.AF_UNIX)
            listener.bind(path)
            listener.listen(1)
            listener.settimeout(30 * SLOW)
            listeners.append(listener)
        environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:'
                           'quarantine_size_mb=16', UBSAN_OPTIONS='')
        if os.path.isdir(LIBS):
            environment['LD_LIBRARY_PATH'] = LIBS
        self.errors = open(os.path.join(directory, 'stderr'), 'w+')
        command = [
            QEMU, '-accel', accel, '-qtest-log', 'none',
            '-display', 'none', '-nic', 'none',
            '-M', 'sync3,vehicle=%s%s' % (
                os.path.join(HERE, '../vehicles/us.conf').replace(',', ',,'),
                options),
            '-drive', 'if=sd,format=raw,snapshot=on,file=' +
            image(directory, 'emmc.img', 1, loader),
            '-qtest', 'unix:' + paths[0], '-qmp', 'unix:' + paths[1]]
        if log:
            command += ['-d', 'unimp,guest_errors', '-D', self.log]
        self.process = subprocess.Popen(
            command + list(arguments), env=environment, stdout=self.errors,
            stderr=self.errors, stdin=subprocess.DEVNULL)
        try:
            self.qtest = listeners[0].accept()[0]
            self.monitor = listeners[1].accept()[0]
        except socket.timeout:
            self.end()
            raise Gone(self.report()) from None
        finally:
            for listener, path in zip(listeners, paths):
                listener.close()
                os.unlink(path)
        self.lines = self.monitor.makefile('r')
        self.monitor.settimeout(30 * SLOW)
        self.events = []
        self.line = None                        # the last change of an interrupt
        self.lines.readline()
        self.qmp('qmp_capabilities')

    # ---- QMP ----

    def message(self):
        try:
            line = self.lines.readline()
        except socket.timeout:
            line = ''
        if not line:
            raise Gone('no answer on QMP\n' + self.report())
        return json.loads(line)

    def qmp(self, command, **arguments):
        try:
            self.monitor.sendall(json.dumps(
                {'execute': command, 'arguments': arguments}).encode() + b'\n')
        except OSError:
            raise Gone(self.report()) from None
        while True:
            message = self.message()
            if 'event' in message:
                self.events.append(message['event'])
            else:
                return message

    def event(self, name):
        while name not in self.events:
            message = self.message()
            if 'event' in message:
                self.events.append(message['event'])
        self.events.remove(name)

    def reset(self):
        self.qmp('system_reset')
        self.event('RESET')

    # ---- memory and registers ----

    def command(self, text, timeout=30):
        self.qtest.settimeout(timeout * SLOW)
        answer = b''
        try:
            self.qtest.sendall(text.encode() + b'\n')
            while (not answer.endswith(b'\n') or
                   answer.split(b'\n')[-2].startswith(b'IRQ')):
                data = self.qtest.recv(1 << 20)
                if not data:
                    raise Gone('it ended\n' + self.report())
                answer += data
        except socket.timeout:
            raise Gone('no answer in %d s to: %s' % (timeout * SLOW,
                                                     text[:80])) from None
        except OSError:
            raise Gone('it ended\n' + self.report()) from None
        *changes, answer = answer.decode().strip().split('\n')
        for change in changes:
            self.line = change.split()[1]
        if not answer.startswith('OK'):
            raise Gone(answer)
        return answer[3:]

    def write(self, address, value, size='l'):
        self.command('write%s %#x %#x' % (size, address, value & 0xffffffff))

    def read(self, address, size='l'):
        return int(self.command('read%s %#x' % (size, address)), 16)

    def store(self, address, data):
        self.command('write %#x %#x 0x%s' % (address, len(data), data.hex()))

    def load(self, address, length):
        return bytes.fromhex(self.command('read %#x %#x' % (address,
                                                            length))[2:])

    def watch(self, kind, number):
        """the interrupt of the n-th device of a kind: see "line" """
        devices = [d['name'] for d in self.qmp(
            'qom-list', path='/machine/unattached')['return']
                   if d['type'] == 'child<%s>' % kind]
        devices.sort(key=lambda name: int(re.sub(r'\D', '', name)))
        self.command('irq_intercept_out /machine/unattached/%s sysbus-irq' %
                     devices[number])

    def step(self, ns):
        if self.accel == 'qtest':
            self.command('clock_step %d' % ns)
        else:
            time.sleep(min(ns / 1e9, 0.1))      # its clock runs by itself

    # ---- the process ----

    def resident(self):
        """MiB"""
        with open('/proc/%d/statm' % self.process.pid) as f:
            return int(f.read().split()[1]) * os.sysconf('SC_PAGE_SIZE') >> 20

    def seconds(self):
        """of processor time"""
        with open('/proc/%d/stat' % self.process.pid) as f:
            fields = f.read().rsplit(')', 1)[1].split()
        return ((int(fields[11]) + int(fields[12])) /
                os.sysconf('SC_CLK_TCK') / SLOW)

    def limits(self):
        """what it said about limits of the model, without a log"""
        self.errors.seek(0)
        return re.findall('limit of the model: (.*)', self.errors.read())

    def report(self):
        try:
            self.process.wait(5)
        except subprocess.TimeoutExpired:
            pass
        self.errors.seek(0)
        return 'exit code %s\n%s' % (self.process.poll(),
                                     self.errors.read()[:3000])

    def end(self):
        self.process.kill()
        self.process.wait()
        self.errors.flush()

    def logged(self):
        with open(self.log, errors='replace') as f:
            return f.read()


PATTERN = 2 << 20                       # where the images have content
PATTERN_SIZE = 6 << 20


def pattern(key):
    return b''.join(struct.pack('<II', i, key) * 64
                    for i in range(PATTERN_SIZE // 512))


def image(directory, name, key, loader=b''):
    """an eMMC; "loader": at most 504 bytes of code for 0x40300000"""
    path = os.path.join(directory, name)
    header = bytearray(1024)
    header[0x14:0x1e] = b'CHSETTINGS'
    struct.pack_into('<II', header, 512, 504, 0x40300000)
    header[520:520 + len(loader)] = loader
    with open(path, 'wb') as f:
        f.write(header)
        f.seek(PATTERN)
        f.write(pattern(key))
        f.truncate(64 << 20)
    return path


class Case(unittest.TestCase):
    def machine(self, *arguments, **options):
        directory = tempfile.mkdtemp(prefix='sync3-test-')
        self.addCleanup(shutil.rmtree, directory)
        machine = Machine(directory, *arguments, **options)
        self.addCleanup(self.finish, machine)
        return machine

    def finish(self, machine):
        machine.end()
        machine.qtest.close()
        machine.lines.close()
        machine.monitor.close()
        machine.errors.seek(0)
        text = machine.errors.read()
        machine.errors.close()
        for block in re.split(r'\n(?=\S+ runtime error:|=+$)', text):
            if (('runtime error:' in block or 'AddressSanitizer' in block) and
                    OWN_FILES.search(block)):
                self.fail(block[:3000])


# ---- DMA ----

class Sdma(Case):
    def channel(self, m, data_type, elements, frames, source, target, control,
                color=0):
        base = SDMA + 0x80
        for register, value in (
                (0x10, data_type), (0x14, elements), (0x18, frames),
                (0x1c, source), (0x20, target), (0x44, color),
                (0x00, control | 1 << 7)):
            m.write(base + register, value)

    def test_reserved_data_type(self):
        """8 bytes at a time went through a uint32_t on the stack"""
        m = self.machine()
        self.channel(m, 3, 4, 1, 0, RAM + 0x2000, 1 << 14 | 1 << 16, 0x11223344)
        m.step(1000000)
        self.assertEqual(m.load(RAM + 0x2000, 32), bytes(32))
        m.store(RAM + 0x1000, b'A' * 4096)
        self.channel(m, 3, 16, 1, RAM + 0x1000, RAM + 0x3000, 1 << 14 | 1 << 12)
        m.step(1000000)
        self.assertEqual(m.load(RAM + 0x3000, 32), bytes(32))
        self.assertEqual(m.read(SDMA + 0x80) & 1 << 7, 0, 'the channel ends')

    def test_copy(self):
        m = self.machine()
        data = os.urandom(4096)
        m.store(RAM + 0x1000, data)
        for data_type, size in ((0, 1), (1, 2), (2, 4)):
            self.channel(m, data_type, 64, 2, RAM + 0x1000, RAM + 0x4000,
                         1 << 14 | 1 << 12)
            m.step(1000000)
            self.assertEqual(m.load(RAM + 0x4000, 128 * size + 4),
                             data[:128 * size] + m.load(RAM + 0x4000 +
                                                        128 * size, 4))

    def test_long_frame(self):
        """the count has 24 bits, and other things go on meanwhile"""
        m = self.machine()
        self.channel(m, 2, 0xffffffff, 0xffffffff, 0, RAM + 0x2000, 1 << 16)
        for _ in range(20):
            m.step(300000)
            self.assertIn('return', m.qmp('query-status'))
        self.assertLess(m.seconds(), 5)
        m.reset()                       # and it can be stopped
        used = m.seconds()
        m.step(10000000)
        self.assertLess(m.seconds() - used, 0.05)

    def test_registers(self):
        """each element started 1 MiB from the card"""
        for name, target, value in (
                ('eMMC command', EMMC + 0x20c, 18 << 24 | 1 << 21 | 0x33),
                ('sDMA channel', SDMA + 0x80 + 0x60, 1 << 7),
                ('GPIO', GPIO + 0x13c, 0x55)):
            with self.subTest(name):
                m = self.machine()
                m.store(RAM + 0x1000, b''.join(
                    struct.pack('<HHI', 0x21, 0, RAM + 0x100000)
                    for _ in range(16)))
                m.write(EMMC + 0x12c, 1 << 20)
                m.write(EMMC + 0x204, 512 | 2048 << 16)
                m.write(EMMC + 0x258, RAM + 0x1000)
                before = m.read(target)
                m.write(SDMA + 0x88, 1 << 8)
                used = m.seconds()
                self.channel(m, 2, 65536, 1, 0, target, 1 << 16, value)
                m.step(1000)
                self.assertLess(m.seconds() - used, 0.2)
                self.assertEqual(m.read(target), before)
                self.assertEqual(m.read(SDMA + 0x80) & 1 << 7, 0)
                self.assertEqual(m.read(SDMA + 0x8c), 1 << 8, 'the event')
        m = self.machine()              # and no reading
        self.channel(m, 2, 1, 1, RSTST, RAM + 0x2000, 1 << 14 | 1 << 12)
        m.step(1000)
        self.assertEqual(m.read(RAM + 0x2000), 0)

    def test_dmm_registers(self):
        """The NBT EVO's tiler server uses them through the sDMA only, as Linux
        does on the DRA7 for TI's erratum i878: the interconnect lets it"""
        m = self.machine()
        m.store(RAM + 0x2000, b''.join(struct.pack('<I', RAM + 0x10000 * i)
                                       for i in range(1, 5)))
        for i, data in enumerate((b'one', b'two', b'three', b'four'), 1):
            m.store(RAM + 0x10000 * i, data)
        # page list, area (four slots of the page view), start
        for register, value in ((0x50c, RAM + 0x2000), (0x504, 0x80038000),
                                (0x508, 1)):
            m.write(RAM + 0x1000, value)
            self.channel(m, 2, 1, 1, RAM + 0x1000, DMM + register,
                         1 << 14 | 1 << 12)
            m.step(1000)
        self.assertEqual(m.read(DMM + 0x480) & 3, 3)
        self.assertEqual(m.load(PAGE_VIEW + 0x2000, 5), b'three')
        self.channel(m, 2, 1, 1, DMM + 0x504, RAM + 0x3000, 1 << 14 | 1 << 12)
        m.step(1000)
        self.assertEqual(m.read(RAM + 0x3000), 0x80038000)
        for beyond in DMM + 0x800, DMM - 4:
            m.write(SDMA + 0x8c, 0xffffffff)
            m.write(SDMA + 0x88, 1 << 8)
            self.channel(m, 2, 1, 1, RAM, beyond, 1 << 14 | 1 << 12)
            m.step(1000)
            self.assertEqual(m.read(SDMA + 0x8c), 1 << 8)

    def test_dmm_refill(self):
        """Each element starts a refill that is an endless chain itself"""
        m = self.machine()
        m.store(RAM + 0x1000, struct.pack('<4I', RAM + 0x1000, 0xffff0000, 1,
                                          RAM + 0x100000))
        # the page list is also the table: a refill reads through the view
        m.write(DMM + 0x500, RAM + 0x1000)
        m.write(DMM + 0x504, 0xffff0000)
        m.write(DMM + 0x50c, PAGE_VIEW)
        self.channel(m, 2, 0xffffff, 0xffff, 0, DMM + 0x508, 1 << 16, 1)
        for _ in range(20):
            used = m.seconds()
            m.step(300000)
            self.assertIn('return', m.qmp('query-status'))
            self.assertLess(m.seconds() - used, 0.2)
        self.assertEqual(m.read(SDMA + 0x80) & 1 << 7, 1 << 7)
        self.assertRegex(' '.join(m.limits()), 'refill')
        m.reset()
        used = m.seconds()
        m.step(10000000)
        self.assertLess(m.seconds() - used, 0.05)

    def test_turns(self):
        """32 MiB on channel 0 kept the others waiting until their end"""
        m = self.machine()
        self.channel(m, 2, 1 << 20, 8, RAM, RAM + 0x10000000,
                     1 << 14 | 1 << 12)
        base = SDMA + 0x80 + 0x60
        for register, value in ((0x10, 2), (0x14, 16), (0x18, 1),
                                (0x20, RAM + 0x20000000), (0x44, 0x55),
                                (0x00, 1 << 14 | 1 << 16 | 1 << 7)):
            m.write(base + register, value)
        # a run ends after 65536 elements, or sooner on a busy host: 128 runs
        # at the least for channel 0, and a few for channel 1
        for _ in range(100):
            m.step(250000)
            if m.read(RAM + 0x2000003c) == 0x55:
                break
        self.assertEqual(m.read(RAM + 0x2000003c), 0x55)
        self.assertEqual(m.read(SDMA + 0x80) >> 7 & 1, 1, 'still busy')
        m.store(RAM + 0x1fffffc, b'last')
        for _ in range(100):            # how long depends on the host's speed
            m.step(100000000)
            if not m.read(SDMA + 0x80) >> 7 & 1:
                break
        self.assertEqual(m.read(SDMA + 0x80) >> 7 & 1, 0)
        self.assertEqual(m.load(RAM + 0x11fffffc, 4), b'last')


class Adma(Case):
    def start(self, m, base, index, argument, flags, response=2):
        m.write(base + 0x230, 0xffffffff)
        m.write(base + 0x208, argument)
        m.write(base + 0x20c, index << 24 | response << 16 | flags)

    def card(self, m):
        m.write(EMMC + 0x234, 0xffffffff)
        m.write(EMMC + 0x12c, 1 << 20)
        self.start(m, EMMC, 0, 0, 0, 0)
        for _ in range(100):
            self.start(m, EMMC, 1, 0x40ff8080, 0)
            if m.read(EMMC + 0x210) >> 31:
                break
            m.step(10000000)
        self.start(m, EMMC, 2, 0, 0, 1)
        self.start(m, EMMC, 3, 1 << 16, 0)
        self.start(m, EMMC, 7, 1 << 16, 0)

    # read many blocks, count, automatic stop, with DMA
    READ = 1 << 21 | 1 << 5 | 1 << 4 | 1 << 2 | 1 << 1 | 1

    def table(self, m, length):
        """65536 bytes for each entry, to RAM + 16 MiB"""
        m.store(RAM + 0x1000, b''.join(
            struct.pack('<HHI', 0x21 | (2 if at + 65536 >= length else 0), 0,
                        RAM + 0x1000000 + at)
            for at in range(0, length, 65536)))
        m.write(EMMC + 0x204, 512 | length // 512 << 16)
        m.write(EMMC + 0x258, RAM + 0x1000)

    def fetch(self, m, address, blocks):
        chunk = 32768
        table = b''.join(
            struct.pack('<HHI', 0x21 | (2 if at + chunk >= blocks * 512 else 0),
                        min(chunk, blocks * 512 - at), RAM + 0x1000000 + at)
            for at in range(0, blocks * 512, chunk))
        m.store(RAM + 0x1000, table)
        m.write(EMMC + 0x204, 512 | blocks << 16)
        m.write(EMMC + 0x258, RAM + 0x1000)
        # a card of up to 2 GiB is addressed by bytes
        self.start(m, EMMC, 18, address, self.READ)
        for _ in range(100):
            if m.read(EMMC + 0x230) & 2:
                break
            m.step(100000)
        self.assertEqual(m.read(EMMC + 0x230) & 0xffff0002, 2)
        return m.load(RAM + 0x1000000, blocks * 512)

    def test_read(self):
        """a transfer that is longer than one step of the emulator"""
        m = self.machine()
        self.card(m)
        self.assertEqual(self.fetch(m, PATTERN + 1024, 8000),
                         pattern(1)[1024:1024 + 8000 * 512])

    def test_slave_dma(self):
        """the other way: the sDMA takes the data from the data register"""
        m = self.machine()
        self.card(m)
        m.write(EMMC + 0x12c, 0)
        m.write(EMMC + 0x204, 512 | 64 << 16)
        for register, value in ((0x10, 2), (0x14, 128), (0x18, 64),
                                (0x1c, EMMC + 0x220), (0x20, RAM + 0x1000000),
                                (0x00, 48 & 31 | 48 >> 5 << 19 | 1 << 5 |
                                 1 << 14 | 1 << 7)):
            m.write(SDMA + 0x80 + register, value)
        self.start(m, EMMC, 18, PATTERN, self.READ)
        m.step(10000000)
        self.assertEqual(m.load(RAM + 0x1000000, 64 * 512),
                         pattern(1)[:64 * 512])

    def test_card_that_sends_nothing(self):
        m = self.machine()
        m.write(EMMC + 0x234, 0xffffffff)
        m.write(EMMC + 0x12c, 1 << 20)
        self.table(m, 1 << 20)
        used = m.seconds()
        for _ in range(20):             # an idle card, and no answer expected
            m.write(EMMC + 0x258, RAM + 0x1000)
            self.start(m, EMMC, 18, 0, self.READ, 0)
            self.assertEqual(m.read(EMMC + 0x230) & 0x100002, 0x100000)
        self.assertLess(m.seconds() - used, 0.5)
        self.card(m)
        m.command('memset 0x81000000 0x10000 0xee')
        self.table(m, 1 << 20)
        self.start(m, EMMC, 17, PATTERN, self.READ)     # sends one block only
        self.assertEqual(m.read(EMMC + 0x230) & 0x100002, 0x100000)
        self.assertEqual(m.load(RAM + 0x1000000, 1024),
                         pattern(1)[:512] + b'\xee' * 512)
        self.assertEqual(self.fetch(m, PATTERN, 8), pattern(1)[:4096])

    def test_stop(self):
        """CMD12 ends a transfer of which a part is still to come"""
        m = self.machine()
        self.card(m)
        m.command('memset 0x81000000 0x1000000 0xee')
        self.table(m, 16 << 20)
        self.start(m, EMMC, 18, 0, self.READ)
        self.assertEqual(m.read(EMMC + 0x224) & 4, 4)   # data line active
        self.start(m, EMMC, 12, 0, 0, 3)
        self.assertEqual(m.read(EMMC + 0x224) & 4, 0)
        m.step(50000000)
        self.assertEqual(m.load(RAM + 0x1ff0000, 65536), b'\xee' * 65536)
        self.assertEqual(self.fetch(m, PATTERN, 8), pattern(1)[:4096])

    def test_registers(self):
        """neither descriptors nor data come from registers or go there"""
        m = self.machine()
        self.card(m)
        self.table(m, 65536)
        m.store(RAM + 0x1000, struct.pack('<HHI', 0x23, 512, EMMC + 0x200))
        self.start(m, EMMC, 18, PATTERN, self.READ)
        self.assertEqual(m.read(EMMC + 0x230) & 0x2000002, 0x2000000)
        self.assertEqual(m.read(EMMC + 0x204), 512 | 128 << 16)
        self.card(m)
        m.write(EMMC + 0x258, EMMC + 0x200)
        self.start(m, EMMC, 18, PATTERN, self.READ)
        self.assertEqual(m.read(EMMC + 0x230) & 0x2000002, 0x2000000)

    def test_sleep(self):
        """the driver lets an idle card sleep; it did not wake up"""
        m = self.machine()
        self.card(m)
        self.start(m, EMMC, 7, 0, 0, 0)         # not selected
        for argument in 1 << 16 | 1 << 15, 1 << 16:
            self.start(m, EMMC, 5, argument, 0, 3)
            self.assertEqual(m.read(EMMC + 0x230) & 0x10001, 1, 'an answer')
        self.start(m, EMMC, 7, 1 << 16, 0)
        self.assertEqual(m.read(EMMC + 0x230) & 0x10001, 1)
        self.start(m, EMMC, 13, 1 << 16, 0)
        self.assertEqual(m.read(EMMC + 0x210) >> 9 & 15, 4, 'ready')

    def test_medium_change(self):
        """what was read ahead belongs to the medium before"""
        m = self.machine()
        self.card(m)
        self.assertEqual(self.fetch(m, PATTERN, 1), pattern(1)[:512])
        answer = m.qmp('blockdev-change-medium', device='sd0', format='raw',
                       filename=image(m.directory, 'other.img', 2))
        self.assertIn('return', answer)
        self.card(m)
        self.assertEqual(self.fetch(m, PATTERN + 512, 1),
                         pattern(2)[512:1024])

    def test_link_to_itself(self):
        m = self.machine()
        m.write(EMMC + 0x234, 0xffffffff)
        m.store(RAM + 0x1000, struct.pack('<HHI', 0x31, 0, RAM + 0x1000))
        m.write(EMMC + 0x12c, 1 << 20)
        m.write(EMMC + 0x204, 512 | 1 << 16)
        m.write(EMMC + 0x258, RAM + 0x1000)
        m.write(EMMC + 0x20c, 1 << 21 | 1 << 5 | 1 << 4 | 1 << 1 | 1)
        for _ in range(5):
            m.step(1000000)
            self.assertIn('return', m.qmp('query-status'))
        m.write(EMMC + 0x22c, 1 << 26)          # reset of the data line
        used = m.seconds()
        m.step(1000000000)
        self.assertLess(m.seconds() - used, 0.5)


class Counted(Case):
    def test_turns_of_the_cpus(self):
        """one stood still for 10000 instructions while the other went on"""
        # The first CPU starts the second and counts at RAM + 0x10. The second
        # notes at RAM + 0x14 how many of its rounds (9 instructions) the
        # longest standstill of that count took.
        m = self.machine('-icount', 'shift=1', accel='tcg',
                         loader=bytes.fromhex(
            '0251a0e320108fe250209fe5041082e52000a0e3000082e54ff07ff504f020e3'
            '013083e2103085e5fcffffea0251a0e30060a0e30070a0e30080a0e3100095e5'
            '060050e10060a0110070a013017087e2080057e10780a0c1148085c5f6ffffea'
            '00182848'))
        for _ in range(int(300 * SLOW)):
            time.sleep(0.1)
            if m.read(RAM + 0x10) > 1000000:
                break
        self.assertGreater(m.read(RAM + 0x10), 1000000)
        rounds = m.read(RAM + 0x14)
        self.assertGreater(rounds, 0, 'the second CPU')
        self.assertLessEqual(rounds, 2000 // 9 + 2)

    def test_copies(self):
        """with a counted clock, a copy takes the same time each time"""
        m = self.machine('-S', '-icount', 'shift=0', accel='tcg',
                         loader=struct.pack(
            '<18I', 0xe59f0030, 0xe59f1030, 0xe59f5030, 0xe59f4030,
            0xe5804000, 0xe3a02000,             # copy: start the channel
            0xe2822001, 0xe5903000,             # count until it is ready
            0xe3130080, 0x1afffffb,
            0xe4812004, 0xe1510005, 0x1afffff6, # store the number, again
            0xeafffffe, SDMA + 0x80, RAM + 0x3000, RAM + 0x3018, 0x5080))
        for register, value in ((0x10, 2), (0x14, 1 << 17), (0x18, 1),
                                (0x1c, RAM + 0x1000000),
                                (0x20, RAM + 0x2000000)):
            m.write(SDMA + 0x80 + register, value)
        m.qmp('cont')
        for _ in range(int(3000 * SLOW)):
            time.sleep(0.01)
            if m.read(RAM + 0x3014):
                break
        counts = struct.unpack('<6I', m.load(RAM + 0x3000, 24))
        self.assertGreater(min(counts), 0)
        # the first ones translate the program
        self.assertLess(max(counts[2:]) - min(counts[2:]), 20, counts)


class Masters(Adma, Sdma):
    """A read of the GIC by another than a CPU ended the emulator: it asks which
    CPU it is. Only with a CPU that runs, not with qtest"""
    GIC = 0x48212000

    def run_all(self, *names):
        for name in names:
            with self.subTest(name):
                m = self.machine(accel='tcg')
                getattr(self, name)(m)
                m.step(100000000)
                self.assertEqual(m.qmp('query-status')['return']['status'],
                                 'running')

    def sdma_read(self, m):
        self.channel(m, 2, 4, 1, self.GIC, RAM + 0x2000, 1 << 14 | 1 << 12)

    def sdma_write(self, m):
        self.channel(m, 2, 4, 1, 0, self.GIC, 1 << 14 | 1 << 16)

    def adma_table(self, m):
        self.card(m)
        self.table(m, 65536)
        m.write(EMMC + 0x258, self.GIC)
        self.start(m, EMMC, 18, PATTERN, self.READ)

    def adma_data(self, m):
        self.card(m)
        self.table(m, 65536)
        m.store(RAM + 0x1000, struct.pack('<HHI', 0x23, 512, self.GIC))
        self.start(m, EMMC, 18, PATTERN, self.READ)

    def picture(self, m):
        for offset, value in ((0x7c, 479 << 16 | 799), (0x80, self.GIC),
                              (0x8c, 63 << 16 | 63), (0xa0, 8 << 1 | 1),
                              (0xac, 1), (0xb0, 1), (0x40, 1), (0x40, 0x21)):
            m.write(DISPC + offset, value)
        m.step(100000000)
        m.qmp('screendump', filename=os.path.join(m.directory, 'screen.ppm'))

    def dmm_table(self, m):
        m.write(DMM + 0x500, self.GIC)
        self.assertIn('return', m.qmp('query-status'))
        m.write(DMM + 0x504, 0xffff0000)
        m.write(DMM + 0x50c, self.GIC)
        m.write(DMM + 0x508, 1)

    def dmm_view(self, m):
        m.write(RAM + 0x1000, self.GIC)
        m.write(DMM + 0x504, RAM + 0x8000)
        m.write(DMM + 0x50c, RAM + 0x1000)
        m.write(DMM + 0x508, 1)
        self.channel(m, 2, 4, 1, PAGE_VIEW, RAM + 0x2000, 1 << 14 | 1 << 12)

    def usb(self, m):
        operational, interrupter = 0x4a030040, 0x4a0304a0
        for register, value in (
                (operational + 0x30, self.GIC), (operational + 0x38, 1),
                (operational + 0x18, self.GIC | 1), (interrupter + 8, 1),
                (interrupter + 0x18, self.GIC), (interrupter + 0x10, self.GIC),
                (operational, 1), (0x4a030500, 0)):
            m.write(register, value)

    def test_gic(self):
        self.run_all('sdma_read', 'sdma_write', 'adma_table', 'adma_data',
                     'picture', 'dmm_table', 'dmm_view', 'usb')

    # those of the classes above are not wanted twice
    locals().update({name: None for base in (Adma, Sdma)
                     for name in vars(base) if name.startswith('test_')})


class Dmm(Case):
    def test_page_view_to_itself(self):
        m = self.machine()
        m.write(RAM + 0x1000, PAGE_VIEW)
        m.write(DMM + 0x504, RAM + 0x8000)
        m.write(DMM + 0x50c, RAM + 0x1000)
        m.write(DMM + 0x508, 1)
        m.read(PAGE_VIEW)
        self.assertIn('return', m.qmp('query-status'))

    def test_endless_refill(self):
        m = self.machine()
        m.store(RAM + 0x1000, struct.pack('<4I', RAM + 0x1000, 0xffff0000, 0,
                                          RAM + 0x100000))
        m.write(DMM + 0x500, RAM + 0x1000)
        m.write(DMM + 0x504, 0xffff0000)
        m.write(DMM + 0x50c, RAM + 0x100000)
        used = m.seconds()
        m.write(DMM + 0x508, 1)
        self.assertLess(m.seconds() - used, 0.2)
        self.assertRegex(' '.join(m.limits()), 'refill')


    def test_refill_under_a_cpu(self):
        """a CPU must see the new pages, not those that it has in its TLB"""
        m = self.machine('-S', accel='tcg', loader=struct.pack(
            '<7I', 0xe59f000c, 0xe59f100c,      # r0, r1 = the two addresses
            0xe5902000, 0xe5812000, 0xeafffffc, # copy a word from r0 to r1
            PAGE_VIEW, RAM + 0x3000))

        def fill(page):
            m.write(RAM + 0x1000, page)
            m.write(DMM + 0x504, 0x80008000)    # the view's first page
            m.write(DMM + 0x50c, RAM + 0x1000)
            m.write(DMM + 0x508, 1)
        for i in 1, 2, 3:
            m.write(RAM + 0x100000 * i, i * 0x11111111)
        fill(RAM + 0x100000)
        m.qmp('cont')
        for i in 1, 2, 3, 1:
            fill(RAM + 0x100000 * i)
            for _ in range(200):
                time.sleep(0.01)
                if m.read(RAM + 0x3000) == i * 0x11111111:
                    break
            self.assertEqual(m.read(RAM + 0x3000), i * 0x11111111)

    def test_refused_page_under_a_cpu(self):
        """a CPU found it in the table, between its store and its check"""
        m = self.machine('-S', accel='tcg', loader=struct.pack(
            '<21I', 0xea000003, 0, 0, 0,        # b start
            0xe25ef004,                         # data abort: subs pc, lr, #4
            0xe59f002c, 0xee0c0f10,             # start: these are the vectors
            0xe59f0028, 0xe59f1028, 0xe3a03000,
            0xe3a02000, 0xe5902000, 0xe3520000, # loop: a word of the view
            0x12833001, 0xe5813000,             # r3: how often there was one
            0xe2844001, 0xe5814004, 0xeafffff7, # r4: how often it looked
            0x40300000, PAGE_VIEW + 0xff000, RAM + 0x3000))
        m.store(RAM + 0x1000, struct.pack('<I', 0x40300000) * 256)
        descriptor = 0x80ff8000, 1, RAM + 0x1000        # the view's first row
        m.store(RAM + 0x2000, struct.pack('<4I', RAM + 0x2000, *descriptor))
        for i, value in enumerate((RAM + 0x2000, *descriptor[:1])):
            m.write(DMM + 0x500 + 4 * i, value)
        m.write(DMM + 0x50c, RAM + 0x1000)
        m.qmp('cont')
        for _ in range(200):
            m.write(DMM + 0x508, 1)
        self.assertGreater(m.read(RAM + 0x3004), 100)
        self.assertEqual(m.read(RAM + 0x3000), 0)


# ---- memory and disk ----

class Limits(Case):
    def test_register_file(self):
        m = self.machine()
        before = m.resident()
        m.command('memset 0x50000000 0x2000000 0x5a', 120)
        self.assertLess(m.resident() - before, 64)
        self.assertRegex(' '.join(m.limits()), 'register')

    def port(self, m, bits, period=255):
        m.write(MCBSP3 + 0x10, 0)
        m.write(MCBSP3 + 0x24, 1 << 8 | bits << 5)
        m.write(MCBSP3 + 0x48, 1 << 11)
        m.write(MCBSP3 + 0x2c, 0)
        m.write(MCBSP3 + 0x28, period)
        m.write(MCBSP3 + 0x10, 1 | 1 << 6 | 1 << 7)

    def test_sound_files(self):
        directory = tempfile.mkdtemp(prefix='sync3-test-')
        self.addCleanup(shutil.rmtree, directory)
        old = os.path.join(directory, 'a-mcbsp3-0.wav')
        with open(old, 'w') as f:
            f.write('a capture from before')
        m = self.machine(options=',audio-capture=' + directory + '/a')
        for i in range(150):
            self.port(m, 2 if i % 2 else 5)
            m.step(1000000)
        with open(old, errors='replace') as f:
            self.assertEqual(f.read(), 'a capture from before')
        self.assertLessEqual(len(glob.glob(directory + '/*')), 101)
        self.assertGreater(len(glob.glob(directory + '/*')), 50)

    def test_short_periods(self):
        m = self.machine()
        self.port(m, 2, 0)              # frames at 12.288 MHz
        used = m.seconds()
        m.step(2000000000)
        self.assertLess(m.seconds() - used, 0.5, 'McBSP')
        m.write(MCBSP3 + 0x10, 0)
        m.write(TIMER + 0x40, 0xffffffff)
        m.write(TIMER + 0x3c, 0xffffffff)
        m.write(TIMER + 0x38, 3)
        used = m.seconds()
        m.step(1000000000)
        self.assertLess(m.seconds() - used, 0.5, 'timer')
        self.assertRegex(' '.join(m.limits()), 'sound link.*timer')

    def test_big_pictures(self):
        """four of 2048 x 2048, 64 bytes from pixel to pixel: seconds in the
        main loop, again and again"""
        size = 2047 << 16 | 2047
        for name, base in (('nothing', 0x10000000), ('registers', 0x48000000),
                           ('tiles', 0x60000000), ('pages', PAGE_VIEW)):
            with self.subTest(name):
                m = self.machine()
                m.write(DISPC + 0x7c, size)
                for pipe in ((0x80, 0x8c, 0x8c, 0xb0, 0xac, 0xa0),
                             (0xbc, 0xc8, 0xe4, 0xdc, 0xd8, 0xcc),
                             (0x14c, 0x158, 0x174, 0x16c, 0x168, 0x15c),
                             (0x308, 0x3a8, 0x394, 0x398, 0x3a4, 0x370)):
                    for register, value in zip(pipe, (base, size, size, 61, 1,
                                                      8 << 1 | 1)):
                        m.write(DISPC + register, value)
                m.write(DISPC + 0x40, 1)
                path = os.path.join(m.directory, 'screen.ppm')
                used = m.seconds()
                self.assertIn('return', m.qmp('screendump', filename=path))
                self.assertLess(m.seconds() - used, 1.5)

    def test_soft_reset_after_a_big_picture(self):
        """is no way round the pause"""
        m = self.machine()
        path = os.path.join(m.directory, 'screen.ppm')
        size = 2047 << 16 | 2047

        def picture(pixels):
            m.write(DISPC + 0x7c, pixels)
            for pipe in ((0x80, 0x8c, 0xb0, 0xac, 0xa0),
                         (0xbc, 0xe4, 0xdc, 0xd8, 0xcc),
                         (0x14c, 0x174, 0x16c, 0x168, 0x15c),
                         (0x308, 0x394, 0x398, 0x3a4, 0x370)):
                for register, value in zip(pipe, (0x60000000, size, 61, 1,
                                                  8 << 1 | 1)):
                    m.write(DISPC + register, value)
            m.write(DISPC + 0x40, 1)
            self.assertIn('return', m.qmp('screendump', filename=path))
            with open(path, 'rb') as f:
                return f.read(12).split()[1:3]
        self.assertEqual(picture(size), [b'2048', b'2048'])
        if 'a picture took' not in ' '.join(m.limits()):
            self.skipTest('this host is too fast')
        # the small one has to wait
        m.write(DISPC + 0x10, 2)
        self.assertEqual(picture(479 << 16 | 799), [b'2048', b'2048'])
        m.reset()
        self.assertEqual(picture(479 << 16 | 799), [b'800', b'480'])

    def test_picture_of_tiles(self):
        """the largest that there is, and nothing is said about it"""
        m = self.machine()
        slot = RAM + 0x100000
        m.write(slot, 0x44332211)
        m.write(RAM + 0x1000, slot)
        m.write(DMM + 0x504, 0)                 # the first slot
        m.write(DMM + 0x50c, RAM + 0x1000)
        m.write(DMM + 0x508, 1)
        size = 2047 << 16 | 2047
        for register, value in ((0x7c, size), (0x8c, size), (0xb0, 1),
                                (0xac, 1), (0x80, 0x70000000),
                                (0xa0, 8 << 1 | 1), (0x40, 1)):
            m.write(DISPC + register, value)
        path = os.path.join(m.directory, 'screen.ppm')
        self.assertIn('return', m.qmp('screendump', filename=path))
        with open(path, 'rb') as f:
            self.assertEqual(f.read(20), b'P6\n2048 2048\n255\n\x33\x22\x11')
        self.assertNotIn('tiles', ' '.join(m.limits()))

    def test_unread_uart(self):
        """the Bluetooth controller goes on when nobody reads its answers"""
        m = self.machine()
        for _ in range(3000):
            for byte in b'\x01\x03\x0c\x00':
                m.write(UART5, byte, 'b')
        self.assertEqual(len(m.limits()), 1)
        self.assertRegex(m.limits()[0], 'Bluetooth')

    def test_reader_that_stops(self):
        """a pipe that nobody read stopped the emulator with its main lock"""
        directory = tempfile.mkdtemp(prefix='sync3-test-')
        self.addCleanup(shutil.rmtree, directory)
        path = os.path.join(directory, 'pipe')
        os.mkfifo(path)
        pipe = os.open(path, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, pipe)
        fcntl.fcntl(pipe, fcntl.F_SETPIPE_SZ, 4096)
        m = self.machine('-serial', 'file:' + path)
        sent = bytes(i * 7 & 0xff for i in range(6000))
        for byte in sent:
            m.write(UART3, byte, 'b')
        got = b''
        for _ in range(100):
            try:
                got += os.read(pipe, 65536)
            except BlockingIOError:
                time.sleep(0.02)
            if len(got) >= len(sent):
                break
        self.assertEqual(got, sent)
        self.assertEqual(m.limits(), [])

    def test_nothing_said(self):
        """about limits, when none was met"""
        m = self.machine()
        self.port(m, 2)
        m.write(TIMER + 0x40, 0xffff0000)
        m.write(TIMER + 0x3c, 0xffff0000)
        m.write(TIMER + 0x38, 3)
        for _ in range(100):
            m.step(10000000)
            m.write(TIMER + 0x28, 2)
        self.assertEqual(m.limits(), [])


    def test_no_place_for_sound(self):
        """said once, not at each start of the port"""
        m = self.machine(options=',audio-capture=/nonexistent/x')
        for i in range(20):
            self.port(m, 2 if i % 2 else 5)
            m.step(1000000)
        m.errors.seek(0)
        self.assertEqual(m.errors.read().count('cannot create'), 1)


class Timer(Case):
    LOAD = 0xffffffff - 19199           # 1 ms

    def start(self, m, control, enable=2, load=LOAD):
        m.write(TIMER + 0x40, load)
        m.write(TIMER + 0x3c, load)
        m.write(TIMER + 0x2c, enable)
        m.write(TIMER + 0x38, control)

    def interrupts(self, m):
        """How many the guest acknowledges until there is none"""
        count = 0
        while m.read(TIMER + 0x24) & 2 and count < 100:
            m.write(TIMER + 0x28, 2)
            count += 1
        return count

    def test_late_guest(self):
        """gets each interrupt of a clock, or its time would go wrong"""
        m = self.machine()
        self.start(m, 3)
        for _ in range(10):
            m.step(1000000)
        self.assertEqual(self.interrupts(m), 10)
        self.assertEqual(self.interrupts(m), 0)

    def test_what_ends_the_waiting(self):
        """the chip has one bit; a later single shot got thousands"""
        for name, offset, value in (('stop', 0x38, 0), ('single', 0x38, 1),
                                    ('counter', 0x3c, 0), ('trigger', 0x44, 0),
                                    ('disabled', 0x30, 2)):
            with self.subTest(name):
                m = self.machine()
                self.start(m, 3)
                for _ in range(10):
                    m.step(1000000)
                m.write(TIMER + offset, value)
                self.assertEqual(self.interrupts(m), 1)

    def test_nobody_wants_them(self):
        m = self.machine()
        self.start(m, 3, 0)
        for _ in range(6000):
            m.step(1000000)
        self.assertEqual(self.interrupts(m), 1)
        self.assertEqual(m.limits(), [])

    def test_counter(self):
        """goes from its end to the load value, not to 0"""
        m = self.machine()
        load = 0xffffffff - 499         # 26 us: less than between two callbacks
        self.start(m, 3, 0, load)
        for _ in range(100):
            m.step(7000)
            self.assertGreaterEqual(m.read(TIMER + 0x3c), load)


    def test_single_shot(self):
        """ends once; the guest that looked at the end got a second one"""
        m = self.machine()
        self.start(m, 1)
        m.step(1000000)
        self.assertEqual(self.interrupts(m), 1)
        m.step(1000000)
        self.assertEqual(m.read(TIMER + 0x24), 0)


# ---- resets ----

class Reset(Case):
    def address(self, m, slave, control=0x8601):
        """Begin to read one byte; returns the status, 2: nobody answers"""
        m.write(I2C1 + 0xa4, 0x8000)
        m.write(I2C1 + 0x28, 0xffff)
        m.write(I2C1 + 0xac, slave)
        m.write(I2C1 + 0x98, 1)
        m.write(I2C1 + 0xa4, control)
        return m.read(I2C1 + 0x24)

    def test_i2c_transfer(self):
        m = self.machine()
        self.assertEqual(self.address(m, 0x7a) & 2, 2)
        self.assertEqual(self.address(m, 0x48) & 2, 0)      # and no stop
        m.reset()
        self.assertEqual(self.address(m, 0x7a) & 2, 2)

    def test_soft_resets(self):
        m = self.machine()
        for name, register, value, reset, bit in (
                ('timer', TIMER + 0x38, 1, TIMER + 0x10, 1),
                ('UART', UART3 + 0x0c, 3, UART3 + 0x54, 2),
                ('I2C', I2C1 + 0xac, 0x55, I2C1 + 0x10, 2),
                ('GPIO', GPIO + 0x13c, 0x55, GPIO + 0x10, 2),
                ('DISPC', DISPC + 0x7c, 0x10001, DISPC + 0x10, 2),
                ('McBSP', MCBSP3 + 0x48, 0x800, MCBSP3 + 0x8c, 2)):
            with self.subTest(name):
                self.assertNotEqual(m.read(register), value)
                m.write(register, value)
                self.assertEqual(m.read(register), value)
                m.write(reset, bit)
                self.assertNotEqual(m.read(register), value)
                self.assertEqual(m.read(reset) & bit, 0)

    def test_interrupt_line(self):
        """a timer's interrupt ends with its reset"""
        for how in 'soft', 'system':
            with self.subTest(how):
                m = self.machine()
                m.watch('omap5-timer', 1)
                m.write(TIMER + 0x3c, 0xffffff00)
                m.write(TIMER + 0x2c, 2)
                m.write(TIMER + 0x38, 1)
                m.step(1000000000)
                self.assertEqual(m.read(TIMER + 0x28) & 2, 2)
                self.assertEqual(m.line, 'raise')
                if how == 'soft':
                    m.write(TIMER + 0x10, 1)
                else:
                    m.reset()
                self.assertEqual(m.read(TIMER + 0x28), 0)
                self.assertEqual(m.line, 'lower')

    def test_dma_request(self):
        """nothing may run on the request of a port that was reset"""
        m = self.machine()
        m.store(RAM + 0x1000, b'\x11' * 4096)
        m.write(MCBSP3 + 0x48, 1 << 11)
        m.write(MCBSP3 + 0x2c, 0)
        m.write(MCBSP3 + 0x28, 255)
        m.write(MCBSP3 + 0x10, 1 | 1 << 6 | 1 << 7)
        m.write(MCBSP3 + 0x8c, 2)
        for register, value in ((0x10, 2), (0x14, 8), (0x18, 1),
                                (0x1c, RAM + 0x1000), (0x20, MCBSP3 + 8),
                                (0x00, 19 | 1 << 12 | 1 << 7)):
            m.write(SDMA + 0x80 + register, value)
        m.step(1000000)
        self.assertEqual(m.read(MCBSP3 + 0xb4), 128, 'free places')

    def test_cause(self):
        m = self.machine()
        self.assertEqual(m.read(RSTST), 1)
        m.write(RSTST, 1)               # ones clear
        self.assertEqual(m.read(RSTST), 0)
        m.write(RSTCTRL, 1)
        m.event('RESET')
        self.assertEqual(m.read(RSTST), 2)
        m.reset()
        self.assertEqual(m.read(RSTST), 1)

    def test_damaged_loader(self):
        """an update that goes wrong must not end the emulator"""
        m = self.machine(accel='tcg')
        m.qmp('human-monitor-command',
              **{'command-line': 'qemu-io sd0 "write -P 0 0 1M"'})
        m.reset()
        time.sleep(0.2)
        state = m.qmp('human-monitor-command',
                      **{'command-line': 'info registers'})['return']
        self.assertRegex(state, 'R15=40030')
        m.errors.seek(0)
        self.assertIn('no first loader', m.errors.read())

    def test_snapshot_is_refused(self):
        m = self.machine()
        answer = m.qmp('human-monitor-command',
                       **{'command-line': 'savevm x'})
        self.assertIn('Error', answer['return'])


# ---- registers ----

class Registers(Case):
    def test_parts(self):
        """a write of a byte or of 16 bits leaves the others alone"""
        m = self.machine()
        for name, register in (('timer', TIMER + 0x40), ('GPIO', GPIO + 0x13c),
                               ('I2C', I2C1 + 0x94), ('McBSP', MCBSP3 + 0x90)):
            with self.subTest(name):
                m.write(register, 0x1122)
                m.write(register, 0x33, 'b')
                self.assertEqual(m.read(register), 0x1133)
                m.write(register + 1, 0x24, 'b')
                self.assertEqual(m.read(register), 0x2433)
                self.assertEqual(m.read(register + 1, 'b'), 0x24)
                m.write(register, 0x1526, 'w')
                self.assertEqual(m.read(register), 0x1526)

    def test_missing_display_functions(self):
        """are told; NV12 needs a 1 in the rotation field (erratum i631)"""
        m = self.machine(log=True)
        m.write(DISPC + 0xcc, 1 << 12)
        self.assertNotIn('not modelled', m.logged())
        for offset, value, what in ((0xcc, 1 << 12 | 8 << 1, 'rotated'),
                                    (0x15c, 2 << 12, 'rotated'),
                                    (0x44, 1 << 10, 'key'),
                                    (0x570, 1, 'writeback')):
            m.write(DISPC + offset, value)
            m.write(DISPC + offset, value)
            self.assertEqual(len(re.findall('0x%03x .* %s.*not modelled' % (
                offset, what), m.logged())), 1)

    def test_mirrored_picture(self):
        """PIXEL_INC is a signed number of 16 bits"""
        m = self.machine()
        width, height = 32, 16
        pixels = [[(x * 8 << 16 | y * 16 << 8 | 0x7f) for x in range(width)]
                  for y in range(height)]
        m.store(RAM + 0x10000, b''.join(struct.pack('<%dI' % width, *line)
                                        for line in pixels))
        size = height - 1 << 16 | width - 1
        for register, value in (
                (0x7c, size), (0x8c, size), (0x88, 0),
                (0x80, RAM + 0x10000 + 4 * (width - 1)),
                (0xb0, 1 - 2 * 4 & 0xffff), (0xac, 1 + 2 * 4 * width),
                (0xa0, 8 << 1 | 1), (0x40, 1)):
            m.write(DISPC + register, value)
        m.step(50000000)
        path = os.path.join(m.directory, 'screen.ppm')
        self.assertIn('return', m.qmp('screendump', filename=path))
        with open(path, 'rb') as f:
            data = f.read()
        self.assertTrue(data.startswith(b'P6\n32 16\n255\n'))
        self.assertEqual(data[-3 * width * height:],
                         b''.join(struct.pack('>I', p)[1:]
                                  for line in pixels for p in line[::-1]))


# ---- the vehicle microcontroller on UART1 ----

class Vmcu(Case):
    @staticmethod
    def encode(message):
        data = bytes(message) + struct.pack('<H', sum(message) & 0xffff) + b'\0'
        wire, block = bytearray(1), bytearray()
        for byte in data:
            if not byte:
                wire += bytes([len(block) + 1]) + block
                block.clear()
                continue
            block.append(byte)
            if len(block) == 0xcf:
                wire += b'\xd0' + block
                block.clear()
        return bytes(wire) + b'\0'

    @staticmethod
    def decode(wire):
        """The messages, without their check sums"""
        messages = []
        for frame in wire.split(b'\0'):
            data, at = bytearray(), 0
            while at < len(frame):
                code = frame[at]
                data += frame[at + 1:at + code]
                if code == 0xd0:
                    at += 0xd0
                    continue
                data.append(0)
                at += code
            if data:
                messages.append(bytes(data[:-3]))
        return messages

    def send(self, m, *message):
        for byte in self.encode(message):
            m.write(UART1, byte, 'b')

    def receive(self, m):
        data = bytearray()
        while m.read(UART1 + 0x64):
            data.append(m.read(UART1) & 0xff)
        return self.decode(bytes(data))

    def link(self, m):
        self.send(m, 0, 0, 1, 1, 1, 0, 1, 2, 3, 4)
        setup = [a for a in self.receive(m) if a[2] == 1 and a[0] < 4]
        self.send(m, 0, 0, 0x81, setup[0][3], 0, 0, 0, 0, 0, 0)
        self.receive(m)

    def test_many_objects(self):
        """200 objects in one request overflowed the answer on the stack"""
        for count in 4, 100, 200, 600:
            with self.subTest(count):
                m = self.machine()
                self.link(m)
                self.send(m, 0x26 << 2, 0, 2, 1, *struct.pack('<H', count),
                          *struct.pack('<HH', 210, 0) * count)
                answer = [a for a in self.receive(m) if a[0] >> 2 == 0x26 and
                          a[2] == 0x82]
                self.assertEqual(len(answer), 1)
                status, found = struct.unpack_from('<HH', answer[0], 4)
                self.assertGreater(found, 3)
                if count == 4:
                    self.assertEqual((status, found), (0, 4))
                elif count == 600:
                    self.assertEqual(status, 9)

    def reboot_source(self, m):
        self.link(m)
        self.send(m, 8 << 2, 0, 5, 1)
        return [a for a in self.receive(m) if a[2] == 0x85][0][7]

    def test_reboot(self):
        """a guest that restarts itself is not told that it was power"""
        m = self.machine()
        self.assertEqual(self.reboot_source(m), 0x40)
        m.write(RSTCTRL, 1)
        m.event('RESET')
        self.assertNotEqual(self.reboot_source(m), 0x40)
        m.reset()
        self.assertEqual(self.reboot_source(m), 0x40)

    GROUP = 0x01800000                  # and the frame's identifier

    def filter(self, m, frame):
        """asks for each new value of a frame"""
        self.send(m, 0x1c << 2, 0, 5, 0, 1, 0,
                  *struct.pack('<IB', self.GROUP | frame, 5))

    def values(self, m, frame):
        return [a[12:20][::-1] for a in self.receive(m)
                if a[0] == 0x1c << 2 and a[2] == 0x0a and
                struct.unpack_from('<I', a, 8)[0] == self.GROUP | frame]

    def test_registrations(self):
        """end with the link that they were made on"""
        for how in 'reset', 'link':
            with self.subTest(how):
                m = self.machine()
                self.link(m)
                self.filter(m, 0x3b3)
                self.assertEqual(self.values(m, 0x3b3), [b'\x40' + bytes(7)])
                for again in False, True:
                    if again:
                        if how == 'reset':
                            m.reset()
                        self.link(m)
                    self.assertIn('return', m.qmp(
                        'qom-set', path='/chardevs/vmcu', property='can-frame',
                        value='0x3b3 4%d 00 00 00 00 00 00 00' % (1 + again)))
                    self.assertEqual(self.values(m, 0x3b3), [] if again else
                                     [b'\x41' + bytes(7)])

    def test_station(self):
        """the radio stays on its station when the unit starts again"""
        m = self.machine()
        self.link(m)
        self.filter(m, 0x2d5)
        first = self.values(m, 0x2d5)[0][4:6]
        self.send(m, 0x1c << 2, 1 << 1, 2, 0, 1, 0, 1, 0,
                  *struct.pack('<IB', 0x010000ee, 2))           # seek up
        second = self.values(m, 0x2d5)[0][4:6]
        self.assertNotEqual(second, first)
        m.reset()
        self.link(m)
        self.filter(m, 0x2d5)
        self.assertEqual(self.values(m, 0x2d5)[0][4:6], second)

    def test_clock_after_2038(self):
        """was right before the cast in the model, too: modulo 2^32"""
        m = self.machine()
        self.link(m)
        self.send(m, 8 << 2, 0, 0x82, 0, 0)     # the state is known
        date = 0x90000000                       # in 2046
        self.send(m, 8 << 2, 1 << 1, 9, 1, *struct.pack('<I', date))
        self.receive(m)
        m.step(1000000000)
        told = [struct.unpack_from('<I', a, 4)[0] for a in self.receive(m)
                if a[0] == 8 << 2 and a[2] == 0x0a]
        self.assertEqual(len(told), 1)
        self.assertLess(abs(told[0] - date), 60)

    def test_waiting_bytes(self):
        """what a chip had to say before a reboot is not said after it"""
        for uart in UART1, UART5:
            with self.subTest('%#x' % uart):
                m = self.machine()
                if uart == UART1:
                    self.link(m)
                    self.send(m, 0x26 << 2, 0, 2, 1, 30, 0,
                              *struct.pack('<HH', 210, 0) * 30)
                else:
                    for byte in b'\x01\x03\x0c\x00' * 12:
                        m.write(uart, byte, 'b')
                self.assertGreater(m.read(uart + 0x64), 0)
                m.reset()
                self.assertEqual(m.read(uart + 0x64), 0)
                m.step(1000000)
                self.assertEqual(m.read(uart + 0x64), 0)

    def test_fifo_clear(self):
        """what the clear drops must not stop what comes after it"""
        m = self.machine()
        self.link(m)
        self.send(m, 0x26 << 2, 0, 2, 1, 100, 0,
                  *struct.pack('<HH', 210, 0) * 100)
        self.assertGreater(m.read(UART1 + 0x64), 0)
        m.write(UART1 + 0x08, 3)
        m.step(1000000)
        self.assertGreater(m.read(UART1 + 0x64), 0)


# ---- the telephone behind Bluetooth on UART5 ----

# ---- USB: control transfers whose answer takes 5 ms ----

SETUP, DATA, STATUS = 2, 3, 4                   # kinds of TRBs
SUCCESS, STALL = 1, 6                           # completion codes


class Xhci(Case):
    BASE = 0x4a030000
    CONTEXTS, COMMANDS, EVENTS, SEGMENTS, INPUT, OUTPUT, RING, DATA = (
        RAM + 0x10000 + i * 0x1000 for i in range(8))

    def setUp(self):
        """a small driver: one slot, one event ring, one control endpoint"""
        m = self.machine()
        types = m.qmp('qom-list-types', implements='usb-device')['return']
        if 'usb-late-answer' not in [t['name'] for t in types]:
            self.skipTest('only in a SANITIZE=1 build')
        self.m = m = self.machine('-device', 'usb-late-answer,port=1')
        self.commands = self.events = self.stages = 0
        m.store(self.CONTEXTS, struct.pack('<QQ', 0, self.OUTPUT))
        m.store(self.SEGMENTS, struct.pack('<QII', self.EVENTS, 64, 0))
        operational = self.BASE + 0x40
        interrupter = self.BASE + 0x480 + 0x20
        for register, value in (
                (operational + 0x30, self.CONTEXTS), (operational + 0x34, 0),
                (operational + 0x38, 1),
                (operational + 0x18, self.COMMANDS | 1),
                (operational + 0x1c, 0), (interrupter + 0x08, 1),
                (interrupter + 0x18, self.EVENTS), (interrupter + 0x1c, 0),
                (interrupter + 0x10, self.SEGMENTS), (interrupter + 0x14, 0),
                (operational, 1)):
            m.write(register, value)
        self.slot = 0
        self.slot = self.command(9)[1] >> 24            # enable slot
        context = bytearray(0x100)
        struct.pack_into('<II', context, 0, 0, 3)
        struct.pack_into('<II', context, 32, 1 << 27 | 3 << 20, 1 << 16)
        struct.pack_into('<IIQ', context, 64, 0, 64 << 16 | 4 << 3 | 3 << 1,
                         self.RING | 1)
        m.store(self.INPUT, bytes(context))
        self.assertEqual(self.command(11, self.INPUT)[0], SUCCESS)

    def command(self, kind, parameter=0, endpoint=0):
        """The code and the last word of the event that answers"""
        self.m.store(self.COMMANDS + 16 * self.commands, struct.pack(
            '<QII', parameter, 0,
            self.slot << 24 | endpoint << 16 | kind << 10 | 1))
        self.commands += 1
        self.m.write(self.BASE + 0x500, 0)
        return [e[2:] for e in self.new_events() if e[0] == 33][-1]

    def new_events(self):
        """(kind, address of the TRB, code, last word)"""
        events = []
        while True:
            address, status, control = struct.unpack('<QII', self.m.load(
                self.EVENTS + 16 * self.events, 16))
            if not control & 1:
                return events
            events.append((control >> 10 & 63, address, status >> 24, control))
            self.events += 1

    def queue(self, *stages, request=2, length=18):
        """Each stage wants an event. Then the doorbell"""
        for stage in stages:
            parameter, status, flags = {
                SETUP: (struct.unpack('<Q', struct.pack(
                    '<BBHHH', 0xc0, request, 0, 0, length))[0], 8,
                    1 << 6 | (3 << 16 if length else 0)),
                DATA: (self.DATA, length, 1 << 16),
                STATUS: (0, 0, 0)}[stage]
            self.m.store(self.RING + 16 * self.stages, struct.pack(
                '<QII', parameter, status, flags | stage << 10 | 1 << 5 | 1))
            self.stages += 1
        self.m.write(self.BASE + 0x500 + 4 * self.slot, 1)

    def ended(self):
        """(number of the stage, its code) of all that ended since"""
        return [((address - self.RING) // 16, code)
                for kind, address, code, _ in self.new_events() if kind == 32]

    def wait(self):
        self.m.step(6000000)
        return self.ended()

    def test_stage_by_stage(self):
        """Status was acknowledged before the data had come"""
        self.queue(SETUP)
        self.assertEqual(self.ended(), [(0, SUCCESS)])
        self.queue(DATA)
        self.queue(STATUS)
        self.assertEqual(self.ended(), [])
        self.assertEqual(self.wait(), [(1, SUCCESS), (2, SUCCESS)])
        self.assertEqual(self.m.load(self.DATA, 19), b'\x5a' * 18 + b'\0')

    def test_next_request(self):
        """behind a transfer that came whole, its Setup was acknowledged"""
        self.queue(SETUP, DATA, STATUS)
        self.queue(SETUP, request=4)
        self.assertEqual(self.ended(), [])
        ended = self.wait()
        self.assertEqual(ended[-1], (3, SUCCESS))
        self.assertIn((2, SUCCESS), ended[:-1])
        self.queue(DATA, STATUS)
        self.assertEqual(self.wait()[-1], (5, SUCCESS))

    def test_late_stall(self):
        self.queue(SETUP, request=3)
        self.queue(DATA)
        self.queue(STATUS)
        self.assertEqual(self.ended(), [(0, SUCCESS)])
        self.assertEqual([code for _, code in self.wait()], [STALL])
        self.assertEqual(self.command(14, endpoint=1)[0], SUCCESS)
        self.assertEqual(self.command(
            16, self.RING + 16 * self.stages | 1, 1)[0], SUCCESS)
        self.queue(SETUP, DATA, STATUS)
        self.assertEqual(self.wait()[-1], (5, SUCCESS))

    def test_without_data(self):
        self.queue(SETUP, length=0)
        self.queue(STATUS)
        self.assertEqual(self.ended(), [(0, SUCCESS)])
        self.assertEqual(self.wait(), [(1, SUCCESS)])

    def test_reset_meanwhile(self):
        self.queue(SETUP)
        self.queue(DATA)
        self.m.reset()
        self.m.step(6000000)
        self.assertIn('return', self.m.qmp('query-status'))


class Phone(Case):
    def send(self, m, data):
        for byte in data:
            m.write(UART5, byte, 'b')

    def receive(self, m):
        data = bytearray()
        while m.read(UART5 + 0x64):
            data.append(m.read(UART5) & 0xff)
        return bytes(data)

    @staticmethod
    def acl(channel, data):
        data = struct.pack('<HH', len(data), channel) + data
        return b'\x02' + struct.pack('<HH', 0x2001, len(data)) + data

    def rfcomm(self, dlci, control, data=b'', credits=b''):
        head = bytes([dlci << 2 | 3, control, len(data) << 1 | 1])
        crc = 0xff
        for byte in head[:2 if control & 0xef == 0xef else 3]:
            crc ^= byte
            for _ in range(8):
                crc = crc >> 1 ^ 0xe0 if crc & 1 else crc >> 1
        return self.acl(0x40, head + credits + data + bytes([0xff - crc]))

    def session(self, m, frame_size, credits=True):
        self.send(m, b'\x01\x05\x04\x0d\x01\x00\x00\x4e\x45\x02' + bytes(7))
        m.step(1000000000)
        self.receive(m)
        self.send(m, self.acl(1, struct.pack('<BBHHH', 2, 1, 4, 3, 0x50)))
        self.receive(m)
        self.send(m, self.rfcomm(0, 0x3f))
        self.receive(m)
        self.send(m, self.rfcomm(0, 0xef, struct.pack(
            '<BBBBBBHBB', 0x83, 17, 2, 0xf0 if credits else 0, 0, 0,
            frame_size, 0, 0)))
        answer = self.receive(m)
        self.send(m, self.rfcomm(2, 0x3f))
        self.receive(m)
        return answer

    def command(self, m, line):
        self.send(m, self.rfcomm(2, 0xef, line + b'\r'))
        return self.receive(m)

    def test_answer(self):
        m = self.machine()
        self.session(m, 100, False)
        self.assertIn(b'\r\nOK\r\n', self.command(m, b'AT+CLCC'))

    def test_frames_of_nothing(self):
        """answers in pieces of 0 bytes never end"""
        m = self.machine()
        self.session(m, 0, False)
        self.command(m, b'AT+CLCC')
        self.assertIn('return', m.qmp('query-status'))

    def test_answers_that_wait(self):
        """fill the buffer to each of its last bytes (one byte too many goes to
        the next field of the structure, which no sanitizer reports)"""
        # lengths with line ends: OK 6, ERROR 9, +COPS: 0 and OK 12 + 6
        for errors in range(3):
            m = self.machine()
            self.session(m, 100)
            for _ in range(errors):
                self.command(m, b'AT+NONE')
            for _ in range(180):
                self.command(m, b'AT+BRSF=1')
                self.command(m, b'AT+CLCC')
            self.assertIn('return', m.qmp('query-status'))
            self.assertRegex(' '.join(m.limits()), 'virtual telephone')
            got = b''
            for _ in range(30):                 # now the car takes them
                self.send(m, self.rfcomm(2, 0xff, credits=b'\x07'))
                got += self.receive(m)
            self.assertGreater(got.count(b'OK'), 50)

    # ---- the controller ----

    PEER, OTHER = b'\x01\x00\x00\x4e\x45\x02', b'\x01\x02\x03\x04\x05\x06'
    CONNECTED = b'\x04\x03\x0b\x00\x01\x00' + PEER + b'\x01\x00'

    def hci(self, m, group, command, data):
        """returns the events that come at once"""
        self.send(m, struct.pack('<BHB', 1, group << 10 | command, len(data)) +
                  data)
        return self.receive(m)

    def later(self, m, seconds=10):
        got = b''
        for _ in range(seconds * 10):
            m.step(100000000)
            got += self.receive(m)
        return got

    def connect(self, m, address=PEER):
        return self.hci(m, 1, 5, address + bytes(7))

    def test_connection(self):
        """is there from its event on, not from the command on"""
        m = self.machine()
        self.assertEqual(self.connect(m), b'\x04\x0f\x04\x00\x01\x05\x04')
        role = b'\x04\x0e\x07\x01\x09\x08'
        self.assertEqual(self.hci(m, 2, 9, b'\x01\x00'),
                         role + b'\x02\x01\x00\x00')
        self.assertEqual(self.connect(m)[3], 0x0b)
        self.assertEqual(self.later(m, 1), self.CONNECTED)
        self.assertEqual(self.hci(m, 2, 9, b'\x01\x00'),
                         role + b'\x00\x01\x00\x00')
        self.assertEqual(self.connect(m)[3], 0x0b)

    def test_connection_cancelled(self):
        """Core specification, volume 4 part E, 7.1.7"""
        m = self.machine()
        done = b'\x04\x0e\x0a\x01\x08\x04'
        self.assertEqual(self.hci(m, 1, 8, self.PEER), done + b'\x02' + self.PEER)
        self.connect(m)
        self.assertEqual(self.hci(m, 1, 8, self.OTHER),
                         done + b'\x02' + self.OTHER)
        answer = self.hci(m, 1, 8, self.PEER)
        self.assertEqual(answer[:13], done + b'\x00' + self.PEER)
        self.assertEqual(answer[13:17], b'\x04\x03\x0b\x02')
        self.assertEqual(answer[19:25], self.PEER)
        self.assertEqual(self.later(m), b'')
        self.connect(m)
        self.assertEqual(self.later(m, 1), self.CONNECTED)
        self.assertEqual(self.hci(m, 1, 8, self.PEER), done + b'\x0b' + self.PEER)

    def test_name_cancelled(self):
        """7.1.20"""
        m = self.machine()
        done = b'\x04\x0e\x0a\x01\x1a\x04'
        self.assertEqual(self.hci(m, 1, 0x1a, self.OTHER),
                         done + b'\x12' + self.OTHER)
        self.hci(m, 1, 0x19, self.PEER + bytes(4))
        self.hci(m, 1, 0x19, self.OTHER + bytes(4))
        answer = self.hci(m, 1, 0x1a, self.OTHER)
        self.assertEqual(answer[:13], done + b'\x00' + self.OTHER)
        self.assertEqual(answer[13:23], b'\x04\x07\xff\x02' + self.OTHER)
        self.assertIn(b'\x04\x07\xff\x00' + self.PEER, self.later(m))

    def test_others_go_on(self):
        """when the connection ends"""
        m = self.machine()
        self.connect(m)
        self.later(m, 1)
        self.hci(m, 1, 0x19, self.OTHER + bytes(4))
        self.hci(m, 1, 0x1b, b'\x01\x00')       # features: of the connection
        self.hci(m, 1, 6, b'\x01\x00\x13')
        got = self.later(m)
        self.assertTrue(got.startswith(b'\x04\x05\x04\x00\x01\x00\x16'))
        self.assertIn(b'\x04\x07\xff\x04' + self.OTHER, got)

    def test_order_after_a_stall(self):
        """events come in the order of their times, not of their places"""
        m = self.machine(accel='tcg')           # a clock that can jump
        for _ in range(3):
            self.connect(m)
            self.assertIn(self.CONNECTED, self.later(m, 1))
            self.hci(m, 1, 0x19, self.PEER + bytes(4))  # first place, 300 ms
            self.hci(m, 1, 6, b'\x01\x00\x13')          # second, 50 ms
            m.process.send_signal(signal.SIGSTOP)
            time.sleep(0.5)
            m.process.send_signal(signal.SIGCONT)
            got = self.later(m, 1)
            self.assertLess(got.index(b'\x04\x05\x04\x00\x01\x00\x16'),
                            got.index(b'\x04\x07\xff\x00' + self.PEER))

    def test_reset_of_the_controller(self):
        """nothing comes of what was asked before it"""
        m = self.machine()
        self.connect(m)
        self.hci(m, 1, 0x19, self.OTHER + bytes(4))
        self.assertEqual(self.hci(m, 3, 3, b''), b'\x04\x0e\x04\x01\x03\x0c\x00')
        self.assertEqual(self.later(m), b'')


# ---- the radio chip on SDIO ----

class Wlan(Case):
    AP, STATION = bytes.fromhex('02454e000002'), bytes.fromhex('025953000002')

    def power(self, m, block=512):
        for register, value in ((0xa4, 0x8000), (0xac, 0x18), (0x98, 2),
                                (0xa4, 0x8603), (0x9c, 0x11), (0x9c, 4),
                                (0x28, 0xffff)):
            m.write(I2C4 + register, value)
        m.write(SDIO + 0x234, 0xffffffff)
        m.write(SDIO + 0x12c, 1 << 20)
        for register, value in ((0x210, block & 0xff), (0x211, block >> 8)):
            m.write(SDIO + 0x208, 1 << 31 | register << 9 | value)
            m.write(SDIO + 0x20c, 52 << 24 | 2 << 16)
        self.block = block

    def transfer(self, m, address, data=None, length=0, blocks=False):
        """CMD53 for function 2: writes "data", or reads "length" bytes"""
        write = data is not None
        length = len(data) if write else length
        argument = write << 31 | 2 << 28 | 1 << 26 | address << 9
        if blocks:
            argument |= 1 << 27 | length // self.block
            m.write(SDIO + 0x204, self.block | length // self.block << 16)
        else:
            argument |= length & 0x1ff
            m.write(SDIO + 0x204, length | 1 << 16)
        m.store(RAM + 0x1000, b''.join(
            struct.pack('<HHI', 0x21 | (0 if at + 32768 < length else 2),
                        min(32768, length - at), RAM + 0x100000 + at)
            for at in range(0, length, 32768)))
        if data:
            m.store(RAM + 0x100000, data)
        m.write(SDIO + 0x208, argument)
        m.write(SDIO + 0x258, RAM + 0x1000)
        m.write(SDIO + 0x20c, 53 << 24 | 1 << 21 | 2 << 16 | 1 << 5 | 1 << 1 |
                1 | (0 if write else 1 << 4))
        if not write:
            return m.load(RAM + 0x100000, length)

    def window(self, m, start, size=0x1f000):
        self.transfer(m, 0x1ffc0, struct.pack('<II', size, start))

    def test_part_of_a_register(self):
        """a byte acknowledges the interrupts of its bits, no others"""
        m = self.machine()
        self.power(m)
        self.window(m, 0x802000)
        self.transfer(m, 4, b'\1\0\0\0')        # the firmware runs
        self.window(m, 0x805000, 0x1000)
        self.assertEqual(self.transfer(m, 0xe8, length=4), b'\2\0\0\0')
        for value, left in (4, 2), (2, 0):
            m.write(SDIO + 0x230, 0xffffffff)
            m.write(SDIO + 0x208, 1 << 31 | 2 << 28 | 0xf0 << 9 | value)
            m.write(SDIO + 0x20c, 52 << 24 | 2 << 16)
            self.assertEqual(self.transfer(m, 0xe8, length=4)[0], left)

    def test_reads_need_no_memory(self):
        m = self.machine()
        self.power(m)
        before = m.resident()
        for i in range(500):
            self.window(m, i * 0x1f000)
            self.transfer(m, 0, length=0x1f000, blocks=True)
        self.assertLess(m.resident() - before, 40)

    def test_writes_end(self):
        m = self.machine()
        self.power(m)
        before = m.resident()
        for i in range(500):
            self.window(m, 0x1000000 + i * 0x1f000)
            self.transfer(m, 0, b'\x55' * 0x1f000, blocks=True)
        self.assertLess(m.resident() - before, 40)

    def test_packets_that_nobody_fetches(self):
        m = self.machine()
        self.power(m)
        self.window(m, 0xc00018)
        packet = bytearray(40)
        packet[0:4] = 40, 0, 1, 0x80
        packet[16] = 0x40               # a probe request
        before = m.resident()
        for _ in range(100):
            self.transfer(m, 0, bytes(packet) * 3136, blocks=True)
        self.assertLess(m.resident() - before, 30)

    def test_short_packet_at_the_end(self):
        """the log named two bytes behind the transfer"""
        m = self.machine(log=True)
        self.power(m, 2048)
        self.window(m, 0xc00018, 0x40000)

        def packet(size):
            return struct.pack('<HBB', size, 1, 0x80) + bytes(size - 4)
        self.transfer(m, 0, packet(64) * 4095 + packet(48) + packet(16),
                      blocks=True)
        self.assertIn('return', m.qmp('query-status'))

    def send(self, m, frame):
        """One frame; returns how many the station has got in all"""
        size = 16 + len(frame)
        packet = struct.pack('<HBB12x', size, 1, 0) + frame
        self.window(m, 0xc00018)
        self.transfer(m, 0, packet + bytes(-len(packet) % 512), blocks=True)
        self.window(m, 0xb00404)
        return self.transfer(m, 0, length=4)[0]

    def join(self, m):
        for kind, body in ((0xb0, b'\0\0\1\0\0\0'),
                           (0, b'\1\0\x0a\0\0\x0cVirtual WLAN')):
            received = self.send(m, bytes([kind, 0, 0, 0]) + self.AP +
                                 self.STATION + self.AP + bytes(2) + body)
        return received

    @staticmethod
    def packet(r, protocol, port):
        """DHCP, DNS or an echo request, or nearly so"""
        if port == 67:
            data = (b'\1\1\6\0' + bytes(232) + b'\x63\x82\x53\x63' +
                    b'\x35\1' + bytes([r.randrange(1, 9)]) +
                    b'\x32\4\xc0\0\2\x0a\xff')
        elif port == 53:
            data = (b'\0\1\1\0\0\1\0\0\0\0\0\0' +
                    (b'\x05ab,cd' * r.randrange(1, 60)) + b'\0\0\1\0\1')
        else:
            data = r.randbytes(r.choice((0, 1, 56, 1400)))
        head = struct.pack('>HHHH', port if protocol == 1 else 68, port, 0, 0)
        return (b'\xaa\xaa\x03\0\0\0\x08\0' + struct.pack(
            '>BBHHHBBHII', 0x45, 0, 28 + len(data), 0, 0, 64, protocol, 0,
            r.choice((0, 0xc000020a)), 0xc0000201) + head + data)

    def test_echo(self):
        """an answer needs somebody to get it"""
        m = self.machine()
        self.power(m)

        def echo(source, data):
            ip = struct.pack('>BBHHHBBHII', 0x45, 0, 28 + len(data), 0, 0, 64,
                             1, 0, source, 0xc0000201)
            return (b'\x08\x01\0\0' + self.AP + self.STATION + self.AP +
                    bytes(2) + b'\xaa\xaa\x03\0\0\0\x08\0' + ip +
                    b'\x08\0\0\0\0\1\0\1' + data)
        self.assertEqual(self.join(m), 2)
        self.assertEqual(self.send(m, echo(0xc000020a, b'0123')), 3)
        self.assertEqual(self.send(m, echo(0, b'0123')), 3)
        self.assertEqual(self.send(m, echo(0xc000020a, b'')), 4)


# ---- anything at all ----

class Random(Case):
    """Random accesses to all blocks, and random messages to the chips behind
    them. ACCESSES and SEED: see above"""

    COUNT = int(os.environ.get('ACCESSES') or 20000)
    SEEDS = range(int(os.environ.get('SEED') or 0),
                  int(os.environ.get('SEED') or 0) + 4)

    BLOCKS = (SDMA, SDMA + 0x80, DMM + 0x400, EMMC, EMMC + 0x200, SDIO,
              SDIO + 0x200, 0x4809c000, I2C1, I2C4, 0x48060000, UART1, UART3,
              UART5, TIMER, GPIO, DISPC, DISPC + 0x100, DISPC + 0x300, MCBSP3,
              0x49022000, 0x56000000, 0x56000a00, 0x4ae07c00, 0x4a020000,
              0x4a030000, 0x4a030400, 0x4a002000, PAGE_VIEW)

    def value(self, r):
        kind = r.randrange(6)
        if kind == 0:
            return r.randrange(16)
        if kind == 1:
            return RAM + r.randrange(0x10000) * 4
        if kind == 2:
            return r.choice((0xffffffff, 0x7fffffff, 0x80000000, 0xffff, 0xff))
        if kind == 3:
            return r.choice(self.BLOCKS) + r.randrange(64) * 4
        if kind == 4:
            return 1 << r.randrange(32) | 1 << r.randrange(32)
        return r.getrandbits(32)

    def test_accesses(self):
        for seed in self.SEEDS:
            r = random.Random(seed)
            m = self.machine('-no-shutdown')
            m.store(RAM, b''.join(struct.pack('<I', self.value(r))
                                  for _ in range(0x10000)))
            blocks = [r.choice(self.BLOCKS) for _ in range(4)]
            trace = []
            try:
                for i in range(self.COUNT // 4):
                    if not i % 200:
                        blocks[r.randrange(4)] = r.choice(self.BLOCKS)
                        m.step(r.choice((1000, 50000, 3000000)))
                    address = r.choice(blocks) + r.randrange(64) * 4
                    size = r.choice('lllllwb')
                    address += {'l': 0, 'w': 2, 'b': 3}[size] & r.getrandbits(2)
                    if r.randrange(4):
                        value = self.value(r) & {'l': 0xffffffff, 'w': 0xffff,
                                                 'b': 0xff}[size]
                        trace.append('write%s %#x %#x' % (size, address, value))
                    else:
                        trace.append('read%s %#x' % (size, address))
                    m.command(trace[-1])
                self.assertIn('return', m.qmp('query-status'))
            except Gone as e:
                self.fail('seed %d: %s\nlast:\n%s' % (
                    seed, e, '\n'.join(trace[-30:])))

    def messages(self, count, talk):
        for seed in self.SEEDS:
            with self.subTest(seed):
                r = random.Random(seed)
                m = self.machine('-no-shutdown', log=True)
                talk(m, r, max(count, 20))
                self.assertIn('return', m.qmp('query-status'))

    @staticmethod
    def damaged(r, data):
        """a part of it, or some bytes changed, or more behind it"""
        data = bytearray(data)
        for _ in range(r.randrange(3)):
            kind = r.randrange(4)
            if kind == 0 and data:
                data[r.randrange(len(data))] = r.choice((0, 1, 0x7f, 0xff,
                                                         r.randrange(256)))
            elif kind == 1:
                del data[r.randrange(len(data) + 1):]
            elif kind == 2:
                data += r.randbytes(r.choice((1, 8, 200, 700)))
        return bytes(data)

    def test_vmcu(self):
        def talk(m, r, count):
            v, sequence = Vmcu(), {}
            v.link(m)
            for _ in range(count):
                channel = r.choice((0, 8, 0x1c, 0x1c, 0x26, 0x26,
                                    r.randrange(64)))
                number = sequence.get(channel, 0)
                sequence[channel] = number + 1 & 0x7f
                body = r.choice((
                    struct.pack('<BHH', 1, r.choice((1, 3, 300)), 210) +
                    struct.pack('<HH', 160, r.randrange(200)) * r.randrange(180),
                    struct.pack('<BHHI', 1, 1, 1, 0x01000000 |
                                r.randrange(0xa0, 0x100)) + r.randbytes(12),
                    struct.pack('<BHI', 0, 1, r.getrandbits(32)) + b'\x05',
                    r.randbytes(r.randrange(24))))
                message = self.damaged(r, body)[:1000]
                v.send(m, channel << 2, number << 1, r.choice(
                    (1, 2, 3, 4, 5, 6, 9, 0x0b, 0x42, 0x81, 0x82,
                     r.randrange(256))), *message)
                v.receive(m)
                if channel == 0 or not r.randrange(40):
                    m.step(1000000000)
                    v.link(m)
                    sequence.clear()
        self.messages(self.COUNT // 200, talk)

    def test_bluetooth(self):
        def talk(m, r, count):
            p = Phone()
            p.session(m, 100)
            for _ in range(count):
                l2cap = struct.pack('<BBH', r.randrange(1, 12), 1, 8) + \
                    struct.pack('<HHHH', r.choice((1, 3, 0x40, 0x41, 0x50)),
                                r.choice((0x40, 0x41, 0x50)), 0x0201, 672)
                sdp = struct.pack('>BHH', r.choice((2, 4, 6)), 1, 20) + \
                    r.randbytes(20)
                parameters = struct.pack('<BBBBBBHBB', 0x83, 17, 2, 0xf0, 0, 0,
                                         r.choice((0, 1, 23, 127, 0xffff)), 0, 7)
                p.send(m, r.choice((
                    b'\x01' + struct.pack('<HB', r.choice((
                        r.randrange(1, 0x40) | 1 << 10,
                        r.randrange(1, 0x12) | 2 << 10,
                        r.randrange(1, 0x7f) | 3 << 10,
                        r.randrange(1, 9) | 5 << 10,
                        r.getrandbits(16))), 20) +
                    b'\x01\x00\x00\x4e\x45\x02' + r.randbytes(14),
                    p.acl(1, self.damaged(r, l2cap)),
                    p.acl(r.choice((0x40, 0x41)), self.damaged(r, sdp)),
                    p.rfcomm(0, 0xef, self.damaged(r, parameters)[:127]),
                    p.rfcomm(r.choice((0, 2, 3)), r.choice((0x3f, 0x53, 0xff,
                                                            0xef)),
                             self.damaged(r, b'AT+BRSF=1\rAT+CIND=?\r')[:127]),
                )))
                p.receive(m)
                if not r.randrange(20):
                    m.step(1000000000)
                    p.receive(m)
                if not r.randrange(60):
                    m.reset()
                    p.session(m, r.choice((23, 100, 127)))
        self.messages(self.COUNT // 100, talk)

    def test_wlan(self):
        def talk(m, r, count):
            w = Wlan()
            w.power(m)
            w.window(m, 0x802000)
            w.transfer(m, 4, b'\1\0\0\0')               # the firmware runs
            for i in range(count):
                if not i % 10:
                    w.join(m)
                if i % 2:                               # a command
                    w.window(m, 0xb007b4, 0x800)
                    w.transfer(m, 0, struct.pack(
                        '<HH', r.choice((1, 2, 7, 8, 28, 32, 38, 39,
                                         r.randrange(64))), 0) +
                        r.choice((bytes(1020), r.randbytes(1020),
                                  b'\x20\x0cVirtual WLAN' * 73))[:1020],
                        blocks=True)
                    w.window(m, 0x805078)
                    w.transfer(m, 0, struct.pack('<I', r.choice(
                        (1 << 28, 1 << 29, 3 << 28))))
                else:                                   # a frame
                    frame = bytes([r.choice((0, 0x20, 0x40, 0xb0, 0xc0, 8, 0x88,
                                             8, r.randrange(256))),
                                   r.choice((1, 1, 0, 3)), 0, 0]) + \
                        w.AP + w.STATION + w.AP + bytes(2) + r.choice((
                            b'\0\0\1\0\0\0', b'\1\0\x0a\0\0\x0cVirtual WLAN',
                            w.packet(r, 17, 67), w.packet(r, 17, 53),
                            w.packet(r, 1, 0x800), r.randbytes(60)))
                    w.send(m, self.damaged(r, frame))
                w.window(m, r.choice((0xc00018, 0xb00000, 0xb00c00, 0x805000,
                                      r.getrandbits(32))),
                         r.choice((0x1f000, 512, 7, 0, 0xffffffff)))
                length = r.choice((4, 512, 2048, 32768))
                w.transfer(m, r.choice((0, 0x100, 0x1fe00, 0x1ffc0)),
                           length=length, blocks=length >= 512)
                m.step(r.choice((1000, 200000000)))
        self.messages(self.COUNT // 200, talk)


if __name__ == '__main__':
    if not os.path.exists(QEMU):
        raise SystemExit('No emulator at %s: run build_qemu.sh' % QEMU)
    unittest.main()
