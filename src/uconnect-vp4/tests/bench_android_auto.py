#!/usr/bin/env python3
"""Long and hard tests of Android Auto in the emulated radio: what journey.py does once, many times, and what it does not do.

SPDX-License-Identifier: GPL-2.0-or-later
It needs an image with helpers in it. Make the overlay as ANDROID-AUTO.md says, with --insecure, then
    qcc -o aa_watch aa_watch.c                                  # with the compiler of the radio, as android-auto/build.sh
    bench_android_auto.py --overlay DIR --watch aa_watch        # and mkemmc.py as always
and with CMC_VM set as for journey.py:
    bench_android_auto.py OUT --parts freeze,camera,refused,odd,hostile,replug,long --plugs 50 --minutes 45
Each part starts the radio anew. A line for each finding, WRONG in front if it should not be so; more in OUT/PART/.
The pictures show the maker's interface: do not publish them.
"""
import argparse
import json
import os
import random
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

import numpy

from journey import AGAIN, APPS, BAR, ENTRY, HERE, MEDIA, RADIO, VP4, Car, Wrong, pixels
from journey import prepare as add_camera


class Bench(Car):
    """The radio with a root shell and aa_watch on its console"""

    def __init__(self, args, part):
        super().__init__(os.path.join(args.out, part), args.cropped, True)
        self.args, self.dice, self.finger_at = args, random.Random(args.seed), None
        self.count_of = 0
        for name in "events", "console.log", "sound.wav", "app.log":
            if os.path.exists(self.file(name)):
                os.unlink(self.file(name))

    def say(self, text, wrong=False):
        print("%-5s %7.1f s  %s" % ("WRONG" if wrong else "", time.monotonic() - self.zero, text), flush=True)
        if wrong:
            self.problems.append(text)

    def start(self):
        self.zero = time.monotonic()
        super().start()

    def ipc(self, *lines, pause=0):
        """Messages as from the V850, without the time that a program takes to start. It hears one of us at a time"""
        with socket.socket(socket.AF_UNIX) as wire:
            wire.settimeout(10)
            wire.connect(self.vm("otg").strip()[:-3] + "ioc")
            at = time.monotonic()
            for i, line in enumerate(lines):
                if i:
                    time.sleep(pause)
                wire.sendall(line.encode() + b"\n")
            time.sleep(.05)
        return at

    def look(self):
        """What is above the radio's bar, faster than screen()"""
        base = self.vm("otg").strip()[:-3]
        with socket.socket(socket.AF_UNIX) as wire:
            wire.settimeout(10)
            wire.connect(base + "mon")
            got = b""
            for command in b"", b"screendump %s\n" % (base + "look").encode():
                wire.sendall(command)
                got = b""
                while not got.endswith(b"(qemu) "):
                    got += wire.recv(4096)
        with open(base + "look", "rb") as f:                        # P6, width and height, 255, the dots
            head = [f.readline() for _ in range(3)]
            w, h = map(int, head[1].split())
            return numpy.frombuffer(f.read(), numpy.uint8).reshape(h, w, 3)[:BAR].astype(int)

    # ---- the console ----

    def console(self, start=0):
        with open(self.file("console.log"), "rb") as f:
            f.seek(start)
            return f.read().decode(errors="replace").replace("\r", "")

    def here(self):
        return os.path.getsize(self.file("console.log"))

    def shell(self, command, seconds=20):
        """What a command in the radio writes. Other programs write to this console too"""
        self.count_of += 1
        mark, at = "done%05d" % self.count_of, self.here()
        for c in "%s; echo %s''%s\n" % (command, mark[:4], mark[4:]):     # faster, and the console loses some
            self.radio.stdin.write(c.encode())
            self.radio.stdin.flush()
            time.sleep(.003)
        end = time.time() + seconds
        while "\n" + mark not in self.console(at):
            if time.time() > end:
                raise Wrong("the radio's shell does not answer: " + command)
            time.sleep(.1)
        lines = self.console(at).split("\n" + mark)[0].splitlines()[1:]
        return "\n".join(x for x in lines if not re.match(r"aa \d|WATCH|USE|test camera|Service ", x))

    def pids(self, pattern):
        """Of the radio's programs whose command line has it"""
        out = self.shell("pidin -F '%a %A'")
        return [int(x.split()[0]) for x in out.splitlines() if re.search(pattern, x) and x.split()[0].isdigit() and "pidin" not in x]

    def receiver(self):
        """What aa-receiver wrote, and when: its log, which aa_watch copies to the console"""
        return [(float(a), b) for a, b in re.findall(r"^(?:cmc# )?aa (\d+\.\d+) (.*)$", self.console(), re.M)]

    # ---- the telephone ----

    def events(self, name=None, since=0):
        with open(self.file("events")) as f:
            lines = f.read().split("\n")[:-1]
        return [e for e in map(json.loads, lines) if e["t"] >= since and name in (None, e["event"])]

    def until(self, what, seconds, wrong):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            try:
                got = what()
                if got:
                    return got
            except (Wrong, OSError):
                pass
            time.sleep(.1)
        raise Wrong(wrong)

    def picture_comes(self, seconds=90):
        self.until(lambda: self.state()["video"], seconds, "no picture after %d s" % seconds)
        self.seen(seconds=seconds)

    def press_down(self, x, y, seconds=.15):
        raw = (0x40 + round(x) * 0xf58 // 639) | (0x80 + round(y) * 0xee0 // 479) << 16
        return self.ipc("3 01" + raw.to_bytes(4, "little").hex(), "3 0100000000", pause=seconds)

    def went_well(self):
        """What the telephone did not like of the radio, and whether the receiver ended by itself"""
        for e in [] if getattr(self, "forgive", False) else self.events():
            if e["event"] in ("radio_mistake", "error", "sensor_refused"):
                self.say("the telephone complains: %s" % e, True)
        starts = len(re.findall(r"--insecure: the phone's certificate", self.console()))
        if starts > 1 + getattr(self, "expected_restarts", 0):
            self.say("aa-receiver has started %d times" % starts, True)

    def quit_app(self):
        """The telephone's app ends, or dies; the cable stays"""
        if self.app:
            self.app.kill()
            self.app.wait()
            self.app = None

    def new_app(self, *options):
        """Another telephone, at the same cable"""
        self.quit_app()
        self.options = list(options)
        self.vm("phone", "unplug")
        time.sleep(1)
        self.plug()

    def to_page(self):
        """The page may have been left: the user goes back to it"""
        time.sleep(1)
        if not self.state()["video"]:
            self.touch(APPS)
            time.sleep(1.5)
            self.touch(ENTRY)

    def alive(self, what):
        """The same aa-receiver as before, and after a new session at most its picture is seen again"""
        try:
            if not self.state()["session"]:
                time.sleep(3)
                self.tell("connect")
        except Wrong:
            pass
        try:
            self.until(lambda: self.state()["session"], 60, "no session after 60 s")
            self.to_page()
            self.picture_comes(30)
        except Wrong as error:
            self.say("%s: %s" % (what, error), True)
            self.screen("wrong-%d" % len(self.problems))
            return
        starts = len(re.findall(r"waiting for a phone", self.console()))
        if starts != getattr(self, "starts", 1):
            self.starts = starts
            self.say("%s: aa-receiver died" % what, True)
        else:
            self.say("%s: the picture is there" % what)

    def uses(self, name="aa-receiver"):
        """What aa_watch counted: (seconds, kB of its own memory, threads, open files and connections), and the last line"""
        out, last = [], ""
        for line in re.findall(r"^USE .*$", self.console(), re.M):
            found = re.search(r" %s=(\d+)/(\d+)/(\d+)" % name, line)
            if found:
                out.append((float(line.split()[1]), *map(int, found.groups())))
                last = line
        return out, last

    # ---- numbers ----

    def slow_seconds(self, since, till, limit=8):
        return [round(e["t"] - self.zero) for e in self.events("second", since) if e["t"] < till and e["rate"] < limit]

    def touches(self, sent):
        """@sent: (when, x, y). How long each took to the telephone; None: it never came"""
        came, took = [e for e in self.events("touch") if e["action"] == 0], []
        for at, x, y in sent:
            right = (x + 80, y + 42) if self.cropped else (x / .8, (y - 12) / .8)
            t = [e["t"] - at for e in came if 0 <= e["t"] - at < 20 and abs(e["x"] - right[0]) < 4 and abs(e["y"] - right[1]) < 4]
            took.append(min(t) if t else None)
        return took


def freeze(car):
    """From the start on, with a moving map: seconds with few pictures, touches that are late or lost, and who had the processor"""
    time.sleep(2)
    car.plug()
    car.picture_comes()
    since = time.monotonic()
    car.say("the picture is there")
    sent, held, short = [], 0, 0
    while time.monotonic() < since + car.args.freeze:
        if not car.state()["route"]:
            car.tell("drive lake")
            car.tell("speed 45")
        for _ in range(8):
            x, y = car.dice.randrange(60, 480, 10), car.dice.randrange(100, 200, 10)
            sent.append((car.press_down(x, y), x, y))
            time.sleep(1)
        for page in 2, 1:                                           # to the radio's page and back; it counts from 1 s on as held
            for _ in range(5):
                held += 1
                car.vm("wheel", "phone", "long")
                try:
                    car.expect("video_focus focus=%d" % page, 5)
                    break
                except Wrong:
                    short += 1
    time.sleep(3)
    took = car.touches(sent)
    good = sorted(t for t in took if t is not None)
    slow = car.slow_seconds(since + 3, time.monotonic() - 3)
    car.say("%d s: %d with fewer than 8 pictures: %s" % (car.args.freeze, len(slow), " ".join(map(str, slow))))
    car.say("%d short touches: %d lost, half within %.0f ms, the slowest %.0f ms, %d took more than 0.5 s" % (
        len(took), took.count(None), 1e3 * good[len(good) // 2], 1e3 * good[-1], sum(t > .5 for t in good)))
    car.say("a button at the wheel held %d times for 1.5 s: %d times the radio took it for a short press" % (held, short))
    for line in re.findall(r"^WATCH .*$", car.console(), re.M):
        print("       ", line)


CAMERA_LATE = 1                             # seconds from the radio's being asked for the camera to a picture that is gone


def reverse(car, name, before=None, back=True):
    """Into R while the telephone's picture is seen. It has to go in time, stay away, and come back after R"""
    car.seen()
    was = car.look()
    if before:
        before()
    console = car.here()
    start = car.ipc("car gear R")
    asked = gone = None
    try:
        while not gone:
            if not asked and "test camera: gear R" in car.console(console):         # now the stand-in for the trigger asks
                asked = time.monotonic()
            if numpy.abs(car.look() - was).mean() >= 6:
                gone = time.monotonic()
            elif time.monotonic() > start + 30:
                raise Wrong("camera, %s: %s" % (name, "covered for more than 30 s" if asked else "the radio knows nothing of R"))
        took = gone - (asked or gone)
        car.say("camera, %s: free %.2f s after it was asked for, %.2f s after R" % (name, took, gone - start), took > CAMERA_LATE)
        while time.monotonic() < gone + 5:
            if car.look().mean() > 40:                      # there is no camera: black
                raise Wrong("camera, %s: covered again after %.1f s" % (name, time.monotonic() - gone))
    finally:
        car.ipc("car gear P")
    if back:
        car.seen(seconds=20)


def stays_free(car, name, act, seconds=12):
    """The car is in R, and @act happens"""
    console = car.here()
    car.ipc("car gear R")
    car.until(lambda: "test camera: gear R" in car.console(console), 90, "the radio knows nothing of R")
    time.sleep(1.5)
    act()
    end, worst = time.monotonic() + seconds, 0
    while time.monotonic() < end:
        worst = max(worst, car.look().mean())
    car.say("camera, %s: %s" % (name, "covered (%.0f)" % worst if worst > 40 else "stays free"), worst > 40)
    car.ipc("car gear P")


def camera(car):
    """The reversing camera at every stage, also while a part of ours hangs: nothing of ours may cover it"""
    def stop(*patterns):
        found = [n for p in patterns for n in car.pids(p)]
        if len(found) != len(patterns):
            raise Wrong("not one program for each of %s: %s" % (patterns, found))
        return lambda: car.shell("kill -STOP %s" % " ".join(map(str, found)))

    time.sleep(2)
    car.plug()
    stays_free(car, "since before the first session", lambda: car.until(lambda: car.state()["session"], 90, "no session"))
    car.picture_comes()
    for i in range(3):
        reverse(car, "at rest, %d" % (i + 1))
        time.sleep(car.dice.random())
    for i in range(12):                                     # its speech service and others come now
        reverse(car, "the radio is busy, %d" % (i + 1))
        time.sleep(car.dice.random() * 2)
    for i in range(3):
        reverse(car, "the listener hangs, %d" % (i + 1), stop("radio.lua listen"))
        time.sleep(8)
        car.seen(seconds=20)
    car.tell("call Ann")
    reverse(car, "a call comes")
    car.tell("hangup")
    time.sleep(2)
    car.hold("voice", "assistant state=listening")
    time.sleep(1)
    reverse(car, "the assistant listens")
    car.tell("deaf on")
    reverse(car, "the telephone hangs", back=False)
    car.expect("session state=begun", 90)
    car.seen(seconds=30)
    stays_free(car, "the cable is pulled", lambda: car.vm("phone", "unplug"), 6)
    stays_free(car, "the telephone is plugged in", car.plug)
    car.seen(seconds=30)
    car.expected_restarts = 2
    stays_free(car, "aa-receiver dies and starts again", lambda: car.shell("slay -f -s KILL aa-receiver"), 25)
    car.seen(seconds=40)
    reverse(car, "aa-receiver hangs", stop("aa-receiver --cert"), back=False)
    car.shell("slay -f -s KILL aa-receiver")
    car.expect("session state=begun", 90)
    car.seen(seconds=40)
    car.tell("end 1")
    car.expect("session state=ended")
    stays_free(car, "the telephone has ended the session", lambda: None, 4)
    time.sleep(3)
    car.touch(AGAIN)
    stays_free(car, "a new session from the radio's page", lambda: None)
    car.seen(seconds=30)


def picture_file(car, name, size, seconds=4, more=()):
    """An H.264 stream of that size, for "feed" """
    path = car.file(name + ".h264")
    if not os.path.exists(path):
        subprocess.run([*os.environ.get("AA_FFMPEG", "ffmpeg").split(), "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                        "testsrc2=size=%s:rate=30" % size, "-t", str(seconds), "-pix_fmt", "yuv420p", "-c:v", "libx264", "-preset",
                        "ultrafast", *more, "-x264-params", "aud=1:keyint=30", "-f", "h264", path], check=True, timeout=120)
    return path


def hostile(car):
    """Pictures of other sizes, damaged streams, messages that make no sense, sound that comes too fast"""
    time.sleep(2)
    car.plug()
    car.picture_comes()
    time.sleep(car.args.settle)
    before = car.uses()[0]
    for size in "1280x720", "1920x1080", "3840x2160", "640x480", "320x240", "802x482":
        car.tell("feed %s" % picture_file(car, size, size, 1 if size[0] == "3" and len(size) > 7 else 3))
        car.alive("pictures of " + size)
    good = picture_file(car, "good", "800x480", 5)
    high = picture_file(car, "high", "800x480", 5, ("-profile:v", "high", "-preset", "medium", "-bf", "0"))
    for i in range(car.args.rounds):
        car.tell("feed %s %d" % (high if i % 2 else good, car.args.seed + i))
        car.alive("damaged pictures, %d" % (i + 1))
    for kind in "unknown", "nonsense", "long", "video", "flood", "fast":
        car.tell("broken " + kind)
        car.alive(kind)
    for i in range(car.args.rounds):
        try:
            car.tell("broken random %d" % (car.args.seed + i))
        except Wrong as error:
            car.say("random messages %d: the session ended: %s" % (i + 1, error))
        car.alive("random messages, %d" % (i + 1))
    for kind in "clear", "frame", "huge", "channel":
        car.tell("broken " + kind)
        time.sleep(2)
        car.alive("a message that ends the session, " + kind)
    car.forgive = True                                              # the telephone was asked to send nonsense
    time.sleep(61)
    after = car.uses()[0]
    car.say("aa-receiver: kB, threads, open files before %s and after %s" % (before[-1:], after[-1:]))


def odd(car):
    """Telephones that do not care for margins, density or rate, or lack a part"""
    time.sleep(2)
    car.options = ["--ignore-margins"]
    car.plug()
    car.picture_comes()
    time.sleep(car.args.settle)
    for options in (["--ignore-margins"], ["--rate", "60", "--window", "9"], ["--rate", "5"], ["--leave-out", "input"],
                    ["--leave-out", "sensors"], ["--leave-out", "calls"], ["--leave-out", "microphone"], ["--navigation", "both"], ["--unasked"]):
        car.new_app(*options)
        car.alive(" ".join(options))
        if options[1:2] == ["input"]:
            continue
        since = time.monotonic()
        car.tell("drive lake")
        sent = []
        for i in range(8):
            sent.append((car.press_down(100 + 40 * i, 150), 100 + 40 * i, 150))
            time.sleep(1)
        rates = [e["rate"] for e in car.events("second", since + 2)]
        took = car.touches(sent)
        lost = took.count(None)
        car.say("%s: %.0f pictures a second, %d of 8 touches lost" % (" ".join(options), numpy.mean(rates), lost), lost > 0)
    car.forgive = True


def refused(car):
    """A telephone that refuses the radio, and a radio that refuses the telephone: the page says so, and starts again when asked"""
    def state(word, since, seconds):
        car.until(lambda: any(t == "the phone: " + word for _, t in car.receiver()[since:]), seconds, 'never "%s"' % word)

    time.sleep(2)
    car.plug()
    car.picture_comes()
    time.sleep(car.args.settle)
    for why in "certificate", "version":
        car.vm("phone", "unplug")
        car.tell("refuse " + why)
        at, start = len(car.receiver()), time.monotonic()
        car.plug()
        state("refused", at, 150)
        tries = sum("a phone in accessory mode" in t for _, t in car.receiver()[at:])
        car.say('the telephone refuses, %s: "refused" after %.0f s and %d tries' % (why, time.monotonic() - start, tries), not 1 < tries < 6)
        time.sleep(8)
        car.touch(RADIO)
        time.sleep(1.5)
        car.touch(APPS)
        time.sleep(1.5)
        car.touch(ENTRY)
        time.sleep(1.5)
        car.screen("refused-" + why)
        more = sum("a phone in accessory mode" in t for _, t in car.receiver()[at:]) - tries
        car.say("after that it is left alone", more > 0)
        car.tell("refuse no")
        car.touch(AGAIN)
        car.picture_comes(40)
        car.say("the button on the page starts it again")
    car.vm("phone", "unplug")
    car.tell("refuse silence")                                      # perhaps a telephone that has to be unlocked first
    at = len(car.receiver())
    car.plug()
    state("connecting", at, 40)
    time.sleep(30)
    car.screen("silent")
    words = [t for _, t in car.receiver()[at:] if t.startswith("the phone: ")]
    car.say("a telephone that says nothing at all is waited for: %s" % words[-1], words[-1] != "the phone: connecting")
    car.vm("phone", "unplug")
    car.tell("refuse no")
    car.plug()
    car.alive("after that a telephone that talks")
    # now a radio that trusts only its own certificate: every stand-in telephone is one that it does not know
    loop, at = car.pids("start.sh"), len(car.receiver())
    car.shell("kill -KILL %s; slay -f aa-receiver" % " ".join(map(str, loop)))
    for line in ("export LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib:/lib/dll here=/fs/mmc0/app/android-auto",
                 "($here/aa-receiver --cert $here/radio.pem --key $here/radio.key --phone-ca $here/radio.pem --hook $here/hook.sh "
                 "%s> /tmp/aa.log 2>&1 &)" % ("--cropped " * car.cropped)):
        car.shell(line)
    car.until(lambda: "waiting for a phone" in str(car.receiver()[at:]), 40, "aa-receiver does not come back")
    state("refused", at, 150)
    lines = [t for _, t in car.receiver()[at:] if "certificate" in t or "TLS" in t]
    car.say('the radio refuses: "refused"; %s' % (lines[-1] if lines else "no reason in the log"), not lines)
    car.say("no session was let through", car.state()["session"] and car.state()["video"])
    time.sleep(3)
    car.screen("refused-by-radio")


class Cable:
    """Between the app and the virtual telephone's USB side: it can be slow, and it can stall"""

    def __init__(self, path, to):
        self.to, self.delay, self.stalled = to, 0, False
        if os.path.exists(path):
            os.unlink(path)
        self.door = socket.socket(socket.AF_UNIX)
        self.door.bind(path)
        self.door.listen(4)
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            app, _ = self.door.accept()
            usb = socket.socket(socket.AF_UNIX)
            try:
                usb.connect(self.to)
            except OSError:                                         # it is not plugged in
                app.close()
                continue
            for a, b in (app, usb), (usb, app):
                threading.Thread(target=self.carry, args=(a, b), daemon=True).start()

    def carry(self, a, b):
        try:
            while True:
                data = a.recv(4096)
                if not data:
                    break
                while self.stalled:
                    time.sleep(.02)
                if self.delay:
                    time.sleep(self.delay)
                b.sendall(data)
        except OSError:
            pass
        for s in a, b:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


class Replug(Bench):
    """With a cable that can be slow"""

    def plug(self, *port):
        path = self.vm("phone", "plug", *port).rpartition(": ")[2].strip()
        if self.app:
            return
        self.cable = Cable(self.file("cable"), path)
        self.app = subprocess.Popen(
            [os.path.join(VP4, "android-auto/stand_in_app.py"), self.file("cable"), "--control", self.file("app"), "--events",
             self.file("events"), "--log", self.file("app.log"), *self.options], stdin=subprocess.DEVNULL)

        def connect():
            self.link = socket.socket(socket.AF_UNIX)
            self.link.connect(self.file("app"))
            self.answers = self.link.makefile("r")
            return True
        self.until(connect, 10, "the app does not start")


def replug(car):
    """The telephone is plugged in again and again, at any moment, while other things happen"""
    dice, took = car.dice, []
    ports = [()] + ([("otg",)] if os.environ.get("CMC_HUB") != "yes" else [("otg.%d" % n,) for n in (1, 2, 3, 4)])
    os.makedirs(car.file("files/Music"), exist_ok=True)
    with open(car.file("files/Music/a.txt"), "w") as f:
        f.write("x" * 5000)
    with open(car.file("stick.img"), "wb") as f:                    # a stick without anything that the radio could read
        f.truncate(16 << 20)

    def between():
        """Something else at the cable for a while, or nothing"""
        what = dice.choice(("nothing", "nothing", "files", "stick"))
        if what == "files":
            car.vm("monitor", "device_add usb-mtp,id=files,rootdir=%s,desc=Files" % car.file("files"))
        elif what == "stick":
            car.vm("monitor", "drive_add 0 if=none,id=stick,format=raw,file=%s" % car.file("stick.img"))
            car.vm("monitor", "device_add usb-storage,id=files,drive=stick")
        time.sleep(dice.choice((.2, .5, 1, 2, 4, 9)))
        if what != "nothing":
            car.vm("monitor", "device_del files")
            time.sleep(.5)
        return what

    def key(seconds):
        car.vm("key-off")
        time.sleep(seconds)
        car.vm("key-on")

    def stall(seconds, delay=0):
        car.cable.stalled = not delay
        car.cable.delay = delay
        time.sleep(seconds)
        car.cable.stalled, car.cable.delay = False, 0

    acts = {
        "nothing": lambda: None, "music": lambda: car.tell("play"), "map": lambda: car.tell("drive lake"),
        "call": lambda: car.tell("call Ann"), "ignition off for 1 s": lambda: key(1), "ignition off for 6 s": lambda: key(6),
        "ignition off for 15 s": lambda: key(15), "ignition stays off": lambda: car.vm("key-off"),
        "goodbye": lambda: car.tell("end 1"), "the app is deaf": lambda: car.tell("deaf on"), "the USB stalls for 3 s": lambda: stall(3),
        "the USB stalls for 14 s": lambda: stall(14), "the USB is slow for 8 s": lambda: stall(8, .05),
        "camera": lambda: car.ipc("car gear R"), "other page": lambda: car.touch(RADIO), "the wheel": lambda: car.vm("wheel", "voice", "long"),
    }
    time.sleep(2)
    car.plug()
    car.picture_comes()
    for i in range(car.args.plugs):
        time.sleep(dice.choice((0, .3, .8, 1.5, 3, 6, 12)))
        act = dice.choice(list(acts))
        try:
            acts[act]()
        except Wrong as error:                                      # the session had not begun yet
            act += " (not possible)"
        time.sleep(dice.choice((0, .1, .5, 2)))
        killed = dice.randrange(8) == 0
        if killed:                                                  # a telephone whose app dies, and that is started again
            car.app.kill()
            car.app.wait()
            car.app = None
        car.vm("phone", "unplug")
        car.cable.stalled = False
        other, port = between(), dice.choice(ports)
        if act.startswith("ignition stays off"):
            car.vm("key-on")
        car.ipc("car gear P")
        car.plug(*port)
        start = time.monotonic()
        name = "%d: %s%s, then %s, plugged in at %s" % (i + 1, act, ", the app killed" * killed, other, port[0] if port else "the USB socket")
        try:
            car.until(lambda: car.state()["session"], 60, "no session after 60 s")
            took.append(time.monotonic() - start)
            car.to_page()
            car.picture_comes(30)
            car.say("%s: a session after %.1f s" % (name, took[-1]))
        except Wrong as error:
            car.say("%s: %s" % (name, error), True)
            car.screen("wrong-%d" % (i + 1))
    if took:
        car.say("%d of %d times a session: half after %.1f s, the slowest %.1f s" % (len(took), car.args.plugs, sorted(took)[len(took) // 2],
                                                                                    max(took)))
    memory = car.uses()[0]
    car.say("aa-receiver: seconds, kB, threads, open files at first %s, at last %s" % (memory[:1], memory[-1:]))


LEAD = .25                                                          # seconds that the stand-in sends its sound ahead, see phone/app.py


def tone_gaps(data, rate=48000):
    """Of a tone of 1000 Hz in stereo, which is more quiet while somebody speaks: its level, (second, milliseconds) of each silence,
    and the seconds at which its phase jumps, because a piece of it is lost (a multiple of 1 ms is not seen that way)"""
    left = numpy.frombuffer(data[:len(data) // 4 * 4], "<i2")[::2].astype(float)
    step = rate // 500                                              # 2 ms: two waves
    level = numpy.abs(left[:len(left) // step * step].reshape(-1, step)).max(axis=1)
    usual = numpy.median(level)
    out, start = [], None
    for i, quiet in enumerate([*(level < usual * .1), False]):
        if quiet and start is None:
            start = i
        elif not quiet and start is not None:
            out.append((start / 500, (i - start) * 2))
            start = None
    step = rate // 100
    left = left[:len(left) // step * step].reshape(-1, step)
    turn = numpy.exp(-2j * numpy.pi * 1000 / rate * numpy.arange(step))
    wave = left @ turn * 2 / step
    rest = numpy.abs(left - (wave[:, None] * turn.conj()).real).max(axis=1)     # speech, or an edge within it
    clean = (numpy.abs(numpy.abs(wave) / max(usual, 1) - 1) < .05) & (rest < .05 * usual)
    jumps = []
    good = numpy.nonzero(clean)[0]
    for i, k in zip(good, good[1:]):
        if k - i <= 5 and abs(numpy.angle(wave[k] / wave[i])) > .3:
            jumps.append(i / 100)
    return usual, out, jumps


def long(car):
    """A long drive: moving map, music, directions, touches. Memory, open files, pictures, gaps in the sound, sound and picture"""
    def lost_by_emulator():
        """Frames that the emulator's DSP threw away, or had not in time: the PC was too slow"""
        return sum(int(car.vm("monitor", "qom-get /machine/dsp " + k).split()[-1]) for k in ("dropped", "starved", "overrun"))

    def lag():
        """The telephone goes silent at a known moment: how long do its sound and its picture go on? In ms"""
        car.tell("drive off")                                         # the route: nobody speaks now
        time.sleep(5)
        car.tell("show test")
        time.sleep(1.5)
        path, was = car.file("sound.wav"), car.look()
        at, size = time.monotonic(), os.path.getsize(path)
        car.tell("pause")
        car.tell("show home")
        seen = None
        while time.monotonic() < at + 1.5:
            if seen is None and numpy.abs(car.look() - was).mean() > 6:
                seen = time.monotonic() - at
        with open(path, "rb") as f:
            f.seek(size + -size % 4)
            samples = numpy.abs(numpy.frombuffer(f.read()[:4 * 72000], "<i2")[::2].astype(int))
        loud = numpy.nonzero(samples > samples[:480].max(initial=0) * .3)[0]
        car.tell("play")
        return (loud[-1] / 48 if len(loud) else 0), 1e3 * (seen or 9)

    time.sleep(2)
    car.plug()
    car.picture_comes()
    car.vm("volume", 20)
    time.sleep(car.args.settle)
    songs = {e["title"]: e["number"] for e in car.events("track")}
    for n in range(8):
        try:
            car.tell("track %d" % n)
            if "Tone" in car.state()["music"]["title"]:
                break
        except Wrong:
            continue
    else:
        raise Wrong("no song with a steady tone: %s" % songs)
    tone = n
    car.tell("play")
    time.sleep(4)
    since, sent, minute, gaps, jumps, whole = time.monotonic(), [], 0, [], [], 0
    first = lag()
    car.say("after a stop the sound goes on for %.0f ms, the picture for %.0f ms" % first)
    while time.monotonic() < since + 60 * car.args.minutes:
        minute += 1
        # half a minute of the tone alone is listened to, then there are directions, touches and other pages
        car.tell("track %d" % tone)
        car.tell("play")
        time.sleep(2)
        lost, begin, size = lost_by_emulator(), time.monotonic(), os.path.getsize(car.file("sound.wav"))
        while time.monotonic() < begin + 30:
            if not car.state()["route"]:
                car.tell("drive lake")
                car.tell("speed 20")
            x, y = car.dice.randrange(60, 480, 10), car.dice.randrange(100, 200, 10)
            sent.append((car.press_down(x, y, car.dice.choice((.1, .15, .6))), x, y))
            time.sleep(car.dice.random() * 2)
        with open(car.file("sound.wav"), "rb") as f:
            f.seek(size + -size % 4)
            data = f.read()
        level, found, jumped = tone_gaps(data)
        lost = lost_by_emulator() - lost
        whole += len(data) / 192000
        gaps += [(begin - car.zero + at, ms) for at, ms in found if ms > 2]
        jumps += [(begin - car.zero + at, lost) for at in jumped]
        if level < 500:
            car.say("round %d: the music is not heard, level %d" % (minute, level), True)
            car.screen("round-%d" % minute)
        car.tell("say in 300 metres turn left")
        time.sleep(4)
        if minute % 5 == 0:
            car.touch(MEDIA)
            time.sleep(4)
            car.touch(APPS)
            time.sleep(1.5)
            car.touch(ENTRY)
            car.seen()
        if minute % 7 == 0:
            car.ipc("car gear R")
            time.sleep(3)
            car.ipc("car gear P")
            car.seen()
        if minute % 10 == 0:
            car.say("round %d: aa-receiver: seconds, kB, threads, open files %s" % (minute, car.uses()[0][-1:]))
    last = lag()
    end = time.monotonic()
    car.say("after a stop the sound goes on for %.0f ms, the picture for %.0f ms" % last, abs(last[0] - 1e3 * LEAD - last[1]) > 150)
    rates = numpy.array([e["rate"] for e in car.events("second", since + 5) if e["rate"] > 2.5])
    car.say("pictures a second with the moving map: half of the time %.0f, 5 %% of the seconds fewer than %.0f; slow seconds: %d" % (
        numpy.median(rates), numpy.percentile(rates, 5), len(car.slow_seconds(since + 5, end, 5))))
    took = car.touches(sent)
    good = sorted(t for t in took if t is not None)
    car.say("%d touches: %d lost, half within %.0f ms, 99 %% within %.0f ms, the slowest %.0f ms" % (
        len(took), took.count(None), 1e3 * good[len(good) // 2], 1e3 * good[len(good) * 99 // 100], 1e3 * good[-1]), took.count(None) > 0)
    # aa_watch comes before all others in the radio: if it has to wait, the whole emulator stood still
    still = [float(t) for t, gap in re.findall(r"^WATCH (\S+) gap (\S+)", car.console(), re.M) if float(gap) >= 1.1]
    ours = [g for g in gaps if not any(-1 < t - g[0] < 3 for t in still)]
    car.say("the tone was listened to for %.0f s: %d gaps, the longest %d ms; %d of them while the emulator did not stand still: %s" % (
        whole, len(gaps), max([g[1] for g in gaps], default=0), len(ours), ours[:9]), len(ours) > 0)
    ours = [round(at) for at, lost in jumps if not lost and not any(-1 < t - at < 3 for t in still)]
    car.say("%d times a piece of the tone was missing; %d of them while the emulator neither stood still nor lost sound: %s" % (
        len(jumps), len(ours), ours[:9]), len(ours) > 0)
    for name in "aa-receiver", "lua", "io-audio", "io-usb", "screen", "dbus-daemon", "adl":
        use = car.uses(name)[0]
        if use:
            fifth = use[max(0, len(use) // 5)]
            car.say("%s: kB/threads/files %s at first, %s after a fifth of the time, %s at last" % (name, use[0][1:], fifth[1:], use[-1][1:]),
                    name == "aa-receiver" and (use[-1][1] > fifth[1] + 1000 or use[-1][3] > fifth[3] + 3))
    lines = re.findall(r"^USE \S+ free=(\d+).* log=(-?\d+)", car.console(), re.M)
    if lines:
        car.say("the radio's free memory %s kB at first, %s kB at last; the log %s bytes" % (lines[0][0], lines[-1][0], lines[-1][1]))
    pauses = car.console().count("the sound came too late")
    car.say('"the sound came too late" in the log: %d times' % pauses)


PARTS = {f.__name__: f for f in (freeze, camera, refused, odd, hostile, replug, long)}


def prepare(overlay, watch):
    """The camera's trigger, a root shell on the console, and aa_watch"""
    add_camera(overlay)
    shutil.copytree(os.path.join(VP4, "examples/debug-shell/mmc0"), overlay + "/mmc0", dirs_exist_ok=True)
    to = overlay + "/mmc0/app/android-auto/"
    shutil.copy(watch, to + "aa_watch")
    os.chmod(to + "aa_watch", 0o755)
    with open(to + "start.sh") as f:
        text = f.read()
    line = "$here/aa_watch 60 /tmp/aa.log > /dev/ser3 2>&1 &\n"
    if line not in text:
        with open(to + "start.sh", "w") as f:
            f.write(text.replace("here=${0%/*}\n", "here=${0%/*}\n" + line))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", help="folder for pictures and logs")
    p.add_argument("--parts", default=",".join(PARTS), help="of %s; all without this" % ",".join(PARTS))
    p.add_argument("--cropped", action="store_true", help="the image was made with overlay.sh --cropped")
    p.add_argument("--freeze", type=int, default=100, help="seconds with a moving map after the start")
    p.add_argument("--minutes", type=float, default=45, help="of the long run")
    p.add_argument("--plugs", type=int, default=50, help="how often the phone is plugged in again")
    p.add_argument("--rounds", type=int, default=20, help="of damaged pictures and random messages")
    p.add_argument("--settle", type=int, default=90, help="seconds to wait first in the other parts: the radio is busy after a start")
    p.add_argument("--seed", type=int, default=1, help="for what happens by chance")
    p.add_argument("--overlay", metavar="DIR", help="only add the helpers to this folder, which overlay.sh has made")
    p.add_argument("--watch", metavar="FILE", help="with --overlay: the program made of aa_watch.c")
    args = p.parse_args()
    if args.overlay:
        return prepare(args.overlay, args.watch)
    parts = args.parts.split(",")
    if not args.out or set(parts) - set(PARTS):
        p.error("a folder, and parts of " + ",".join(PARTS))
    wrong = []
    for name in parts:
        car = (Replug if name == "replug" else Bench)(args, name)
        print("==== %s: %s" % (name, PARTS[name].__doc__.splitlines()[0]), flush=True)
        try:
            car.start()
            PARTS[name](car)
            car.went_well()
        except (Wrong, subprocess.TimeoutExpired, OSError) as error:
            car.say(str(error), True)
            try:
                car.screen("wrong")
            except (Wrong, OSError, subprocess.TimeoutExpired):
                pass
        finally:
            car.stop()
        wrong += ["%s: %s" % (name, x) for x in car.problems]
    print("==== %s" % ("%d findings:\n%s" % (len(wrong), "\n".join(wrong)) if wrong else "all as it should be"))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
