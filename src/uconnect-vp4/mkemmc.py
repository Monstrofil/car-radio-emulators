#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the eMMC image (qcow2) as an update would leave it.

Partitions and filesystems follow mmc.sh, destinations follow etc/manifest.lua and the
etc/*_postinstall.txt / *_preinstall.txt lists of the update package:

    t77     cells 0-1          read-disturb scratch
    t177    cells 2-10294      /fs/mmc0  app, speech_service, eq, dupd
    t178    cells 10295-14000  /fs/mmc1  apps ("xlets")
    t133    cells 14001-end    extended, holding
      t177.1  200 cells        /fs/mmc2
      t178.1  the rest         /fs/mmc3

A cell is 64 heads x 32 sectors = 1 MiB. Each filesystem is made only as large as its content
needs plus --slack; the partition around it keeps the real size, with the second superblock in its
last 4 KiB, where fs-qnx6.so looks for it.

The size of the card matters: antiReadDisturbService reads one sector every 86400 / (sectors / 365)
seconds, in integers. Above 15.04 GiB that is 0, and it reads without a pause.
"""
import argparse
import os
import struct
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

CELL = 2048                                     # sectors
CLUSTER = 65536
CARD = 15007 << 20                              # the Micron part; the SanDisk one is 15187 (mmc.sh)


def tree_size(p: Path) -> int:
    files = [os.path.join(d, f) for d, _, fs in os.walk(p) for f in fs]
    with ThreadPoolExecutor(32) as pool:        # a file at a time takes minutes on a Windows drive
        return sum(4096 + n for n in pool.map(os.path.getsize, files))


def apply_lists(files, mount):
    """[create] and [link] entries for one mount point. A fresh image has nothing to [remove]."""
    out, links, section = [], [], ""
    for f in files:
        for line in f.read_text(errors="replace").splitlines():
            line = line.strip()
            if not line or line[0] == "#":
                continue
            if line[0] == "[":
                section = line.strip("[] ").lower()
            elif section == "create" and line.startswith(mount + "/"):
                rel = line[len(mount):]
                out.append(f"[type=dir] {rel.rstrip('/')}" if rel.endswith("/") else f"{rel}={{\n}}")
            elif section == "link":
                src, dst = (x.strip().rstrip("/") for x in line.split(",", 1))
                if dst.startswith(mount + "/"):
                    links.append((src, dst[len(mount):]))
    targets = [dst for _, dst in links]
    for src, dst in links:                      # several links to one target: it is a folder
        out.append(f"[type=link] {dst + '/' + src.rsplit('/', 1)[1] if targets.count(dst) > 1 else dst}={src}")
    return out


def mkfs(args, tmp, name, trees, extra, slack_mb):
    size = sum(tree_size(p) for _, p in trees) + (slack_mb << 20)
    sectors = (size // 512 + 2047) & ~2047
    build = tmp / f"{name}.bld"
    lines = [f"[num_sectors={sectors}]", "[uid=0 gid=0 dperms=0775 perms=0775]"]
    lines += [f"{dst}={src}" for dst, src in trees] + extra
    build.write_text("\n".join(lines) + "\n")
    img = tmp / f"{name}.img"
    env = dict(os.environ, QNX_HOST=str(args.sdk / "host/linux/x86"),
               QNX_TARGET=str(args.sdk / "target/qnx6"), LD_LIBRARY_PATH=str(args.host_libs))
    subprocess.run([args.sdk / "host/linux/x86/usr/bin/mkqnx6fsimg", build, img], env=env, check=True,
                   cwd="/", stdout=subprocess.DEVNULL)
    print(f"{name}: {img.stat().st_size >> 20} MiB")
    return img


def entry(kind, start, count, active=False):
    return struct.pack("<B3sB3sII", 0x80 if active else 0, b"\xfe\xff\xff", kind, b"\xfe\xff\xff",
                       start, count)


def sector(*entries):
    return b"".join(entries).ljust(64, b"\0").rjust(510, b"\0") + b"\x55\xaa"


class Qcow2:
    """Just enough qcow2: append non-zero clusters, then write the tables."""

    def __init__(self, path, size):
        self.f, self.size, self.map, self.next = open(path, "wb"), size, {}, 1

    def alloc(self, data):
        self.f.seek(self.next * CLUSTER)
        self.f.write(data.ljust(CLUSTER, b"\0"))
        self.next += 1
        return (self.next - 1) * CLUSTER

    def put(self, offset, data):
        assert offset % CLUSTER == 0
        zero = bytes(CLUSTER)
        for i in range(0, len(data), CLUSTER):
            c = data[i:i + CLUSTER].ljust(CLUSTER, b"\0")
            if c != zero:
                self.map[(offset + i) // CLUSTER] = self.alloc(c)

    def put_file(self, offset, path):
        with open(path, "rb") as src:
            while data := src.read(64 * CLUSTER):
                self.put(offset, data)
                offset += len(data)

    def close(self):
        per = CLUSTER // 8
        l1 = [0] * -(-self.size // (CLUSTER * per))
        for i in range(len(l1)):
            t = [self.map.get(i * per + j, 0) for j in range(per)]
            if any(t):
                l1[i] = self.alloc(struct.pack(f">{per}Q", *(x | 1 << 63 if x else 0 for x in t))) | 1 << 63
        l1_off = self.alloc(struct.pack(f">{len(l1)}Q", *l1))
        per_block = CLUSTER // 2
        total, blocks = self.next + 1, 1
        while (total + blocks) > blocks * per_block:
            blocks += 1
        total += blocks
        refs = [self.alloc(b"".join(b"\0\1" if i * per_block + j < total else b"\0\0"
                                    for j in range(per_block))) for i in range(blocks)]
        ref_table = self.alloc(struct.pack(f">{blocks}Q", *refs))
        assert self.next == total
        self.f.seek(0)
        self.f.write(struct.pack(">4sIQIIQIIQQIIQ", b"QFI\xfb", 2, 0, 0, 16, self.size, 0, len(l1),
                                 l1_off, ref_table, 1, 0, 0))
        self.f.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--update", type=Path, required=True, help="folder with the unpacked primary/ and secondary/")
    ap.add_argument("--sdk", type=Path, required=True, help="QNX SDK with host/linux/x86/usr/bin/mkqnx6fsimg")
    ap.add_argument("--host-libs", type=Path, required=True, help="32-bit libraries for that tool")
    ap.add_argument("--hmi", default="hmi_rov", help="HMI linked as app/share/hmi (hmi_rov, hmi_ru)")
    ap.add_argument("--slack", type=int, default=256, metavar="MB", help="free space on mmc0 and mmc1")
    ap.add_argument("--no-speech", action="store_true", help="leave out speech data (330 MB)")
    ap.add_argument("--overlay", type=Path, action="append", default=[], metavar="DIR",
                    help="add or replace files: DIR/mmc0/..., DIR/mmc1/... (may be repeated)")
    ap.add_argument("out", type=Path)
    args = ap.parse_args()
    for a in ("update", "sdk", "host_libs", "out"):
        setattr(args, a, getattr(args, a).resolve())
    args.overlay = [d.resolve(strict=True) for d in args.overlay]
    pri, sec = args.update / "primary", args.update / "secondary"
    share, lists = pri / "usr/share", [pri / "etc/system_mmc_postinstall.txt", sec / "etc/speech_mmc_preinstall.txt",
                                       sec / "etc/xlets_mmc1_preinstall.txt"]
    assert (share / "MMC_IFS_EXTENSION/share" / args.hmi).is_dir(), f"no HMI {args.hmi}"

    mmc0 = [("/app", share / "MMC_IFS_EXTENSION"), ("/eq", share / "EQ"), ("/dupd", share / "OTA")]
    if not args.no_speech:
        mmc0.append(("/speech_service", sec / "usr/share/SPEECH"))
    link = [f"[type=link] /app/share/hmi=/fs/mmc0/app/share/{args.hmi}"]
    out = Qcow2(args.out.with_suffix(".part"), CARD)
    cells = CARD // 512 // CELL
    ext = 14001 * CELL
    ota = ext + 200 * CELL
    out.put(0, sector(entry(77, 32, 2 * CELL - 32), entry(177, 2 * CELL, 10293 * CELL, True),
                      entry(178, 10295 * CELL, 3706 * CELL), entry(133, ext, (cells - 14001) * CELL)))
    out.put(ext * 512, sector(entry(177, CELL, 199 * CELL), entry(133, 200 * CELL, (cells - 14201) * CELL)))
    out.put(ota * 512, sector(entry(178, CELL, (cells - 14202) * CELL)))
    with tempfile.TemporaryDirectory(dir=args.out.parent) as t:
        for name, start, end, trees, extra, slack in (
                ("mmc0", 2 * CELL, 10295 * CELL, mmc0, link + apply_lists(lists, "/fs/mmc0"), args.slack),
                ("mmc1", 10295 * CELL, ext, [("/", sec / "usr/share/XLETS/base")],
                 apply_lists(lists, "/fs/mmc1"), args.slack),
                ("mmc2", ext + CELL, ota, [], [], 64),
                ("mmc3", ota + CELL, cells * CELL, [], [], 128)):
            trees = trees + [("/", d / name) for d in args.overlay if (d / name).is_dir()]
            img = mkfs(args, Path(t), name, trees, extra, slack)
            out.put_file(start * 512, img)
            with open(img, "rb") as f:
                f.seek(-4096, os.SEEK_END)
                second = f.read(4096)
            assert second[:4] == b"\x22\x11\x19\x68"
            out.put(end * 512 - CLUSTER, second.rjust(CLUSTER, b"\0"))
            img.unlink()
    out.close()
    args.out.with_suffix(".part").replace(args.out)


if __name__ == "__main__":
    main()
