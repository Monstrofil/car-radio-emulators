#!/usr/bin/env python3
"""Stand-in for one of the unit's three tuners (Silicon Labs Si479xx, SPI).

usage: tuner.py [--air FILE] SOCKET LOG [running]

SOCKET is the VM's chardev "tuner0" (main), "tuner1" (phase diversity) or
"tuner2" (background); see emu/vp4r/machine/si479xx.c for the framing.

"running": take over from another tuner.py while the chip's firmware runs.

There is no radio behind it: the stations come from the file given with --air (see
air.py); without one, no frequency has a signal. Every frequency is tuned at once.
It takes the firmware's boot files without looking into them, answers what is
known, and logs every command. A command that is not known fails (error bit of
the status).

Read from dev-silabs_B0: the framing of commands and replies; status byte 0:
80 ready for a command, 40 and 20 errors, 01 mode set or tuned; byte 2: bits 5-0
ready bits of parts of the chip, for which the driver waits after some commands;
byte 3: bits 7-6 power-up state;
commands 01 power up, 06 start of loading, 04 firmware, 07 start, 08 part, 12
firmware version, and the values that it accepts as part and version; 20 + n
set up of audio port n (8 bytes); 2f its control: port in bits 7-4, then 0 query,
3 stop, 4 start. It returns the 8 bytes, with the state in bits 2-0 of byte 6: 0
stopped, 2 running.

Read from audioDriver_A2, which routes the unit's sound through the main chip:
80 + n is a message to audio core n: 80 + n, count of packets, length (16 bits);
packet: number, 0, length (16 bits), data. 88 + n reads the reply, made the same
way; the second byte of a packet is then a status, negative for an error. The
names in AUDIO are the ones in that program. 13 sets a property; 1b, 90, 92 and 93
set up the converters and return only the status.

Read from platformTunerApp, the radio: 15 sets the mode (1 FM, 0 AM), 16 returns
it; 13 and 14 set and read a property (number and value 16 bits); 30 tunes FM (the
second half is the frequency in 10 kHz), 40 AM (kHz), 70 weather band; 32, 42 signal
of FM and AM (40 and 32 bytes; bit 0 of the argument clears status bit 01); 33 an RDS
group (16 bytes); 34 count of the RDS blocks (8 bytes); 37, 47 the state of the
controls of FM and AM (20 and 16 bytes); 17 the gain control (12 bytes). CONFIGURE
lists commands that return only the status and whose effect is not known in detail.

The names of the bytes in 32, 42 and 37 are those of the program's own trace
("SiUpdSens"), their places follow from its code. Given here, signed bytes:
2-3 frequency; 4 offset of the carrier (FM 1 kHz, AM 25 Hz); 5 rssi; 6 snr; 8 and 9
lassi, hassi, the neighbours below and above; FM 14 mult, multipath; AM 20 iqsnr. The
program judges FM multipath as 2.5 times the byte, up to 255, hence per cent. It
rates iqsnr like snr, 0 as useless, and an AM search does not stop then.
37 byte 16 (user1) is the level with which the program decides whether a search
stops: at least 10 and an offset of at most 20 kHz on FM, on AM rssi of 14 and 2 kHz
(StopLvl and StopFqo of its settings). It sets this control to follow metric 21 from
-30 to 110 one to one.
33: byte 1 bit 3 PI valid; 4-5 PI; 6 groups waiting, this one included; 7 errors, 2
bits a block; 8-15 blocks A to D. The order is that of FM_RDS_STATUS in the public
Si468x guide. 34: blocks expected, received and not correctable, 16 bits each.
All other bytes are 0, which means not modelled: among them the flags in byte 1 of
32 and 42, pilot, deviation, ultrasonic noise, and stereo blend.
What only sets something is taken without effect. What asks for something gets an
error.

Guesses: that metric 21 is the level; that iqsnr is the same as snr for a station that
nothing disturbs; that a neighbour is given relative to the tuned
station; RDS is received from a signal to noise ratio of 10 dB on, without errors;
bit 0 of 34's argument clears the count; the meaning of the power-up states (as in Silicon Labs' public Si468x
guide: 0 before power up, 2 boot loader, 3 firmware runs), no memory errors
found at power up; the part number, 42 (the application accepts 3d to 43 and 45).
"""
import argparse
import socket
import sys
import time

from air import Air

READY, FAILED, DONE, PARTS_READY = 0x80, 0x40, 0x01, 0x3f
OFF, BOOT_LOADER, RUNNING = 0, 2, 3
AUDIO = {
    0x00: "NOP", 0x01: "XBAR_CONNECT_NODE", 0x02: "XBAR_DISCONNECT_NODE",
    0x03: "XBAR_QUERY", 0x04: "NODE_QUERY", 0x06: "PORT_MUTE", 0x07: "PORT_QUERY",
    0x09: "TONE_REQUEST", 0x10: "XBAR_CONNECT_PORT", 0x11: "XBAR_DISCONNECT_PORT",
    0x12: "CLOCK_DOMAIN_SYNC", 0x13: "CLOCK_DOMAIN_QUERY", 0x14: "ERROR_LOG_READ",
    0x15: "ERROR_LOG_OPTIONS", 0x19: "CPU_OCCUPANCY_QUERY",
    0x1b: "SET_CONNECTION_GAIN", 0x1c: "QUERY_CONNECTION_GAINSTATE",
    0x1e: "TONE_ABORT", 0x40: "NOP", 0x41: "PROC_ENABLE", 0x42: "PROC_SUSPEND",
    0x43: "PROC_RESUME", 0x44: "READ_METER", 0x45: "MODIFY_CONTROL",
    0x46: "QUERY_CONTROL", 0x47: "MODULE_PARAMETER_WRITE", 0x48: "MODULE_PARAMETER_READ",
}
CONFIGURE = (0x1a, 0x1b, 0x35, 0x38, 0x45, 0x48, 0x50, 0x68, 0x78, 0x90, 0x92, 0x93,
             0x96, 0xa0, 0xa2)
RDS_GROUPS = 1187.5 / 104       # a second
RDS_WAITING = 15                # at most; the depth is not known
AUDIO_QUERIES = 0x03, 0x04, 0x07, 0x13, 0x14, 0x19, 0x1c, 0x44, 0x46, 0x48


class Tuner:
    def __init__(self, link, log, power=OFF, air=None):
        self.link, self.log, self.start = link, log, time.monotonic()
        self.power, self.loaded = power, 0
        self.ports, self.audio = {}, {}
        self.mode, self.done, self.properties = 0, 0, {}
        self.air = Air(air, self.note)
        self.tune(False, 0)

    def note(self, text):
        self.log.write("%8.3f %s\n" % (time.monotonic() - self.start, text))
        self.log.flush()

    def reply(self, data=b"", error=0):
        parts = PARTS_READY if self.power == RUNNING else 0
        status = bytes([READY | error | self.done, 0, parts, self.power << 6])
        self.link.sendall((len(status) + len(data)).to_bytes(2, "little") + status + data)

    def packets(self, message):
        """The reply to a message to an audio core."""
        reply, at = b"", 4
        while at + 4 <= len(message):
            number, length = message[at], int.from_bytes(message[at + 2:at + 4], "little")
            self.note("   %s" % AUDIO.get(number, "name not known"))
            taken = number in AUDIO and number not in AUDIO_QUERIES
            reply += bytes([number, 0 if taken else 0xff, 0, 0])
            at += 4 + length
        return bytes([0, message[1]]) + len(reply).to_bytes(2, "little") + reply

    def tune(self, am, khz):
        self.am, self.khz = am, khz
        self.group, self.counted, self.tuned = 0, 0, time.monotonic()

    def signal(self, length):
        """Commands 32 and 42."""
        data = bytearray(length)

        def put(at, value):
            data[at] = max(-128, min(127, round(value))) & 0xff

        station, level = self.air.heard(self.am, self.khz)
        data[2:4] = round(self.khz / (1 if self.am else 10)).to_bytes(2, "little")
        put(5, level)
        if station:
            put(4, (station.khz - self.khz) * (40 if self.am else 1))
            put(6, self.air.snr(station, self.khz))
        for at, side in ((8, -1), (9, 1)):
            step = 10 if self.am else 100
            put(at, self.air.heard(self.am, self.khz + side * step, but=station)[1] - level)
        if station and self.am:
            put(20, self.air.snr(station, self.khz))
        elif station:
            put(14, station.multipath)
        return bytes(data)

    def rds(self):
        """The station whose RDS is received, and how many groups came since tuning."""
        station, _ = self.air.heard(self.am, self.khz)
        if self.am or not station or station.pi is None or self.air.snr(station, self.khz) < 10:
            return None, 0
        return station, int((time.monotonic() - self.tuned) * RDS_GROUPS)

    def rds_group(self):
        data = bytearray(16)
        station, sent = self.rds()
        if sent:
            self.group = max(self.group, sent - RDS_WAITING)
            data[1], data[4:6] = 1 << 3, station.pi.to_bytes(2, "little")
            if self.group < sent:
                data[6] = sent - self.group
                data[8:] = b"".join(b.to_bytes(2, "little") for b in station.group(self.group))
                self.group += 1
        return bytes(data)

    def rds_count(self, clear):
        _, sent = self.rds()
        blocks = min(max(sent - self.counted, 0) * 4, 0xffff).to_bytes(2, "little")
        if clear:
            self.counted = sent
        return blocks + blocks + bytes(4)

    def radio(self, code, message):
        """Mode, properties and tuning. False: not one of these commands."""
        value = int.from_bytes(message[2:4], "little")
        if code == 0x13:
            self.properties[value] = message[4:6]
            self.note("   property %04x = %04x" % (value, int.from_bytes(message[4:6], "little")))
            self.reply()
        elif code == 0x14 and value in self.properties:
            self.reply(self.properties[value])
        elif code == 0x15:
            self.mode, self.done = message[1], DONE
            self.reply()
        elif code == 0x16:
            self.reply(bytes([self.mode]))
        elif code in (0x30, 0x40, 0x70):
            band = {0x30: "FM %d kHz" % (value * 10), 0x40: "AM %d kHz" % value,
                    0x70: "weather band %d" % value}
            self.note("   tuned to " + band[code])
            self.tune(code != 0x30, {0x30: value * 10, 0x40: value, 0x70: 0}[code])
            self.done = DONE
            self.reply()
        elif code in (0x32, 0x42):
            if message[1] & 1:
                self.done = 0
            self.reply(self.signal(40 if code == 0x32 else 32))
        elif code == 0x33:
            self.reply(self.rds_group())
        elif code == 0x34:
            self.reply(self.rds_count(message[1] & 1))
        elif code == 0x37:
            level = max(-30, min(110, round(self.air.heard(self.am, self.khz)[1])))
            self.reply(bytes(16) + bytes([level & 0xff]) + bytes(3))
        elif code in (0x17, 0x47):
            self.reply(bytes(12 if code == 0x17 else 16))
        else:
            return False
        return True

    def receive(self, message):
        code = message[0]
        if code == 0x00:
            self.power, self.loaded, self.ports = OFF, 0, {}
            self.mode, self.done, self.properties = 0, 0, {}
            self.note("out of reset" if len(message) > 1 else "reset")
            if len(message) > 1:
                self.reply()
            return
        if code == 0x04:
            self.loaded += len(message) - 4
            self.reply()
            return
        text = message[:48].hex(" ") + (" ... %d bytes" % len(message) if len(message) > 48 else "")
        self.note("-> " + text)
        if code == 0x01:
            self.power = BOOT_LOADER
            self.reply(b"\0\0")
        elif code == 0x06:
            self.reply()
        elif code == 0x07:
            self.note("%d bytes of firmware taken" % self.loaded)
            self.power = RUNNING
            self.reply()
        elif code == 0x08 and self.power:
            self.reply(bytes([2, 1, 0, 0]) + b"42" + bytes(13))
        elif code == 0x12 and self.power:
            self.reply(bytes([1, 5, 2]) + bytes(19))
        elif 0x20 <= code <= 0x2c and len(message) == 9 and self.power == RUNNING:
            self.ports[code & 15] = bytearray(message[1:])
            self.reply()
        elif code == 0x2f and self.power == RUNNING:
            port = self.ports.setdefault(message[1] >> 4, bytearray(8))
            state = {3: 0, 4: 2}.get(message[1] & 7)
            if state is not None:
                port[6] = port[6] & ~7 | state
            self.reply(bytes(port))
        elif self.power == RUNNING and self.radio(code, message):
            pass
        elif code in CONFIGURE and self.power == RUNNING:
            self.reply()
        elif 0x80 <= code <= 0x83 and self.power == RUNNING:
            self.audio[code & 3] = self.packets(message)
            self.reply()
        elif 0x88 <= code <= 0x8b and self.power == RUNNING:
            self.reply(self.audio.get(code & 3, bytes(4)))
        else:
            self.note("   not known: fails")
            self.reply(error=FAILED)


def exact(link, length):
    data = b""
    while len(data) < length:
        part = link.recv(length - len(data))
        if not part:
            raise EOFError
        data += part
    return data


def main():
    args = argparse.ArgumentParser(description=__doc__,
                                   formatter_class=argparse.RawDescriptionHelpFormatter)
    args.add_argument("--air", metavar="FILE")
    args.add_argument("socket")
    args.add_argument("log")
    args.add_argument("state", nargs="?", choices=["running"])
    args = args.parse_args()
    link = socket.socket(socket.AF_UNIX)
    for _ in range(300):
        try:
            link.connect(args.socket)
            break
        except OSError:
            time.sleep(0.1)
    else:
        sys.exit("no VM at " + args.socket)
    with open(args.log, "w") as log:
        tuner = Tuner(link, log, RUNNING if args.state else OFF, args.air)
        try:
            while True:
                tuner.receive(exact(link, int.from_bytes(exact(link, 2), "little")))
        except (EOFError, ConnectionError):
            tuner.note("VM closed the link")


if __name__ == "__main__":
    main()
