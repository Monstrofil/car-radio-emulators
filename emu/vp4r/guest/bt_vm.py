#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The radio's virtual Bluetooth: chip, air and phone, on the host side.

QEMU exposes the HCI UART of the radio (UART8) as a unix socket; this process is
the Qualcomm controller behind it. Every HCI packet goes to a text log and a
btsnoop file.

  bt_vm.py serve --uart SOCKET      (started by boot.py)
  bt_vm.py phone COMMAND...         drive the virtual phone of a running VM
"""
import argparse
import asyncio
import logging
import re
import socket
import sys
import time

CONTROL = "/tmp/bt-control.sock"
# length of the H4 header after the type byte, and where the payload length is
H4_HEADERS = {1: (3, 2, 1), 2: (4, 2, 2), 3: (3, 2, 1), 4: (2, 1, 1)}
# The radio's address until its NVM settings carry one (OTP on the real chip)
RADIO_ADDRESS = "02:56:50:34:52:00"
OGF_VENDOR = 0x3F


def h4_packets(buffer):
    """Take whole H4 packets off the buffer; anything else is returned raw."""
    while buffer:
        header = H4_HEADERS.get(buffer[0])
        if not header:
            yield False, bytes(buffer)
            buffer.clear()
            return
        length, at, size = header
        if len(buffer) < 1 + length:
            return
        total = 1 + length + int.from_bytes(buffer[1 + at:1 + at + size],
                                            "little")
        if len(buffer) < total:
            return
        yield True, bytes(buffer[:total])
        del buffer[:total]


# A radio that talks without end must not fill the disk
LOG_MAX = 256 << 20


class CappedFile:
    def __init__(self, file):
        self.file, self.room = file, LOG_MAX

    def write(self, text):
        if self.room > 0:
            self.room -= len(text)
            self.file.write(text)

    def flush(self):
        self.file.flush()


class Log:
    def __init__(self, directory):
        from bumble import snoop
        self.direction = snoop.Snooper.Direction
        self.text = open(directory + "/bt-hci.log", "w", buffering=1)
        self.snoop_file = open(directory + "/bt-hci.btsnoop", "wb", buffering=0)
        self.snooper = snoop.BtSnooper(self.snoop_file)
        self.start = time.monotonic()
        self.room = LOG_MAX

    def note(self, text):
        if self.room > 0:
            self.room -= len(text) + 11
            self.text.write("%9.3f %s\n" % (time.monotonic() - self.start,
                                            text if self.room > 0
                                            else "the log is full"))

    def packet(self, data, from_host):
        from bumble import hci
        try:
            name = str(hci.HCI_Packet.from_bytes(data)).split("\n")[0]
        except Exception:
            name = ""
        name = re.sub(r"\x1b\[[0-9;]*m|:$", "", name)
        if len(data) > 1 and data[0] == 1 and data[2] >> 2 == OGF_VENDOR:
            name = "vendor command %#06x" % int.from_bytes(data[1:3], "little")
        shown = data[:24].hex(" ") + (" .." if len(data) > 24 else "")
        self.note("%s %s  %s" % ("H>C" if from_host else "C>H", shown, name))
        if self.room <= 0:
            return
        self.room -= len(data)
        self.snooper.snoop(data, self.direction.HOST_TO_CONTROLLER if from_host
                           else self.direction.CONTROLLER_TO_HOST)


class Radio:
    """The chip on the UART: vendor commands here, the rest in the controller."""

    def __init__(self, link, log, soc):
        from bt_controller import Controller
        from bt_qca import QcaVendor
        self.log = log
        self.writer = None
        self.answers = 0
        self.controller = Controller("radio", link, RADIO_ADDRESS, self)
        self.controller.on_unsupported = lambda command: log.note(
            "UNSUPPORTED command %s" % command.name)
        self.vendor = QcaVendor(
            self.on_packet, asyncio.get_running_loop().call_later, log.note,
            soc, self.set_address)

    def set_address(self, value):
        from bumble import hci
        self.controller._public_address = hci.Address(
            value, hci.Address.PUBLIC_DEVICE_ADDRESS)
        self.log.note("radio address from NVM: %s"
                      % self.controller.public_address)

    def on_packet(self, data):                  # controller -> host
        self.answers += 1
        self.log.packet(data, False)
        if self.writer:
            self.writer.write(data)             # serve() waits for a slow guest

    def from_host(self, data):
        self.log.packet(data, True)
        if data[0] == 1:
            opcode = int.from_bytes(data[1:3], "little")
            if opcode >> 10 == OGF_VENDOR:
                if not self.vendor.command(opcode, data[4:]):
                    from bt_controller import command_complete
                    self.log.note("UNSUPPORTED vendor command %#06x" % opcode)
                    self.on_packet(command_complete(opcode, b"\x01"))
                return
        self.controller.on_packet(data)

    def try_from_host(self, data):
        """A packet that makes no sense is the guest's mistake, not the end."""
        answers = self.answers
        try:
            self.from_host(data)
        except Exception as error:
            self.log.note("bad packet: %r" % error)
            if data[0] == 1 and self.answers == answers:
                from bt_controller import command_complete
                self.on_packet(command_complete(        # invalid parameters
                    int.from_bytes(data[1:3], "little"), b"\x12"))

    async def serve(self, path):
        while True:
            try:
                reader, self.writer = await asyncio.open_unix_connection(path)
            except OSError:
                await asyncio.sleep(0.2)
                continue
            self.log.note("UART connected")
            buffer = bytearray()
            while data := await reader.read(4096):
                buffer += data
                for valid, packet in h4_packets(buffer):
                    if valid:
                        self.try_from_host(packet)
                    else:
                        self.log.note("not H4, dropped: %s" % packet.hex(" "))
                    try:
                        await self.writer.drain()
                    except OSError:
                        break
            self.log.note("UART closed")
            self.writer = None
            await asyncio.sleep(0.2)


async def serve(args):
    from bumble.link import LocalLink

    from bt_controller import Controller
    from bt_phone import ADDRESS, Phone
    log = Log(args.log_dir)
    link = LocalLink()
    radio = Radio(link, log, args.soc)
    phone = Phone(Controller("phone", link, ADDRESS),
                  lambda: radio.controller.public_address, log.note)
    await phone.start()

    async def control(reader, writer):
        words = (await reader.readline()).decode().split()
        if words:
            log.note("phone command: %s" % " ".join(words))
            answer = await phone.command(words)
            log.note("phone answer: %s" % answer.replace("\n", " | "))
            writer.write(answer.encode() + b"\n")
        writer.close()

    await asyncio.start_unix_server(control, CONTROL)
    await radio.serve(args.uart)


def ask_phone(words):
    client = socket.socket(socket.AF_UNIX)
    client.connect(CONTROL)
    client.sendall((" ".join(words or ["help"]) + "\n").encode())
    while data := client.recv(4096):
        sys.stdout.write(data.decode())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    server = commands.add_parser("serve")
    server.add_argument("--uart", required=True)
    server.add_argument("--log-dir", default="/work")
    server.add_argument("--soc", default="3.2", choices=["2.1", "3.0", "3.2"])
    phone = commands.add_parser("phone")
    phone.add_argument("words", nargs="*")
    args = parser.parse_args()
    if args.command == "phone":
        ask_phone(args.words)
        return
    stack_log = open(args.log_dir + "/bt-stack.log", "w", buffering=1)
    logging.basicConfig(stream=CappedFile(stack_log), level=logging.WARNING,
                        format="%(relativeCreated)d %(name)s %(message)s")
    asyncio.run(serve(args))


if __name__ == "__main__":
    main()
