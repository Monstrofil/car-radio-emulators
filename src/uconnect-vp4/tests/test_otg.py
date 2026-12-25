#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The OTG controller (hw/omap3_musb.c) in both roles, driven register by register.

As a USB device it talks to the class Phone here, which plays the USB host at the other end of the socket. As a host it
gets QEMU's own devices, or a Phone that plays the device. No firmware."""
import os, random, shutil, socket, struct, sys, tempfile, time, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cmc

OTG = 0x480AB000
FADDR, POWER, INTRTX, INTRRX, INTRTXE, INTRRXE, INTRUSB, INTRUSBE = 0, 1, 2, 4, 6, 8, 0xA, 0xB
FRAME, INDEX, TESTMODE, DEVCTL = 0xC, 0xE, 0xF, 0x60
SUSPEND, RESUME, RESET, SOF, CONN, DISCON, SESSREQ, VBUSERR = (1 << i for i in range(8))
OK, STALL, GONE, CANCELLED, OVERFLOW = range(5)
MS, US = 1000000, 1000
BUFFER = 0x80200000


def setup(kind, request, value=0, index=0, length=0, data=b""):
    return struct.pack("<BBHHH", kind, request, value, index, length or len(data)) + data


class Phone:
    """The program at the end of the cable"""
    def __init__(self, machine):
        self.m, self.s = machine, machine.connect("otg")
        self.s.settimeout(10)
        self.buffer, self.tag, self.got = b"", 0, []

    def raw(self, data):
        self.s.sendall(data)

    def send(self, kind, ep=0, data=b"", tag=None):
        if tag is None:
            self.tag = tag = (self.tag + 1) & 0xFFFF
        self.raw(struct.pack("<IBBH", 4 + len(data), kind, ep, tag) + data)
        return tag

    def recv(self):
        """The next message: kind, endpoint, tag, data"""
        while len(self.buffer) < 4 or len(self.buffer) < 4 + struct.unpack_from("<I", self.buffer)[0]:
            data = self.s.recv(65536)
            if not data:
                raise EOFError
            self.buffer += data
        n, kind, ep, tag = struct.unpack_from("<IBBH", self.buffer)
        data, self.buffer = self.buffer[8:4 + n], self.buffer[4 + n:]
        return kind, ep, tag, data

    def sync(self):
        """What was sent has arrived: endpoint 0 has no IN transfers of its own and refuses at once"""
        tag = self.send(6, 0x80, struct.pack("<I", 0))
        while True:
            message = self.recv()
            if message[0] == 0x84 and message[2] == tag:
                return
            self.got.append(message)

    def do(self, *args, **kw):
        tag = self.send(*args, **kw)
        self.sync()
        return tag

    def answers(self):
        self.sync()
        got, self.got = self.got, []
        return got


class Otg(cmc.Test):
    def start(self, id="high", *args, **kw):
        self.dir = tempfile.mkdtemp(prefix="otg-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.m = m = self.machine("-chardev", "socket,id=otg,path=%s/otg,server=on,wait=off" % self.dir, *args,
                                  options=",otg-id=" + id, **kw)
        os.symlink(self.dir + "/otg", m.path("otg"))
        return m

    # registers
    def r(self, a, size=1):
        return self.m.read(OTG + a, size)

    def w(self, a, v, size=1):
        self.m.write(OTG + a, v, size)

    def csr(self, n, a, v=None):
        return self.r(0x100 + 16 * n + a, 2) if v is None else self.w(0x100 + 16 * n + a, v, 2)

    def ulpi(self, reg, value=None):
        self.w(0x75, reg)
        if value is not None:
            self.w(0x74, value)
        self.w(0x76, 1 if value is not None else 5)
        self.assertEqual(self.r(0x76) & 3, 2)
        self.w(0x76, 0)
        return self.r(0x74)

    def lines(self):
        """The levels of the interrupts 92 and 93"""
        v = self.m.read(cmc.INTC + 0xC0)
        return v >> 28 & 1, v >> 29 & 1

    def put(self, n, data):
        while len(data) >= 4:
            self.w(0x20 + 4 * n, struct.unpack_from("<I", data)[0], 4)
            data = data[4:]
        for b in data:
            self.w(0x20 + 4 * n, b)

    def take(self, n, length):
        d = b"".join(struct.pack("<I", self.r(0x20 + 4 * n, 4)) for _ in range(length // 4))
        return d + bytes(self.r(0x20 + 4 * n) for _ in range(length % 4))

    def fifo(self, n, tx, rx, double=False):
        """Sizes as powers of two from 8 on"""
        self.w(INDEX, n)
        self.w(0x62, tx | double << 4)
        self.w(0x63, rx | double << 4)
        self.w(0x64, 8 + n * 0x100, 2)
        self.w(0x66, 0x480 + n * 0x100, 2)

    def step(self, us=20):
        self.m.step(us * US)

    # the device role
    def plugged(self, high=1, power=0x60):
        p = Phone(self.m)
        self.w(INTRUSBE, 0xF7)
        self.r(INTRUSB)
        self.w(POWER, power)
        p.do(1, data=bytes([high]))
        self.assertEqual(p.answers(), [(0x81, 0, 0, bytes([1, 1 if high and power & 0x20 else 0]))])
        p.do(3)
        self.assertEqual(self.r(INTRUSB) & ~SOF, RESET)
        return p

    def control(self, p, request, reply=None, data=b"", stall=False):
        """A control transfer with this answer of the software; the answer that the phone gets"""
        tag = p.do(4, 0, request)
        self.step()
        self.assertEqual(self.r(INTRTX, 2), 1)
        self.assertEqual((self.csr(0, 2), self.csr(0, 8)), (1, 8))
        self.assertEqual(self.take(0, 8), request[:8])
        out = request[8:]
        if stall:
            self.csr(0, 2, 0x60)
        elif reply is None and not out:
            self.csr(0, 2, 0x48)
        else:
            self.csr(0, 2, 0x40)
        if reply is not None:
            exact = len(reply) == struct.unpack_from("<H", request, 6)[0]
            while True:
                part, reply = reply[:64], reply[64:]
                self.put(0, part)
                last = len(part) < 64 or not reply and exact
                self.csr(0, 2, 0x0A if last else 2)
                self.step(1)                            # not long enough for the status stage, too
                self.assertEqual(self.r(INTRTX, 2), 1)
                if last:
                    break
        while out:
            self.step()
            n = self.csr(0, 8)
            self.assertEqual(n, min(64, len(out)))
            self.assertEqual(self.take(0, n), out[:n])
            out = out[n:]
            self.csr(0, 2, 0x40 if out else 0x48)
        self.step()
        self.assertEqual(self.r(INTRTX, 2), 1)
        got = p.answers()
        self.assertEqual([x[:3] for x in got], [(0x82, 0, tag)])
        return got[0][3]


class Registers(Otg):
    def test_reset_values_and_widths(self):
        self.start("low")
        for a, v, size in ((POWER, 0x20, 1), (INTRTXE, 0xFFFF, 2), (INTRRXE, 0xFFFE, 2), (INTRUSBE, 6, 1),
                           (DEVCTL, 0x80, 1), (0x6C, 0x720, 2), (0x78, 0x8CFF, 2), (0x400, 0x40, 4), (0x408, 1, 4),
                           (0x414, 1, 4), (0x1F, 0xDE, 1), (0x62, 3, 1)):
            self.assertEqual(self.r(a, size), v, hex(a))
        self.w(INTRTXE, 0x1234, 2)
        self.w(INTRTXE + 1, 0x56)
        self.assertEqual(self.r(INTRTXE, 2), 0x5634)
        self.w(0x204, 0xF2, 4)
        self.w(0x208, 0x80000013, 4)
        self.assertEqual([self.r(0x204, 4), self.r(0x208, 4)], [0xF2, 0x80000010])
        # an endpoint's registers through INDEX and directly
        self.w(INDEX, 5)
        self.w(0x10, 0x0A00, 2)
        self.w(0x1C, 0x27)
        self.assertEqual([self.csr(5, 0), self.r(0x15C)], [0x0A00, 0x27])
        self.w(0x80 + 8 * 5 + 2, 0x0381, 2)
        self.assertEqual([self.r(0xAA), self.r(0xAB)], [0x81, 3])
        self.w(0x404, 2, 4)                     # SOFTRESET
        self.assertEqual([self.csr(5, 0), self.r(INTRTXE, 2), self.r(0x404, 4)], [0, 0xFFFF, 1])

    def test_phy(self):
        self.start("low")
        self.assertEqual([self.ulpi(i) for i in range(4)], [0] * 4)     # nobody knows the part
        self.assertEqual(self.ulpi(0x04), 0x41)
        self.ulpi(0x05, 0x20)                   # its reset
        self.assertEqual(self.ulpi(0x04), 0x41)
        self.ulpi(0x16, 0xA5)
        self.assertEqual(self.ulpi(0x16), 0xA5)
        self.assertEqual(self.ulpi(0x13), 0x08)     # ID at ground, no VBUS
        self.w(DEVCTL, 1)
        self.assertEqual((self.ulpi(0x13), self.ulpi(0x0A)), (0x06, 0x66))
        self.assertEqual((self.ulpi(0x14), self.ulpi(0x14)), (0x0E, 0))

    def test_id_and_session(self):
        m = self.start("low")
        self.w(DEVCTL, 1)
        self.assertEqual(self.r(DEVCTL), 0x19)      # an A device
        self.step(3000)
        self.assertEqual(self.r(DEVCTL), 0x1D)      # that is the host
        m.qmp("qom-set", path="/machine/otg", property="id-pin", value="high")
        self.assertEqual(self.r(DEVCTL) & 5, 0)
        self.w(DEVCTL, 1)
        self.assertEqual(self.r(DEVCTL), 0x81)      # a B device without VBUS: it asks for a session
        self.step(110000)
        self.assertEqual(self.r(DEVCTL), 0x80)      # nobody answers
        m.qmp("qom-set", path="/machine/otg", property="id-pin", value="open")
        self.w(DEVCTL, 1)
        self.assertEqual(self.r(DEVCTL) & 0x80, 0)  # an open pin counts as low without the PHY's pull-up
        self.w(DEVCTL, 0)
        self.ulpi(0x0B, 1)
        self.w(DEVCTL, 1)
        self.assertEqual(self.r(DEVCTL) & 0x80, 0x80)
        self.assertIn("desc", m.qmp("qom-set", path="/machine/otg", property="id-pin", value="x"))

    def test_force_host(self):
        self.start("high")
        self.w(TESTMODE, 0x80)
        self.w(DEVCTL, 1)
        self.step(3000)
        self.assertEqual(self.r(DEVCTL) & 4, 4)

    def test_vbus_error(self):
        self.start("low")
        self.w(INTRUSBE, 0x80)
        self.w(DEVCTL, 1)
        self.step(3000)
        self.assertEqual(self.lines(), (0, 0))
        self.ulpi(0x0C, 0x60)                   # clears DrvVbus and DrvVbusExternal
        self.assertEqual(self.lines(), (1, 0))
        self.assertEqual((self.r(INTRUSB), self.r(DEVCTL)), (VBUSERR, 0))
        self.assertEqual(self.lines(), (0, 0))


class Device(Otg):
    def test_connect_and_reset(self):
        self.start()
        p = Phone(self.m)
        self.w(INTRUSBE, 0xF7)
        p.do(1, data=b"\1")
        self.assertEqual(self.r(DEVCTL), 0x99)      # VBUS begins the session by itself
        self.assertEqual(p.answers(), [])           # but only the software connects
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18), tag=7)
        self.assertEqual(p.answers(), [(0x82, 0, 7, bytes([GONE]))])
        self.w(POWER, 0x60)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        self.w(FADDR, 9)
        p.do(3)
        self.assertEqual(self.lines(), (1, 0))
        self.assertEqual((self.r(INTRUSB) & ~SOF, self.r(POWER), self.r(FADDR)), (RESET, 0x70, 0))
        self.w(POWER, 0x20)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\0\0")])
        self.w(POWER, 0x60)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        p.do(2)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\0\0")])
        self.assertEqual((self.r(INTRUSB) & ~SOF, self.r(DEVCTL)), (DISCON, 0x80))

    def test_full_speed(self):
        self.start()
        self.plugged(high=0)
        self.assertEqual(self.r(POWER) & 0x10, 0)

    def test_full_speed_by_choice(self):
        self.start()
        self.plugged(high=1, power=0x40)
        self.assertEqual(self.r(POWER) & 0x10, 0)

    def test_low_id_refuses(self):
        self.start("low")
        p = Phone(self.m)
        self.w(INTRUSBE, 0xFF)
        self.w(POWER, 0x60)
        p.do(1, data=b"\1")
        self.assertEqual(self.r(INTRUSB), SESSREQ)
        self.w(DEVCTL, 1)
        self.step(3000)
        self.assertEqual(p.answers(), [])
        self.assertEqual(self.r(DEVCTL), 0x1D)

    def test_enumeration(self):
        self.start()
        p = self.plugged()
        d = bytes(range(18))
        self.assertEqual(self.control(p, setup(0x80, 6, 0x100, 0, 64), d), bytes([OK]) + d)
        self.assertEqual(self.control(p, setup(0, 5, 12)), bytes([OK]))
        self.w(FADDR, 12)
        d = bytes(random.randrange(256) for _ in range(150))
        self.assertEqual(self.control(p, setup(0x80, 6, 0x200, 0, 255), d), bytes([OK]) + d)
        # exactly as long as asked, and a multiple of 64 that is shorter: an empty packet at the end
        self.assertEqual(self.control(p, setup(0x80, 6, 0x200, 0, 128), d[:128]), bytes([OK]) + d[:128])
        self.assertEqual(self.control(p, setup(0x80, 6, 0x200, 0, 255), d[:128]), bytes([OK]) + d[:128])
        self.assertEqual(self.control(p, setup(0, 9, 1)), bytes([OK]))
        self.assertEqual(self.control(p, setup(0x21, 0x22, 3, 0, 0, d)), bytes([OK]))
        self.assertEqual(self.control(p, setup(0x80, 6, 0x600, 0, 10), stall=True), bytes([STALL]))
        self.assertEqual(self.csr(0, 2), 4)
        self.csr(0, 2, 0)
        self.assertEqual(self.csr(0, 2), 0)

    def test_control_faults(self):
        self.start()
        p = self.plugged()
        # the software sends without DATAEND: the end comes too early for it
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18), tag=1)
        self.step()
        self.csr(0, 2, 0x40)
        self.put(0, b"abc")
        self.csr(0, 2, 2)
        self.step()
        self.step()
        self.assertEqual(p.answers(), [(0x82, 0, 1, b"\0abc")])
        self.assertEqual(self.csr(0, 2), 0x10)          # SETUPEND
        self.csr(0, 2, 0x80)
        self.assertEqual(self.csr(0, 2), 0)
        # the host gives up and begins anew
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18), tag=2)
        self.step()
        p.do(7, tag=2)
        p.do(4, 0, setup(0x80, 6, 0x300, 0, 4), tag=3)
        self.step()
        self.assertEqual(self.csr(0, 2), 0x11)
        self.assertEqual(self.take(0, 8), setup(0x80, 6, 0x300, 0, 4))
        self.assertEqual(p.answers(), [(0x82, 0, 2, bytes([CANCELLED]))])
        self.csr(0, 2, 0xC0)
        self.put(0, b"abcdef")                          # more than asked
        self.csr(0, 2, 0x0A)
        self.step()
        self.step()
        self.assertEqual(p.answers(), [(0x82, 0, 3, bytes([OVERFLOW]) + b"abcd")])
        # DATAEND too early in an OUT transfer: STALL
        p.do(4, 0, setup(0x40, 1, 0, 0, 0, bytes(100)), tag=4)
        self.step()
        self.csr(0, 2, 0x40)
        self.step()
        self.assertEqual(self.csr(0, 8), 64)
        self.csr(0, 2, 0x48)
        self.step()
        self.assertEqual(p.answers(), [(0x82, 0, 4, bytes([STALL]))])
        # the wrong address
        self.csr(0, 2, 0)
        self.r(INTRTX, 2)
        self.control(p, setup(0, 5, 12))
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18), tag=5)
        self.step(10)
        self.assertEqual(p.answers(), [])
        for _ in range(3):
            self.step(4000)
        self.assertEqual(p.answers(), [(0x82, 0, 5, bytes([GONE]))])

    def test_bulk(self):
        self.start()
        p = self.plugged()
        self.fifo(1, 6, 6)
        self.csr(1, 0, 512)
        self.csr(1, 4, 512)
        data = bytes(random.randrange(256) for _ in range(1200))
        tag = p.do(5, 1, data)
        for part in (data[:512], data[512:1024], data[1024:]):
            self.step()
            self.assertEqual(self.r(INTRRX, 2), 2)
            self.assertEqual((self.csr(1, 6), self.csr(1, 8)), (3, len(part)))
            self.assertEqual(self.take(1, len(part)), part)
            self.csr(1, 6, 0)
        self.assertEqual(p.answers(), [(0x83, 1, tag, bytes([OK]))])
        tag = p.do(5, 1, b"")                       # an empty packet is one
        self.step()
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 1, self.csr(1, 8)), (2, 1, 0))
        self.csr(1, 6, 0)
        self.assertEqual(p.answers(), [(0x83, 1, tag, bytes([OK]))])
        # to the phone: NAK until there is something, collected until a short packet
        tag = p.do(6, 0x81, struct.pack("<I", 4096))
        self.step(5000)
        self.assertEqual(p.answers(), [])
        for part in (data[:512], data[512:1024], data[1024:]):
            self.put(1, part)
            self.assertEqual(self.csr(1, 2) & 3, 2)
            self.csr(1, 2, 1)
            self.assertEqual(self.csr(1, 2) & 3, 3)
            self.step()
            self.assertEqual(self.csr(1, 2) & 3, 0)
            self.assertEqual(self.r(INTRTX, 2), 2)
        self.assertEqual(p.answers(), [(0x84, 0x81, tag, bytes([OK]) + data)])
        # as many as asked ends it, too
        tag = p.do(6, 0x81, struct.pack("<I", 512))
        self.put(1, data[:512])
        self.csr(1, 2, 1)
        self.step()
        self.assertEqual(p.answers(), [(0x84, 0x81, tag, bytes([OK]) + data[:512])])
        tag = p.do(6, 0x81, struct.pack("<I", 100))
        self.put(1, data[:512])
        self.csr(1, 2, 1)
        self.step()
        self.assertEqual(p.answers(), [(0x84, 0x81, tag, bytes([OVERFLOW]) + data[:100])])

    def test_stall_cancel_and_order(self):
        self.start()
        p = self.plugged()
        self.fifo(2, 6, 6)
        self.csr(2, 0, 512)
        self.csr(2, 4, 512)
        self.csr(2, 6, 0x20)
        self.csr(2, 2, 0x10)
        a, b = p.do(5, 2, b"x"), p.do(6, 0x82, b"\0\2\0\0")
        self.step()
        self.assertEqual(p.answers(), [(0x83, 2, a, bytes([STALL])), (0x84, 0x82, b, bytes([STALL]))])
        self.assertEqual((self.r(INTRTX, 2), self.r(INTRRX, 2)), (4, 4))
        self.assertEqual((self.csr(2, 6), self.csr(2, 2)), (0x60, 0x30))
        self.csr(2, 6, 0)
        self.csr(2, 2, 0)
        self.assertEqual((self.csr(2, 6), self.csr(2, 2)), (0, 0))
        a, b, c = (p.send(6, 0x82, b"\0\2\0\0") for _ in range(3))
        p.do(7, tag=b)
        self.put(2, b"one")
        self.csr(2, 2, 1)
        self.step()
        self.assertEqual(p.answers(), [(0x84, 0x82, b, bytes([CANCELLED])), (0x84, 0x82, a, b"\0one")])
        p.do(2)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\0\0"), (0x84, 0x82, c, bytes([GONE]))])

    def test_double_buffers(self):
        self.start()
        p = self.plugged()
        self.fifo(3, 6, 6, double=True)
        self.csr(3, 0, 512)
        self.csr(3, 4, 512)
        tag = p.do(5, 3, bytes(512) + b"\1" * 512 + b"\2" * 512)
        self.step()
        self.step()
        self.assertEqual(self.csr(3, 6) & 3, 3)         # full with two
        for i in range(3):
            self.assertEqual(self.r(INTRRX, 2), 8)
            self.assertEqual(self.take(3, 512), bytes([i]) * 512)
            self.csr(3, 6, 0)
            self.step()
        self.assertEqual(self.csr(3, 6), 0)
        self.assertEqual(p.answers(), [(0x83, 3, tag, bytes([OK]))])
        self.put(3, b"a" * 512)
        self.csr(3, 2, 1)
        self.assertEqual((self.csr(3, 2) & 3, self.r(INTRTX, 2)), (2, 8))   # room for a second one at once
        self.put(3, b"b" * 512)
        self.csr(3, 2, 1)
        self.assertEqual((self.csr(3, 2) & 3, self.r(INTRTX, 2)), (3, 0))
        tag = p.do(6, 0x83, struct.pack("<I", 1024))
        self.step()
        self.step()
        self.assertEqual(p.answers(), [(0x84, 0x83, tag, b"\0" + b"a" * 512 + b"b" * 512)])

    def test_dma(self):
        m = self.start()
        p = self.plugged()
        self.fifo(1, 6, 6, double=True)
        self.csr(1, 0, 512)
        self.csr(1, 4, 512)
        data = bytes(random.randrange(256) for _ in range(4096))
        # to the phone, mode 1 with AUTOSET: eight packets without the CPU
        m.store(BUFFER, data)
        self.csr(1, 2, 0xB400)
        self.w(0x208, BUFFER, 4)
        self.w(0x20C, 4096, 4)
        self.w(0x204, 0x1F, 4)
        tag = p.do(6, 0x81, struct.pack("<I", 4096))
        for _ in range(10):
            self.step()
        self.assertEqual(p.answers(), [(0x84, 0x81, tag, b"\0" + data)])
        self.assertEqual(self.lines(), (0, 1))
        self.assertEqual((self.r(0x204, 4) & 1, self.r(0x208, 4), self.r(0x20C, 4)), (0, BUFFER + 4096, 0))
        self.assertEqual((self.r(0x200), self.r(0x200), self.r(INTRTX, 2)), (1, 0, 0))
        # from the phone, mode 1 with AUTOCLEAR: the last, short packet is for the CPU
        self.csr(1, 6, 0xA800)
        self.w(0x218, BUFFER + 0x2000, 4)
        self.w(0x21C, 65536, 4)
        self.w(0x214, 0x1D, 4)
        tag = p.do(5, 1, data[:1300])
        for _ in range(5):
            self.step()
        self.assertEqual(p.answers(), [(0x83, 1, tag, bytes([OK]))])
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 8), self.r(0x21C, 4)), (2, 276, 65536 - 1024))
        self.assertEqual(m.load(BUFFER + 0x2000, 1024), data[:1024])
        self.assertEqual(self.take(1, 276), data[1024:1300])
        self.csr(1, 6, 0)
        self.w(0x214, 0, 4)
        # mode 0: one packet, and the length stays readable
        self.csr(1, 6, 0x2000)
        self.w(0x218, BUFFER + 0x4000, 4)
        self.w(0x21C, 512, 4)
        self.w(0x214, 0x19, 4)
        p.do(5, 1, data[:100])
        self.step()
        self.assertEqual((self.r(INTRRX, 2), self.r(0x200), self.csr(1, 8)), (2, 2, 100))
        self.assertEqual(m.load(BUFFER + 0x4000, 104), data[:100] + bytes(4))
        self.csr(1, 6, 0)
        # mode 0 needs no DMAENAB, and it takes a packet that is there already
        p.do(5, 1, data[200:230])
        self.step()
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 0x2001), (2, 1))
        self.w(0x218, BUFFER + 0x4000, 4)
        self.w(0x21C, 30, 4)
        self.w(0x214, 0x19, 4)
        self.assertEqual((self.r(0x200), self.r(0x21C, 4)), (2, 0))
        self.assertEqual(m.load(BUFFER + 0x4000, 30), data[200:230])
        self.csr(1, 6, 0)
        # where there is no memory
        self.csr(1, 6, 0x2000)
        self.w(0x218, 0x10000000, 4)
        self.w(0x21C, 100, 4)
        self.w(0x214, 0x19, 4)
        p.do(5, 1, data[:100])
        self.step()
        self.assertEqual(self.r(0x214, 4) & 0x101, 0x100)

    def test_suspend_and_wake(self):
        self.start()
        p = self.plugged()
        p.do(8)
        self.assertEqual((self.r(POWER) & 2, self.r(INTRUSB) & ~SOF), (2, SUSPEND))
        self.assertEqual(self.r(POWER) & 2, 0)          # reading INTRUSB clears it
        self.w(POWER, 0x64)
        self.w(POWER, 0x60)
        self.assertEqual(p.answers(), [(0x85, 0, 0, b"")])
        p.do(9)
        self.assertEqual(self.r(INTRUSB) & ~SOF, RESUME)

    def test_frames(self):
        self.start()
        self.plugged()
        self.w(INTRUSBE, SOF)
        a = self.r(FRAME, 2)
        self.r(INTRUSB)
        self.assertEqual(self.lines()[0], 0)
        self.m.step(MS)
        self.assertEqual(self.lines()[0], 1)
        self.assertEqual((self.r(FRAME, 2) - a) & 0x7FF, 1)

    def test_program_leaves_and_comes_back(self):
        self.start()
        p = self.plugged()
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18))
        p.s.close()
        for _ in range(50):
            if not self.r(DEVCTL) & 1:
                break
            time.sleep(.02)
        self.assertEqual((self.r(DEVCTL), self.r(INTRUSB) & DISCON), (0x80, DISCON))
        p = self.plugged()
        self.r(INTRTX, 2)
        self.csr(0, 2, 0x80)
        self.assertEqual(self.control(p, setup(0, 9, 1)), bytes([OK]))

    def test_machine_reset(self):
        self.start()
        p = self.plugged()
        p.do(6, 0x81, b"\0\2\0\0", tag=5)
        self.m.reset()
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\0\0"), (0x84, 0x81, 5, bytes([GONE]))])
        self.assertEqual((self.r(DEVCTL), self.r(POWER)), (0x99, 0x20))     # the cable is still there
        self.w(POWER, 0x60)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])

    def test_broken_messages(self):
        for raw in (struct.pack("<I", 0), struct.pack("<I", 3) + b"abc", struct.pack("<I", 0xFFFFFFFF),
                    struct.pack("<I", 65537) + bytes(70000), struct.pack("<IBBH", 4, 4, 0, 1),
                    struct.pack("<IBBH", 12, 4, 0, 1) + setup(0x40, 1, 0, 0, 5),
                    struct.pack("<IBBH", 8, 6, 0x81, 1) + b"\xff" * 4, struct.pack("<IBBH", 6, 6, 0x81, 1) + b"ab",
                    struct.pack("<IBBH", 5, 5, 0x71, 1) + b"a",
                    b"".join(struct.pack("<IBBHI", 8, 6, 0x81, i, 512) for i in range(300))):
            with self.subTest(raw=raw[:16]):
                self.start()
                p = self.plugged()
                with self.assertRaises((EOFError, ConnectionError, BrokenPipeError)):
                    p.raw(raw)
                    for _ in range(3):
                        p.sync()
                        time.sleep(.05)
                self.assertEqual(self.r(POWER) & 0x40, 0x40)        # the machine lives
                self.plugged()


class HostRole(Otg):
    most = 64                       # bMaxPacketSize0

    def host(self, *args, id="low"):
        m = self.start(id, *args)
        self.w(INTRUSBE, 0xF6)
        self.w(POWER, 0x60)
        self.w(DEVCTL, 1)
        self.step(3000)
        return m

    def bus_reset(self):
        self.w(POWER, 0x68)
        self.step(25000)
        self.w(POWER, 0x60)
        self.step(1000)

    def request(self, request, address=0, length=0):
        """A control transfer to a device; its data, or None after a STALL"""
        self.w(0x80, address)
        self.put(0, request[:8])
        self.csr(0, 2, 0x0A)
        self.step()
        if self.wait0():
            return None
        got, out, most = b"", request[8:], self.most
        while out:
            self.put(0, out[:64])
            self.csr(0, 2, 2)
            out = out[64:]
            if self.wait0():
                return None
        n = struct.unpack_from("<H", request, 6)[0]
        if request[0] & 0x80 and n:
            while True:
                self.csr(0, 2, 0x20)
                if self.wait0():
                    return None
                k = self.csr(0, 8)
                got += self.take(0, k)
                self.csr(0, 2, 0)
                if k < most or len(got) >= n:
                    break
            self.csr(0, 2, 0x42)
        else:
            self.csr(0, 2, 0x60)
        if self.wait0():
            return None
        self.csr(0, 2, 0)
        return got

    def wait0(self):
        for _ in range(100):
            if self.r(INTRTX, 2) & 1:
                v = self.csr(0, 2)
                if v & 0x94:
                    self.csr(0, 2, 0)
                    self.failed = v
                    return True
                return False
            self.m.step(MS // 2)
            time.sleep(.001)
        raise TimeoutError

class Host(HostRole):
    def test_nobody_there(self):
        self.host()
        self.assertEqual((self.r(DEVCTL), self.r(INTRUSB) & ~SOF), (0x1D, 0))

    def test_plug_and_enumerate(self):
        m = self.host()
        self.assertFalse(m.qmp("device_add", driver="usb-kbd", bus="otg.0", port="otg", id="k"))
        self.step(3000)
        self.assertEqual(self.lines()[0], 1)
        self.assertEqual((self.r(INTRUSB) & ~SOF, self.r(DEVCTL)), (CONN, 0x5D))
        self.bus_reset()
        self.assertEqual(self.r(POWER) & 0x10, 0x10)        # high speed
        d = self.request(setup(0x80, 6, 0x100, 0, 18))
        self.assertEqual(d[:2], b"\x12\1")
        self.assertEqual(self.request(setup(0, 5, 3)), b"")
        self.assertEqual(self.request(setup(0x80, 6, 0x100, 0, 18), 3), d)
        self.assertIsNone(self.request(setup(0x80, 6, 0x900, 0, 18), 3))
        self.assertEqual(self.failed & 0x94, 4)             # RXSTALL
        self.assertIsNone(self.request(setup(0x80, 6, 0x100, 0, 18), 9))
        self.assertEqual(self.failed & 0x94, 0x10)          # ERROR: nobody has this address
        self.assertEqual(self.request(setup(0, 9, 1), 3), b"")
        # its interrupt endpoint
        self.fifo(1, 3, 3)
        self.w(0x80 + 8 + 4, 3)
        self.csr(1, 4, 8)
        self.w(0x11C, 0xF1)
        self.w(0x11D, 4)
        self.csr(1, 6, 0x20)
        self.step(20000)
        self.assertEqual(self.r(INTRRX, 2), 0)
        m.qmp("send-key", keys=[{"type": "qcode", "data": "a"}])
        for _ in range(20):
            self.step(1000)
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 0x21, self.csr(1, 8)), (2, 1, 8))
        self.assertEqual(self.take(1, 8), b"\0\0\4\0\0\0\0\0")
        m.qmp("device_del", id="k")
        time.sleep(.2)
        self.step(1000)
        self.assertEqual((self.r(INTRUSB) & ~SOF, self.r(DEVCTL)), (DISCON, 0x1D))

    def stick(self, size=1 << 20):
        path = os.path.join(tempfile.mkdtemp(prefix="otg-"), "stick")
        self.addCleanup(shutil.rmtree, os.path.dirname(path))
        self.content = random.Random(1).randbytes(size)
        with open(path, "wb") as f:
            f.write(self.content)
        self.host("-drive", "if=none,id=s,format=raw,file=" + path, "-device", "usb-storage,drive=s,bus=otg.0,port=otg")
        self.step(3000)
        self.assertEqual(self.r(INTRUSB) & CONN, CONN)
        self.bus_reset()
        self.assertEqual(self.request(setup(0, 5, 3)), b"")
        self.assertEqual(self.request(setup(0, 9, 1), 3), b"")
        self.w(0x80 + 8, 3)
        self.w(0x80 + 12, 3)
        self.w(0x11A, 0xA2 & 0x3F | 0x40)               # bulk OUT to endpoint 2
        self.w(0x11C, 0x61)                             # bulk IN of endpoint 1
        self.fifo(1, 6, 6)
        self.csr(1, 0, 512)
        self.csr(1, 4, 512)

    def rx(self, extra=0):
        self.csr(1, 6, 0x20 | extra)
        for _ in range(300):
            self.step(200)
            if self.r(INTRRX, 2) & 2:
                return self.csr(1, 6)
            time.sleep(.001)
        raise TimeoutError

    def bulk_out(self, data):
        self.put(1, data)
        self.csr(1, 2, 0x2001)
        for _ in range(300):
            self.step(200)
            if self.r(INTRTX, 2) & 2:
                return self.csr(1, 2)
            time.sleep(.001)
        raise TimeoutError

    def command(self, cdb, length):
        self.assertEqual(self.bulk_out(struct.pack("<4sIIBBB", b"USBC", 1, length, 0x80, 0, len(cdb)) +
                                       cdb.ljust(16, b"\0")) & 0x24, 0)

    def status(self):
        self.assertEqual(self.rx() & 0x4C, 0)
        n = self.csr(1, 8)
        s = self.take(1, n)
        self.csr(1, 6, 0)
        self.assertEqual((n, s[:4]), (13, b"USBS"))
        return s[12]

    def ready(self):
        """Test unit ready; the first answer is that the medium is new"""
        for _ in range(3):
            self.command(bytes(6), 0)
            if not self.status():
                return
            self.command(bytes([3, 0, 0, 0, 18, 0]), 18)
            self.rx()
            self.take(1, self.csr(1, 8))
            self.csr(1, 6, 0)
            self.status()
        self.fail("not ready")

    def test_stick(self):
        self.stick()
        self.command(bytes([0x12, 0, 0, 0, 36, 0]), 36)
        self.rx()
        self.assertEqual(self.csr(1, 8), 36)
        self.assertIn(b"QEMU", self.take(1, 36))
        self.csr(1, 6, 0)
        self.assertEqual(self.status(), 0)
        self.ready()
        self.command(struct.pack(">BBIBHB", 0x28, 0, 3, 0, 4, 0), 2048)
        got = b""
        for _ in range(4):
            self.assertEqual(self.rx() & 0x6D, 1)
            self.assertEqual(self.csr(1, 8), 512)
            got += self.take(1, 512)
            self.csr(1, 6, 0)
        self.assertEqual(got, self.content[3 * 512:7 * 512])
        self.assertEqual(self.status(), 0)

    def test_stick_with_dma(self):
        """Mode 1, AUTOREQ and AUTOCLEAR: the whole of a transfer without the CPU; and with joined packets"""
        self.stick()
        self.ready()
        for maxp, fifo in ((512, 6), (512 | 3 << 11, 8)):
            self.fifo(1, 6, fifo)
            self.csr(1, 4, maxp)
            self.command(struct.pack(">BBIBHB", 0x28, 0, 8, 0, 64, 0), 32768)
            self.w(0x218, BUFFER, 4)
            self.w(0x21C, 32768, 4)
            self.w(0x214, 0x1D, 4)
            self.csr(1, 6, 0xE800 | 0x20)
            for _ in range(5000):
                self.step(1)
                if self.lines()[1]:
                    break
                time.sleep(.0001)
            self.assertEqual((self.r(0x200), self.r(0x21C, 4)), (2, 0))
            self.assertEqual(self.m.load(BUFFER, 32768), self.content[4096:4096 + 32768])
            self.assertEqual(self.r(INTRRX, 2), 0)
            # AUTOREQ has asked for one more, which is the status
            for _ in range(20):
                self.step(100)
            self.assertEqual((self.r(INTRRX, 2), self.csr(1, 8)), (2, 13))
            self.assertEqual(self.take(1, 13)[:4], b"USBS")
            self.csr(1, 6, 0)

    def test_stick_stall_and_nak_limit(self):
        self.stick()
        self.assertEqual(self.bulk_out(b"nonsense") & 0x20, 0x20)       # RXSTALL
        self.csr(1, 2, 0)
        self.assertEqual(self.csr(1, 2) & 0x23, 0)
        self.w(0x11D, 4)                                                # 8 ms
        self.csr(1, 6, 0x20)
        n = 0
        while not self.r(INTRRX, 2):
            self.step(1000)
            n += 1
            self.assertLess(n, 100)
        self.assertTrue(self.csr(1, 6) & 0x48)

    def test_nak_limit(self):
        """2^(m-1) frames, at high speed microframes; the keyboard has nothing to say"""
        for power, frame in (0x60, 125), (0x40, 1000):
            self.host("-device", "usb-kbd,bus=otg.0,port=otg")
            self.w(POWER, power | 8)
            self.step(25000)
            self.w(POWER, power)
            self.step(1000)
            self.request(setup(0, 5, 3))
            self.request(setup(0, 9, 1), 3)
            self.fifo(1, 6, 6)
            self.csr(1, 4, 8)
            self.w(0x8C, 3)
            self.w(0x11C, 0x61)
            for m in 5, 10, 13, 16:
                self.w(0x11D, m)
                self.csr(1, 6, 0x20)
                wait = frame << m - 1
                self.step(wait - 1000)
                self.assertEqual(self.csr(1, 6) & 0x6C, 0x20)
                self.step(1000)
                self.step(1000)
                self.step(1000)
                self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 0x4C), (2, 8))
                self.csr(1, 6, 0)

    def test_fast_hub(self):
        m = self.host("-device", "cmc-usb-hub,bus=otg.0,port=otg", "-device", "usb-kbd,bus=otg.0,port=otg.2",
                      "-device", "usb-mouse,usb_version=1,bus=otg.0,port=otg.3")
        self.step(3000)
        self.bus_reset()
        self.assertEqual(self.r(POWER) & 0x10, 0x10)
        d = self.request(setup(0x80, 6, 0x100, 0, 18))
        self.assertEqual((d[4], d[6]), (9, 1))
        self.assertEqual(self.request(setup(0x80, 6, 0x600, 0, 10))[:2], b"\x0a\6")     # device qualifier
        self.request(setup(0, 5, 1))
        self.request(setup(0, 9, 1), 1)
        self.assertEqual(self.request(setup(0xA0, 6, 0x2900, 0, 9), 1)[:3], b"\x09\x29\4")
        for port, status in ((1, 0x100), (2, 0x503), (3, 0x103)):
            self.request(setup(0x23, 3, 4, port), 1)
            self.assertEqual(self.request(setup(0xA3, 0, 0, port, 4), 1)[:2], struct.pack("<H", status))
            if port == 2:
                self.request(setup(0, 5, 2))
        self.assertEqual(self.request(setup(0x80, 6, 0x100, 0, 18), 2)[:2], b"\x12\1")
        m.qmp("qom-set", path="/machine/otg", property="id-pin", value="high")
        p = Phone(m)
        p.do(1, data=b"\1")
        self.step(5000)
        self.assertEqual((p.answers(), self.r(DEVCTL) & 0x19), ([], 0))

    def test_long_answer_as_the_radio_reads_it(self):
        """RXPKTRDY stays set in what the stock driver writes to ask for the next packet"""
        self.host("-device", "usb-kbd,usb_version=1,bus=otg.0,port=otg")
        self.step(3000)
        self.bus_reset()
        self.put(0, setup(0x80, 6, 0x100, 0, 18))
        self.csr(0, 2, 0x0A)
        self.step()
        self.assertFalse(self.wait0())
        got, v = b"", 0xA00
        while len(got) < 18:
            self.csr(0, 2, v | 0x20)
            self.assertFalse(self.wait0())
            v = self.csr(0, 2)
            self.assertEqual(v & 1, 1)
            k = self.csr(0, 8)
            self.assertEqual(k, min(8, 18 - len(got)))
            if not got:                 # one that is not read out yet stays
                self.csr(0, 2, v | 0x20)
                self.step()
                self.assertEqual(self.csr(0, 8), 8)
            got += self.take(0, k)
        self.assertEqual(got[:8], b"\x12\1\0\2\0\0\0\x08")

    def test_the_same_at_both_controllers(self):
        """QEMU stopped at the second one"""
        m = self.host("-drive", "if=none,id=a,format=raw,file=null-co://", "-drive", "if=none,id=b,format=raw,file=null-co://",
                      "-device", "usb-storage,drive=a,bus=ehci.0,port=1", "-device", "usb-storage,drive=b,bus=otg.0,port=otg")
        self.assertEqual(m.hmp("info usb").count("Product"), 2)

    def test_reset_while_it_reads(self):
        self.stick()
        self.ready()
        self.command(struct.pack(">BBIBHB", 0x28, 0, 0, 0, 64, 0), 32768)
        self.csr(1, 6, 0x20)
        self.step(2)
        self.m.reset()
        self.assertEqual((self.r(DEVCTL), self.csr(1, 6)), (0x80, 0))
        self.w(INTRUSBE, 0xF6)
        self.w(POWER, 0x60)
        self.w(DEVCTL, 1)
        self.step(3000)
        self.assertEqual(self.r(INTRUSB) & CONN, CONN)
        self.bus_reset()
        self.assertEqual(self.request(setup(0x80, 6, 0x100, 0, 18))[:2], b"\x12\1")

    def test_hub(self):
        """A stick behind a hub works; the program outside, which wants to be the host, does not get through"""
        m = self.host("-device", "usb-hub,bus=otg.0,port=otg,id=h", "-device", "usb-kbd,bus=otg.0,port=otg.2")
        self.step(3000)
        self.assertEqual(self.r(INTRUSB) & CONN, CONN)
        self.bus_reset()
        self.assertEqual(self.r(POWER) & 0x10, 0)
        self.most = 8
        self.assertEqual(self.request(setup(0x80, 6, 0x100, 0, 18))[4], 9)      # class hub
        self.request(setup(0, 5, 1))
        self.request(setup(0, 9, 1), 1)
        self.request(setup(0x23, 3, 4, 2), 1)       # port 2: reset
        self.assertEqual(self.request(setup(0x80, 6, 0x100, 0, 18))[:2], b"\x12\1")
        m.qmp("qom-set", path="/machine/otg", property="id-pin", value="high")
        self.w(POWER, 0x60)
        p = Phone(m)
        p.do(1, data=b"\1")
        self.step(5000)
        self.assertEqual((p.answers(), self.r(DEVCTL) & 0x19), ([], 0))


class Swap(HostRole):
    """The program outside begins as a device, and the roles change"""
    def phone(self, id="low"):
        self.host(id=id)
        p = Phone(self.m)
        p.do(0x91, data=b"\1\1")
        self.step(3000)
        self.assertEqual(self.r(INTRUSB) & ~SOF, CONN)
        self.w(POWER, 0x68)
        self.step(25000)
        self.w(POWER, 0x60)
        self.assertEqual(p.answers(), [(0x13, 0, 0, b"")])
        return p

    def answer(self, p, kind, status, data=b""):
        for _ in range(100):
            for x in p.answers():
                self.assertEqual(x[0], kind)
                p.do(kind + 0x7E, x[1], bytes([status]) + data, tag=x[2])
                self.step()
                return x[3]
            self.step(500)
        self.fail("nothing asked")

    def begin(self, request, address=0):
        self.w(0x80, address)
        self.put(0, request[:8])
        self.csr(0, 2, 0x0A)
        self.step()

    def test_behind_a_hub(self):
        """The phone is seen as a device, and nothing of it arrives when it turns into the host"""
        self.host("-device", "cmc-usb-hub,bus=otg.0,port=otg")
        p = Phone(self.m)
        p.do(0x91, data=b"\1\1")
        self.assertIn("Port otg.1, Speed 480 Mb/s, Product Program outside", self.m.hmp("info usb"))
        self.w(POWER, 0x62)
        p.do(0x91, data=b"\0\0")
        p.do(1, data=b"\1")
        for id in "low", "high":
            self.m.qmp("qom-set", path="/machine/otg", property="id-pin", value=id)
            self.step(20000)
            self.assertEqual(p.answers(), [])
        self.assertNotIn("Program outside", self.m.hmp("info usb"))

    def test_as_a_device(self):
        p = self.phone()
        self.begin(setup(0x80, 6, 0x100, 0, 18))
        self.assertEqual(self.answer(p, 0x14, OK, bytes(range(18))), setup(0x80, 6, 0x100, 0, 18))
        self.assertFalse(self.wait0())
        self.csr(0, 2, 0x20)
        self.assertFalse(self.wait0())
        self.assertEqual(self.csr(0, 8), 18)
        self.assertEqual(self.take(0, 18), bytes(range(18)))
        self.csr(0, 2, 0)
        self.csr(0, 2, 0x42)
        self.assertFalse(self.wait0())
        self.begin(setup(0, 5, 4))
        self.assertFalse(self.wait0())
        self.csr(0, 2, 0x60)
        self.step()
        self.assertEqual(self.answer(p, 0x14, OK), setup(0, 5, 4))
        self.assertFalse(self.wait0())
        self.csr(0, 2, 0)
        # bulk both ways, cancelled, and gone in the middle
        self.fifo(1, 6, 6)
        for a in 0x88, 0x8C:
            self.w(a, 4)
        self.csr(1, 0, 512)
        self.csr(1, 4, 512)
        self.w(0x11A, 0x62)
        self.w(0x11C, 0x61)
        self.put(1, b"hello")
        self.csr(1, 2, 0x2001)
        self.step()
        self.assertEqual(self.answer(p, 0x15, OK), b"hello")
        self.assertEqual(self.r(INTRTX, 2), 2)
        self.csr(1, 6, 0x20)
        self.step()
        self.assertEqual(self.answer(p, 0x16, OK, b"world"), struct.pack("<I", 512))
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 8)), (2, 5))
        self.assertEqual(self.take(1, 5), b"world")
        self.csr(1, 6, 0)
        self.csr(1, 6, 0x20)
        self.step()
        self.csr(1, 6, 0)
        got = p.answers()
        self.assertEqual([x[0] for x in got], [0x16, 0x17])
        self.assertEqual(got[0][2], got[1][2])
        self.csr(1, 6, 0x20)
        self.step()
        self.r(INTRRX, 2)
        p.do(0x91, data=b"\0\0")
        self.assertEqual(self.r(INTRUSB) & ~SOF, DISCON)
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 0x24), (2, 4))    # three tries without an answer: ERROR

    def test_pulled_in_the_middle(self):
        """Who waits for the device hears of an error, except at an interrupt endpoint, which is not tried again so soon"""
        p = self.phone()
        self.begin(setup(0xC0, 0x53, 0, 0, 4))
        self.assertEqual(p.answers()[0][0], 0x14)
        self.csr(1, 4, 512)
        self.w(0x11C, 0x71)
        self.csr(1, 6, 0x20)
        self.step()
        self.r(INTRTX, 2), self.r(INTRRX, 2)
        p.do(0x91, data=b"\0\0")
        self.assertEqual((self.r(INTRTX, 2), self.csr(0, 2) & 0x1A), (1, 0x10))
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 4), (0, 0))
        self.assertEqual(self.r(INTRUSB) & ~SOF, DISCON)
        p.do(0x91, data=b"\1\1")
        self.step(5000)
        self.assertEqual(self.r(INTRUSB) & ~SOF, CONN)

    def test_two_ends_at_one(self):
        """Two endpoints of the core at the same one of the device. The first is refused; the second waits its turn and asks again"""
        p = self.phone()
        for n in 1, 2:
            self.fifo(n, 6, 6)
            self.csr(n, 4, 512)
            self.w(0x10C + 16 * n, 0x61)
            self.csr(n, 6, 0x20)
        self.step()
        got = p.answers()
        self.assertEqual([x[:2] for x in got], [(0x16, 0x81)])
        p.do(0x94, 0x81, bytes([STALL]), tag=got[0][2])
        self.assertEqual((self.r(INTRRX, 2), self.csr(1, 6) & 0x60, self.csr(2, 6) & 0x60), (2, 0x40, 0x20))
        self.step()
        self.assertEqual(self.answer(p, 0x16, OK, b"x"), struct.pack("<I", 512))
        self.assertEqual((self.r(INTRRX, 2), self.csr(2, 8)), (4, 1))

    def test_hub_taken_away(self):
        """The phone goes with it; what the program says afterwards is of a new one"""
        self.host("-device", "cmc-usb-hub,bus=otg.0,port=otg,id=hub")
        p = Phone(self.m)
        p.do(0x91, data=b"\1\1")
        self.assertEqual(self.m.qmp("device_del", id="hub"), {})
        self.step()
        self.assertNotIn("Program outside", self.m.hmp("info usb"))
        p.do(0x94, 0x81, b"\0abc")
        p.do(0x91, data=b"\1\1")
        self.assertIn("Port otg, Speed 480 Mb/s, Product Program outside", self.m.hmp("info usb"))

    def test_change_with_the_pin(self):
        p = self.phone()
        p.do(0x91, data=b"\0\0")
        self.r(INTRUSB)
        p.do(1, data=b"\1")
        self.step(3000)
        self.assertEqual([x for x in p.answers() if x[0] == 0x81], [])  # the pin says host
        self.m.qmp("qom-set", path="/machine/otg", property="id-pin", value="high")
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        p.do(3)
        self.assertEqual(self.control(p, setup(0, 9, 1)), bytes([OK]))

    def test_change_by_suspend(self):
        """The device leaves a suspended bus: the core gives the role away although the pin is low, and takes it back"""
        p = self.phone()
        self.w(POWER, 0x62)
        self.assertEqual(self.r(POWER) & 2, 2)
        p.do(0x91, data=b"\0\0")
        self.assertEqual((self.r(INTRUSB) & ~SOF, self.r(DEVCTL)), (DISCON, 0x19))
        self.w(POWER, 0x60)
        p.do(1, data=b"\1")
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        p.do(3)
        self.assertEqual(self.r(INTRUSB) & ~SOF, RESET)
        self.assertEqual(self.control(p, setup(0, 9, 1)), bytes([OK]))
        p.do(2)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\0\0")])
        self.assertEqual(self.r(INTRUSB) & ~SOF, DISCON)
        self.step(3000)
        self.assertEqual(self.r(DEVCTL), 0x1D)


class Snapshot(Otg):
    """The controller describes its state, but most of the machine does not, so QEMU refuses snapshots. To restore one all
    the same, CMC_QEMU_SNAPSHOT names a QEMU that was compiled with -DCMC_TEST_SNAPSHOT. Memory is not part of it"""
    def setUp(self):
        self.other = os.environ.get("CMC_QEMU_SNAPSHOT")
        if not self.other and "refuses" not in self.id():
            self.skipTest("needs CMC_QEMU_SNAPSHOT")
        if self.other and "refuses" not in self.id():
            before, cmc.QEMU = cmc.QEMU, self.other
            self.addCleanup(setattr, cmc, "QEMU", before)

    def move(self):
        path = self.m.path("state")
        self.assertEqual(self.m.qmp("xen-save-devices-state", filename=path, live=True), {})
        self.start("high", "-global", "migration.send-configuration=off", "-incoming", "defer")
        p = Phone(self.m)
        p.do(1, data=b"\1")
        self.assertEqual(self.m.qmp("migrate-incoming", uri="file:" + path), {})
        for _ in range(100):
            if self.m.qmp("query-status")["running"]:
                return p
            time.sleep(.02)
        self.fail(self.m.qmp("query-migrate"))

    def test_device_role(self):
        self.start()
        p = self.plugged()
        self.fifo(1, 6, 6, double=True)
        self.csr(1, 0, 512)
        self.csr(1, 4, 512)
        p.do(5, 1, b"a" * 512 + b"b" * 100)
        self.step()
        self.step()
        self.assertEqual(self.take(1, 4), b"aaaa")
        self.put(1, b"xyz")
        self.csr(1, 2, 1)
        self.w(0x208, BUFFER, 4)
        self.w(0x204, 0x1E, 4)
        self.ulpi(0x16, 0x5A)
        self.w(INDEX, 1)
        places = [POWER, DEVCTL, 0xB, 0xE, 0x20A, 0x204] + list(range(0x62, 0x68)) + list(range(0x110, 0x11A))
        before = [self.r(a) for a in places]
        p = self.move()
        self.assertEqual([self.r(a) for a in places], before)
        self.assertEqual((self.ulpi(0x16), self.lines()), (0x5A, (0, 0)))
        self.assertEqual(self.take(1, 508), b"a" * 508)
        self.csr(1, 6, 0)
        self.assertEqual(self.take(1, 100), b"b" * 100)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        tag = p.do(6, 0x81, b"\0\2\0\0")
        self.step()
        self.assertEqual(p.answers(), [(0x84, 0x81, tag, b"\0xyz")])

    def test_control_transfer_is_lost(self):
        self.start()
        p = self.plugged()
        p.do(4, 0, setup(0x80, 6, 0x100, 0, 18))
        self.step()
        p = self.move()
        self.assertEqual(self.csr(0, 2), 0x11)          # SETUPEND
        self.csr(0, 2, 0xC0)
        self.r(INTRTX, 2)
        self.assertEqual(p.answers(), [(0x81, 0, 0, b"\1\1")])
        self.assertEqual(self.control(p, setup(0, 9, 1)), bytes([OK]))

    def test_cable_gone_meanwhile(self):
        self.start()
        self.plugged()
        self.m.qmp("stop")
        path = self.m.path("state")
        self.assertEqual(self.m.qmp("xen-save-devices-state", filename=path, live=False), {})
        self.start("high", "-global", "migration.send-configuration=off", "-incoming", "file:" + path)
        for _ in range(100):
            if self.m.qmp("query-status")["running"]:
                break
            time.sleep(.02)
        self.assertEqual((self.r(DEVCTL), self.r(INTRUSB) & DISCON), (0x80, DISCON))

    def test_savevm_still_refuses(self):
        m = self.start()
        self.assertIn("rror", m.hmp("savevm x"))


class Nonsense(Otg):
    """Random writes to the registers with something at the cable: QEMU has to live"""
    def nonsense(self, seed, p=None):
        g = random.Random(seed)
        # half of them begin with a bus that works
        if seed & 2:
            self.w(DEVCTL, 1)
            self.step(3000)
            self.w(POWER, 0x68)
            self.w(POWER, 0x60)
            if p:
                p.send(1, data=b"\1")
                p.send(3)
            for n in range(1, 4):
                self.fifo(n, g.randrange(8), g.randrange(8), g.random() < .5)
                self.csr(n, 0, 512)
                self.csr(n, 4, 512)
                self.w(0x10A + 16 * n, g.randrange(4) << 4 | g.randrange(3))
                self.w(0x10C + 16 * n, g.randrange(4) << 4 | g.randrange(3))
        spots = [0, 1, 6, 8, 0xA, 0xB, 0xE, 0xF, 0x60, 0x62, 0x63, 0x64, 0x66, 0x74, 0x75, 0x76, 0x200, 0x404]
        for i in range(2500):
            a = g.choice((g.choice(spots), 0x100 + g.randrange(0x100), 0x100 + g.randrange(4) * 16 + g.randrange(16),
                          0x20 + g.randrange(4) * 4, 0x80 + g.randrange(0x80), 0x204 + g.randrange(0x7C),
                          g.randrange(0x1000)))
            size = g.choice((1, 2, 4))
            a &= -size
            v = g.choice((0, 1, 0xFFFFFFFF, g.getrandbits(32), g.getrandbits(16), 512, 0x2001, 0x20, BUFFER))
            if a == 0x404 or a == 0x60 and g.random() < .7:
                v = 1 if g.random() < .9 else v
            if g.random() < .3:
                self.r(a, size)
            else:
                self.w(a, v, size)
            if g.random() < .2:
                self.step(g.choice((1, 50, 3000)))
            if p and g.random() < .1:
                k = g.choice((1, 2, 3, 4, 5, 6, 7, 8, 9, 0x91, 0x92, 0x93, 0x94))
                p.send(k, g.randrange(4) | (0x80 if k == 6 else 0),
                       {4: setup(0x80, 6, 0x100, 0, 64), 6: struct.pack("<I", g.randrange(65000)),
                        5: g.randbytes(g.randrange(2000))}.get(k, bytes([g.randrange(2), 1])), tag=g.randrange(9))
        self.assertEqual(self.m.read(OTG + 0x400), 0x40)

    def test_device_role(self):
        for seed in range(4):
            self.start(("high", "low")[seed & 1])
            self.nonsense(seed, Phone(self.m))

    def test_host_role(self):
        for seed in range(10, 14):
            self.start("low", "-device", "usb-hub,bus=otg.0,port=otg", "-device", "usb-kbd,bus=otg.0",
                       "-device", "usb-audio,bus=otg.0"
                       ) if seed & 1 else self.start("low", "-drive", "if=none,id=s,file=null-co://,format=raw",
                                                     "-device", "usb-storage,drive=s,bus=otg.0,port=otg")
            self.nonsense(seed)

    def test_messages(self):
        g = random.Random(5)
        self.start()
        for _ in range(30):
            p = Phone(self.m)
            try:
                p.send(1, data=b"\1")
                self.w(POWER, 0x60)
                p.send(3)
                for _ in range(20):
                    p.send(g.randrange(256), g.randrange(256), g.randbytes(g.randrange(40)))
                    self.step(100)
                p.raw(g.randbytes(300))
            except OSError:
                pass
            p.s.close()
        time.sleep(.2)
        self.plugged()


if __name__ == "__main__":
    unittest.main()
