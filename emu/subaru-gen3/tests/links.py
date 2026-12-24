#!/usr/bin/env python3
"""Can a guest, or a program that stops, end or hang QEMU through the SPI links?

links.py [PATH_OF_SUBARU_VM]

Starts the machine without a processor (-accel qtest) and plays the guest's
register accesses. Made-up data only, no firmware.
"""
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
HOME = os.path.abspath(os.environ.get("SUBARU_HOME") or
                       os.path.expanduser("~/.cache/subaru-gen3"))
SPI1, SPI2, EDMA, RAM = 0x48098000, 0x4809a000, 0x43300000, 0x80000000
CONF, CTRL, TX, RX = 0x12c, 0x134, 0x138, 0x13c
BYTES, TX_ONLY, DMAW, SELECT = 7 << 7, 2 << 12, 1 << 14, 1 << 20
DMA_LINE = 34


class Machine:
    def __init__(self, program, *options):
        self.vm = os.path.join(HOME, "vm", "links")
        for name in ("qtest", "ioc"):       # those of the case before
            if os.path.exists(os.path.join(self.vm, name)):
                os.remove(os.path.join(self.vm, name))
        self.process = subprocess.Popen(
            [program, "run", "--name", "links", "--host-time", "--", "-accel", "qtest",
             "-qtest", "unix:/vm/qtest,server=on,wait=off", *options],
            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
        self.test = self.connect("qtest")
        self.test.settimeout(10)
        self.replies = self.test.makefile("r")

    def connect(self, name):
        path = os.path.join(self.vm, name)
        for _ in range(100):
            link = socket.socket(socket.AF_UNIX)
            try:
                link.connect(path)
                return link
            except OSError:
                link.close()
                time.sleep(0.1)
        self.process.terminate()
        raise OSError("no VM at " + path)

    def ask(self, *words):
        self.test.sendall((" ".join(map(str, words)) + "\n").encode())
        while True:
            reply = self.replies.readline().split()
            if not reply:
                raise EOFError
            if reply[0] == "OK":
                return int(reply[1], 0) if len(reply) > 1 else None

    def write(self, address, value):
        self.ask("writel", hex(address), hex(value))

    def read(self, address):
        return self.ask("readl", hex(address))

    def transfer(self, data):
        """One chip select period on the link to the RH850."""
        self.write(SPI2 + CTRL, 1)
        self.write(SPI2 + CONF, BYTES | SELECT)
        reply = []
        for byte in data:
            self.write(SPI2 + TX, byte)
            reply.append(self.read(SPI2 + RX) & 0xff)
        self.write(SPI2 + CONF, BYTES)
        return bytes(reply)

    def stop(self):
        try:
            self.test.close()
            self.process.terminate()
        finally:
            self.process.wait()


def whole_message(m):
    program = m.connect("ioc")
    program.sendall(bytes([3, 4, 0x61, 0xfe]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    head = m.transfer(bytes(2))
    body = m.transfer(bytes(3))
    assert (head, body) == (b"\xa1\x03", b"\x04\x61\xfe"), (head, body)


def part_of_a_message(m):
    program = m.connect("ioc")
    program.sendall(bytes([5, 4, 1]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    assert m.transfer(bytes(2)) == b"\xa1\x00"
    program.sendall(bytes([2, 3, 4]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    assert m.transfer(bytes(2)) == b"\xa1\x05"
    assert m.transfer(bytes(5)) == bytes([4, 1, 2, 3, 4])


def header_again(m):
    """The driver repeats it when the acknowledgement comes after more than 1 ms."""
    program = m.connect("ioc")
    for _ in range(2):                  # an even number: the old model took each
        m.transfer(b"\xa2\x03")         # second one for a body
    m.transfer(b"\x04\x01\x02")
    program.settimeout(2)
    got = program.recv(16)
    assert got == b"\x03\x04\x01\x02", got


def program_goes(m):
    program = m.connect("ioc")
    program.sendall(bytes([2, 4, 1]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    program.close()
    time.sleep(0.3)
    assert m.transfer(bytes(2)) == b"\xa1\x02"
    assert m.transfer(bytes(2)) == bytes(2)


def empty_message(m):
    program = m.connect("ioc")
    program.sendall(bytes([0, 2, 4, 1]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    assert m.transfer(bytes(2)) == b"\xa1\x02"


def endless_dma(m):
    conf = BYTES | TX_ONLY | DMAW | SELECT
    for number in DMA_LINE, 100:        # the second one links to itself
        entry = EDMA + 0x4000 + 32 * number
        for i, word in enumerate((0, RAM, 1 << 16 | 1, SPI1 + TX, 0,
                                  0x4000 + 32 * 100, 0, 1)):
            m.write(entry + 4 * i, word)
    m.write(EDMA + 0x1034, 1 << (DMA_LINE - 32))
    m.write(SPI1 + CONF, conf)
    m.write(SPI1 + CTRL, 1)
    m.ask("clock_step", 5000000)
    m.write(SPI1 + CTRL, 0)


def reset_lets_go(m):
    program = m.connect("ioc")
    m.write(SPI2 + CTRL, 1)
    m.write(SPI2 + CONF, BYTES | SELECT)
    m.write(SPI2 + TX, 0xa2)
    m.write(SPI2 + TX, 1)
    m.write(SPI2 + 0x110, 2)            # soft reset: also ends the transfer
    m.transfer(b"\x04")
    program.settimeout(2)
    assert program.recv(2) == b"\x01\x04"


def program_does_not_read(m):
    """QEMU must not wait for it; it gets whole messages afterwards."""
    program = m.connect("ioc")
    program.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    message = bytes([6]) + bytes(range(200))
    for _ in range(1500):               # 300 KB: more than the socket and QEMU take
        m.transfer(bytes([0xa2, len(message)]))
        m.transfer(message)
    program.settimeout(2)
    got = b""
    try:
        while True:
            part = program.recv(65536)
            if not part:
                break
            got += part
    except socket.timeout:
        pass
    whole = bytes([len(message)]) + message
    count = len(got) // len(whole)
    assert 0 < count < 1500 and got == whole * count, "%d messages" % count


def program_shuts_its_ear(m):
    """It may still send, so the link stays, but every write to it fails (EPIPE)."""
    program = m.connect("ioc")
    program.shutdown(socket.SHUT_RD)
    m.transfer(bytes([0xa2, 2]))
    m.transfer(b"\4\1")
    pid = struct.unpack("3i", m.test.getsockopt(socket.SOL_SOCKET,
                                                socket.SO_PEERCRED, 12))[0]

    def cpu_time():
        with open("/proc/%d/stat" % pid) as stat:
            return sum(map(int, stat.read().rsplit(")", 1)[1].split()[11:13]))

    before = cpu_time()
    time.sleep(2)
    used = (cpu_time() - before) / os.sysconf("SC_CLK_TCK")
    assert used < 0.5, "%.1f s of 2 s spent on trying again" % used
    program.sendall(bytes([2, 4, 1]))
    time.sleep(0.3)
    m.transfer(b"\xa1\x00")
    assert m.transfer(bytes(2)) == b"\xa1\x02"


def run(cases):
    """Each case on a machine of its own; case.options are QEMU's."""
    program = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "../subaru-vm")
    failed = 0
    for case in cases:
        m = Machine(program, *getattr(case, "options", ()))
        try:
            case(m)
            result = "ok"
        except (EOFError, ConnectionError):
            result = "FAILED: QEMU ended"
        except socket.timeout:
            result = "FAILED: no answer"
        except AssertionError as error:
            result = "FAILED: wrong data %s" % error
        except Exception as error:          # also a finding
            result = "FAILED: %r" % error
        failed += result != "ok"
        m.stop()
        print("%-20s %s" % (case.__name__, result), flush=True)
    sys.exit(failed != 0)


if __name__ == "__main__":
    run((whole_message, part_of_a_message, header_again, program_goes, empty_message,
         endless_dma, reset_lets_go, program_does_not_read, program_shuts_its_ear))
