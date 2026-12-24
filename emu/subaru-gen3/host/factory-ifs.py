#!/usr/bin/env python3
"""Make the image of the factory bench: stock boot IFS, one script replaced.

factory-ifs.py STOCK_IFS OUTPUT [VEHICLE]

A unit leaves the factory with a partitioned eMMC; the image that does this is
not in the update package. This stands in for it and is never installed. Only
/bin/boot.sh differs. The new one runs the firmware's own /bin/init.sh, which
partitions and formats, and leaves the flag that the firmware's own
/bin/startUpdate.sh leaves to ask for an update from USB. It also stores the
two things without which the installer stops, and which in the car only an
installed system has written: the vehicle code, one of those in the installer's
rh850Config.json, and the installed version with its market and variant. The
version is a placeholder, lower than any release; the installer compares it to
refuse older packages and packages for another market.
"""
import ctypes
import ctypes.util
import importlib.util
import os
import struct
import sys

SCRIPT = b"""echo "factory bench: partitioning"
/bin/init.sh
waitfor /dev/emmc0t177.1 10
mount -t qnx6 /dev/emmc0t177.1 /fs/data
mkdir -p /fs/data/pps/platform
echo "@VehicleInfo\nvehicleType::VEHICLE" > /fs/data/pps/platform/VehicleInfo
echo "Rel_A2.00.00.00\nRel_A2.00.00.00_NAFTA_HIGH" > /fs/data/.curr_version
echo -n "USB Mode" > /fs/data/update_mode
sync
umount /fs/data
sync
echo "factory bench: done"
"""

_spec = importlib.util.spec_from_file_location(
    "ifs_shell", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              "../../vp4r/ifs-shell.py"))
ifs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ifs)

STARTUP_SIZE, STORED_SIZE, IMAGEFS_SIZE = 0x20, 0x24, 0x2c      # in the header
COMPRESS_MASK, COMPRESS_LZO = 0x1c, 0x08


def lzo(data, room=0x40000):
    lib = ctypes.CDLL(ctypes.util.find_library("lzo2"))
    out, size = ctypes.create_string_buffer(room), ctypes.c_ulong(room)
    if lib.lzo1x_decompress_safe(data, ctypes.c_ulong(len(data)), out,
                                 ctypes.byref(size), None):
        sys.exit("bad LZO data in the boot image")
    return out.raw[:size.value]


def unpack(data):
    if struct.unpack_from("<I", data)[0] != ifs.STARTUP_MAGIC:
        sys.exit("no QNX startup header")
    if data[6] & COMPRESS_MASK != COMPRESS_LZO:
        sys.exit("expected an LZO image")
    pos = struct.unpack_from("<I", data, STARTUP_SIZE)[0]
    startup, image = bytearray(data[:pos]), bytearray()
    while size := struct.unpack_from(">H", data, pos)[0]:
        image += lzo(data[pos + 2:pos + 2 + size])
        pos += 2 + size
    if len(image) != struct.unpack_from("<I", data, IMAGEFS_SIZE)[0]:
        sys.exit("unexpected size of the image")
    return startup, image


def replace(image, name, content):
    """Overwrite a file; it may grow into the gap before the next one."""
    base = image.index(b"imagefs")
    dir_size, dir_offset = struct.unpack_from("<II", image, base + 12)
    pos, files, found = base + dir_offset, [], None
    while (size := struct.unpack_from("<H", image, pos)[0]):
        mode = struct.unpack_from("<I", image, pos + 8)[0]
        if mode & 0o170000 == 0o100000:
            start = struct.unpack_from("<I", image, pos + 24)[0]
            files.append(start)
            if image[pos + 32:pos + size].split(b"\0")[0] == name:
                found = pos, start
        pos += size
        if pos >= base + dir_size:
            break
    if not found:
        sys.exit("%r is not in the image" % name)
    entry, start = found
    room = min(x for x in files if x > start) - start
    if len(content) > room:
        sys.exit("the script is too long")
    image[base + start:base + start + room] = content.ljust(room, b"\0")
    struct.pack_into("<I", image, entry + 28, len(content))


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit(__doc__)
    vehicle = sys.argv[3] if len(sys.argv) == 4 else "BC7"
    with open(sys.argv[1], "rb") as f:
        startup, image = unpack(f.read())
    if ifs.word_sum(startup) or ifs.word_sum(image[image.index(b"imagefs"):]):
        sys.exit("checksum mismatch in the source image")
    replace(image, b"bin/boot.sh", SCRIPT.replace(b"VEHICLE", vehicle.encode()))
    ifs.fix_checksum(image, image.index(b"imagefs"), len(image))
    startup[6] &= ~COMPRESS_MASK & 0xff
    struct.pack_into("<I", startup, STORED_SIZE, len(startup) + len(image))
    ifs.fix_checksum(startup, 0, len(startup))
    with open(sys.argv[2], "wb") as f:
        f.write(startup + image)


if __name__ == "__main__":
    main()
