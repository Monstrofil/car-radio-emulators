#!/usr/bin/env python3
"""One drive with Android Auto or CarPlay in the emulated radio, from a cold start on, with a picture of each step.

SPDX-License-Identifier: GPL-2.0-or-later
It starts the image that CMC_VM names (made with ../android-auto/overlay.sh --insecure) without keeping its changes, touches
its screen, turns its knobs and drives its car with "cmc-vm", and presses things in the stand-in telephone. It checks what the
telephone notices, how loud the radio is, and whether the radio's screen shows the telephone's picture. What else is on the
pictures is for somebody to look at. They show the maker's interface: do not publish them. It takes about 6 minutes.
Needs what cmc-vm and the stand-in need, see STAND-IN-PHONE.md.
With --carplay the telephone is ../carplay/stand_in_app.py at the radio's OTG port, and the radio has the stand-in for Apple's chip; the
image is one of "overlay.sh --carplay". What has no public description is left out: night and driving, the wheel's button for the assistant.
"""
import argparse
import ctypes
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import wave

import numpy

HERE = os.path.dirname(os.path.abspath(__file__))
VP4 = os.path.join(HERE, "..")
BAR = 396                                               # rows above the radio's bar with the buttons to its pages
RADIO, MEDIA, APPS = (51, 435), (140, 435), (319, 435)
ENTRY = 116, 108                                        # the telephone's on the page of the apps, by the alphabet: its picture
MIDDLE, RIGHT = (320, 352), (445, 352)                  # below a song: pause or play, next
AGAIN = 320, 350                                        # the button on the telephone's page after its end


def pixels(path):
    """height x width x 3, as whole numbers"""
    lib = ctypes.CDLL("libcairo.so.2")
    lib.cairo_image_surface_create_from_png.restype = lib.cairo_image_surface_get_data.restype = ctypes.c_void_p
    s = ctypes.c_void_p(lib.cairo_image_surface_create_from_png(path.encode()))
    if lib.cairo_surface_status(s):
        raise Wrong("no picture in " + path)
    h, stride = lib.cairo_image_surface_get_height(s), lib.cairo_image_surface_get_stride(s)
    data = ctypes.string_at(ctypes.c_void_p(lib.cairo_image_surface_get_data(s)), h * stride)
    width = lib.cairo_image_surface_get_width(s)
    lib.cairo_surface_destroy(s)
    return numpy.frombuffer(data, numpy.uint8).reshape(h, stride // 4, 4)[:, :width, 2::-1].astype(int)


class Wrong(Exception):
    """A step did not go as it should"""


class Car:
    """The radio, which "cmc-vm" runs, and the telephone, which is the stand-in app"""

    def __init__(self, out, cropped, early=False, carplay=False):
        self.out, self.cropped, self.early, self.carplay = os.path.abspath(out), cropped, early, carplay
        self.app = self.link = self.radio = None
        self.count, self.lost, self.problems = 0, 0, []
        self.options = []                                   # more for the stand-in app
        self.program = "carplay/stand_in_app.py" if carplay else "android-auto/stand_in_app.py"
        os.makedirs(self.out, exist_ok=True)

    # ---- the radio ----

    def vm(self, *words):
        r = subprocess.run([os.path.join(VP4, "cmc-vm"), *map(str, words)], capture_output=True, text=True, timeout=60)
        if r.returncode:
            raise Wrong("cmc-vm %s: %s" % (" ".join(map(str, words)), r.stderr.strip()))
        return r.stdout

    def start(self):
        more = {}
        if self.carplay:
            subprocess.run([os.path.join(VP4, "carplay/make-test-chip.sh"), self.file("chip")], check=True, stdout=subprocess.DEVNULL)
            more = {"CMC_CHIP": self.file("chip"), "CMC_OTG_ID": "low"}
        self.radio = subprocess.Popen(
            [os.path.join(VP4, "cmc-vm"), "run", "-n"], stdin=subprocess.PIPE, stdout=open(self.file("console.log"), "w"),
            stderr=subprocess.STDOUT, start_new_session=True,
            env={**os.environ, **more, "CMC_FILES": self.out, "CMC_DISPLAY": "none", "CMC_AUDIO": "wav,path=" + self.file("sound.wav")})

    def stop(self):
        if self.app:
            self.app.terminate()
        if self.radio:
            subprocess.run([os.path.join(VP4, "cmc-vm"), "monitor", "quit"], capture_output=True)
            self.radio.wait(30)

    def file(self, name):
        return os.path.join(self.out, name)

    def screen(self, name="now"):
        self.vm("shot", self.file(name + ".png"))
        return pixels(self.file(name + ".png"))

    def touch(self, place, seconds=None):
        self.vm("touch", *map(round, place), *([seconds] if seconds else []))

    def sound(self, seconds=1.5):
        """How loud the radio has been from now on: 0 to 32767"""
        before = os.path.getsize(self.file("sound.wav"))
        time.sleep(seconds)
        with open(self.file("sound.wav"), "rb") as f:
            f.seek(before + -before % 4)
            data = f.read()
        return int(numpy.abs(numpy.frombuffer(data[:len(data) // 4 * 4], "<i2").astype(int)).max(initial=0))

    # ---- the telephone ----

    def plug(self, *port):
        """Plugs it in. Its app is started once, and finds the cable by itself later"""
        if self.carplay and self.app:
            self.tell("connect")
            return
        path = (self.vm("otg") if self.carplay else self.vm("phone", "plug", *port)).rpartition(": ")[2].strip()
        if self.app:
            return
        app = [self.program, path] + (["--trust", self.file("chip/test.pem")] if self.carplay else [])
        self.app = subprocess.Popen(
            [os.path.join(VP4, app[0]), *app[1:], "--control", self.file("app"), "--events", self.file("events"),
             "--log", self.file("app.log"), *self.options], stdin=subprocess.DEVNULL)
        for _ in range(50):
            try:
                self.link = socket.socket(socket.AF_UNIX)
                self.link.connect(self.file("app"))
                self.answers = self.link.makefile("r")
                return
            except OSError:
                time.sleep(.1)
        raise Wrong("the app does not start")

    def unplug(self):
        if self.carplay:
            self.tell("cut")
        else:
            self.vm("phone", "unplug")

    def tell(self, line):
        self.link.sendall(line.encode() + b"\n")
        answer = json.loads(self.answers.readline() or '{"ok": false, "error": "the app has ended"}')
        if not answer["ok"]:
            raise Wrong("%s: %s" % (line, answer["error"]))
        return answer["result"]

    def expect(self, what, seconds=12):                     # on a busy PC the radio is slow
        return self.tell("expect %s within %s" % (what, seconds))

    def state(self):
        return self.tell("state")

    def place(self, name):
        """Where a button of the app is on the radio's screen"""
        targets = self.tell("targets")
        if name not in targets:
            raise Wrong("the app has no button %s, but %s" % (name, " ".join(targets)))
        x, y, w, h = targets[name]
        x, y = x + w / 2, y + h / 2                     # of 640x480, which are drawn over all that is seen
        return (x, y * BAR / 480) if self.cropped else (x, 12 + y * 384 / 480)

    def finger(self, place, what):
        """Touches until the telephone notices: while the radio is busy it loses a short touch now and then"""
        for i in range(3):
            self.touch(place() if callable(place) else place)
            try:
                return self.expect(what, 4)
            except Wrong:
                if i == 2:
                    raise
                self.lost += 1

    def hold(self, button, what, seconds=6):
        """Holds a button at the wheel. A radio that is busy may take that for a short press: then once more"""
        for i in range(3):
            self.vm("wheel", button, "long")
            try:
                return self.expect(what, seconds)
            except Wrong:
                if i == 2:
                    raise
                self.lost += 1

    def away(self, seconds=12):
        """Waits until the telephone knows that it is not seen. It may have been told already"""
        end = time.time() + seconds
        while [e for e in self.tell("events 2000") if e["event"] == "video_focus"][-1]["focus"] != 2:
            if time.time() > end:
                raise Wrong("the telephone still has the screen")
            time.sleep(.2)

    def phone_button(self, state, again=None):
        """The wheel's phone button, pressed for a moment, for a call. While the radio is busy it may count that as a long press, which
        refuses the call, or closes the page: then once more, for another call"""
        for i in range(3):
            self.vm("wheel", "phone")
            try:
                return self.expect("call state=" + state, 6)
            except Wrong:
                if i == 2:
                    raise
                self.lost += 1
                if again and not self.state()["call"]:
                    self.tell(again)

    def press(self, name):
        self.finger(lambda: self.place(name), "press target=" + name)     # each time anew: a list gets shorter when the car drives

    def difference(self, rows=0):
        """Between what the app draws and what the radio shows below its first @rows rows: the mean over all dots, of 255"""
        self.tell("shot " + self.file("app.png"))
        theirs, ours = pixels(self.file("app.png")), self.screen()[:BAR]
        if ours.shape != (BAR, 640, 3):
            return 255.                                     # the radio is starting
        if self.cropped:
            theirs = theirs[42:438, 80:720]
        else:                                           # the mean of what lies below each of our dots, roughly
            y, x = (numpy.arange(384 * 4) * 480 // (384 * 4)), (numpy.arange(640 * 4) * 800 // (640 * 4))
            theirs = theirs[y][:, x].reshape(384, 4, 640, 4, 3).mean(axis=(1, 3))
            theirs = numpy.concatenate([numpy.zeros((12, 640, 3)), theirs])
        return float(numpy.abs(theirs - ours)[rows:].mean())

    def seen(self, yes=True, seconds=12):
        """Waits until the radio shows the app's picture, or something else"""
        end = time.time() + seconds
        while True:
            d = self.difference()
            if (d < 6) == yes:
                return d
            if time.time() > end:
                raise Wrong("the radio %s the app's picture (difference %.1f)" % ("does not show" if yes else "still shows", d))
            time.sleep(.3)

    # ---- the steps ----

    def picture(self, name):
        """For whoever looks at the drive later"""
        self.count += 1
        self.screen("%02d-%s" % (self.count, name))
        self.last = self.file("%02d-%s.png" % (self.count, name))

    def hears(self, least, what):
        """A radio that is busy changes over late: it has 10 s, and the drive's report says so"""
        start = time.time()
        while True:
            late, level = time.time() - start, self.sound()
            if level >= least:
                return "%s, level %d" % (what, level) + (", %.0f s late" % late if late > 1 else "")
            if late > 10:
                raise Wrong("%s: silence, or nearly (%d)" % (what, level))

    def step(self, act):
        text, start = act.__doc__.splitlines()[0], time.time()
        try:
            facts = act() or ""
            verdict = "ok"
        except (Wrong, subprocess.TimeoutExpired) as error:
            facts, verdict = str(error), "WRONG"
            self.problems.append(text)
            try:
                self.picture(act.__name__ + "-wrong")
            except (Wrong, OSError):
                pass
        print("%-5s %5.1f s  %s%s" % (verdict, time.time() - start, text, facts and "\n              " + facts), flush=True)

    def wait_until_ready(self):
        """The radio starts, up to its own interface"""
        if self.early:
            time.sleep(2)
            self.plug()
        before, calm, end = None, 0, time.time() + 240
        while calm < 3:                                     # the bar with the buttons to its pages is there, and stays
            time.sleep(2)
            if time.time() > end:
                raise Wrong("no interface after 4 minutes")
            try:
                bar = self.screen()[BAR + 4:]
            except (Wrong, OSError):                        # the first pictures may have another size
                continue
            calm = calm + 1 if before is not None and bar.max() > 100 and numpy.abs(bar - before).mean() < 3 else 0
            before = bar
        # Its last services start 40 to 100 s later. Until then the processor is full for seconds at a time: all pages stand
        # still, buttons get lost, and a button that is held counts as a short press
        while not self.early and time.time() < end:
            with open(self.file("console.log"), errors="replace") as f:
                if "manager.AMS just appeared" in f.read():
                    time.sleep(8)
                    break
            time.sleep(1)
        self.vm("volume", 20)
        self.picture("start")

    def no_phone(self):
        """The telephone's page without a telephone"""
        self.touch(APPS)
        time.sleep(2)
        self.picture("apps")
        self.touch(ENTRY)
        time.sleep(2)
        self.picture("no-phone")
        self.our_page()

    def our_page(self):
        """Its symbol, a telephone with a white edge, is where only our page has something white"""
        edge = self.screen()[75:170, 288:352]
        if (edge[:, :12].min(axis=2) > 150).sum() < 100 or (edge[:, -12:].min(axis=2) > 150).sum() < 100:
            raise Wrong("this is not the telephone's page")

    def plug_in(self):
        """The telephone is plugged in, and its picture comes by itself"""
        if self.early:                                      # it has been from the start on
            self.seen(seconds=90)
            self.picture("home")
            if self.state()["driving"]:
                raise Wrong("the car stands in P, but the telephone thinks that it drives")
            return
        self.touch(RADIO)
        start = time.time()
        self.plug()
        time.sleep(1.5)
        self.picture("found")
        self.expect("session state=begun", 25)
        begun = time.time() - start
        self.seen()
        self.picture("home")
        return "session after %.1f s, picture after %.1f s" % (begun, time.time() - start)

    def music(self):
        """Music from the telephone, played by touch"""
        self.press("tile_music")
        time.sleep(.5)
        self.press("play")
        self.expect("sound_focus state=1")
        time.sleep(1.5)
        self.seen()
        self.picture("music")
        return self.hears(500, "music")

    def now_playing(self):
        """The radio's own media page: what plays, and its buttons for pause and next"""
        self.touch(MEDIA)
        self.expect("video_focus focus=2")
        time.sleep(2.5)
        self.picture("now-playing")
        self.touch(MIDDLE)
        self.expect("music state=pause")
        time.sleep(1.5)
        self.picture("paused")
        self.touch(MIDDLE)
        self.expect("music state=play")
        self.touch(RIGHT)
        self.expect("track number=1")
        time.sleep(2.5)
        self.picture("next-song")
        return self.hears(500, "music")

    def radio_plays(self):
        """The first touch only opens the radio's page while the telephone plays"""
        self.touch(RADIO)
        time.sleep(3)
        if not self.state()["music"]["sounding"]:
            raise Wrong("the telephone's music has stopped at the radio's page")
        self.picture("radio-page")
        self.touch(RADIO)

    def fm(self):
        """FM, and back to the telephone: it stays silent until the user wants music again"""
        self.radio_plays()
        self.expect("sound_focus state=3", 8)
        time.sleep(2)
        self.picture("fm")
        facts = self.hears(30, "FM")
        self.hold("phone", "video_focus focus=1")
        self.seen()
        self.picture("back-from-fm")
        if self.state()["music"]["sounding"]:
            raise Wrong("the telephone's music took the sound from FM by itself")
        self.press("play_bar")
        self.expect("sound_focus state=1")
        time.sleep(1)
        return facts + "; " + self.hears(500, "music again")

    def volume(self):
        """The volume's bar at the top: the picture keeps its place, and a touch its aim. And mute"""
        self.vm("volume", 6)                                # the radio shows it only after five steps or more, on its own pages too
        time.sleep(.8)
        self.picture("volume")
        d = self.difference(44)
        if pixels(self.file("now.png"))[:42].mean() > 60:   # the telephone's is light by day
            raise Wrong("the radio's bar with the volume is not seen")
        self.tell("show test")
        self.aim([(320, 200), (600, 250)])              # where the test page has no button
        self.vm("volume", -6)
        time.sleep(.8)
        self.aim([(60, 60)])
        if d > 6:
            raise Wrong("the picture has moved (difference %.1f)" % d)
        time.sleep(3)
        self.seen()
        self.vm("button", "mute")
        time.sleep(1.5)
        self.picture("muted")
        if self.screen()[:42].mean() > 60:
            raise Wrong("the radio's sign for mute is not seen")
        silent = self.sound()
        self.vm("button", "mute")
        if silent > 20:
            raise Wrong("not mute: %d" % silent)
        time.sleep(4)
        self.seen()
        return self.hears(500, "after mute, music")

    def aim(self, places):
        """Touches the radio, and compares where the telephone says that was in the picture of 800x480"""
        worst = 0
        for x, y in places:
            t = self.finger((x, y), "touch action=0")
            right = (x + 80, y + 42) if self.cropped else (x / .8, (y - 12) / .8)
            off = max(abs(t["x"] - right[0]), abs(t["y"] - right[1]))
            if off > 4:
                raise Wrong("a touch at %d,%d came as %d,%d, not %d,%d" % (x, y, t["x"], t["y"], *right))
            worst = max(worst, off)
        return worst

    def corners(self):
        """The telephone's page with values: a touch in the corners and the middle"""
        self.tell("show test")
        top = 3 if self.cropped else 15
        worst = self.aim([(3, top), (636, top), (3, 392), (636, 392), (320, 200)])
        time.sleep(.5)
        self.seen()
        self.picture("touch")
        if not self.cropped:
            self.touch((320, 5))                            # on the black rows above the picture
            time.sleep(.5)
            if self.state_of("touch")["y"] < 100:
                raise Wrong("a touch above the picture came through")
        self.tell("show home")
        return "at most %.1f dots off" % worst

    def state_of(self, name):
        return [e for e in self.tell("events 200") if e["event"] == name][-1]

    def guidance(self):
        """A route on the map, and a direction spoken over FM"""
        self.tell("show home")
        time.sleep(.5)
        self.press("tile_map")
        time.sleep(.5)
        self.press("where")
        time.sleep(.5)
        self.press("place_2")
        if not self.carplay:
            self.expect("guidance focus=2")
        time.sleep(3)
        self.picture("route")
        self.radio_plays()
        self.expect("sound_focus state=3", 8)
        for i in range(3):
            self.tell("turn")
            try:
                self.expect("speaking", 8)
                break
            except Wrong:                                   # the app gives up when it may not speak within 5 s
                if i == 2:
                    raise
        self.picture("spoken-over-fm")
        spoken = self.hears(300, "a direction")
        self.expect("sound_focus state=3", 12)
        time.sleep(.5)
        return spoken + "; " + self.hears(30, "FM again")

    def incoming_call(self):
        """A call while FM plays: accepted and ended with the steering wheel, then FM again"""
        self.tell("call Ann")
        self.expect("video_focus focus=1")
        self.seen()
        self.picture("call-comes")
        self.phone_button("answered", again="call Ann")
        time.sleep(1.5)
        self.picture("call")
        silent = self.sound()
        if self.carplay:                                    # it brings the voice too
            silent = "that of the call, %s" % self.hears(220, "a voice")
        start = time.time()
        self.phone_button("ended")
        late = time.time() - start
        self.away()
        time.sleep(1.5)
        self.picture("after-the-call")
        self.tell("call Ben")
        self.expect("video_focus focus=1")
        if self.carplay:
            self.press("refuse")                            # it does not tell the radio of calls: a long press leads out of the page
        else:
            self.vm("wheel", "phone", "long")
        self.expect("call state=refused")
        self.expect("video_focus focus=2")
        return "during the call FM's level was %s; %s; a second call was refused%s" % (
            silent, self.hears(30, "FM"), "; the wheel's button took %.0f s to end the call" % late if late > 2 else "")

    def assistant(self):
        """The assistant: the steering wheel's button, the car's microphone, and the answer"""
        with wave.open(self.file("words.wav"), "wb") as w:  # nobody understands them: a tone that comes and goes
            w.setparams((1, 2, 48000, 0, "NONE", ""))
            t = numpy.arange(96000) / 48000
            w.writeframes((9000 * numpy.sin(2 * numpy.pi * 300 * t) * (t % .3 > .1)).astype("<i2").tobytes())
        if self.carplay:
            self.tell("talk")                               # as by its own button, or by a word
            self.expect("assistant state=listening", 8)
        else:
            self.hold("voice", "assistant state=listening", 8)
        self.vm("mic", self.file("words.wav"))
        time.sleep(1)
        self.seen()
        self.picture("assistant")
        heard = self.expect("assistant state=heard", 15)
        if heard["peak"] < 1000:
            raise Wrong("the microphone was silent: %s" % heard)
        self.expect("speaking")
        answer = self.hears(100, "its answer")
        self.expect("assistant state=done", 15)
        self.expect("video_focus focus=2")                  # to the page from before
        time.sleep(1)
        return "heard %.1f s, loudest %d; %s; %s" % (heard["seconds"], heard["peak"], answer, self.hears(30, "FM again"))

    def way_in(self):
        """The telephone's page by its entry among the apps"""
        self.touch(APPS)
        time.sleep(1.5)
        self.touch(ENTRY)
        self.seen()

    def night_and_driving(self):
        """Dark outside, and the car drives: other colours, and no keyboard"""
        self.way_in()
        self.vm("car", "light", "night")
        self.expect("sensor name=night value=1")
        time.sleep(1)
        self.seen()
        self.picture("night")
        self.vm("car", "gear", "D")
        self.vm("car", "speed", 50)
        self.expect("sensor name=driving value=27", 8)
        self.tell("show test")
        time.sleep(.5)
        self.seen()
        self.picture("driving")
        self.vm("car", "speed", 0)
        self.vm("car", "gear", "P")
        self.expect("sensor name=driving value=0", 8)
        self.vm("car", "light", "day")
        self.expect("sensor name=night value=0", 8)

    def camera(self):
        """The reversing camera goes before the telephone, and the picture comes back after it"""
        self.tell("show home")
        self.seen()
        start = time.time()
        self.vm("car", "gear", "R")
        try:
            self.seen(False)
            gone = time.time() - start
            time.sleep(1)
            self.picture("camera")
        finally:
            self.vm("car", "gear", "P")
        self.seen()
        return "the picture had gone after %.1f s at most" % gone

    def out_and_in(self):
        """To the radio by the telephone's button, and back by its entry"""
        self.tell("show home")
        time.sleep(.5)
        self.press("tile_car")
        self.expect("video_focus focus=2")
        time.sleep(1)
        self.picture("left")
        self.touch(APPS)
        time.sleep(1.5)
        self.touch(ENTRY)
        self.expect("video_focus focus=1")
        self.seen()

    def replug(self):
        """The cable is pulled while music plays, and plugged in again"""
        self.tell("drive off")
        self.tell("show home")
        time.sleep(.5)
        self.press("play_bar")
        self.expect("sound_focus state=1")
        self.unplug()
        self.expect("session state=ended")
        time.sleep(1.5)
        self.picture("unplugged")
        start = time.time()
        self.plug()
        self.expect("session state=begun", 25)
        self.seen()
        self.picture("plugged-in-again")
        return "picture after %.1f s" % (time.time() - start)

    def goodbye(self):
        """The telephone ends the session; the radio's button starts it again"""
        self.tell("show test")
        time.sleep(1)
        old = self.screen()[:BAR]
        self.tell("end 1")
        self.expect("session state=ended")
        self.tell("show home")
        time.sleep(2)
        self.picture("ended")
        time.sleep(4)
        last = [e for e in self.tell("events 500") if e["event"] in ("session", "usb")][-1]
        if last.get("state") != "ended":                        # only the button may do that
            raise Wrong("it goes on by itself after the goodbye: %s" % last)
        start = time.time()
        self.touch(AGAIN)
        while self.difference() > 6 and time.time() < start + 25:
            if numpy.abs(self.screen()[:BAR] - old).mean() < 6:     # it may have been another telephone's
                raise Wrong("the picture from before the end is seen again")
        self.seen()
        self.picture("started-again")
        return "picture after %.1f s" % (time.time() - start)

    def key(self):
        """Ignition off and on"""
        self.vm("key-off")
        time.sleep(12)
        self.picture("key-off")
        self.vm("key-on")
        time.sleep(8)
        self.picture("key-on")
        if not self.state()["session"]:
            self.expect("session state=begun", 40)
        self.seen(seconds=20)

    def speed(self):
        """How fast it is: pictures a second on a moving map, and the time from a touch to its picture"""
        self.tell("drive lake")
        self.tell("speed 90")
        time.sleep(2)
        since = time.time()
        time.sleep(10)
        seconds = [e for e in self.tell("events 2000") if e["event"] == "second"][-10:]
        self.tell("drive off")
        self.tell("show test")
        touches = []
        for i in range(12):
            self.touch((100 + 40 * i, 200))
            self.expect("reaction")
            touches.append(self.state_of("reaction")["shown_ms"])
        assert since
        if self.carplay:                                    # which does not say when a picture is shown
            return "%.1f pictures a second" % numpy.mean([s["rate"] for s in seconds])
        return "%.1f pictures a second, each shown %.0f ms after it was drawn; a touch seen after %.0f ms (%.0f to %.0f)" % (
            numpy.mean([s["rate"] for s in seconds]), numpy.median([s["shown_ms"] for s in seconds]), numpy.median(touches),
            min(touches), max(touches))

    def mistakes(self):
        """What the telephone did not like of the radio"""
        with open(self.file("events")) as f:
            wrong = [e for e in map(json.loads, f) if e["event"] in ("radio_mistake", "error", "sensor_refused")]
        if wrong:
            raise Wrong("; ".join(str(e) for e in wrong[:5]))
        return "nothing" + ("; %d touches and presses got lost" % self.lost if self.lost else "")


    def listener(self):
        """The receiver heard the radio's news all the time"""
        with open(self.file("console.log"), errors="replace") as f:
            told = [line.strip() for line in f if "test listener:" in line]
        if not told:
            return "not known: the image was made without --overlay"
        if len(told) > 1:
            raise Wrong("%d breaks: %s" % (len(told) - 1, told[-1]))


# Writes to the console what the receivers' logs say of radio.lua, whenever that is new
WATCH = """(echo "test listener: is watched"; while sleep 5; do now=`grep "listen has ended" /tmp/aa.log /tmp/cp.log 2>/dev/null`
    [ "$now" = "$then" ] || print -r -- "test listener:" $now; then=$now; done > /dev/ser3 2>&1) > /dev/ser3 &
"""


def prepare(overlay):
    """Adds the reversing camera's stand-in, and a look at the receivers' logs, to a folder that overlay.sh has made"""
    to = os.path.join(overlay, "mmc0/app/android-auto")
    shutil.copy(os.path.join(HERE, "journey_camera.lua"), to)
    with open(to + "/start.sh") as f:
        text = f.read()
    line = "(while :; do /usr/bin/lua -d /usr/bin -s $here/journey_camera.lua; sleep 3; done > /dev/ser3 2>&1) &\n" + WATCH
    if line not in text:
        first = "here=${0%/*}\n"
        if first not in text:
            sys.exit("%s/start.sh is not the one that this program knows" % to)
        with open(to + "/start.sh", "w") as f:
            f.write(text.replace(first, first + line))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", help="folder for the pictures and logs")
    p.add_argument("--cropped", action="store_true", help="the image was made with overlay.sh --cropped. An iPhone's picture is whole there too")
    p.add_argument("--carplay", action="store_true", help="an iPhone's stand-in; the image was made with overlay.sh --carplay")
    p.add_argument("--camera", action="store_true", help="the image has the stand-in for the camera's trigger")
    p.add_argument("--early", action="store_true", help="the telephone is plugged in from the start on, and nobody waits for the "
                   "radio's last services: they make it slow for a while")
    p.add_argument("--steps", help="only these after the start and the plug, with commas between")
    p.add_argument("--overlay", metavar="DIR", help="only add that stand-in to this folder, which overlay.sh has made")
    args = p.parse_args()
    if args.overlay:
        return prepare(args.overlay)
    if not args.out:
        p.error("a folder for the pictures is needed")
    car = Car(args.out, args.cropped and not args.carplay, args.early, args.carplay)
    steps = [car.no_phone, car.plug_in, car.corners, car.music, car.now_playing, car.fm, car.volume, car.guidance, car.incoming_call,
             car.assistant, car.night_and_driving, car.camera, car.out_and_in, car.replug, car.goodbye, car.key, car.speed]
    if args.steps:
        chosen = args.steps.split(",")
        if set(chosen) - {s.__name__ for s in steps}:
            p.error("the steps are " + " ".join(s.__name__ for s in steps))
        steps = [car.plug_in] + [s for s in steps if s.__name__ in chosen]
    if args.carplay:
        steps = [car.way_in if s == car.night_and_driving else s for s in steps]
    if args.early:
        steps = [s for s in steps if s != car.no_phone]
    if not args.camera:
        steps = [s for s in steps if s != car.camera]
    try:
        car.start()
        for act in [car.wait_until_ready, *steps, car.mistakes, car.listener]:
            car.step(act)
    finally:
        car.stop()
    print("%d pictures in %s; %s" % (car.count, car.out, "went wrong: " + "; ".join(car.problems) if car.problems else "all as it should be"))
    return 1 if car.problems else 0


if __name__ == "__main__":
    sys.exit(main())
