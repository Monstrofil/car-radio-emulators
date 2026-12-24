#!/usr/bin/env python3
"""Stand-in for one of the unit's three tuners (Silicon Labs Si479xx, SPI).

usage: tuner.py SOCKET LOG [running]

SOCKET is the VM's chardev "tuner0" (main), "tuner1" (phase diversity) or
"tuner2" (background); see emu/vp4r/machine/si479xx.c for the framing.

"running": take over from another tuner.py while the chip's firmware runs.

There is no radio behind it: every frequency is tuned at once and has no signal.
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
of FM and AM (40 and 32 bytes, all 0 here: nothing received; bit 0 of the argument
clears status bit 01); 34 RDS (8 bytes, 0: nothing); 37, 47 more measurements of
FM and AM (20 and 16 bytes) and 17 the gain control (12 bytes), 0 as well, meaning
not known in detail. CONFIGURE lists commands
that return only the status and whose effect is not known in detail.
What only sets something is taken without effect. What asks for something gets an
error.

Guesses: the meaning of the power-up states (as in Silicon Labs' public Si468x
guide: 0 before power up, 2 boot loader, 3 firmware runs), no memory errors
found at power up; the part number, 42 (the application accepts 3d to 43 and 45).
"""
import socket
import sys
import time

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
CONFIGURE = (0x1a, 0x1b, 0x33, 0x35, 0x38, 0x45, 0x48, 0x50, 0x68, 0x78, 0x90, 0x92, 0x93,
             0x96, 0xa0, 0xa2)
AUDIO_QUERIES = 0x03, 0x04, 0x07, 0x13, 0x14, 0x19, 0x1c, 0x44, 0x46, 0x48


class Tuner:
    def __init__(self, link, log, power=OFF):
        self.link, self.log, self.start = link, log, time.monotonic()
        self.power, self.loaded = power, 0
        self.ports, self.audio = {}, {}
        self.mode, self.done, self.properties = 0, 0, {}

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
            self.done = DONE
            self.reply()
        elif code in (0x32, 0x42):
            if message[1] & 1:
                self.done = 0
            self.reply(bytes(40 if code == 0x32 else 32))
        elif code in (0x17, 0x34, 0x37, 0x47):
            self.reply(bytes({0x17: 12, 0x34: 8, 0x37: 20, 0x47: 16}[code]))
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
    if len(sys.argv) not in (3, 4):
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
        tuner = Tuner(link, log, RUNNING if len(sys.argv) == 4 else OFF)
        try:
            while True:
                tuner.receive(exact(link, int.from_bytes(exact(link, 2), "little")))
        except (EOFError, ConnectionError):
            tuner.note("VM closed the link")


if __name__ == "__main__":
    main()
