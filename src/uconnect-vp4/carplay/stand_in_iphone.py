#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for an iPhone, for tests of cp-receiver: the phone's side of the iAP2 link, the check of the radio's chip,
pairing, the control connection, a picture and sound.

It was written from the same public sources as the receiver (../CARPLAY.md). So it finds mistakes in checksums, order, keys
and signatures, but if a source was read wrongly, both sides are wrong together. That they agree says nothing about
an iPhone. It trusts one certificate only: that of a test chip made by make-test-chip.sh, named as an argument. It has no
key or certificate of Apple, and a genuine chip would be refused.

Usage: stand_in_iphone.py SOCKET --trust TEST.PEM [--port-file FILE] [--state FILE] [--video FILE.h264] [--sound FILE.raw]
The video is H.264 with start codes, the sound 48 kHz, two voices, 16 bits. Needs Python's "cryptography"."""
import argparse
import hashlib
import hmac
import json
import os
import plistlib
import random
import socket
import struct
import sys
import threading
import time
import uuid

from cryptography import x509
from cryptography.exceptions import InvalidSignature, InvalidTag
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, ed25519, padding, rsa, utils, x25519
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.serialization import pkcs7

MARKER = bytes.fromhex("ff550200ee10")
SYN, ACK, EAK, RST = 0x80, 0x40, 0x20, 0x10
TEST_NAME = "TEST CHIP - NOT APPLE"


class Wrong(Exception):
    """The radio did what the sources do not allow"""


def need(ok, what):
    if not ok:
        raise Wrong(what)


# ---- iAP2: link ----

def checksum(data):
    return -sum(data) & 0xff


def packet(control, seq, ack, session=0, data=b""):
    head = struct.pack(">HHBBBB", 0xff5a, 9 + (len(data) + 1 if data else 0), control, seq & 0xff, ack & 0xff, session)
    return head + bytes([checksum(head)]) + (data + bytes([checksum(data)]) if data else b"")


def message(number, *parameters):
    body = b"".join(struct.pack(">HH", len(d) + 4, n) + d for n, d in parameters)
    return struct.pack(">HHH", 0x4040, len(body) + 6, number) + body


def parameters(data):
    out = []
    while data:
        need(len(data) >= 4, "a parameter is cut off")
        size, number = struct.unpack(">HH", data[:4])
        need(4 <= size <= len(data), "a parameter of %d bytes" % size)
        out.append((number, data[4:size]))
        data = data[size:]
    return out


class Link:
    """The phone's side. @faults: a dict with the chances of "lose", "twice", "spoil" and "deaf" (we did not hear), for
    tests; the radio may then send again what it sent, and must send nothing else."""
    OFFER = bytes.fromhex("017fffff") + struct.pack(">HHBB", 300, 50, 30, 20)

    def __init__(self, sock, faults=None, seed=1, offer=OFFER, cut=None):
        self.sock, self.faults, self.random, self.offer, self.cut = sock, faults or {}, random.Random(seed), offer, cut
        self.buffer = b""
        self.seq = self.random.randrange(256)       # the last one we sent
        self.ack = None                             # the last one from the radio
        self.waiting = []                           # [number, packet, time]: not acknowledged
        self.whole = b""
        self.seen = {}                              # number: data, for repeated ones
        self.messages = []
        self.counts = dict(repeated=0, lost=0, out_of_order=0)

    def chance(self, name):
        return self.random.random() < self.faults.get(name, 0)

    def write(self, data):
        if self.chance("lose"):
            return
        if self.chance("spoil"):
            at = self.random.randrange(len(data))
            data = data[:at] + bytes([data[at] ^ 1 << self.random.randrange(8)]) + data[at + 1:]
        for _ in range(2 if self.chance("twice") else 1):
            if self.cut:                            # in small pieces
                for at in range(0, len(data), self.cut):
                    self.sock.sendall(data[at:at + self.cut])
            else:
                self.sock.sendall(data)

    def read(self, timeout):
        """The next piece from the radio: the marker, or (control, seq, ack, session, data); None after the time"""
        end = time.monotonic() + timeout
        while True:
            if self.buffer.startswith(MARKER):
                self.buffer = self.buffer[6:]
                return MARKER
            if len(self.buffer) >= 9:
                b = self.buffer
                size, control, seq, ack, session = struct.unpack(">HBBBB", b[2:8])
                need(b[:2] == b"\xff\x5a" and not sum(b[:9]) & 0xff, "a header with a wrong checksum: " + b[:9].hex())
                need(size == 9 or size > 10, "a length of %d" % size)
                if len(b) >= size:
                    self.buffer = b[size:]
                    need(size == 9 or not sum(b[9:size]) & 0xff, "data with a wrong checksum")
                    if self.chance("deaf"):
                        self.counts["lost"] += size > 9
                        continue
                    return control, seq, ack, session, b[9:size - 1] if size > 9 else b""
            left = end - time.monotonic()
            if left <= 0:
                return None
            self.sock.settimeout(left)
            try:
                got = self.sock.recv(65536)
            except socket.timeout:
                return None
            if not got:
                raise EOFError("the radio closed the link")
            self.buffer += got

    def open(self):
        need(self.read(20) == MARKER, "the radio begins without the marker")
        self.sock.sendall(MARKER)
        while True:
            p = self.read(5)
            need(p, "no SYN")
            if p != MARKER:
                break
        control, seq, ack, session, data = p
        need(control == SYN and session == 0 and ack == 0, "not a SYN: %02x" % control)
        need(len(data) >= 13 and (len(data) - 10) % 3 == 0 and data[0] == 1, "a SYN of %d bytes" % len(data))
        sessions = [tuple(data[i:i + 3]) for i in range(10, len(data), 3)]
        control_sessions = [s for s in sessions if s[1] == 0]
        need(len(control_sessions) == 1, "sessions: %r" % (sessions,))
        self.session, self.radio_offer, self.ack = control_sessions[0][0], data[:10], seq
        self.window, self.most = data[1], struct.unpack(">H", data[2:4])[0]
        answer = packet(SYN | ACK, self.seq, seq, 0, self.offer + data[10:])
        for _ in range(20):
            self.write(answer)
            p = self.read(0.4)
            if p and p != MARKER and p[0] == ACK and p[2] == self.seq:
                need(p[1] == seq and not p[4], "the first acknowledgement carries number %d, not %d" % (p[1], seq))
                return
            need(not p or (p != MARKER and p[:2] == (SYN, seq)), "neither an acknowledgement nor the SYN again: %r" % (p,))
        raise Wrong("our SYN gets no answer")

    def send(self, data):
        for at in range(0, len(data), self.most - 10):
            self.seq = self.seq + 1 & 0xff
            p = packet(ACK, self.seq, self.ack, self.session, data[at:at + self.most - 10])
            self.waiting.append([self.seq, p, time.monotonic()])
            self.write(p)

    def pump(self, timeout):
        """Take what comes, for so long at most or until there is a message"""
        end = time.monotonic() + timeout
        while not self.messages and (left := end - time.monotonic()) > 0:
            p = self.read(min(left, 0.05))
            now = time.monotonic()
            for w in self.waiting[:1]:
                if now - w[2] > 0.3:
                    w[2] = now
                    self.write(w[1])
            if not p:
                continue
            need(p != MARKER, "the marker in the middle of a session")
            control, seq, ack, session, data = p
            need(control == ACK, "control %02x" % control)
            numbers = [w[0] for w in self.waiting]
            need(ack in numbers or ack == ((numbers[0] if numbers else self.seq + 1) - 1) & 0xff or self.faults,
                 "acknowledges %d, which was not sent" % ack)
            if ack in numbers:
                del self.waiting[:numbers.index(ack) + 1]
            if not data:
                need(session == 0, "an acknowledgement in session %d" % session)
                continue
            need(session == self.session, "data in session %d" % session)
            if seq == self.ack + 1 & 0xff:
                self.ack = seq
                self.seen[seq] = data
                self.whole += data
            elif (self.ack - seq & 0xff) < 100:
                need(self.seen.get(seq) == data, "packet %d came again with other data" % seq)
                self.counts["repeated"] += 1
            else:
                self.counts["out_of_order"] += 1
            self.write(packet(ACK, self.seq, self.ack))
            while len(self.whole) >= 6:
                mark, size, number = struct.unpack(">HHH", self.whole[:6])
                need(mark == 0x4040 and size >= 6, "a message without 40 40")
                if len(self.whole) < size:
                    break
                self.messages.append((number, parameters(self.whole[6:size])))
                self.whole = self.whole[size:]

    def ask(self, *what, answer, timeout=10):
        self.send(message(*what))
        self.pump(timeout)
        need(self.messages, "no answer to %04x" % what[0])
        number, got = self.messages.pop(0)
        need(number == answer, "%04x is answered with %04x" % (what[0], number))
        return got


# ---- the radio's chip ----

class Chip:
    """What the radio must have: a certificate that is @trusted (one PEM file), and signatures made with its key"""

    def __init__(self, trusted):
        with open(trusted, "rb") as f:
            self.trusted = x509.load_pem_x509_certificate(f.read())
        names = [a.value for a in self.trusted.subject]
        if names != [TEST_NAME]:
            raise SystemExit("--trust takes a certificate of make-test-chip.sh only")

    def certificate(self, data):
        try:
            found = pkcs7.load_der_pkcs7_certificates(data)
        except ValueError as e:
            raise Wrong("the certificate makes no sense: %s" % e)
        need(len(found) == 1, "%d certificates" % len(found))
        need(found[0].fingerprint(hashes.SHA256()) == self.trusted.fingerprint(hashes.SHA256()), "a certificate that is not trusted")
        self.key = found[0].public_key()
        self.challenge_size = 20 if isinstance(self.key, rsa.RSAPublicKey) else 32

    def check(self, digest, signature):
        try:
            if isinstance(self.key, rsa.RSAPublicKey):
                self.key.verify(signature, digest, padding.PKCS1v15(), utils.Prehashed(hashes.SHA1()))
            else:
                need(len(signature) == 64, "a signature of %d bytes" % len(signature))
                pair = [int.from_bytes(signature[i:i + 32], "big") for i in (0, 32)]
                self.key.verify(utils.encode_dss_signature(*pair), digest, ec.ECDSA(utils.Prehashed(hashes.SHA256())))
        except InvalidSignature:
            raise Wrong("the chip's signature is wrong")

    def hash(self, data):
        return (hashlib.sha1 if self.challenge_size == 20 else hashlib.sha256)(data).digest()


# ---- pairing ----

N = int("FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F1437"
        "4FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF05"
        "98DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
        "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33"
        "A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864"
        "D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF", 16)
WIDE = 384
METHOD, NAME, SALT, KEY, PROOF, SEALED, STATE, ERROR, SIGNATURE = 0, 1, 2, 3, 4, 5, 6, 7, 10


def sha512(*parts):
    return hashlib.sha512(b"".join(parts)).digest()


def short(n):
    return n.to_bytes((n.bit_length() + 7) // 8, "big")


def wide(n):
    return n.to_bytes(WIDE, "big")


def number(data):
    return int.from_bytes(data, "big")


def hkdf(key, salt, info):
    return HKDF(hashes.SHA512(), 32, salt.encode(), info.encode()).derive(key)


def tlv(*items):
    out = b""
    for kind, data in items:
        data = bytes([data]) if isinstance(data, int) else data
        for at in range(0, max(len(data), 1), 255):
            part = data[at:at + 255]
            out += bytes([kind, len(part)]) + part
    return out


def untlv(data):
    out, last = {}, None
    while data:
        need(len(data) >= 2 and len(data) >= 2 + data[1], "a pairing message is cut off")
        kind, part = data[0], data[2:2 + data[1]]
        if last == (kind, 255):
            out[kind] += part
        else:
            need(kind not in out, "kind %d twice" % kind)
            out[kind] = part
        last = kind, len(part)
        data = data[2 + data[1]:]
    return out


def seal(key, name, data):
    return ChaCha20Poly1305(key).encrypt(bytes(4) + name, data, None)


def unseal(key, name, data):
    try:
        return ChaCha20Poly1305(key).decrypt(bytes(4) + name, data, None)
    except InvalidTag:
        raise Wrong("%s is not sealed with the right key" % name.decode())


def check_signed(key, signature, text):
    try:
        ed25519.Ed25519PublicKey.from_public_bytes(key).verify(signature, text)
    except InvalidSignature:
        raise Wrong("the radio's own signature is wrong")


class Sealed:
    """A connection cut into sealed blocks: length (2, little endian), data, 16 bytes; also plain before key()"""

    def __init__(self, sock):
        self.sock, self.buffer, self.text = sock, b"", b""
        self.out = None

    def key(self, out, into):
        need(not self.text, "the radio sent something in clear behind the last answer")
        self.out, self.into = ChaCha20Poly1305(out), ChaCha20Poly1305(into)
        self.sent = self.got = 0

    def send(self, data, block=1024):
        if not self.out:
            return self.sock.sendall(data)
        out = b""
        for at in range(0, len(data), block):
            part = data[at:at + block]
            size = struct.pack("<H", len(part))
            out += size + self.out.encrypt(struct.pack("<IQ", 0, self.sent), part, size)
            self.sent += 1
        self.sock.sendall(out)

    def more(self, timeout=10):
        self.sock.settimeout(timeout)
        got = self.sock.recv(65536)
        if not got:
            raise EOFError("the radio closed the connection")
        if not self.out:
            self.text += got
            return
        self.buffer += got
        while len(self.buffer) >= 2:
            size = struct.unpack("<H", self.buffer[:2])[0]
            need(1 <= size <= 1024, "a sealed block of %d bytes" % size)
            if len(self.buffer) < size + 18:
                break
            try:
                self.text += self.into.decrypt(struct.pack("<IQ", 0, self.got), self.buffer[2:size + 18], self.buffer[:2])
            except InvalidTag:
                raise Wrong("a block is not sealed with the right key")
            self.got += 1
            self.buffer = self.buffer[size + 18:]

    def read(self, timeout=10):
        """(first line, {header: value}, body)"""
        while b"\r\n\r\n" not in self.text:
            self.more(timeout)
        head, rest = self.text.split(b"\r\n\r\n", 1)
        first, *lines = head.decode().split("\r\n")
        headers = dict(line.split(": ", 1) for line in lines)
        size = int(headers.get("Content-Length", 0))
        while len(rest) < size:
            self.text = b""
            self.more(timeout)
            rest += self.text
        self.text = rest[size:]
        return first, headers, rest[:size]


PLIST = "application/x-apple-binary-plist"


class Local:
    """The radio's network when both are programs on one PC. iphone_usb.py has another one, behind a USB cable"""

    def connect(self, port):
        return socket.create_connection(self.where(port), 5)

    def where(self, port):
        return "127.0.0.1", port

    def udp(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(self.where(0))
        return s


class Session:
    """The phone's side of the network"""

    def __init__(self, port, chip, identity, log=print, net=None):
        self.port, self.chip, self.identity, self.log, self.net = port, chip, identity, log, net or Local()
        self.control = Sealed(self.net.connect(port))
        self.cseq = 0
        self.event = None
        self.reports = []                           # (uuid, bytes) of touch and keys
        self.commands = []
        self.asked = 0
        self.timing = self.net.udp()
        threading.Thread(target=self.clock, daemon=True).start()

    def close(self):
        for s in (self.control.sock, self.event and self.event.sock, self.timing):
            if s:
                s.close()

    def clock(self):
        """Answers the radio's questions for the time. Ours is one hour ahead"""
        while True:
            try:
                data, whom = self.timing.recvfrom(100)
            except (OSError, ValueError):
                return
            if len(data) == 32 and data[:4] == b"\x80\xd2\0\x07":
                now = int((time.time() + 2208988800 + 3600) * 2 ** 32)
                self.asked += 1
                try:
                    self.timing.sendto(b"\x80\xd3\0\x07" + bytes(4) + data[24:32] + struct.pack(">QQ", now, now), whom)
                except (OSError, ValueError):
                    return

    def request(self, method, url, body=b"", kind=PLIST, status=200):
        if isinstance(body, dict):
            body = plistlib.dumps(body, fmt=plistlib.FMT_BINARY)
        self.cseq += 1
        head = "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: stand-in\r\n" % (method, url, self.cseq)
        if body:
            head += "Content-Type: %s\r\nContent-Length: %d\r\n" % (kind, len(body))
        self.control.send(head.encode() + b"\r\n" + body)
        first, headers, body = self.control.read()
        need(first.split()[:2] == ["RTSP/1.0", str(status)], "%s %s: %s" % (method, url, first))
        need(headers.get("CSeq") == str(self.cseq), "%s %s: CSeq %s" % (method, url, headers.get("CSeq")))
        return plistlib.loads(body, fmt=plistlib.FMT_BINARY) if headers.get("Content-Type") == PLIST else body

    # -- pairing

    def pair(self, state, *items, url="/pair-setup"):
        got = untlv(self.request("POST", url, tlv((STATE, state), *items), "application/pairing+tlv8"))
        need(got.get(STATE) == bytes([state + 1]), "pairing: message %r after %d" % (got.get(STATE), state))
        need(ERROR not in got, "pairing: error %s after %d" % (got.get(ERROR, b"").hex(), state))
        return got

    def pair_setup(self, password="3939"):
        user = b"Pair-Setup"
        got = self.pair(1, (METHOD, 0))
        salt, peer = got[SALT], number(got[KEY])
        need(len(salt) == 16 and len(got[KEY]) == WIDE and 0 < peer < N, "salt or key of the radio")
        a = number(os.urandom(32))
        mine = pow(5, a, N)
        u = number(sha512(wide(mine), wide(peer)))
        k = number(sha512(wide(N), wide(5)))
        x = number(sha512(salt, sha512(user + b":" + password.encode())))
        key = sha512(short(pow(peer - k * pow(5, x, N), a + u * x, N)))
        groups = bytes(p ^ q for p, q in zip(sha512(wide(N)), sha512(b"\5")))
        proof = sha512(groups, sha512(user), salt, short(mine), short(peer), key)
        got = self.pair(3, (KEY, wide(mine)), (PROOF, proof))
        need(hmac.compare_digest(got[PROOF], sha512(wide(mine), proof, key)), "the radio does not know the number")
        box = hkdf(key, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info")
        own = self.identity["key"]
        name = self.identity["name"].encode()
        public = own.public_key().public_bytes_raw()
        text = hkdf(key, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info") + name + public
        got = self.pair(5, (SEALED, seal(box, b"PS-Msg05", tlv((NAME, name), (KEY, public), (SIGNATURE, own.sign(text))))))
        inner = untlv(unseal(box, b"PS-Msg06", got[SEALED]))
        check_signed(inner[KEY], inner[SIGNATURE],
                     hkdf(key, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info") + inner[NAME] + inner[KEY])
        self.identity["radio"] = {"name": inner[NAME], "key": inner[KEY]}

    def pair_verify(self):
        own, radio = x25519.X25519PrivateKey.generate(), self.identity["radio"]
        mine = own.public_key().public_bytes_raw()
        got = self.pair(1, (KEY, mine), url="/pair-verify")
        theirs = got[KEY]
        self.shared = own.exchange(x25519.X25519PublicKey.from_public_bytes(theirs))
        box = hkdf(self.shared, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info")
        inner = untlv(unseal(box, b"PV-Msg02", got[SEALED]))
        need(inner[NAME] == radio["name"], "another radio than the paired one")
        check_signed(radio["key"], inner[SIGNATURE], theirs + inner[NAME] + mine)
        name = self.identity["name"].encode()
        self.pair(3, (SEALED, seal(box, b"PV-Msg03", tlv((NAME, name), (SIGNATURE, self.identity["key"].sign(mine + name + theirs))))),
                  url="/pair-verify")
        self.control.key(hkdf(self.shared, "Control-Salt", "Control-Write-Encryption-Key"),
                         hkdf(self.shared, "Control-Salt", "Control-Read-Encryption-Key"))

    def auth_setup(self):
        own = x25519.X25519PrivateKey.generate()
        mine = own.public_key().public_bytes_raw()
        got = self.request("POST", "/auth-setup", b"\1" + mine, "application/octet-stream")
        theirs, size = got[:32], struct.unpack(">I", got[32:36])[0]
        self.chip.certificate(got[36:36 + size])
        n = struct.unpack(">I", got[36 + size:40 + size])[0]
        need(len(got) == 40 + size + n, "auth-setup: %d bytes" % len(got))
        shared = own.exchange(x25519.X25519PublicKey.from_public_bytes(theirs))
        cipher = Cipher(algorithms.AES(hashlib.sha1(b"AES-KEY" + shared).digest()[:16]),
                        modes.CTR(hashlib.sha1(b"AES-IV" + shared).digest()[:16])).decryptor()
        self.chip.check(self.chip.hash(theirs + mine), cipher.update(got[40 + size:]))

    # -- the session

    def setup(self):
        got = self.request("SETUP", "/setup", {
            "deviceID": "02:00:00:00:00:01", "name": "stand-in", "model": "none", "osName": "none", "osVersion": "0",
            "sourceVersion": "0", "sessionUUID": str(uuid.uuid4()).upper(), "timingPort": self.timing.getsockname()[1]})
        self.event = Sealed(self.net.connect(got["eventPort"]))
        self.event.key(hkdf(self.shared, "Events-Salt", "Events-Read-Encryption-Key"),
                       hkdf(self.shared, "Events-Salt", "Events-Write-Encryption-Key"))
        return got

    def stream_key(self, stream, direction="Output"):
        return hkdf(self.shared, "DataStream-Salt%d" % stream, "DataStream-%s-Encryption-Key" % direction)

    def stream(self, kind, status=200, n=None, **more):
        """Opens a stream; its answer with "id" added"""
        n = random.getrandbits(64) if n is None else n
        got = self.request("SETUP", "/setup", {"streams": [dict(type=kind, streamConnectionID=n, **more)]}, status=status)
        if status != 200:
            return None
        need(len(got["streams"]) == 1 and got["streams"][0]["type"] == kind, "SETUP is answered with %r" % got)
        return dict(got["streams"][0], id=n)

    def modes(self, screen=1, sound=1):
        """Who has them: 1 the phone, 2 the radio"""
        self.request("POST", "/command", {"type": "modesChanged", "params": self.modes_now(screen, sound)})

    @staticmethod
    def modes_now(screen, sound):
        return {"appStates": [], "resources": [{"resourceID": 1, "entity": screen, "permanentEntity": screen},
                                               {"resourceID": 2, "entity": sound, "permanentEntity": sound}]}

    def next_command(self, timeout=5, answer=None):
        """The radio's next command, answered"""
        first, headers, body = self.event.read(timeout)
        need(first == "POST /command RTSP/1.0", "the radio asks: " + first)
        need(headers["Content-Type"] == PLIST and int(headers["CSeq"]) == len(self.commands) + 1, "headers %r" % headers)
        p = plistlib.loads(body, fmt=plistlib.FMT_BINARY)
        self.commands.append(p)
        if p["type"] == "hidSendReport":
            self.reports.append((p["uuid"], p["hidReport"]))
        out = plistlib.dumps(answer, fmt=plistlib.FMT_BINARY) if answer else b""
        head = "RTSP/1.0 200 OK\r\nCSeq: %s\r\n" % headers["CSeq"]
        head += "Content-Type: %s\r\nContent-Length: %d\r\n" % (PLIST, len(out)) if out else ""
        self.event.send(head.encode() + b"\r\n" + out)
        return p


class Picture:
    """The stream of pictures"""

    def __init__(self, session, port, stream):
        self.sock = session.net.connect(port)
        self.key, self.count = ChaCha20Poly1305(session.stream_key(stream)), 0

    def head(self, kind, size, w=0, h=0):
        return struct.pack("<IHHQff", size, kind, 0x1e if kind == 2 else 6, int(time.time() * 2 ** 32), w, h).ljust(128, b"\0")

    def settings(self, sps, pps, w, h):
        avcc = b"\1" + sps[1:4] + b"\xff\xe1" + struct.pack(">H", len(sps)) + sps + b"\1" + struct.pack(">H", len(pps)) + pps
        self.sock.sendall(self.head(1, len(avcc), w, h) + avcc)

    def picture(self, *units):
        data = b"".join(struct.pack(">I", len(u)) + u for u in units)
        head = self.head(0, len(data) + 16)
        self.sock.sendall(head + self.key.encrypt(struct.pack("<IQ", 0, self.count), data, head))
        self.count += 1

    def alive(self):
        self.sock.sendall(self.head(2, 0))


class Sound:
    """The stream of sound, and the microphone's way back"""

    def __init__(self, session, port, stream, sock=None):
        self.sock, self.to = sock or session.net.udp(), session.net.where(port)
        self.key, self.mic = (ChaCha20Poly1305(session.stream_key(stream, d)) for d in ("Output", "Input"))
        self.seq, self.time, self.count = 65530, 0, 0

    def packet(self, samples, voices):
        """@samples: low byte first, as in a file"""
        data = b"".join(samples[i + 1:i + 2] + samples[i:i + 1] for i in range(0, len(samples), 2))
        head = struct.pack(">BBHII", 0x80, 100, self.seq & 0xffff, self.time & 0xffffffff, 0)
        nonce = struct.pack("<Q", self.count)
        self.seq, self.time, self.count = self.seq + 1, self.time + len(samples) // 2 // voices, self.count + 1
        return head + self.key.encrypt(bytes(4) + nonce, data, head[4:12]) + nonce

    def send(self, packet):
        self.sock.sendto(packet, self.to)

    def hear(self, timeout=5):
        """One packet from the microphone: (number, samples)"""
        self.sock.settimeout(timeout)
        p = self.sock.recv(4096)
        need(p[:2] == b"\x80\x64", "a packet of the microphone: %s" % p[:2].hex())
        data = self.mic.decrypt(bytes(4) + p[-8:], p[12:-8], p[4:12])
        self.nonce = p[-8:]
        return struct.unpack(">H", p[2:4])[0], struct.unpack(">%dh" % (len(data) // 2), data)


# ---- whole sessions ----

def authenticate(link, chip, log=print, spoil=False):
    """From the marker to "the radio is genuine"; its identification. @spoil: say that it is not"""
    link.open()
    told = link.ask(0x1d00, answer=0x1d01)
    got = dict(told)
    need(len(got) == len(told), "the identification has a parameter twice")
    for n in range(6):
        need(got.get(n, b"")[-1:] == b"\0", "the identification lacks the text %d" % n)
    need(6 in got and 7 in got and len(got[6]) % 2 == len(got[7]) % 2 == 0, "the lists of messages")
    log("radio: %s" % ", ".join(got[n][:-1].decode() for n in range(6)))
    link.send(message(0x1d02))
    chip.certificate(dict(link.ask(0xaa00, answer=0xaa01))[0])
    challenge = os.urandom(chip.challenge_size)
    signature = dict(link.ask(0xaa02, (0, challenge), answer=0xaa03))[0]
    chip.check(challenge, signature)
    link.send(message(0xaa04 if spoil else 0xaa05))
    log("the chip's answer is right")
    return got


def units(h264):
    """The parts of an H.264 stream with start codes"""
    out = h264.replace(b"\0\0\0\1", b"\0\0\1").split(b"\0\0\1")
    return [u.rstrip(b"\0") for u in out if u]


def new_identity():
    return {"name": str(uuid.uuid4()).upper(), "key": ed25519.Ed25519PrivateKey.generate()}


def load_identity(path):
    if not path or not os.path.exists(path):
        return new_identity()
    with open(path) as f:
        d = json.load(f)
    out = {"name": d["name"], "key": ed25519.Ed25519PrivateKey.from_private_bytes(bytes.fromhex(d["key"]))}
    if "radio" in d:
        out["radio"] = {k: bytes.fromhex(v) for k, v in d["radio"].items()}
    return out


def save_identity(path, identity):
    raw = identity["key"].private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw, serialization.NoEncryption())
    d = {"name": identity["name"], "key": raw.hex()}
    if "radio" in identity:
        d["radio"] = {k: v.hex() for k, v in identity["radio"].items()}
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
        json.dump(d, f)


def wait_port(path, timeout=10):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if os.path.exists(path):
            with open(path) as f:
                return int(f.read())
        time.sleep(0.02)
    raise Wrong("the radio does not appear in the network")


def options(about):
    a = argparse.ArgumentParser(description=about, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("socket")
    a.add_argument("--trust", required=True)
    a.add_argument("--state")
    a.add_argument("--video")
    a.add_argument("--sound")
    return a


def main():
    a = options(__doc__)
    a.add_argument("--port-file", help="where the receiver writes its port; without it only iAP2 is done")
    a = a.parse_args()
    sock = socket.socket(socket.AF_UNIX)
    sock.connect(a.socket)
    chip, link = Chip(a.trust), Link(sock)
    authenticate(link, chip)
    if not a.port_file:
        link.pump(1)
        return
    play(a, chip, wait_port(a.port_file))


def play(a, chip, port, net=None):
    """A session with the files of the options @a, until the radio ends it"""
    identity = load_identity(a.state)
    s = Session(port, chip, identity, net=net)
    if "radio" not in identity:
        s.pair_setup()
        if a.state:
            save_identity(a.state, identity)
    s.pair_verify()
    s.auth_setup()
    info = s.request("GET", "/info")
    screen = info["displays"][0]
    print("screen of %dx%d" % (screen["widthPixels"], screen["heightPixels"]))
    s.setup()
    s.request("RECORD", "/setup")
    s.modes()
    if a.sound:
        got = s.stream(100, audioType="media", audioFormat=1 << 15)
        sound = Sound(s, got["dataPort"], got["id"])
        with open(a.sound, "rb") as f:
            samples = f.read()
        def play():
            began = time.monotonic()
            for i in range(0, len(samples) // 1408 * 1408, 1408):
                time.sleep(max(0, began + i / 192000 - time.monotonic()))
                sound.send(sound.packet(samples[i:i + 1408], 2))
        threading.Thread(target=play, daemon=True).start()
    if a.video:
        got = s.stream(110)
        stream = Picture(s, got["dataPort"], got["id"])
        with open(a.video, "rb") as f:
            parts = units(f.read())
        sps, pps = (next(u for u in parts if u[0] & 31 == n) for n in (7, 8))
        stream.settings(sps, pps, screen["widthPixels"], screen["heightPixels"])
        for u in parts:                             # one part a picture: x264 with slices=1
            if u[0] & 31 in (1, 5):
                stream.picture(u)
                time.sleep(1 / 30)
    while True:
        s.request("POST", "/feedback")
        try:
            print("command: %r" % s.next_command(2))
        except socket.timeout:
            pass


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, EOFError) as e:
        sys.exit(str(e))
