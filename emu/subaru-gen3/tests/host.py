#!/usr/bin/env python3
"""Do ioc.py and tuner.py live through whatever a guest makes QEMU send them?

host.py [FOLDER_OF_THE_PROGRAMS]

Plays QEMU's end of the socket. Made-up data only.
"""
import os
import random
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
HOST = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "../host")


class Program:
    def __init__(self, name):
        self.header = 1 if name == "ioc.py" else 2
        self.folder = tempfile.TemporaryDirectory()
        path = self.folder.name
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(path + "/link")
        listener.listen(1)
        listener.settimeout(10)
        more = [path + "/state"] if name == "ioc.py" else []
        self.process = subprocess.Popen(
            [sys.executable, "-B", os.path.join(HOST, name), path + "/link", path + "/log"] + more,
            stderr=subprocess.DEVNULL)
        self.link = listener.accept()[0]
        self.link.settimeout(5)

    def send(self, message):
        self.link.sendall(len(message).to_bytes(self.header, "little") + message)

    def receive(self):
        def exact(n):
            data = b""
            while len(data) < n:
                part = self.link.recv(n - len(data))
                assert part, "it has ended"
                data += part
            return data
        return exact(int.from_bytes(exact(self.header), "little"))

    def stop(self):
        self.link.close()
        try:
            self.process.wait(5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.folder.cleanup()


def start_tuner(p):
    p.send(b"\0\1")
    p.receive()
    for command in (b"\1", b"\6", b"\7"):
        p.send(command)
        p.receive()


def short_commands(p):
    """Every tuner command of one to three bytes gets an answer."""
    start_tuner(p)
    for length in 1, 2, 3:
        for code in range(1, 256):
            if code in (1, 4, 7):       # they change the state
                continue
            p.send((bytes([code]) + bytes(2))[:length])
            assert len(p.receive()) >= 4


def random_commands(p):
    start_tuner(p)
    random.seed(1)
    for _ in range(2000):
        p.send(bytes([random.randrange(1, 256)]) + random.randbytes(random.randrange(60)))
        p.receive()


def random_messages(p):
    """The RH850 does not answer everything, but this it does."""
    random.seed(2)
    for _ in range(2000):
        p.send(bytes([random.choice((2, 4, 6, 10, 77))]) + random.randbytes(random.randrange(12)))
    p.send(b"")
    p.send(b"\2\x10\x08")
    while not p.receive().startswith(b"\2\x10\x08"):
        pass


def does_not_wait(p):
    """QEMU does not read: the program has to go on taking what QEMU sends."""
    p.link.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    message = b"\2\x10\x08" if p.header == 1 else b"\x08"
    for _ in range(300000):
        p.send(message)


def too_long(p):
    p.link.sendall(b"\xff\xff" + bytes(8193))
    assert p.link.recv(1) == b"", "it goes on"


def big_download(p):
    """What the guest calls the size of a file is no reason to keep 4 GB."""
    p.send(b"\4\x21\xfd")
    p.send(b"\4\x34\xff\xff\xff\xff")
    p.send(b"\2\x10\x08")
    assert p.receive().startswith(b"\2\x10\x08"), "it accepts that"


def main():
    failed = 0
    for name, case in (("tuner.py", short_commands), ("tuner.py", random_commands),
                       ("ioc.py", random_messages), ("ioc.py", does_not_wait),
                       ("tuner.py", does_not_wait), ("tuner.py", too_long),
                       ("ioc.py", big_download)):
        start, p = time.monotonic(), Program(name)
        try:
            case(p)
            result = "ok"
        except (AssertionError, OSError) as error:
            result = "FAILED: %s" % (str(error) or type(error).__name__)
        p.stop()
        failed += result != "ok"
        print("%-9s %-16s %s (%.1f s)" % (name, case.__name__, result, time.monotonic() - start),
              flush=True)
    sys.exit(failed != 0)


if __name__ == "__main__":
    main()
