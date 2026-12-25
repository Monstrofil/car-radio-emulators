# SPDX-License-Identifier: GPL-2.0-or-later
"""aa-receiver without a radio: session.c and control.c, built for the PC with host.c, against the stand-in app.

Needs gcc, the OpenSSL headers and the openssl program. All data is made here."""
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "../android-auto")
sys.path[:0] = [SRC, os.path.join(HERE, "..")]
import cluster                                                          # noqa: E402
from stand_in_app import pack                                           # noqa: E402
HOOK = """#!/bin/sh
case $1 in
listen) echo driving no; echo screen free; sleep 1; echo driving yes; echo night yes; echo night yes; echo key 87; echo leave; sleep .3; echo leave; sleep 2; echo source; echo key 88
        echo rubbish; sleep 20 ;;
car) while IFS= read -r line; do echo "$line" >> car; echo done; done ;;
*) echo "$@" >> told ;;
esac
"""


@unittest.skipUnless(shutil.which("gcc") and shutil.which("openssl") and os.path.exists("/usr/include/openssl/ssl.h"),
                     "needs gcc and OpenSSL's headers")
class AndroidAuto(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = cls.tmp.name
        subprocess.run(["gcc", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-Wno-missing-field-initializers", "-fsanitize=address,undefined", "-o", cls.path("rx")] +
                       [os.path.join(SRC, f) for f in ("main.c", "session.c", "status.c", "control.c", "host.c")] +
                       ["-lssl", "-lcrypto", "-lpthread"], check=True)
        for name in ("cert", "other"):
            subprocess.run([os.path.join(SRC, "make-test-cert.sh"), cls.path(name)], check=True, stdout=subprocess.DEVNULL)
        rnd = random.Random(1)
        # not H.264 to look at, only parts of all sizes, some longer than a frame of the protocol
        cls.video = b"".join(b"\0\0\0\1\x09" + rnd.randbytes(rnd.choice((1, 900, 16370, 16384, 40000))).replace(b"\0", b"\1")
                             for _ in range(40))
        cls.sound = rnd.randbytes(200001)
        for name, data in (("v", cls.video), ("s", cls.sound), ("hook", HOOK.encode())):
            with open(cls.path(name), "wb") as f:
                f.write(data)
        os.chmod(cls.path("hook"), 0o755)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def path(cls, name):
        return os.path.join(cls.dir, name)

    def session(self, trusted, *options, phone=("--insecure",), say=(), seconds=5):
        """One session. @trusted: the folder of the certificate that the app takes; @say: (seconds, channel, hex) that it
        sends besides. Returns both logs"""
        with open(self.path("say"), "w") as f:
            f.writelines("%s %d %s\n" % line for line in say)
        for name in ("sock", "app.log", "told", "car", "video.h264", "sound4.raw"):
            if os.path.exists(self.path(name)):
                os.unlink(self.path(name))
        with open(self.path("rx.log"), "wb") as log:
            rx = subprocess.Popen([self.path("rx"), "--cert", "cert/radio.pem", "--key", "cert/radio.key", *phone, *options, "sock"],
                                  cwd=self.dir, stdout=log, stderr=log)
        try:
            for _ in range(100):
                if os.path.exists(self.path("sock")):
                    break
                time.sleep(0.05)
            app = subprocess.Popen([sys.executable, os.path.join(SRC, "stand_in_app.py"), "sock", "--video", "v", "--sound", "s",
                                    "--radio-cert", trusted + "/radio.pem", "--log", "app.log", "--say", "say", "--once"], cwd=self.dir)
            try:
                app.wait(seconds)
            except subprocess.TimeoutExpired:
                app.terminate()
                app.wait()
            self.assertEqual(rx.wait(10), 0, self.read("rx.log"))   # on a PC it ends after one session
        finally:
            if rx.poll() is None:
                rx.kill()
                rx.wait()
        logs = self.read("rx.log"), self.read("app.log")
        self.assertNotIn("ERROR", logs[0])
        self.assertNotIn("runtime error", logs[0])
        return logs

    def read(self, name, mode="r"):
        with open(self.path(name), mode) as f:
            return f.read()

    def test_session(self):
        rx, app = self.session("cert", "--hook", "./hook")
        self.assertEqual(self.read("video.h264", "rb"), self.video)
        self.assertEqual(self.read("sound4.raw", "rb"), self.sound)
        self.assertIn("touch 0 at 400,240", app)
        self.assertIn("key 87 down", app)                           # the steering wheel
        self.assertNotIn("key 88", app)                             # not after another source was chosen
        focus = [line.split(":")[1].strip() for line in app.splitlines() if "video focus" in line]
        self.assertEqual(focus, ["1", "2", "1"])                    # left, and came back
        focus = [line.split(":")[1].strip() for line in app.splitlines() if "sound focus" in line]
        self.assertEqual(focus, ["1", "3"])
        self.assertEqual(self.read("told").split("\n"), ["sound on", "sound off", ""])
        self.assertIn('"rubbish" is not known', rx)
        told = [line.split("sensor: ")[1] for line in app.splitlines() if "sensor: " in line]
        # Parked and day when the app asks; then driving (all but voice is limited) and night, each once
        self.assertEqual(sorted(told), sorted(["driving 0", "night 0", "driving 27", "night 1"]))

    def car(self):
        """What the car's side was told, as lists of words"""
        return [line.split("\t") for line in self.read("car").splitlines()]

    def test_now_playing(self):
        """Title and state, a field that is missing, texts that are none, and the end"""
        hostile = b"a\tb\nc\xff\xc0\x80\xed\xa0\x80\xe2\x80\xae\x1b[0m\xf0\x9f\x8e\xb5"
        self.session("cert", "--hook", "./hook", seconds=3, say=[
            (.2, 9, "80 03 0a 06 53 6f 6e 67 20 41 12 08 41 72 74 69 73 74 20 42 1a 07 41 6c 62 75 6d 20 43 30 d7 01"),
            (.4, 9, "80 01 08 02 12 0b 54 65 73 74 20 50 6c 61 79 65 72 18 4b 20 00 28 00 30 00"),
            (.8, 9, "80 01 18 4c"),
            (1., 9, "80 01 08 03"),
            (1.2, 9, "8003" + pack((1, hostile), (2, "\u00fc" * 100), (6, 1 << 40)).hex()),
            (1.4, 9, "80 01 08 09 18 01"),                          # no such state
            (1.6, 9, "80 03 0a 7f 41"),                             # longer than the message
            (1.8, 9, "80 01 08 01")])
        told = self.car()
        title = ["title", "Song A", "Artist B", "Album C"]
        self.assertEqual(told[:7], [
            title + ["", "", "215"], title + ["Test Player", "", "215"], ["play", "playing", "75"], ["play", "playing", "76"],
            ["play", "paused", "76"],
            ["title", "a b c?????? [0m\U0001f3b5", "\u00fc" * 79, "", "Test Player", "", "0"],
            ["title", "", "", "", "Test Player", "", "0"]])
        self.assertEqual(told[7:], [["play", "stopped", "0"], ["title", "", "", "", "", "", "0"]])

    def test_cluster_log(self):
        """cluster.py reads what canservice and the text service were seen to send"""
        log = ("> 18 4a", "> 18 490203004100fc", "> 18 490001", "> 6 04104401", "> 6 04101802052014015e",
               "> 6 041036010410370104103801096039" "630062006100", "> 6 041036000410370104103800096039" "000000006400",
               "> 6 0303ff", "> 6 ff", "rubbish")
        self.assertEqual(list(cluster.told(log)), ['text sound 3: "A\u00fc"', 'text sound 1: ""', "nav NAV_GUIDANCE_MD: on",
                                                   "nav NAV_ARROW: 2", "nav DIST_TO_TURN: 350", 'nav text 1: "abcd"'])

    def test_picture_needs_listener(self):
        """Without somebody who tells of the reversing camera nothing may be shown"""
        rx, app = self.session("cert", "--hook", "/bin/false")
        self.assertNotIn("the screen is free", rx)
        self.assertIn("no picture until it runs again", rx)
        self.assertIn("sensor: driving 27", app)

    def test_unknown_certificate(self):
        """An app that does not trust the radio ends the session, and gets no picture channel"""
        _, app = self.session("other")
        self.assertNotIn("is offered", app)
        self.assertFalse(os.path.exists(self.path("video.h264")) and self.read("video.h264", "rb"))

    def test_unknown_phone(self):
        """With --phone-ca a phone with another certificate gets no session"""
        rx, app = self.session("cert", phone=("--phone-ca", "other/radio.pem"))
        self.assertIn("the TLS handshake failed", rx)
        self.assertNotIn("TLS handshake done", rx)
        self.assertNotIn("is offered", app)

    def test_check_is_the_default(self):
        """Without --insecure somebody has to be trusted; both at once is a mistake"""
        for options in (), ("--insecure", "--phone-ca", "cert/radio.pem"):
            rx = subprocess.run([self.path("rx"), "--cert", "cert/radio.pem", "--key", "cert/radio.key", *options, "sock"],
                                cwd=self.dir, capture_output=True, text=True, timeout=10)
            self.assertEqual(rx.returncode, 2)
            self.assertIn("--insecure", rx.stderr)


if __name__ == "__main__":
    unittest.main()
