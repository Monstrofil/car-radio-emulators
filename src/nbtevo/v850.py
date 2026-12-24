#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The virtual V850 of the NBT EVO: what the vehicle controller tells the OMAP.

It imitates the protocol, not the V850 CPU. QEMU connects to a UNIX socket and
passes on each request that the OMAP makes with the request line; the format is
described in machine/nbtevo_v850.c. While the OMAP starts, there are two messages,
both read from the stock programs that receive them:

  first request after a reset    the loader (IPL) wants the boot mode and the boot
                                 info: boot_info()
  every later one                the plugin of the "starter" wants the system
                                 settings: settings_message()

That the controller tells them apart by their order is INFERRED: the request is
an edge on a line and carries nothing.

From then on the OMAP's driver io-ipc and the V850 send each other messages, see Ipc.

INVENTED: no settings of a real unit are known here, and none are wanted. Every
value below is made up. Where the stock programs have a default of their own, or
a name for "unknown", it is that one; the comment at each value says so.
"""
import argparse
import os
import socket
import struct
import sys
import time
import zlib

LOG_MAX = 16 << 20
LAST_REQUEST = 1 << 15          # QEMU: after this one, the line is that of the IPC

# --------------------------------------------------------------------------
# Boot mode and boot info, 16 bytes. Byte 0 selects what the loader does; it
# hands the first bytes on as a string, up to the first 0, and all 16 as they
# are. Bytes that no stock program reads are 0.
BOOT_INFO_LENGTH = 16
BOOT_MODES = {
    "1": "boot1.ifs (what a start of the head unit uses)",
    "2": "boot2.ifs",
    "p": "boot1.ifs, with a slower clock for the eMMC",
    "e": "emergency.bin",
    "u": "uImage",
    "b": "cortexA15",
    "i": "stop at the loader's command line",
}


def boot_info(mode="1", boot_loader=False, hardware=5, ipc=2, wake_up=0):
    """The answer to the loader.

    hardware  5 is the lowest index that the starter's plugin calls "D1 sample or
              higher", the board that the machine is; below 3 it refuses.
    ipc       2 is the protocol for which the stock starter.cfg has io-ipc; INFERRED
    wake_up   INVENTED: the meaning of the reasons is not known. The programs of
              this stage do not look at it.
    """
    info = bytearray(BOOT_INFO_LENGTH)
    info[0] = ord(mode)
    info[4] = wake_up
    info[5] = hardware << 4 | (1 if boot_loader else 0)
    info[8] = ipc
    return bytes(info)


# --------------------------------------------------------------------------
# System settings. The plugin copies them into the shared memory /sysetpage,
# where all programs look them up:
#
#   byte 0      1, the version of the format
#   bytes 1-2   length of the table
#   table       entries of 6 bytes: ID, length of the data
#   data        in the order of the table
#
# Bits 31 and 30 of an ID are its kind: 0 and 1 car coding ("CAF"), 2 adjustment
# data, 3 single keys. The table has a car coding group by its number. The ID of
# one of its values has the group in bits 23 to 28, the byte in bits 11 to 22 and
# a mask in bits 3 to 10.
PAGE_VERSION = 1
PAGE_MAX = 8192

# The versions of the data that the programs accept, and no others
CODING_VERSION = 0x0621
ADJUST_VERSION = 2

# The groups that are sent, and their length. A value of a group that is left out
# has the default of the program that asks. All bytes of these are 0 but for the
# ones below, which is "none", "automatic" or the first choice.
GROUP_LENGTH = {0x1: 150, 0x3: 150, 0x5: 150, 0x7: 150, 0x9: 100, 0xA: 50,
                0xC: 50, 0xD: 149}

# INVENTED, all of them: what the programs assume themselves, or the only choice
# that they know
CODING = {
    0x40800FF8: 5,          # how far apart traffic messages are
    0x408017F8: 0xFA,       # how long a chime may last
    0x4280A018: 3,          # USB sockets
    0x4280A0E0: 4,          # and their current
    0x41822838: 2,          # first display: 1280x480
    0x41823818: 1,          # second display: 800x480
    0x41822600: 1,          # both: how to talk to them
    0x41823600: 1,
    0x41822180: 1,          # both: 18 bits per pixel
    0x41823180: 1,
    0x448137F0: 0x0C,       # country: unknown
    0x46005FF8: 1,          # where traces go: to the outside
}

# Adjustment data are a copy of an EEPROM of 2036 bytes: checksum in bytes 0 to 3,
# version in byte 8. INVENTED: it is empty, all 0xff, which is also the plugin's
# default for each value. So there is no serial number, part number or variant.
# Set are only these; the addresses are "locally administered" ones, which no
# maker ever gives to a unit.
ADJUST_ID = 0x800007F4
ADJUST_LENGTH = ADJUST_ID & 0xFFFF
ADJUST_HEADER = 12
ADJUST = {
    0x79: b"\x01",                          # not in the factory
    0xCC: bytes.fromhex("020000000001"),    # Ethernet
    0xD2: bytes.fromhex("020000000002"),
    0xD8: bytes.fromhex("020000000003"),    # WLAN
    0xDE: bytes.fromhex("020000000004"),    # Bluetooth
}
# Single keys are left out: the plugin has a default for each.


def coding_groups(values):
    """All groups with these values in them, as {number: bytes}."""
    groups = {number: bytearray(size) for number, size in GROUP_LENGTH.items()}
    for ident, value in values.items():
        assert ident >> 29 == 2, "one byte of car coding"
        data = groups[ident >> 23 & 0x3F]
        mask = ident >> 3 & 0xFF
        value *= mask & -mask
        assert value & ~mask == 0, "%#x does not fit into %08x" % (value, ident)
        data[ident >> 11 & 0xFFF] |= value
    return groups


def checksum_table():
    table = []
    for value in range(256):
        value <<= 24
        for _ in range(8):
            value = value << 1 ^ (0x104C11DB7 if value >> 31 else 0)
        table.append(value)
    return table


def adjust_checksum(data):
    """CRC-32 with the high bit first, but without
    the 32 zero bits at the end that make it the common one."""
    table = checksum_table()
    crc = ~int.from_bytes(data[:4], "big") & 0xFFFFFFFF
    for byte in data[4:]:
        crc = table[crc >> 24] ^ (crc << 8 & 0xFFFFFFFF | byte)
    return ~crc & 0xFFFFFFFF


def adjust_data(values):
    data = bytearray(b"\xff" * ADJUST_LENGTH)
    data[:ADJUST_HEADER] = bytes(ADJUST_HEADER)
    data[8] = ADJUST_VERSION
    for offset, value in values.items():
        data[offset:offset + len(value)] = value
    data[:4] = adjust_checksum(data[4:]).to_bytes(4, "little")
    return bytes(data)


def settings_page(coding=None, adjust=None):
    version = struct.pack("<H", CODING_VERSION)
    groups = coding_groups(CODING if coding is None else coding)
    items = [(number, version + data) for number, data in sorted(groups.items())]
    items.append((ADJUST_ID, adjust_data(ADJUST if adjust is None else adjust)))
    table = b"".join(struct.pack("<IH", ident, len(data)) for ident, data in items)
    page = struct.pack("<BH", PAGE_VERSION, len(table)) + table
    return page + b"".join(data for _, data in items)


def settings_message(page):
    """The page as it goes over the link: 0x81, checksum, length, page.

    The plugin takes what its DMA has gathered in pieces of 512 bytes and looks at
    nothing less, so the message is filled up to a multiple of that. INFERRED.
    """
    if not 0 < len(page) <= PAGE_MAX:
        raise ValueError("a page of %d bytes" % len(page))
    body = struct.pack("<H", len(page)) + page
    message = b"\x81" + struct.pack("<I", zlib.crc32(body)) + body
    return message + bytes(-len(message) % 512)


# --------------------------------------------------------------------------
# IPC, after the start: frames in both directions, one message in each. Header, as
# ioipc-ipc-hp-decoder.so makes and reads it, little endian:
#
#   bits 0-3     counts up from message to message
#   bits 4-15    length of what follows the header
#   bits 16-23   channel
#   bits 24-31   0x80 changes from message to message, 0x40 a checksum of 4 bytes
#                follows, 0x20 a part of a message: 0 first, 1 middle, 2 last in
#                bits 24-28
#
# A frame with 0 in its first two bytes is no message. The channels are those of the
# stock /etc/io-ipc-o5.cfg; the names are the programs' that open them.
FLOW_CONTROL, MOST, WATCHDOG, TOUCH, SPARE = 0, 25, 26, 27, 28
CHANNELS = {FLOW_CONTROL: "flow control", 1: "IPC's own watchdog", MOST: "most",
            WATCHDOG: "watchdog", TOUCH: "touchComDevice", SPARE: "no program"}
FLAG_TOGGLE, FLAG_CHECKSUM, FLAG_PART = 0x80, 0x40, 0x20
MESSAGE_MAX = 1 << 16

FLOW_VERSION = 0x10
# What the V850 says of its own channels: how many of its tasks have opened it, and
# that it takes messages. INFERRED: that it speaks of these channels, and says so
# once, after the first message of the OMAP; io-ipc needs no such message, it only
# keeps the numbers. INVENTED: one task for each channel that a program uses.
FLOW_CLIENTS = {MOST: 1, WATCHDOG: 1, TOUCH: 1, SPARE: 0}


class Ipc:
    """The V850's end of io-ipc, from one start of the OMAP to the next."""

    def __init__(self, log):
        self.log, self.sent, self.parts, self.greeted = log, 0, {}, False

    def message(self, channel, data):
        """One frame, without the zeros up to 16 bytes that QEMU adds."""
        assert len(data) < 1 << 12
        header = struct.pack("<HBB", len(data) << 4 | self.sent & 15, channel,
                             FLAG_TOGGLE if self.sent & 1 else 0)
        self.sent += 1
        return header + data

    def receive(self, frame):
        """A frame of the OMAP; the result is the V850's frames in return."""
        start, channel, flags = struct.unpack("<HBB", frame[:4])
        if start == 0:
            return []
        first = 8 if flags & FLAG_CHECKSUM else 4
        data = frame[first:first + (start >> 4)]
        if flags & FLAG_PART:
            kind = flags & 0x1F
            if kind and channel not in self.parts or kind > 2:
                self.log("channel %d: a part that belongs to nothing" % channel)
                return []
            data = (self.parts.pop(channel) if kind else b"") + data
            if kind < 2 and len(data) <= MESSAGE_MAX:
                self.parts[channel] = data
                return []
        return self.answer(channel, data)

    def answer(self, channel, data):
        text = data.hex(" ")
        if channel == FLOW_CONTROL:
            text = self.flow_control(data)
        elif channel == WATCHDOG:
            text = watchdog(data)
        self.log("channel %d (%s): %s" % (channel, CHANNELS.get(channel, "unknown"),
                                          text))
        frames = []
        if not self.greeted:
            self.greeted = True
            entries = b"".join(bytes([number, clients, 1, 0])
                               for number, clients in FLOW_CLIENTS.items())
            frames.append(self.message(FLOW_CONTROL, bytes(
                [FLOW_VERSION, len(FLOW_CLIENTS)]) + entries))
        return frames

    @staticmethod
    def flow_control(data):
        """2 bytes, then 4 for each channel: number, programs, takes messages, 0"""
        if len(data) < 2 or data[0] != FLOW_VERSION or len(data) < 2 + 4 * data[1]:
            return "not understood: " + data.hex(" ")
        return ", ".join("%d: %d programs%s" % (e[0], e[1], "" if e[2] else ", full")
                         for e in (data[i:i + 4]
                                   for i in range(2, 2 + 4 * data[1], 4)))


# Messages to the watchdog. The numbers are from watchdog5-omap, which sends them;
# the names are its own and those in the V850's traces (WATCHDOG2V850_MSGTYPE_...).
# It never reads the channel: the V850 does not answer.
WATCHDOG_TYPES = {1: "heartbeat", 2: "register", 3: "deregister", 4: "pause",
                  5: "reset", 6: "expect timer"}


def watchdog(data):
    name = WATCHDOG_TYPES.get(data[0], "unknown") if data else "empty"
    return ("%s, %s" % (name, data.hex(" "))).rstrip(", ")


# --------------------------------------------------------------------------
class Log:
    def __init__(self, file):
        self.file, self.room, self.start = file, LOG_MAX, time.monotonic()

    def __call__(self, text):
        line = "%9.3f %s" % (time.monotonic() - self.start, text)
        if self.room > 0:
            self.room -= len(line) + 1
            print(line if self.room > 0 else "the log is full", file=self.file,
                  flush=True)


def receive(connection, length):
    data = b""
    while len(data) < length:
        part = connection.recv(length - len(data))
        if not part:
            return None
        data += part
    return data


def serve(connection, info, settings, log):
    """Answer until QEMU goes. Requests are numbered from the reset on, and a
    resumed VM repeats its last: nothing is remembered between them."""
    ipc = Ipc(log)
    while True:
        header = receive(connection, 2)
        if header is None:
            return
        length, = struct.unpack("<H", header)
        body = receive(connection, length)
        if body is None:
            return
        number = struct.unpack("<H", body[:2])[0] if length >= 2 else None
        if number and length == 2:
            answers = [answer_request(number, info, settings, log)]
            ipc = Ipc(log)
        elif number == 0 and length >= 2 + 4:
            answers = [(0, frame) for frame in ipc.receive(body[2:])]
        else:
            log("message of %d bytes from QEMU, not understood" % length)
            continue
        for number, data in answers:
            connection.sendall(struct.pack("<HH", 2 + len(data), number) + data)


def answer_request(number, info, settings, log):
    if number == 1:
        log("request 1: boot info %s" % info.hex(" "))
        return number, info
    log("request %d: settings, %d bytes" % (number, len(settings)))
    return number | LAST_REQUEST, settings


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("socket", help="UNIX socket to wait on for QEMU")
    parser.add_argument("--boot-mode", choices=BOOT_MODES, default="1",
                        help="; ".join("%s: %s" % m for m in BOOT_MODES.items()))
    parser.add_argument("--boot-loader", action="store_true",
                        help="start the boot loader system, not the application")
    parser.add_argument("--hardware", type=int, choices=range(16), default=5,
                        metavar="0-15", help="internal hardware index (default 5)")
    parser.add_argument("--ipc", type=int, choices=range(256), default=2,
                        metavar="0-255", help="IPC protocol version (default 2)")
    parser.add_argument("--wake-up", type=int, choices=range(256), default=0,
                        metavar="0-255", help="wake-up reason (default 0)")
    args = parser.parse_args()

    log = Log(sys.stdout)
    info = boot_info(args.boot_mode, args.boot_loader, args.hardware, args.ipc,
                     args.wake_up)
    settings = settings_message(settings_page())
    if os.path.exists(args.socket):
        os.unlink(args.socket)
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(args.socket)
        server.listen(1)
        while True:
            connection, _ = server.accept()
            log("QEMU is there")
            with connection:
                try:
                    serve(connection, info, settings, log)
                except OSError as error:
                    log("connection lost: %s" % error)
            log("QEMU has gone")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
