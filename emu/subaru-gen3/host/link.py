"""The programs' end of a VM's character device: whole messages over a UNIX socket.

A message is its length (HEADER bytes, low byte first) and as many bytes. Sending
never waits: a program that waits for QEMU does not read, and QEMU would then have
nobody to talk to. What QEMU does not take is queued up to QUEUE_BYTES; further
messages are dropped as a whole. A message longer than the device behind the VM's
end can make is an error of the framing, after which nothing can be trusted: it ends
the link. The log ends at LOG_BYTES.
"""
import collections
import os
import select
import socket
import sys
import time

QUEUE_BYTES = 1 << 20
LOG_BYTES = 64 << 20


class Log:
    def __init__(self, path):
        self.file, self.start, self.room = open(path, "w"), time.monotonic(), LOG_BYTES

    def note(self, text):
        if self.room <= 0:
            return
        line = "%8.3f %s\n" % (time.monotonic() - self.start, text)
        self.room -= len(line)
        self.file.write(line if self.room > 0 else "log full, nothing more is written\n")
        self.file.flush()


class TooLong(Exception):
    pass


class Link:
    def __init__(self, path, header, longest, note):
        self.header, self.longest, self.note = header, longest, note
        self.received, self.waiting = bytearray(), collections.deque()
        self.queued, self.dropped = 0, 0
        self.socket = socket.socket(socket.AF_UNIX)
        for _ in range(300):
            try:
                self.socket.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        else:
            sys.exit("no VM at " + path)
        self.socket.setblocking(False)

    def send(self, message):
        """False if there is no room for it."""
        if self.queued + len(message) > QUEUE_BYTES:
            if not self.dropped:
                self.note("the VM does not read, messages are dropped")
            self.dropped += 1
            return False
        self.waiting.append(memoryview(
            len(message).to_bytes(self.header, "little") + bytes(message)))
        self.queued += len(self.waiting[-1])
        self.flush()
        return True

    def flush(self):
        while self.waiting:
            try:
                sent = self.socket.send(self.waiting[0])
            except BlockingIOError:
                return
            self.queued -= sent
            self.waiting[0] = self.waiting[0][sent:]
            if not self.waiting[0]:
                self.waiting.popleft()
        if self.dropped:
            self.note("%d messages were dropped" % self.dropped)
            self.dropped = 0

    def message(self):
        """A complete one, or None"""
        if len(self.received) < self.header:
            return None
        length = int.from_bytes(self.received[:self.header], "little")
        if length > self.longest:
            raise TooLong(length)
        end = self.header + length
        if len(self.received) < end:
            return None
        message = bytes(self.received[self.header:end])
        del self.received[:end]
        return message

    def run(self, receive, other=None, ready=None):
        """Calls receive(message), or ready() when `other` can be read, until the VM ends."""
        try:
            while True:
                message = self.message()
                if message is not None:
                    if message:
                        receive(message)
                    continue
                readable, writable, _ = select.select(
                    [self.socket] + ([other] if other else []),
                    [self.socket] if self.waiting else [], [])
                if writable:
                    self.flush()
                if other in readable:
                    ready()
                if self.socket in readable:
                    data = self.socket.recv(65536)
                    if not data:
                        break
                    self.received += data
        except ConnectionError:
            pass
        except TooLong as e:
            self.note("message of %s bytes, at most %d are possible: the link ends" %
                      (e, self.longest))
            self.socket.close()
            return
        self.note("VM closed the link")


def datagrams(path):
    """A socket that takes commands from outside"""
    link = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    if os.path.exists(path):
        os.unlink(path)
    link.bind(path)
    return link
