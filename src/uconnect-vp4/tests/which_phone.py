#!/usr/bin/env python3
"""Two telephones at one emulated radio, an iPhone's and an Android telephone's stand-in: who gets the screen, and what is left alone.

SPDX-License-Identifier: GPL-2.0-or-later
For the image that CMC_VM names, made with "overlay.sh --carplay" and with a root shell on its console ("Root shell" in the README).
Its changes are not kept. The iPhone hangs at the OTG port, the Android telephone at the other one. The journey (journey.py) uses one
telephone, this one the time between them. Two radios, about 10 minutes: one with the stand-in for Apple's chip, one without. The
pictures show the maker's interface: do not publish them.

--stock: only what the radio does with the iPhone's stand-in as an iPod, for an image without our programs, to compare with.
"""
import argparse
import os
import random
import re
import socket
import subprocess
import sys
import time

import journey
from journey import Wrong

SHORT = {"apple": "carplay/stand_in_app.py", "android": "android-auto/stand_in_app.py"}


class Phone(journey.Car):
    """One of the two telephones, with the calls of the journey's"""

    def __init__(self, radio, kind):
        self.radio_, self.kind, self.app, self.out, self.cropped, self.lost = radio, kind, None, radio.out, False, 0
        self.link = None

    def file(self, name):
        return os.path.join(self.out, self.kind + "-" + name)

    def start(self, port=()):
        """Plugs it in, for the first time or again"""
        if self.kind == "apple" and self.app:
            return self.tell("connect")
        path = (self.vm("otg") if self.kind == "apple" else self.vm("phone", "plug", *port)).rpartition(": ")[2].strip()
        if self.app:
            return None
        more = ["--trust", self.radio_.file("chip/test.pem"), "--ipod"] if self.kind == "apple" else []
        self.app = subprocess.Popen([os.path.join(journey.VP4, SHORT[self.kind]), path, *more, "--control", self.file("app"),
                                     "--events", self.file("events"), "--log", self.file("app.log")], stdin=subprocess.DEVNULL)
        for _ in range(50):
            try:
                self.link = socket.socket(socket.AF_UNIX)
                self.link.connect(self.file("app"))
                self.answers = self.link.makefile("r")
                return None
            except OSError:
                time.sleep(.1)
        raise Wrong("the app does not start")

    def pull(self):
        if self.kind == "apple":
            self.tell("cut")
        else:
            self.vm("phone", "unplug")

    def runs(self):
        return self.app is not None and self.state()["session"]


class Radio(journey.Car):
    def __init__(self, out, chip, qemu=()):
        super().__init__(out, False, carplay=chip)
        self.qemu, self.first = list(qemu), None
        self.apple, self.android = Phone(self, "apple"), Phone(self, "android")

    def start(self):
        env = {**os.environ, "CMC_FILES": self.out, "CMC_OTG_ID": "low", "CMC_DISPLAY": "none", "CMC_AUDIO": "none"}
        subprocess.run([os.path.join(journey.VP4, "carplay/make-test-chip.sh"), self.file("chip")], check=True, stdout=subprocess.DEVNULL)
        if self.carplay:
            env["CMC_CHIP"] = self.file("chip")
        self.radio = subprocess.Popen([os.path.join(journey.VP4, "cmc-vm"), "run", "-n", *self.qemu], stdin=subprocess.PIPE,
                                      stdout=open(self.file("console.log"), "w"), stderr=subprocess.STDOUT, start_new_session=True, env=env)

    def stop(self):
        for phone in self.apple, self.android:
            if phone.app:
                phone.app.terminate()
                phone.app.wait(10)
        super().stop()

    def log(self, at=0):
        with open(self.file("console.log"), errors="replace") as f:
            f.seek(at)
            return f.read()

    def sh(self, command, seconds=20):
        """What the command says in the radio. Other programs may talk in between"""
        end, at = "E%d" % random.randrange(10 ** 8, 10 ** 9), os.path.getsize(self.file("console.log"))
        for c in "%s; echo E\"\"%s\n" % (command, end[1:]):     # the console's UART has a small buffer
            self.radio.stdin.write(c.encode())
            self.radio.stdin.flush()
            time.sleep(.002)
        for _ in range(seconds * 5):
            time.sleep(.2)
            lines = self.log(at).splitlines()
            if any(line.strip() == end for line in lines):
                return "\n".join(line for line in lines[1:] if end not in line)
        raise Wrong("the radio's shell does not answer")

    def ready(self):
        """The radio starts"""
        end = time.time() + 240
        while "manager.AMS just appeared" not in self.log():
            if time.time() > end:
                raise Wrong("not ready after 4 minutes")
            time.sleep(1)
        time.sleep(8)

    def programs(self):
        """Those that an iPod gets, by their command lines"""
        text = self.sh("pidin ar")
        return [name for name in ("io-fs-media", "io-audio") if re.search(r"%s -dipod" % name, text)]

    def wait(self, what, seconds, text):
        end = time.time() + seconds
        while not what():
            if time.time() > end:
                raise Wrong("not within %d s: %s" % (seconds, text))
            time.sleep(.5)

    def only(self, one, other, seconds=8):
        """@one has a session with a picture, and @other gets none"""
        end = time.time() + seconds
        while time.time() < end:
            if other.runs() or not one.runs():
                raise Wrong("%s: %s, %s: %s" % (one.kind, one.runs(), other.kind, other.runs()))
            time.sleep(.5)
        one.seen()

    # ---- with the chip ----

    def both_from_the_start(self):
        """Both telephones are plugged in before the radio starts: one gets the screen, the other none"""
        time.sleep(2)                                       # for the machine's sockets
        self.android.start()
        self.apple.start()
        start = time.time()
        self.wait(lambda: self.android.runs() or self.apple.runs(), 150, "a session")
        self.first = self.android if self.android.runs() else self.apple
        self.other = self.apple if self.first is self.android else self.android
        text = "%s, %.0f s after the start" % (self.first.kind, time.time() - start)
        self.only(self.first, self.other)
        self.picture("both")
        return text

    def quiet(self):
        """The rest of the start, with both plugged in"""
        self.ready()
        self.only(self.first, self.other)

    def swap(self):
        """The one with the screen is pulled out: the other one, which has waited, gets it"""
        self.first.pull()
        start = time.time()
        self.wait(self.other.runs, 30, "a session with the other one")
        text = "%s, %.1f s later" % (self.other.kind, time.time() - start)
        self.first, self.other = self.other, self.first
        self.only(self.first, self.other, 2)
        self.picture("swapped-to-" + self.first.kind)
        return text

    def back_in(self):
        """The one that was pulled out is plugged in again: it has to wait now"""
        self.other.start()
        time.sleep(4)
        self.only(self.first, self.other)

    def out_and_in(self):
        """The one without the screen is pulled out and plugged in again: nothing changes"""
        self.other.pull()
        time.sleep(2)
        self.other.start()
        time.sleep(4)
        self.only(self.first, self.other)

    def ends(self):
        """The one with the screen says goodbye, but stays plugged in: the other one gets it"""
        self.first.tell("end 1")
        start = time.time()
        self.wait(self.other.runs, 30, "a session with the other one")
        self.first, self.other = self.other, self.first
        text = "%s, %.1f s later" % (self.first.kind, time.time() - start)
        self.only(self.first, self.other, 2)
        if self.other is self.apple:
            time.sleep(25)                                  # if it could, it would be back
            self.only(self.first, self.other, 2)
        return text

    def quickly(self):
        """Pulled out and the other one plugged in at once, three times each way"""
        for phone in self.apple, self.android:
            phone.pull()
        time.sleep(3)
        times = []
        for phone, before in ((self.apple, None), (self.android, self.apple), (self.apple, self.android)) * 3:
            if before:
                before.pull()
            elif times:
                self.apple.pull()                       # the same telephone out and in
                time.sleep(.3)
            phone.start()
            start = time.time()
            self.wait(phone.runs, 40, "a session with " + phone.kind)
            times.append(time.time() - start)
            phone.seen()
        self.first, self.other = self.apple, self.android
        return "a session after %s s" % " ".join("%.1f" % t for t in times)

    def stick(self):
        """A stick at the other port, while the iPhone has the screen"""
        self.vm("monitor", "device_add usb-storage,id=stick0,drive=stick")
        try:
            self.wait(lambda: "hello.txt" in self.sh("ls /fs/usb0").lower(), 30, "the stick's file")
        except Wrong as error:
            raise Wrong("%s\n%s\n%s" % (error, self.vm("monitor", "info usb"), self.sh("ls /fs /fs/usb*; ls /dev/umass*")))
        self.only(self.apple, self.android, 5)
        self.vm("monitor", "device_del stick0")
        time.sleep(2)
        return "read, and the session went on"

    def not_an_ipod(self):
        """The stock iPod programs did not run for an iPhone with CarPlay"""
        got = self.programs()
        if got:
            raise Wrong("they run: " + " ".join(got))

    def ignition(self):
        """Ignition off: the iPhone is an ordinary iPod. On again: it leaves the stock programs, and has the screen"""
        self.vm("key-off")
        time.sleep(15)
        off = self.programs()
        self.vm("key-on")
        self.wait(self.apple.runs, 60, "a session")
        self.apple.seen(seconds=20)
        time.sleep(5)
        self.not_an_ipod()
        return "while it was off there ran: " + (" ".join(off) or "none of them")

    # ---- without the chip ----

    def ipod(self):
        """An iPhone without the chip: the stock programs for an iPod get it"""
        self.apple.start()
        start = time.time()
        self.wait(lambda: len(self.programs()) == 2, 90, "both programs; there: " + " ".join(self.programs()))
        self.picture("ipod")
        return "%s after %.0f s" % (" and ".join(self.programs()), time.time() - start)

    def no_session(self):
        """... and nobody asks it for CarPlay"""
        with open(self.apple.file("app.log")) as f:
            text = f.read()
        if "asked" in text:
            raise Wrong(text[-300:])
        text = self.sh("pidin ar; ls /tmp")
        if "cp-receiver" in text or "cp-none" not in text:
            raise Wrong("the receiver still runs")

    def page(self):
        """Our page says so"""
        self.touch(journey.APPS)
        time.sleep(2)
        self.touch(journey.ENTRY)
        time.sleep(2)
        self.picture("no-chip")
        self.our_page()
        if "nochip" not in self.sh("cat /tmp/phone-state-apple; echo"):
            raise Wrong("the interface was not told")

    def android_too(self):
        """An Android telephone works beside it"""
        self.android.start()
        self.wait(self.android.runs, 30, "a session")
        self.android.seen()
        self.picture("android")
        if len(self.programs()) != 2:
            raise Wrong("the iPod's programs are gone")
        self.android.pull()

    def drive(self, steps):
        try:
            self.start()
            for act in steps:
                self.step(act)
        finally:
            self.stop()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", help="folder for the pictures and logs")
    p.add_argument("--stock", action="store_true")
    p.add_argument("--only", choices=("chip", "none"), help="only the radio with, or without the chip")
    args = p.parse_args()
    problems = []
    if args.stock:
        radio = Radio(os.path.join(args.out, "stock"), False)
        radio.drive([radio.ready, radio.ipod])
        problems += radio.problems
    if not args.stock and args.only != "none":
        out = os.path.join(os.path.abspath(args.out), "chip")
        os.makedirs(os.path.join(out, "stick"), exist_ok=True)
        with open(os.path.join(out, "stick/HELLO.TXT"), "w") as f:
            f.write("hello\n")
        radio = Radio(out, True, ["-drive", "if=none,id=stick,format=raw,readonly=on,file=fat:16:" + os.path.join(out, "stick")])
        radio.drive([radio.both_from_the_start, radio.quiet, radio.swap, radio.back_in, radio.swap, radio.back_in, radio.ends,
                     radio.out_and_in, radio.ends,
                     radio.quickly, radio.not_an_ipod, radio.stick, radio.ignition])
        problems += radio.problems
    if not args.stock and args.only != "chip":
        radio = Radio(os.path.join(args.out, "none"), False)
        radio.drive([radio.ready, radio.ipod, radio.no_session, radio.page, radio.android_too])
        problems += radio.problems
    print("went wrong: " + "; ".join(problems) if problems else "all as it should be")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
