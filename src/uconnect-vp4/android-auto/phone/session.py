# SPDX-License-Identifier: GPL-2.0-or-later
"""One session with a radio, the telephone's side: frames, TLS, channels, pings, the end. What is shown and played comes
from the @user: phone/app.py, or the player of ready-made files in stand_in_app.py.

The start is that of emu/vp4r/guest/aa_phone.py. Names and numbers of the messages are those of open source receivers."""
import os
import select
import socket
import ssl
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../../emu/vp4r/guest"))
import aa_phone                                                         # noqa: E402
from aa_phone import CONTROL, ENCRYPTED, FIRST, LAST                    # noqa: E402
from .wire import first, numbers, pack, signed, unpack                  # noqa: E402

FRAME_MAX = 0x4000
# The kinds of channels are the field numbers of their announcement; the channels' own numbers are up to the radio
SENSOR, SINK, INPUT, MIC, BLUETOOTH, NAVIGATION, PLAYING, CALLS = 2, 3, 4, 5, 6, 8, 9, 10
KINDS = {2: "sensors", 3: "media", 4: "input", 5: "microphone", 6: "bluetooth", 8: "navigation", 9: "now playing", 10: "calls"}
NEW_KINDS = BLUETOOTH, NAVIGATION, PLAYING, CALLS                       # nonsense there does not end a session
SETUP, START, STOP, SETUP_ANSWER, ACK, MIC_REQUEST, MIC_ANSWER, FOCUS_REQUEST, FOCUS = range(0x8000, 0x8009)
STREAM_SPEECH, STREAM_SYSTEM, STREAM_MUSIC = 1, 2, 3
SENSORS = {1: "place", 2: "compass", 3: "speed", 7: "parking brake", 8: "gear", 10: "night", 13: "driving"}
FOCUS_NAMES = {0: "none", 1: "all", 2: "for a while", 3: "lost", 4: "quiet", 5: "pause", 6: "music only", 7: "speech only"}
KEYS = {3: "home", 4: "back", 5: "call", 6: "end call", 19: "up", 20: "down", 21: "left", 22: "right", 23: "enter",
        84: "voice", 85: "play/pause", 87: "next", 88: "previous", 126: "play", 127: "pause"}
REFUSALS = "version", "certificate", "silence"
PATIENCE = 15                                                           # pings without an answer, one a second


class Goodbye(Exception):
    """One of the two sides has said it, and the other has answered"""


class Flow:
    """How many messages the radio has not acknowledged yet"""
    def __init__(self, limit, over):
        self.limit, self.out, self.over, self.news, self.sent, self.acked = max(1, limit), 0, over, threading.Condition(), 0, 0
        self.starts = set()                                 # the numbers that START gave

    def room(self, limit=None):
        return self.out < min(limit or self.limit, self.limit)

    def wait(self, seconds=None):
        """False: no room in this time, or the session is over"""
        with self.news:
            self.news.wait_for(lambda: self.over() or self.room(), seconds)
            return self.room() and not self.over()

    def went(self):
        with self.news:
            self.out += 1
            self.sent += 1

    def came(self, count):
        """How many of them were never sent"""
        with self.news:
            count, too_many = min(count, self.out), max(0, count - self.out)
            self.out -= count
            self.acked += count
            self.news.notify_all()
            return too_many


class User:
    """Who uses a session. These are called from its thread; what is not needed is left as it is"""
    def begun(self, s): pass                                # the radio said what it offers       # noqa: E704
    def opened(self, s, channel, kind, what): pass          # a channel is open                   # noqa: E704
    def ready(self, s, channel, what): pass                 # a channel for pictures or sound     # noqa: E704
    def acknowledged(self, s, channel): pass                                                      # noqa: E704
    def video_focus(self, s, focus, unasked): pass                                                # noqa: E704
    def sound_focus(self, s, state, unasked): pass          # @unasked: None if the radio does not say # noqa: E704
    def guidance(self, s, focus): pass                      # who navigates                       # noqa: E704
    def heard(self, s, channel, data): pass                 # from the microphone                 # noqa: E704
    def finger(self, action, x, y, count=1): pass                                                 # noqa: E704
    def key(self, code, down): pass                                                               # noqa: E704
    def sensor(self, kind, values): pass                                                          # noqa: E704
    def farewell(self, s, reason): pass                     # the radio ends the session          # noqa: E704
    def mistake(self, s, what): pass                        # the radio did what it may not       # noqa: E704
    def ended(self, s): pass                                                                      # noqa: E704

    def message(self, s, channel, kind, number, fields):
        """All else that a channel says. False: not known"""
        if kind == INPUT and number == 0x8001:
            offer = s.kinds[channel][1]
            size = unpack(first(offer, 2, b""))
            for n, v in fields:
                if n == 3:
                    touch = unpack(v)
                    points = [unpack(p) for f, p in touch if f == 1]
                    if points:
                        x, y = first(points[0], 1), first(points[0], 2)
                        if size and not (x < first(size, 1) and y < first(size, 2)):
                            s.mistake("a touch at %d,%d, outside of its %dx%d" % (x, y, first(size, 1), first(size, 2)))
                        self.finger(first(touch, 3), x, y, len(points))
                elif n == 4:
                    for key in (unpack(k) for f, k in unpack(v) if f == 1):
                        if first(key, 1) not in numbers(offer, 1):
                            s.mistake("key %d, which it did not offer" % first(key, 1))
                        self.key(first(key, 1), bool(first(key, 2)))
        elif kind == SENSOR and number == 0x8003:
            for n, v in fields:
                if isinstance(v, bytes):
                    self.sensor(n, [signed(x) for _, x in unpack(v) if isinstance(x, int)])
        else:
            return False
        return True


class Session(aa_phone.Session):
    def __init__(self, link, log, user, radio_cert=None, refuse=None, leave_out=()):
        super().__init__(link, log)
        self.user, self.refuse, self.leave_out = user, refuse, leave_out
        if radio_cert or refuse == "certificate":           # like the genuine app: it wants to know the radio
            context = self.tls.context
            if refuse != "certificate":                     # else nobody is trusted
                context.load_verify_locations(radio_cert)
            context.verify_mode = ssl.CERT_REQUIRED
            self.tls = context.wrap_bio(self.incoming, self.outgoing, server_side=True)
        self.sending = threading.RLock()                    # the TLS object, and the order of frames
        self.leaving, self.mistakes = False, set()
        self.kinds, self.open, self.flows, self.over, self.running = {}, set(), {}, False, False
        self.pings, self.unanswered, self.deaf, self.hanging, self.bye = True, 0, False, False, threading.Event()

    # ---- both directions encrypted ----

    def say(self, channel, number, data, flags=ENCRYPTED):
        data = struct.pack(">H", number) + data
        with self.sending:
            if self.leaving and (channel or number not in (15, 16)):
                raise BrokenPipeError("after the goodbye")
            for at in range(0, len(data), FRAME_MAX):
                part = data[at:at + FRAME_MAX]
                f = flags | (0 if at else FIRST) | (LAST if at + len(part) == len(data) else 0)
                self.frame(channel, f, part, len(data))

    def frame(self, channel, flags, part, whole):
        if flags & ENCRYPTED:
            self.tls.write(part)
            part = self.outgoing.read()
        self.link.sendall(struct.pack(">BBH", channel, flags, len(part)) +
                          (struct.pack(">I", whole) if flags & 3 == FIRST else b"") + part)

    def tell(self, channel, number, *fields, flags=ENCRYPTED):
        """The same for a session that may just have ended"""
        try:
            self.say(channel, number, pack(*fields), flags)
            return True
        except (OSError, ssl.SSLError):
            return False

    def start(self, channel, number):
        """Pictures or sound begin; the radio's acknowledgements repeat the number"""
        self.flows[channel].starts.add(number)
        return self.tell(channel, START, (1, number), (2, 0))

    def mistake(self, what):
        """Of the radio. Another telephone might end the session for it; here it goes on, but it can be seen"""
        if what not in self.mistakes:                       # once is enough
            self.mistakes.add(what)
            self.log("MISTAKE of the radio: " + what)
            self.user.mistake(self, what)

    def media(self, channel, data, when=None):
        """A picture or a piece of sound; counts it. The time is that of the PC in microseconds"""
        self.flows[channel].went()
        self.say(channel, 0, struct.pack(">Q", int((time.monotonic() if when is None else when) * 1e6)) + data)

    def plain(self, data):
        with self.sending:
            self.incoming.write(data)
            out = b""
            while True:
                try:
                    out += self.tls.read(65536)
                except ssl.SSLWantReadError:
                    return out

    # ---- the session ----

    def run(self):
        """Until a goodbye: then the telephone is still plugged in. EOFError or OSError: the link has ended; anything else: the
        radio made a mistake"""
        try:
            while True:
                if self.hanging:
                    self.wait_for_hangup()
                channel, flags, data = self.message()
                if flags & ENCRYPTED:
                    data = self.plain(data)
                if self.deaf:                               # for tests: nothing is answered any more
                    continue
                if len(data) < 2:
                    raise ValueError("a message without a number")
                number, data = struct.unpack(">H", data[:2])[0], data[2:]
                if not flags & ENCRYPTED and (channel or number not in (1, 3, 4, 11, 12)):
                    raise ValueError("message %#x on channel %d in the clear" % (number, channel))
                if channel == 0:
                    self.control(number, data, flags)
                elif channel not in self.kinds:
                    raise ValueError("a message on channel %d, which was not offered" % channel)
                elif flags & CONTROL:
                    self.housekeeping(channel, number, data)
                else:
                    self.service(channel, number, data)
        except Goodbye:
            pass
        finally:
            self.over = True
            for flow in self.flows.values():
                flow.came(0)
            self.user.ended(self)

    def hang(self):
        """From now on as good as dead: nothing is read and nothing is said"""
        self.leaving = self.deaf = self.hanging = True

    def wait_for_hangup(self):
        gone = select.poll()
        gone.register(self.link, 0)
        gone.poll()
        raise EOFError

    def control(self, number, data, flags):
        if number == 1:
            self.log("the radio asks for version %d.%d" % struct.unpack(">2H", data[:4]))
            if self.refuse == "silence":
                self.log("no answer, as asked for")
            else:
                self.send(2, struct.pack(">3H", 1, 7, 0xffff if self.refuse == "version" else 0))
                if self.refuse == "version":
                    time.sleep(.5)
                    raise EOFError
        elif number == 3:
            self.shake(data)
        elif number == 4:
            status = signed(first(unpack(data), 1))
            self.log("the radio's answer to the certificate: status %d" % status)
            if status or not self.secured:
                raise ValueError("status %d%s" % (status, "" if self.secured else " before the end of the handshake"))
            self.running = True
            threading.Thread(target=self.ping, daemon=True).start()
            self.say(0, 5, pack((4, "Stand-in"), (5, "Virtual")))
        elif number == 6:
            self.discovered(unpack(data))
        elif number == 11:
            if self.pings:                                  # answered the way it was asked
                self.tell(0, 12, (1, first(unpack(data), 1)), flags=flags & ENCRYPTED)
        elif number == 12:
            self.unanswered = 0
            if not flags & ENCRYPTED:
                self.mistake("a ping answered in the clear, but asked encrypted")
        elif number == 14:
            self.user.guidance(self, first(unpack(data), 1))
        elif number == 15:
            reason = first(unpack(data), 1)
            self.log("the radio ends the session, reason %d" % reason)
            self.user.farewell(self, reason)
            with self.sending:
                self.say(0, 16, b"")
                self.leaving = True
            time.sleep(.2)
            raise Goodbye
        elif number == 16:
            self.log("the radio says goodbye")
            self.bye.set()
            raise Goodbye
        elif number == 19:
            fields = unpack(data)
            self.user.sound_focus(self, first(fields, 1), first(fields, 2, None))
        else:
            self.log("control message %d, %d bytes: ignored" % (number, len(data)))

    def discovered(self, fields):
        for n, v in fields:
            if n == 1:
                service = unpack(v)
                channel = first(service, 1)
                kind, what = next(((k, w) for k, w in service if k != 1 and isinstance(w, bytes)), (0, b""))
                self.kinds[channel] = kind, unpack(what)
                self.log("channel %d is offered: kind %d, %s" % (channel, kind, unpack(what)))
            elif isinstance(v, bytes):
                self.log("radio, field %d: %s" % (n, v.decode(errors="replace")))
            else:
                self.log("radio, field %d: %d" % (n, v))
        self.user.begun(self)
        for channel, (kind, _) in self.kinds.items():
            if KINDS.get(kind) not in self.leave_out:
                self.say(channel, 7, pack((1, 0), (2, channel)), ENCRYPTED | CONTROL)

    def housekeeping(self, channel, number, data):
        kind, what = self.kinds[channel]
        if number == 8:
            status = signed(first(unpack(data), 1))
            self.log("channel %d is open: status %d" % (channel, status))
            if not status:
                self.open.add(channel)
                self.opened(channel, kind, what)
        elif number == 9:
            self.log("the radio closes channel %d" % channel)
            self.open.discard(channel)

    def opened(self, channel, kind, what):
        if kind == SINK:
            mode = unpack(first(what, 4, b""))
            if mode:
                self.log("the picture: size %d, rate %d, margins %d and %d, %d dots an inch" % tuple(first(mode, n) for n in (1, 2, 3, 4, 5)))
            self.say(channel, SETUP, pack((1, first(what, 1, 1))))      # the kind of code: 1 plain sound, 3 H.264
        elif kind == MIC:
            self.say(channel, SETUP, pack((1, 1)))
        self.user.opened(self, channel, kind, what)

    def service(self, channel, number, data):
        kind, what = self.kinds[channel]
        try:
            fields = [] if kind == MIC and number < 2 else unpack(data)
        except (IndexError, ValueError):
            if kind not in NEW_KINDS:
                raise
            self.log("channel %d, message %#x makes no sense" % (channel, number))
            return
        if channel not in self.open:
            self.mistake("message %#x on channel %d, which is not open" % (number, channel))
        elif kind == SINK and number == SETUP_ANSWER:
            if first(fields, 1) != 2:                       # 1: wait, it tells again
                self.log("channel %d is not ready: status %d" % (channel, first(fields, 1)))
            elif channel in self.flows:
                self.mistake("channel %d is set up twice" % channel)
            else:
                self.flows[channel] = Flow(first(fields, 2, 1), lambda: self.over)
                self.user.ready(self, channel, what)
        elif kind == SINK and number in (ACK, FOCUS) and channel not in self.flows:
            self.mistake("message %#x on channel %d before it is set up" % (number, channel))
        elif kind == SINK and number == ACK:
            flow = self.flows[channel]
            if first(fields, 1) not in flow.starts:
                self.mistake("channel %d: an acknowledgement for session %d, which was not started" % (channel, first(fields, 1)))
            too_many = flow.came(first(fields, 2, 1))
            if too_many:
                self.mistake("channel %d: %d acknowledged that were not sent" % (channel, too_many))
            self.user.acknowledged(self, channel)
        elif kind == SINK and number == FOCUS:
            self.user.video_focus(self, first(fields, 1), bool(first(fields, 2)))
        elif kind == MIC and number < 2:
            self.user.heard(self, channel, data[8:] if number == 0 else data)
            self.tell(channel, ACK, (1, 0), (2, 1))
        elif not self.user.message(self, channel, kind, number, fields):
            self.log("channel %d, message %#x: %s" % (channel, number, fields))

    # ---- life and end ----

    def shake(self, data):
        super().shake(data)
        try:
            self.tls.do_handshake()                         # tells again how it went
        except ssl.SSLWantReadError:
            pass
        except ssl.SSLError:
            time.sleep(.2)                                  # the radio shall read why
            raise EOFError from None

    @property
    def alive(self):
        return self.running and not self.over and self.unanswered < 4

    def ping(self):
        silent = False
        while not self.over:
            if self.pings and not self.deaf and self.running:
                if not self.tell(0, 11, (1, int(time.monotonic() * 1e6))):
                    return
                self.unanswered += 1
                if (self.unanswered > 5) != silent:
                    silent = not silent
                    self.log("the radio does not answer pings" if silent else "the radio answers pings again")
                if self.unanswered > PATIENCE:
                    self.log("the radio has been silent for too long: the session is given up")
                    self.cut()
            time.sleep(1)

    def end(self, reason=1):
        """Asks the radio for the end and says nothing more. Without its goodbye within a second the cable is pulled"""
        if self.running and not self.over:
            with self.sending:
                self.tell(0, 15, (1, reason))
                self.leaving = True
            if self.bye.wait(1):
                return
        self.cut()

    def cut(self):
        """The cable is pulled"""
        try:
            self.link.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
