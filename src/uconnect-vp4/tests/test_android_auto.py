# SPDX-License-Identifier: GPL-2.0-or-later
"""aa-receiver without a radio: session.c and control.c, built for the PC with host.c, against the stand-in app.

Needs gcc, the OpenSSL headers and the openssl program. All data is made here."""
import os
import random
import re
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
from phone.wire import pack                                             # noqa: E402
HOOK = """#!/bin/sh
case $1 in
listen) echo page yes; echo driving no; echo screen free; sleep 1; echo driving yes; echo night yes; echo night yes; echo key 87; echo page no; echo bar yes; sleep .3; echo page yes; echo bar no
        sleep 2; echo source; echo key 88
        echo rubbish; sleep 20 ;;
car) while IFS= read -r line; do echo "$line" >> car; echo done; done ;;
*) echo "$@" >> told; [ ! -e slow ] || . ./slow ;;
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
                       [os.path.join(SRC, f) for f in ("main.c", "session.c", "status.c", "../platform/control.c", "../platform/show.c", "../platform/turn.c", "host.c")] +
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

    def session(self, trusted, *options, phone=("--insecure",), say=(), seconds=5, sound="s", app=("--once",)):
        """One session. @trusted: the folder of the certificate that the app takes; @say: (seconds, channel, hex) that it
        sends besides. Returns both logs"""
        with open(self.path("say"), "w") as f:
            f.writelines("%s %d %s\n" % line for line in say)
        for name in ("sock", "app.log", "video.h264", "sound4.raw"):
            if os.path.exists(self.path(name)):
                os.unlink(self.path(name))
        for name in ("told", "car"):
            open(self.path(name), "w").close()
        with open(self.path("rx.log"), "wb") as log:
            rx = subprocess.Popen([self.path("rx"), "--cert", "cert/radio.pem", "--key", "cert/radio.key", *phone, *options, "sock"],
                                  cwd=self.dir, stdout=log, stderr=log)
        try:
            for _ in range(100):
                if os.path.exists(self.path("sock")):
                    break
                time.sleep(0.05)
            options = app
            app = subprocess.Popen([sys.executable, os.path.join(SRC, "stand_in_app.py"), "sock", "--video", "v",
                                    *(("--sound", sound) if sound else ()),
                                    "--radio-cert", trusted + "/radio.pem", "--log", "app.log", "--say", "say", *options], cwd=self.dir)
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

    def hook(self, listen):
        """A hook with other news from the radio, a shell script"""
        with open(self.path("hook2"), "w") as f:
            f.write(re.sub("^listen.*?;;", lambda _: "listen) echo page yes; echo driving no; echo screen free; %s; sleep 20 ;;" % listen, HOOK,
                           flags=re.S | re.M))
        os.chmod(self.path("hook2"), 0o755)
        return "--hook", "./hook2"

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
        self.assertEqual(focus, ["1", "3 unasked"])
        told = self.read("told").splitlines()
        self.assertEqual([line for line in told if "sound" in line], ["sound on", "sound off"])
        self.assertEqual([line for line in told if "sound" not in line], ["state none", "state connecting", "state running", "state ended"])
        self.assertLess(rx.index("the bar is seen"), rx.index("the bar is covered"))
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

    def sounds(self, listen, *say, seconds=3, sound=None):
        """What the phone hears about the sound, and what the radio is asked for. @say: (seconds, what the phone wants)"""
        _, app = self.session("cert", *self.hook(listen), seconds=seconds, sound=sound,
                              say=[(at, 0, "0012 08%02x" % what) for at, what in say])
        return ([line.split("focus: ")[1] for line in app.splitlines() if "sound focus" in line],
                [line.split()[1] for line in self.read("told").splitlines() if line.startswith("sound")])

    def test_announcement(self):
        """Over the radio's own source, for a while instead of it, and with the phone's music"""
        self.assertEqual(self.sounds(":", (.2, 3), (.8, 4), (1.4, 2), (2, 4)),
                         (["7", "3", "2", "3"], ["beside", "off", "alone", "off"]))
        self.assertEqual(self.sounds(":", (.2, 1), (.8, 3), (1.2, 2), (1.6, 1), (2, 4)), (["1", "7", "2", "1", "3"], ["on", "off"]))
        self.assertEqual(self.sounds(":", (.2, 3), (.8, 2), (1.4, 1)), (["7", "2", "1"], ["beside", "alone", "on", "off"]))
        self.assertEqual(self.sounds(":", (.2, 0), (.3, 5), (.4, 1 << 6)), ([], []))        # no such wishes

    def test_sound_gives_way(self):
        """To another source and back, and to a call of the radio's own"""
        self.assertEqual(self.sounds("sleep 1.5; echo source; sleep .5; echo ours", (.2, 1)),
                         (["1", "3 unasked", "1 unasked"], ["on", "off", "on", "off"]))
        self.assertEqual(self.sounds("sleep 1.5; echo busy yes; echo busy yes; sleep 2; echo busy no", (.2, 1), (2, 1), seconds=5),
                         (["1", "5 unasked", "5", "1 unasked"], ["on", "off"]))
        # An announcement is not said later, and nothing starts if the phone wants nothing
        self.assertEqual(self.sounds("sleep 1.5; echo busy yes; sleep 1; echo busy no", (.2, 3), (1.9, 2)),
                         (["7", "3 unasked", "3"], ["beside", "off"]))
        self.assertEqual(self.sounds("sleep 1; echo busy yes; sleep 1; echo source; echo busy no", (.2, 1), (1.9, 4)),
                         (["1", "5 unasked", "3 unasked", "3"], ["on", "off"]))

    def test_sound_after_another_source(self):
        """What the phone sends before it has heard of that is not played beside the other source"""
        parts = [(at, 4, "0000" + "00" * 8 + word * 100) for at, word in ((.7, "1111"), (2, "2222"), (3, "3333"))]
        rx, _ = self.session("cert", *self.hook("sleep 1.5; echo source"), seconds=4, sound=None,
                             say=[(.2, 0, "0012 0801"), *parts, (2.4, 0, "0012 0801")])
        self.assertIn("the rest of sound 4 is dropped", rx)
        self.assertEqual(self.read("sound4.raw", "rb"), b"\x11" * 200 + b"\x33" * 200)

    def test_chosen(self):
        """The button "mode" at the wheel comes to the phone: it gets the sound, and a player that was stopped starts"""
        playing, paused = ((9, "80 01 08 %02d" % n) for n in (2, 3))
        for state, keys in ((), 1), ((.5, *paused), 1), ((.5, *playing), 0):
            with self.subTest(state):
                _, app = self.session("cert", *self.hook("sleep 1.5; echo ours"), say=[state] if state else (), seconds=4, sound=None)
                self.assertIn("sound focus: 1 unasked", app)
                self.assertEqual(app.count("key 126 down"), keys)

    def test_source_race(self):
        """The radio tells of the source that we took ourselves only after the phone has given it back"""
        with open(self.path("slow"), "w") as f:
            f.write("sleep .6")
        try:
            self.assertEqual(self.sounds("sleep 1; echo ours; echo source", (.3, 1), (.5, 4)), (["3"], ["on", "off"]))
        finally:
            os.unlink(self.path("slow"))

    INCOMING = ("80 01 0a 24 08 04 10 00 1a 09 2b 31 35 35 35 30 31 30 30 22 0b 54 65 73 74 20 43 61 6c 6c 65 72"
                "2a 06 4d 6f 62 69 6c 65 10 03")

    def test_call(self):
        """A call comes in, is taken with the button at the wheel and ended with it; the music waits"""
        call = self.INCOMING, self.INCOMING.replace("08 04 10 00", "08 01 10 41"), "80 01 10 03"
        say = [(at, 11, m) for at, m in ((.2, call[2]), (.8, call[0]), (2.6, call[1]), (4, call[2]))]
        rx, app = self.session("cert", *self.hook("sleep .5; echo phone; sleep 1.5; echo phone; sleep 1.3; echo phone"), seconds=5,
                               say=say)
        who = ["Test Caller", "+15550100", "Mobile"]
        self.assertEqual([line for line in self.car() if line[0] == "call"], [
            ["call", "none", "", "", "", "0", "phone"], ["call", "incoming", *who, "0", "phone"], ["call", "active", *who, "65", "phone"],
            ["call", "none", "", "", "", "0", "phone"]])
        self.assertEqual([line.split()[2] for line in app.splitlines() if " key " in line and "down" in line], ["3", "5", "6"])
        self.assertEqual([line.split("focus: ")[1] for line in app.splitlines() if "sound focus" in line],
                         ["1", "5 unasked", "1 unasked"])
        self.assertNotIn("Caller", rx)

    def test_calls(self):
        """Several at once, a button held to refuse, two buttons, and calls over the radio's own Bluetooth"""
        def calls(*states):
            return "8001" + pack(*((1, pack((1, s), (2, 7), (4, "Caller %d" % i))) for i, s in enumerate(states))).hex()

        def session(listen, *states):
            _, app = self.session("cert", *self.hook("sleep 1.5; " + listen), seconds=3, say=[(.2, 11, calls(*states))])
            return ([line[1:3] for line in self.car() if line[0] == "call"][0],
                    [int(line.split()[2]) for line in app.splitlines() if " key " in line and "down" in line][1:])
        self.assertEqual(session("echo phone", 1, 4), (["incoming", "Caller 1"], [5]))
        self.assertEqual(session("echo phone end", 2, 4), (["incoming", "Caller 1"], [6]))
        self.assertEqual(session("echo phone accept; echo phone end", 1, 2), (["active", "Caller 0"], [6]))
        self.assertEqual(session("echo phone", 2), (["hold", "Caller 0"], []))
        self.assertEqual(session("echo phone", 0, 3, 9, 1 << 40), (["none", ""], []))
        self.assertEqual(session("echo handsfree linked; echo phone", 4), (["incoming", "Caller 0"], []))

    def test_bluetooth(self):
        """The address is announced if there is one, and what a phone hears that wants to pair"""
        want = [(1, 8, "80 01 0a 11 30 30 3a 30 30 3a 35 45 3a 30 30 3a 35 33 3a 30 32 10 02")]
        _, app = self.session("cert", seconds=2, say=want)
        self.assertNotIn("channel 8", app)
        with open(self.path("address"), "w") as f:
            f.write("00005E005301")
        for address, listen, status in (("00:00:5E:00:53:01", ":", "-11, paired 0"), (self.path("address"), ":", None),
                                        (self.path("address"), "echo handsfree here", "-10, paired 0"),
                                        (self.path("address"), "echo handsfree linked", "0, paired 1")):
            _, app = self.session("cert", "--bluetooth", address, *self.hook(listen), seconds=2, say=want)
            if status:
                self.assertIn("channel 8 is offered: kind 6, [(1, b'00:00:5E:00:53:01'), (2, b'\\x02\\x04')]", app)
                self.assertIn("pairing: status " + status, app)
            else:
                self.assertNotIn("channel 8", app)

    def test_goodbye(self):
        """The user ends it at the radio; the phone ends it; the radio goes off, and on again"""
        rx, app = self.session("cert", *self.hook("sleep 1; echo end"), seconds=3)
        self.assertIn("the radio ends the session, reason 1", app)
        self.assertIn("the phone says goodbye too", rx)
        self.assertIn("the end: goodbye", rx)
        self.assertEqual([line for line in self.read("told").splitlines() if "sound" in line], ["sound on", "sound off"])

        rx, app = self.session("cert", seconds=3, say=[(.5, 0, "00 0f 08 02")])
        self.assertIn("the phone ends the session, reason 2", rx)
        self.assertIn("the end: goodbye", rx)

        # The second session comes at once, not with the app's own next try: that waits for 5 seconds
        rx, app = self.session("cert", *self.hook("sleep 1; echo power no; echo power no; sleep .5; echo power yes; echo rubbish"),
                               seconds=9, app=())
        self.assertEqual(rx.count("TLS handshake done"), 2)
        self.assertEqual(app.count("ends the session, reason 1"), 1)

    def test_silence(self):
        """A phone that is as good as dead, without and with a goodbye to it; pings are answered as they are asked"""
        start = time.monotonic()
        rx, app = self.session("cert", "--verbose", seconds=25, app=("--once", "--deaf", "2"), say=[(.5, 0, "00 0b 08 05")])
        self.assertNotIn("a ping answered in the clear", app)
        self.assertIn("nothing from the phone for 15 s", rx)
        self.assertIn("the end: broken", rx)
        self.assertLess(time.monotonic() - start, 23)
        rx, app = self.session("cert", *self.hook("sleep 3; echo end"), seconds=8, app=("--once", "--deaf", "1"))
        self.assertNotIn("goodbye too", rx)
        self.assertIn("the end: goodbye", rx)

    def test_hanging_listener(self):
        """It lives, but says nothing any more: no picture, and another one"""
        with open(self.path("listener"), "w") as f:
            f.write("if [ -e ran ]; then echo alive; echo screen free; sleep 20; else touch ran; echo screen free; echo alive; sleep 60; fi")
        rx, _ = self.session("cert", *self.hook(". ./listener"), seconds=11)
        screen = [line.split("is ")[1] for line in rx.splitlines() if "the screen is" in line]
        self.assertEqual(screen[:4], ["free", "free", "taken", "free"])
        self.assertIn("listen has ended or hangs", rx)

    def test_camera_goes_first(self):
        """Buttons for a phone that takes nothing any more must not keep the picture on the screen"""
        rx, _ = self.session("cert", "--verbose", *self.hook("sleep 3; for i in $(seq 200); do echo key 84; done; echo screen taken"),
                             seconds=12, app=("--once", "--deaf", "1.5"))
        def at(what):
            return next(float(line.split()[1]) for line in rx.splitlines() if what in line)
        self.assertLess(at("the screen is taken"), at("the radio: key 84") + 1)
        self.assertGreater(at("the phone takes nothing any more"), at("the screen is taken") + 1)

    def test_sound_off_fails(self):
        """The radio did not take its own sound back: it is told again, but not for ever"""
        for fails, times in (1, 2), (9, 3):
            with open(self.path("slow"), "w") as f:
                f.write('[ $2 != off ] || [ $(grep -c off told) -gt %d ] || exit 1' % fails)
            try:
                self.assertEqual(self.sounds(":", (.2, 2), (.6, 4), seconds=5), (["2", "3"], ["alone"] + ["off"] * times))
            finally:
                os.unlink(self.path("slow"))

    def test_unplugged_in_a_call(self):
        """The end of the call that comes with it does not bring the music back"""
        _, app = self.session("cert", *self.hook(":"), seconds=2, sound=None, say=[(.2, 11, self.INCOMING), (.6, 0, "0012 0801")])
        self.assertIn("sound focus: 5", app)
        self.assertNotIn("sound", self.read("told"))
        self.assertEqual([line[1] for line in self.car() if line[0] == "call"], ["incoming", "none"])

    def test_screen_and_sensors(self):
        """What a phone may ask for: its own screen, another one for a while; a sensor that there is not; none any more"""
        rx, app = self.session("cert", *self.hook("sleep 3.3; echo driving yes; echo night yes"), seconds=5, say=[
            (.8, 1, "80 07 08 00 10 03 18 00"), (1, 1, "80 07 08 00 10 04"), (1.2, 1, "80 07 08 00 10 02 18 02"),
            (1.4, 1, "80 07 08 00 10 01 18 00"), (.5, 3, "80 01 08 03 10 00"), (1.5, 3, "80 01 08 0a 10 ff ff ff ff ff ff ff ff ff 01"),
            (1.6, 0, "00 11 08 01"), (1.7, 0, "00 17 08 50"), (1.8, 0, "00 11 08 02")])
        focus = [line.split(":")[1].strip() for line in app.splitlines() if "video focus" in line]
        self.assertEqual(focus, ["1", "2", "1", "2", "1"])
        self.assertIn("mode 2, reason 2", rx)
        self.assertIn("message 0x8002: [(1, %d)]" % ((1 << 64) - 9), app)
        told = [line.split("sensor: ")[1] for line in app.splitlines() if "sensor: " in line]
        self.assertEqual(sorted(told), sorted(["driving 0", "night 0", "driving 27"]))
        self.assertEqual([line for line in self.car() if line[0] in ("voice", "battery")], [["voice", "yes"], ["battery", "80"], ["voice", "no"]])

    def test_hostile(self):
        """Nearly right messages by chance, straight into the code behind TLS"""
        subprocess.run(["gcc", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
                        "-Wno-unused-function", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-o", self.path("fuzz"),
                        os.path.join(HERE, "fuzz_android_auto.c"), os.path.join(SRC, "status.c"), "-lssl", "-lcrypto", "-lpthread"], check=True)
        seed = os.environ.get("FUZZ_SEED", str(int(time.time())))
        r = subprocess.run([self.path("fuzz"), seed, os.environ.get("FUZZ_SECONDS", "5")], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, "seed %s: %s" % (seed, r.stderr[-3000:]))

    def test_navigation(self):
        """Both forms of the way, what the radio answers, and who guides"""
        turn = ["turn", "", "", "0", "0", ""]
        nowhere = [["guide", "off"], turn, ["distance", "0", "", "0"], ["goal", "0", "", "0", "", "", ""]]
        _, app = self.session("cert", "--hook", "./hook", seconds=4, say=[
            (.1, 10, "80 04 0a 01 41 10 02 18 04"),                                                 # without a route: nothing
            (.2, 0, "00 0d 08 02"),
            (.3, 10, "80 03 08 01"),
            (.5, 10, "80 04 0a 07 4d 61 69 6e 20 53 74 10 02 18 04"),
            (.6, 10, "80 05 08 de 02 10 19 18 b0 ae 15 20 01"),
            (.8, 10, "80 04 0a 07 52 69 6e 67 20 52 64 10 03 18 0d 28 03 30 8e 02"),
            (.9, 10, "80 05 08 8b 0f 10 5a 18 b0 09 20 05"),
            (1.1, 10, "80 05 08 8b 0f 10 5a"),                                                      # not how to show it
            (1.3, 10, "80 06 0a 2d 0a 02 08 08 12 09 0a 07 4d 61 69 6e 20 53 74 1a 06 0a 04 08 01 10 00 1a 06 0a 04 08 05 10"
                      "01 22 0c 0a 0a 54 75 72 6e 20 72 69 67 68 74 12 0b 0a 09 31 20 54 65 73 74 20 53 71"),
            (1.5, 10, "80 07 0a 0e 0a 0a 08 de 02 12 03 33 35 30 18 01 10 19 12 17 0a 0b 08 f0 60 12 04 31 32 2e 34 18 03 12 05"
                      "31 34 3a 33 32 18 ec 09 1a 09 0a 07 4f 61 6b 20 41 76 65"),
            (1.7, 10, "80 06 0a 08 0a 06 08 21 10 03 18 5a"),
            (1.9, 10, "80 06 0a 0a 0a 08 08 ff ff ff ff 07 18 ff 7f"),                              # no such turn, no such angle
            (2.1, 10, "80 03 08 03"),
            (2.3, 10, "80 03 08 02")])
        self.assertIn("navigation starts", app)
        self.assertIn("the phone guides", app)
        told = [line for line in self.car() if line[0] not in ("title", "play")]
        empty = nowhere[1:]
        position = [["distance", "350000", "m", "25"], ["goal", "12400", "km", "1260", "14:32", "1 Test Sq", "Oak Ave"]]
        self.assertEqual(told, [
            ["focus", "phone"], ["guide", "on"], *empty,
            ["turn", "turn", "right", "0", "0", "Main St"], ["distance", "350000", "m", "25"],
            ["turn", "roundabout", "", "270", "3", "Ring Rd"], ["distance", "1200", "mi", "90"], ["distance", "1900", "km", "90"],
            ["turn", "turn", "right", "0", "0", "Main St"], empty[1], ["goal", "0", "", "0", "", "1 Test Sq", ""], *position,
            ["turn", "roundabout", "cw", "90", "3", ""], ["goal", "12400", "km", "1260", "14:32", "", "Oak Ave"],
            ["turn", "unknown", "", "0", "0", ""],
            ["guide", "rerouting"], *empty, ["guide", "off"], ["focus", "nobody"]])

    def test_own_navigation(self):
        """The radio's own navigation begins to guide while the phone does"""
        hook = self.hook("sleep 1.5; echo guidance; echo guidance")
        _, app = self.session("cert", *hook, seconds=3, say=[(.2, 0, "00 0d 08 02")])
        self.assertEqual([line.split(maxsplit=1)[1] for line in app.splitlines() if "guides" in line],
                         ["the phone guides", "the radio guides"])
        self.assertEqual([line[1] for line in self.car() if line[0] == "focus"], ["phone", "radio", "nobody"])

    def test_cluster_log(self):
        """cluster.py reads what canservice and the text service were seen to send"""
        log = ("> 18 4a", "> 18 490203004100fc", "> 18 490001", "> 6 04104401", "> 6 0a101802101601101700", "> 6 0820140dac101504",
               "> 6 120f", "> 6 1210360210370110380160396200" "61002000", "> 6 0f1036011038006039200020002000",
               "> 6 04103600", "> 6 0303ff", "> 6 ff", "> 6 042014ff", "rubbish")
        self.assertEqual(list(cluster.told(log)), [
            'text sound 3: "A\u00fc"', 'text sound 1: ""', "nav NAV_GUIDANCE_MD: on", "nav NAV_ARROW: 2", "nav T_BY_T_ON: on",
            "nav TURN_COMP: 0", "nav DIST_TO_TURN: 3500", "nav UNITS: m", 'nav text 1: " ab"'])

    def test_picture_needs_listener(self):
        """Without somebody who tells of the reversing camera nothing may be shown"""
        rx, app = self.session("cert", "--hook", "/bin/false")
        self.assertNotIn("the screen is free", rx)
        self.assertIn("no picture until it runs again", rx)
        self.assertIn("sensor: driving 27", app)

    def test_other_page(self):
        """While the user is at another page of the radio the phone is told so from the start, and cannot open ours itself"""
        with open(self.path("away"), "w") as f:
            f.write(HOOK.replace("echo page yes;", "echo page no;", 1).replace("echo page no; echo bar yes; sleep .3; echo page yes;", ""))
        os.chmod(self.path("away"), 0o755)
        _, app = self.session("cert", "--hook", "./away", seconds=3, say=[(1, 1, "80 07 08 00 10 01 18 00")])
        self.assertEqual([line.split(":")[1].strip() for line in app.splitlines() if "video focus" in line], ["2", "2"])

    def test_way_out(self):
        """The phone's own "exit" leads to the radio's page from before"""
        self.session("cert", *self.hook(":"), seconds=2, say=[(.8, 1, "80 07 08 00 10 02 18 02")])
        self.assertIn("leave", self.read("told").splitlines())

    def test_camera_while_the_phone_hangs(self):
        """The line about the screen does not wait for the phone, and neither does the picture"""
        with open(self.path("camera"), "w") as f:
            f.write("""#!/bin/sh
[ "$1" = listen ] || exit
echo page yes; echo screen free; until grep -q "video shown" rx.log; do sleep .05; done; sleep .3; touch stall; echo page no; echo screen taken; sleep 1.5; rm stall; sleep 20
""")
        os.chmod(self.path("camera"), 0o755)
        rx, _ = self.session("cert", "--verbose", "--hook", "./camera", seconds=7)
        lines = [line.split(" ", 2) for line in rx.splitlines() if line.startswith("aa ")]
        when = {text: float(at) for _, at, text in reversed(lines)}         # the first of each: the end hides it once more
        self.assertLess(when["the screen is taken"] - when["the radio: page no"], 0.5, rx)
        self.assertLess(when["video hidden"] - when["the radio: page no"], 0.5, rx)

    def test_log_is_bounded(self):
        """It lies in the radio's memory. A phone that causes lines without end does not fill that"""
        self.session("cert", seconds=9, say=[(1, 1, "99 99")] * 12000)
        log = self.read("rx.log")
        self.assertLess(len(log), 600000)
        self.assertTrue(log.startswith("the log was full and begins anew\n"), log[:200])
        self.assertIn("the session is over", log)                   # it goes on after that

    def test_scaled_or_cropped(self):
        """What the phone is told of the margins, and how large it should draw"""
        for options, words in ((), "margins 0 and 0, 175 dots"), (("--cropped",), "margins 160 and 84, 140 dots"):
            _, app = self.session("cert", *options, seconds=2, app=("--once", "--deaf", ".5"))
            self.assertIn("the picture: size 1, rate 2, " + words, app)
            self.assertIn("radio, field 6: 0", app)                 # the driver on the left

    def test_unknown_certificate(self):
        """An app that does not trust the radio ends the session, and gets no picture channel"""
        _, app = self.session("other", "--hook", "./hook")
        self.assertEqual(self.read("told").splitlines()[-1], "state refused")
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
