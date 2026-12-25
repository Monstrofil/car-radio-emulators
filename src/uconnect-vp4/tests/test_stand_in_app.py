# SPDX-License-Identifier: GPL-2.0-or-later
"""The stand-in app as a telephone (android-auto/STAND-IN-PHONE.md): its screens without a radio, and sessions with the
small radio of aa_radio.py, which has every channel. A part runs against aa-receiver, built for the PC.

Needs numpy, cryptography, cairo and ffmpeg with libx264 (AA_FFMPEG=... for another one than in the path)."""
import json
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "../android-auto")
APP = os.path.join(SRC, "stand_in_app.py")
sys.path[:0] = [SRC, HERE]
from phone import draw, encoder, route, sound                                       # noqa: E402
from phone.wire import first, numbers, pack, signed, unpack                         # noqa: E402
from aa_radio import BLUETOOTH, CALLS, ENCRYPTED, INPUT, MIC, MUSIC, NAVIGATION, PLAYING, SENSOR, SPEECH, VIDEO, Radio   # noqa: E402

try:
    if not sound.np:
        raise RuntimeError(sound.MISSING)
    draw.load()
    FFMPEG = encoder.find()
    MISSING = None
except RuntimeError as error:
    MISSING = str(error)


class Phone:
    """The app, running, with its control socket"""
    def __init__(self, folder, *options):
        self.path, self.log = os.path.join(folder, "control"), os.path.join(folder, "app.log")
        self.process = subprocess.Popen([sys.executable, APP, *options, "--control", self.path, "--log", self.log], cwd=folder,
                                        stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.link = socket.socket(socket.AF_UNIX)
        self.link.settimeout(60)
        for _ in range(200):
            try:
                self.link.connect(self.path)
                break
            except OSError:
                if self.process.poll() is not None:
                    raise RuntimeError(self.process.stderr.read()) from None
                time.sleep(.05)
        self.file = self.link.makefile("rw")

    def __call__(self, line, fails=False):
        self.file.write(line + "\n")
        self.file.flush()
        answer = json.loads(self.file.readline())
        assert answer["ok"] != fails, "%s: %s" % (line, answer)
        return answer.get("result", answer.get("error"))

    def close(self):
        self.file.close()
        self.link.close()
        self.process.terminate()
        try:
            error = self.process.communicate(timeout=10)[1]
        except subprocess.TimeoutExpired:
            self.process.kill()
            error = self.process.communicate()[1] + "did not end"
        return error


class Base(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)

    def path(self, name):
        return os.path.join(self.folder.name, name)

    def phone(self, *options):
        app = Phone(self.folder.name, *options)

        def end():
            self.assertEqual(app.close(), "")
        self.addCleanup(end)
        return app


class Parts(unittest.TestCase):
    def test_protobuf(self):
        self.assertEqual(pack((1, 0), (2, 7), (9, None)), b"\x08\0\x10\x07")
        self.assertEqual(pack((1, -10)).hex(), "08f6ffffffffffffffff01")
        self.assertEqual(signed(first(unpack(pack((1, -10))), 1)), -10)
        self.assertEqual(numbers(unpack(pack((2, 2), (2, b"\x04\x84\x01"))), 2), [2, 4, 132])     # one by one and packed
        self.assertEqual(unpack(b"\x0d1234\x11" + b"12345678" + b"\x18\x05"), [(3, 5)])
        for nonsense in b"\x0a\xff\x01", b"\x08", b"\x0b":
            with self.assertRaises((ValueError, IndexError)):
                unpack(nonsense)

    def test_routes(self):
        """From everywhere to everywhere, also after leaving the route, and what the turns are called"""
        for start in route.PLACES:
            for share in 0, .4, .9, 1:
                way = route.Guide(start)
                way.done = way.route.length * share
                for place in route.PLACES:
                    guide, news = route.Guide(place, *way.here), []
                    for second in range(600):
                        if second == 20:
                            guide.leave()
                        news += guide.tick(1)
                        if "arrived" in news:
                            break
                    self.assertIn("arrived", news)
                    self.assertEqual(news[0], "route")
        names = {route.Step(0, a, "").kind: route.Step(0, a, "").event for a in (0, -30, 30, -90, 90, -140, 140, -180, 180)}
        self.assertEqual(names, {36: 14, 5: 3, 6: 3, 7: 4, 8: 4, 9: 5, 10: 5, 11: 6, 12: 6})
        ring = next(s for s in route.Route(route.PLACES[2]).steps if s.exit)
        self.assertEqual((ring.exit, ring.travelled, ring.kind, ring.event), (3, 270, 35, 13))
        self.assertEqual([route.shown(m) for m in (344, 1931)], [(350000, 1, "350 m"), (1900, 3, "1.9 km")])

    @unittest.skipIf(MISSING, MISSING)
    def test_music_in_parts(self):
        """A song is the same however it is cut, and has no jumps where a bar begins"""
        import numpy as np
        song = sound.library()[0]
        whole = song.part(0, 400000)
        cut = np.concatenate([song.part(at, 7001) for at in range(0, 400000, 7001)])[:400000]
        self.assertLess(np.abs(whole - cut).max(), 1e-5)
        self.assertLess(np.abs(np.diff(whole[:, 0])).max(), .2)
        self.assertLess(np.abs(whole).max(), 1)


@unittest.skipIf(MISSING, MISSING)
class Alone(Base):
    """Without a radio"""
    def test_screens(self):
        app = self.phone("--headless")
        pictures = set()
        for name in "home music library map places search contacts call voice test".split():
            app("show " + name)
            for box in app("targets").values():
                x, y, w, h = box
                self.assertTrue(0 <= x and 0 <= y and x + w <= 640 and y + h <= 480, (name, box))
                self.assertGreaterEqual(min(w, h), 44, (name, box))
            app("shot s.png")
            with open(self.path("s.png"), "rb") as f:
                data = f.read()
            self.assertEqual(struct.unpack(">2I", data[16:24]), (800, 480))
            pictures.add(data)
        self.assertEqual(len(pictures), 10)

    def test_use(self):
        app = self.phone("--headless")
        app("tap 115 135")                                      # the tile of the music
        app("expect screen name=music")
        app("press play")
        app("wait 1.2")
        self.assertGreater(app("state")["music"]["position"], .8)
        app("press songs")
        self.assertIn("song_4", app("targets"))
        app("press down")
        app("press song_6")
        self.assertEqual(app("state")["music"]["title"], "Steady Tone")
        app("show places")
        app("press place_1")                                    # search with the keyboard
        for letter in "mill":
            app("press key_" + letter)
        app("press found_1")
        app("expect route to='Mill Station'")
        app("turn")
        app("expect say text='turn right'")
        app("key enter")                                        # the knob: first it shows where it is, then it goes
        app("call Someone Else")
        self.assertEqual(sorted(app("targets")), ["answer", "refuse"])
        app("key call")
        app("wait 1.1")
        self.assertEqual(app("state")["call"], {"name": "Someone Else", "state": 1, "seconds": 1})
        app("key 6")
        self.assertIsNone(app("state")["call"])
        for wrong in "press nothing", "rubbish", "track 99", "refuse x", "end", "expect never within 0.1", "tap 1", "say 'x":
            app(wrong, fails=True)

    def test_way_back(self):
        """Every screen has the home button, and the back key goes back step by step"""
        app = self.phone("--headless")
        for way in ("map", "places", "search"), ("music", "library", "voice"), ("map", "places", "map", "places"):
            app("show home")
            for name in way:
                app("show " + name)
                self.assertIn("home", app("targets"))
            back = []
            while app("state")["screen"] != "home":
                app("key back")
                back.append(app("state")["screen"])
            self.assertEqual(back, {"search": ["places", "map", "home"], "voice": ["library", "music", "home"], "places": ["map", "home"]}[way[-1]])

    def test_end_of_a_song(self):
        app = self.phone("--headless")
        app("track 6")
        app("seek 119")
        app("play")
        app("expect track number=0")
        self.assertLess(app("state")["music"]["position"], 2)

    def test_speaks_anything(self):
        for text in "", "...", "0", "12 metres", "123456", "\u00b2 \u0663", "Schule":
            self.assertEqual(len(sound.speak(text)) % 2, 0)

    def test_control_is_no_file(self):
        with open(self.path("mine"), "w") as f:
            f.write("keep")
        r = subprocess.run([sys.executable, APP, "--headless", "--control", self.path("mine")], capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1)
        with open(self.path("mine")) as f:
            self.assertEqual(f.read(), "keep")

    def test_driving(self):
        """No keyboard and shorter lists; by night another look"""
        app = self.phone("--headless")
        app("show search")
        app("sensor driving 27")
        app("expect screen name=home")
        app("show contacts")
        rows = [t for t in app("targets") if t.startswith("contact_")]
        self.assertEqual(rows, ["contact_1", "contact_2", "contact_3"])
        self.assertNotIn("down", app("targets"))
        app("show places")
        app("press place_1")
        self.assertEqual(app("state")["screen"], "places")
        app("show test")
        self.assertNotIn("end_session", app("targets"))
        app("message Ada '%s'" % ("many words " * 30))
        self.assertLessEqual(len(app("events 1")[0]["shown"]), 40)
        app("sensor night 1")
        self.assertTrue(app("state")["dark"])

    def test_script(self):
        for lines, status in (("show map\nexpect screen name=map\n# a comment\n", 0), ("expect never within 0.2\n", 1)):
            with open(self.path("script"), "w") as f:
                f.write(lines)
            r = subprocess.run([sys.executable, APP, "--headless", "--script", "script"], cwd=self.folder.name, capture_output=True,
                               text=True, timeout=30)
            self.assertEqual(r.returncode, status, r.stdout + r.stderr)

    def test_says_what_is_missing(self):
        r = subprocess.run([sys.executable, APP, "nowhere", "--ffmpeg", "/nonexistent"], capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1)
        self.assertIn("libx264", r.stderr)

    def test_command_line(self):
        self.phone("--headless")
        r = subprocess.run([sys.executable, APP, "--tell", self.path("control"), "message", "A Name", "two words"],
                           capture_output=True, text=True, timeout=30)
        self.assertEqual((r.returncode, r.stderr), (0, ""))
        r = subprocess.run([sys.executable, APP, "--tell", self.path("control"), "events", "1"], capture_output=True, text=True, timeout=30)
        self.assertEqual((json.loads(r.stdout)[0]["who"], json.loads(r.stdout)[0]["shown"]), ("A Name", "two words"))
        r = subprocess.run([sys.executable, APP, "--tell", self.path("control"), "nonsense"], capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1)


@unittest.skipIf(MISSING, MISSING)
class Sessions(Base):
    """With the small radio"""
    mistakes = False                                                            # does the radio make some?

    def both(self, *options, **radio):
        r = Radio(self.path("sock"), **radio)
        self.addCleanup(r.close)
        app = self.phone("sock", "--once", *options)

        def fine():
            self.assertIsNone(r.error)
            with open(app.log) as f:
                self.assertEqual("MISTAKE" in f.read(), self.mistakes)
        self.addCleanup(fine)
        return r, app

    def decoded(self, r, since=0):
        """The pictures as ffmpeg decodes them: a list of grey values, their messages, and what the stream is"""
        sent = r.got(VIDEO, 0, since)
        with open(self.path("v.h264"), "wb") as f:
            for m in sent:
                self.assertTrue(m.data[8:].startswith(b"\0\0\0\1\x09"))         # each begins with a delimiter
                f.write(m.data[8:])
        p = subprocess.run([*FFMPEG, "-v", "verbose", "-threads", "1", "-i", self.path("v.h264"), "-vsync", "passthrough", "-f", "rawvideo",
                            "-pix_fmt", "gray", "-"], capture_output=True, timeout=60)
        text = p.stderr.decode(errors="replace")
        self.assertNotIn("error while decoding", text)
        size = 800 * 480
        return [p.stdout[i:i + size] for i in range(0, len(p.stdout), size)], sent, text

    def test_picture(self):
        r, app = self.both()
        start = time.monotonic()
        r.next(VIDEO, 0)
        r.wait(lambda: False, 3)
        idle = len(r.got(VIDEO, 0))
        self.assertTrue(4 <= idle <= 12, idle)                                  # some a second, though nothing happens
        touched = time.monotonic()
        r.touch(0, 80 + 115, 135)                                               # the tile gets darker, before it opens
        r.wait(lambda: len(r.got(VIDEO, 0, touched)) > 1)
        released = time.monotonic()
        r.touch(1, 80 + 115, 135)
        app("expect screen name=music")
        r.wait(lambda: False, 1)
        frames, sent, text = self.decoded(r)
        self.assertEqual(len(frames), len(sent))
        self.assertIn("800x480", text)
        sets = re.search(b"\0\0\0\1\x67(..)", sent[0].data, re.DOTALL)[1]
        self.assertEqual((sets[0], sets[1] & 0x40), (66, 0x40))                  # constrained baseline: no B pictures
        self.assertEqual({len(re.findall(b"\0\0\0\1[\x01-\x65]", m.data[8:].replace(b"\0\0\0\1\x09", b""))) for m in sent}, {1})  # one slice
        self.assertNotEqual(frames[idle - 1], frames[-1])
        before, after = frames[idle - 1], [f for f, m in zip(frames, sent) if m.t < released][-1]
        inside, outside = 800 * 80 + 80 + 40, 800 * 300 + 80 + 40
        self.assertGreater(abs(before[inside] - after[inside]), 5)
        self.assertLess(abs(before[outside] - after[outside]), 4)
        self.assertEqual([f[800 * 20 + 20] for f in frames if f[800 * 20 + 20] > 20], [])       # the margin is black
        times = [struct.unpack(">Q", m.data[:8])[0] / 1e6 for m in sent]
        self.assertEqual(times, sorted(times))
        self.assertLess(times[-1] - times[0], time.monotonic() - start + 1)

    def test_focus(self):
        """No picture without the focus; then parameter sets and a whole picture first"""
        r, app = self.both()
        r.wait(lambda: len(r.got(VIDEO, 0)) > 2)
        r.say(VIDEO, 0x8008, (1, 2), (2, 1))
        app("expect video_focus focus=2")
        r.wait(lambda: False, .3)
        since = time.monotonic()
        app("show map")
        r.wait(lambda: False, 1.2)
        self.assertEqual(r.got(VIDEO, 0, since), [])
        r.say(VIDEO, 0x8008, (1, 1), (2, 1))
        m = r.next(VIDEO, 0, since)
        kinds = [m.data[at.end()] & 31 for at in re.finditer(b"\0\0\0\1", m.data)]
        self.assertEqual(kinds, [9, 7, 8, 5])
        r.wait(lambda: len(r.got(VIDEO, 0, since)) > 2)
        frames, sent, _ = self.decoded(r, since)
        self.assertEqual(len(frames), len(sent))
        app("show home")
        app("press tile_car")
        self.assertEqual(r.next(VIDEO, 0x8007).fields, [(1, 0), (2, 2), (3, 2)])
        app("return")
        self.assertEqual(r.next(VIDEO, 0x8007, match=lambda f: first(f, 2) == 1).fields, [(1, 0), (2, 1), (3, 0)])

    def test_acknowledgements(self):
        r, app = self.both(acknowledge=False, allowed=3)
        r.wait(lambda: len(r.got(VIDEO, 0)) >= 2)
        app("drive lake")
        r.wait(lambda: False, 1)
        self.assertEqual(r.most[VIDEO], 2)                                      # no more than its own limit
        r.acknowledge = True
        r.acknowledged(VIDEO, 2)
        r.wait(lambda: False, 2)
        self.assertGreater(len(r.got(VIDEO, 0)), 20)                            # the map moves
        self.assertLessEqual(r.most[VIDEO], 2)

    def test_other_size(self):
        """1280x720 without a margin: the same screens, larger, and a touch where it is seen"""
        r, app = self.both(video=pack((1, 3), (4, pack((1, 2), (2, 1), (5, 160)))))
        r.next(VIDEO, 0)
        r.tap(100 + 115 * 5 // 8, 135)                                          # 800x480 for the touches, as announced
        app("expect screen name=music")
        r.wait(lambda: len(r.got(VIDEO, 0)) > 2)
        with open(self.path("v.h264"), "wb") as f:
            f.write(b"".join(m.data[8:] for m in r.got(VIDEO, 0)))
        p = subprocess.run([*FFMPEG, "-i", self.path("v.h264"), "-f", "null", "-"], capture_output=True, text=True, timeout=30)
        self.assertIn("1280x720", p.stderr)

    def test_music(self):
        """An even tone comes without a gap and by the clock; the messages about it fit"""
        import numpy as np
        r, app = self.both()
        app("expect video_focus")
        app("track 6")
        app("play")
        self.assertEqual(r.next(0, 18).fields, [(1, 1)])
        r.wait(lambda: False, 4)
        titles = [first(m.fields, 1) for m in r.got(PLAYING, 0x8003)]
        self.assertEqual(titles, [b"Harbour Lamps", b"Steady Tone"])
        meta = r.got(PLAYING, 0x8003)[-1].fields
        self.assertEqual((first(meta, 2), first(meta, 6), first(meta, 4)[:8]), (b"Workshop", 120, b"\x89PNG\r\n\x1a\n"))
        told = [(m.t, m.fields) for m in r.got(PLAYING, 0x8001) if first(m.fields, 1) == 2]
        self.assertGreaterEqual(len(told), 4)
        parts = r.got(MUSIC, 0)
        for t, fields in told[1:]:                                              # what is shown is what was heard by then
            sent = sum(len(m.data) - 8 for m in parts if m.t <= t) / 192000
            self.assertAlmostEqual(first(fields, 3), sent - .25, delta=1.1)
        self.assertLessEqual(r.most[MUSIC], 4)
        x = np.frombuffer(b"".join(m.data[8:] for m in parts), "<i2")[::2].astype(float)[4800:]
        self.assertGreater(len(x), 3 * 48000)
        t = np.arange(len(x))
        z = (x * np.exp(-2j * np.pi * t / 48))[:len(x) // 48 * 48].reshape(-1, 48).mean(1)
        self.assertLess(np.abs(np.diff(np.unwrap(np.angle(z)))).max(), .01)     # the phase never jumps
        self.assertLess(np.ptp(np.abs(z)) / np.abs(z).mean(), .01)
        times = [struct.unpack(">Q", m.data[:8])[0] / 1e6 for m in parts]
        self.assertLess(max(abs(b - a - 2048 / 48000) for a, b in zip(times, times[1:])), .001)
        lead = [t - m.t for t, m in zip(times, parts)][5:]
        self.assertTrue(-.1 < min(lead) and max(lead) < .4, (min(lead), max(lead)))
        since = time.monotonic()
        r.key(85)
        self.assertEqual(first(r.next(PLAYING, 0x8001, since).fields, 1), 3)
        r.next(MUSIC, 0x8002, since)
        r.key(87)
        self.assertEqual(first(r.next(PLAYING, 0x8003, since).fields, 1), b"Harbour Lamps")

    def test_sound_focus(self):
        r, app = self.both()
        app("expect video_focus")
        app("drive mill")                                                       # another source plays: only an announcement
        app("say turn left")
        self.assertEqual(r.next(0, 18).fields, [(1, 3)])
        r.next(0, 18, match=lambda f: f == [(1, 4)])
        self.assertEqual(r.got(MUSIC, 0), [])
        self.assertTrue(16000 < sum(len(m.data) - 8 for m in r.got(SPEECH, 0)) < 96000)
        app("play")
        app("expect sound_focus state=1")
        r.next(MUSIC, 0)

        def told(state, music, sounding):
            since = time.monotonic()
            r.say(0, 19, (1, state), (2, 1))
            app("expect sound_focus state=%d" % state)
            r.wait(lambda: False, .4)
            quiet = time.monotonic()
            r.wait(lambda: False, .4)
            self.assertEqual(bool(r.got(MUSIC, 0, quiet)), sounding, state)
            self.assertEqual(first(r.got(PLAYING, 0x8001, since)[-1].fields, 1), music, state)
        told(5, 3, False)                                                       # a pause
        told(1, 2, True)                                                        # and on again
        loud = max(struct.unpack("<4096h", r.got(MUSIC, 0)[-1].data[8:]))
        told(4, 2, True)                                                        # more quietly
        self.assertLess(max(struct.unpack("<4096h", r.got(MUSIC, 0)[-1].data[8:])), loud)
        told(6, 2, True)                                                        # only music
        told(3, 3, False)                                                       # lost: not again by itself
        told(1, 2, True)                                                        # the user came back to Android Auto
        app("pause")
        told(3, 3, False)
        told(1, 3, False)                                                       # it was not playing
        told(5, 3, False)                                                       # a pause that ends with a loss
        told(3, 3, False)
        since = time.monotonic()
        app("play")                                                             # the user wants it: it asks again
        self.assertEqual(r.next(0, 18, since).fields, [(1, 1)])
        r.next(MUSIC, 0, since)

    def test_music_in_an_announcement(self):
        """Begun while a direction is spoken over another source: the sound is not given back"""
        r, app = self.both()
        r.next(SPEECH, 0x8000)
        r.wait(lambda: False, .3)
        app("say in 300 metres turn left")
        app("expect sound_focus state=7")
        r.grant = {}                                                            # slow: it answers after the announcement
        app("play")
        r.wait(lambda: False, 4)
        self.assertEqual([m.fields for m in r.got(0, 18)], [[(1, 3)], [(1, 1)]])
        r.say(0, 19, (1, 1), (2, 0))
        r.next(MUSIC, 0)

    def test_refused_sound(self):
        r, app = self.both(grant={1: 3, 2: 3, 3: 3, 4: 3})
        app("expect video_focus")
        app("play")
        app("expect sound_focus state=3")
        self.assertFalse(app("state")["music"]["playing"])
        app("talk")
        app("expect assistant state=done within 7")

    def test_navigation(self):
        r, app = self.both("--navigation", "both", start=False)
        app("expect video_focus")
        app("drive bakery")
        self.assertEqual(r.next(0, 13).fields, [(1, 2)])
        r.wait(lambda: False, .5)
        self.assertEqual([m for m in r.got(NAVIGATION, 0x8004) + r.got(NAVIGATION, 0x8005)], [])       # not before START
        r.raw(NAVIGATION, 0x8001, b"")
        turn = r.next(NAVIGATION, 0x8004).fields
        self.assertEqual(turn, [(1, b"Main Street"), (2, 2), (3, 4)])
        r.wait(lambda: False, 2.5)
        far = r.got(NAVIGATION, 0x8005)
        self.assertIn(len(far), (3, 4))                                         # about once a second, as the radio wants it
        self.assertTrue(all(b.t - a.t > .9 for a, b in zip(far, far[1:])))
        metres = [first(m.fields, 1) for m in far]
        self.assertEqual(metres, sorted(metres, reverse=True))
        self.assertEqual(len(r.got(NAVIGATION, 0x8004)), 1)                     # the turn only when it changes
        app("turn")
        app("turn")
        ring = r.next(NAVIGATION, 0x8004, match=lambda f: first(f, 3) == 13).fields
        self.assertEqual(ring, [(1, b"Kiln Lane"), (2, 1), (3, 13), (5, 3), (6, 270)])
        state = r.next(NAVIGATION, 0x8006, match=lambda f: unpack(first(unpack(first(f, 1)), 1)) == [(1, 35), (2, 3), (3, 270)]).fields
        self.assertEqual(unpack(first(state, 2)), [(1, b"7 Kiln Lane")])
        position = r.next(NAVIGATION, 0x8007, match=lambda f: unpack(first(f, 3)) != [(1, b"Quill Street")]).fields
        self.assertEqual(unpack(first(position, 3)), [(1, b"Main Street")])
        self.assertRegex(first(unpack(first(position, 2)), 2).decode(), r"^\d\d:\d\d$")
        app("leave")
        r.next(NAVIGATION, 0x8003, match=lambda f: f == [(1, 3)])
        since = time.monotonic()
        r.next(NAVIGATION, 0x8003, since, lambda f: f == [(1, 1)])
        r.next(NAVIGATION, 0x8004, since)
        since = time.monotonic()
        r.say(0, 14, (1, 1))                                                    # the radio navigates itself
        r.next(NAVIGATION, 0x8003, since, lambda f: f == [(1, 2)])
        self.assertIsNone(app("state")["route"])

    def test_example(self):
        """The script in the document"""
        with open(os.path.join(SRC, "STAND-IN-PHONE.md")) as f, open(self.path("example"), "w") as to:
            to.write(re.search(r"\n\n((?:    (?!stand_in).+\n)*    shot call.png\n)", f.read())[1].replace("    ", ""))
        r = Radio(self.path("sock"))
        self.addCleanup(r.close)
        app = self.phone("sock", "--once", "--script", "example")
        app("expect call state=ringing within 10")
        box = app("targets")["answer"]
        r.tap(80 + box[0] + box[2] // 2, box[1] + box[3] // 2)
        self.assertEqual(app.process.wait(20), 0)
        self.assertTrue(os.path.exists(self.path("call.png")))

    def test_calls(self):
        r, app = self.both()
        self.assertEqual(r.next(CALLS, 0x8001).fields, [(2, 3)])                # none at first
        app("play")
        app("expect sound_focus state=1")
        app("call 'Test Caller'")
        call = unpack(first(r.next(CALLS, 0x8001, match=lambda f: first(f, 1)).fields, 1))
        self.assertEqual(call, [(1, 4), (2, 0), (3, b"+15550100"), (4, b"Test Caller"), (5, b"Mobile")])
        since = time.monotonic()
        r.key(5)
        talking = r.next(CALLS, 0x8001, since, lambda f: first(unpack(first(f, 1, b"")), 2) >= 2)
        self.assertEqual(first(unpack(first(talking.fields, 1)), 1), 1)
        self.assertEqual(r.got(MUSIC, 0, since + 1), [])                        # the music waits, and a call has no sound here
        self.assertEqual(r.got(SPEECH, 0), [])
        since = time.monotonic()
        r.key(6)
        r.next(CALLS, 0x8001, since, lambda f: not first(f, 1))
        r.next(MUSIC, 0, since)
        app("dial ada")
        r.next(CALLS, 0x8001, since, lambda f: first(f, 1) and first(unpack(first(f, 1)), 4) == b"Ada Sample")
        r.say(CALLS, 0x8002, (1, pack((1, 6))), (2, "+15550101"))               # a button of the instrument cluster
        app("expect call state=ended")

    def test_assistant(self):
        r, app = self.both()
        app("expect video_focus")
        r.key(84)
        self.assertEqual(r.next(0, 17).fields, [(1, 1)])
        self.assertEqual(r.next(0, 18).fields, [(1, 2)])
        self.assertEqual(first(r.next(MIC, 0x8005).fields, 1), 1)
        heard = app("expect assistant state=heard within 10")
        self.assertEqual((heard["seconds"], heard["peak"]), (1.0, 8000))
        self.assertEqual(len(r.got(MIC, 0x8004)), 25)
        self.assertEqual(first(r.next(MIC, 0x8005, match=lambda f: not first(f, 1)).fields, 1), 0)
        r.next(SPEECH, 0)
        app("expect assistant state=done within 8")
        self.assertEqual([m.fields for m in r.got(0, 17)], [[(1, 1)], [(1, 2)]])
        self.assertEqual(r.got(0, 18)[-1].fields, [(1, 4)])                     # nothing played before: given back

    def test_bluetooth(self):
        r, app = self.both(paired=False)
        self.assertEqual(r.next(BLUETOOTH, 0x8001).fields, [(1, b"00:00:5E:00:53:02"), (2, 2)])
        self.assertEqual(r.next(BLUETOOTH, 0x8004).fields, [(1, 0)])
        self.assertEqual(app("state")["bluetooth"], "not paired")
        r.say(BLUETOOTH, 0x8002, (1, -11), (2, 0))
        app("expect bluetooth status=-11")

    def test_car(self):
        r, app = self.both()
        app("expect sensor name=driving value=0")
        app("show search")
        r.sensor(13, 27)
        r.sensor(10, 1)
        app("expect sensor name=night value=1")
        state = app("state")
        self.assertEqual((state["screen"], state["driving"], state["dark"]), ("home", 27, True))

    def test_without_new_channels(self):
        """As the receiver was before: no channels for titles, turns, calls and Bluetooth"""
        r, app = self.both(leave_out=(BLUETOOTH, PLAYING, NAVIGATION, CALLS, MIC, SENSOR))
        app("expect video_focus")
        app("play")
        app("drive mill")
        app("call")
        app("answer")
        app("hangup")
        app("talk")                                                             # there is no microphone
        app("expect assistant state=done within 3")
        self.assertTrue(app("state")["session"])

    def test_encoder_dies(self):
        """The picture does not just stand still: the session ends"""
        with open(self.path("coder"), "w") as f:
            f.write("#!/bin/sh\necho $$ >> pids\nexec %s \"$@\"\n" % " ".join(FFMPEG))
        os.chmod(self.path("coder"), 0o700)
        r, app = self.both("--ffmpeg", self.path("coder"))
        r.wait(lambda: len(r.got(VIDEO, 0)) > 2)
        with open(self.path("pids")) as f:
            coder = int(f.read().split()[-1])
        os.kill(coder, 9)
        r.next(0, 15)
        r.wait(lambda: r.over)
        self.assertTrue(r.over)

    def test_encoder_ends(self):
        """No program is left behind, also if the app is killed"""
        with open(self.path("coder"), "w") as f:
            f.write("#!/bin/sh\necho $$ >> pids\nexec %s \"$@\"\n" % " ".join(FFMPEG))
        os.chmod(self.path("coder"), 0o700)
        r, app = self.both("--ffmpeg", self.path("coder"))
        r.wait(lambda: len(r.got(VIDEO, 0)) > 2)
        r.say(VIDEO, 0x8008, (1, 2), (2, 1))
        r.say(VIDEO, 0x8008, (1, 1), (2, 1))                                    # a new encoder, the old one ends
        since = time.monotonic()
        r.wait(lambda: len(r.got(VIDEO, 0, since)) > 2)
        with open(self.path("pids")) as f:
            coders = f.read().split()[1:]                                       # the first one only listed the encoders
        self.assertEqual([os.path.exists("/proc/" + p) for p in coders], [False] * (len(coders) - 1) + [True])
        app.process.kill()
        app.process.wait()
        for _ in range(50):
            if not os.path.exists("/proc/" + coders[-1]):
                break
            time.sleep(.1)
        self.assertFalse(os.path.exists("/proc/" + coders[-1]))

    def test_channels_left_out(self):
        r, app = self.both("--leave-out", "calls", "--leave-out", "now playing")
        r.next(VIDEO, 0)
        opened = {m.channel for m in r.messages if m.flags & 4 and m.number == 7}
        self.assertEqual(opened, {VIDEO, MUSIC, SPEECH, INPUT, SENSOR, MIC, BLUETOOTH, NAVIGATION})

    def test_mistakes_of_the_radio(self):
        """What another telephone might not forgive is told, not hidden"""
        self.mistakes = True
        r, app = self.both("--leave-out", "calls")
        r.wait(lambda: len(r.got(VIDEO, 0)) > 2)
        for say, words in ((lambda: r.say(VIDEO, 0x8004, (1, 1), (2, 3)), "3 acknowledged that were not sent"),
                           (lambda: r.say(VIDEO, 0x8004, (1, 7), (2, 0)), "session 7"),
                           (lambda: r.say(MUSIC, 0x8004, (1, 1), (2, 0)), "session 1"),
                           (lambda: r.touch(0, 800, 10), "touch at 800,10"),
                           (lambda: r.key(66), "key 66"),
                           (lambda: r.say(CALLS, 0x8002, (1, 1)), "not open"),
                           (lambda: r.say(VIDEO, 0x8003, (1, 2), (2, 4)), "set up twice")):
            say()
            self.assertIn(words, app("expect radio_mistake")["what"])
        self.assertTrue(app("state")["session"])

    def test_in_the_clear(self):
        """After the handshake only pings may come without encryption"""
        r, app = self.both()
        app("expect video_focus")
        r.say(SENSOR, 0x8003, (13, pack((1, 0))), flags=0)
        r.wait(lambda: r.over)
        self.assertTrue(r.over)

    def test_not_ready(self):
        """A channel that is not ready gets nothing"""
        r, app = self.both(ready=1)
        r.wait(lambda: False, 1)
        self.assertEqual([m for m in r.messages if m.channel in (VIDEO, MUSIC) and m.number < 0x8000 and not m.flags & 4], [])
        r.say(VIDEO, 0x8003, (1, 2), (2, 4))
        r.say(VIDEO, 0x8008, (1, 1), (2, 0))
        r.next(VIDEO, 0)

    def test_pings(self):
        r, app = self.both()
        r.next(0, 11, match=lambda f: first(f, 1) > 0)
        for flags in 0, ENCRYPTED:                                              # answered as asked
            since = time.monotonic()
            r.say(0, 11, (1, 1000000), flags=flags)
            m = r.next(0, 12, since)
            self.assertEqual((m.fields, m.flags & ENCRYPTED), ([(1, 1000000)], flags))
        app("pings off")
        since = time.monotonic()
        r.say(0, 11, (1, 5))
        r.wait(lambda: False, 1.5)
        self.assertEqual(r.got(0, 12, since) + r.got(0, 11, since + .1), [])
        app("deaf on")
        since = time.monotonic()
        r.key(3)
        r.wait(lambda: False, .5)
        self.assertFalse([e for e in app("events") if e["event"] == "key"])

    def test_silent_radio(self):
        """A radio that no longer answers is given up after 15 s"""
        r, app = self.both()
        app("expect video_focus")
        r.answers_pings = False
        r.wait(lambda: False, 6)
        self.assertFalse(app("state")["session"])
        r.wait(lambda: r.over, 14)
        self.assertTrue(r.over)

    def test_goodbye(self):
        r, app = self.both()
        app("expect video_focus")
        app("end 2")
        self.assertEqual(r.next(0, 15).fields, [(1, 2)])
        r.wait(lambda: r.over)
        self.assertTrue(r.over)
        self.assertEqual(r.messages[-1].number, 15)                             # after a goodbye it says nothing more
        self.assertEqual(app.process.wait(10), 0)                               # --once

    def test_goodbye_of_the_radio(self):
        r, app = self.both()
        app("expect video_focus")
        r.say(0, 15, (1, 1))
        app("expect goodbye reason=1")
        r.next(0, 16)
        r.wait(lambda: r.over)
        self.assertTrue(r.over)
        self.assertEqual(r.messages[-1].number, 16)

    def test_refusals(self):
        for what in "version", "certificate", "silence":
            with self.subTest(what), tempfile.TemporaryDirectory() as folder:
                r = Radio(os.path.join(folder, "sock"))
                app = Phone(folder, "sock", "--once", "--refuse", what)
                try:
                    r.wait(lambda: r.over, 2)
                    self.assertEqual([m for m in r.messages if m.number == 5], [])
                    self.assertEqual(r.over, what != "silence")
                    if what != "silence":
                        app.process.wait(5)                                     # it hangs up itself
                    if what == "certificate":
                        self.assertIn("ALERT", str(r.refused))
                    elif what == "silence":
                        self.assertEqual(r.messages, [])
                finally:
                    app.close()
                    r.close()

    def test_nonsense_from_the_radio(self):
        """The new channels may say anything; it goes on"""
        r, app = self.both()
        app("expect video_focus")
        rnd = random.Random(1)
        for channel in BLUETOOTH, PLAYING, NAVIGATION, CALLS:
            for number in range(0x8001, 0x8009):
                r.raw(channel, number, rnd.randbytes(rnd.choice((0, 3, 40))))
        r.say(0, 999, (1, 1))
        r.say(VIDEO, 0x80f0, (1, 1))
        r.raw(PLAYING, 9, b"", ENCRYPTED | 4)                                   # closes it
        r.key(3)
        app("expect key code=3")
        since = time.monotonic()
        app("play")
        r.wait(lambda: False, .5)
        self.assertEqual(r.got(PLAYING, 0x8001, since), [])


@unittest.skipIf(MISSING, MISSING)
@unittest.skipUnless(shutil.which("gcc") and shutil.which("openssl") and os.path.exists("/usr/include/openssl/ssl.h"),
                     "needs gcc and OpenSSL's headers")
class Receiver(Base):
    """Against session.c of aa-receiver, built as in test_android_auto.py"""
    @classmethod
    def setUpClass(cls):
        cls.built = tempfile.TemporaryDirectory()
        cls.rx = os.path.join(cls.built.name, "rx")
        extra = [f for f in sorted(os.listdir(SRC)) if f.endswith(".c") and not f.endswith("_qnx.c")]
        subprocess.run(["gcc", "-g", "-O1", "-Wno-unused-parameter", "-fsanitize=address,undefined", "-I", os.path.join(SRC, "../platform"), "-o", cls.rx] +
                       [os.path.join(SRC, f) for f in extra + ["../platform/control.c", "../platform/show.c", "../platform/turn.c"]] + ["-lssl", "-lcrypto", "-lpthread", "-lm"], check=True)
        subprocess.run([os.path.join(SRC, "make-test-cert.sh"), cls.built.name], check=True, stdout=subprocess.DEVNULL)

    @classmethod
    def tearDownClass(cls):
        cls.built.cleanup()

    def session(self, *options):
        cert = [os.path.join(self.built.name, "radio." + s) for s in ("pem", "key")]
        log = open(self.path("rx.log"), "w")
        self.addCleanup(log.close)
        rx = subprocess.Popen([self.rx, "--cert", cert[0], "--key", cert[1], "--insecure", "sock"], cwd=self.folder.name,
                              stdout=log, stderr=log)

        def end():
            if rx.poll() is None:
                rx.kill()
            rx.wait()
        self.addCleanup(end)
        return rx, self.phone("sock", "--once", *options)

    def test_session(self):
        rx, app = self.session()
        app("expect video_focus focus=1")
        app("expect touch action=1")                                            # host.c touches the first picture
        app("expect reaction")
        app("play")
        app("expect sound_focus state=1")
        app("wait 1.5")
        app("end")
        self.assertEqual(rx.wait(10), 0)
        with open(self.path("rx.log")) as f:
            self.assertIn("the phone ends the session", f.read())
        p = subprocess.run([*FFMPEG, "-v", "error", "-i", self.path("video.h264"), "-f", "null", "-"], capture_output=True, text=True)
        self.assertEqual(p.stderr, "")
        self.assertGreater(os.path.getsize(self.path("sound4.raw")), 192000)
        with open(app.log) as f:
            self.assertNotIn("MISTAKE", f.read())

    def test_refused_certificate(self):
        """What the receiver sees of an app that does not know the radio's certificate, as the genuine one"""
        rx, _ = self.session("--refuse", "certificate")
        self.assertEqual(rx.wait(10), 0)
        with open(self.path("rx.log")) as f:
            self.assertRegex(f.read(), "the TLS handshake failed: .*unknown ca")

    def test_mistakes(self):
        """None of the app's mistakes may crash the receiver; after the harmless ones the session goes on"""
        for kind in "unknown", "nonsense", "long", "video", "flood", "fast", "random", "clear", "frame", "huge", "channel":
            with self.subTest(kind):
                self.folder = tempfile.TemporaryDirectory()
                self.addCleanup(self.folder.cleanup)
                rx, app = self.session()
                app("expect touch action=1 within 10")
                app("broken " + kind)
                app("wait 0.5")
                if kind in ("unknown", "nonsense", "long", "video", "flood", "fast"):
                    self.assertIsNone(rx.poll())
                    app("end")
                app.close()
                self.assertEqual(rx.wait(10), 0)
                with open(self.path("rx.log")) as f:
                    self.assertNotRegex(f.read(), "ERROR: AddressSanitizer|runtime error")


if __name__ == "__main__":
    unittest.main()
