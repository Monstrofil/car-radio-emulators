#!/usr/bin/env python3
"""Build the image of the NBT EVO's serial NOR flash from the stock loader.

    mknor.py OMAP_IPL_FLASH OUTPUT

OMAP_IPL_FLASH is the record "omapIpl_Flash" of the boot loader package: 768 KiB
that the stock tools write to the start of the flash, with three copies of the
first loader. It goes in unchanged; the rest is erased flash (0xff). That the
flash has 16 MiB is not known from the package but chosen here: the loader needs
only the first 768 KiB.
"""
import argparse
import os
import sys

FLASH = 16 << 20
COPIES = (0x00000, 0x40000, 0x80000)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('loader')
    parser.add_argument('output')
    args = parser.parse_args()
    with open(args.loader, 'rb') as f:
        data = f.read()
    if len(data) != 0xc0000:
        sys.exit('%s has not the size of omapIpl_Flash' % args.loader)
    for copy in COPIES:
        if data[copy + 0x1e0:copy + 0x1e8] != b'ipl-o543':
            sys.exit('no loader at %#x' % copy)
    if os.path.exists(args.output) and os.path.samefile(args.loader, args.output):
        sys.exit('the output would replace the loader')
    with open(args.output, 'wb') as f:
        f.write(data.ljust(FLASH, b'\xff'))


if __name__ == '__main__':
    main()
