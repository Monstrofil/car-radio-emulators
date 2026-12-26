# SPDX-License-Identifier: GPL-2.0-or-later
"""The telephone behind the screens: music, a drive, calls, an assistant, and what of it goes to the radio.

It lives on between two sessions. All of its state is guarded by @lock; whoever changes something that can be seen calls
touch_up(). The threads: one for the pictures, one for each kind of sound, one that looks at the clock ten times a second."""
import array
import json
import struct
import sys
import threading
import time
import zlib

from . import route, sound
from .draw import Canvas
from .encoder import Encoder
from .screens import Screens
from .session import BLUETOOTH, CALLS, INPUT, MIC, NAVIGATION, PLAYING, SENSOR, SINK, STREAM_MUSIC, STREAM_SPEECH
from .session import FOCUS_REQUEST, KEYS, MIC_REQUEST, SENSORS, STOP, User
from .wire import first, numbers, pack, signed, unpack

SIZES = {1: (800, 480), 2: (1280, 720), 3: (1920, 1080)}
DENSITY = 140                                           # dots an inch, for which the screens were thought up
LEAD = .25                                              # seconds that the sound is sent ahead of the clock
NO_VIDEO, NO_KEYBOARD, NO_VOICE, NO_SETTINGS, SHORT_MESSAGES = 1, 2, 4, 8, 16
FOCUS_ASK = {"music": 1, "assistant": 2, "speech": 3}
IN_CALL, RINGING = 1, 4
OUR_BLUETOOTH = "00:00:5E:00:53:02"                     # set aside for examples


def png(pixels, width, height):
    """A picture file from cairo's pixels (blue, green, red, nothing)"""
    rows = bytearray()
    for y in range(height):
        row = pixels[4 * width * y:4 * width * (y + 1)]
        line = bytearray(3 * width)
        line[0::3], line[1::3], line[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b"\0" + line

    def part(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return b"\x89PNG\r\n\x1a\n" + part(b"IHDR", struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)) + \
        part(b"IDAT", zlib.compress(bytes(rows), 9)) + part(b"IEND", b"")


class Phone(User):
    def __init__(self, log, ffmpeg=None, events=None, rate=30, window=2, navigation="old", unasked=False, ignore_margins=False):
        if not sound.np:
            raise RuntimeError(sound.MISSING)
        self.lock = threading.RLock()
        self.news = threading.Condition(self.lock)
        self.log, self.ffmpeg, self.rate, self.window = log, ffmpeg, rate, window
        self.form, self.unasked, self.ignore_margins = navigation, unasked, ignore_margins
        self.events, self.events_gone = [], 0
        self.events_file = open(events, "w", buffering=1) if events else None
        self.session, self.stopped = None, False
        # the picture
        self.width, self.height, self.margin_x, self.margin_y = 800, 480, 160, 0
        self.unit = 1                                   # dots for what is one dot at DENSITY
        self.touch_size = 800, 480
        self.canvas = Canvas(self.width, self.height)
        self.dirty, self.focus, self.sink, self.fresh = True, False, None, False
        self.frames, self.touched, self.waiting, self.fed = 0, None, [], False     # fed: other pictures are sent, see control.py
        self.coding = {}                                # more options of the encoder
        self.stats = {"frames": 0, "rate": 0.0, "kilobits": 0, "shown_ms": 0, "reaction_ms": 0, "late": 0}
        self.counted = [time.monotonic(), 0, 0]
        # the car
        self.driving, self.night, self.sensors, self.look, self.last_key = 0, False, {}, "auto", None
        self.last_touch, self.trace = None, []
        # sound
        self.tracks, self.track, self.at = sound.library(), 0, 0
        self.wish, self.holds, self.resume = False, set(), False
        self.sound_state, self.asked, self.quiet = 0, [], False
        self.music, self.speech, self.covers, self.told_track = None, None, {}, None
        # the rest
        self.guide, self.navigating, self.told_turn, self.told_distance = None, False, None, 0
        self.here = route.START, 5                      # the street and how far on it
        self.call, self.muted = None, False
        self.voice = None                               # the assistant: {"state", "since", "level", ...}
        self.voice_last = ""
        self.note, self.bluetooth = None, "not offered"
        self.battery = 80
        self.screens = Screens(self)
        self.second = 0
        threading.Thread(target=self.clock, daemon=True).start()

    # ---- what happened, for tests ----

    def event(self, name, /, **facts):
        with self.news:
            entry = {"t": round(time.monotonic(), 4), "event": name, **facts}
            self.events.append(entry)
            if len(self.events) > 20000:
                del self.events[:10000]
                self.events_gone += 10000
            if self.events_file:
                self.events_file.write(json.dumps(entry) + "\n")
            self.news.notify_all()

    def touch_up(self):
        with self.news:
            self.dirty = True
            self.news.notify_all()

    # ---- a session comes and goes ----

    def begun(self, s):
        with self.lock:
            self.session, self.sound_state, self.asked, self.quiet = s, 0, [], False
            self.focus, self.sink, self.waiting = False, None, []
            self.music = self.speech = None
            self.holds.discard("focus")
            self.navigating, self.told_turn, self.told_track = False, None, None
            self.bluetooth = "offered" if any(k == BLUETOOTH for k, _ in s.kinds.values()) else "not offered"
        self.event("session", state="begun", channels={str(c): k for c, (k, _) in s.kinds.items()})
        s.tell(0, 23, (1, self.battery))

    def ended(self, s):
        with self.news:
            if self.session is s:
                self.session = None
                self.focus, self.wish, self.music, self.speech = False, False, None, None
                if self.voice:
                    self.voice = None
                    self.holds.discard("assistant")                 # or it would never play again
            self.touch_up()
        self.event("session", state="ended")

    def farewell(self, s, reason):
        self.event("goodbye", reason=reason)
        with self.news:
            self.focus = self.wish = False
            self.news.notify_all()

    def mistake(self, s, what):
        self.event("radio_mistake", what=what)

    def channel(self, kind):
        """The open channel of this kind, and the session"""
        s = self.session
        if s and not s.over:
            for c, (k, _) in s.kinds.items():
                if k == kind and c in s.open:
                    return s, c
        return None, None

    def send(self, kind, number, *fields):
        s, c = self.channel(kind)
        return bool(s) and s.tell(c, number, *fields)

    def opened(self, s, channel, kind, what):
        if kind == SENSOR:
            for n, sensor in what:
                s.say(channel, 0x8001, pack((1, first(unpack(sensor), 1)), (2, 0)))
        elif kind == INPUT:
            size = unpack(first(what, 2, b""))
            with self.lock:
                self.touch_size = first(size, 1) or 800, first(size, 2) or 480
            s.say(channel, 0x8002, pack(*((1, k) for k in numbers(what, 1))))
        elif kind == BLUETOOTH:
            methods = numbers(what, 2)
            s.say(channel, 0x8001, pack((1, OUR_BLUETOOTH), (2, 2 if 2 in methods or not methods else methods[0])))
        elif kind == PLAYING:
            self.tell_playing()
        elif kind == CALLS:
            self.tell_calls()
        elif kind == NAVIGATION and self.unasked:
            self.navigation_asked(True)
        self.event("open", channel=channel, kind=kind)

    def ready(self, s, channel, what):
        """A channel for pictures or sound is set up"""
        if first(what, 1) == 3:
            self.set_size(unpack(first(what, 4, b"")))
            self.sink = channel
            threading.Thread(target=self.film, args=(s, channel), daemon=True).start()
        elif first(what, 2) in (STREAM_MUSIC, STREAM_SPEECH):
            c = unpack(first(what, 3, b""))
            music = first(what, 2) == STREAM_MUSIC
            player = Player(self, s, channel, first(c, 1, 48000 if music else 16000), first(c, 3, 2 if music else 1))
            if music:
                self.music = player
                if self.playing:                                    # begun before the radio was there
                    self.ask_sound("music")
            else:
                self.speech = player
            threading.Thread(target=player.music if music else player.speech, daemon=True).start()

    def set_size(self, mode):
        with self.lock:
            size = SIZES.get(first(mode, 1, 1), SIZES[1])
            self.margin_x, self.margin_y = (0, 0) if self.ignore_margins else (first(mode, 3), first(mode, 4))
            self.unit = first(mode, 5) / DENSITY or None
            if size != (self.width, self.height):
                self.width, self.height = size
                self.canvas = Canvas(*size)

    # ---- pictures ----

    def visible(self):
        """The part of the picture that the radio shows: x, y, width, height"""
        w, h = self.width - self.margin_x, self.height - self.margin_y
        return (self.margin_x // 2, self.margin_y // 2, w, h) if w >= 320 and h >= 240 else (0, 0, self.width, self.height)

    def video_focus(self, s, focus, unasked):
        with self.lock:
            on = focus in (1, 4)
            self.fresh |= on                            # a new start: parameter sets and a whole picture
            self.focus = on
            self.touch_up()
        self.log("video focus: %d" % focus)
        self.event("video_focus", focus=focus, unasked=unasked)

    def film(self, s, channel):
        flow, encoder, last, stalled = s.flows[channel], None, 0, False
        s.start(channel, 1)
        try:
            while not s.over:
                with self.news:
                    now = time.monotonic()
                    room = flow.room(self.window)
                    left = last + (1 / self.rate if self.dirty else .5) - now
                    if not self.focus or self.fed or not room or left > 0:
                        if self.focus and not room and flow.out and now - last > 3 and not stalled:
                            stalled = True
                            self.event("stalled", waiting=flow.out)
                        self.news.wait(left if self.focus and room and not self.fed else .5)
                        continue
                    whole, self.fresh, self.dirty, stalled = self.fresh or not encoder, False, False, False
                    touched, self.touched = self.touched, None
                    last = now
                    self.frames += 1
                    self.screens.draw(self.canvas)
                    pixels, size = self.canvas.pixels(), (self.width, self.height)
                drawn = time.monotonic()
                if whole:
                    if encoder:
                        encoder.close()
                    encoder = Encoder(self.ffmpeg, *size, self.rate, **self.coding)
                data = encoder.encode(pixels)
                coded = time.monotonic()
                with self.lock:
                    self.waiting.append((flow.sent + 1, now, touched))
                    self.counted[1] += 1
                    self.counted[2] += len(data)
                s.media(channel, data, now)
                if whole or touched:
                    self.event("frame", number=self.frames, bytes=len(data), whole=whole, drawn_ms=round(1e3 * (drawn - now), 1),
                               coded_ms=round(1e3 * (coded - drawn), 1), sent_ms=round(1e3 * (time.monotonic() - coded), 1))
        except (OSError, ValueError):
            pass
        except RuntimeError as error:
            if not s.over:
                self.log("no more pictures, so the session ends: %s" % error)
                self.event("error", what=str(error))
                s.end()
        finally:
            if encoder:
                encoder.close()

    def acknowledged(self, s, channel):
        if channel != self.sink:
            return
        now = time.monotonic()
        with self.news:
            while self.waiting and self.waiting[0][0] <= s.flows[channel].acked:
                _, drawn, touched = self.waiting.pop(0)
                self.stats["shown_ms"] = round(1e3 * (now - drawn))
                if touched:
                    self.stats["reaction_ms"] = round(1e3 * (now - touched))
                    self.event("reaction", touch=round(touched, 4), drawn_ms=round(1e3 * (drawn - touched), 1),
                               shown_ms=round(1e3 * (now - touched), 1))
            self.news.notify_all()

    # ---- the finger, the keys, the car ----

    def message(self, s, channel, kind, number, fields):
        """What a channel says. False: not known"""
        if super().message(s, channel, kind, number, fields):
            return True
        if kind == INPUT and number == 0x8003:
            self.event("keys", status=signed(first(fields, 1)))
        elif kind == SENSOR and number == 0x8002:
            if signed(first(fields, 1)):
                self.event("sensor_refused", status=signed(first(fields, 1)))
        elif kind == MIC and number == 0x8006:
            self.event("microphone", state="answer", status=signed(first(fields, 1)))
        elif kind == NAVIGATION and number in (0x8001, 0x8002):
            self.navigation_asked(number == 0x8001)
        elif kind == PLAYING and number == 0x8002 or kind == CALLS and number == 0x8002:
            what = first(unpack(first(fields, 1, b"")), 1)
            self.event("cluster_button", kind=kind, button=what)
            if kind == CALLS:
                self.key({7: 5, 5: 5, 6: 6}.get(what, 0), True)
        elif kind == BLUETOOTH and number == 0x8002:
            status, paired = signed(first(fields, 1)), bool(first(fields, 2))
            with self.lock:
                self.bluetooth = "status %d" % status if status else "paired" if paired else "not paired"
            self.event("bluetooth", status=status, paired=paired)
        elif kind == BLUETOOTH and number == 0x8003:
            self.event("bluetooth_number", method=first(fields, 2))
            s.tell(channel, 0x8004, (1, 0))
        else:
            return False
        return True

    def finger(self, action, x, y, count=1):
        """@action: 0 down, 1 up, 2 moved; in the coordinates that the radio announced"""
        with self.lock:
            now = time.monotonic()
            left, top, w, h = self.visible()
            px = (x * self.width / self.touch_size[0] - left) * 640 / w
            py = (y * self.height / self.touch_size[1] - top) * 480 / h
            self.last_touch = {"action": action, "x": x, "y": y, "on": (round(px), round(py)), "fingers": count}
            if action != 2:
                self.log("touch %d at %d,%d" % (action, x, y))
                self.event("touch", action=action, x=x, y=y, on_x=round(px), on_y=round(py))
            self.trace = ([] if action == 0 else self.trace[-60:]) + [(px, py)]
            self.touched = self.touched or now
            self.screens.finger(action, px, py)
            self.touch_up()

    def key(self, code, down):
        with self.lock:
            self.log("key %d %s" % (code, "down" if down else "up"))
            self.event("key", code=code, name=KEYS.get(code, "?"), down=down)
            if not down:
                return
            self.last_key = code
            self.touched = self.touched or time.monotonic()
            act = {85: lambda: self.play(not self.wish), 126: lambda: self.play(True), 127: lambda: self.play(False),
                   87: lambda: self.next(1), 88: lambda: self.next(-1), 84: self.talk, 5: self.answer, 6: self.hang_up,
                   3: lambda: self.screens.show("home"), 4: self.screens.back}.get(code)
            if act:
                act()
            elif 19 <= code <= 23:
                self.screens.knob(KEYS[code])
            self.touch_up()

    def sensor(self, kind, values):
        name, value = SENSORS.get(kind, str(kind)), values[0] if values else None
        with self.lock:
            self.sensors[name] = value
            if kind == 13:
                self.driving = value or 0
                self.screens.drive()
            elif kind == 10:
                self.night = bool(value)
            self.touch_up()
        self.log("sensor: %s %s" % (name, value))
        self.event("sensor", name=name, value=value)

    @property
    def dark(self):
        return self.night if self.look == "auto" else self.look == "night"

    # ---- who may be heard ----

    def may(self, what):
        return self.sound_state in ((1, 4, 6) if what == "music" else (1, 2, 7))

    def ask_sound(self, what):
        with self.lock:
            number = FOCUS_ASK[what]
            if self.session and number not in self.asked:
                self.asked.append(number)
                self.event("sound_ask", number=number)
                self.session.tell(0, 18, (1, number))

    def give_sound_back(self):
        with self.lock:
            if self.session:
                self.asked.append(4)
                self.event("sound_ask", number=4)
                self.session.tell(0, 18, (1, 4))

    def sound_focus(self, s, state, unasked):
        with self.news:
            unasked = bool(unasked) or not self.asked
            self.sound_state, self.quiet = state, state == 4
            (self.holds.add if state == 5 else self.holds.discard)("focus")
            if not unasked and state == 3 and 4 in self.asked:      # we gave it back: no loss
                del self.asked[:self.asked.index(4) + 1]
            else:
                if not unasked:                                     # one answer may stand for several questions
                    del self.asked[:self.asked.index(4) if 4 in self.asked else len(self.asked)]
                if state == 3 and self.wish:
                    self.wish, self.resume = False, unasked
                elif state == 1:
                    if unasked and self.resume:
                        self.wish = True
                    self.resume = False
            self.log("sound focus: %d" % state)
            self.event("sound_focus", state=state, unasked=unasked)
            self.touch_up()
        self.tell_playing()

    # ---- music ----

    @property
    def sounding(self):
        return self.wish and not self.holds and self.may("music")

    @property
    def playing(self):
        return self.wish and not self.holds

    @property
    def position(self):
        """Seconds that were heard: what was sent, less what waits in the radio"""
        ahead = LEAD if self.sounding and self.music and self.music.sent >= LEAD else 0
        return max(0, self.at / sound.MUSIC_RATE - ahead)

    def song(self):
        return self.tracks[self.track]

    def play(self, on):
        with self.news:
            self.wish, self.resume = on, False
            if on and not self.may("music") and not self.holds - {"focus"}:     # a wish of the user: ask also after a "pause"
                self.ask_sound("music")
            self.event("music", state="play" if on else "pause", at=round(self.position, 2), track=self.track)
            self.touch_up()
        self.tell_playing()

    def next(self, by, to=None):
        with self.news:
            if by < 0 and self.position > 5:
                by = 0                                              # first to the start of this one
            self.track, self.at = (self.track + by) % len(self.tracks) if to is None else to, 0
            self.event("track", number=self.track, title=self.song().title)
            self.touch_up()
        self.tell_playing()

    def seek(self, share):
        with self.news:
            self.at = int(max(0, min(.999, share)) * self.song().frames)
            self.touch_up()
        self.tell_playing()

    def take(self, count):
        """Goes on by so many samples; at the end of a song the next one begins. The song and the place before"""
        with self.news:
            song, at = self.song(), self.at
            self.at += count
            ended = self.at >= song.frames
            if ended:
                self.track, self.at = (self.track + 1) % len(self.tracks), 0
                self.event("track", number=self.track, title=self.song().title)
        if ended:
            self.tell_playing()
        return song, at

    def cover(self, track, size=160):
        """Our own picture for a song, as pixels to look at and as a PNG file"""
        if (track, size) not in self.covers:
            c = Canvas(size, size)
            self.screens.cover(c, track, 0, 0, size)
            self.covers[track, size] = png(c.pixels(), size, size)
        return self.covers[track, size]

    def tell_playing(self):
        s, channel = self.channel(PLAYING)
        if not s:
            return
        with self.lock:
            song, track = self.song(), self.track
            state = 2 if self.playing else 3
            facts = (1, state), (2, "Stand-in Music"), (3, int(self.position)), (4, 0), (5, 0), (6, 0)
            if self.told_track != track:
                self.told_track = track
                s.tell(channel, 0x8003, (1, song.title), (2, song.artist), (3, song.album), (4, self.cover(track)),
                       (6, song.seconds))
            s.tell(channel, 0x8001, *facts)

    # ---- speech ----

    def announce(self, text, kind="speech", then=None):
        """Speaks, if there is a channel for it. @then is called when it is over"""
        if self.voice and kind == "speech":                         # not into the assistant's microphone
            self.event("not_said", text=text)
            return
        self.event("say", text=text, kind=kind)
        if self.speech:
            self.speech.say(text, kind, then)
        elif then:
            then()

    # ---- the drive ----

    def drive(self, place):
        """@place: one of route.PLACES, or None for the end"""
        with self.lock:
            was = self.guide
            if was:
                self.here = was.here
            self.guide = route.Guide(place, *self.here) if place else None
            if place and self.session:
                self.session.tell(0, 13, (1, 2))
            self.event("route", to=place[0] if place else None, metres=round(self.guide.left) if place else 0)
            self.told_turn = None
            if was and not place:
                self.send(NAVIGATION, 0x8003, (1, 2))
            elif place:
                self.send(NAVIGATION, 0x8003, (1, 1))
            self.touch_up()

    def guidance(self, s, focus):
        self.event("guidance", focus=focus)
        if focus == 1 and self.guide:                               # the radio's own navigation guides now
            self.drive(None)

    def navigation_asked(self, on):
        with self.lock:
            self.navigating, self.told_turn = on, None
            self.event("navigation", wanted=on)
            if on:
                self.send(NAVIGATION, 0x8003, (1, 1 if self.guide else 2))

    def tell_turn(self):
        if not self.navigating:
            return
        g, step = self.guide, self.guide.step
        value, unit, text = route.shown(g.distance)
        seconds = round(g.distance / g.speed)
        s, channel = self.channel(NAVIGATION)
        if not s:
            return
        interval = max(1.0, first(s.kinds[channel][1], 1) / 1000)
        now = time.monotonic()
        changed = self.told_turn is not step
        if self.form in ("old", "both") and changed:
            s.tell(channel, 0x8004, (1, step.road), (2, step.side), (3, step.event), (5, step.exit or None),
                   (6, step.travelled if step.exit else None))
        if self.form in ("new", "both") and changed:
            steps = [t for t in g.route.steps if t.at >= step.at][:3]
            s.tell(channel, 0x8006, *((1, pack((1, pack((1, t.kind), (2, t.exit or None), (3, t.travelled if t.exit else None))),
                                               (2, pack((1, t.road))), (4, pack((1, t.words.capitalize()))))) for t in steps),
                   (2, pack((1, g.route.address))))
        if not changed and now - self.told_distance < interval - .05:
            return
        self.told_turn, self.told_distance = step, now
        if self.form in ("old", "both"):
            s.tell(channel, 0x8005, (1, round(g.distance)), (2, seconds), (3, value), (4, unit))
        if self.form in ("new", "both"):
            far, far_unit, far_text = route.shown(g.left)
            left = round(g.left / g.speed)
            s.tell(channel, 0x8007, (1, pack((1, pack((1, round(g.distance)), (2, text.split()[0]), (3, unit))), (2, seconds))),
                   (2, pack((1, pack((1, round(g.left)), (2, far_text.split()[0]), (3, far_unit))),
                            (2, time.strftime("%H:%M", time.localtime(time.time() + left))), (3, left))), (3, pack((1, g.road))))

    def go_on(self, seconds):
        """A piece of the drive"""
        for new in self.guide.tick(seconds):
            if new == "rerouting":
                if self.told_turn != "rerouting":
                    self.told_turn = "rerouting"
                    self.event("rerouting")
                    if self.navigating:
                        self.send(NAVIGATION, 0x8003, (1, 3))
                return
            if new == "route" and self.navigating:
                self.send(NAVIGATION, 0x8003, (1, 1))
            elif new == "turn":
                step = self.guide.step
                self.event("turn", angle=round(step.angle), road=step.road, exit=step.exit, end=step.end)
            elif new.startswith("say "):
                self.announce(new[4:])
            elif new == "arrived":
                self.event("arrived", at=self.guide.route.name)
                self.message_shown("Navigation", "You have arrived: " + self.guide.route.name)
                self.drive(None)
                return
        self.tell_turn()

    # ---- calls. Their sound goes over Bluetooth in a car, so there is none here ----

    def ring(self, name="Test Caller", number="+15550100", kind="Mobile"):
        with self.lock:
            if self.call:                                           # one line is enough here
                self.message_shown("Missed call", name)
                return
            self.call = {"name": name, "number": number, "kind": kind, "state": RINGING, "since": time.monotonic(), "out": False}
            self.calls_changed("ringing")

    def dial(self, name, number, kind):
        with self.lock:
            if self.call:
                return
            self.call = {"name": name, "number": number, "kind": kind, "state": IN_CALL, "since": None, "out": True,
                         "asked": time.monotonic()}
            self.calls_changed("dialling")

    def answer(self):
        with self.lock:
            if self.call and self.call["state"] == RINGING:
                self.call.update(state=IN_CALL, since=time.monotonic())
                self.calls_changed("answered")

    def hang_up(self):
        with self.lock:
            if self.call:
                state, self.call, self.muted = self.call["state"], None, False
                self.calls_changed("refused" if state == RINGING else "ended")

    def calls_changed(self, what):
        self.event("call", state=what, name=self.call["name"] if self.call else None)
        if self.call:
            self.holds.add("call")
        else:
            self.holds.discard("call")
            if self.screens.name == "call":
                self.screens.back()
            if self.playing and not self.may("music"):
                self.ask_sound("music")
        self.tell_calls()
        self.tell_playing()
        self.touch_up()

    def call_seconds(self):
        c = self.call
        return int(time.monotonic() - c["since"]) if c and c["state"] == IN_CALL and c["since"] else 0

    def tell_calls(self):
        with self.lock:
            c = self.call
            fields = [(1, pack((1, c["state"]), (2, self.call_seconds()), (3, c["number"]), (4, c["name"]), (5, c["kind"])))] if c else []
            self.send(CALLS, 0x8001, *fields, (2, 3))

    # ---- the assistant ----

    def talk(self):
        """Begins to listen, or ends it"""
        with self.lock:
            if self.voice:
                if self.voice["state"] in ("asking", "listening"):
                    self.stop_listening()
                return
            if self.driving & NO_VOICE:
                self.message_shown("Assistant", "Not allowed at the moment")
                return
            s, channel = self.channel(MIC)
            self.voice = {"state": "asking", "since": time.monotonic(), "level": 0.0, "levels": [], "samples": 0, "peak": 0, "loud": 0}
            self.holds.add("assistant")
            self.screens.show("voice")
            if self.session:
                self.session.tell(0, 17, (1, 1))
            self.event("assistant", state="asking")
            self.ask_sound("assistant")
            self.tell_playing()
            if not s:
                self.finish_voice("This radio has no microphone")

    def heard(self, s, channel, data):
        samples = array.array("h")
        samples.frombytes(data[:len(data) // 2 * 2])
        if sys.byteorder == "big":
            samples.byteswap()
        with self.lock:
            v = self.voice
            if not v or v["state"] != "listening" or not samples:
                return
            peak = max(max(samples), -min(samples))
            v["samples"] += len(samples)
            v["peak"] = max(v["peak"], peak)
            v["level"] = max(peak / 32768, v["level"] * .8)
            v["levels"] = (v["levels"] + [peak / 32768])[-60:]
            if peak > 1500:
                v["loud"] = time.monotonic()
            self.touch_up()

    def stop_listening(self):
        v = self.voice
        s, channel = self.channel(MIC)
        if s and v["state"] == "listening":
            s.tell(channel, MIC_REQUEST, (1, 0))
        seconds, share = v["samples"] / 16000, 100 * v["peak"] // 32768
        self.voice_last = "Heard %.1f s, loudest %d %%" % (seconds, share)
        self.event("assistant", state="heard", seconds=round(seconds, 2), peak=v["peak"])
        v.update(state="answering", since=time.monotonic())
        self.announce("ok. i heard you. this is a test." if v["peak"] > 1500 else "i heard nothing.", "assistant",
                      lambda: self.finish_voice(self.voice_last))

    def finish_voice(self, text):
        with self.lock:
            if not self.voice:
                return
            self.voice, self.voice_last = None, text
            self.holds.discard("assistant")
            if self.session:
                self.session.tell(0, 17, (1, 2))
            if self.playing:
                self.ask_sound("music")
            else:
                self.give_sound_back()
            self.event("assistant", state="done", text=text)
            self.tell_playing()
            self.touch_up()

    def voice_goes_on(self, now):
        v = self.voice
        if v["state"] == "asking":
            s, channel = self.channel(MIC)
            if s and self.may("assistant") and not self.asked:
                v.update(state="listening", since=now, loud=now + 2)
                s.tell(channel, MIC_REQUEST, (1, 1), (2, 0), (3, 0), (4, 1))
                self.event("assistant", state="listening")
                self.touch_up()
            elif now - v["since"] > 5:
                self.finish_voice("The radio gave no answer about the sound")
        elif v["state"] == "listening" and (now - v["since"] > 10 or now - v["loud"] > 1.5):
            self.stop_listening()
        elif v["state"] == "answering" and now - v["since"] > 15:
            self.finish_voice(self.voice_last)

    # ---- the rest ----

    def message_shown(self, who, text):
        """A message over the picture for a few seconds; short while driving"""
        with self.lock:
            limit = 40 if self.driving & SHORT_MESSAGES else 160
            self.note = who[:40], text if len(text) <= limit else text[:limit - 1].rstrip() + "…", time.monotonic() + 6
            self.event("message", who=who, shown=self.note[1])
            self.touch_up()

    def screen_to_radio(self):
        """The way out: the radio shows its own screen, all else goes on"""
        s, channel = self.channel(SINK)
        if s and self.sink is not None:
            s.tell(self.sink, FOCUS_REQUEST, (1, 0), (2, 2), (3, 2))
            self.event("video_ask", mode=2)

    def screen_back(self):
        if self.session and self.sink is not None:
            self.session.tell(self.sink, FOCUS_REQUEST, (1, 0), (2, 1), (3, 0))
            self.event("video_ask", mode=1)

    def clock(self):
        last, minute = time.monotonic(), None
        while not self.stopped:
            time.sleep(.05 if self.guide and self.screens.name == "map" and self.focus else .1)      # the map moves
            now = time.monotonic()
            passed, last = now - last, now
            with self.lock:
                if self.guide:
                    self.go_on(passed)
                    if self.screens.name == "map":
                        self.dirty = True
                if self.voice:
                    self.voice_goes_on(now)
                if self.wish and not self.music and not self.holds:     # a radio without sound: the clock goes on alone
                    self.take(int(passed * sound.MUSIC_RATE))
                c = self.call
                if c and c["out"] and not c["since"] and now - c["asked"] > 3:
                    c["since"] = now
                    self.calls_changed("answered")
                elif c and c["state"] == RINGING and now - c["since"] > 30:
                    self.message_shown("Missed call", c["name"])
                    self.hang_up()
                if self.note and now > self.note[2]:
                    self.note, self.dirty = None, True
                if time.strftime("%H:%M") != minute:
                    minute, self.dirty = time.strftime("%H:%M"), True
                if now - self.second >= 1:
                    self.second = now
                    self.each_second(now)
                if self.dirty:
                    self.news.notify_all()

    def each_second(self, now):
        since, frames, size = self.counted
        self.stats.update(frames=self.frames, rate=round(frames / (now - since), 1), kilobits=round(size * 8e-3 / (now - since)))
        self.counted = [now, 0, 0]
        if self.playing:
            self.tell_playing()
            self.dirty = True
        if self.call:
            self.tell_calls()
            self.dirty = True
        if self.guide or self.screens.name == "test":
            self.dirty = True
        if self.session and self.focus:
            self.event("second", **self.stats, position=round(self.position, 2) if self.sounding else None)


class Player:
    """Sends sound as a telephone does: by the clock, a little ahead, and never more than the radio allows"""
    PIECE = {48000: 2048, 16000: 1024}

    def __init__(self, phone, s, channel, rate, voices):
        self.phone, self.s, self.channel, self.rate, self.voices = phone, s, channel, rate, voices
        self.piece = self.PIECE.get(rate, rate // 20)
        self.queue, self.sent, self.number, self.start = [], 0, 0, 0

    def begin(self):
        self.number += 1
        self.sent, self.start = 0, time.monotonic()
        self.s.start(self.channel, self.number)

    def put(self, data, seconds):
        """False: the session is over"""
        flow = self.s.flows[self.channel]
        waited, full = time.monotonic(), not flow.room()
        while not flow.wait(.5):
            if self.s.over:
                return False
            if time.monotonic() - waited > 3:
                self.phone.event("stalled", channel=self.channel)
                waited = time.monotonic()
        ahead = self.start + self.sent - LEAD - time.monotonic()
        if ahead > 0:
            time.sleep(ahead)
        elif full:                                                  # it plays more slowly than our clock goes: go by it
            self.start -= ahead
        elif -ahead > LEAD and self.sent > LEAD:                    # the radio has run out of sound
            self.phone.stats["late"] += 1
            self.phone.event("sound_late", channel=self.channel, seconds=round(-ahead - LEAD, 3))
            self.start -= ahead + LEAD
        self.s.media(self.channel, data, self.start + self.sent)
        self.sent += seconds
        return True

    def music(self):
        phone, loud, np = self.phone, 0.0, sound.np
        try:
            while not self.s.over:
                with phone.news:
                    if not phone.sounding:
                        phone.news.wait(.5)
                        continue
                self.begin()
                on = True
                while on and not self.s.over:
                    on = phone.sounding
                    speaking = phone.quiet or phone.speech and phone.speech.queue
                    want = 0 if not on else .25 if speaking else 1
                    song, at = phone.take(self.piece) if on else (phone.song(), phone.at)
                    part = song.part(at, self.piece)
                    if self.rate != sound.MUSIC_RATE:
                        part = part[::max(1, sound.MUSIC_RATE // self.rate)]
                    part = part * np.linspace(loud, want, len(part), dtype=np.float32)[:, None]
                    loud = want
                    if self.voices == 1:
                        part = part.mean(1)
                    if not self.put(sound.pcm(part), self.piece / sound.MUSIC_RATE):
                        return
                self.s.tell(self.channel, STOP)
        except (OSError, ValueError):                               # the link has ended
            pass

    def fitted(self, data):
        """Speech for a channel that wants another rate or two voices"""
        np = sound.np
        if self.rate != sound.SPEECH_RATE:
            samples = np.frombuffer(data, "<i2")
            count = len(samples) * self.rate // sound.SPEECH_RATE
            data = np.interp(np.arange(count) * sound.SPEECH_RATE / self.rate, np.arange(len(samples)), samples).astype("<i2").tobytes()
        return np.repeat(np.frombuffer(data, "<i2"), self.voices).tobytes()

    def say(self, text, kind, then):
        with self.phone.news:
            self.queue.append((text, kind, then))
            self.phone.news.notify_all()

    def speech(self):
        phone = self.phone
        try:
            while not self.s.over:
                with phone.news:
                    if not self.queue:
                        phone.news.wait(.5)
                        continue
                    text, kind, then = self.queue[0]
                    if not phone.may("speech") and kind == "speech":
                        phone.ask_sound("speech")
                    phone.news.wait_for(lambda: self.s.over or phone.may("speech"), 5)
                    allowed = phone.may("speech")
                if allowed and not self.s.over:
                    data = self.fitted((sound.chime() if kind == "speech" else b"") + sound.speak(text))
                    size, second = 2 * self.voices * self.piece, 2 * self.voices * self.rate
                    phone.event("speaking", text=text, seconds=round(len(data) / second, 2))
                    self.begin()
                    for at in range(0, len(data), size):
                        if not self.put(data[at:at + size], len(data[at:at + size]) / second):
                            return
                    self.s.tell(self.channel, STOP)
                    time.sleep(LEAD)
                else:
                    phone.event("not_said", text=text)
                with phone.news:
                    self.queue.pop(0)
                    if kind == "speech" and not self.queue and phone.sound_state == 7:
                        if phone.playing:                           # begun meanwhile
                            phone.ask_sound("music")
                        else:
                            phone.give_sound_back()
                if then:
                    then()
        except (OSError, ValueError):
            pass
