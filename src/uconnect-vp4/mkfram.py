#!/usr/bin/env python3
"""Build the FRAM image (8 KiB) of a CMC radio with the data the factory programs.

  mkfram.py [--product-id 334_NA_2014_0001_N_S_N] [--serial ...] [--part ...] OUT

Without a product id `variant export` in boot.sh fails, and hmiGateway then crashes on the missing
variables, so that the HMI stays at "Loading...". Fields of the id (cmc/variant.lua): model (333 = VP3;
334, 944, 524, MP4 = VP4), market (NA, EU = ECE, RW = ROW, JP ...), model year, revision, E = built-in
modem, S = SiriusXM or D = DAB, T = TMC Pro. All else stays blank, among it the touch calibration and
the vehicle configuration. Offsets are from fram.conf; a field is followed by its CRC-16/CCITT-FALSE.
"""
import argparse
import re
from pathlib import Path

PRODUCT, SERIAL, PART, SWDL = (0x0714, 25), (0x0A0B, 14), (0x1EE0, 10), (0x1E60, 126)
BOOT_APPLICATION = "\x01XAB"     # the third byte is the boot mode; as the firmware itself writes it


def crc16(data):
    rem = 0xFFFF
    for byte in data:
        rem ^= byte << 8
        for _ in range(8):
            rem = ((rem << 1) ^ (0x1021 if rem >> 15 else 0)) & 0xFFFF
    return rem


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--product-id", default="334_NA_2014_0001_N_S_N")
    parser.add_argument("--serial", default="T00VM0000A0000", help="invented default")
    parser.add_argument("--part", default="00000000AA", help="8 digits and 2 letters; invented default")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    if not re.fullmatch(r"\w{3}_\w{2}_\w{4}_\w{4}_\w_\w_\w", args.product_id, re.A):
        parser.error("product id is not of the form 334_NA_2014_0001_N_S_N")
    fram = bytearray(8192)
    for (offset, size), text in ((PRODUCT, args.product_id), (SERIAL, args.serial), (PART, args.part),
                                 (SWDL, BOOT_APPLICATION)):
        data = text.encode("ascii")
        if len(data) > size:
            parser.error(f"{text!r} is longer than {size} characters")
        data = data.ljust(size, b"\0")
        fram[offset:offset + size + 2] = data + crc16(data).to_bytes(2, "little")
    args.out.write_bytes(fram)


if __name__ == "__main__":
    main()
