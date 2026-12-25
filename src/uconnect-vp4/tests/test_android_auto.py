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
HOOK = """#!/bin/sh
case $1 in
listen) echo page yes; echo driving no; echo screen free; sleep 1; echo driving yes; echo night yes; echo night yes; echo key 87; echo page no; echo bar yes; sleep .3; echo page yes; echo bar no; sleep 2; echo source; echo key 88
        echo rubbish; sleep 20 ;;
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
                       [os.path.join(SRC, f) for f in ("main.c", "session.c", "control.c", "show.c", "host.c")] +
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

    def session(self, trusted, *options, phone=("--insecure",)):
        """One session. @trusted: the folder of the certificate that the app takes; returns both logs"""
        for name in ("sock", "app.log", "told", "video.h264", "sound4.raw"):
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
                                    "--radio-cert", trusted + "/radio.pem", "--log", "app.log", "--once"], cwd=self.dir)
            try:
                app.wait(5)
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
        told = self.read("told").splitlines()
        self.assertEqual([line for line in told if "sound" in line], ["sound on", "sound off"])
        self.assertEqual([line for line in told if "sound" not in line][-3:], ["state connecting", "state running", "state ended"])
        self.assertLess(rx.index("the bar is seen"), rx.index("the bar is covered"))
        self.assertIn('"rubbish" is not known', rx)
        told = [line.split("sensor: ")[1] for line in app.splitlines() if "sensor: " in line]
        # Parked and day when the app asks; then driving (all but voice is limited) and night, each once
        self.assertEqual(sorted(told), sorted(["driving 0", "night 0", "driving 27", "night 1"]))

    def test_picture_needs_listener(self):
        """Without somebody who tells of the reversing camera nothing may be shown"""
        rx, app = self.session("cert", "--hook", "/bin/false")
        self.assertNotIn("the screen is free", rx)
        self.assertIn("no picture until it runs again", rx)
        self.assertIn("sensor: driving 27", app)

    def test_other_page(self):
        """While the user is at another page of the radio the phone is told so from the start"""
        with open(self.path("away"), "w") as f:
            f.write(HOOK.replace("echo page yes;", "echo page no;"))
        os.chmod(self.path("away"), 0o755)
        _, app = self.session("cert", "--hook", "./away")
        self.assertEqual([line.split(":")[1].strip() for line in app.splitlines() if "video focus" in line], ["2"])

    def test_camera_while_the_phone_hangs(self):
        """The line about the screen does not wait for the phone, and neither does the picture"""
        with open(self.path("camera"), "w") as f:
            f.write("""#!/bin/sh
[ "$1" = listen ] || exit
echo page yes; echo screen free; sleep 1; touch stall; echo page no; echo screen taken; sleep 1.5; rm stall; sleep 20
""")
        os.chmod(self.path("camera"), 0o755)
        rx, _ = self.session("cert", "--verbose", "--hook", "./camera")
        when = {line.split(" ", 2)[2]: float(line.split()[1]) for line in rx.splitlines() if line.startswith("aa ")}
        self.assertLess(when["the screen is taken"] - when["the radio: page no"], 0.5, rx)
        self.assertLess(when["video hidden"] - when["the radio: page no"], 0.5, rx)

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
