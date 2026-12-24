#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
"""Install a stock CMU150 update package on empty emulated flash chips.

usage: make_storage.py [--no-sandbox] QEMU PACKAGE_DIR OUTPUT_DIR
       make_storage.py [--no-sandbox] --region N QEMU PACKAGE_DIR STORAGE_DIR

PACKAGE_DIR is the unpacked update package (main_instructions.ini and its
directories). Nothing in it is changed. The result:

nor.img   8 MiB SPI NOR, partitions as built into the stock kernel. Written
          here: bootstrap, ibc1, ibc2 and fail-safe. What the package does not
          have stays erased: nv-config, config, jci-boot-diag, update.
nand.img  1 GiB raw NAND, 2048 blocks x 128 pages x (4096 + 224) bytes.
emmc.img  8 GiB eMMC. Partition 1 is /resources, partition 2 /data_persist;
          the scripts name both, their sizes are a guess.

FlashFX (NAND) and Reliance Nitro (all volumes) are proprietary formats that
only the stock drivers write. So the rest runs inside the emulator, in the
stock fail-safe system, with the stock programs:

1. The factory step that no update package has. FlashFX formats the blank NAND
   when its driver loads. /dev/ffx01 gets the partitions of the function
   relfs_init in the stock script /usr/bin/configure_flash.sh.
2. The instructions of the package, in its order: the Execute steps with their
   own scripts, and the files of the resources step.

Three things differ from an update in the car. For this one session the
fail-safe system starts a shell instead of its init, by a changed command line
in nor.img; the stock image is put back at the end. The instruction lists are
read by this script, as the stock reflash_app takes this kind of package only
from a running main system. The steps "gnss" and "vip" are left out: they
program two other chips (GNSS receiver, vehicle interface processor).

--region N makes a finished storage that was never started for writing into a
unit of another market: 1 Europe, 2 North America, 3 "4A", 4 China
and Taiwan, 5 Japan, as the setting com/jci/maz/cmu/Region of the firmware has
it. A package has one default for it, and the settings service refuses to
change it. But at the first start it copies the defaults to the data volume, and
uses that copy from then on. So the stock service runs once in the fail-safe
system, and there finds a defaults file with N in place of the package's value
(a bind mount for that moment). The system volume is mounted read only. How a
factory does it is not known.

The emulator runs in the sandbox of cage.sh, which needs bubblewrap: it has the
images and nothing else. --no-sandbox runs it with all rights of the caller.
"""
import atexit
import gzip
import io
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tarfile
import time
import zlib

NOR = {                                 # offset, size, files of the package
    "bootstrap": (0x000000, 0x10000, ["bootstrap/e0000000002.dat.gz"]),
    "ibc1": (0x020000, 0x20000, ["ibc1/00000000.dat.gz", "ibc1/00010000.dat.gz"]),
    "ibc2": (0x040000, 0x20000, ["ibc2/00000000.dat.gz"]),
    "fail-safe": (0x0E0000, 0x700000, ["fail-safe/00000000.dat.gz"]),
}
BOOT_SELECT = 0x10000                   # ff: main system, 00: fail-safe
STOCK_INIT = b"rdinit=/sbin/init ldb=sin0 quiet"
SHELL_INIT = b"rdinit=/bin/busybox ldb=sin0 sh "
NAND_SIZE = 2048 * 128 * (4096 + 224)
EMMC_SIZE = 8 << 30
PERSIST_SIZE = 2 << 30
OTHER_CHIPS = ("gnss", "vip")


def read(package, name):
    path = os.path.join(package, name)
    if os.path.exists(path + ".gz"):
        path += ".gz"
    with open(path, "rb") as f:
        data = f.read()
    return gzip.decompress(data) if path.endswith(".gz") else data


def instructions(package, name, section="Instructions"):
    """Yield the numbered lines of an instruction list as lists of fields."""
    text = read(package, name).decode()
    body = text.split(f"[{section}]")[1].split("\n[")[0]
    for line in body.splitlines():
        m = re.match(r"\s*\d+\s*=\s*(.*)", line)
        if m:
            yield [a or b for a, b in re.findall(r'"([^"]*)"|([^\s,"]+)', m[1])]


def usage(why=""):
    sys.exit(f"{why}\n\n{__doc__}".strip())


def write_nor(package, path, init):
    """New, or over the present one, which keeps its other partitions."""
    nor = bytearray(b"\xff" * (8 << 20))
    if init == STOCK_INIT:
        with open(path, "rb") as f:
            nor[:] = f.read()
    for part, (offset, size, names) in NOR.items():
        data = b"".join(read(package, n) for n in names)
        if part == "fail-safe":
            if data.count(STOCK_INIT) != 1:
                sys.exit("fail-safe: command line not found")
            data = data.replace(STOCK_INIT, init)
        if len(data) > size:
            sys.exit(f"{part}: {len(data)} bytes do not fit into {size}")
        nor[offset:offset + len(data)] = data
    nor[BOOT_SELECT] = 0xff if init == STOCK_INIT else 0
    with open(path, "wb") as f:
        f.write(nor)


def write_nand(path):
    block = b"\xff" * (1 << 20)
    with open(path, "wb") as f:
        for left in range(NAND_SIZE, 0, -len(block)):
            f.write(block[:left])


def partition_table(sizes):
    """An MBR for volumes of these sizes (in sectors), from sector 2048 on."""
    mbr, start = bytearray(512), 2048
    for i, size in enumerate(sizes):
        struct.pack_into("<B3sB3sII", mbr, 446 + 16 * i, 0, b"\xfe\xff\xff",
                         0x83, b"\xfe\xff\xff", start, size)
        start += size
    mbr[510:] = b"\x55\xaa"
    return mbr


def write_emmc(path):
    persist = PERSIST_SIZE // 512
    with open(path, "wb") as f:
        f.write(partition_table([EMMC_SIZE // 512 - 2048 - persist, persist]))
        f.truncate(EMMC_SIZE)


def add(tar, name, data=None, mode=0o755):
    info = tarfile.TarInfo(name.strip("/"))
    info.mode = mode
    if data is None:
        info.type = tarfile.DIRTYPE
        tar.addfile(info)
    else:
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))


def write_stick(package, path):
    """A USB disk with two archives as its partitions. Returns the steps."""
    steps = []
    with open(path, "wb") as disk, open(path + ".2", "w+b") as second:
        disk.seek(2048 * 512)
        step_tar = tarfile.open(fileobj=disk, mode="w")
        file_tar = tarfile.open(fileobj=second, mode="w")
        for kind, name, ini, *_ in instructions(package, "main_instructions.ini"):
            if kind == "ImageUpdate" or name in OTHER_CHIPS:
                continue                # NOR partitions are written directly
            script = []
            for verb, *args in instructions(package, f"{name}/{ini}"):
                if verb == "Copy" and kind == "Execute":
                    add(step_tar, f"{name}/{args[1]}",
                        read(package, f"{name}/{args[0]}"))
                elif verb == "Copy":
                    data = read(package, args[0])
                    if zlib.crc32(data) != int(args[3], 16):
                        sys.exit(f"{args[0]}: wrong checksum")
                    add(file_tar, args[1], data, int(args[2], 8))
                elif verb == "Create" and args[0].endswith("/"):
                    add(file_tar, args[0], None, int(args[1], 8))
                elif verb == "Execute":
                    script.append(args[0] + " || echo STEP FAILED")
                elif verb == "Remove":
                    script.append("rm -f /tmp/" + args[0])
                elif verb != "RemoveFolderContent":     # it is empty anyway
                    sys.exit(f"{name}: unknown instruction {verb}")
            if kind == "FileUpdate":
                script.append("tar xf /dev/sda2 -C /mnt || echo STEP FAILED")
            add(step_tar, f"{name}/run", "\n".join(script + [""]).encode())
            steps.append(name)
        step_tar.close()
        file_tar.close()
        sizes = [disk.tell() // 512 - 2048, second.tell() // 512]
        second.seek(0)
        shutil.copyfileobj(second, disk, 1 << 20)
        disk.seek(0)
        disk.write(partition_table(sizes))
    os.unlink(path + ".2")
    return steps


class Console:
    """The serial console of the emulated unit."""

    sandbox = True

    def __init__(self, qemu, out):
        self.log = open(os.path.join(out, "install.log"), "wb")
        self.sock, theirs = socket.socketpair()
        self.seen = b""
        # Guest time by instructions: the kernel sets its timer to "counter + n"
        # and does not check whether that has passed. When the host suspends the
        # emulator in between, the timer stands still until the counter wraps.
        command, cage = [], []
        program = shutil.which(qemu) or sys.exit(f"no emulator {qemu}")

        def path(name, at, how="--bind"):
            name = os.path.realpath(name)
            if not self.sandbox:
                return name.replace(",", ",,")
            cage.extend((how, name, at))
            return at

        for i, name in enumerate(("nor", "nand")):
            command += ["-drive", f"if=mtd,index={i},format=raw,file="
                        + path(f"{out}/{name}.img", f"/cmu/{name}.img")]
        command += ["-drive", "if=sd,index=0,format=raw,file="
                    + path(f"{out}/emmc.img", "/cmu/emmc.img")]
        if os.path.exists(f"{out}/stick.img"):
            command += ["-drive", "if=none,id=stick,format=raw,readonly=on,file="
                        + path(f"{out}/stick.img", "/cmu/stick.img", "--ro-bind"),
                        "-device", "usb-storage,bus=usb-bus.1,drive=stick"]
        command += ["-serial", "null", "-serial", "chardev:con",
                    "-chardev", f"socket,id=con,fd={theirs.fileno()}"]
        if self.sandbox:
            program = path(program, "/cmu/qemu-system-arm", "--ro-bind")
            here = os.path.dirname(os.path.realpath(__file__))
            cage = [here + "/cage.sh", "--keep-fd", str(theirs.fileno()), *cage, "--"]
        command = [*cage, program, "-M", "mazda-cmu", "-nic", "none", "-icount",
                   "shift=0", "-display", "none", "-monitor", "none", *command]
        self.vm = subprocess.Popen(command, pass_fds=[theirs.fileno()])
        atexit.register(self.vm.kill)
        signal.signal(signal.SIGTERM, lambda *_: sys.exit("stopped"))
        theirs.close()

    def pump(self, seconds):
        """Read what arrives. QEMU stops when nobody takes its output."""
        try:
            self.sock.settimeout(seconds)
            data = self.sock.recv(65536)
        except TimeoutError:
            return
        finally:
            self.sock.settimeout(60)
        self.log.write(data)
        self.log.flush()
        self.seen += data

    def expect(self, text, timeout=180):
        text, end = text.encode(), time.time() + timeout
        while text not in self.seen:
            if time.time() > end or self.vm.poll() is not None:
                sys.exit(f"no {text} on the console, see {self.log.name}")
            self.pump(0.5)
        found, self.seen = self.seen.split(text, 1)
        return found.decode("latin1")

    def send(self, line):
        for c in line + "\r":
            self.sock.sendall(c.encode())
            self.pump(0.02)

    def run(self, command, timeout=180):
        """The marker is typed in two parts, so that its echo differs."""
        self.send(command + "; echo DO''NE $?")
        out = self.expect("DONE ", timeout)
        if self.expect("\n").strip() != "0" or "STEP FAILED" in out:
            sys.exit(f"failed: {command}: see {self.log.name}")
        self.expect("/ # ")

    def close(self):
        self.vm.terminate()
        self.vm.wait()


def partition(con):
    con.send("fdisk /dev/ffx01")
    con.expect("(m for help): ")
    for number, size in (("1", "+500MB"), ("2", "+64M"), ("3", "+64M"), ("", "")):
        con.send("n")
        con.expect("(1-4)")
        con.send("p")
        if number:                      # fdisk takes the fourth by itself
            con.expect("(1-4): ")
            con.send(number)
        con.expect("): ")
        con.send("")
        con.expect("): ")
        con.send(size)
        con.expect("(m for help): ")
    con.send("w")
    con.expect("/ # ")


def start_shell(qemu, out):
    con = Console(qemu, out)
    con.expect("/ # ")
    con.run("/bin/busybox --install -s; mkdir -p /proc /sys /tmp /mnt")
    con.run("mount -t tmpfs none /dev && mount -t proc none /proc")
    con.run("mount -t sysfs none /sys; mount -t tmpfs none /tmp; mount -t tmpfs none /mnt")
    con.run("mknod /dev/null c 1 3; mknod /dev/console c 5 1; echo 1 > /proc/deferred_init")
    con.run("modprobe ffxblk; modprobe relfs; modprobe mmc_block; modprobe sd_mod; "
            "modprobe sdhci-platform; sleep 5; mdev -s")
    return con


def set_region(region, qemu, package, out):
    system, data = "/mnt/system", "/mnt/system/tmp/mnt/data"
    defaults = system + "/jci/settings/configurations/maz_cmu-root.xml"
    key = 'key="Region" data="S16" value='
    nor = os.path.join(out, "nor.img")
    with open(nor, "rb") as f:
        keep = f.read()

    def restore():
        with open(nor, "wb") as f:
            f.write(keep)

    atexit.register(restore)            # after the end of the emulator
    write_nor(package, nor, SHELL_INIT)
    con = start_shell(qemu, out)
    con.run(f"mkdir {system}; mount -t relfs -o ro /dev/ffx01p1 {system}")
    con.run(f"mount -t tmpfs none {system}/tmp; mount -t proc none {system}/proc; "
            f"mount --bind /dev {system}/dev; mkdir -p {data} {data}_persist")
    con.run(f"mount -t relfs /dev/ffx01p4 {data} && "
            f"mount -t relfs /dev/mmcblk0p2 {data}_persist")
    con.run(f"[ ! -e {data}/com/jci/cpp/settings ] || "
            "{ echo this unit has settings already; false; }")
    con.run(f"""sed 's/{key}"[0-9]*"/{key}"{region}"/' {defaults} > /tmp/r.xml; """
            f"""[ $(grep -c '{key}"{region}"' /tmp/r.xml) = 1 ]""")
    con.run(f"mount --bind /tmp/r.xml {defaults} && syslogd -O /dev/null")
    con.run('(sleep 5; echo "-m=getNode -P=1 -p=com/jci/maz/cmu/Region"; sleep 2; '
            'echo "-m=flush"; sleep 2; echo exit; sleep 1) | '
            f"chroot {system} /usr/bin/env LD_LIBRARY_PATH=/jci/lib:/lib:/usr/lib "
            "/jci/settings/settings --uri=server:// -c=true > /tmp/out 2>&1")
    con.run(f"ls {data}/com/jci/cpp/settings/*.bin")
    con.run(f"umount {defaults}; umount {data} && umount {data}_persist && sync")
    con.close()
    print("region", region)


def main():
    args = sys.argv[1:]
    region = None
    if args[:1] == ["--no-sandbox"]:
        Console.sandbox, args = False, args[1:]
    if args[:1] == ["--region"]:
        region, args = "".join(args[1:2]), args[2:]
        if region not in tuple("12345"):
            usage("--region: 1 to 5")
    if len(args) != 3:
        usage()
    qemu, package, out = args[0], args[1], os.path.abspath(args[2])
    if region:
        set_region(region, qemu, package, out)
        return
    os.makedirs(out, exist_ok=True)
    nor = os.path.join(out, "nor.img")
    write_nor(package, nor, SHELL_INIT)
    write_nand(os.path.join(out, "nand.img"))
    write_emmc(os.path.join(out, "emmc.img"))
    steps = write_stick(package, os.path.join(out, "stick.img"))
    print("images and archives written, starting the fail-safe system", flush=True)

    con = start_shell(qemu, out)
    partition(con)
    con.run("mdev -s; cat /proc/partitions")
    for volume in ("ffx01p1", "ffx01p2", "ffx01p3", "ffx01p4", "mmcblk0p1", "mmcblk0p2"):
        print("format", volume, flush=True)
        con.run(f"mkfs.relfs /dev/{volume} -NoConfirm", 1200)
    for i, name in enumerate(("resources", "data_persist"), 1):
        con.run(f"mkdir /mnt/{name}; mount -t relfs /dev/mmcblk0p{i} /mnt/{name}")
    con.run("mkdir /tmp/steps; tar xf /dev/sda1 -C /tmp/steps")
    con.run("export LD_LIBRARY_PATH=/jci/lib:/lib:/usr/lib")
    for step in steps:
        print("step", step, flush=True)
        con.run(f"cd /tmp && mv steps/{step}/* . && sh ./run > log 2>&1; "
                "grep -i 'error\\|fail' log; tail -n 5 log; cd /", 3600)
    con.run("umount /mnt/data_persist; umount /mnt/resources; mount; sync")
    con.run("rmmod relfs; rmmod reliance; rmmod relos; rmmod ffxblk")
    con.close()

    write_nor(package, nor, STOCK_INIT)
    os.unlink(os.path.join(out, "stick.img"))
    print("done")


if __name__ == "__main__":
    main()
