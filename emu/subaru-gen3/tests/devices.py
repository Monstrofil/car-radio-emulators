#!/usr/bin/env python3
"""The devices that only this machine has: Bluetooth chip, touch panel, PMIC, tuners

devices.py [PATH_OF_SUBARU_VM]

As links.py: no processor and no firmware, only register accesses.
"""
import socket
import struct
import sys
import time

sys.dont_write_bytecode = True
from links import BYTES, CONF, CTRL, SPI1, TX, RX, DMAW, EDMA, RAM, DMA_LINE, run

MS = 1000000                                # clock_step counts nanoseconds
UART10, GPIO4 = 0x4ae2b000, 0x48059000
BT_ON, BT_CTS = 1 << (113 - 96), 1 << (101 - 96)
PEER = bytes([1, 0, 0, 0x4e, 0x45, 2])
I2C1, I2C3 = 0x48070000, 0x48060000


# ------------------------------------------------------------------ Bluetooth

class Chip:
    def __init__(self, m):
        self.m, self.data = m, b""
        self.pin(BT_CTS, 0)
        self.pin(BT_ON, 0)
        m.write(GPIO4 + 0x134, 0xffffffff & ~(BT_ON | BT_CTS))
        self.pin(BT_ON, 1)
        m.write(UART10 + 8, 7)              # FIFOs on and empty

    def pin(self, pin, level):
        self.m.write(GPIO4 + (0x194 if level else 0x190), pin)

    def send(self, data):
        for byte in data:
            self.m.write(UART10, byte)

    def take(self, most=1 << 20):
        while len(self.data) < most and self.m.read(UART10 + 0x14) & 1:
            self.data += bytes([self.m.read(UART10) & 0xff])

    def events(self):
        """(code, parameters) of all that has come; ACL packets have code 0."""
        self.take()
        found = []
        while self.data:
            head = {4: 3, 2: 5}[self.data[0]]
            size = self.data[2] if head == 3 else self.data[3] | self.data[4] << 8
            assert len(self.data) >= head + size, "a part of a packet"
            found.append((self.data[1] if head == 3 else 0,
                          self.data[head:head + size]))
            self.data = self.data[head + size:]
        return found

    def command(self, op, data=b""):
        self.send(struct.pack("<BHB", 1, op, len(data)) + data)
        return self.events()

    def after(self, ms):
        self.m.ask("clock_step", ms * MS)
        return self.events()


def complete(op, *data):
    return [(0x0e, struct.pack("<BHB", 1, op, 0) + bytes(data))]


def bt_reset_pin(m):
    chip = Chip(m)
    assert chip.command(0x0c03) == complete(0x0c03)
    chip.command(0x0c1a, b"\2")
    assert chip.command(0x0c19) == complete(0x0c19, 2)
    chip.pin(BT_ON, 0)
    assert chip.command(0x0c03) == [], "it answers without power"
    chip.pin(BT_ON, 1)
    assert chip.command(0x0c19) == complete(0x0c19, 0), "it remembers"


def bt_cts(m):
    chip = Chip(m)
    chip.pin(BT_CTS, 1)
    assert chip.command(0x0c03) == [], "it sends without permission"
    chip.pin(BT_CTS, 0)
    assert chip.events() == complete(0x0c03)


def bt_commands(m):
    chip = Chip(m)
    assert chip.command(0xfc18, bytes(6)) == complete(0xfc18)
    assert chip.command(0xfc01, PEER) == complete(0xfc01)
    assert chip.command(0x1009) == complete(0x1009, *PEER), "address"
    assert chip.command(0xfc01, b"\1")[0][1][3] == 0x12, "half an address"
    assert chip.command(0xfcff)[0][1][3] == 1, "a command that nobody knows"
    chip.send(b"\x07\x55")                  # begins no packet
    assert chip.command(0x0c03) == complete(0x0c03)
    chip.send(b"\x02\x01\x00\xff\xff" + bytes(0xffff - 1))
    assert chip.events() == []
    chip.send(b"\0")                        # a packet for no connection
    assert chip.command(0x0c03) == complete(0x0c03)


def bt_nobody_reads(m):
    chip = Chip(m)
    for _ in range(4000):                   # their answers: 250 bytes each
        chip.send(struct.pack("<BHB", 1, 0x0c14, 0))
    events = chip.events()
    assert 1 <= len(events) < 4000, len(events)
    assert all(len(data) == 252 for _, data in events)
    assert chip.command(0x0c03) == complete(0x0c03)


def bt_empty_room(m):
    chip = Chip(m)
    assert chip.command(0x0c1a, b"\3") == complete(0x0c1a)
    assert chip.after(20000) == [], "somebody calls"
    chip.command(0x0401, b"\x33\x8b\x9e\x01\x00")
    assert chip.after(3000) == [(1, b"\0")], "somebody answers"
    chip.command(0x0405, PEER + bytes(7))
    code, data = chip.after(6000)[0]
    assert (code, data[0]) == (3, 4), "a page timeout is missing"


def call(m):
    """The telephone finds the car and calls; the car accepts."""
    chip = Chip(m)
    chip.command(0x0c56, b"\1")
    chip.command(0x0c1a, b"\3")
    (code, data), = chip.after(5000)
    assert (code, data[:6], data[9]) == (4, PEER, 1), "no call"
    chip.command(0x0409, PEER + b"\1")
    return chip


def bt_pairing(m):
    chip = call(m)
    codes = [code for code, _ in chip.after(1000)]
    assert codes == [3, 0x32, 0x31], codes
    chip.command(0x042b, PEER + b"\1\0\5")
    (code, digits), = chip.after(500)
    assert code == 0x33 and struct.unpack("<I", digits[6:])[0] < 1000000
    chip.command(0x042c, PEER)
    events = chip.after(2100)
    assert [code for code, _ in events] == [0x36, 0x18, 8], events
    key = events[1][1][6:22]
    (code, packet), = chip.after(1500)      # it looks for the car's services
    assert code == 0 and packet[4] == 2 and packet[8:10] == b"\1\0", packet
    for sent, status in (key, 0), (bytes(16), 5):
        chip.command(0x0411, b"\1\0")
        assert chip.after(50)[0][0] == 0x17
        chip.command(0x040b, PEER + sent)
        assert chip.after(100)[0] == (6, bytes([status, 1, 0])), "the key"
bt_pairing.options = "-machine", "telephone=on"


def bt_refused(m):
    chip = call(m)
    chip.after(1000)
    chip.command(0x0434, PEER + b"\x18")
    assert [(c, d[0]) for c, d in chip.after(3000)] == [(0x36, 5)]
bt_refused.options = bt_pairing.options


def bt_reset_midway(m):
    chip = call(m)
    assert chip.command(0x0c03) == complete(0x0c03)
    assert chip.after(10000) == [], "events of the time before"
    assert chip.command(0x0409, PEER + b"\1")[0][1][0], "a call of the time before"
bt_reset_midway.options = bt_pairing.options


def bt_bad_packets(m):
    """Lengths in L2CAP, SDP and RFCOMM that are not true"""
    chip = call(m)
    chip.after(1000)

    def acl(data, flag=2):
        chip.send(struct.pack("<BHH", 2, 1 | flag << 12, len(data)) + data)
        return [data for code, data in chip.events() if not code]

    acl(b"")
    acl(b"\0", 1)
    acl(struct.pack("<HH", 0, 1))
    acl(struct.pack("<HHBBH", 4, 1, 2, 1, 0xffff))
    replies = {}
    for psm, cid in (1, 0x40), (3, 0x41):
        answer, = [a for a in acl(struct.pack("<HHBBHHH", 8, 1, 2, cid, 4, psm, cid))
                   if a[4] == 3]
        replies[psm] = struct.unpack("<H", answer[8:10])[0]
        assert not answer[12], "the channel is refused"
        acl(struct.pack("<HHBBHHH", 8, 1, 4, cid, 4, replies[psm], 0))
    for body in (b"", b"\6", b"\6\0\1\xff\xff", b"\6\0\1\0\3\x35\xff\x19",
                 b"\2\0\1\0\6\x37\xff\xff\xff\xff\0", b"\4\0\1\0\4\0\0\0\0",
                 b"\6" * 600):
        acl(struct.pack("<HH", len(body), replies[1]) + body)
    for body in (b"", b"\3", b"\3\x3f\1", b"\3\x3f\0", b"\3\x3f\1\x1c", b"\3\xef\xfe\xff\0",
                 b"\3\xef\1", b"\xff" * 600):
        acl(struct.pack("<HH", len(body), replies[3]) + body)
    for i in range(70):                     # one that never ends
        acl(b"\xff\xff\1\0" * (not i) + b"\x55" * 1000, 2 - (i > 0))
    assert chip.command(0x0c03) == complete(0x0c03)
bt_bad_packets.options = bt_pairing.options


class Handsfree:
    """The car's side of L2CAP, RFCOMM and hands-free, as short as it can be"""
    def __init__(self, m):
        self.chip = call(m)
        self.chip.after(1000)
        answer = self.l2cap(1, struct.pack("<BBHHH", 2, 1, 4, 3, 0x40))[0]
        self.cid = struct.unpack("<H", answer[8:10])[0]
        self.l2cap(1, struct.pack("<BBHHH", 4, 2, 4, self.cid, 0))
        for dlci in 0, 2:
            answer = self.frame(dlci, 0x3f)
            assert answer[0][1] == 0x73, "RFCOMM does not open"

    def l2cap(self, cid, data):
        data = struct.pack("<HH", len(data), cid) + data
        self.chip.send(struct.pack("<BHH", 2, 1 | 2 << 12, len(data)) + data)
        return [p for code, p in self.chip.events() if not code]

    def frame(self, dlci, control, data=b""):
        frame = bytes([dlci << 2 | 3, control, len(data) << 1 | 1])
        check = 0xff
        for byte in frame[:2 if control == 0xef else 3]:
            check ^= byte
            for _ in range(8):
                check = check >> 1 ^ 0xe0 if check & 1 else check >> 1
        return [p[4:] for p in self.l2cap(self.cid, frame + data + bytes([0xff - check]))]

    @staticmethod
    def text(frames):
        """What the telephone says on the hands-free channel"""
        return b"".join(f[3:-1] for f in frames if f[0] >> 2 == 2 and f[1] == 0xef
                        ).decode().split()

    def say(self, line):
        return self.text(self.frame(2, 0xef, line.encode() + b"\r"))

    def after(self, ms):
        return self.text([p[4:] for code, p in self.chip.after(ms)
                          if not code and p[2:4] != b"\1\0"])


def bt_telephone_call(m):
    car = Handsfree(m)
    assert car.say("AT+CIND?")[1] == "1,0,0,0,5,0,5"
    assert car.say("AT+CMER=3,0,0,1") == ["OK"]
    assert car.say("AT+CHUP") == ["ERROR"], "there is no call"
    assert car.say("AT+BLDN") == ["ERROR"], "no number yet"
    for wrong in "ATD;", "ATD5550100", "ATD55x;", "ATD" + 40 * "5" + ";":
        assert car.say(wrong) == ["ERROR"], wrong
    assert car.say("ATD5550100;") == ["OK", "+CIEV:", "3,2"]
    assert car.say("ATD1;") == ["ERROR"], "two calls"
    assert car.after(2100) == ["+CIEV:", "3,3"]
    assert car.after(5100) == ["+CIEV:", "2,1", "+CIEV:", "3,0"]
    assert car.say("AT+CLCC")[1] == '1,0,0,0,0,"5550100",129'
    assert car.say("AT+CHUP") == ["OK", "+CIEV:", "2,0"]
    assert car.say("AT+CLCC") == ["OK"]
    assert car.say("AT+BLDN")[0] == "OK"
    assert car.say("AT+CHUP") == ["OK", "+CIEV:", "3,0"]
    assert car.after(9000) == [], "a call that was ended goes on"
    assert car.say("AT" + "x" * 100) == ["ERROR"]
bt_telephone_call.options = bt_pairing.options


# ----------------------------------------------------------------- I2C devices

def i2c(m, base, address, data=b"", read=0):
    """One transfer; None: no answer."""
    m.write(base + 0x10, 2)                 # soft reset
    m.write(base + 0xa4, 0x8000)
    m.write(base + 0xac, address)
    result = b""
    if data:
        m.write(base + 0x98, len(data))
        m.write(base + 0xa4, 0x8603 if not read else 0x8601)
        if m.read(base + 0x24) & 2:
            return None
        for byte in data:
            m.write(base + 0x9c, byte)
        m.write(base + 0x28, 0xffff)
    if read:
        m.write(base + 0x98, read)
        m.write(base + 0xa4, 0x8403)
        if m.read(base + 0x24) & 2:
            return None
        for _ in range(read):
            result += bytes([m.read(base + 0x9c) & 0xff])
    return result


def pmic(m):
    i2c(m, I2C1, 0x58, b"\x22\x11\x33")
    assert i2c(m, I2C1, 0x58, b"\x22", 2) == b"\x11\x33"
    assert i2c(m, I2C1, 0x59, b"\x22", 1) == b"\0", "another page"
    i2c(m, I2C1, 0x58, b"\xff\x44\x55")     # past the end: from the start
    assert i2c(m, I2C1, 0x58, b"\xff", 2) == b"\x44\x55"
    i2c(m, I2C1, 0x58, bytes(600))
    assert i2c(m, I2C1, 0x58, b"\x22", 2) == b"\0\0"


def camera_decoder(m):
    gpio5 = 0x4805b000                      # its reset pin: GPIO 157
    i2c(m, I2C1, 0x45, b"\1\xff\x12\x34")    # register 1 cannot be written
    assert i2c(m, I2C1, 0x45, b"\1", 3) == b"\0\x12\x34"
    i2c(m, I2C1, 0x45, bytes([0xfe]) + b"\x55" * 300)
    assert i2c(m, I2C1, 0x45, b"\1", 1) == b"\0", "a camera"
    m.write(gpio5 + 0x190, 1 << 29)
    m.write(gpio5 + 0x134, 0xffffffff & ~(1 << 29))
    assert i2c(m, I2C1, 0x45, b"\2", 1) is None, "it answers in reset"
    m.write(gpio5 + 0x194, 1 << 29)
    assert i2c(m, I2C1, 0x45, b"\2", 1) == b"\0", "it remembers"


def touch(m):
    def crc(data):
        value = 0xffff
        for byte in data:
            value ^= byte
            for _ in range(8):
                value = value >> 1 ^ 0x8408 if value & 1 else value >> 1
        value ^= 0xffff
        return bytes([value >> 8, value & 0xff])

    def packet(command):
        body = bytes([1, command, 0, 0])
        return b"\0\xff" + body + crc(body) + b"\x17"

    gpio3 = 0x48057000                      # its reset pin: GPIO 94
    m.write(gpio3 + 0x190, 1 << 30)
    m.write(gpio3 + 0x134, 0xffffffff & ~(1 << 30))
    assert i2c(m, I2C3, 0x24, b"\0", 1) is None, "it answers in reset"
    m.write(gpio3 + 0x194, 1 << 30)
    m.ask("clock_step", 100 * MS)
    i2c(m, I2C3, 0x24, b"\0" + b"\xff" * 300)       # far too long
    i2c(m, I2C3, 0x24, b"\0\xff\1\x38\xff\xff\0\0\x17")     # wrong length
    i2c(m, I2C3, 0x24, packet(0x38))
    m.ask("clock_step", 5 * MS)
    reply = i2c(m, I2C3, 0x24, b"", 200)
    assert reply[0] == 1 and reply[14] == 0x17 and not any(reply[15:]), reply[:20]
    i2c(m, I2C3, 0x24, packet(0x3b))
    m.write(gpio3 + 0x190, 1 << 30)         # reset while it starts
    m.write(gpio3 + 0x194, 1 << 30)
    m.ask("clock_step", 100 * MS)
    assert i2c(m, I2C3, 0x24, b"\0", 1) == b"\1", "not in the boot loader"
    i2c(m, I2C3, 0x24, packet(0x3b))
    m.ask("clock_step", 100 * MS)
    assert i2c(m, I2C3, 0x24, b"\0", 1) == b"\x10", "not started"
    i2c(m, I2C3, 0x24, b"\0\x08")           # to operating mode
    m.ask("clock_step", 10 * MS)
    i2c(m, I2C3, 0x24, b"\x10" + b"\x21" * 300)
    m.connect("hmp").sendall(b"mouse_button 1\n")
    time.sleep(0.5)
    report = i2c(m, I2C3, 0x24, b"\x08", 9)
    assert report == bytes([9, 0, 1, 0, 0, 0, 0, 0, 1]), report
touch.options = "-monitor", "unix:/vm/hmp,server=on,wait=off"


# --------------------------------------------------------------------- tuners

def tuner_start(m):
    program = m.connect("tuner0")
    program.settimeout(2)
    gpio5 = 0x4805b000                      # its reset pin: GPIO 158
    m.write(gpio5 + 0x190, 1 << 30)
    m.write(gpio5 + 0x134, 0xffffffff & ~(1 << 30))
    m.write(gpio5 + 0x194, 1 << 30)
    assert program.recv(4) == b"\2\0\0\1"
    m.write(SPI1 + CTRL, 1)
    return program


def tuner_transfer(m, data):
    m.write(SPI1 + CONF, BYTES | 1 << 20)
    reply = b""
    for byte in data:
        m.write(SPI1 + TX, byte)
        reply += bytes([m.read(SPI1 + RX) & 0xff])
    m.write(SPI1 + CONF, BYTES)
    return reply


def tuner_replies(m):
    program = tuner_start(m)
    assert tuner_transfer(m, bytes(5)) == bytes(5)
    program.sendall(b"\3\0\x80\1")          # a part of a message
    time.sleep(0.2)
    assert tuner_transfer(m, bytes(5)) == bytes(5)
    program.sendall(b"\2")
    time.sleep(0.2)
    assert tuner_transfer(m, bytes(6)) == b"\0\x80\1\2\0\0"
    program.sendall(b"\0\0")                # an empty one
    program.sendall(b"\xff\xff" + bytes(5000))      # longer than any reply
    time.sleep(0.2)
    tuner_transfer(m, bytes(20))
    assert tuner_transfer(m, b"\5\6") == bytes(2)
    assert program.recv(4) == b"\2\0\5\6"
    program.sendall(b"\2\0\x80\7")
    time.sleep(0.2)
    assert tuner_transfer(m, bytes(3)) == b"\0\x80\7", "no reply after a bad one"


def tuner_long_command(m):
    program = tuner_start(m)
    tuner_transfer(m, b"\1" * 9000)         # one more than 8192 is refused
    tuner_transfer(m, b"\2\3")
    assert program.recv(64) == b"\2\0\2\3"


def dma_resets_its_own_port(m):
    """The EDMA serves the tuners' port and writes into its reset register."""
    entry = EDMA + 0x4000 + 32 * DMA_LINE
    m.write(RAM, 2)
    for i, word in enumerate((0, RAM, 1 << 16 | 4, SPI1 + 0x110, 0,
                              0x4000 + 32 * DMA_LINE, 0, 1)):
        m.write(entry + 4 * i, word)
    m.write(EDMA + 0x1034, 1 << (DMA_LINE - 32))
    m.write(SPI1 + CTRL, 1)
    m.write(SPI1 + CONF, BYTES | DMAW)
    m.ask("clock_step", 5 * MS)
    assert not m.read(SPI1 + CTRL), "no reset"
    m.write(SPI1 + CTRL, 1)
    assert tuner_transfer(m, b"\0\0") == b"\0\0"


if __name__ == "__main__":
    run([c for c in (bt_reset_pin, bt_cts, bt_commands, bt_nobody_reads, bt_empty_room,
         bt_pairing, bt_refused, bt_reset_midway, bt_bad_packets,
         bt_telephone_call, pmic, camera_decoder, touch,
         tuner_replies, tuner_long_command, dma_resets_its_own_port)
         if len(sys.argv) < 3 or c.__name__ in sys.argv[2:]])
