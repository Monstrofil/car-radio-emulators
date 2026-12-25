# SPDX-License-Identifier: GPL-2.0-or-later
"""CarPlay by the USB cable without a radio and without an iPhone: cp-receiver built for the PC with usb_wire.c, and iphone_usb.py
at the other end of the cable. The sessions are those of test_carplay.py; more are here about the cable itself: the change of
roles, what the radio is as a USB device, unplugging, bad lines and nonsense (cp_cable.c).

What the two ends agree on they took from the same documents. A real USB controller has no part in it.
CARPLAY_LONG=600 python3 tests/test_carplay_usb.py Cable.test_long     so many seconds of picture and sound"""
import concurrent.futures
import os
import random
import struct
import subprocess
import tempfile
import threading
import time
import unittest

from test_carplay import HERE, PPS, SPS, SRC, Bench, Radio, Sessions, able, phone
try:
    import iphone_usb as usb
except ImportError:
    usb = None

PARTS = ("gadget", "ncm", "role", "mdns", "net_usb")
LWIP = [os.path.join(dir, f) for dir, _, files in os.walk(os.path.join(SRC, "lwip")) for f in sorted(files) if f.endswith(".c")]
IP = ["-I" + SRC, "-I" + os.path.join(SRC, "lwip/src/include")]


class CableRadio(Radio):
    PROGRAM = "../rx-usb"

    def __init__(self, *args):
        self.phones = []
        super().__init__(*args)

    def plug(self, **options):
        """A phone that has the network card on"""
        p = usb.Phone(self.path("phone"), **options)
        self.phones.append(p)
        self.phone, self.net = p, p.net
        return p

    def link(self, **options):
        return phone.Link(self.plug().pipe, **options)

    def port(self):
        return self.net.names.look()[1]

    def close(self):
        for p in self.phones:
            p.close()
        super().close()
        wrong = [w for p in self.phones for w in p.net.wrong]
        if wrong:
            raise AssertionError("the radio's packets: %r" % wrong[:5])


@able
class Cable(Sessions, Bench):
    RADIO = CableRadio

    @classmethod
    def build(cls):
        # lwIP for the program, and with single pieces of memory for the nonsense
        objects = cls.parts()
        cls.compile(*[["-w", "-r", "-nostdlib", "-o", cls.path(name), *more, *IP, *LWIP] for name, more in
                      (("lwip.o", []), ("lwip-pieces.o", ["-DMEMP_MEM_MALLOC=1"]))])
        parts = [os.path.join(SRC, f + ".c") for f in PARTS]
        cls.compile(["-DCP_TEST_CHIP", *IP, "-o", cls.path("rx-usb")] + [os.path.join(SRC, f + ".c") for f in ("main", "session", "host", "loop", "usb_wire", "chip_test")] +
                    parts + objects + [cls.path("lwip.o"), "-lcrypto", "-lpthread"],
                    ["-D_GNU_SOURCE", "-DMEMP_MEM_MALLOC=1", *IP, "-o", cls.path("cable"), os.path.join(HERE, "cp_cable.c"), *parts, cls.path("lwip-pieces.o")])

    def run_cable(self, *jobs):
        jobs = [(j, subprocess.Popen([self.path("cable"), *j], cwd=tempfile.mkdtemp(dir=self.dir), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)) for j in jobs]
        for j, p in jobs:
            out = p.communicate(timeout=300)[0].decode(errors="replace")
            self.assertEqual((p.returncode, "runtime error" in out), (0, False), "%r: %s" % (j, out[-6000:]))

    def at_work(self, r, chip="rsa", **options):
        """A phone with a session: (session, picture's stream)"""
        r.plug(**options)
        phone.authenticate(phone.Link(r.phone.pipe), phone.Chip(self.path(chip) + "/test.pem"), log=lambda *a: None)
        return self.picture(self.paired(r, chip))

    def picture(self, s):
        s.setup()
        s.modes()
        got = s.stream(110)
        p = phone.Picture(s, got["dataPort"], got["id"])
        self.addCleanup(p.sock.close)
        p.settings(SPS, PPS, 640, 480)
        return s, p

    def pictures(self, r, p, count=20, size=20000, before=b""):
        """Pictures of random bytes arrive as they were"""
        want = before + b"\0\0\0\1" + SPS + b"\0\0\0\1" + PPS
        for i in range(count):
            data = random.randbytes(size)
            p.picture(data)
            want += b"\0\0\0\1" + data
        self.until(lambda: len(r.read("video.h264")) >= len(want), 60)
        self.assertTrue(r.read("video.h264") == want, "the picture is not what was sent")

    # ---- parts

    def test_known(self):
        self.run_cable(["known"])

    def test_nonsense(self):
        self.run_cable(*[["fuzz", "5000", str(seed)] for seed in (1, 2, 3)])

    # ---- the change of roles

    def test_phones_that_do_not_change(self):
        says = {"cannot": "no CarPlay: the phone stays an ordinary device", "dumb": "no answer about CarPlay: the phone stays",
                "refuses": "does not want to become the host", "stays": "it said yes and does not go", "vanishes": "does not come as the host"}
        radios = {mood: self.radio() for mood in list(says) + ["stick"]}
        cables = {}
        for mood, r in radios.items():
            c = cables[mood] = usb.Cable(r.path("phone"), mood)
            self.addCleanup(c.close)
            c.plug()
        for mood, what in says.items():
            radios[mood].wait(what, 15)
        time.sleep(0.5)
        for mood, r in radios.items():
            c = cables[mood]
            asked = [a[:4] for a in c.asked]
            self.assertEqual(asked, {"stick": ["8006", "0005"], "cannot": ["8006", "0005", "c053"], "dumb": ["8006", "0005", "c053"]}.get(
                mood, ["8006", "0005", "c053", "4040", "4051"]), mood)
            self.assertFalse(c.pulled, mood)        # the radio is the host again, or still
            if mood == "vanishes":
                continue
            c.send(usb.SWAPPED | usb.PULL, 0, 0, b"\0\1")   # unplugged and plugged in again: now it wants to
            time.sleep(0.1)
            c.asked.clear()
            c.mood = "willing"
            c.left.clear()
            c.change()
            usb.Radio(c)

    def test_asked_no_more_than_three_times(self):
        r = self.radio()
        c = usb.Cable(r.path("phone"))
        self.addCleanup(c.close)
        for _ in range(3):
            c.asked.clear()
            c.left.clear()
            c.change()
            c.send(usb.DETACH)                      # before it looked at the radio
            c.pulled = False
            time.sleep(0.1)
        c.asked.clear()
        c.plug()
        r.wait("too many changes of roles in vain")
        self.assertNotIn("c053", [a[:4] for a in c.asked])

    def test_only_device(self):
        r = self.radio("rsa", "--only-device")
        for _ in range(2):
            s, p = self.at_work(r, change=False)
            r.phone.close()
            self.until(lambda: "the session is over" in r.log())

    # ---- the radio as a device

    def test_requests(self):
        r = self.radio()
        c = r.plug(high=False).cable                # and full speed
        d = r.phone.radio
        phone.authenticate(phone.Link(r.phone.pipe), phone.Chip(self.path("rsa/test.pem")), log=lambda *a: None)
        self.assertEqual(c.request(0x80, 0, 0, 0, 2), b"\1\0")
        self.assertEqual(c.request(0x81, 10, 0, d.data, 1), b"\1")
        self.assertEqual(c.request(0xa1, 0x85, 0, d.control, 4), struct.pack("<I", 12288))
        self.assertEqual(c.request(0xa1, 0x83, 0, d.control, 2), b"\0\0")
        for bad in ((0x80, 6, 0x900), (0x80, 6, 0x3ff, 0x409, 255), (0, 9, 2), (0x81, 0, 0, 9, 2), (1, 11, 1, d.control), (1, 11, 2, d.data), (0x82, 0, 0, 0x85, 2),
                    (2, 3, 0, 0x85), (0xa1, 0x81, 0, d.control, 6), (0x21, 0x84, 1, d.control), (0x21, 0x8a, 1, d.control), (0xa1, 0x80, 0, d.data, 28),
                    (0xc0, 1, 0, 0, 4), (0x80, 0x33, 0, 0, 1)):
            with self.assertRaises(usb.Stall, msg="%r" % (bad,)):
                c.request(*bad)
        for size in (0, 2047, 16385, 0xffffffff):
            with self.assertRaises(usb.Stall):
                c.request(0x21, 0x86, 0, d.control, 0, struct.pack("<I", size))
        # a halt, and its end
        c.request(2, 3, 0, d.iap2[1])
        self.assertEqual(c.request(0x82, 0, 0, d.iap2[1], 2), b"\1\0")
        with self.assertRaises(usb.Stall):
            c.out(d.iap2[1], b"x")
        c.request(2, 1, 0, d.iap2[1])
        self.assertEqual(c.request(0x82, 0, 0, d.iap2[1], 2), b"\0\0")
        c.out(d.iap2[1], b"x")
        self.assertTrue(r.phone.net.names.look())
        # small blocks, as the phone wants them
        c.request(0x21, 0x86, 0, d.control, 0, struct.pack("<I", 2048))
        biggest = []
        old = r.phone.net.stream.take
        r.phone.net.stream.take = lambda data: (biggest.append(len(data or b"")), old(data))
        s, p = self.picture(self.paired(r))
        s.request("GET", "/info")
        self.pictures(r, p, 3)
        self.assertTrue(0 < max(biggest) <= 2048)

    def test_bus_reset(self):
        """The phone begins anew, at three places"""
        r = self.radio()
        for again in range(2):
            c = r.plug().cable if not again else c
            for steps in range(3):
                c.send(usb.RESET)
                if steps:
                    d = usb.Radio(c)
                if steps == 2:
                    pipe = usb.Pipe(c, d.iap2)
                    d.card_on()
                    phone.authenticate(phone.Link(pipe), phone.Chip(self.path("rsa/test.pem")), log=lambda *a: None)
                    r.net = usb.Net(d)
                    s, p = self.picture(self.paired(r))
                    self.assertEqual(r.net.wrong, [])
        self.pictures(r, p, 5)

    def test_a_silent_bus(self):
        """The radio feeds the cable, so it knows of an unplugged phone only by the silence"""
        r = self.radio()
        s, p = self.at_work(r)
        for _ in range(4):                          # shorter ones are none
            r.phone.cable.send(usb.SUSPEND)
            time.sleep(1)
            r.phone.cable.send(usb.RESUME)
        s.request("POST", "/feedback")
        r.phone.cable.send(usb.SUSPEND)
        r.wait("the phone is silent: unplugged")
        r.wait("the session is over")
        self.until(lambda: not r.phone.cable.pulled)
        self.assertFalse(r.phone.cable.pulled)

    def test_the_card_off_and_on(self):
        r = self.radio()
        s, p = self.at_work(r)
        d = r.phone.radio
        for i in range(3):
            d.card_off()
            r.net.over = True
            self.until(lambda: r.log().count("the session is over") == i + 1)
            d.card_on()
            r.net = usb.Net(d)                      # iAP2 went on all the time
            s, p = self.picture(self.paired(r))
        self.pictures(r, p, 5)

    # ---- unplugged

    def test_unplugged_while_it_changes(self):
        """The plug is pulled at one stage. Then a phone comes that stays: it is served, in 10 s at most, after which the radio is host again"""
        stages = "plugged in", "asked for CarPlay", "asked to change", "off the bus", "attached", "reset", "looked at", "configured", "network card on"
        radios = {at: self.radio() for at in stages}
        failed = {}
        def one(at, r):
            reached = []
            def stage(name):
                if name == at:
                    reached.append(at)
                    c.close()
            c = usb.Cable(r.path("phone"), stage=stage)
            try:
                c.change(1)
                usb.Radio(c).card_on()
            except (EOFError, phone.Wrong):
                pass
            c.close()
            c = usb.Cable(r.path("phone"))
            try:
                c.change(15)
                usb.Radio(c).card_on()
                self.assertTrue(reached)
            except Exception as e:
                failed[at] = "%r\n%s" % (e, r.log())
            c.close()
        threads = [threading.Thread(target=one, args=a) for a in radios.items()]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(failed, {})

    def test_unplugged_while_it_works(self):
        r = self.radio()
        chip = phone.Chip(self.path("rsa/test.pem"))
        last = None
        for at in ("link", "certificate", "names", "pairing", "session", "sound", "picture"):
            p = r.plug()
            link = phone.Link(p.pipe)
            if at == "link":
                link.open()
            elif at == "certificate":
                link.open()
                link.ask(0x1d00, answer=0x1d01)
                link.send(phone.message(0x1d02))
                link.send(phone.message(0xaa00))
            else:
                phone.authenticate(link, chip, log=lambda *a: None)
            if at == "pairing":
                s = phone.Session(r.port(), chip, phone.new_identity(), net=r.net)
                s.pair(1, (phone.METHOD, 0))
            elif at in ("session", "sound", "picture"):
                s = self.paired(r, identity=last)
                last = s.identity
                s.setup()
                if at == "sound":
                    got = s.stream(100, audioType="media", audioFormat=1 << 15)
                    sound = phone.Sound(s, got["dataPort"], got["id"])
                    for _ in range(5):
                        sound.send(sound.packet(bytes(1408), 2))
                elif at == "picture":
                    got = s.stream(110)
                    out = phone.Picture(s, got["dataPort"], got["id"])
                    out.settings(SPS, PPS, 640, 480)
                    threading.Timer(0.05, p.close).start()
                    with self.assertRaises(OSError):
                        while True:
                            out.picture(bytes(100000))
            p.close()
        s, p = self.at_work(r)                      # and still it works
        s.request("POST", "/feedback")
        self.assertEqual(r.log().count("a session with"), 4)
        self.assertEqual(r.log().count("the session is over"), 3)

    # ---- bad lines, slow ends, hostile phones

    def test_a_bad_line(self):
        """No cable is like that, but the parts above it have to stand it"""
        r = self.radio()
        s, p = self.at_work(r, faults=dict(lose=0.03, twice=0.03, late=0.05))
        self.pictures(r, p, 25)
        for _ in range(20):
            s.request("POST", "/feedback")
        r.tell("touch 0 1 1")
        s.next_command(10)
        counts = r.net.counts
        self.assertTrue(counts["lost"] > 10 and counts["twice"] > 10 and counts["late"] > 10, counts)

    def test_slow_ends(self):
        r = self.radio()
        s, p = self.at_work(r, delay=0.01)          # the phone needs its time for each transfer
        self.pictures(r, p, 5)
        done = len(r.read("video.h264"))
        r.phone.cable.delay = 0
        def busy():                                 # and the radio does nothing for a while, again and again
            for _ in range(5):
                r.tell("sleep 250")
                time.sleep(0.3)
        t = threading.Thread(target=busy)
        t.start()
        want = r.read("video.h264")
        for _ in range(40):
            data = random.randbytes(30000)
            p.picture(data)
            want += b"\0\0\0\1" + data
        t.join()
        self.until(lambda: len(r.read("video.h264")) >= len(want), 20)
        self.assertTrue(done and r.read("video.h264") == want)
        s.request("POST", "/feedback")

    def test_hostile_blocks_and_packets(self):
        r = self.radio()
        s, p = self.at_work(r)
        net, out = r.net, r.phone.radio.net[1]
        rnd = random.Random(3)
        good = usb.block([bytes(rnd.randrange(14, 1515)) for _ in range(5)], 1)
        for i in range(300):
            b = bytearray(good)
            for _ in range(rnd.randrange(1, 4)):
                b[rnd.choice((rnd.randrange(48), rnd.randrange(len(b))))] = rnd.randrange(256)
            r.phone.cable.out(out, bytes(b[:rnd.choice((len(b), rnd.randrange(1, len(b))))]))
        for size in (0, 1, 512, 16384, 16385, 40000, 65000):
            r.phone.cable.out(out, bytes(size))
        for i in range(300):                        # packets for the radio's address, sound outside, nonsense inside
            net.upper(net.host, rnd.choice((6, 17, 58)), rnd.randbytes(rnd.randrange(24, 200)), rnd.choice((2, 6, 16)))
            net.packet(net.address, net.host, rnd.choice((0, 43, 44, 60, 59, 99)), rnd.randbytes(rnd.randrange(0, 100)))
        for i in range(200):                        # from port 5353, as it must be
            net.names.send(rnd.randbytes(12) if i % 2 else struct.pack("!HHHHHH", 0, 0x8400, 0, 3, 0, 0) + rnd.randbytes(rnd.randrange(300)))
        s.request("POST", "/feedback")
        self.pictures(r, p, 5)
        self.assertIn("a block makes no sense", r.log())

    def test_nonsense_instead_of_a_phone(self):
        host, r = self.radio(), self.radio("rsa", "--only-device")
        rnd = random.Random(4)
        for i in range(120):
            c = usb.Cable((r if i % 4 else host).path("phone"))
            try:
                if i % 7 == 0:
                    c.sock.sendall(rnd.randbytes(5000))
                if i % 4 > 1:
                    c.attach()
                for _ in range(60):
                    c.send(rnd.choice((1, 2, 3, 4, 5, 5, 6, 6, 7, 0x91, 0x92)), rnd.choice((0, 1, 0x81, 0x82, 3, 0x83, rnd.randrange(256))), rnd.randrange(8),
                           rnd.choice((b"\1", b"", struct.pack("<I", 512), struct.pack("<BBHHH", 0, 9, 1, 0, 0), struct.pack("<BBHHH", 1, 11, 1, 2, 0), rnd.randbytes(rnd.randrange(600)))))
            except (usb.Unplugged, OSError, phone.Wrong):
                pass
            c.close()
        s, p = self.at_work(r, change=False)
        self.pictures(r, p, 2)

    # ---- the network

    def test_the_radio_in_the_network(self):
        r = self.radio()
        self.genuine(r)
        n = r.net.names
        name, port, address, texts = n.look()
        self.assertEqual((name, port), ("Car radio", 7000))
        self.assertEqual(sorted(texts), ["deviceid", "features", "flags", "model", "pk", "srcvers"])
        request, headers = n.invitation()
        self.assertEqual((request, headers["AirPlay-Receiver-Device-ID"]), ("GET /ctrl-int/1/connect HTTP/1.1", texts["deviceid"]))
        s = self.paired(r)
        info = s.request("GET", "/info")
        self.assertEqual(info["deviceID"], texts["deviceid"])
        r.net.icmp(r.net.address, address, 128, b"\0\1\0\1" + bytes(1000))
        self.until(lambda: r.net.counts["echoes"])
        self.assertEqual(r.net.counts["echoes"], 1)
        r.net.udp().sendto(b"x", r.net.where(9))    # nobody listens there
        self.until(lambda: r.net.counts["unreachable"])
        self.assertEqual(r.net.counts["unreachable"], 1)
        with self.assertRaises(ConnectionRefusedError):
            r.net.connect(9)

    def test_our_address_is_taken(self):
        """A phone with the radio's address: no network rather than a wrong one"""
        r = self.radio()
        c = usb.Cable(r.path("phone"))
        self.addCleanup(c.close)
        c.change()
        d = usb.Radio(c)
        d.card_on()
        r.net = usb.Net(d)
        first = r.net.mac[0] ^ 6
        r.net.address = r.net.address[:8] + bytes([first]) + r.net.address[9:]
        r.wait("has our address already")
        c.close()
        s, p = self.at_work(r)
        self.pictures(r, p, 2)

    # ---- long

    @unittest.skipUnless(os.environ.get("CARPLAY_LONG"), "takes long: CARPLAY_LONG=seconds")
    def test_long(self):
        """Picture and sound like a phone's: 30 pictures and 136 packets of sound a second. The program does not grow"""
        os.environ["ASAN_OPTIONS"] = "quarantine_size_mb=1"     # else the sanitizer keeps 256 MB that were given back
        r = self.radio()
        s, p = self.at_work(r)
        got = s.stream(100, audioType="media", audioFormat=1 << 15)
        sound = phone.Sound(s, got["dataPort"], got["id"])
        def size():
            with open("/proc/%d/statm" % r.process.pid) as f:
                return int(f.read().split()[1]) * 4
        began, seconds, sizes = time.monotonic(), int(os.environ["CARPLAY_LONG"]), []
        def play():
            i = 0
            while time.monotonic() - began < seconds:
                sound.send(sound.packet(struct.pack("<I", i) * 352, 2))
                i += 1
                time.sleep(max(0, began + i * 1408 / 192000 - time.monotonic()))
            self.sounds = i
        t = threading.Thread(target=play)
        t.start()
        n = 0
        while time.monotonic() - began < seconds:
            p.picture(random.randbytes(60000 if n % 60 == 0 else 8000))
            n += 1
            if n % 60 == 0:
                s.request("POST", "/feedback")
                r.tell("touch 0 1 1\ntouch 1 1 1")
                s.next_command()
                s.next_command()
            if n % 300 == 0:
                sizes.append(size())
            time.sleep(max(0, began + n / 30 - time.monotonic()))
        t.join()
        want = 8 + len(SPS + PPS) + sum(4 + (60000 if i % 60 == 0 else 8000) for i in range(n))
        self.until(lambda: len(r.read("video.h264")) >= want)
        self.assertEqual(len(r.read("video.h264")), want)
        self.until(lambda: len(r.read("sound1.raw")) >= self.sounds * 1408)
        heard = r.read("sound1.raw")
        lost = sum(heard[i * 1408:i * 1408 + 4] != struct.pack("<I", i) for i in range(self.sounds))
        print("%d pictures, %d packets of sound, %d lost; kilobytes: %r; %r" % (n, self.sounds, lost, sizes, dict(r.net.counts)))
        self.assertLess(lost, self.sounds / 1000)
        self.assertLess(sizes[-1], sizes[len(sizes) // 4] * 1.05)


class SideBySide(unittest.TestSuite):
    """Most of these tests wait most of the time: for an address that nobody else has, for the end of a time limit"""

    def run(self, result, debug=False):
        Cable.setUpClass()
        try:
            with concurrent.futures.ThreadPoolExecutor(6) as pool:
                list(pool.map(lambda test: test.run(result), self))
        finally:
            Cable.tearDownClass()
        return result


def load_tests(loader, tests, pattern):
    return tests if getattr(Cable, "__unittest_skip__", False) else SideBySide(map(Cable, loader.getTestCaseNames(Cable)))


if __name__ == "__main__":
    unittest.main()
