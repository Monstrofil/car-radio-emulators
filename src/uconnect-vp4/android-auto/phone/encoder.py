# SPDX-License-Identifier: GPL-2.0-or-later
"""Pictures to H.264, one by one, by ffmpeg in a pipe: a picture goes in and its coded form comes out before the next.

Measured on a PC: 7 to 17 ms for a picture of 800x480, 90 ms more for the first. With "-fflags nobuffer", of all options,
ffmpeg holds one picture back until the next one comes."""
import fcntl
import os
import select
import shlex
import shutil
import struct
import subprocess

MISSING = ("the pictures are coded by ffmpeg with its encoder libx264: install the package ffmpeg (Ubuntu), or name the "
           "program with --ffmpeg or AA_FFMPEG")
PROFILES = {66: "baseline", 77: "main", 100: "high"}


def find(command=None):
    """The program as a list of words. RuntimeError says what is missing"""
    words = shlex.split(command or os.environ.get("AA_FFMPEG") or "ffmpeg")
    if not words or not shutil.which(words[0]):
        raise RuntimeError(MISSING)
    try:
        listed = subprocess.run(words + ["-hide_banner", "-encoders"], capture_output=True, text=True, timeout=20).stdout
    except (OSError, subprocess.TimeoutExpired):
        listed = ""
    if " libx264 " not in listed:
        raise RuntimeError(MISSING)
    return words


class Encoder:
    """One stream. It starts with parameter sets and a whole picture; for the next such start make a new Encoder"""

    def __init__(self, words, width, height, rate=30, kilobits=4000):
        options = "aud=1:keyint=900:scenecut=0:sliced-threads=0:vbv-maxrate=%d:vbv-bufsize=%d" % (kilobits, kilobits // 2)
        self.process = subprocess.Popen(
            [*words, "-v", "error", "-nostdin", "-probesize", "32", "-f", "rawvideo", "-pix_fmt", "bgr0",
             "-s", "%dx%d" % (width, height), "-r", str(rate), "-i", "-", "-an", "-c:v", "libx264",
             "-preset", "veryfast", "-tune", "zerolatency", "-profile:v", "baseline", "-pix_fmt", "yuv420p", "-crf", "21",
             "-threads", "1", "-x264-params", options, "-flush_packets", "1", "-flvflags", "no_duration_filesize",
             "-f", "flv", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        try:
            fcntl.fcntl(self.process.stdin, 1031, 1 << 20)          # F_SETPIPE_SZ: a picture in few steps
        except OSError:
            pass
        self.out, self.sets, self.started, self.profile = b"", b"", False, None

    def take(self, count):
        while len(self.out) < count:
            if not select.select([self.process.stdout], [], [], 5)[0]:
                raise RuntimeError("ffmpeg does not answer")
            data = os.read(self.process.stdout.fileno(), 1 << 18)
            if not data:
                raise RuntimeError("ffmpeg has ended")
            self.out += data
        taken, self.out = self.out[:count], self.out[count:]
        return taken

    def encode(self, pixels):
        """The access unit of this picture, with start codes and an access unit delimiter first"""
        try:
            view = memoryview(pixels)
            while view:
                view = view[self.process.stdin.write(view):]
        except OSError:
            raise RuntimeError("ffmpeg has ended") from None
        if not self.started:
            self.take(13)                                           # the head of the FLV file
            self.started = True
        while True:
            head = self.take(11)
            data = self.take(int.from_bytes(head[1:4], "big"))
            self.take(4)
            if head[0] != 9:
                continue
            if data[1] == 0:                                        # the parameter sets, once
                self.parameters(data[5:])
            elif data[1] == 1:
                return self.unit(data[5:])

    def parameters(self, record):
        self.profile, at, self.sets = PROFILES.get(record[1], record[1]), 5, b""
        for mask in (0x1f, 0xff):
            count, at = record[at] & mask, at + 1
            for _ in range(count):
                size = struct.unpack(">H", record[at:at + 2])[0]
                self.sets += b"\0\0\0\1" + record[at + 2:at + 2 + size]
                at += 2 + size

    def unit(self, data):
        out, at, whole = [], 0, False
        while at < len(data):
            size = struct.unpack(">I", data[at:at + 4])[0]
            out.append(data[at + 4:at + 4 + size])
            whole |= out[-1][0] & 31 == 5
            at += 4 + size
        if out[0][0] & 31 != 9:
            out.insert(0, b"\x09\xf0")
        parts = [b"\0\0\0\1" + n for n in out]
        if whole:
            parts.insert(1, self.sets)
        return b"".join(parts)

    def close(self):
        self.process.kill()                                         # first: it would complain about its closed output
        self.process.wait()
        self.process.stdout.close()
        self.process.stdin.close()
