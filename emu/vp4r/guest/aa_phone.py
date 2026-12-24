#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for the Android Auto app: what a radio says to a telephone, and
how far it goes with one that Google did not sign for.

It sits at the other end of the accessory telephone's two pipes
(machine/usb_accessory_phone.c) and plays the telephone's side of the start:

  radio      01 version request, its version
  telephone  02 version response: the same version, status 0
  both       03 TLS 1.2 handshake. The radio is the TLS client
  radio      04 the result: did it accept the telephone's certificate?

The certificate is made new for each run and signed by itself. A real telephone
has one that leads to a root of Google, which the radio's receiver library
knows. There is none in here, and no way around that check: after a refusal the
stand-in has nothing more to say.

Frames: channel, flags (1 first, 2 last, 4 control, 8 encrypted), length (big
endian), and with "first" without "last" the length of the whole message; then a
message number of two bytes and its data. Seen on the pipe of the VP4R's
mm_gal_service, whose own log names the steps.

Usage: aa_phone.py SOCKET [--log FILE] [--once]
"""
import argparse
import datetime
import os
import re
import socket
import ssl
import struct
import sys
import tempfile
import time

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID

FIRST, LAST, CONTROL, ENCRYPTED = 1, 2, 4, 8
VERSION_REQUEST, VERSION_RESPONSE, HANDSHAKE, AUTH_COMPLETE = 1, 2, 3, 4
MESSAGE_MAX = 1 << 20
AGAIN_AFTER = 5             # seconds until the cable is plugged in again


class Log:
    def __init__(self, path):
        self.file = open(path, "w", buffering=1) if path else sys.stdout
        self.start = time.monotonic()
        self.room = 1 << 20

    def __call__(self, text):
        line = "%8.3f %s\n" % (time.monotonic() - self.start, text)
        self.room -= len(line)
        if self.room > 0:
            self.file.write(line)
            self.file.flush()


def self_made_context(ask_for_certificate):
    """TLS as the telephone's side does it: it is the server."""
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "Stand-in phone")])
    now = datetime.datetime.now(datetime.timezone.utc)
    certificate = (
        x509.CertificateBuilder().subject_name(name).issuer_name(name)
        .public_key(key.public_key()).serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=3650))
        .not_valid_after(now + datetime.timedelta(days=3650))
        .sign(key, hashes.SHA256()))
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
    if ask_for_certificate:
        context.verify_mode = ssl.CERT_OPTIONAL
    with tempfile.TemporaryDirectory() as directory:    # ssl reads files only
        path = directory + "/pem"
        with open(os.open(path, os.O_WRONLY | os.O_CREAT, 0o600), "wb") as f:
            f.write(key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.TraditionalOpenSSL,
                serialization.NoEncryption()))
            f.write(certificate.public_bytes(serialization.Encoding.PEM))
        context.load_cert_chain(path)
    return context


def handshake_messages(records):
    """(type, body) of the readable part of a TLS flight"""
    data = b""
    while len(records) >= 5 and records[0] == 22:
        size = struct.unpack(">H", records[3:5])[0]
        data += records[5:5 + size]
        records = records[5 + size:]
    while len(data) >= 4:
        size = int.from_bytes(data[1:4], "big")
        yield data[0], data[4:4 + size]
        data = data[4 + size:]


def certificate_dates(body):
    """Of the first certificate in a TLS certificate message. Only the two times
    are looked for: nothing else of it is anybody's business, and a strict
    reader refuses the one of the VP4R."""
    # UTCTime with two digits of the year, GeneralizedTime with four
    found = re.findall(rb"(?:\x17.(\d\d)|\x18.(\d{4}))(\d\d)(\d\d)\d{4,6}[Z+-]",
                       body, re.DOTALL)
    if len(found) < 2:
        return "without dates"
    return "valid from %s to %s" % tuple(
        "-".join(part.decode() for part in (long or b"20" + short, month, day))
        for short, long, month, day in found[:2])


class Session:
    def __init__(self, link, log, ask_for_certificate=False):
        self.link, self.log = link, log
        self.buffer = b""
        self.parts = {}
        self.incoming, self.outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.tls = self_made_context(ask_for_certificate).wrap_bio(
            self.incoming, self.outgoing, server_side=True)
        self.secured = False

    def take(self, count):
        while len(self.buffer) < count:
            data = self.link.recv(65536)
            if not data:
                raise EOFError
            self.buffer += data
        taken, self.buffer = self.buffer[:count], self.buffer[count:]
        return taken

    def message(self):
        """The next whole message: channel, flags, data"""
        while True:
            channel, flags, size = struct.unpack(">BBH", self.take(4))
            if flags & (FIRST | LAST) == FIRST:
                self.take(4)
            data = self.take(size)
            if flags & FIRST:
                self.parts[channel] = b""
            whole = self.parts.pop(channel, b"") + data
            if len(whole) > MESSAGE_MAX:
                raise ValueError("a message without an end")
            if flags & LAST:
                return channel, flags, whole
            self.parts[channel] = whole

    def send(self, number, data):
        data = struct.pack(">H", number) + data
        assert len(data) < 1 << 14
        self.link.sendall(struct.pack(">BBH", 0, FIRST | LAST, len(data)) + data)

    def shake(self, data):
        self.incoming.write(data)
        for kind, body in handshake_messages(data):
            if kind == 1:
                self.log("the radio begins a TLS handshake")
            elif kind == 11:
                self.log("the radio's certificate: " + certificate_dates(body))
        try:
            self.tls.do_handshake()
        except ssl.SSLWantReadError:
            pass
        except ssl.SSLError as error:
            self.log("TLS handshake failed: %s" % error.reason)
        else:
            if not self.secured:
                self.secured = True
                self.log("TLS handshake done: %s, %s" % (self.tls.version(),
                                                         self.tls.cipher()[0]))
        answer = self.outgoing.read()
        if answer:
            self.send(HANDSHAKE, answer)

    def run(self):
        while True:
            channel, flags, data = self.message()
            if flags & ENCRYPTED or channel or len(data) < 2:
                self.log("channel %d, flags %x: %d bytes" % (channel, flags,
                                                             len(data)))
                continue
            number, data = struct.unpack(">H", data[:2])[0], data[2:]
            if number == VERSION_REQUEST and len(data) >= 4:
                self.log("the radio asks for version %d.%d"
                         % struct.unpack(">2H", data[:4]))
                self.send(VERSION_RESPONSE, data[:4] + b"\0\0")
            elif number == HANDSHAKE:
                self.shake(data)
            elif number == AUTH_COMPLETE:
                # a protobuf with one number, "status": 08 and a varint
                status = 0
                for i, byte in enumerate(data[1:11]):
                    status |= (byte & 0x7f) << (7 * i)
                if status >> 63:
                    status -= 1 << 64
                self.log("the radio's answer to the certificate: status %d%s"
                         % (status, "" if status else ", accepted"))
            else:
                self.log("message %d, %d bytes: nothing is known to say"
                         % (number, len(data)))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("socket")
    parser.add_argument("--log")
    parser.add_argument("--once", action="store_true",
                        help="end after the first session")
    parser.add_argument("--ask-certificate", action="store_true",
                        help="ask for the radio's certificate, note its dates "
                             "and end the handshake: it cannot be checked here")
    args = parser.parse_args()
    log = Log(args.log)
    while True:
        with socket.socket(socket.AF_UNIX) as link:
            try:
                link.connect(args.socket)
            except OSError:                 # QEMU is not there yet
                time.sleep(0.5)
                continue
            log("the telephone is plugged in")
            try:
                Session(link, log, args.ask_certificate).run()
            except (EOFError, OSError):
                log("the link has ended")
            except ValueError as error:
                log("the link makes no sense: %s" % error)
        if args.once:
            return
        time.sleep(AGAIN_AFTER)


if __name__ == "__main__":
    main()
