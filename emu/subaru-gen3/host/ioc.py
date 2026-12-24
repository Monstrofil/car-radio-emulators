#!/usr/bin/env python3
"""The RH850 ("IOC") behind the SPI link of the running VM.

ioc.py SOCKET LOG STATE [MARKET]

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

Channel 2, request 10 n: what the unit's non-volatile memory holds about it, read
from platformSupportSvc. It reads one field after the other and waits for each.
Reply: 10 n, length, data. No unit was read out, so all fields but one are not
programmed (ff); the service then takes the firmware's own productID.json. The
one is the vehicle type, a guess: the one that the factory bench has written.

Channel 2, state of the car, read from OnOff. It reports its own state with
02 a b c. The RH850 sends 02, wake-up reason (0 unknown, 1 CAN, 2 ignition, 3
cellular, 4 reset after an update), battery (0 normal, 1 just connected),
ignition (0 lock, 1 off, 2 accessory, 3 on, 4 start, 5 remote), shutdown,
immediate shutdown, voltage out of range. The car here: the ignition was turned
on and nothing is wrong. When the RH850 sends this is a guess: after the first
report. Its message 03 n (welcome picture on or off) is not sent.

Channel 6, frames of the car's CAN bus, read from canservice_bc7: number of the
frame (2 bytes, high byte first) and its data. The first message must be 3fff and
the car's variant (1 HR3, 2 BC7); it selects the table of signals. For BC7 the
instrument cluster's frame 282 holds the market (MARKETS) in byte 6, bits 7-4,
from which the firmware takes the radio's region, and in bits 3-1 the series of
the car; until both are valid the audio services do not start. MARKET is the
number of the market this program sends; 2, the United States, if it is left out.
Market 0 names no market: the unit then takes the region stored on its own disk,
and without one its radio does not start (both seen here). A valid market from the
cluster wins over the stored region, which stays as it is. The series is the one that
fits the vehicle type BC7. The other signals of that frame are 0 here: no frame of a
car was recorded. The variant is sent after the unit's first message on that
channel, the frame after each later one (its clock, every second); how often a
car repeats it is not known.

Channel 10, the front panel, read from hmiHardControlAdaptor: 0 and six bytes with
one bit per button (PANEL). Which bit is home, up, down, apps, radio, media and map
was found by pressing them; power, knob and eject are read from the code. Byte 3 is the volume knob and byte 4 the
tuning knob: steps in bits 5-0, direction 1 or 2 in bits 7-6. The datagram socket
SOCKET.panel takes "BUTTON 1" for pressed, "BUTTON 0" for released and "volume
STEPS", "tune STEPS", negative for direction 2. Direction 1 of the tuning knob goes
up, one step for a message whatever its count; for the volume it is a guess.

Guesses: the block size (the longest message the link carries), the boot loader
version of a unit from the factory (the one in this package), and that the IOC
runs a downloaded application at once. The Bluetooth address is invented (one of
those that no maker owns); by its code the unit starts neither Bluetooth nor the
services for telephones without a valid one.

STATE is a JSON file: mode and versions, kept between runs. Received files are
stored next to it.
"""
import json
import os
import select
import socket
import sys
import time


BOOT_LOADER, APPLICATION = 1, 2
IDENTITY, KWP, CAN, KEYS = 2, 4, 6, 10     # channels
VARIANT_BC7 = bytes([0x3f, 0xff, 2])
SERIES_B = 4            # Legacy, Outback
MARKETS = {     # from vehicleConfiguration.lua
    0: "not valid", 1: "Japan", 2: "United States", 3: "Canada", 4: "Europe",
    5: "Latin America", 6: "Middle East", 7: "England", 8: "Thailand, Singapore",
    9: "Australia", 10: "China", 11: "South Korea", 12: "South Africa",
    13: "Indonesia", 14: "Egypt", 15: "Hong Kong",
}
PANEL = {       # button: byte, bit
    "power": (5, 0x80), "knob": (5, 0x40), "home": (5, 0x20), "up": (5, 0x10),
    "down": (5, 0x08), "apps": (5, 0x04), "radio": (5, 0x02), "media": (5, 0x01),
    "map": (6, 0x80), "eject": (6, 0x40),
}
KNOBS = {"volume": 3, "tune": 4}
CAR = bytes([0x02, 2, 0, 3, 0, 0, 0])
# number of a field: name, length. Lengths that the service does not tell are 1.
FIELDS = {
    0x00: ("customer, program, variant", 24),
    0x01: ("market, model year, revision", 24),
    0x02: ("hardware type", 4), 0x03: ("screen size", 2),
    0x05: ("part number", 1), 0x06: ("Starlink id", 1),
    0x07: ("Starlink password", 1), 0x08: ("vehicle type", 1),
    0x09: ("type number", 1), 0x0a: ("speaker type", 1),
    0x0b: ("screen width", 2), 0x0c: ("screen height", 2),
    0x0d: ("locale, display", 1), 0x0e: ("locale, speech", 1),
    0x0f: ("unit of distance", 1), 0x10: ("unit of speed", 1),
    0x11: ("unit of pressure", 1), 0x12: ("unit of temperature", 1),
    0x13: ("video lockout", 1), 0x14: ("Bluetooth frequency offset", 2),
    0x15: ("SAP product type", 1), 0x16: ("SAP product revision", 1),
    0x17: ("SAP number", 1), 0x18: ("SAP revision", 1),
    0x19: ("SAP date", 1), 0x1a: ("SAP plant", 1),
    0x1b: ("SAP serial number", 1), 0x1d: ("Bluetooth address", 6),
}
BLOCK = 254             # longest message without the channel byte
FACTORY = {"mode": APPLICATION, "bolo": "00113415",
           "fields": {"8": "BC7", "29": "\2\0\0\0\0\1"}}


class Ioc:
    def __init__(self, link, log, state_file, market):
        self.link, self.log, self.start = link, log, time.monotonic()
        self.state_file, self.state = state_file, dict(FACTORY)
        self.size, self.data = 0, b""
        self.told = False       # the state of the car
        self.market, self.on_bus = market, False
        self.panel = bytearray(7)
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
        elif channel == IDENTITY and len(data) == 2 and data[0] == 0x10:
            self.identity(data[1])
        elif channel == IDENTITY and len(data) == 4 and data[0] == 0x02:
            if self.state["mode"] == APPLICATION and not self.told:
                self.told = True
                self.send(IDENTITY, CAR)
        elif channel == CAN and not self.on_bus:
            self.on_bus = True
            self.note("market: %s" % MARKETS[self.market])
            self.send(CAN, VARIANT_BC7)
        elif channel == CAN:
            car = self.market << 4 | SERIES_B << 1
            self.send(CAN, bytes([0x02, 0x82, 0, 0, 0, 0, 0, 0, car, 0]))

    def press(self, text):
        name, _, value = text.partition(" ")
        try:
            value = int(value)
        except ValueError:
            return self.note("panel: not understood: %r" % text)
        message = self.panel
        if name in PANEL:
            at, bit = PANEL[name]
            message[at] = message[at] | bit if value else message[at] & ~bit
        elif name in KNOBS and 0 < abs(value) < 64:
            message = bytearray(self.panel)
            message[KNOBS[name]] = (2 if value < 0 else 1) << 6 | abs(value)
        else:
            return self.note("panel: not understood: %r" % text)
        self.note("panel: " + text)
        self.send(KEYS, bytes(message))

    def identity(self, number):
        if number not in FIELDS:
            return
        name, length = FIELDS[number]
        value = self.state["fields"].get(str(number), FACTORY["fields"].get(str(number)))
        value = value.encode("latin1") if value else b"\xff" * length
        self.note("%s: %s" % (name, value))
        self.send(IDENTITY, bytes([0x10, number, len(value)]) + value)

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
    if len(sys.argv) not in (4, 5):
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
    panel = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    if os.path.exists(sys.argv[1] + ".panel"):
        os.unlink(sys.argv[1] + ".panel")
    panel.bind(sys.argv[1] + ".panel")
    with open(sys.argv[2], "w") as log:
        ioc = Ioc(link, log, sys.argv[3], int((sys.argv + ["2"])[4]))
        try:
            while True:
                if panel in select.select([link, panel], [], [])[0]:
                    ioc.press(panel.recv(64).decode("latin1").strip())
                    continue
                message = exact(link, exact(link, 1)[0])
                ioc.receive(message[0], message[1:])
        except (EOFError, ConnectionError):
            ioc.note("VM closed the link")


if __name__ == "__main__":
    main()
