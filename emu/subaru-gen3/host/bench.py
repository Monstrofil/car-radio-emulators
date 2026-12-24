#!/usr/bin/env python3
"""Service bench on the console UART of the running VM.

bench.py SOCKET --send-ifs FILE    press 'D' in the boot loader's menu and send
                                   a QNX boot image, in QNX's "sendnto" framing
                                   (read from the loader's receive routine)
bench.py SOCKET --type TEXT        type a line
The console's output is in console.log.
"""
import argparse
import socket
import time

BLOCK = 256


def frames(image):
    yield b"\x80"
    for number, start in enumerate(range(0, len(image), BLOCK)):
        data = image[start:start + BLOCK]
        # block number modulo 128, then at byte 3 the length minus one
        yield bytes([0x81, number & 0x7f, 0, len(data) - 1]) \
            + start.to_bytes(4, "little") + data
    yield b"\x82"


def wait_for(console, texts, seconds):
    """Read the console until one of the texts comes; returns it, or None."""
    console.settimeout(1)
    seen, end = b"", time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            data = console.recv(4096)
        except socket.timeout:
            continue
        if not data:
            return None
        seen = (seen + data)[-65536:]
        for text in texts:
            if text in seen:
                return text
    return None


def send_ifs(console, image):
    # What came before this program connected is not seen again, so a missing
    # menu is no error.
    wait_for(console, [b"entering usb boot"], 5)
    console.sendall(b"D")
    if not wait_for(console, [b"through serial now"], 60):
        raise SystemExit("the boot loader does not ask for the image")
    console.settimeout(None)
    start = time.monotonic()
    for frame in frames(image):
        console.sendall(frame)
    # Stay connected: QEMU drops what it has not read yet when this end closes.
    result = wait_for(console, [b"Download ok", b"image failed"], 120)
    print("%d bytes in %.0f s: %s" % (len(image), time.monotonic() - start,
                                      result.decode() if result else "no answer"))
    if result != b"Download ok":
        raise SystemExit(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("socket")
    parser.add_argument("--send-ifs")
    parser.add_argument("--type")
    args = parser.parse_args()
    console = socket.socket(socket.AF_UNIX)
    for _ in range(300):
        try:
            console.connect(args.socket)
            break
        except OSError:
            time.sleep(0.1)
    else:
        raise SystemExit("no console at " + args.socket)
    if args.send_ifs:
        with open(args.send_ifs, "rb") as f:
            send_ifs(console, f.read())
    if args.type is not None:
        console.sendall(args.type.encode() + b"\n")
    time.sleep(0.5)


if __name__ == "__main__":
    main()
