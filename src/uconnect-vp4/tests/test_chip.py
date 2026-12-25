#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The authentication chip for tests on I2C2, with keys made here by make-test-chip.sh. OpenSSL's program judges its answers."""
import os, struct, subprocess, tempfile, time, unittest
from cmc import HERE, QEMU, SRAM, Machine

I2C2 = 0x48072000
MS = 10**6
MAKE = os.path.join(HERE, "../carplay/make-test-chip.sh")


def openssl(*args, data=None):
    return subprocess.run(["openssl", *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


class Chip(unittest.TestCase):
    kind, protocol, size, answer = "rsa", 2, 20, 128

    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="cmc-chip-")
        cls.folder = cls.temporary.name
        subprocess.run(["sh", MAKE, cls.folder, cls.kind], check=True, stdout=subprocess.DEVNULL)
        cls.der = openssl("x509", "-in", cls.folder + "/test.pem", "-outform", "DER").stdout

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def machine(self, *args, options=None):
        m = Machine(*args, options=",test-chip=" + self.folder if options is None else options)
        self.addCleanup(m.close)
        self.m = m
        self.on()
        return m

    def on(self):
        self.m.write(I2C2 + 0x24, 0x8000, 2)

    def r(self, a):
        return self.m.read(I2C2 + a, 2)

    def w(self, a, v):
        self.m.write(I2C2 + a, v, 2)

    def begin(self, size, how, address):
        self.w(0x08, 0x6FFF)
        self.w(0x2C, address)
        self.w(0x18, size)
        self.w(0x24, 0x8403 | how)

    def send(self, data, address=0x10):
        self.begin(len(data), 0x200, address)
        for b in data:
            if self.r(0x08) & 2:
                return False
            self.w(0x1C, b)
        return not self.r(0x08) & 2

    def recv(self, size, address=0x10):
        self.begin(size, 0, address)
        return None if self.r(0x08) & 2 else bytes(self.r(0x1C) for _ in range(size))

    def put(self, *data):
        self.assertTrue(self.send(bytes(data)))
        self.m.step(MS)

    def get(self, number, size=1):
        self.put(number)
        data = self.recv(size)
        self.assertIsNotNone(data)
        self.m.step(MS)
        return data

    def challenge(self, data):
        if self.protocol == 2:
            self.put(0x20, 0, len(data))
        self.put(0x21, *data)
        if self.protocol == 2:
            self.put(0x11, 0, 128)

    def sign(self, data):
        self.challenge(data)
        self.put(0x10, 1)
        self.assertFalse(self.send(b"\x10"))
        self.m.step(398 * MS)
        self.assertFalse(self.send(b"\x10"))
        self.m.step(2 * MS)
        return self.get(0x10)[0]

    def good(self, data, signature):
        """OpenSSL's judgement"""
        path = self.m.path
        if len(signature) == 64:
            def number(v):
                v = v.lstrip(b"\0")
                v = b"\0" + v if v[0] & 128 else v
                return bytes([2, len(v)]) + v
            signature = number(signature[:32]) + number(signature[32:])
            signature = bytes([0x30, len(signature)]) + signature
        for name, content in (("data", data), ("signature", signature)):
            with open(path(name), "wb") as f:
                f.write(content)
        return openssl("pkeyutl", "-verify", "-certin", "-inkey", self.folder + "/test.pem", "-in", path("data"), "-sigfile",
                       path("signature"), "-pkeyopt", "digest:" + ("sha1" if len(data) == 20 else "sha256")).returncode == 0

    def test_registers(self):
        self.machine()
        fixed = bytes([0xEE, 0, self.protocol, 0])      # a version that no source gives for a real one
        self.assertEqual(self.get(0, 4), fixed)
        self.assertEqual(self.get(4, 4), bytes(4))
        self.assertEqual(self.get(0, 9), fixed + bytes(5))
        self.assertEqual((self.get(5), self.get(0x10)), (b"\0", b"\0"))
        power_up = (128, 20) if self.protocol == 2 else (0, 0)
        self.assertEqual((self.get(0x11, 2)[1], self.get(0x20, 2)[1]), power_up)

    def test_certificate(self):
        self.machine()
        size = int.from_bytes(self.get(0x30, 2), "big")
        data = b"".join(self.get(0x31 + i, 128) for i in range((size + 127) // 128))
        self.assertEqual(data[size:].strip(b"\0"), b"")
        text = openssl("pkcs7", "-inform", "DER", "-print_certs", data=data[:size]).stdout
        self.assertEqual(openssl("x509", "-outform", "DER", data=text).stdout, self.der)
        self.assertEqual(self.get(0x30, 2 + size)[2:], data[:size])         # in one go

    def test_signatures(self):
        m = self.machine()
        for data in bytes(self.size), b"\xff" * self.size, os.urandom(self.size), os.urandom(self.size):
            self.assertEqual(self.sign(data), 0x10)
            self.assertEqual(self.get(5), b"\0")
            self.assertEqual(int.from_bytes(self.get(0x11, 2), "big"), self.answer)
            signature = self.get(0x12, self.answer)
            self.assertTrue(self.good(data, signature))
            self.assertFalse(self.good(bytes([data[0] ^ 1]) + data[1:], signature))
        m.qmp("system_reset")
        m.step(1)
        self.on()
        self.assertEqual((self.get(0x10), self.get(0x12, 128), self.get(0x21, 128)), (b"\0", bytes(128), bytes(128)))

    def test_busy(self):
        self.machine("-global", "cmc-auth-chip.access-us=2000", "-global", "cmc-auth-chip.sign-ms=1000")
        self.assertTrue(self.send(b"\0"))
        self.assertIsNone(self.recv(1))
        self.m.step(1999000)
        self.assertIsNone(self.recv(1))
        self.m.step(1000)
        self.assertEqual(self.recv(1), b"\xee")

    def test_errors(self):
        self.machine()
        self.challenge(b"short")
        self.put(0x10, 1)
        self.m.step(400 * MS)
        self.assertEqual((self.get(0x10), self.get(5), self.get(5)), (b"\x80", b"\4", b"\0"))
        self.put(0, 1)                                                      # read only
        self.assertEqual((self.get(5), self.get(0)), (b"\2", b"\xee"))
        self.get(0x40, 3)
        self.assertEqual(self.get(5), b"\1")
        self.put(0x10, 7)                                                   # no such order
        self.assertEqual(self.get(0x10), b"\x80")
        self.put(0x21, *range(200))
        self.put(0xFF, *range(200))
        self.get(0xFF, 300)
        self.get(5)
        self.assertEqual(self.sign(bytes(self.size)), 0x10)

    def test_neighbours(self):
        """The settings memory on the same bus answers while the chip works"""
        self.machine()
        self.challenge(bytes(self.size))
        self.put(0x10, 1)
        self.assertTrue(self.send(b"\0\0", 0x50))
        self.assertIsNotNone(self.recv(4, 0x50))
        self.assertFalse(self.send(b"\0"))
        self.assertFalse(self.send(b"\0", 0x11))

    @unittest.skipUnless(os.environ.get("CMC_QEMU_SNAPSHOT"), "CMC_QEMU_SNAPSHOT: a QEMU that saves the other devices without their state")
    def test_snapshot(self):
        import cmc
        self.addCleanup(setattr, cmc, "QEMU", cmc.QEMU)
        cmc.QEMU = os.environ["CMC_QEMU_SNAPSHOT"]
        m = self.machine()
        data = os.urandom(self.size)
        self.challenge(data)
        self.put(0x10, 1)
        state = m.path("state")
        self.assertEqual(m.qmp("xen-save-devices-state", filename=state, live=True), {})
        with open(state, "rb") as f:
            saved = f.read()
        key = openssl("pkey", "-in", self.folder + "/test.key", "-outform", "DER").stdout
        self.assertGreater(len(key), 100)
        self.assertFalse(any(key[i:i + 16] in saved for i in range(40, len(key) - 16) if any(key[i:i + 16])))
        m = self.machine("-global", "migration.send-configuration=off", "-incoming", "defer")
        self.assertEqual(m.qmp("migrate-incoming", uri="file:" + state), {})
        for _ in range(100):
            if m.qmp("query-status")["running"]:
                break
            time.sleep(.02)
        self.on()
        self.assertFalse(self.send(b"\x10"))
        m.step(500 * MS)                                                  # qtest's clock begins anew
        self.assertEqual(self.get(0x10), b"\x10")
        self.assertTrue(self.good(data, self.get(0x12, self.answer)))


class Chip3(Chip):
    kind, protocol, size, answer = "ec", 3, 32, 64


class Files(unittest.TestCase):
    """What the chip refuses"""
    def refusal(self, folder):
        """What QEMU says when it ends at once"""
        with open(folder + "/ipl", "wb") as f:
            f.write(struct.pack("<18I", 64, SRAM, *[0xEAFFFFFE] * 16))
        return subprocess.run([QEMU, "-M", "harman-cmc,test-chip=" + folder, "-display", "none", "-accel", "qtest", "-serial", "null",
                               "-bios", folder + "/ipl"], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)

    def make(self, folder, *args, name="TEST CHIP - NOT APPLE", bits="rsa:1024"):
        openssl("req", "-x509", "-newkey", bits, "-nodes", "-days", "9", "-subj", "/CN=" + name, *args, "-keyout",
                folder + "/test.key", "-out", folder + "/test.pem")

    def test_off(self):
        m = Machine()
        self.addCleanup(m.close)
        c = Chip()
        c.m = m
        c.on()
        self.assertFalse(c.send(b"\0"))

    def test_refused(self):
        with tempfile.TemporaryDirectory(prefix="cmc-chip-") as d:
            self.make(d)
            Machine(options=",test-chip=" + d).close()
            refused = {}
            for what in "name", "bits", "other", "cut", "junk", "none":
                self.make(d, **{"name": {"name": "Somebody"}, "bits": {"bits": "rsa:2048"}}.get(what, {}))
                key = d + "/test.key"
                if what == "other":
                    openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:1024", "-out", key)
                elif what in ("cut", "junk"):
                    with open(key) as f:
                        lines = f.read().split("\n")
                    with open(key, "w") as f:
                        f.write("\n".join(lines[:4] + lines[-2:]) if what == "cut" else lines[0] + "\nMIIB\n" + lines[-2])
                elif what == "none":
                    os.unlink(key)
                end = self.refusal(d)
                refused[what] = end.returncode == 1 and "test.key" in end.stderr or "test.pem" in end.stderr
                self.assertNotIn("Sanitizer", end.stderr)
            self.assertEqual(refused, dict.fromkeys(refused, True))


if __name__ == "__main__":
    unittest.main()
