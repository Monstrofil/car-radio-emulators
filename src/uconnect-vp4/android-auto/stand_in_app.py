#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for the Android Auto app that goes on after the certificates: it opens the radio's channels, shows a video,
plays sound, listens to the microphone, and writes down each touch and key.

The start of the session is that of emu/vp4r/guest/aa_phone.py. This one is for our own receiver, which takes any
telephone unless it is told otherwise. It says nothing about what the genuine app would do.

Usage: stand_in_app.py SOCKET [--video FILE.h264] [--sound FILE.raw] [--radio-cert PEM] [--log FILE] [--once]
The video is H.264 with one slice group a picture ("ffmpeg ... -bf 0 -bsf:v h264_metadata=aud=insert"), the sound
48 kHz, two voices, 16 bits."""
import argparse
import os
import re
import select
import socket
import ssl
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../emu/vp4r/guest"))
import aa_phone                                                         # noqa: E402
from aa_phone import CONTROL, ENCRYPTED, FIRST, LAST                    # noqa: E402

FRAME_MAX = 0x4000
VIDEO_FPS = 30


def varint(v):
    out = bytearray()
    v &= (1 << 64) - 1
    while True:
        out.append(v & 0x7f | (0x80 if v > 0x7f else 0))
        v >>= 7
        if not v:
            return bytes(out)


def pack(*fields):
    """A protobuf from (number, value): value is a number, text or bytes"""
    out = b""
    for number, value in fields:
        if isinstance(value, int):
            out += varint(number << 3) + varint(value)
        else:
            value = value.encode() if isinstance(value, str) else value
            out += varint(number << 3 | 2) + varint(len(value)) + value
    return out


def unpack(data):
    """[(number, value)] of a protobuf; nested ones stay bytes"""
    out, at = [], 0

    def number():
        nonlocal at
        v = shift = 0
        while True:
            b = data[at]
            at += 1
            v |= (b & 0x7f) << shift
            shift += 7
            if not b & 0x80:
                return v
    while at < len(data):
        tag = number()
        if tag & 7 == 0:
            out.append((tag >> 3, number()))
        elif tag & 7 == 2:
            size = number()
            if size > len(data) - at:
                raise ValueError("a field longer than its message")
            out.append((tag >> 3, data[at:at + size]))
            at += size
        else:
            raise ValueError("field type %d" % (tag & 7))
    return out


def first(fields, number, otherwise=0):
    return next((v for n, v in fields if n == number), otherwise)


def pictures(stream):
    """The access units of an H.264 stream with access unit delimiters"""
    starts = [m.start() for m in re.finditer(rb"\x00\x00\x00\x01\x09", stream)] + [len(stream)]
    return [stream[a:b] for a, b in zip(starts, starts[1:])]


class App(aa_phone.Session):
    def __init__(self, link, log, args):
        super().__init__(link, log)
        if args.radio_cert:                 # like the genuine app: it wants to know the radio
            context = self.tls.context
            context.load_verify_locations(args.radio_cert)
            context.verify_mode = ssl.CERT_REQUIRED
            self.tls = context.wrap_bio(self.incoming, self.outgoing, server_side=True)
        self.mic = open(args.mic, "wb", 0) if args.mic else None
        self.video = pictures(open(args.video, "rb").read()) if args.video else []
        self.sound = open(args.sound, "rb").read() if args.sound else b""
        self.speech = open(args.speech, "rb").read() if args.speech else b""
        self.lock = threading.RLock()       # the TLS object, and the order of frames
        self.kinds, self.credit, self.over, self.focus = {}, {}, False, threading.Event()
        self.may_play, self.may_speak = threading.Event(), threading.Event()
        self.deaf = time.monotonic() + float(args.deaf or "inf")
        self.acks, self.heard, self.loudest = {}, 0, 0
        self.lines = [line.split() for line in open(args.say)] if args.say else []

    # ---- both directions encrypted ----

    def say(self, channel, number, data, flags=ENCRYPTED):
        data = struct.pack(">H", number) + data
        with self.lock:
            for at in range(0, len(data), FRAME_MAX):
                part = data[at:at + FRAME_MAX]
                f = flags | (0 if at else FIRST) | (LAST if at + len(part) == len(data) else 0)
                self.tls.write(part)
                part = self.outgoing.read()
                self.link.sendall(struct.pack(">BBH", channel, f, len(part)) +
                                  (struct.pack(">I", len(data)) if f & 3 == FIRST else b"") + part)

    def plain(self, data):
        with self.lock:
            self.incoming.write(data)
            out = b""
            while True:
                try:
                    out += self.tls.read(65536)
                except ssl.SSLWantReadError:
                    return out

    # ---- the session ----

    def run(self):
        try:
            while True:
                if time.monotonic() > self.deaf:
                    self.log("reads and says nothing any more")
                    self.wait_for_hangup()
                channel, flags, data = self.message()
                if flags & ENCRYPTED:
                    data = self.plain(data)
                number, data = struct.unpack(">H", data[:2])[0], data[2:]
                if channel == 0:
                    self.control(number, data, flags)
                elif flags & CONTROL and number == 8:
                    self.opened(channel, unpack(data))
                else:
                    self.service(channel, number, data)
        finally:
            self.over = True
            self.focus.set()
            self.may_play.set()
            self.may_speak.set()
            for c in self.credit.values():
                c.release()
            self.log("microphone: %.2f s, loudest %d" % (self.heard / 16000, self.loudest))
            for channel, n in sorted(self.acks.items()):
                self.log("channel %d: %d messages acknowledged" % (channel, n))

    def wait_for_hangup(self):
        """The telephone stays plugged in, but the app is as good as gone"""
        self.over = True
        hangup = select.poll()
        hangup.register(self.link, 0)
        hangup.poll()
        raise EOFError

    def control(self, number, data, flags=0):
        if number == 1:
            self.log("the radio asks for version %d.%d" % struct.unpack(">2H", data[:4]))
            self.send(2, struct.pack(">3H", 1, 7, 0))
        elif number == 3:
            self.shake(data)
        elif number == 4:
            self.log("the radio's answer to the certificate: status %d" % first(unpack(data), 1))
            self.say(0, 5, pack((4, "Stand-in"), (5, "Virtual")))
        elif number == 6:
            self.discovered(unpack(data))
        elif number == 11:
            self.send(12, data)
        elif number == 12:
            self.log("the radio answers a ping %s" % ("encrypted" if flags & ENCRYPTED else "in the clear"))
        elif number == 15:
            self.log("the radio says goodbye, reason %d" % first(unpack(data), 1))
            self.say(0, 16, b"")
            self.wait_for_hangup()
        elif number == 19:
            state = first(unpack(data), 1)
            self.log("sound focus: %d%s" % (state, " unasked" * first(unpack(data), 2)))
            for gate, states in (self.may_play, (1, 4, 6)), (self.may_speak, (1, 2, 7)):
                gate.set() if state in states else gate.clear()
        elif number == 14:
            self.log("the %s guides" % ("phone" if first(unpack(data), 1) == 2 else "radio"))
        elif number == 16:
            raise EOFError
        else:
            self.log("control message %d: %s" % (number, unpack(data)))

    def discovered(self, fields):
        for n, v in fields:
            if n == 1:
                service = unpack(v)
                channel, (kind, what) = first(service, 1), service[1]
                self.kinds[channel] = kind, unpack(what)
                self.log("channel %d is offered: kind %d, %s" % (channel, kind, unpack(what)))
            elif isinstance(v, bytes):
                self.log("radio, field %d: %s" % (n, v.decode()))
        if self.sound:
            self.say(0, 18, pack((1, 1)))                                   # the sound, please
        for channel in self.kinds:
            self.say(channel, 7, pack((1, 0), (2, channel)), ENCRYPTED | CONTROL)
        threading.Thread(target=self.script, daemon=True).start()

    def script(self):
        """--say FILE: "SECONDS CHANNEL HEX" a line, the message with its number, sent so long after the channels are asked for"""
        start = time.monotonic()
        try:
            for at, channel, data in ((float(w[0]), int(w[1]), bytes.fromhex("".join(w[2:]))) for w in self.lines if w):
                time.sleep(max(0, start + at - time.monotonic()))
                if self.over:
                    return
                self.say(channel, struct.unpack(">H", data[:2])[0], data[2:])
        except (OSError, ssl.SSLError):
            pass

    def opened(self, channel, fields):
        kind, what = self.kinds[channel]
        self.log("channel %d is open: status %d" % (channel, first(fields, 1)))
        if kind in (3, 5):
            self.say(channel, 0x8000, pack((1, 0)))
        elif kind == 2:
            for n, sensor in what:
                self.say(channel, 0x8001, pack((1, first(unpack(sensor), 1)), (2, 0)))
        elif kind == 4:
            self.say(channel, 0x8002, pack(*((1, v) for n, v in what if n == 1)))

    def service(self, channel, number, data):
        kind, what = self.kinds[channel]
        fields = [] if kind == 5 and number < 2 else unpack(data)
        if kind == 3 and number == 0x8003:                                  # set up
            self.credit[channel] = threading.Semaphore(first(fields, 2))
            video = first(what, 1) == 3
            self.say(channel, 0x8001, pack((1, channel), (2, 0)))
            if video or first(what, 2) == 3 or self.speech and first(what, 2) == 1:
                threading.Thread(target=self.play, args=(channel, video), daemon=True).start()
        elif kind == 3 and number == 0x8004:
            self.acks[channel] = self.acks.get(channel, 0) + first(fields, 2)
            self.credit[channel].release()
        elif kind == 3 and number == 0x8008:
            self.log("video focus: %d" % first(fields, 1))
            self.focus.set() if first(fields, 1) == 1 else self.focus.clear()
        elif kind == 5 and number == 0x8003:
            self.say(channel, 0x8005, pack((1, 1), (2, 0), (3, 0), (4, 1)))
        elif kind == 5 and number == 0:
            samples = struct.unpack("<%dh" % (len(data) // 2 - 4), data[8:])
            self.heard += len(samples)
            if self.mic:
                self.mic.write(data[8:])
            self.loudest = max(self.loudest, *map(abs, samples))
            self.say(channel, 0x8004, pack((1, 0), (2, 1)))
        elif kind == 6 and number == 0x8002:
            self.log("pairing: status %d, paired %d" % ((first(fields, 1) + (1 << 63)) % (1 << 64) - (1 << 63), first(fields, 2)))
        elif kind == 8 and number == 0x8001:
            self.log("navigation starts")
        elif kind == 2 and number == 0x8003:
            for n, v in fields:
                self.log("sensor: %s %d" % ({10: "night", 13: "driving"}.get(n, n), first(unpack(v), 1)))
        elif kind == 4 and number == 0x8001:
            for n, v in fields:
                if n == 3:
                    touch = unpack(v)
                    point = unpack(first(touch, 1, b""))
                    self.log("touch %d at %d,%d" % (first(touch, 3), first(point, 1), first(point, 2)))
                elif n == 4:
                    key = unpack(first(unpack(v), 1, b""))
                    self.log("key %d %s" % (first(key, 1), "down" if first(key, 2) else "up"))
        elif not (kind == 5 and number == 0x8006):
            self.log("channel %d, message %#x: %s" % (channel, number, fields))

    def play(self, channel, video):
        """Sends as fast as a phone does it: by the clock, and never more than the radio allows"""
        speech = first(self.kinds[channel][1], 2) == 1
        sound, size, rate = (self.speech, 2048, 32000) if speech else (self.sound, 8192, 192000)
        parts = self.video if video else [sound[i:i + size] for i in range(0, len(sound), size)]
        step = 1 / VIDEO_FPS if video else size / rate
        start, late = time.monotonic(), 0
        try:
            for i, part in enumerate(parts):
                gate = self.focus if video else self.may_speak if speech else self.may_play
                if not gate.is_set():
                    gate.wait()
                    start = time.monotonic() - i * step
                self.credit[channel].acquire()
                if self.over:
                    return
                wait = start + i * step - time.monotonic()
                if wait > 0:
                    time.sleep(wait)
                late = max(late, -wait)
                self.say(channel, 0, struct.pack(">Q", int(i * step * 1e6)) + part)
            if parts:
                self.log("channel %d: %d messages sent in %.1f s, at most %.2f s late"
                         % (channel, len(parts), time.monotonic() - start, late))
        except (OSError, ssl.SSLError):
            pass


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("socket")
    for name, text in (("video", "H.264 to show"), ("sound", "sound to play"),
                       ("speech", "to say, 16 kHz, one voice; --say has to ask for the sound"), ("log", "instead of the screen"),
                       ("say", "messages to send, see script()"),
                       ("deaf", "after so many seconds, be as good as dead without hanging up"),
                       ("mic", "file for what the microphone hears: raw, 16 bit, 16 kHz, mono"),
                       ("radio-cert", "take only a radio with this certificate, or one signed with it")):
        parser.add_argument("--" + name, help=text)
    parser.add_argument("--once", action="store_true", help="end after the first session")
    args = parser.parse_args()
    log = aa_phone.Log(args.log)
    while True:
        with socket.socket(socket.AF_UNIX) as link:
            try:
                link.connect(args.socket)
            except OSError:
                time.sleep(0.3)
                continue
            log("the telephone is plugged in")
            try:
                App(link, log, args).run()
            except (EOFError, OSError):
                log("the link has ended")
            except (ValueError, KeyError, IndexError, struct.error) as error:
                log("the link makes no sense: %r" % error)
        if args.once:
            return
        time.sleep(aa_phone.AGAIN_AFTER)


if __name__ == "__main__":
    main()
