# SPDX-License-Identifier: GPL-2.0-or-later
"""A radio for the tests of the stand-in app: the other end of its socket, with every kind of channel, also those that
aa-receiver may not have yet. It takes all, answers what has to be answered, and keeps the messages for the test.

The numbers of the channels are odd ones on purpose: the app has to go by their kinds."""
import socket
import ssl
import struct
import threading
import time

from phone.wire import first, pack, unpack

FIRST, LAST, CONTROL, ENCRYPTED = 1, 2, 4, 8
VIDEO, MUSIC, SPEECH, INPUT, SENSOR, MIC, BLUETOOTH, PLAYING, NAVIGATION, CALLS = 21, 14, 15, 32, 3, 17, 40, 41, 42, 43


def sound(stream, rate, voices):
    return pack((1, 1), (2, stream), (3, pack((1, rate), (2, 16), (3, voices))))


OFFERS = {VIDEO: (3, pack((1, 3), (4, pack((1, 1), (2, 1), (3, 160), (4, 0), (5, 140))))), MUSIC: (3, sound(3, 48000, 2)),
          SPEECH: (3, sound(1, 16000, 1)), INPUT: (4, pack(*((1, k) for k in (3, 4, 5, 6, 84, 85, 87, 88)), (2, pack((1, 800), (2, 480))))),
          SENSOR: (2, pack((1, pack((1, 13))), (1, pack((1, 10))))), MIC: (5, pack((1, 1), (2, pack((1, 16000), (2, 16), (3, 1))))),
          BLUETOOTH: (6, pack((1, "00:00:5E:00:53:01"), (2, bytes((2, 4))))), PLAYING: (9, b""),
          NAVIGATION: (8, pack((1, 1000), (2, 2))), CALLS: (10, b"")}


class Message:
    def __init__(self, channel, flags, number, data):
        self.t, self.channel, self.flags, self.number, self.data = time.monotonic(), channel, flags, number, data

    @property
    def fields(self):
        return unpack(self.data)

    def __repr__(self):
        return "<%d %#x %r>" % (self.channel, self.number, self.data[:40])


class Radio:
    """@leave_out: channels not to offer; @grant: answers to a wish for the sound; @paired: about Bluetooth;
    @acknowledge: False keeps quiet about pictures; @allowed: messages under way; @ready: 1 if the channels are not yet"""
    def __init__(self, path, leave_out=(), grant=None, paired=True, start=True, acknowledge=True, allowed=4, video=None, ready=2):
        self.offers = {c: o for c, o in OFFERS.items() if c not in leave_out}
        if video:
            self.offers[VIDEO] = 3, video
        self.grant, self.paired, self.start, self.allowed = grant or {1: 1, 2: 2, 3: 7, 4: 3}, paired, start, allowed
        self.acknowledge, self.messages, self.news, self.error, self.refused = acknowledge, [], threading.Condition(), None, None
        self.under_way, self.most, self.over, self.answers_pings, self.ready = {}, {}, False, True, ready
        self.parts, self.incoming, self.outgoing = {}, ssl.MemoryBIO(), ssl.MemoryBIO()
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.check_hostname, context.verify_mode = False, ssl.CERT_NONE
        context.maximum_version = ssl.TLSVersion.TLSv1_2
        self.tls, self.sending = context.wrap_bio(self.incoming, self.outgoing), threading.RLock()
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(path)
        self.server.listen(1)
        self.link = None
        threading.Thread(target=self.run, daemon=True).start()

    def say(self, channel, number, *fields, flags=ENCRYPTED):
        self.raw(channel, number, pack(*fields), flags)

    def raw(self, channel, number, data, flags=ENCRYPTED):
        data = struct.pack(">H", number) + data
        with self.sending:
            if flags & ENCRYPTED:
                self.tls.write(data)
                data = self.outgoing.read()
            self.link.sendall(struct.pack(">BBH", channel, flags | FIRST | LAST, len(data)) + data)

    def take(self, count):
        out = b""
        while len(out) < count:
            data = self.link.recv(count - len(out))
            if not data:
                raise EOFError
            out += data
        return out

    def run(self):
        try:
            self.link = self.server.accept()[0]
            self.link.settimeout(60)
            self.raw(0, 1, struct.pack(">2H", 1, 3), 0)
            while True:
                channel, flags, size = struct.unpack(">BBH", self.take(4))
                whole = struct.unpack(">I", self.take(4))[0] if flags & 3 == FIRST else None
                data = self.take(size)
                if flags & ENCRYPTED:
                    with self.sending:
                        self.incoming.write(data)
                        data = b""
                        while True:
                            try:
                                data += self.tls.read(65536)
                            except ssl.SSLWantReadError:
                                break
                if flags & FIRST:
                    self.parts[channel] = b"", whole
                got, whole = self.parts[channel]
                self.parts[channel] = got + data, whole
                if flags & LAST:
                    got += data
                    assert whole is None or whole == len(got), "a message of %s bytes has %d" % (whole, len(got))
                    self.message(Message(channel, flags, struct.unpack(">H", got[:2])[0], got[2:]))
        except ssl.SSLError as error:
            self.refused = error
        except (EOFError, OSError):
            pass
        except Exception as error:                      # the test looks at it
            self.error = error
        finally:
            with self.news:
                self.over = True
                self.news.notify_all()

    def message(self, m):
        with self.news:
            self.messages.append(m)
            self.news.notify_all()
        kind = self.offers.get(m.channel, (0, b""))[0]
        if m.channel == 0:
            self.control(m)
        elif m.flags & CONTROL and m.number == 7:
            self.say(m.channel, 8, (1, 0), flags=ENCRYPTED | CONTROL)
            if kind == 8 and self.start:
                self.raw(m.channel, 0x8001, b"")
        elif kind in (3, 5) and m.number == 0x8000:
            self.say(m.channel, 0x8003, (1, self.ready), (2, self.allowed), (3, 0))
            if m.channel == VIDEO and self.ready == 2:
                self.say(VIDEO, 0x8008, (1, 1), (2, 0))
        elif kind == 3 and m.number == 0:
            with self.news:
                n = self.under_way[m.channel] = self.under_way.get(m.channel, 0) + 1
                self.most[m.channel] = max(self.most.get(m.channel, 0), n)
            if self.acknowledge or m.channel != VIDEO:
                self.acknowledged(m.channel)
        elif kind == 5 and m.number == 0x8005:
            self.say(MIC, 0x8006, (1, 0), (2, 0))
            if first(m.fields, 1):
                threading.Thread(target=self.speak, daemon=True).start()
        elif kind == 2 and m.number == 0x8001:
            self.say(SENSOR, 0x8002, (1, 0))
            self.sensor(first(m.fields, 1), 0)
        elif kind == 4 and m.number == 0x8002:
            self.say(INPUT, 0x8003, (1, 0))
        elif kind == 6 and m.number == 0x8001:
            self.say(BLUETOOTH, 0x8002, (1, 0), (2, int(self.paired)))
            if not self.paired:
                self.say(BLUETOOTH, 0x8003, (1, "123456"), (2, 2))

    def control(self, m):
        if m.number == 2:
            if struct.unpack(">3H", m.data)[2]:
                raise EOFError
            self.shake(b"")
        elif m.number == 3:
            self.shake(m.data)
        elif m.number == 5:
            self.say(0, 6, *((1, pack((1, c), (kind, what))) for c, (kind, what) in self.offers.items()), (2, "Test"))
        elif m.number == 11 and self.answers_pings:
            self.say(0, 12, (1, first(m.fields, 1)), flags=m.flags & ENCRYPTED)
        elif m.number == 13:
            self.say(0, 14, (1, 2))
        elif m.number == 15:
            self.raw(0, 16, b"")
        elif m.number == 18 and self.grant.get(first(m.fields, 1)):
            self.say(0, 19, (1, self.grant[first(m.fields, 1)]), (2, 0))

    def shake(self, data):
        self.incoming.write(data)
        done = False
        try:
            self.tls.do_handshake()
            done = True
        except ssl.SSLWantReadError:
            pass
        out = self.outgoing.read()
        if out:
            self.raw(0, 3, out, 0)
        if done:
            self.say(0, 4, (1, 0), flags=0)

    def speak(self):
        """A second of a tone, loudest 8000"""
        import math
        for part in range(25):
            samples = [round(8000 * math.sin(i / 8)) for i in range(part * 640, part * 640 + 640)]
            self.raw(MIC, 0, struct.pack(">Q", part) + struct.pack("<640h", *samples))
            time.sleep(.04)

    # ---- what a test does with it ----

    def acknowledged(self, channel, count=1):
        with self.news:
            self.under_way[channel] -= count
        self.say(channel, 0x8004, (1, 1), (2, count))

    def sensor(self, kind, value):
        self.say(SENSOR, 0x8003, (kind, pack((1, value))))

    def key(self, code):
        for down in 1, 0:
            self.say(INPUT, 0x8001, (1, 1), (4, pack((1, pack((1, code), (2, down), (3, 0), (4, 0))))))

    def touch(self, action, x, y):
        self.say(INPUT, 0x8001, (1, 1), (3, pack((1, pack((1, x), (2, y), (3, 0))), (2, 0), (3, action))))

    def tap(self, x, y):
        self.touch(0, x, y)
        self.touch(1, x, y)

    def got(self, channel, number, since=0):
        with self.news:
            return [m for m in self.messages if m.channel == channel and m.number == number and m.t >= since]

    def wait(self, what, seconds=5):
        """Until what() is true; its value"""
        with self.news:
            self.news.wait_for(lambda: what() or self.over, seconds)
            return what()

    def next(self, channel, number, since=0, match=None, seconds=5):
        """The first such message; a test ends without it"""
        found = self.wait(lambda: [m for m in self.got(channel, number, since) if not match or match(m.fields)], seconds)
        assert found, "no message %#x on channel %d; the last: %s" % (number, channel, self.messages[-6:])
        return found[0]

    def close(self):
        for s in self.link, self.server:
            if s:
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                s.close()
