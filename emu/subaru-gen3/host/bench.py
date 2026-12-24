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
            image = f.read()
        time.sleep(2)                       # the loader's menu
        console.sendall(b"D")
        time.sleep(0.5)
        start = time.monotonic()
        for frame in frames(image):
            console.sendall(frame)
        print("sent %d bytes in %.0f s" % (len(image), time.monotonic() - start))
    if args.type is not None:
        console.sendall(args.type.encode() + b"\n")
    time.sleep(0.5)


if __name__ == "__main__":
    main()
