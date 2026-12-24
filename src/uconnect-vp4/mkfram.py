#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the FRAM image (8 KiB) of a CMC radio with the data the factory programs.

  mkfram.py [--product-id 334_NA_2014_0001_N_S_N] [--serial ...] [--part ...] OUT

Without a product id `variant export` in boot.sh fails, and hmiGateway then crashes on the missing
variables, so that the HMI stays at "Loading...". Fields of the id (cmc/variant.lua): model (333 = VP3;
334, 944, 524, MP4 = VP4), market (NA, EU = ECE, RW = ROW, JP ...), model year, revision, E = built-in
modem, S = SiriusXM or D = DAB, T = TMC Pro.

--ports is what the radio has stored from the car's CAN configuration message about the sockets in the
console: 0 none, 1 AUX, 2 AUX and USB, 3 AUX, USB and SD, 4 AUX and two USB, 5 AUX, two USB and SD.
Without USB there cmcManager has no place for a stick, and Media never offers one, though it is mounted
and indexed.

--dest is the destination code (key DEST), which the car sends too: 2 USA (what the radio assumes if nothing is
stored). The tuner needs it to agree with the market of the product id: 334_EU_2014_0001_N_N_N goes with a European
code such as 7 (Germany), and a NA radio with a European code never starts its tuner driver (Tuner/main.lua).

--cabin is the number of the car's sound tuning (key CABIN_EQ), which the car sends as well: /fs/mmc0/eq/11/ has a file
for each, named by the hexadecimal number. Without it the radio uses a flat curve that has no tables for bass, middle
and treble, so those settings change nothing. 83 (0x53) is one of the numbers in use; the car it belongs to is not known.

All else stays blank, among it the touch calibration and the rest of the vehicle
configuration, for which persistency_mgr then takes the defaults in pmem_keyvalue.ini.
Offsets are from fram.conf; a field is followed by its CRC-16/CCITT-FALSE.
"""
import argparse
import re
from pathlib import Path

PRODUCT, SERIAL, PART, SWDL = (0x0714, 25), (0x0A0B, 14), (0x1EE0, 10), (0x1E60, 126)
# Blocks of persistency_mgr: offset, size, and the first bit of the block's keys in PM_validity
VEHCFG, MISC1, PMCFGVER = (0x07D9, 140, 33 * 8), (0x086F, 206, 57 * 8), (0x1CBF, 4, 107 * 8)
# A bit is set for a key that was never stored. Two copies, each with a counter before the bits
VALIDITY, VALIDITY_KEYS = (0x1CC5, 200), 1328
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
    parser.add_argument("--ports", type=int, default=3, choices=range(6), help="sockets in the car (3)")
    parser.add_argument("--dest", type=int, choices=range(255), metavar="CODE", help="destination code (not stored)")
    parser.add_argument("--cabin", type=lambda s: int(s, 0), choices=range(255), metavar="NUMBER",
                        help="sound tuning (not stored)")
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    if not re.fullmatch(r"\w{3}_\w{2}_\w{4}_\w{4}_\w_\w_\w", args.product_id, re.A):
        parser.error("product id is not of the form 334_NA_2014_0001_N_S_N")
    fram = bytearray(8192)

    def store(offset, data):
        fram[offset:offset + len(data) + 2] = data + crc16(data).to_bytes(2, "little")

    for (offset, size), text in ((PRODUCT, args.product_id), (SERIAL, args.serial), (PART, args.part),
                                 (SWDL, BOOT_APPLICATION)):
        data = text.encode("ascii")
        if len(data) > size:
            parser.error(f"{text!r} is longer than {size} characters")
        store(offset, data.ljust(size, b"\0"))

    unset = (1 << VALIDITY_KEYS) - 1
    for (offset, size, first), keys in (
            (PMCFGVER, [(0, 0, ord("1"))]),     # layout version; if it differs, all is reset
            (VEHCFG, [(47, 47, args.ports),     # VC_EXT_PORT_TYPE, read for products 524 and MP4
                      (101, 103, 29)]           # VC_VEH_LINE, its default; boot.sh reads the byte itself
             + ([] if args.dest is None else [(2, 2, args.dest)])     # DEST
             + ([] if args.cabin is None else [(1, 1, args.cabin)])),     # CABIN_EQ
            (MISC1, [(63, 95, args.ports)])):   # ExternalPortType, read for products 333, 334 and 944
        data = bytearray(size)
        for key, position, value in keys:
            data[position] = value
            unset &= ~(1 << (first + key))
        store(offset, bytes(data))
    offset, size = VALIDITY
    for counter in (1, 2):
        store(offset, counter.to_bytes(2, "little") + unset.to_bytes(size, "little"))
        offset += size + 4
    args.out.write_bytes(fram)


if __name__ == "__main__":
    main()
