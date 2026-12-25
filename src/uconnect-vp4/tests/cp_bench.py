#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The CarPlay receiver in the emulated radio, from the plug to the picture, with the stand-in iPhone at the OTG port's socket.

    CMC_VM=FOLDER tests/cp_bench.sh DIR [Class[.test]] ...      builds it and runs this

CMC_VM     images of a radio with a root shell on its console (README.md, "Root shell"). They are not changed
CP_BENCH   what carplay/build.sh made; the program is taken from there
CMC_QEMU   as for cmc-vm
FFMPEG     an ffmpeg with x264 (ffmpeg): makes the test picture, and decodes it to compare
CP_PROFILE the QEMU plugin made from cp_profile.c: counts the radio's instructions by function; without it that is left out
CP_TIMES   how often test_twenty_times plugs in (20)
CP_KEEP    a folder for the logs of the radio's console. They hold texts of the firmware: not for publishing

Real here: the radio's kernel and USB programs, our driver and receiver, all bytes on the cable. Not real: the phone, its key and
the chip's. QEMU does not model how long an instruction takes, so the times say how long it took on this PC, not in a radio."""
import hashlib
import os
import random
import re
import shutil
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
import cp_profile
import iphone_usb as usb
import stand_in_iphone as phone

VM = os.path.join(HERE, "../cmc-vm")
PROGRAM = os.path.join(os.environ.get("CP_BENCH", "."), "cp-bench")
FFMPEG = os.environ.get("FFMPEG", "ffmpeg")
PLUGIN, PACE = os.environ.get("CP_PROFILE"), 4      # counting makes the emulator slower: the phone sends at a quarter of its pace
W, H = 800, 480
TIMES = int(os.environ.get("CP_TIMES", 20))
OURS, BACK = "USB: the port is ours", "USB: the port is io-usb's again"
numbers = []                                        # what was measured, printed at the end


def note(text, *a):
    numbers.append(text % a)
    print("   ", numbers[-1], flush=True)


class Console:
    """The radio, its shell, and the receiver's lines with the time at which they came"""

    def __init__(self, dir, name, args, **more):
        self.lines, self.event, self.name = [], threading.Condition(), name
        keep = os.environ.get("CP_KEEP")
        self.kept = open(os.path.join(keep, name + ".log"), "w", buffering=1) if keep else None
        stick = os.path.join(dir, "stick")
        env = dict(os.environ, CMC_FILES=dir, CMC_DISPLAY="none", CMC_AUDIO="none", **more)
        self.env = env
        self.process = subprocess.Popen([VM, "run", "-n", "-drive", "if=none,id=stick,format=raw,readonly=on,file=fat:16:" + stick,
                                         "-device", "usb-storage,id=stick0,drive=stick", *args], env=env, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        threading.Thread(target=self.read, daemon=True).start()
        try:
            self.wait("psseControlService just appeared", 240)
            time.sleep(5)
            self.sh("P=`ls /fs/usb*/cp-bench`; cp $P /tmp/cp-bench; chmod 755 /tmp/cp-bench; mkdir -p /fs/etfs/cp-bench", 40)
        except BaseException:
            self.close()
            raise

    def read(self):
        for line in self.process.stdout:
            with self.event:
                self.lines.append((time.monotonic(), line.decode(errors="replace").strip()))
                if self.kept:
                    self.kept.write("%.3f %s\n" % self.lines[-1])
                self.event.notify_all()

    def since(self, at=0):
        with self.event:
            return self.lines[at:]

    def mark(self):
        with self.event:
            return len(self.lines)

    def wait(self, what, timeout=10, at=0):
        """The first line from @at on with the words @what: (time, line)"""
        end = time.monotonic() + timeout
        with self.event:
            while True:
                for i in range(at, len(self.lines)):
                    if what in self.lines[i][1]:
                        return self.lines[i]
                at = max(at, len(self.lines))
                left = end - time.monotonic()
                if left <= 0 or self.process.poll() is not None:
                    raise AssertionError("no %r in the radio's lines: %s" % (what, "\n".join(self.log()[-25:])))
                self.event.wait(min(left, 1))

    def log(self, at=0):
        """The receiver's lines only"""
        return [line[line.index("cp "):] for _, line in self.since(at) if re.search(r"\bcp +\d+\.\d{3} ", line)]

    def sh(self, command, timeout=20):
        """What the command says; the other programs of the radio may talk in between"""
        end, at = "E%d" % random.randrange(10 ** 8, 10 ** 9), self.mark()
        for c in "%s; echo E\"\"%s\n" % (command, end[1:]):     # the console's UART has a small buffer
            self.process.stdin.write(c.encode())
            self.process.stdin.flush()
            time.sleep(0.002)
        self.wait(end, timeout, at)
        return "\n".join(line for _, line in self.since(at + 1) if end not in line and "echo E" not in line)

    def vm(self, *args):
        return subprocess.run([VM, *args], env=self.env, capture_output=True, text=True, timeout=60).stdout.strip()

    def close(self):
        if self.process.poll() is None:
            self.vm("monitor", "quit")
            try:
                self.process.wait(20)
            except subprocess.TimeoutExpired:
                self.process.terminate()


class Bench(unittest.TestCase):
    """One radio for all tests of a class"""
    BOOT, OPTIONS, ENV, QEMU, KIND = {}, "", "", [], "ec"

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = cls.tmp.name
        cls.addClassCleanup(cls.tmp.cleanup)
        stick, chip = os.path.join(cls.dir, "stick"), os.path.join(cls.dir, "chip")
        os.mkdir(stick)
        shutil.copy(PROGRAM, stick)
        with open(os.path.join(cls.dir, "data"), "wb") as f:     # a second stick, for the port in question
            f.write(random.randbytes(4 << 20))
        subprocess.run([os.path.join(SRC, "make-test-chip.sh"), chip, cls.KIND], check=True, stdout=subprocess.DEVNULL)
        cls.chip = phone.Chip(chip + "/test.pem")
        boot = {k: v.replace("CHIP", chip) for k, v in cls.BOOT.items()}
        if cls.QEMU and PLUGIN:
            shutil.copy(PLUGIN, os.path.join(cls.dir, "profile.so"))
        cls.con = Console(cls.dir, cls.__name__, [a.replace("DIR", cls.dir) for a in cls.QEMU], **boot)
        cls.addClassCleanup(cls.con.close)
        cls.socket = cls.con.vm("otg")
        cls.film()                                  # now, not while a phone waits

    def setUp(self):
        self.at = self.con.mark()
        self.phones = []
        self.run_receiver(self.OPTIONS, self.ENV)

    def tearDown(self):
        for p in self.phones:
            p.close()
        log = "\n".join(self.con.log(self.at))
        self.con.sh("slay -f -s TERM cp-bench")
        self.con.wait("the end", 15, self.at)
        self.assertIn("devu-omap3530-mg.so", self.con.sh("ls /dev/io-usb"), "the port was not given back")
        self.assertNotIn("a part of the video is lost", log)

    def run_receiver(self, options="", env=""):
        at = self.con.mark()
        self.con.sh("(CP_LINES=/tmp/cp-lines %s /tmp/cp-bench --state /fs/etfs/cp-bench --size %dx%d --verbose %s 2>&1 &)" % (env, W, H, options))
        self.con.wait("Apple chip", 15, at)         # the last thing before the file with the lines is made new
        time.sleep(0.5)

    def tell(self, line):
        self.con.sh("echo '%s' >> /tmp/cp-lines" % line)

    def log(self):
        return self.con.log(self.at)

    # -- the phone

    def plug(self, **options):
        p = usb.Phone(self.socket, **options)
        self.phones.append(p)
        return p

    def cable(self, *a, **k):
        c = usb.Cable(self.socket, *a, **k)
        self.phones.append(c)
        return c

    def ready(self, p, identity=None, setup=True):
        """The whole way to a session"""
        phone.authenticate(phone.Link(p.pipe), self.chip, log=lambda *a: None)
        self.passed("authenticated")
        port = p.net.names.look()[1]
        self.passed("found by Bonjour")
        s = phone.Session(port, self.chip, identity or phone.new_identity(), net=p.net)
        if "radio" not in s.identity:
            s.pair_setup()
            self.passed("paired")
        s.pair_verify()
        s.auth_setup()
        self.passed("signed for the network")
        s.request("GET", "/info")
        if setup:
            s.setup()
            s.request("RECORD", "/setup")
            s.modes()
        return s

    def passed(self, name):
        self.stages.append((time.monotonic(), name))

    stages = []

    def picture(self, s):
        got = s.stream(110)
        return phone.Picture(s, got["dataPort"], got["id"])

    def show(self, s, count, fps=None):
        """@count pictures of the test film. What the receiver has to say about them"""
        sps, pps, pictures = self.film()
        p = self.picture(s)
        p.settings(sps, pps, W, H)
        sent = hashlib.sha1(b"\0\0\0\1" + sps + b"\0\0\0\1" + pps)
        began, size = time.monotonic(), 8 + len(sps) + len(pps)
        for i, u in enumerate(pictures[:count]):
            if fps:
                time.sleep(max(0, began + i / fps - time.monotonic()))
            p.picture(u)
            sent.update(b"\0\0\0\1" + u)
            size += 4 + len(u)
        return "sum of the stream: %d bytes %s" % (size, sent.hexdigest())

    @classmethod
    def film(cls, seconds=20):
        """(SPS, PPS, one unit a picture)"""
        name = "film.h264"
        path = os.path.join(Bench.shared, name)
        if not os.path.exists(path):
            subprocess.run([FFMPEG, "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=%dx%d:rate=30" % (W, H), "-t", str(seconds), "-pix_fmt", "yuv420p",
                            "-c:v", "libx264", "-profile:v", "high", "-preset", "medium", "-bf", "0", "-g", "60", "-b:v", "3M",
                            "-x264-params", "slices=1:sliced-threads=0:threads=1:aud=0", "-f", "h264", path], check=True)
        with open(path, "rb") as f:
            units = phone.units(f.read())
        return next(u for u in units if u[0] & 31 == 7), next(u for u in units if u[0] & 31 == 8), [u for u in units if u[0] & 31 in (1, 5)]

    @classmethod
    def pixels(cls, count):
        """The sum over the first pictures, as ffmpeg on this PC decodes them"""
        out = subprocess.run([FFMPEG, "-v", "error", "-i", os.path.join(Bench.shared, "film.h264"), "-frames:v", str(count), "-f", "rawvideo",
                              "-pix_fmt", "yuv420p", "-"], check=True, capture_output=True).stdout
        return "sum of the pictures: %d %s" % (len(out) // (W * H * 3 // 2), hashlib.sha1(out).hexdigest())

    def works(self, identity=None, count=20):
        """A whole session with a picture, from the plug on, then the plug is pulled. (seconds to the first picture, identity)"""
        at, began = self.con.mark(), time.monotonic()
        p = self.plug()
        s = self.ready(p, identity)
        want = self.show(s, count)
        first = self.con.wait("the first picture, %dx%d" % (W, H), 20, at)[0] - began
        self.tell("sums")
        self.con.wait(want, 15, at)
        self.assertEqual(p.net.wrong, [])
        at = self.con.mark()
        p.close()
        self.con.wait(BACK, 15, at)
        return first, s.identity

    def stick(self, bus="otg.0,port=otg"):
        """A stick at the port in question is read by the stock programs"""
        path = os.path.join(self.dir, "data")
        want, took = subprocess.run(["cksum", path], capture_output=True, text=True).stdout.split()[:2], []
        self.con.vm("monitor", "drive_add 0 if=none,id=data,format=raw,readonly=on,file=" + path)
        self.con.vm("monitor", "device_add usb-storage,id=data0,drive=data,bus=" + bus)
        try:
            end = time.monotonic() + 20
            while True:
                got = self.con.sh("for i in 0 1 2 3 4; do test -r /dev/umass$i && dd if=/dev/umass$i bs=65536 count=64 2>/dev/null | cksum; done", 60)
                if " ".join(want) in re.sub(" +", " ", got):
                    for _ in range(3):
                        at = time.monotonic()
                        self.con.sh("for i in 0 1 2 3 4; do test -r /dev/umass$i && dd if=/dev/umass$i of=/dev/null bs=65536 count=64 2>/dev/null; done", 60)
                        took.append(time.monotonic() - at)
                    return min(took)
                self.assertLess(time.monotonic(), end, "the stick is not read: " + got[-500:])
                time.sleep(1)
        finally:
            self.con.vm("monitor", "device_del data0")
            time.sleep(1.5)
            self.con.vm("monitor", "drive_del data")

    def memory(self, program="cp-bench"):
        got = re.findall(program + r"\s+.*", self.con.sh("pidin -p %s mem" % program))
        return " | ".join(got[:2])


class Cable(Bench):
    """The ID signal low, as the stock USB program needs it, and a chip"""
    BOOT = {"CMC_OTG_ID": "low", "CMC_CHIP": "CHIP"}

    def test_a_session(self):
        """Twenty seconds of picture and sound at a phone's pace; every byte and every pixel is compared"""
        type(self).stages = self.stages = []
        began = time.monotonic()
        p = self.plug(stage=self.passed)
        s = self.ready(p)
        got = s.stream(100, audioType="media", audioFormat=1 << 15)
        sound, samples = phone.Sound(s, got["dataPort"], got["id"]), random.randbytes(1408 * 2000)
        def play():
            start = time.monotonic()
            for i in range(0, len(samples), 1408):
                time.sleep(max(0, start + i / 192000 - time.monotonic()))
                sound.send(sound.packet(samples[i:i + 1408], 2))
        t = threading.Thread(target=play)
        t.start()
        want = self.show(s, 600, 30)
        t.join()
        first = self.con.wait("the first picture", 5, self.at)[0]
        time.sleep(1)
        self.tell("sums")
        self.con.wait(want, 15, self.at)
        self.con.wait(self.pixels(600), 5, self.at)
        self.con.wait("sum of sound 1: %d bytes %s" % (len(samples), hashlib.sha1(samples).hexdigest()), 5, self.at)
        for line in ("touch 0 400 240", "touch 1 400 240"):
            self.tell(line)
            s.next_command()
        self.assertEqual([struct.unpack("<BHH", d)[0] for _, d in s.reports], [1, 0])
        self.assertEqual(p.net.wrong, [])
        for when, name in self.stages + [(first, "THE FIRST PICTURE")]:
            note("%6.2f s after the plug: %s", when - began, name)
        for line in self.log():
            if " video: " in line:
                note("%s", line.split(" ", 2)[-1])
        note("memory: %s", self.memory())
        at = self.con.mark()
        pulled = time.monotonic()
        p.close()
        note("the port is the radio's again %.2f s after the plug was pulled", self.con.wait(BACK, 15, at)[0] - pulled)
        self.stick()

    def test_speed(self):
        """Bytes a second through USB, network, session and seal, without the decoder"""
        self.con.sh("slay -f -s TERM cp-bench")
        self.con.wait("the end", 15, self.at)
        at = self.con.mark()
        self.run_receiver(env="CP_DECODE=no")
        s = self.ready(self.plug())
        p = self.picture(s)
        data, count = random.randbytes(60000), 400
        began, cpu = time.monotonic(), time.process_time()
        for _ in range(count):
            p.picture(data)                         # before the settings came the receiver opens and drops them
        s.request("POST", "/feedback")
        p.settings(*self.film()[:2], W, H)
        self.con.wait("video of %dx%d" % (W, H), 120, at)
        took = time.monotonic() - began
        note("sealed pictures: %.1f MB a second; the stand-in phone, a program in Python, is busy for %.0f %% of the time", count * len(data) / took / 1e6,
             100 * (time.process_time() - cpu) / took)

    def test_phones_that_do_not_change(self):
        says = {"cannot": "no CarPlay: the phone stays", "dumb": "no answer about CarPlay: the phone stays", "refuses": "does not want to become the host",
                "stays": "it said yes and does not go", "vanishes": "does not come as the host"}
        for mood, what in says.items():
            with self.subTest(mood):
                at = self.con.mark()
                c = self.cable(mood)
                c.plug()
                self.con.wait(what, 25, at)
                if mood in ("refuses", "stays", "vanishes"):
                    self.con.wait(BACK, 15, at)
                time.sleep(4)                       # the stock program finds it again: it is not asked again
                self.assertLessEqual(sum(a.startswith("c053") for a in c.asked), 1, mood)
                c.close()
                time.sleep(2)
        c = self.cable("stick")         # another maker's device
        c.plug()
        time.sleep(4)
        self.assertFalse([a for a in c.asked if a[0] in "4c"])
        c.close()
        time.sleep(1)
        self.works()

    def test_the_next_phone_after_a_refusal(self):
        """The first one is pulled out before the stock program has found it again. The next one is asked all the same"""
        for wait in 0, 0.3:
            at = self.con.mark()
            c = self.cable("refuses")
            c.plug()
            self.con.wait("does not want to become the host", 25, at)
            time.sleep(wait)
            c.close()
            time.sleep(12)                          # after 10 s it is no longer waited for
            self.works()

    def test_unplugged_at_each_stage(self):
        for at_stage in ("plugged in", "asked for CarPlay", "asked to change", "off the bus", "attached", "reset", "looked at", "configured",
                         "network card on", "authenticated", "found by Bonjour", "paired", "signed for the network"):
            with self.subTest(at_stage):
                at = self.con.mark()
                reached = []
                def stage(name):
                    if name == at_stage:
                        reached.append(time.monotonic())
                        c[0].close()
                c = []
                self.passed = stage
                try:
                    cable = usb.Cable
                    class Now(cable):               # stages come before Phone() returns
                        def __init__(me, *a, **k):
                            c.append(me)
                            super().__init__(*a, **k)
                    usb.Cable = Now
                    try:
                        self.ready(self.plug(stage=stage))
                    finally:
                        usb.Cable = cable
                except (OSError, EOFError, phone.Wrong):
                    pass
                del self.passed
                self.assertTrue(reached)
                c[0].close()
                taken = any(OURS in line for line in self.con.log(at))
                back = 0
                if taken or at_stage not in ("plugged in", "asked for CarPlay"):
                    back = self.con.wait(BACK, 25, at)[0] - reached[0]
                time.sleep(1.5)
                note("pulled when %r: the port is io-usb's after %.1f s, the next phone's picture %.1f s after its plug", at_stage, back, self.works()[0])

    def test_twenty_times(self):
        identity, times = None, []
        first, usb_first = self.memory(), self.memory("io-usb")
        other = self.con.sh("cksum /fs/usb*/cp-bench")
        for i in range(TIMES):
            took, identity = self.works(identity)
            times.append(took)
        note("%d times: first picture %.1f to %.1f s after the plug", TIMES, min(times), max(times))
        note("memory before: %s; after: %s", first, self.memory())
        note("memory of io-usb before: %s; after: %s", usb_first, self.memory("io-usb"))
        self.assertIn("cp-bench", other)
        self.assertEqual(other, self.con.sh("cksum /fs/usb*/cp-bench"), "the stick at the other controller")
        self.assertEqual(sum("paired with a new phone" in line for line in self.log()), 1)
        self.stick()
        self.stick()

    def test_nonsense(self):
        """A host that keeps to nothing: requests of all kinds, given up in the middle, resets, transfers nobody waits for"""
        rng, kept, switched = random.Random(7), [], 0
        c = self.cable()
        c.change()
        for i in range(1500):
            if c.closed:
                break
            if i % 50 == 49:                        # as it should be, so that the rest meets a radio that is switched on
                c.send(usb.RESET)
                time.sleep(0.02)                    # USB 2.0, 7.1.7.5: so long a device may take to recover. Without it an old answer meets a new request
                for good in b"\0\x09\1\0\0\0\0\0", b"\1\x0b\1\0\2\0\0\0":
                    c.wait(usb.SETUP, 0, good)
                switched += 1
                continue
            what = rng.random()
            done = lambda status, data: kept.append(status)
            if what < 0.55:
                kind, length = rng.choice((0, 1, 2, 0x21, 0x40, 0x80, 0x81, 0x82, 0xa1, 0xc0, rng.randrange(256))), rng.choice((0, 1, 8, 64, 255, 700))
                setup = struct.pack("<BBHHH", kind, rng.choice((0, 1, 3, 6, 8, 9, 10, 11, 0x80, 0x83, 0x8a, rng.randrange(256))),
                                    rng.choice((0, 1, 0x100, 0x200, 0x300, 0x303, rng.randrange(65536))), rng.choice((0, 1, 2, 0x81, rng.randrange(65536))), length)
                if setup[:2] == b"\0\5":            # the new address: the rest would only talk past the radio
                    continue
                tag = c.transfer(usb.SETUP, 0, setup + (rng.randbytes(length) if not kind & 0x80 else b""), done)
            elif what < 0.75:
                tag = c.transfer(usb.OUT, rng.randrange(1, 4), rng.randbytes(rng.choice((0, 1, 28, 511, 512, 513, 4096, 16000))), done)
            elif what < 0.97:
                tag = c.transfer(usb.IN, rng.randrange(0x81, 0x84), struct.pack("<I", rng.choice((0, 1, 64, 512, 16384))), done)
            else:
                c.send(usb.RESET)
                continue
            if rng.random() < 0.4:
                c.send(usb.CANCEL, 0, tag)
            if rng.random() < 0.3:
                time.sleep(rng.random() / 50)
        self.assertFalse(c.closed)
        self.assertEqual(switched, 30)
        note("1500 pieces of nonsense at the cable; answers by kind: %s", {n: kept.count(n) for n in sorted(set(kept))})
        at = self.con.mark()
        c.close()
        self.con.wait(BACK, 25, at)
        time.sleep(1.5)
        self.works()

    def test_the_reversing_camera(self):
        """On the protocol's side: who has the screen. Pictures keep coming meanwhile"""
        s = self.ready(self.plug())
        self.con.wait("video shown", 5, self.at)
        first = self.show(s, 60, 30)
        at, began = self.con.mark(), time.monotonic()
        self.tell("transfer screen 3 camera")
        self.con.wait("video hidden", 5, at)
        got = s.next_command(answer={"status": 0, "params": s.modes_now(2, 1)})
        self.assertEqual((got["type"], got["params"]["reasonStr"], got["params"]["resources"][0]["transferType"]), ("changeModes", "camera", 3))
        s.modes(1, 1)                               # the phone would like it back: no
        time.sleep(0.5)
        self.assertNotIn("video shown", "\n".join(self.con.log(at)))
        self.tell("transfer screen 4 camera")
        s.next_command(answer={"status": 0, "params": s.modes_now(1, 1)})
        self.con.wait("video shown", 5, at)
        self.tell("sums")
        self.con.wait(first, 15, at)

    def test_ended_in_the_middle(self):
        """Ended kindly, the receiver gives the port back; killed, its next start does"""
        for signal in ("TERM", "KILL"):
            at = self.con.mark()
            self.ready(self.plug())
            self.con.sh("slay -f -s %s cp-bench" % signal)
            if signal == "TERM":
                self.con.wait(BACK, 10, at)
            for p in self.phones:
                p.close()
            time.sleep(1)
            self.assertEqual("devu-omap3530-mg.so" in self.con.sh("ls /dev/io-usb"), signal == "TERM")
            at = self.con.mark()
            self.run_receiver()
            if signal == "KILL":
                self.con.wait("the port has no driver: loaded again", 5, at)
            self.assertIn("devu-omap3530-mg.so", self.con.sh("ls /dev/io-usb"))
            time.sleep(1)
            self.works()


@unittest.skipUnless(PLUGIN, "CP_PROFILE names the plugin made from cp_profile.c")
class Profile(Bench):
    """Where the instructions go: 300 pictures and the sound with them, no sums of pixels, and the radio alone for as long"""
    BOOT = {"CMC_OTG_ID": "low", "CMC_CHIP": "CHIP"}
    ENV = "CP_PIXELS=no"

    @classmethod
    def setUpClass(cls):
        cls.syms = cp_profile.symbols(PROGRAM + ".debug")
        mark = next(a for a, (_, name, _) in zip(*cls.syms) if name == "sums")
        cls.QEMU = ["-plugin", "DIR/profile.so,program=DIR/stick/cp-bench,mark=%#x,out=DIR/counts" % mark]
        super().setUpClass()
        cls.counts = os.path.join(cls.dir, "counts")

    def sums(self):
        before = len(cp_profile.parts(self.counts))
        self.tell("sums")
        end = time.monotonic() + 30
        while len(cp_profile.parts(self.counts)) == before:
            self.assertLess(time.monotonic(), end)
            time.sleep(0.2)
        time.sleep(1)

    def test_share(self):
        self.sums()                                 # 0
        time.sleep(10)
        self.sums()                                 # 1: ten seconds of nothing
        s = self.ready(self.plug())
        self.sums()                                 # 2: the way to a session
        got = s.stream(100, audioType="media", audioFormat=1 << 15)
        sound, samples = phone.Sound(s, got["dataPort"], got["id"]), random.randbytes(1408)
        count, began = 300, time.monotonic()
        def play():
            for i in range(count * 32000 // 1408 // 5):     # 48000 Hz, 4 bytes, 30 pictures a second
                sound.send(sound.packet(samples, 2))
                time.sleep(max(0, began + (i + 1) * 1408 / 192000 * PACE - time.monotonic()))
        t = threading.Thread(target=play)
        t.start()
        want = self.show(s, count, 30 / PACE)
        t.join()
        self.sums()                                 # 3
        self.con.wait(want, 30, self.at)
        data, parts = random.randbytes(60000), 50   # pictures before their settings are unsealed and thrown away
        p = self.picture(s)
        for _ in range(parts):
            p.picture(data)
        s.request("POST", "/feedback")
        time.sleep(3)
        self.sums()                                 # 4
        marks = cp_profile.parts(self.counts)
        idle, way, film, plain = (cp_profile.between(marks[i], marks[i + 1], self.syms, True) for i in range(4))
        note("ten seconds without a phone: %.1f million instructions of our program with the kernel for it", (sum(idle[0].values()) + idle[2]) / 1e6)
        note("from the plug to a session: %.0f million", (sum(way[0].values()) + way[2]) / 1e6)
        for line in cp_profile.table(way):
            note("  %s", line)
        note("a picture of 800x480 High Profile with its thirtieth of a second of sound, in instructions:")
        for line in cp_profile.table(film, count) + ["by function:"] + cp_profile.table(cp_profile.between(marks[2], marks[3], self.syms), count):
            note("  %s", line)
        note("3 million bytes of sealed picture without the decoder, instructions for 1000 bytes:")
        for line in cp_profile.table(plain, parts * len(data) // 1000):
            note("  %s", line)


class OtherChip(Bench):
    """Protocol 2, with an RSA key; and what the sessions above leave out"""
    BOOT, KIND = {"CMC_OTG_ID": "low", "CMC_CHIP": "CHIP"}, "rsa"

    def test_full_speed_and_microphone(self):
        at = self.con.mark()
        p = self.plug(high=False)
        s = self.ready(p)
        self.con.wait("protocol 2", 1, self.at)
        port = p.net.udp()
        got = s.stream(100, audioType="speechRecognition", audioFormat=1 << 4, input=True, dataPort=port.getsockname()[1])
        self.con.wait("microphone on, 16000 Hz", 5, at)
        self.tell("say")
        speech = phone.Sound(s, got["dataPort"], got["id"], port)
        self.assertEqual(sum((speech.hear()[1] for _ in range(3)), ()), tuple(i * 37 for i in range(800)))
        want = self.show(s, 60)
        self.tell("sums")
        self.con.wait(want, 20, at)
        p.close()
        self.con.wait(BACK, 15, at)


class Stick(Bench):
    """What a session leaves behind for the radio's own use of the port"""
    BOOT = {"CMC_OTG_ID": "low", "CMC_CHIP": "CHIP"}

    def test_speed_of_a_stick(self):
        before = self.stick()
        time.sleep(1)
        self.works()
        time.sleep(1)
        note("4 MB of a stick at the port: %.2f s before the first phone, %.2f s after it", before, self.stick())


class HighId(Bench):
    """The ID signal not connected, as with a board made for the device's role. The phone is the host at once"""
    BOOT, OPTIONS = {"CMC_OTG_ID": "open", "CMC_CHIP": "CHIP"}, "--only-device"

    def test_sessions(self):
        self.con.wait("the port is a device now, its ID signal is high", 5, self.at)
        for _ in range(3):
            at = self.con.mark()
            p = self.plug(change=False)
            want = self.show(self.ready(p), 60)
            self.tell("sums")
            self.con.wait(want, 15, at)
            p.close()
            self.con.wait("the session is over", 15, at)


class NoChip(Bench):
    """The program ends before it has touched the port: nothing changes for the radio"""
    BOOT = {"CMC_OTG_ID": "low"}

    def tearDown(self):
        for p in self.phones:
            p.close()

    def test_the_program_ends(self):
        self.con.wait("Apple chip: no answer", 10, self.at)
        time.sleep(1)
        self.assertNotIn("cp-bench", self.con.sh("pidin -p cp-bench ar"))
        c = self.cable()
        c.plug()
        time.sleep(4)
        self.assertFalse([a for a in c.asked if a[0] in "4c"])
        self.assertTrue([a for a in c.asked if a.startswith("8006")])    # an ordinary device of the stock programs
        c.close()
        time.sleep(1.5)
        self.stick()


class DeadChip(Bench):
    """A chip that never finishes a signature"""
    BOOT, QEMU = {"CMC_OTG_ID": "low", "CMC_CHIP": "CHIP"}, ["-global", "cmc-auth-chip.sign-ms=1000000"]

    def test_the_phone_waits_in_vain(self):
        for _ in range(2):
            at = self.con.mark()
            p = self.plug()
            with self.assertRaises((phone.Wrong, OSError, EOFError)):
                self.ready(p)
            self.con.wait("the phone's challenge gets no answer", 30, at)
            self.con.wait(BACK, 15, at)             # refused: the port is the radio's again before the phone goes
            p.close()
            time.sleep(12)                          # as after any refusal: for 10 s this one is waited for
        note("a chip that signs nothing: %s", "; ".join(sorted({line.split(None, 2)[-1] for line in self.log() if "Apple chip: no" in line})))
        self.stick()


class Hub(Bench):
    """As in cars with a hub behind the radio's plug"""
    BOOT = {"CMC_OTG_ID": "low", "CMC_HUB": "yes", "CMC_CHIP": "CHIP"}

    def test_the_phone_is_left_alone(self):
        c = self.cable()
        c.plug()
        self.con.wait("USB: a phone", 10, self.at)
        time.sleep(4)
        # Only whether it could, so that our page can name the other socket. Never to charge or to change
        self.assertEqual({a[:4] for a in c.asked if a[0] in "4c"}, {"c053"})
        self.assertNotIn(OURS, "\n".join(self.log()))
        c.close()
        self.stick("otg.0,port=otg.2")


def main():
    with tempfile.TemporaryDirectory() as Bench.shared:
        ok = unittest.main(exit=False, verbosity=2).result.wasSuccessful()
    print("\nMeasured (times are of this PC, not of a radio):")
    for n in numbers:
        print("  " + n)
    return not ok


if __name__ == "__main__":
    sys.exit(main())
