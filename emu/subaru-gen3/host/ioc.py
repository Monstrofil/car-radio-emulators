#!/usr/bin/env python3
"""The RH850 ("IOC") behind the SPI link of the running VM.

ioc.py SOCKET LOG STATE

Every message is one channel byte and data. What this program knows to answer
is answered; everything else is logged and left without an answer.

Channel 4 carries KWP2000 requests. Read from the installer (installUpdate) and
from changeIOC, which are the clients:
  21 fe          mode: 61 fe and 1 boot loader, 2 application, 3 updater
  21 fd          go to the boot loader; the clients expect no answer
  21 f0          boot loader version: 61 f0 and the four bytes that a boot
                 loader file has 24 bytes before its end
  34 size        start of a download, 4 bytes size: 74 and a block size
  36 n data      one block of the file: 76
  11 01          reset of the unit
Guesses: the block size (the longest message the link carries), the boot loader
version of a unit from the factory (the one in this package), and that the IOC
runs a downloaded application at once.

STATE is a JSON file: mode and versions, kept between runs. Received files are
stored next to it.
"""
import json
import os
import socket
import sys
import time


BOOT_LOADER, APPLICATION = 1, 2
KWP = 4                 # channel
BLOCK = 254             # longest message without the channel byte
FACTORY = {"mode": APPLICATION, "bolo": "00113415"}


class Ioc:
    def __init__(self, link, log, state_file):
        self.link, self.log, self.start = link, log, time.monotonic()
        self.state_file, self.state = state_file, dict(FACTORY)
        self.size, self.data = 0, b""
        if os.path.exists(state_file):
            with open(state_file) as f:
                self.state.update(json.load(f))

    def update(self, **changes):
        self.state.update(changes)
        self.note("state: %s" % self.state)
        with open(self.state_file, "w") as f:
            json.dump(self.state, f)

    def note(self, text):
        self.log.write("%8.3f %s\n" % (time.monotonic() - self.start, text))
        self.log.flush()

    def send(self, channel, data):
        self.note("ioc -> j6  ch%-2d %s" % (channel, data.hex(" ")))
        self.link.sendall(bytes([len(data) + 1, channel]) + data)

    def receive(self, channel, data):
        text = data[:32].hex(" ") + (" ..." if len(data) > 32 else "")
        self.note("j6 -> ioc  ch%-2d %s" % (channel, text))
        if channel == KWP and data:
            self.kwp(data)

    def kwp(self, data):
        mode = self.state["mode"]
        if data == b"\x21\xfe":
            self.send(KWP, bytes([0x61, 0xfe, mode]))
        elif data == b"\x21\xfd":
            self.update(mode=BOOT_LOADER)
        elif data == b"\x21\xf0" and mode == BOOT_LOADER:
            self.send(KWP, b"\x61\xf0" + bytes.fromhex(self.state["bolo"]))
        elif data[0] == 0x34 and len(data) == 5 and mode != APPLICATION:
            self.size, self.data = int.from_bytes(data[1:], "big"), b""
            self.send(KWP, b"\x74" + BLOCK.to_bytes(2, "big"))
        elif data[0] == 0x36 and self.size:
            self.data += data[2:]
            self.send(KWP, b"\x76")
            if len(self.data) >= self.size:
                self.downloaded()

    def downloaded(self):
        """The last bytes of a file say what it is: date and "bolo"/"appl"."""
        name, kind = self.data[-16:].decode("latin1"), self.data[-4:]
        self.size = 0
        self.note("downloaded %d bytes: %r" % (len(self.data), name))
        with open(self.state_file + "." + kind.hex(), "wb") as f:
            f.write(self.data)
        if kind == b"bolo":
            self.update(mode=BOOT_LOADER, bolo=self.data[-24:-20].hex())
        elif kind == b"appl":
            self.update(mode=APPLICATION, appl=name)


def exact(link, length):
    data = b""
    while len(data) < length:
        part = link.recv(length - len(data))
        if not part:
            raise EOFError
        data += part
    return data


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    link = socket.socket(socket.AF_UNIX)
    for _ in range(300):
        try:
            link.connect(sys.argv[1])
            break
        except OSError:
            time.sleep(0.1)
    else:
        sys.exit("no VM at " + sys.argv[1])
    with open(sys.argv[2], "w") as log:
        ioc = Ioc(link, log, sys.argv[3])
        try:
            while True:
                message = exact(link, exact(link, 1)[0])
                ioc.receive(message[0], message[1:])
        except (EOFError, ConnectionError):
            ioc.note("VM closed the link")


if __name__ == "__main__":
    main()
