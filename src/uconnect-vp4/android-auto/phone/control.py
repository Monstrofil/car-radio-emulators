# SPDX-License-Identifier: GPL-2.0-or-later
"""Presses things without the radio: lines of text at a UNIX socket, from a script or typed. "help" lists them.

Each line gets an answer. At the socket it is a line of JSON: {"ok": true, "result": ...} or {"ok": false, "error": ...}."""
import json
import os
import random
import shlex
import socket
import stat
import struct
import threading
import time

from . import route
from .session import CONTROL, ENCRYPTED, FIRST, KEYS, KINDS, LAST, MIC, MIC_REQUEST, NEW_KINDS, REFUSALS, SENSORS, SINK, STOP
from .wire import pack, pictures

HELP = """\
press NAME                 a target on the screen, as "targets" names them
tap X Y [SECONDS]          the finger, on the visible 640x480; swipe X Y TO_X TO_Y [SECONDS]
key CODE|NAME              a key of Android's, or home, back, call, voice, next ...
show SCREEN                home, music, library, map, places, search, contacts, call, voice, test
state | targets | events   what there is, as JSON
shot FILE.png              the picture as it is sent, with its margins
play | pause | next | previous | track N | seek SECONDS
drive PLACE | drive off    a route, by a part of the name
turn                       to shortly before the next turn, then past it
leave                      off the route; it looks for a new one
speed KMH                  of the made-up drive
call [NAME] | dial NAME | answer | hangup
talk                       begin or end to speak to the assistant
say TEXT                   as a direction
message WHO TEXT
sensor NAME VALUE          as if the car said so: driving 27, night 1
battery PERCENT
car | return               ask for the radio's own screen; ask for the picture again
end [REASON]               say goodbye (1 user, 2 other phone, ...), but stay plugged in
cut | connect              pull the cable at the app's side; plug it in, or pull it for a moment
refuse version|certificate|silence|no    from the next session on
pings on|off, deaf on|off  stop answering pings, or everything
broken KIND [SEED]         unknown, nonsense, long, video, clear, frame, huge, channel, flood, fast, random
feed FILE.h264 [SEED]      its pictures in place of the app's own; with SEED about every fourth is damaged
wait SECONDS
expect EVENT [NAME=VALUE ...] [within SECONDS]    wait for it; it counts from the last match on (5 s)
quit"""


class Mistake(Exception):
    """A line that cannot be done, or an event that did not come"""


class Control:
    def __init__(self, phone, cable, log):
        self.phone, self.cable, self.log, self.busy = phone, cable, log, 0      # @busy: lines without an answer yet

    # ---- the ways in ----

    def serve(self, path):
        if os.path.lexists(path):
            if not stat.S_ISSOCK(os.lstat(path).st_mode):
                raise RuntimeError("%s exists and is no socket" % path)
            try:
                with socket.socket(socket.AF_UNIX) as s:
                    s.connect(path)
                raise RuntimeError("%s is in use" % path)
            except OSError:
                os.unlink(path)
        server = socket.socket(socket.AF_UNIX)
        old = os.umask(0o177)                               # for its owner only
        try:
            server.bind(path)
        finally:
            os.umask(old)
        server.listen(4)

        def accept():
            while True:
                link = server.accept()[0]
                threading.Thread(target=self.talk, args=(link,), daemon=True).start()
        threading.Thread(target=accept, daemon=True).start()

    def talk(self, link):
        mark = Mark(self.phone)
        try:
            with link, link.makefile("rw") as f:
                for line in f:
                    self.busy += 1
                    try:
                        answer = {"ok": True, "result": self.do(line, mark)}
                    except Mistake as error:
                        answer = {"ok": False, "error": str(error)}
                    finally:
                        self.busy -= 1
                    f.write(json.dumps(answer) + "\n")
                    f.flush()
        except (OSError, ValueError):
            pass

    def typed(self, lines, say):
        """From the keyboard"""
        mark = Mark(self.phone)
        while True:
            try:
                line = lines.readline()
            except OSError:                                 # in the background the terminal gives nothing
                return
            if not line:
                return
            try:
                result = self.do(line, mark)
                if result is not None:
                    say(result if isinstance(result, str) else json.dumps(result))
            except Mistake as error:
                say("? %s" % error)

    def script(self, path):
        """True if every line was done"""
        mark = Mark(self.phone)
        with open(path) as f:
            for number, line in enumerate(f, 1):
                try:
                    self.do(line, mark)
                except Mistake as error:
                    self.log("%s:%d: %s: %s" % (path, number, line.strip(), error))
                    return False
        self.log("the script is done")
        return True

    # ---- one line ----

    def do(self, line, mark):
        try:
            words = shlex.split(line, comments=True)
        except ValueError as error:
            raise Mistake(str(error)) from None
        if not words:
            return None
        act = getattr(self, "do_" + words[0], None)
        if not act:
            raise Mistake('"%s" is not known, see help' % words[0])
        try:
            return act(mark, *words[1:]) if words[0] in ("expect", "events") else act(*words[1:])
        except (TypeError, ValueError, OSError) as error:
            raise Mistake(str(error)) from None

    def do_help(self):
        return HELP

    def drawn(self):
        """The targets are those of the last picture, and nobody may have asked for one"""
        self.phone.screens.draw(self.phone.canvas)

    def do_press(self, name):
        with self.phone.lock:
            self.drawn()
            if not self.phone.screens.press(name):
                raise Mistake("no target %s, but: %s" % (name, " ".join(self.do_targets())))

    def do_targets(self):
        with self.phone.lock:
            self.drawn()
            return {t.name: [round(v) for v in t.box] for t in self.phone.screens.targets}

    def finger(self, action, x, y):
        p = self.phone
        with p.lock:
            self.drawn()
            left, top, w, h = p.visible()
            p.finger(action, round((left + x * w / 640) * p.touch_size[0] / p.width), round((top + y * h / 480) * p.touch_size[1] / p.height))

    def do_tap(self, x, y, seconds="0.08"):
        self.finger(0, float(x), float(y))
        time.sleep(float(seconds))
        self.finger(1, float(x), float(y))

    def do_swipe(self, x, y, to_x, to_y, seconds="0.4"):
        x, y, to_x, to_y = map(float, (x, y, to_x, to_y))
        self.finger(0, x, y)
        for i in range(1, 11):
            time.sleep(float(seconds) / 10)
            self.finger(2, x + (to_x - x) * i / 10, y + (to_y - y) * i / 10)
        self.finger(1, to_x, to_y)

    def do_key(self, code):
        codes = {name: number for number, name in KEYS.items()}
        code = codes.get(code) or int(code)
        self.phone.key(code, True)
        self.phone.key(code, False)

    def do_show(self, name):
        if not hasattr(self.phone.screens, "draw_" + name) or name == "town":
            raise Mistake("no screen " + name)
        with self.phone.lock:
            self.phone.screens.show(name)

    def do_state(self):
        p = self.phone
        with p.lock:
            g, c, song = p.guide, p.call, p.song()
            return {"session": bool(p.session and p.session.alive), "screen": p.screens.name, "video": p.focus,
                    "sound": p.sound_state, "music": {"title": song.title, "playing": p.playing, "sounding": p.sounding,
                                                      "position": round(p.position, 2), "seconds": song.seconds},
                    "route": g and {"to": g.route.name, "road": g.road, "distance": round(g.distance), "left": round(g.left),
                                    "turn": g.step.words, "into": g.step.road},
                    "call": c and {"name": c["name"], "state": c["state"], "seconds": p.call_seconds()},
                    "assistant": p.voice and p.voice["state"], "driving": p.driving, "night": p.night, "dark": p.dark,
                    "bluetooth": p.bluetooth, "stats": p.stats}

    def do_events(self, mark, count="20"):
        with self.phone.lock:
            return self.phone.events[-int(count):]

    def do_shot(self, path):
        with self.phone.lock:
            self.drawn()
            self.phone.canvas.png(path)

    # ---- what the phone does ----

    def do_play(self): self.phone.play(True)                        # noqa: E704
    def do_pause(self): self.phone.play(False)                      # noqa: E704
    def do_next(self): self.phone.next(1)                           # noqa: E704
    def do_previous(self): self.phone.next(-1)                      # noqa: E704
    def do_answer(self): self.phone.answer()                        # noqa: E704
    def do_hangup(self): self.phone.hang_up()                       # noqa: E704
    def do_talk(self): self.phone.talk()                            # noqa: E704
    def do_car(self): self.phone.screen_to_radio()                  # noqa: E704
    def do_return(self): self.phone.screen_back()                   # noqa: E704

    def do_track(self, number):
        if not 1 <= int(number) <= len(self.phone.tracks):
            raise Mistake("there are %d songs" % len(self.phone.tracks))
        self.phone.next(0, int(number) - 1)

    def do_seek(self, seconds):
        self.phone.seek(float(seconds) / self.phone.song().seconds)

    def do_drive(self, *name):
        name = " ".join(name).lower()
        if name == "off":
            self.phone.drive(None)
            return
        place = next((p for p in route.PLACES if name in p[0].lower()), None)
        if not place:
            raise Mistake("places: " + ", ".join(p[0] for p in route.PLACES))
        with self.phone.lock:
            self.phone.drive(place)
            self.phone.screens.show("map")

    def guide(self):
        if not self.phone.guide:
            raise Mistake("there is no route")
        return self.phone.guide

    def do_turn(self):
        with self.phone.lock:
            self.guide().skip()

    def do_leave(self):
        with self.phone.lock:
            self.guide().leave()

    def do_speed(self, kmh):
        with self.phone.lock:
            self.guide().speed = max(1, float(kmh)) / 3.6

    def do_call(self, *name):
        self.phone.ring(*([" ".join(name)] if name else []))

    def do_dial(self, *name):
        from .screens import CONTACTS
        who = next((c for c in CONTACTS if " ".join(name).lower() in c[0].lower()), None)
        if not who:
            raise Mistake("contacts: " + ", ".join(c[0] for c in CONTACTS))
        with self.phone.lock:
            self.phone.dial(*who)
            self.phone.screens.show("call")

    def do_say(self, *text):
        self.phone.announce(" ".join(text))

    def do_message(self, who, *text):
        self.phone.message_shown(who, " ".join(text))

    def do_sensor(self, name, value):
        number = next((n for n, s in SENSORS.items() if s == name), None)
        if number is None:
            raise Mistake("sensors: " + ", ".join(SENSORS.values()))
        self.phone.sensor(number, [int(value)])

    def do_battery(self, percent):
        self.phone.battery = max(0, min(100, int(percent)))
        if self.phone.session:
            self.phone.session.tell(0, 23, (1, self.phone.battery))
        self.phone.touch_up()

    # ---- the link, and its faults ----

    def session(self):
        s = self.phone.session
        if not s or s.over:
            raise Mistake("there is no session")
        return s

    def do_end(self, reason="1"):
        self.session().end(int(reason))

    def do_cut(self):
        self.cable.stay_away()
        self.cable.cut()

    def do_connect(self):
        self.cable.come_back()

    def do_refuse(self, what):
        if what not in REFUSALS + ("no",):
            raise Mistake("refuse %s or no" % ", ".join(REFUSALS))
        self.cable.refuse = None if what == "no" else what

    def do_pings(self, on):
        self.session().pings = on == "on"

    def do_deaf(self, on):
        self.session().deaf = on == "on"

    def do_broken(self, kind, seed="1"):
        """Mistakes to try on a radio. After clear, frame, huge and channel it may end the session"""
        s = self.session()
        new = [c for c in sorted(s.open) if s.kinds[c][0] in NEW_KINDS]
        if kind == "unknown":                                       # messages that nobody knows, on every channel
            s.tell(0, 999, (1, 1))
            for c in sorted(s.open):
                s.tell(c, 0x80f0, (1, 1), (77, "?"))
        elif kind == "nonsense":                                    # no protobuf, where that should not matter
            for c in new:
                for number in range(0x8001, 0x8009):
                    s.say(c, number, bytes((0x0a, 0xff, 0xff, 0x03, number & 255)))
                    s.say(c, number, b"")
        elif kind == "long":                                        # very long texts, some of them no UTF-8
            text = b"Long \xff\xfe\x00 " * 3000
            facts = {"now playing": (0x8003, pack((1, text), (2, text), (3, text), (4, text), (6, 1))),
                     "calls": (0x8001, pack(*((1, pack((1, 4), (2, 2 ** 32 - 1), (3, text), (4, text), (5, text))) for _ in range(9)))),
                     "navigation": (0x8004, pack((1, text), (2, 99), (3, 99), (5, -1), (6, 2 ** 40)))}
            for c in new:
                if KINDS[s.kinds[c][0]] in facts:
                    s.say(c, *facts[KINDS[s.kinds[c][0]]])
        elif kind == "video":                                       # no H.264
            c = self.picture_channel(s)
            for i in range(3):
                s.media(c, b"\0\0\0\1" + bytes((0x65 + i,)) + bytes(range(1, 256)) * 9)
        elif kind == "clear":                                       # not encrypted, where it must be
            c = sorted(s.open)[0]
            s.say(c, 0x8001, pack((1, 1)), 0)
        elif kind == "frame":                                       # says it is encrypted, but is not
            with s.sending:
                s.link.sendall(struct.pack(">BBH", 0, FIRST | LAST | ENCRYPTED, 64) + bytes(64))
        elif kind == "huge":                                        # the start of a message of 2 GB
            with s.sending:
                s.link.sendall(struct.pack(">BBHI", 1, FIRST | ENCRYPTED, 4, 0x7fffffff) + bytes(4))
        elif kind == "channel":                                     # one that was never offered
            s.say(max(s.kinds) + 9, 7, pack((1, 0), (2, 99)), ENCRYPTED | CONTROL)
        elif kind == "flood":                                       # more pictures than the radio allows
            c = self.picture_channel(s)
            for _ in range(40):
                s.media(c, b"\0\0\0\1\x09\xf0")
        elif kind == "fast":                                        # sound four times as fast as it is played
            for c in [c for c in s.flows if c != self.picture_channel(s)]:
                s.start(c, 77)
                for i in range(700):
                    s.media(c, struct.pack("<h", 3000 * (-1) ** (i % 2)) * 8192)
                    time.sleep(.01)
                s.tell(c, STOP)
        elif kind == "random":                                      # nearly right messages on all channels
            dice = random.Random(int(seed))
            for _ in range(400):
                self.nearly_right(s, dice)
        else:
            raise Mistake("broken unknown, nonsense, long, video, clear, frame, huge, channel, flood, fast or random")
        self.phone.event("broken", kind=kind)

    @staticmethod
    def nearly_right(s, dice):
        """One message, by chance. Only what ends a session is left out"""
        def anything(depth=0):
            kinds = [lambda: dice.choice((0, 1, 2, 3, 5, 7, 99, 480, 800, 2 ** 31, 2 ** 64 - 1)), lambda: dice.randbytes(dice.randrange(40)),
                     lambda: dice.choice(("Ann", "\u00fc" * 90, "a\tb\nc", "12.5", "")), lambda: anything(depth + 1)]
            data = pack(*((dice.randrange(1, 9), kinds[dice.randrange(4 if depth < 3 else 3)]()) for _ in range(dice.randrange(6))))
            if data and not dice.randrange(6):                      # cut off, or a wrong byte in it
                data = data[:dice.randrange(len(data))] if dice.randrange(2) else data.replace(data[:1], dice.randbytes(1), 1)
            return data
        c = dice.choice([0, *s.open])
        number = dice.choice((5, 7, 11, 12, 13, 17, 18, 19, 23, 99)) if not c else dice.choice((0, 1, *range(0x8000, 0x800a)))
        if c and s.kinds[c][0] == MIC and number == MIC_REQUEST:
            return                                                  # the car would listen for nothing
        flags = ENCRYPTED | (CONTROL if c and not dice.randrange(12) else 0)
        s.say(c, dice.choice((7, 8, 9)) if flags & CONTROL else number, anything(), flags)

    def do_feed(self, path, seed=None):
        s, p, dice = self.session(), self.phone, seed and random.Random(int(seed))
        c = self.picture_channel(s)
        with open(path, "rb") as f:
            parts = pictures(f.read())
        p.fed = True
        try:
            for i, part in enumerate(parts):
                if dice and i and not dice.randrange(4):
                    part = bytearray(part)
                    for _ in range(dice.choice((1, 3, 30))):
                        part[dice.randrange(6, len(part))] = dice.randrange(256)
                    part = bytes(part[:dice.randrange(6, len(part))]) if not dice.randrange(5) else bytes(part)
                if not s.flows[c].wait(5):
                    raise Mistake("the radio has stopped to take pictures after %d of %d" % (i, len(parts)))
                s.media(c, part)
                time.sleep(1 / p.rate)
        finally:
            with p.news:
                p.fed, p.fresh, p.dirty = False, True, True         # the app's own go on with a whole one
                p.news.notify_all()
        return len(parts)

    @staticmethod
    def picture_channel(s):
        for c in s.flows:
            if s.kinds[c][0] == SINK and next((v for n, v in s.kinds[c][1] if n == 1), 1) == 3:
                return c
        raise Mistake("no channel for pictures")

    # ---- for scripts ----

    def do_wait(self, seconds):
        time.sleep(float(seconds))

    def do_expect(self, mark, name, *facts):
        facts, limit = list(facts), 5.0
        if len(facts) > 1 and facts[-2] == "within":
            limit = float(facts[-1])
            del facts[-2:]
        wanted = dict(f.split("=", 1) for f in facts)

        def same(value, text):
            return str(value).lower() == text.lower()
        p, end = self.phone, time.monotonic() + limit
        with p.news:
            while True:
                while mark.at < p.events_gone + len(p.events):
                    e = p.events[max(0, mark.at - p.events_gone)]
                    mark.at += 1
                    if e["event"] == name and all(same(e.get(k), v) for k, v in wanted.items()):
                        return e
                left = end - time.monotonic()
                if left <= 0:
                    raise Mistake("%s did not come in %g s; the last events: %s"
                                  % (name, limit, ", ".join(e["event"] for e in p.events[-8:])))
                p.news.wait(left)

    def do_quit(self):
        self.cable.quit()


class Mark:
    """How far "expect" of one script has read the events"""
    def __init__(self, phone):
        self.at = phone.events_gone + len(phone.events)
