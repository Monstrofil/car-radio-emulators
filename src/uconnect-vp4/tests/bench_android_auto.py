#!/usr/bin/env python3
"""Long and hard tests of Android Auto in the emulated radio: what journey.py does once, many times, and what it does not do.

SPDX-License-Identifier: GPL-2.0-or-later
It needs an image with helpers in it. Make the overlay as ANDROID-AUTO.md says, with --insecure, then
    qcc -o aa_watch aa_watch.c                                  # with the compiler of the radio, as android-auto/build.sh
    bench_android_auto.py --overlay DIR --watch aa_watch        # and mkemmc.py as always
and with CMC_VM set as for journey.py:
    bench_android_auto.py OUT --parts freeze,camera,refused,hostile,replug,long --plugs 50 --minutes 45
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
        return [(float(a), b) for a, b in re.findall(r"^aa (\d+\.\d+) (.*)$", self.console(), re.M)]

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
        for e in self.events():
            if e["event"] in ("radio_mistake", "error", "sensor_refused"):
                self.say("the telephone complains: %s" % e, True)
        starts = len(re.findall(r"--insecure: the phone's certificate", self.console()))
        if starts > 1 + getattr(self, "expected_restarts", 0):
            self.say("aa-receiver has started %d times" % starts, True)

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


PARTS = {f.__name__: f for f in (freeze, camera)}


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
        car = Bench(args, name)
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
