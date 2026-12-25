# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the display path of the machine without the firmware.

QEMU starts paused. Over the qtest socket a test picture is written to RAM, the
DMM maps one TILER page on it and DISPC is programmed to scan it out; a monitor
screendump must then show it. Needs the same disks as a normal boot.
"""
import os
import socket
import subprocess
import time

WIDTH, HEIGHT = 1024, 768
QTEST = "/tmp/scanout.qtest"
MONITOR = "/tmp/scanout.mon"
DUMP = "/work/scanout.ppm"

DISPC = 0x58001000
DMM = 0x4e000000
FRAME = 0x90000000              # physical address of the test picture
PAT_LIST = 0x91000000
TILER_PAGE_VIEW = 0x78000000
RED, GREEN = 0xffff0000, 0xff00ff00
XRGB8888, ARGB8888 = 8, 0xc


def connect(path):
    sock = socket.socket(socket.AF_UNIX)
    for _ in range(300):
        try:
            sock.connect(path)
            sock.settimeout(60)
            return sock
        except OSError:
            time.sleep(0.1)
    raise OSError("no socket " + path)


def read_until(sock, token):
    data = b""
    while token not in data:
        chunk = sock.recv(65536)
        if not chunk:
            raise OSError("QEMU closed the connection")
        data += chunk
    return data


def run(command):
    """Return None if the screendump shows the test picture, else what is wrong."""
    for path in (QTEST, MONITOR, DUMP):
        if os.path.exists(path):
            os.remove(path)
    qemu = subprocess.Popen(command + [
        "-S", "-serial", "null",
        "-qtest", "unix:%s,server=on,wait=off" % QTEST,
        "-qtest-log", "/dev/null",
        "-monitor", "unix:%s,server=on,wait=off" % MONITOR])
    try:
        qtest = connect(QTEST)

        def send(line):
            qtest.sendall(line.encode() + b"\n")
            reply = read_until(qtest, b"\n")
            if not reply.startswith(b"OK"):
                raise OSError("qtest: %s -> %r" % (line, reply))

        def writel(address, value):
            send("writel 0x%x 0x%x" % (address, value))

        # a red rectangle of one 4 KiB page reached through the TILER page view
        send("memset 0x%x 0x1000 0" % FRAME)
        for i in range(64):
            writel(FRAME + 4 * i, RED)
        writel(PAT_LIST, FRAME)
        writel(DMM + 0x504, 0x80008000)         # area: slot (0,128)
        writel(DMM + 0x50c, PAT_LIST)
        writel(DMM + 0x508, 1)                  # start the refill

        writel(DISPC + 0x834, (HEIGHT - 1) << 16 | (WIDTH - 1))     # LCD3 size
        for pipe, ba, position, size, attributes, address in (
                # GFX on top: 64x1 pixels from the TILER view at (10, 20)
                (0, 0x080, 0x088, 0x08c, 0x0a0, TILER_PAGE_VIEW),
                # VID1: the same memory by its physical address, scaled to
                # 128x8 at (200, 300)
                (1, 0x0bc, 0x0c4, 0x0c8, 0x0cc, FRAME)):
            writel(DISPC + ba, address)
            if pipe == 0:
                writel(DISPC + position, 20 << 16 | 10)
                writel(DISPC + size, 63)
                writel(DISPC + 0x0ac, 1)        # row and pixel increment
                writel(DISPC + 0x0b0, 1)
                # enabled, routed to LCD3 (CHANNELOUT2 = 2)
                writel(DISPC + attributes, 2 << 30 | XRGB8888 << 1 | 1)
            else:
                writel(DISPC + position, 300 << 16 | 200)
                writel(DISPC + size, 7 << 16 | 127)
                writel(DISPC + 0x0e4, 63)
                writel(DISPC + 0x0d8, 1)
                writel(DISPC + 0x0dc, 1)
                writel(DISPC + attributes, ARGB8888 << 1 | 1 | 2 << 30)
        writel(DISPC + 0x848, 1)                # LCD3 on

        monitor = connect(MONITOR)
        read_until(monitor, b"(qemu) ")
        monitor.sendall(b"screendump %s\n" % DUMP.encode())
        read_until(monitor, b"(qemu) ")
        with open(DUMP, "rb") as f:
            magic, size, depth, pixels = f.read().split(b"\n", 3)
        if (magic, size) != (b"P6", b"%d %d" % (WIDTH, HEIGHT)):
            return "screendump is %r %r" % (magic, size)

        def pixel(x, y):
            offset = (y * WIDTH + x) * 3
            return tuple(pixels[offset:offset + 3])

        for where, expected in (((10, 20), (255, 0, 0)),
                                ((73, 20), (255, 0, 0)),
                                ((74, 20), (0, 0, 0)),
                                ((200, 300), (255, 0, 0)),
                                ((327, 307), (255, 0, 0)),
                                ((328, 307), (0, 0, 0))):
            if pixel(*where) != expected:
                return "pixel %s is %s, not %s" % (where, pixel(*where),
                                                   expected)
        return None
    finally:
        qemu.kill()
        qemu.wait()
