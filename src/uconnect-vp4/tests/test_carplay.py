# SPDX-License-Identifier: GPL-2.0-or-later
"""cp-receiver without a radio and without an iPhone: built for the PC with host.c, against the stand-in; and its parts
against the numbers of RFCs, recorded bytes and nonsense (cp_probe.c). The phone is on 127.0.0.1 here; the same sessions by
the USB cable, and all about the cable, are in test_carplay_usb.py.

The stand-in was written from the same sources as the receiver: that they agree does not say that an iPhone does.
Needs gcc, OpenSSL's headers and program, and Python's "cryptography"."""
import os
import plistlib
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "../carplay")
sys.path.insert(0, SRC)
sys.dont_write_bytecode = True
try:
    import stand_in_iphone as phone
except ImportError:
    phone = None

FLAGS = ["-std=gnu99", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-missing-field-initializers",
         "-Wno-type-limits", "-Wno-unused-function", "-Wno-deprecated-declarations", "-fsanitize=address,undefined"]
PARTS = ("iap2", "accessory", "chip", "crypto", "pair", "plist", "info", "media")
# An iPad's settings for its decoder (unofficial AirPlay specification)
SPS, PPS = bytes.fromhex("6764c028ac56200d814fe59b8101010101"[:32]), bytes.fromhex("28ee3cb0")


class Radio:
    """cp-receiver in a folder of its own"""
    PROGRAM = "../rx"

    def __init__(self, dir, chip, *options):
        self.dir, self.net = dir, phone.Local() if phone else None
        for name in ("phone", "port"):
            if os.path.exists(self.path(name)):
                os.unlink(self.path(name))
        with open(self.path("rx.log"), "wb") as log:
            self.process = subprocess.Popen([self.PROGRAM, "--verbose", "--test-chip", "../" + chip, *options], cwd=dir,
                                            stdin=subprocess.PIPE, stdout=log, stderr=log)
        end = time.monotonic() + 10
        while not os.path.exists(self.path("phone")) and self.process.poll() is None and time.monotonic() < end:
            time.sleep(0.01)

    def path(self, name):
        return os.path.join(self.dir, name)

    def log(self):
        return self.read("rx.log").decode()

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def tell(self, line):
        self.process.stdin.write(line.encode() + b"\n")
        self.process.stdin.flush()

    def wait(self, what, timeout=5):
        """Until the log has it"""
        end = time.monotonic() + timeout
        while what not in self.log():
            if time.monotonic() > end or self.process.poll() is not None:
                raise AssertionError("no %r in:\n%s" % (what, self.log()))
            time.sleep(0.02)

    def link(self, **options):
        sock = socket.socket(socket.AF_UNIX)
        sock.connect(self.path("phone"))
        return phone.Link(sock, **options)

    def port(self):
        return phone.wait_port(self.path("port"))

    def close(self):
        """It must still be alive: a sanitizer would have ended it"""
        ended = self.process.poll()
        self.process.stdin.close()
        self.process.terminate()
        self.process.wait()
        if ended is not None:
            raise AssertionError("cp-receiver ended with %d:\n%s" % (ended, self.log()))


able = unittest.skipUnless(phone and shutil.which("gcc") and shutil.which("openssl") and os.path.exists("/usr/include/openssl/ssl.h"),
                           "needs gcc, OpenSSL's headers and Python's cryptography")


class Bench(unittest.TestCase):
    """The programs, and sessions with them"""
    RADIO = Radio

    @classmethod
    def compile(cls, *jobs):                            # side by side
        if any([j.wait() for j in [subprocess.Popen(["gcc", *FLAGS, *j]) for j in jobs]]):
            raise RuntimeError("it does not compile")

    @classmethod
    def parts(cls):
        """Everything but the platform and session.c, as objects"""
        objects = [cls.path(f + ".o") for f in ("monocypher", "monocypher-ed25519", "parts")]
        # Monocypher is another project's finished work, and gcc needs a minute for it with all checks
        cls.compile(*[["-fno-sanitize=undefined", "-c", "-o", cls.path(f + ".o"), os.path.join(SRC, "monocypher", f + ".c")] for f in ("monocypher", "monocypher-ed25519")],
                    ["-r", "-nostdlib", "-o", objects[2]] + [os.path.join(SRC, f + ".c") for f in PARTS])
        return objects

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = cls.tmp.name
        cls.build()
        for name, kind in (("rsa", "rsa"), ("ec", "ec"), ("other", "rsa")):
            subprocess.run([os.path.join(SRC, "make-test-chip.sh"), cls.path(name), kind], check=True, stdout=subprocess.DEVNULL)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def path(cls, name):
        return os.path.join(cls.dir, name)

    def radio(self, chip="rsa", *options):
        dir = tempfile.mkdtemp(dir=self.dir)
        r = self.RADIO(dir, chip, *options)
        self.addCleanup(lambda: r.close())
        return r

    def genuine(self, radio, chip="rsa", **options):
        """As far as the phone's look for the radio in its network"""
        link = radio.link(**options)
        self.addCleanup(link.sock.close)
        self.told = phone.authenticate(link, phone.Chip(self.path(chip) + "/test.pem"), log=lambda *a: None)
        return link

    def paired(self, radio, chip="rsa", identity=None):
        """A session that is set up"""
        s = phone.Session(radio.port(), phone.Chip(self.path(chip) + "/test.pem"), identity or phone.new_identity(), net=radio.net)
        self.addCleanup(s.close)
        if "radio" not in s.identity:
            s.pair_setup()
        s.pair_verify()
        return s

    def until(self, ready, timeout=5):
        end = time.monotonic() + timeout
        while not ready() and time.monotonic() < end:
            time.sleep(0.02)

    def probe(self, *args):
        p = subprocess.run([self.path("probe"), *args], cwd=tempfile.mkdtemp(dir=self.dir), capture_output=True, text=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stdout[-3000:] + p.stderr[-6000:])


class Sessions:
    """The network half: the same on 127.0.0.1 and by the cable"""

    @staticmethod
    def end_of(sock):
        """What still comes; b"" if the radio closed the connection, one way or the other"""
        sock.settimeout(5)
        try:
            return sock.recv(1)
        except ConnectionError:
            return b""

    def test_session(self):
        for chip in ("rsa", "ec"):
            with self.subTest(chip):
                self.whole_session(chip)

    def whole_session(self, chip):
        r = self.radio(chip)
        self.genuine(r, chip)
        s = self.paired(r, chip)
        s.auth_setup()
        info = s.request("GET", "/info")
        self.assertEqual([(d["widthPixels"], d["heightPixels"]) for d in info["displays"]], [(640, 480)])
        touch, media, _ = [d["uuid"] for d in info["hidDevices"]]
        s.setup()
        s.request("RECORD", "/setup")
        s.modes()
        r.wait("video shown")
        r.wait("sound is the phone's")
        r.wait("the phone's clock answers")

        # pictures of all sizes, one with two parts
        rnd = random.Random(1)
        got = s.stream(110)
        p = phone.Picture(s, got["dataPort"], got["id"])
        self.addCleanup(p.sock.close)
        p.settings(SPS, PPS, 640, 480)
        want = b"\0\0\0\1" + SPS + b"\0\0\0\1" + PPS
        for i in range(30):
            parts = [rnd.randbytes(rnd.choice((1, 900, 16384, 200000))) for _ in range(1 + (i == 5))]
            p.picture(*parts)
            want += b"".join(b"\0\0\0\1" + u for u in parts)
            if i % 9 == 0:
                p.alive()
        r.wait("video of 640x480")
        self.until(lambda: len(r.read("video.h264")) >= len(want))
        self.assertEqual(r.read("video.h264"), want)

        # sound: one packet lost, two in the wrong order, one twice, one from a stranger
        got = s.stream(100, audioType="media", audioFormat=1 << 15)
        sound = phone.Sound(s, got["dataPort"], got["id"])
        self.addCleanup(sound.sock.close)
        data = [rnd.randbytes(1408) for _ in range(12)]
        packets = [sound.packet(d, 2) for d in data]
        for i in (0, 1, 2, 4, 3, 5, 5, 6, 7, 8, 9, 10, 11):
            sound.send(packets[i])
        sound.send(packets[11][:20] + bytes(1428))
        want = b"".join(data[:3]) + bytes(1408) + b"".join(data[4:])
        self.until(lambda: len(r.read("sound1.raw")) >= len(want))
        self.assertEqual(r.read("sound1.raw"), want)

        # the microphone
        back = r.net.udp()
        self.addCleanup(back.close)
        got = s.stream(100, audioType="speechRecognition", audioFormat=1 << 4, input=True, dataPort=back.getsockname()[1])
        r.wait("microphone on, 16000 Hz")
        r.tell("say")
        speech = phone.Sound(s, got["dataPort"], got["id"], back)
        heard = [speech.hear() for _ in range(3)]
        self.assertEqual([n for n, _ in heard], [0, 1, 2])
        self.assertEqual(sum((d for _, d in heard), ()), tuple(i * 37 for i in range(800)))
        # the same number for a stream again means the same key: then no nonce may come twice
        last = speech.nonce
        got = s.stream(100, n=got["id"], audioType="speechRecognition", audioFormat=1 << 4, input=True, dataPort=back.getsockname()[1])
        self.until(lambda: r.log().count("microphone on") == 2)
        r.tell("say")
        for _ in range(3):
            speech.hear()
            self.assertGreater(struct.unpack("<Q", speech.nonce), struct.unpack("<Q", last))
            last = speech.nonce
        s.request("TEARDOWN", "/setup", {"streams": [{"type": 100}]})
        r.wait("microphone off")

        # the user
        r.tell("touch 0 0 0")
        r.tell("touch 2 320 240")
        r.tell("touch 1 639 479")
        r.tell("key 87 1")
        r.tell("key 87 0")
        for _ in range(5):
            s.next_command()
        self.assertEqual([u for u, _ in s.reports], [touch] * 3 + [media] * 2)
        self.assertEqual([struct.unpack("<BHH", d) for _, d in s.reports[:3]],
                         [(1, 0, 0), (1, 320 * 32767 // 639, 240 * 32767 // 479), (0, 32767, 32767)])
        self.assertEqual([d for _, d in s.reports[3:]], [b"\2", b"\0"])
        r.tell("show")
        self.assertEqual(s.next_command(), {"type": "requestUI"})
        r.tell("key-frame")
        self.assertEqual(s.next_command(), {"type": "forceKeyFrame"})

        # the reversing camera: the radio has the screen at once, and again the phone after its answer
        r.tell("transfer screen 3 camera")
        r.wait("video hidden")
        got = s.next_command(answer={"status": 0, "params": s.modes_now(2, 1)})
        self.assertEqual((got["type"], got["params"]["reasonStr"]), ("changeModes", "camera"))
        self.assertEqual(got["params"]["resources"], [{"resourceID": 1, "transferType": 3, "transferPriority": 500,
                                                       "unborrowConstraint": 500}])
        s.modes()                                       # a list from before, still on its way: the camera stays
        self.assertEqual(r.log().count("video shown"), 1)
        s.modes(2, 1)
        r.tell("transfer screen 4 camera")
        self.assertEqual(s.next_command(answer={"status": 0, "params": s.modes_now(1, 1)})["params"]["resources"],
                         [{"resourceID": 1, "transferType": 4}])
        self.until(lambda: r.log().count("video shown") == 2)

        # the end, and the same phone again: no first pairing any more
        s.request("TEARDOWN", "/setup")
        self.assertGreater(s.asked, 0)
        s.close()
        self.until(lambda: r.log().count("the session is over") == 1)
        self.paired(r, chip, s.identity).setup()
        self.assertEqual(r.log().count("paired with a new phone"), 1)

    def test_the_camera_before_the_phone(self):
        r = self.radio()
        r.tell("transfer screen 3 camera")
        self.genuine(r)
        s = self.paired(r)
        s.setup()
        self.assertEqual(s.next_command()["params"]["resources"][0]["transferType"], 3)     # it is told as soon as it can be
        s.modes()
        r.wait("sound is the phone's")
        self.assertNotIn("video shown", r.log())
        r.tell("transfer screen 4 camera")
        r.wait("video shown")
        # a finger that is on the screen when the radio takes it goes up for the phone
        s.next_command()
        for line in ("touch 0 5 5", "transfer screen 1 radio", "touch 2 6 6", "touch 1 6 6", "touch 0 7 7", "show"):
            r.tell(line)
        got = [s.next_command() for _ in range(4)]
        self.assertEqual([c["type"] for c in got], ["hidSendReport", "changeModes", "hidSendReport", "requestUI"])
        self.assertEqual([d[0] for _, d in s.reports], [1, 0])

    def test_keys_for_commands_are_used_once(self):
        r = self.radio()
        self.genuine(r)
        s = self.paired(r)
        events = s.setup()["eventPort"]
        s.request("POST", "/feedback")                  # after it the radio has seen the connection for commands
        r.tell("show")
        s.next_command()
        s.event.sock.close()
        with r.net.connect(events) as c:                # the same keys would begin at nonce 0 again
            self.assertEqual(self.end_of(c), b"")
        s.request("TEARDOWN", "/setup")
        with self.assertRaises((EOFError, ConnectionError)):
            s.setup()
        self.paired(r, identity=s.identity).setup()

    def test_idle_connections_do_not_keep_the_phone_out(self):
        r = self.radio()
        self.genuine(r)
        s = self.paired(r)
        s.setup()
        for _ in range(9):
            c = r.net.connect(r.port())
            self.addCleanup(c.close)
        s.request("POST", "/feedback")                  # the session goes on
        self.paired(r).setup()

    def test_a_phone_that_does_not_read(self):
        r = self.radio()
        self.genuine(r)
        s = self.paired(r)
        s.setup()
        for _ in range(300):                            # until every buffer on the way is full
            r.tell("\n".join(["transfer sound 2 " + 50 * "x"] * 13))
            time.sleep(0.005)
            if "does not take commands" in r.log():
                break
        r.wait("does not take commands any more")
        s.request("POST", "/feedback")

    def test_the_radio_keeps_its_phones(self):
        r = self.radio()
        self.genuine(r)
        identity = self.paired(r).identity
        self.assertEqual(os.stat(r.path("carplay-state/pairings")).st_mode & 0o777, 0o600)
        r.process.terminate()
        r.process.wait()
        r.process.stdin.close()
        again = self.RADIO(r.dir, "rsa")
        r.close = lambda: None
        self.addCleanup(again.close)
        self.genuine(again)
        self.paired(again, identity=identity).setup()

    def test_strangers(self):
        r = self.radio()
        self.genuine(r)
        port = r.port()
        chip = phone.Chip(self.path("rsa/test.pem"))
        s = phone.Session(port, chip, phone.new_identity(), net=r.net)
        self.addCleanup(s.close)
        s.request("GET", "/info")                       # allowed: the phone asks before it is paired
        for method, url in (("SETUP", "/setup"), ("RECORD", "/setup"), ("POST", "/command"), ("POST", "/auth-setup"), ("GET", "/x")):
            s.request(method, url, {}, status=470)
        with self.assertRaisesRegex(phone.Wrong, "error 02"):
            s.pair_setup("3940")
        # a phone that knows the radio, but not the other way round
        good = self.paired(r).identity
        with self.assertRaisesRegex(phone.Wrong, "error 02"):
            self.paired(r, identity=dict(phone.new_identity(), radio=good["radio"]))
        # another phone under the name of the known one
        with self.assertRaisesRegex(phone.Wrong, "error 02"):
            self.paired(r, identity=dict(phone.new_identity(), name=good["name"], radio=good["radio"]))
        # messages out of order, zero as key
        for state, items in ((3, ((phone.KEY, b"\2"), (phone.PROOF, bytes(64)))), (5, ((phone.SEALED, bytes(40)),))):
            with self.assertRaisesRegex(phone.Wrong, "error 02"):
                s.pair(state, *items)
        # a key that makes the common secret 0 for everybody, with the right proof for that
        for key in (phone.N, 0):
            got = s.pair(1, (phone.METHOD, 0))
            groups = bytes(p ^ q for p, q in zip(phone.sha512(phone.wide(phone.N)), phone.sha512(b"\5")))
            proof = phone.sha512(groups, phone.sha512(b"Pair-Setup"), got[phone.SALT], phone.short(key), got[phone.KEY], phone.sha512())
            with self.assertRaisesRegex(phone.Wrong, "error 02"):
                s.pair(3, (phone.KEY, phone.wide(key)), (phone.PROOF, proof))
        # a phone that gives another one's key for its own
        class Liar:
            key, other = (phone.new_identity()["key"] for _ in range(2))
            sign, public_key = key.sign, other.public_key
        s.identity["key"] = Liar
        with self.assertRaisesRegex(phone.Wrong, "error 02"):
            s.pair_setup()
        with self.assertRaisesRegex(phone.Wrong, "error 02"):
            s.pair(1, (phone.KEY, bytes(32)), url="/pair-verify")
        self.assertNotIn("a session with", r.log())

    def test_bad_requests(self):
        r = self.radio()
        self.genuine(r)
        port = r.port()
        for junk in (b"\r\n\r\n", b"GET", os.urandom(20000), b"GET /info RTSP/1.0\r\nContent-Length: -1\r\n\r\n",
                     b"GET /info RTSP/1.0\r\nContent-Length: 99999999\r\n\r\n", b"GET /info RTSP/1.0\r\n\0\r\n\r\n"):
            with r.net.connect(port) as c:
                try:
                    c.sendall(junk)
                    c.shutdown(socket.SHUT_WR)
                    c.settimeout(5)
                    c.recv(100)
                except ConnectionError:
                    pass
        s = self.paired(r)
        s.request("RECORD", "/setup", status=400)       # before SETUP
        s.request("SETUP", "/setup", {"streams": [{"type": 110, "streamConnectionID": 1}]}, status=400)
        s.request("SETUP", "/setup", b"bplist00 no", status=400)
        s.setup()
        s.stream(100, audioType="media", audioFormat=1 << 22, status=400)   # AAC: not offered
        s.stream(100, audioType="media", audioFormat=1 << 15, input=True, dataPort=9, status=400)
        s.request("SETUP", "/setup", {"streams": [{"type": 110}]}, status=400)
        s.request("POST", "/fp-setup", b"x", status=404)
        self.assertEqual(s.request("SETUP", "/setup", {"streams": [{"type": 96, "streamConnectionID": 1}]}), {"streams": []})
        # a picture that is sealed with another key ends the stream, not the session
        got = s.stream(110)
        p = phone.Picture(s, got["dataPort"], got["id"] ^ 1)
        self.addCleanup(p.sock.close)
        p.picture(b"x")
        self.assertEqual(self.end_of(p.sock), b"")
        s.request("POST", "/feedback")
        # a second phone ends the first one's session
        self.paired(r).setup()
        with self.assertRaises((EOFError, ConnectionError)):
            s.request("POST", "/feedback")
        # a changed block ends the connection
        s = self.paired(r)
        s.control.sock.sendall(b"\x05\0" + bytes(21))
        with self.assertRaises((EOFError, ConnectionError)):
            s.control.more()
        self.paired(r).setup()


@able
class CarPlay(Sessions, Bench):
    @classmethod
    def build(cls):
        objects, libs = cls.parts(), ["-lcrypto", "-lpthread"]
        cls.compile(["-DCP_TEST_CHIP", "-o", cls.path("rx")] +
                    [os.path.join(SRC, f) for f in ("main.c", "session.c", "host.c", "loop.c", "net_sockets.c", "chip_test.c")] + objects + libs,
                    ["-o", cls.path("probe"), os.path.join(HERE, "cp_probe.c"), *objects, *libs])

    # ---- parts

    def test_numbers_of_the_rfcs(self):
        self.probe("vectors")

    def test_recorded_bytes(self):
        self.probe("recorded")

    def test_nonsense(self):
        self.probe("fuzz", "8000", str(random.randrange(1 << 30)))

    def test_the_test_chip_is_not_in_other_programs(self):
        p = subprocess.run(["gcc", "-c", "-o", "/dev/null", os.path.join(SRC, "chip_test.c")], capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("the test chip does not belong into this program", p.stderr)

    def test_the_test_chip_takes_no_other_certificate(self):
        os.mkdir(self.path("named"))
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:1024", "-nodes", "-subj", "/CN=somebody", "-keyout",
                        self.path("named/test.key"), "-out", self.path("named/test.pem")], check=True, stderr=subprocess.DEVNULL)
        p = subprocess.run([self.path("rx"), "--test-chip", "named"], cwd=self.dir, capture_output=True, text=True, timeout=10)
        self.assertEqual(p.returncode, 1)
        self.assertIn("not a certificate made for tests. Refused", p.stdout)
        p = subprocess.run([self.path("rx")], cwd=self.dir, capture_output=True, text=True, timeout=10)
        self.assertEqual(p.returncode, 1)               # off unless asked for

    # ---- iAP2

    def test_identification(self):
        r = self.radio("rsa", "--name", "Radio", "--serial", "42")
        with open(r.path("more"), "w") as f:
            f.write("# a parameter that the phone would want\n10 0005 0000 01\n")
        self.genuine(r)
        self.assertEqual((self.told[0], self.told[3], self.told[12]), (b"Radio\0", b"42\0", b"en\0"))
        self.assertNotIn(16, self.told)
        r = self.radio("ec", "--components", "../" + os.path.basename(r.dir) + "/more")
        self.genuine(r, "ec")
        self.assertEqual(self.told[16], bytes.fromhex("0005000001"))

    def test_lost_spoiled_and_repeated_packets(self):
        lost = 0
        for seed in range(6):
            r = self.radio("rsa" if seed % 2 else "ec")
            link = self.genuine(r, "rsa" if seed % 2 else "ec", seed=seed, offer=bytes.fromhex("0104008001 2c 0032 1e03"),
                                faults=dict(lose=.12, spoil=.12, twice=.2, deaf=.12))
            self.until(lambda: link.pump(0.1) or not link.waiting)      # also the last message arrives
            r.wait("genuine")
            r.port()
            lost += link.counts["lost"]
        self.assertGreater(lost, 0)

    def test_silence_makes_the_radio_repeat(self):
        link = self.radio().link()
        self.addCleanup(link.sock.close)
        link.open()
        link.send(phone.message(0x1d00))
        got = [p for p in (link.read(0.4) for _ in range(5)) if p and p[4]]
        self.assertGreater(len(got), 1)
        self.assertEqual({p[1:] for p in got}, {got[0][1:]})
        link.pump(3)                                    # now with acknowledgement
        self.assertEqual(link.messages[0][0], 0x1d01)
        self.assertEqual([p for p in (link.read(0.4) for _ in range(2)) if p], [])

    def test_bytes_one_by_one(self):
        self.genuine(self.radio(), cut=1)

    def test_a_wrong_chip(self):
        r = self.radio("other")
        with self.assertRaisesRegex(phone.Wrong, "not trusted"):
            self.genuine(r)
        # and a signature of something else
        link = self.radio().link()
        self.addCleanup(link.sock.close)
        chip = phone.Chip(self.path("rsa/test.pem"))
        link.open()
        chip.certificate(dict(link.ask(0xaa00, answer=0xaa01))[0])
        signature = dict(link.ask(0xaa02, (0, bytes(20)), answer=0xaa03))[0]
        chip.check(bytes(20), signature)
        with self.assertRaisesRegex(phone.Wrong, "signature is wrong"):
            chip.check(b"\1" + bytes(19), signature)

    def test_a_slow_chip(self):
        """It works for two seconds: pictures go on meanwhile, and nobody minds if the phone does not wait for it"""
        shutil.copytree(self.path("ec"), self.path("ec-slow"))
        with open(self.path("ec-slow/slow"), "w") as f:
            f.write("36")
        r = self.radio("ec-slow")
        link = self.genuine(r, "ec-slow")
        s = self.paired(r, "ec-slow")
        s.setup()
        got = s.stream(110)
        p = phone.Picture(s, got["dataPort"], got["id"])
        self.addCleanup(p.sock.close)
        p.settings(SPS, PPS, 640, 480)
        times = []
        asked = threading.Thread(target=lambda: times.append(time.monotonic()) or s.auth_setup() or times.append(time.monotonic()))
        asked.start()
        size = len(r.read("video.h264"))
        worst = 0
        while len(times) < 2 and asked.is_alive():
            began = time.monotonic()
            p.picture(bytes(1000))
            size += 1004
            self.until(lambda: len(r.read("video.h264")) >= size)
            worst = max(worst, time.monotonic() - began)
        asked.join()
        self.assertEqual(len(times), 2)                 # it was signed, and rightly
        self.assertGreater(times[1] - times[0], 1.5)
        self.assertLess(worst, 0.7)
        # requests that wait behind it are answered in their order; then gone in the middle, on both ways
        s.control.send(b"POST /auth-setup RTSP/1.0\r\nCSeq: 90\r\nContent-Length: 33\r\n\r\n\1" + os.urandom(32) +
                       b"POST /feedback RTSP/1.0\r\nCSeq: 91\r\n\r\n")
        self.assertEqual([s.control.read()[1]["CSeq"] for _ in range(2)], ["90", "91"])
        link.send(phone.message(0xaa02, (0, bytes(32))))
        s.control.send(b"POST /auth-setup RTSP/1.0\r\nCSeq: 92\r\nContent-Length: 33\r\n\r\n\1" + os.urandom(32))
        time.sleep(0.2)
        s.close()
        link.sock.close()
        time.sleep(4)
        self.genuine(r, "ec-slow")

    def test_refused_by_the_phone(self):
        r = self.radio()
        link = r.link()
        phone.authenticate(link, phone.Chip(self.path("rsa/test.pem")), log=lambda *a: None, spoil=True)
        r.wait("does not take the radio for genuine")
        self.assertFalse(os.path.exists(r.path("port")))    # nothing in the network before the phone is content
        link.sock.close()
        r.wait("the phone is gone")
        self.genuine(r)                                 # and it is ready for the next one
        r.port()

    def test_bad_link(self):
        r = self.radio()
        link = r.link()
        link.open()
        link.send(phone.message(0xaa02, (0, bytes(7))))     # a challenge of a wrong size, one without, and one cut off
        link.send(phone.message(0xaa02))
        link.send(struct.pack(">HHHHH", 0x4040, 10, 0xaa02, 99, 0))
        link.pump(0.3)
        self.assertEqual(link.messages, [])
        link.send(b"\x41\x41\0\6\0\0")                      # not a message: the radio begins again
        with self.assertRaisesRegex(phone.Wrong, "marker"):
            link.pump(3)
        link.sock.close()
        self.genuine(r)

if __name__ == "__main__":
    unittest.main()
