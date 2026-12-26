# SPDX-License-Identifier: GPL-2.0-or-later
"""The radio's side of the CarPlay receiver without a radio: who has screen and sound, buttons, camera, page and ignition, as the radio's
Lua script would tell them. radio_qnx.c, control.c and show.c are the radio's own files, built for the PC with gcc's sanitizers;
the window is cp_window.c, the script a pipe of this test, and the phone carplay/stand_in_app.py.

Needs what test_carplay.py needs, and an ffmpeg with libx264 (AA_FFMPEG). CP_SANITIZE=thread looks for races instead: gcc's
ThreadSanitizer, which on some PCs wants "setarch -R" before python3."""
import json
import os
import random
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import test_carplay
from test_carplay import HERE, SRC, Bench, able
from test_carplay_usb import IP, LWIP, PARTS

sys.path.insert(0, os.path.join(SRC, "../android-auto"))
try:
    from phone import encoder
    ffmpeg = encoder.find(None)
except (ImportError, RuntimeError):
    ffmpeg = None

PLATFORM = os.path.join(SRC, "../platform")
HOOK = """#!/bin/sh
case $1 in
listen) exec cat news ;;
car) while IFS= read -r line; do echo "$line" >> car; echo done; done ;;
*) echo "$@" >> told ;;
esac
"""


class Drive:
    """The receiver, the telephone at its cable, and this test in the place of the radio"""

    def __init__(self, dir, program, chip):
        self.dir, self.lock = dir, threading.Lock()
        with open(self.path("hook"), "w") as f:
            f.write(HOOK)
        os.chmod(self.path("hook"), 0o755)
        os.mkfifo(self.path("news"))
        for name in "car", "told":
            open(self.path(name), "w").close()
        self.log = open(self.path("rx.log"), "wb")
        self.rx = subprocess.Popen([program, "--verbose", "--test-chip", chip, "--hook", "./hook", "--turns", ".", "phone"], cwd=dir,
                                   stdout=self.log, stderr=self.log)
        self.radio = open(self.path("news"), "w")
        self.over = threading.Event()
        threading.Thread(target=self.live, daemon=True).start()
        self.app = subprocess.Popen([os.path.join(SRC, "stand_in_app.py"), "phone", "--trust", os.path.join(chip, "test.pem"),
                                     "--control", "app", "--log", "app.log"], cwd=dir, stdin=subprocess.DEVNULL)
        self.link = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.link.connect(self.path("app"))
                break
            except OSError:
                time.sleep(.1)
        self.link.settimeout(20)
        self.answers = self.link.makefile("r")

    def path(self, name):
        return os.path.join(self.dir, name)

    def read(self, name):
        with open(self.path(name), errors="replace") as f:
            return f.read()

    def live(self):
        while not self.over.wait(1):
            self.say("alive")

    def say(self, *lines):
        """The radio says"""
        with self.lock:
            self.radio.write("".join(line + "\n" for line in lines))
            self.radio.flush()

    def tell(self, line):
        """The user presses something in the telephone"""
        self.link.sendall(line.encode() + b"\n")
        answer = json.loads(self.answers.readline())
        if not answer["ok"]:
            raise AssertionError("%s: %s" % (line, answer["error"]))
        return answer["result"]

    def last(self, name, pattern):
        """The last line in the file that begins so, without that"""
        found = re.findall("^%s(.*)$" % pattern, self.read(name), re.M)
        return found[-1] if found else None

    def seen(self):
        return self.last("rx.log", r"cp \S+ the window is ") == "seen"

    def close(self):
        self.over.set()
        self.app.kill()
        self.app.wait()
        self.link.close()
        self.answers.close()
        ended = self.rx.poll()
        self.rx.terminate()
        self.rx.wait()
        try:
            self.radio.close()
        except BrokenPipeError:
            pass
        self.log.close()
        text = self.read("rx.log")
        if ended is not None or "runtime error" in text or "Sanitizer" in text:
            raise AssertionError("cp-receiver: %s\n%s" % (ended, text[-8000:]))


@able
@unittest.skipUnless(ffmpeg, "needs an ffmpeg with libx264")
class Side(Bench):
    @classmethod
    def build(cls):
        old = test_carplay.FLAGS[-1]
        test_carplay.FLAGS[-1] = "-fsanitize=" + os.environ.get("CP_SANITIZE", "address,undefined")
        try:
            objects = cls.parts()
            cls.compile(["-w", "-r", "-nostdlib", "-o", cls.path("lwip.o"), *IP, *LWIP])
            cls.compile(["-DCP_TEST_CHIP", "-DWAITS=\"waits\"", *IP, "-o", cls.path("side")] +
                        [os.path.join(SRC, f + ".c") for f in ("main", "session", "radio_qnx", "loop", "usb_wire", "chip_test", *PARTS)] +
                        [os.path.join(PLATFORM, f + ".c") for f in ("control", "show", "turn")] +
                        [os.path.join(HERE, "cp_window.c")] + objects + [cls.path("lwip.o"), "-lcrypto", "-lpthread"])
        finally:
            test_carplay.FLAGS[-1] = old

    def drive(self):
        d = Drive(tempfile.mkdtemp(dir=self.dir), self.path("side"), self.path("rsa"))
        self.addCleanup(d.close)
        d.say("alive", "power yes", "page yes", "screen free")
        return d

    def comes(self, what, text, timeout=15):
        end = time.monotonic() + timeout
        while not what():
            if time.monotonic() > end:
                self.fail("\n".join(["not within %d s: %s" % (timeout, text), self.d.read("rx.log")[-5000:], self.d.read("app.log")[-3000:],
                                     str(self.d.tell("state"))]))
            time.sleep(.05)

    def test_a_drive(self):
        d = self.d = self.drive()
        self.comes(d.seen, "the picture")
        self.assertIn("state running", d.read("told"))
        # the camera, also while the phone wants to be seen
        d.say("screen taken", "camera yes")
        self.comes(lambda: not d.seen(), "the camera")
        d.tell("call Ann")
        time.sleep(1)
        self.assertFalse(d.seen())
        d.tell("hangup")
        d.say("camera no", "screen free")
        self.comes(d.seen, "the picture after the camera")
        # music is the radio's source, FM takes it away
        d.tell("play")
        self.comes(lambda: d.last("told", "sound ") == "on", "our source")
        d.say("ours")
        time.sleep(1.5)
        d.say("source")
        self.comes(lambda: not d.tell("state")["music"]["playing"], "the phone pauses")
        self.comes(lambda: d.last("told", "sound ") == "off", "the radio's source")
        # ignition off and on
        d.say("power no")
        self.comes(lambda: d.last("told", "state ") == "ended", "the end")
        self.assertFalse(d.seen())
        self.assertFalse(os.path.exists(d.path("phone-turn-apple")))
        d.say("power yes")
        self.comes(d.seen, "the picture after the ignition", 30)

    def test_everything_at_once(self):
        """The radio's news in any order and very fast, while the phone does the same. At last all is as it was"""
        d, dice = self.drive(), random.Random(int(os.environ.get("CP_SEED", "1")))
        self.d = d
        self.comes(d.seen, "the picture")
        news = ("screen free", "screen taken", "camera yes", "camera no", "source", "ours", "busy yes", "busy no", "page yes", "page no", "phone", "phone accept",
                "phone end", "key 85", "key 87", "key 126", "key 84", "handsfree linked", "handsfree none", "bar yes", "bar no", "again", "driving yes", "night yes",
                "guidance", "rubbish")
        acts = ("play", "pause", "call Ann", "hangup", "talk", "car", "return", "say turn left", "next")
        for i in range(int(os.environ.get("CP_ROUNDS", "120"))):
            d.say(*(dice.choice(news) for _ in range(dice.choice((1, 1, 5, 40)))))
            if not i % 4:
                try:
                    d.tell(dice.choice(acts))
                except AssertionError:
                    pass                                    # not possible just now
            if i % 60 == 45:
                d.say("power no")
                time.sleep(dice.choice((0, .2, 1)))
                d.say("power yes")
            time.sleep(dice.choice((0, 0, .02, .2)))
        for act in "pause", "hangup":
            try:
                d.tell(act)
            except AssertionError:
                pass
        d.say("camera no", "busy no", "handsfree none", "screen free", "power yes", "page no")
        time.sleep(12)
        d.say("page yes")
        self.comes(d.seen, "the picture at last", 40)
        d.tell("play")
        self.comes(lambda: d.last("told", "sound ") == "on", "our source at last")
        d.say("camera yes", "screen taken")
        self.comes(lambda: not d.seen(), "the camera at last")


if __name__ == "__main__":
    unittest.main()
