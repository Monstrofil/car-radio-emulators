#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The stand-in iPhone with a USB cable: what stand_in_iphone.py does, but by the cable alone, as with a real radio.

It is plugged in as an ordinary device, is asked to change roles, comes back as the USB host, looks at what the radio is,
switches the network card on, and speaks IPv6, TCP, UDP and Bonjour over it. All of that is in this file, in user space, and
shares no code with the receiver: so what they agree on they agree on by the documents (USB 2.0, CDC 1.2, NCM 1.0, RFC 4291,
4861, 8200, 9293, 6762, 6763). About an iPhone it says no more than stand_in_iphone.py does.

Usage: iphone_usb.py SOCKET --trust TEST.PEM [--no-change] [--state FILE] [--video FILE.h264] [--sound FILE.raw]
The socket is that of usb_wire.c, or QEMU's. The messages on it: usb_wire.c."""
import collections
import os
import random
import socket
import struct
import sys
import threading
import time

sys.dont_write_bytecode = True
import stand_in_iphone as phone
from stand_in_iphone import Wrong, need

ATTACH, DETACH, RESET, SETUP, OUT, IN, CANCEL, SUSPEND, RESUME, SWAPPED = 1, 2, 3, 4, 5, 6, 7, 8, 9, 0x10
PULL, DID_SETUP, DID_OUT, DID_IN = 0x81, 0x82, 0x83, 0x84
DONE, STALLED, GONE, CANCELLED, TOO_MUCH = range(5)


class Stall(Wrong):
    pass


class Unplugged(EOFError):
    pass


def ipod():
    """The configurations of a phone that is also an iPod for a radio, by the documents of the USB classes: a camera (Still Image), and
    sound with control (Audio 1.0) and HID. That an iPhone has these kinds is known from what drivers look for (Linux, usbmuxd);
    the numbers are ours. Only a radio's choice of its driver can be tried with them: nobody answers its iPod messages"""
    def interface(number, other, ends, *kind):
        return bytes([9, 4, number, other, ends, *kind, 0])

    def configuration(number, count, body):
        return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), count, number, 0, 0xc0, 250) + body
    camera = interface(0, 0, 3, 6, 1, 1) + b"".join(struct.pack("<BBBBHB", 7, 5, *e) for e in ((0x81, 2, 512, 0), (1, 2, 512, 0), (0x82, 3, 64, 10)))
    units = bytes([12, 0x24, 2, 1, 1, 2, 0, 2, 3, 0, 0, 0, 9, 0x24, 3, 2, 1, 1, 0, 1, 0])      # a line in, and USB out
    control = bytes([9, 0x24, 1, 0, 1, 9 + len(units), 0, 1, 1]) + units
    stream = bytes([7, 0x24, 1, 2, 1, 1, 0, 14, 0x24, 2, 1, 2, 2, 16, 2]) + (44100).to_bytes(3, "little") + (48000).to_bytes(3, "little")
    stream += bytes([9, 5, 0x83, 1, 192, 0, 4, 0, 0, 7, 0x25, 1, 1, 0, 0, 0])
    hid = struct.pack("<BBHBBBH", 9, 0x21, 0x111, 0, 1, 0x22, len(REPORT)) + struct.pack("<BBBBHB", 7, 5, 0x84, 3, 64, 4)
    sound = interface(0, 0, 0, 1, 1, 0) + control + interface(1, 0, 0, 1, 2, 0) + interface(1, 1, 1, 1, 2, 0) + stream + interface(2, 0, 1, 3, 0, 0) + hid
    return configuration(1, 1, camera), configuration(2, 3, sound)


REPORT = bytes([6, 0, 0xff, 9, 1, 0xa1, 1, 0x15, 0, 0x26, 0xff, 0, 0x75, 8, 0x95, 63, 0x85, 1, 9, 1, 0x81, 2, 0x85, 2, 9, 1, 0x91, 2, 0xc0])     # made up


class Cable:
    """The socket, and the phone's USB port in both roles. @mood: how it takes the wish to change roles, one of MOODS.
    @stage: called with the name of each step; it may raise, or close the cable. @ipod: it has the interfaces of one, see
    ipod(). @leave: seconds from its yes until it is off the
    bus; what an iPhone takes is not known"""
    MOODS = "willing", "cannot", "dumb", "refuses", "stays", "vanishes", "stick"

    def __init__(self, path, mood="willing", stage=lambda name: None, high=True, delay=0, leave=0.02, ipod=False):
        self.ipod = ipod
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(10)                    # another phone may still be plugged in
        self.sock.connect(path)
        self.sock.settimeout(None)
        self.mood, self.stage, self.high, self.delay, self.leave = mood, stage, high, delay, leave
        self.packet = 512 if high else 64
        self.lock = threading.Condition()
        self.tag = 0
        self.wanted = {}                            # (kind, tag): function(status, data)
        self.asked = []                             # requests to us as a device
        self.pulled = False                         # the radio is a device on our bus
        self.closed = False
        self.left = threading.Event()               # we are off the radio's bus
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def send(self, kind, endpoint=0, tag=0, data=b""):
        with self.lock:
            try:
                self.sock.sendall(struct.pack("<IBBH", len(data) + 4, kind, endpoint, tag) + data)
            except OSError:
                raise Unplugged("the cable is gone")

    def read(self):
        got = b""
        try:
            while True:
                more = self.sock.recv(1 << 18)
                if not more:
                    break
                got += more
                at = 0
                while len(got) - at >= 4:
                    size = struct.unpack_from("<I", got, at)[0]
                    if len(got) - at - 4 < size:
                        break
                    kind, endpoint, tag = struct.unpack_from("<BBH", got, at + 4)
                    self.take(kind, endpoint, tag, got[at + 8:at + 4 + size])
                    at += 4 + size
                got = got[at:]
        except (OSError, Unplugged):
            pass
        self.close()

    def close(self):
        """Pulls the plug"""
        with self.lock:
            waiting = list(self.wanted.values())
            self.wanted.clear()
            self.closed, self.pulled = True, False
            self.lock.notify_all()
        for f in waiting:
            f(GONE, b"")
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()

    def take(self, kind, endpoint, tag, data):
        if kind == PULL:
            with self.lock:
                self.pulled = bool(data[0])
                if self.pulled:                     # the emulator says it again if the reset ends at full speed
                    self.packet = 512 if data[1] else 64
                self.lock.notify_all()
        elif kind in (DID_SETUP, DID_OUT, DID_IN):
            with self.lock:
                f = self.wanted.pop((kind, tag), None)
            if f:
                f(data[0], data[1:])
        elif kind == SWAPPED | SETUP:
            status, back = self.answer(data)
            self.send(SWAPPED | DID_SETUP, 0, tag, bytes([status]) + back)
            if data[:4] == b"\x40\x51\1\0" and status == DONE and self.mood != "stays":
                threading.Timer(self.leave, self.go).start() if self.leave else self.go()
        elif kind in (SWAPPED | OUT, SWAPPED | CANCEL):
            self.send(kind + DID_SETUP - SETUP if kind == SWAPPED | OUT else SWAPPED | DID_IN, endpoint, tag, bytes([DONE if kind == SWAPPED | OUT else CANCELLED]))

    def go(self):
        try:
            self.stage("asked to change")
            self.send(SWAPPED | PULL, 0, 0, b"\0\1")
        except Unplugged:
            pass
        self.left.set()

    # -- as an ordinary device

    def plug(self):
        self.send(SWAPPED | PULL, 0, 0, b"\1\1")
        self.stage("plugged in")

    def answer(self, setup):
        """(status, data) for a request of the radio while it is the host"""
        kind, request, value, index, length = struct.unpack("<BBHHH", setup)
        self.asked.append(setup.hex())
        vendor = 0x0951 if self.mood == "stick" else 0x05ac
        if (kind, request, value) == (0x80, 6, 0x100):
            return DONE, struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x200, 0, 0, 0, 64, vendor, 0x12a8, 0x100, 0, 0, 0, 2 if self.ipod else 1)[:length]
        if (kind, request) in ((0, 5), (0, 9)):
            return DONE, b""
        if self.ipod and (kind, request, value & 0xfffe) == (0x80, 6, 0x200):
            return DONE, ipod()[value & 1][:length]
        if self.ipod and (kind, request, value) == (0x81, 6, 0x2200):
            return DONE, REPORT[:length]
        if self.ipod and (kind, request) in ((1, 11), (0x21, 10)):      # another setting of an interface; HID without repetition
            return DONE, b""
        if (kind, request, value) == (0x80, 6, 0x200):  # one interface that says nothing; an iPhone has more
            return DONE, (struct.pack("<BBHBBBBB", 9, 2, 32, 1, 1, 0, 0xc0, 250) + struct.pack("<BBBBBBBBB", 9, 4, 0, 0, 2, 0xff, 0, 0, 0) +
                          struct.pack("<BBBBHB", 7, 5, 0x81, 2, 512, 0) + struct.pack("<BBBBHB", 7, 5, 0x01, 2, 512, 0))[:length]
        if (kind, request, value, index, length) == (0xc0, 0x53, 0, 0, 4):
            self.stage("asked for CarPlay")
            return (STALLED, b"") if self.mood == "dumb" else (DONE, b"\0\0\0\0" if self.mood == "cannot" else b"\1\0\0\0")
        if (kind, request, length) == (0x40, 0x40, 0):
            return DONE, b""
        if (kind, request, value) == (0x40, 0x51, 1):
            return (STALLED if self.mood == "refuses" else DONE), b""
        return STALLED, b""

    # -- as the host

    def transfer(self, kind, endpoint, data, done):
        """@done(status, data) comes from the reader's thread. The tag, for cancel()"""
        with self.lock:
            if self.closed:
                raise Unplugged("the cable is gone")
            self.tag = self.tag % 0xffff + 1
            tag = self.tag
            self.wanted[kind + DID_SETUP - SETUP, tag] = done
        self.send(kind, endpoint, tag, data)
        return tag

    def wait(self, kind, endpoint, data, timeout=5):
        if self.delay:
            time.sleep(self.delay)
        event, got = threading.Event(), []
        self.transfer(kind, endpoint, data, lambda *a: got.append(a) or event.set())
        need(event.wait(timeout), "no answer to a transfer of kind %d at %02x" % (kind, endpoint))
        status, back = got[0]
        if status == STALLED:
            raise Stall("refused: kind %d at %02x, %s" % (kind, endpoint, data[:8].hex()))
        need(status != TOO_MUCH, "more than we asked for: kind %d at %02x" % (kind, endpoint))
        if status != DONE:
            raise Unplugged("the radio is off the bus")
        return back

    def request(self, kind, request, value=0, index=0, length=0, data=b""):
        setup = struct.pack("<BBHHH", kind, request, value, index, length or len(data))
        got = self.wait(SETUP, 0, setup + data)
        need(len(got) <= length, "%d bytes for %d" % (len(got), length))
        return got

    def out(self, endpoint, data, end=True):
        """One transfer; @end: an empty packet, or none is needed"""
        self.wait(OUT, endpoint, data)
        if end and data and len(data) % self.packet == 0:
            self.wait(OUT, endpoint, b"")

    def attach(self, timeout=5):
        """Becomes the host; the radio appears"""
        self.send(ATTACH, 0, 0, bytes([self.high]))
        self.stage("attached")
        with self.lock:
            need(self.lock.wait_for(lambda: self.pulled or self.closed, timeout), "the radio does not appear as a device")
        if self.closed:
            raise Unplugged("the cable is gone")
        self.send(RESET)
        self.stage("reset")

    def change(self, timeout=10):
        """From plugging in to the host"""
        self.plug()
        need(self.left.wait(timeout), "the radio does not ask for the change of roles")
        asked = [a[:4] for a in self.asked if a[0] in "4c"]     # besides, the radio may look at us as often as it likes
        need(asked == ["c053", "4040", "4051"], "requests: %r" % self.asked)
        if self.mood == "vanishes":
            return False
        time.sleep(0.05)
        self.stage("off the bus")
        self.attach()
        return True


# ---- what the radio is ----

def descriptors(data):
    out = []
    while data:
        need(len(data) >= 2 and 2 <= data[0] <= len(data), "a descriptor is cut off")
        out.append(data[:data[0]])
        data = data[data[0]:]
    return out


class Radio:
    """The radio as a USB device, looked at strictly and switched on"""
    CARD_BLOCK = 12288                              # as recorded from iPhones

    def __init__(self, cable):
        self.cable = c = cable
        d = c.request(0x80, 6, 0x100, 0, 8)
        need(len(d) == 8 and d[:2] == b"\x12\1" and d[7] == 64, "the device descriptor begins with %s" % d.hex())
        c.request(0, 5, 7)
        time.sleep(0.01)                            # USB 2.0, 9.2.6.3: a device needs 2 ms to take its address
        d = c.request(0x80, 6, 0x100, 0, 18)
        need(len(d) == 18 and d[4:7] == b"\xef\2\1" and d[17] == 1, "the device descriptor: %s" % d.hex())
        self.numbers = struct.unpack("<HH", d[8:12])
        self.texts = [self.text(i) for i in d[14:17]]
        size = struct.unpack("<H", c.request(0x80, 6, 0x200, 0, 9)[2:4])[0]
        whole = c.request(0x80, 6, 0x200, 0, size)
        need(len(whole) == size and c.request(0x80, 6, 0x200, 0, 4096) == whole, "the configuration has %d bytes, not %d" % (len(whole), size))
        need(c.request(0x80, 6, 0x600, 0, 10)[:2] == b"\x0a\6", "no device qualifier")
        c.stage("looked at")
        self.look(descriptors(whole))
        c.request(0, 9, self.configuration)
        need(c.request(0x80, 8, 0, 0, 1) == bytes([self.configuration]), "the configuration was not taken")
        c.stage("configured")

    def text(self, i):
        d = self.cable.request(0x80, 6, 0x300 + i, 0x409, 255)
        need(i and len(d) == d[0] and d[1] == 3, "text %d: %s" % (i, d.hex()))
        return d[2:].decode("utf-16le")

    def look(self, parts):
        c = parts[0]
        need(c[:2] == b"\x09\2" and c[4] == 3 and c[7] & 0x80, "the configuration: %s" % c.hex())
        self.configuration = c[5]
        interfaces, group, now = {}, None, None
        for p in parts[1:]:
            if p[1] == 11:
                group = p
            elif p[1] == 4:
                now = (p[2], p[3])
                need(now not in interfaces, "interface %d.%d twice" % now)
                interfaces[now] = dict(kind=tuple(p[5:8]), count=p[4], ends=[], cdc={})
            elif p[1] == 5:
                interfaces[now]["ends"].append((p[2], p[3], struct.unpack("<H", p[4:6])[0]))
            elif p[1] == 0x24:
                interfaces[now]["cdc"][p[2]] = p[3:]
            else:
                raise Wrong("a descriptor of kind %d" % p[1])
        need(all(len(i["ends"]) == i["count"] for i in interfaces.values()), "numbers of endpoints")
        ends = [e[0] for i in interfaces.values() for e in i["ends"]]
        need(len(set(ends)) == len(ends), "an endpoint twice")
        self.iap2 = self.pair(self.one(interfaces, (0xff, 0xf0, 0))[1])
        (control, _), i = self.one(interfaces, (2, 0xd, 0))
        need(group and group[2:7] == bytes([control, 2, 2, 0xd, 0]), "no group of the network card's interfaces")
        need(set(i["cdc"]) == {0, 6, 15, 26} and len(i["ends"]) == 1 and i["ends"][0][0] & 0x80 and i["ends"][0][1] == 3, "the card's control")
        self.note, self.control = i["ends"][0][0], control
        need(i["cdc"][6][0] == control and i["cdc"][26][:2] == b"\0\1", "union or NCM descriptor")
        self.data = i["cdc"][6][1]
        mac = self.text(i["cdc"][15][0])
        need(len(mac) == 12, "the card's address: %r" % mac)
        self.mac = bytes.fromhex(mac)
        need(not self.mac[0] & 1 and struct.unpack("<H", i["cdc"][15][5:7])[0] == 1514, "the Ethernet descriptor")
        need(interfaces[self.data, 0]["count"] == 0 and interfaces[self.data, 1]["kind"] == (10, 0, 1), "the card's data")
        self.net = self.pair(interfaces[self.data, 1])

    @staticmethod
    def one(interfaces, kind):
        found = [(n, i) for n, i in interfaces.items() if i["kind"] == kind]
        need(len(found) == 1, "%d interfaces of kind %r" % (len(found), kind))
        return found[0]

    def pair(self, i):
        got = {e[0] >> 7: e for e in i["ends"]}
        need(len(i["ends"]) == 2 and set(got) == {0, 1} and all(e[1:] == (2, self.cable.packet) for e in got.values()), "bulk endpoints %r" % i["ends"])
        return got[1][0], got[0][0]

    def card_on(self):
        c = self.cable
        p = c.request(0xa1, 0x80, 0, self.control, 28)
        need(len(p) == 28, "the card's numbers: %s" % p.hex())
        (size, formats, self.in_max, *_), rest = struct.unpack("<HHI", p[:8]), p[8:]
        self.out_max, self.divisor, self.remainder, self.align, self.most = struct.unpack("<IHHHH", p[16:28])
        need(size == 28 and formats & 1 and self.in_max >= 2048 and self.out_max >= 2048 and self.align >= 4, "the card's numbers: %s" % p.hex())
        c.request(0x21, 0x86, 0, self.control, 0, struct.pack("<I", min(self.CARD_BLOCK, self.in_max)))
        c.request(0x21, 0x84, 0, self.control)
        c.request(1, 11, 1, self.data)
        notes = [c.wait(IN, self.note, struct.pack("<I", 16)) for _ in range(2)]
        need(notes[0][:2] == b"\xa1\x2a" and notes[1] == bytes([0xa1, 0, 1, 0, self.control, 0, 0, 0]), "the card's notes: %r" % notes)
        c.stage("network card on")

    def card_off(self):
        self.cable.request(1, 11, 0, self.data)


class Stream:
    """Reads an endpoint all the time, with some requests under way, and gives what comes to @take"""

    def __init__(self, cable, endpoint, size, take, depth=2):
        self.cable, self.endpoint, self.size, self.take, self.over = cable, endpoint, struct.pack("<I", size), take, False
        self.line = collections.deque()
        self.event = threading.Condition()
        threading.Thread(target=self.work, daemon=True).start()
        for _ in range(depth):
            self.ask()

    def ask(self):
        self.cable.transfer(IN, self.endpoint, self.size, self.came)

    def came(self, status, data):
        with self.event:
            self.line.append((status, data))
            self.event.notify()

    def work(self):
        while True:
            with self.event:
                while not self.line:
                    self.event.wait()
                status, data = self.line.popleft()
            if status != DONE:
                break
            if self.cable.delay:
                time.sleep(self.cable.delay)
            try:
                self.ask()
            except Unplugged:
                break
            self.take(data)
        if not self.over:
            self.over = True
            self.take(None)


class Pipe:
    """iAP2's pipe pair, like a socket"""

    def __init__(self, cable, pair):
        self.cable, self.to = cable, pair[1]
        self.buffer, self.over, self.timeout = b"", False, None
        self.event = threading.Condition()
        Stream(cable, pair[0], 4096, self.came)

    def came(self, data):
        with self.event:
            if data is None:
                self.over = True
            else:
                self.buffer += data
            self.event.notify_all()

    def settimeout(self, seconds):
        self.timeout = seconds

    def sendall(self, data):
        self.cable.out(self.to, data)

    def recv(self, most):
        with self.event:
            if not self.event.wait_for(lambda: self.buffer or self.over, self.timeout):
                raise socket.timeout()
            got, self.buffer = self.buffer[:most], self.buffer[most:]
            return got

    def close(self):
        self.cable.close()


# ---- Ethernet frames in blocks ----

def block(frames, number, align=4):
    """The table is in front, other than in the radio's blocks"""
    table = 8 + 4 * (len(frames) + 1)
    at, entries, body = 12 + table, b"", b""
    at += -at % align
    body = bytes(at - 12 - table)
    for f in frames:
        entries += struct.pack("<HH", 12 + table + len(body), len(f))
        body += f + bytes(-len(f) % align)
    whole = 12 + table + len(body)
    return struct.pack("<4sHHHH", b"NCMH", 12, number & 0xffff, whole, 12) + struct.pack("<4sHH", b"NCM0", table, 0) + entries + bytes(4) + body


def unblock(b):
    sign, size, number, whole, at = struct.unpack("<4sHHHH", b[:12])
    need(sign == b"NCMH" and size == 12 and whole == len(b), "a block's header: %s, %d bytes" % (b[:12].hex(), len(b)))
    frames = []
    while at:
        need(at % 4 == 0 and at + 16 <= whole, "a table at %d" % at)
        sign, size, after = struct.unpack("<4sHH", b[at:at + 8])
        need(sign == b"NCM0" and size % 4 == 0 and at + size <= whole, "a table: %s" % b[at:at + 8].hex())
        entries = [struct.unpack("<HH", b[i:i + 4]) for i in range(at + 8, at + size, 4)]
        need(entries[-1] == (0, 0), "a table without end")
        for where, n in entries[:-1]:
            need(where % 4 == 0 and 14 <= n <= 1514 and where + n <= whole, "a frame at %d with %d bytes" % (where, n))
            frames.append(b[where:where + n])
        at = after
    need(frames, "an empty block")
    return number, frames


# ---- IPv6 ----

LINK, NAMES = bytes.fromhex("fe80") + bytes(14), bytes.fromhex("ff02" + "00" * 13 + "fb")
EVERYBODY = bytes.fromhex("ff02" + "00" * 13 + "01")


def checksum(data):
    data += bytes(len(data) & 1)
    s = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return ~s & 0xffff


def text6(a):
    return socket.inet_ntop(socket.AF_INET6, a)


class Net:
    """The phone's network on the cable. @faults: chances of "lose", "twice" and "late" for each packet, both ways"""

    def __init__(self, radio, faults=None, seed=1):
        self.radio, self.cable, self.faults, self.random = radio, radio.cable, faults or {}, random.Random(seed)
        self.mac, m = radio.mac, radio.mac
        self.address = LINK[:8] + bytes([m[0] ^ 2]) + m[1:3] + b"\xff\xfe" + m[3:6]
        self.lock = threading.RLock()
        self.peers = {}                             # address: MAC
        self.waiting = {}                           # packets for one whose MAC is not known yet
        self.udps, self.tcps, self.listeners = {}, {}, {}
        self.wrong = []                             # what the radio sent that it must not
        self.counts = collections.Counter()
        self.held = []                              # late packets: (time, function, arguments)
        self.over = False
        self.out_line, self.out_event, self.number = collections.deque(), threading.Condition(), 0
        self.host = None                            # the radio's address, by Bonjour
        threading.Thread(target=self.sender, daemon=True).start()
        threading.Thread(target=self.ticker, daemon=True).start()
        self.stream = Stream(self.cable, radio.net[0], radio.CARD_BLOCK, self.came)
        self.icmp(bytes(16), EVERYBODY[:11] + b"\1\xff" + self.address[13:], 135, bytes(4) + self.address, 255)  # is it free?
        self.icmp(self.address, EVERYBODY, 136, b"\x20\0\0\0" + self.address + b"\2\1" + self.mac, 255)
        self.names = Names(self)

    # -- frames

    def sender(self):
        while True:
            with self.out_event:
                while not self.out_line and not self.over:
                    self.out_event.wait()
                if self.over:
                    return
                frames, size = [], 300
                while self.out_line and len(frames) < 40 and size + len(self.out_line[0]) + 8 < min(self.radio.out_max, self.radio.CARD_BLOCK):
                    size += len(self.out_line[0]) + 8
                    frames.append(self.out_line.popleft())
                self.out_event.notify_all()
            b = block(frames, self.number)
            self.number += 1
            try:
                if len(b) % self.cable.packet == 0 and self.number & 1:
                    self.cable.out(self.radio.net[1], b + b"\0", False)     # a byte more is as good as an empty packet
                else:
                    self.cable.out(self.radio.net[1], b)
            except (Wrong, EOFError):
                return

    def frame(self, data):
        with self.out_event:
            if len(self.out_line) < 2000:           # else dropped, as by any card
                self.out_line.append(data)
                self.out_event.notify_all()

    def with_faults(self, f, *a):
        if self.random.random() < self.faults.get("lose", 0):
            self.counts["lost"] += 1
            return
        if self.random.random() < self.faults.get("twice", 0):
            self.counts["twice"] += 1
            f(*a)
        if self.random.random() < self.faults.get("late", 0):
            self.counts["late"] += 1
            with self.lock:
                self.held.append((time.monotonic() + self.random.random() * 0.05, f, a))
            return
        f(*a)

    def came(self, data):
        if data is None:
            self.over = True
            with self.out_event:
                self.out_event.notify_all()
            with self.lock:
                for s in list(self.tcps.values()) + list(self.udps.values()):
                    s.end("the network is gone")
            return
        try:
            number, frames = unblock(data)
            self.counts["blocks"] += 1
            for f in frames:
                self.counts["frames"] += 1
                self.with_faults(self.checked, f)
        except (Wrong, struct.error) as e:
            self.wrong.append(str(e) or repr(e))

    def checked(self, f):
        try:
            self.take(f)
        except (Wrong, struct.error, IndexError) as e:
            self.wrong.append(str(e) or repr(e))

    def take(self, f):
        to, source, kind = f[:6], f[6:12], f[12:14]
        need(source == bytes([self.mac[0] ^ 4]) + self.mac[1:], "a frame from %s" % source.hex())
        need(kind == b"\x86\xdd", "a frame of kind %s" % kind.hex())
        p = f[14:]
        need(p[0] >> 4 == 6, "IP version %d" % (p[0] >> 4))
        size, following, hops = struct.unpack("!HBB", p[4:8])
        src, dst, data = p[8:24], p[24:40], p[40:]
        need(size == len(data), "a packet of %d bytes says %d" % (len(data), size))
        need(to == self.mac or (to[:2] == b"\x33\x33" and to[2:] == dst[12:] and dst[0] == 0xff), "to %s for %s" % (to.hex(), text6(dst)))
        need(dst == self.address or dst[0] == 0xff, "to the address %s" % text6(dst))
        if following == 0:                          # hop-by-hop options, for multicast reports
            following, data = data[0], data[8 + 8 * data[1]:]
        need(checksum(src + dst + struct.pack("!II", len(data), following) + data) == 0, "a wrong checksum, kind %d" % following)
        if src != bytes(16):
            need(src[:8] == LINK[:8], "a packet from %s" % text6(src))
        if following == 58:
            self.take_icmp(src, data, hops)
        elif following == 17:
            here, there = struct.unpack("!HH", data[2:4] + data[:2])
            need(struct.unpack("!H", data[4:6])[0] == len(data), "the length of a UDP packet")
            if here == 5353:
                need(hops == 255 and there == 5353, "Bonjour with %d hops from port %d" % (hops, there))
            s = self.udps.get(here)
            if s:
                s.came(data[8:], (text6(src), there, 0, 0))
        elif following == 6:
            self.take_tcp(src, data)
        else:
            raise Wrong("protocol %d" % following)

    # -- packets

    def packet(self, src, dst, following, data, hops=64):
        p = struct.pack("!IHBB", 6 << 28, len(data), following, hops) + src + dst + data
        if dst[0] == 0xff:
            mac = b"\x33\x33" + dst[12:]
        else:
            with self.lock:
                mac = self.peers.get(dst)
                if not mac:
                    self.waiting.setdefault(dst, []).append(p)
                    del self.waiting[dst][:-200]
            if not mac:
                self.icmp(self.address, EVERYBODY[:11] + b"\1\xff" + dst[13:], 135, bytes(4) + dst + b"\1\1" + self.mac, 255)
                return
        self.with_faults(self.frame, mac + self.mac + b"\x86\xdd" + p)

    def upper(self, dst, following, data, at, hops=64, src=None):
        """@at: where the checksum goes"""
        src = src if src is not None else self.address
        c = checksum(src + dst + struct.pack("!II", len(data), following) + data)
        self.packet(src, dst, following, data[:at] + struct.pack("!H", c or 0xffff) + data[at + 2:], hops)

    def icmp(self, src, dst, kind, body, hops=64):
        self.upper(dst, 58, bytes([kind, 0, 0, 0]) + body, 2, hops, src)

    def take_icmp(self, src, data, hops):
        kind = data[0]
        if kind in (135, 136):
            need(hops == 255 and len(data) >= 24, "neighbour discovery with %d hops, %d bytes" % (hops, len(data)))
            target, more = data[8:24], data[24:]
            mac = more[2:8] if more[:2] in (b"\1\1", b"\2\1") else None
            if kind == 136:
                need(mac, "an answer without address")
                self.learn(target, mac)
            else:
                if mac:
                    self.learn(src, mac)
                if target == self.address:
                    nobody = src == bytes(16)
                    self.icmp(self.address, EVERYBODY if nobody else src, 136, (b"\x20" if nobody else b"\x60") + bytes(3) + target + b"\2\1" + self.mac, 255)
        elif kind == 128:
            self.icmp(self.address, src, 129, data[4:])
        elif kind == 129:
            self.counts["echoes"] += 1
        elif kind in (1, 4):                        # "nobody there", "I do not understand this header"
            self.counts["unreachable" if kind == 1 else "not understood"] += 1
        elif kind not in (131, 132, 143):
            raise Wrong("ICMPv6 of kind %d" % kind)

    def learn(self, address, mac):
        with self.lock:
            self.peers[address] = mac
            waiting = self.waiting.pop(address, [])
        for p in waiting:
            self.with_faults(self.frame, mac + self.mac + b"\x86\xdd" + p)

    def ticker(self):
        while not self.over:
            time.sleep(0.02)
            now = time.monotonic()
            with self.lock:
                due = [h for h in self.held if h[0] <= now]
                self.held = [h for h in self.held if h[0] > now]
                connections = list(self.tcps.values())
                unknown = list(self.waiting) if self.counts["ticks"] % 25 == 0 else []
            self.counts["ticks"] += 1
            for _, f, a in due:
                f(*a)
            for dst in unknown:                     # nobody answered yet
                self.icmp(self.address, EVERYBODY[:11] + b"\1\xff" + dst[13:], 135, bytes(4) + dst + b"\1\1" + self.mac, 255)
            for t in connections:
                t.tick(now)

    # -- TCP

    def take_tcp(self, src, data):
        there, here, seq, ack, offset, flags, window = struct.unpack("!HHIIBBH", data[:16])
        offset = offset >> 2 & 0x3c
        need(20 <= offset <= len(data), "a TCP header of %d bytes" % offset)
        options, body = data[20:offset], data[offset:]
        with self.lock:
            t = self.tcps.get((src, there, here))
            if t:
                t.take(seq, ack, flags, window, options, body)
                return
            if here in self.listeners and flags & 0x12 == 2:
                t = Tcp(self, src, there, here)
                self.listeners[here](t)
                t.take(seq, ack, flags, window, options, body)
                return
        if not flags & 4:
            self.counts["no connection"] += 1
            self.segment(src, there, here, ack if flags & 16 else 0, (seq + len(body) + (flags & 3 != 0)) & 0xffffffff, 0x14, 0, b"")

    def segment(self, dst, there, here, seq, ack, flags, window, data, options=b""):
        head = struct.pack("!HHIIBBHHH", here, there, seq, ack, (20 + len(options)) << 2, flags, window, 0, 0) + options
        self.upper(dst, 6, head + data, 16)

    # -- what stand_in_iphone.py wants

    def where(self, port):
        return text6(self.host), port, 0, 0

    def connect(self, port, timeout=8, **more):
        with self.lock:
            t = Tcp(self, self.host, port, self.free(), **more)
        t.start()
        if not t.wait(lambda: t.state != "syn", timeout) or t.state != "open":
            t.end("no connection")
            raise ConnectionRefusedError("port %d of the radio: %s" % (port, t.why or "no answer"))
        return t

    def free(self):
        while True:
            port = self.random.randrange(49152, 65536)
            if port not in self.udps and all(k[2] != port for k in self.tcps):
                return port

    def udp(self, port=0):
        with self.lock:
            port = port or self.free()
            s = self.udps[port] = Udp(self, port)
        return s


class Sock:
    def __init__(self, net):
        self.net, self.timeout, self.why = net, None, None
        self.event = threading.Condition(net.lock)

    def __enter__(self):
        return self

    def __exit__(self, *none):
        self.close()

    def settimeout(self, seconds):
        self.timeout = seconds

    def wait(self, ready, timeout=None):
        with self.event:
            return self.event.wait_for(lambda: self.why or ready(), timeout)


class Udp(Sock):
    def __init__(self, net, port):
        super().__init__(net)
        self.port, self.line = port, collections.deque(maxlen=1000)

    def getsockname(self):
        return text6(self.net.address), self.port, 0, 0

    def came(self, data, whom):
        with self.event:
            self.line.append((data, whom))
            self.event.notify_all()

    def recvfrom(self, most):
        with self.event:
            if not self.event.wait_for(lambda: self.line or self.why, self.timeout):
                raise socket.timeout()
            if not self.line:
                raise OSError(self.why)
            data, whom = self.line.popleft()
            return data[:most], whom

    def recv(self, most):
        return self.recvfrom(most)[0]

    def sendto(self, data, whom):
        if self.why:
            raise OSError(self.why)
        head = struct.pack("!HHHH", self.port, whom[1], len(data) + 8, 0)
        dst = socket.inet_pton(socket.AF_INET6, whom[0])
        self.net.upper(dst, 17, head + data, 6, 255 if self.port == 5353 else 64)

    def end(self, why):
        with self.event:
            self.why = self.why or why
            self.event.notify_all()

    def close(self):
        with self.net.lock:
            self.net.udps.pop(self.port, None)
        self.end("closed")


def after(a, b):
    """@a - @b for sequence numbers"""
    return (a - b + 0x80000000 & 0xffffffff) - 0x80000000


class Tcp(Sock):
    """One connection, with the calls of a socket. RFC 9293 as far as the cable needs it; no slow start, at most @FLIGHT under way"""
    MSS, ROOM, FLIGHT, SCALE = 1440, 200000, 100000, 3

    def __init__(self, net, peer, there, here, room=None):
        super().__init__(net)
        self.peer, self.there, self.here = peer, there, here
        self.room = room or self.ROOM
        self.state = "syn"
        self.passive = False
        self.first = net.random.getrandbits(32)
        self.una = self.nxt = self.first            # the oldest not acknowledged, the next one
        self.out = bytearray()                      # from una + (SYN) on
        self.window, self.scale, self.mss = 0, 0, 536
        self.rcv = None
        self.buffer, self.early = bytearray(), {}
        self.fin_at, self.fin_in, self.closing = None, False, False
        self.resend, self.rto, self.tries, self.again = None, 0.2, 0, 0
        self.shut = 0xffff                          # the last window that we offered; that of the SYN
        net.tcps[peer, there, here] = self

    def getsockname(self):
        return text6(self.net.address), self.here, 0, 0

    def options(self):
        return struct.pack("!BBHBBBB", 2, 4, self.MSS, 1, 3, 3, self.SCALE)

    def start(self):
        with self.event:
            self.nxt = self.una + 1 & 0xffffffff
            self.arm()
            self.net.segment(self.peer, self.there, self.here, self.una, 0, 2, 0xffff, b"", self.options())

    def arm(self):
        self.resend = time.monotonic() + self.rto

    def offered(self):
        self.shut = max(0, self.room - len(self.buffer))
        return min(0xffff, self.shut >> self.SCALE)

    def flags(self, more=0):
        self.net.segment(self.peer, self.there, self.here, self.nxt, self.rcv or 0, 16 | more, self.offered(), b"")

    def take(self, seq, ack, flags, window, options, body):
        """Called with the lock held"""
        if flags & 2 and self.rcv is None:
            self.rcv = seq + 1 & 0xffffffff
            self.passive = not flags & 16
            while options:
                if options[0] in (0, 1):
                    options = options[1:] if options[0] else b""
                    continue
                need(len(options) > 1 and 2 <= options[1] <= len(options), "TCP options")
                if options[0] == 2:
                    self.mss = min(self.MSS, struct.unpack("!H", options[2:4])[0])
                elif options[0] == 3:
                    self.scale = options[2]
                options = options[options[1]:]
            need(not body, "data in a SYN")
            if self.passive:
                self.nxt = self.una + 1 & 0xffffffff
                self.arm()
                self.net.segment(self.peer, self.there, self.here, self.una, self.rcv, 0x12, 0xffff, b"", self.options())
                return
            window >>= self.scale
        if flags & 4:
            if self.rcv is not None and after(seq, self.rcv) >= 0 or self.rcv is None and ack == self.nxt:
                self.end("the radio broke the connection")
            return
        if self.rcv is None:
            return
        if flags & 2 and self.passive:
            self.net.segment(self.peer, self.there, self.here, self.una, self.rcv, 0x12, 0xffff, b"", self.options())
            return
        if flags & 16:
            self.acknowledged(ack, window << self.scale, bool(body))
        if body or flags & 1:
            self.data(seq, flags, body)
        elif flags & 2:                             # the last step of our own SYN; again, if it got lost
            self.flags()
        elif not flags & 7 and after(seq, self.rcv) < 0:
            self.flags()                            # a look whether we live: answer
        self.event.notify_all()
        if self.fin_in and self.fin_at is not None and self.una == self.nxt:
            self.end("closed")

    def acknowledged(self, ack, window, data):
        n = after(ack, self.una)
        need(after(ack, self.nxt) <= 0, "acknowledges what was not sent")
        if n > 0:
            if self.una == self.first:
                self.state = "open"
                n -= 1
            del self.out[:n]
            self.una = ack
            self.tries = self.again = 0
            self.rto = 0.2
            self.resend = None
            if self.nxt != self.una:
                self.arm()
        elif n == 0 and not data and self.nxt != self.una and window == self.window:
            self.again += 1
            if self.again == 3:
                self.send_from(self.una, 1)
        if n >= 0:
            self.window = window
        self.push()

    def data(self, seq, flags, body):
        at = after(seq, self.rcv)
        need(at + len(body) <= max(self.shut, 0) + 1 or at < 0, "%d bytes more than we wanted" % (at + len(body) - self.shut))
        if flags & 1:
            self.fin_at_peer = seq + len(body) & 0xffffffff
        if at > 0:
            if len(self.early) < 500:
                self.early[seq] = body
        else:
            self.early[seq] = body
            while True:
                fits = [s for s, b in self.early.items() if after(s, self.rcv) <= 0]
                if not fits:
                    break
                for s in fits:
                    b = self.early.pop(s)[-after(s, self.rcv) if s != self.rcv else 0:]
                    if after(s, self.rcv) <= 0:
                        self.buffer += b
                        self.rcv = self.rcv + len(b) & 0xffffffff
        if getattr(self, "fin_at_peer", None) == self.rcv and not self.fin_in:
            self.fin_in = True
            self.rcv = self.rcv + 1 & 0xffffffff
        self.flags()

    def send_from(self, seq, most=1000):
        """Segments from @seq on, as far as they were or may be sent"""
        limit = min(self.window, self.FLIGHT)
        while most > 0:
            at = after(seq, self.una)
            part = bytes(self.out[at:at + min(self.mss, max(0, limit - at))])
            last = self.closing and at + len(part) == len(self.out) and (part or not self.out[at:])
            if not part and not (last and self.fin_at in (None, seq)):
                break
            if last:
                self.fin_at = seq + len(part) & 0xffffffff
            self.net.segment(self.peer, self.there, self.here, seq, self.rcv, 0x18 | bool(last), self.offered(), part)
            seq = seq + len(part) + bool(last) & 0xffffffff
            if after(seq, self.nxt) > 0:
                self.nxt = seq
            if self.resend is None:
                self.arm()
            most -= 1
            if last:
                break

    def push(self):
        if self.state == "open" and not self.why and (self.fin_at is None):
            self.send_from(self.nxt)

    def tick(self, now):
        with self.event:
            if self.why:
                return
            if self.resend is None:
                if self.state == "open" and self.out and not self.window:
                    self.arm()                      # the radio is full: ask from time to time
                return
            if now < self.resend:
                return
            self.tries += 1
            self.net.counts["resent"] += 1
            if self.tries > 14:
                self.end("the radio does not acknowledge")
                return
            self.rto = min(self.rto * 2, 2)
            self.arm()
            if self.state == "syn":
                if self.passive:
                    self.net.segment(self.peer, self.there, self.here, self.una, self.rcv, 0x12, 0xffff, b"", self.options())
                else:
                    self.net.segment(self.peer, self.there, self.here, self.una, 0, 2, 0xffff, b"", self.options())
            elif self.out and not self.window:
                self.net.segment(self.peer, self.there, self.here, self.una, self.rcv, 0x18, self.offered(), bytes(self.out[:1]))
                if self.nxt == self.una:
                    self.nxt = self.una + 1 & 0xffffffff
            else:
                self.send_from(self.una, 1)

    def end(self, why):
        with self.event:
            self.why = self.why or why
            self.net.tcps.pop((self.peer, self.there, self.here), None)
            self.event.notify_all()

    # -- the calls

    def sendall(self, data):
        view = memoryview(data)
        with self.event:
            while view:
                room = 65536 - len(self.out)
                if room <= 0 and not self.event.wait_for(lambda: self.why or len(self.out) < 65536, self.timeout or 20):
                    raise socket.timeout()
                if self.why or self.closing:
                    raise ConnectionResetError(self.why or "closed")
                room = 65536 - len(self.out)
                self.out += view[:room]
                view = view[room:]
                self.push()

    def recv(self, most):
        with self.event:
            if not self.event.wait_for(lambda: self.buffer or self.fin_in or self.why, self.timeout):
                raise socket.timeout()
            if not self.buffer:
                if self.why and not self.fin_in:
                    raise ConnectionResetError(self.why)
                return b""
            got = bytes(self.buffer[:most])
            del self.buffer[:most]
            if not self.why and self.shut < 2 * self.MSS and self.room - len(self.buffer) >= 2 * self.MSS:
                self.flags()                        # there is room again
            return got

    def shutdown(self, how):
        self.close()

    def close(self):
        with self.event:
            if not self.closing and not self.why:
                self.closing = True
                self.push()


# ---- Bonjour ----

def put_name(name):
    return b"".join(bytes([len(p)]) + p for p in name) + b"\0"


def get_name(p, at):
    out, behind, limit = [], None, at
    while True:
        n = p[at]
        if n >= 0xc0:
            to = (n & 0x3f) << 8 | p[at + 1]
            behind = behind or at + 2
            need(to < limit, "a name that bites its tail")
            at = limit = to
        elif n:
            need(n < 64 and at + 1 + n <= len(p), "a name is cut off")
            out.append(p[at + 1:at + 1 + n])
            at += 1 + n
        else:
            return tuple(out), behind or at + 1


def dotted(text):
    return tuple(text.encode().split(b"."))


AIRPLAY, CONTROL = dotted("_airplay._tcp.local"), dotted("_carplay-ctrl._tcp.local")
PTR, TXT, AAAA, SRV = 12, 16, 28, 33


def record(name, kind, data, ttl=4500, flush=True):
    return put_name(name) + struct.pack("!HHIH", kind, 0x8001 if flush else 1, ttl, len(data)) + data


class Names:
    """What the radio announces, and the phone's own service. The records are those that others saw from an iPhone"""
    PORT = 7100

    def __init__(self, net):
        self.net, self.known, self.invited = net, {}, []
        self.event = threading.Condition()
        self.heard = []                             # (time, answer?, questions, records)
        self.sock = net.udp(5353)
        self.me, self.host = (b"stand-in",) + CONTROL, (b"stand-in", b"local")
        self.quiet = False
        net.listeners[self.PORT] = self.guest
        threading.Thread(target=self.work, daemon=True).start()

    def send(self, data):
        try:
            self.sock.sendto(data, (text6(NAMES), 5353, 0, 0))
        except OSError:
            pass

    def announce(self, ttl=4500):
        target = put_name(self.host)
        records = [record(self.me, SRV, struct.pack("!HHH", 0, 0, self.PORT) + target, ttl), record(self.host, AAAA, self.net.address, ttl),
                   record(self.me, TXT, b"\x14id=02:00:00:00:00:01" + b"\x09srcvers=0", ttl), record(CONTROL, PTR, put_name(self.me), ttl, False)]
        self.send(struct.pack("!HHHHHH", 0, 0x8400, 0, len(records), 0, 0) + b"".join(records))

    def ask(self, *what):
        self.send(struct.pack("!HHHHHH", 0, 0, len(what), 0, 0, 0) + b"".join(put_name(n) + struct.pack("!HH", k, 1) for n, k in what))

    def work(self):
        while True:
            try:
                data, whom = self.sock.recvfrom(9000)
            except OSError:
                return
            try:
                self.take(data)
            except (Wrong, struct.error, IndexError) as e:
                self.net.wrong.append("Bonjour: %s" % (e or repr(e)))

    def take(self, p):
        number, flags, questions, *counts = struct.unpack("!HHHHHH", p[:12])
        need(number == 0 and flags in (0, 0x8400), "Bonjour with number %d, flags %x" % (number, flags))
        at, asked, told = 12, [], []
        for _ in range(questions):
            name, at = get_name(p, at)
            asked.append((name, struct.unpack("!H", p[at:at + 2])[0]))
            at += 4
        for _ in range(sum(counts)):
            name, at = get_name(p, at)
            kind, group, ttl, size = struct.unpack("!HHIH", p[at:at + 10])
            at += 10
            need(at + size <= len(p), "a record is cut off")
            data = p[at:at + size]
            if kind == PTR:
                data, end = get_name(p, at)
                need(end == at + size, "a PTR of a wrong length")
            elif kind == SRV:
                host, end = get_name(p, at + 6)
                need(end == at + size, "an SRV of a wrong length")
                data = struct.unpack("!H", data[4:6])[0], host
            elif kind == TXT:
                texts = []
                while data:
                    need(1 + data[0] <= len(data), "a TXT is cut off")
                    texts.append(data[1:1 + data[0]])
                    data = data[1 + data[0]:]
                data = dict(t.decode().split("=", 1) for t in texts if t)
            told.append((name, kind, ttl, data))
            at += size
        need(at == len(p), "%d bytes too many" % (len(p) - at))
        with self.event:
            self.heard.append((time.monotonic(), bool(flags), asked, told))
            if flags:
                for name, kind, ttl, data in told:
                    if ttl:
                        self.known[name, kind] = data
                    else:
                        self.known.pop((name, kind), None)
            self.event.notify_all()
        if not self.quiet and any(name in (CONTROL, self.me, self.host) for name, _ in asked):
            self.announce()

    def service(self):
        """(name, port, address, texts) of the radio, or None"""
        k = self.known
        name = k.get((AIRPLAY, PTR))
        port, host = k.get((name, SRV), (0, None))
        if port and (host, AAAA) in k and (name, TXT) in k:
            return name[0].decode(), port, k[host, AAAA], k[name, TXT]

    def look(self, timeout=10):
        """Until the radio's service is there. Then the network knows where the radio is, too"""
        end = time.monotonic() + timeout
        while time.monotonic() < end and not self.net.over:
            self.ask((AIRPLAY, PTR))
            with self.event:
                if self.event.wait_for(self.service, 0.5):
                    got = self.service()
                    need(got[2][:8] == LINK[:8], "the radio's address: %s" % text6(got[2]))
                    self.net.host = got[2]
                    return got
        raise Unplugged("the network is gone") if self.net.over else Wrong("the radio does not appear in the network")

    def guest(self, t):
        """Somebody connects to our service"""
        def serve():
            got = b""
            t.settimeout(5)
            try:
                while b"\r\n\r\n" not in got:
                    more = t.recv(1000)
                    if not more:
                        return
                    got += more
                first, *lines = got.split(b"\r\n\r\n")[0].decode().split("\r\n")
                with self.event:
                    self.invited.append((first, dict(line.split(": ", 1) for line in lines)))
                    self.event.notify_all()
                t.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
            except OSError:
                pass
            t.close()
        threading.Thread(target=serve, daemon=True).start()

    def invitation(self, timeout=5):
        """The next one"""
        with self.event:
            need(self.event.wait_for(lambda: self.invited, timeout), "the radio does not invite the phone")
            return self.invited.pop(0)


# ----

class Phone:
    """All of it, up to a radio that may be spoken to"""

    def __init__(self, path, change=True, faults=None, seed=1, **more):
        self.cable = Cable(path, **more)
        try:
            if change:
                self.cable.change()
            else:
                self.cable.attach()
            self.radio = Radio(self.cable)
            self.pipe = Pipe(self.cable, self.radio.iap2)
            self.radio.card_on()
            self.net = Net(self.radio, faults, seed)
        except BaseException:
            self.close()
            raise

    def close(self):
        self.cable.close()


def main():
    a = phone.options(__doc__)
    a.add_argument("--no-change", action="store_true", help="the radio is a device from the beginning")
    a = a.parse_args()
    chip = phone.Chip(a.trust)
    p = Phone(a.socket, not a.no_change, stage=lambda name: print("USB: " + name, flush=True))
    print("radio: %r, %04x:%04x" % (p.radio.texts, *p.radio.numbers))
    phone.authenticate(phone.Link(p.pipe), chip)
    name, port, address, texts = p.net.names.look()
    print("Bonjour: %s at %s, port %d, %r" % (name, text6(address), port, texts), flush=True)
    phone.play(a, chip, port, p.net)


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError, OSError) as e:
        sys.exit(str(e))
