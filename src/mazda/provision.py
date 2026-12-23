#!/usr/bin/python3 -I
"""Factory step for a blank unit: the partition table on the FlashFX disk.

usage: provision.py QEMU STORAGE_DIR

The update package expects a unit that left the factory: /dev/ffx01 (the NAND
behind FlashFX) is partitioned and its volumes exist. This script starts the
stock fail-safe system with a shell on the serial console (nor.img must be
made with "make_storage.py --factory") and types there what the function
relfs_init in the stock script /usr/bin/configure_flash.sh does: the same
fdisk answers, then mkfs.relfs. All programs are the stock ones; FlashFX
formats the blank NAND itself when its driver loads.
"""
import os
import socket
import subprocess
import sys
import time

if len(sys.argv) != 3:
    sys.exit(__doc__)
qemu, storage = sys.argv[1], os.path.abspath(sys.argv[2])
log = open(os.path.join(storage, "provision.log"), "wb")
ours, theirs = socket.socketpair()
vm = subprocess.Popen(
    [qemu, "-M", "mazda-cmu", "-display", "none", "-monitor", "none",
     "-drive", f"if=mtd,index=0,format=raw,file={storage}/nor.img",
     "-drive", f"if=mtd,index=1,format=raw,file={storage}/nand.img",
     "-drive", f"if=sd,index=0,format=raw,file={storage}/emmc.img",
     "-serial", "null", "-chardev", f"socket,id=con,fd={theirs.fileno()}",
     "-serial", "chardev:con"], pass_fds=[theirs.fileno()])
theirs.close()
ours.settimeout(0.2)
seen = b""


def expect(text, timeout=120):
    global seen
    end = time.time() + timeout
    while text.encode() not in seen:
        if time.time() > end or vm.poll() is not None:
            vm.kill()
            sys.exit(f"provision: no '{text}' on the console")
        try:
            data = ours.recv(4096)
        except TimeoutError:
            continue
        log.write(data)
        log.flush()
        seen += data
    seen = seen[seen.index(text.encode()) + len(text):]


def send(line):
    for c in line + "\r":
        ours.sendall(c.encode())
        time.sleep(0.02)


def run(command):
    """Run a command; the marker is typed in two parts, so its echo differs."""
    send(command + "; echo DO''NE $?")
    expect("DONE ")
    expect("0\r\n")                    # anything else ends in a timeout
    expect("/ # ")


expect("/ # ")
run("/bin/busybox --install -s; mkdir /proc /sys /tmp")
run("mount -t tmpfs none /dev && mount -t proc none /proc")
run("mount -t sysfs none /sys; mknod /dev/null c 1 3; mknod /dev/console c 5 1")
run("echo 1 > /proc/deferred_init; modprobe ffxblk; modprobe relfs; mdev -s")
send("fdisk /dev/ffx01")
expect("(m for help): ")
for number, size in (("1", "+500MB"), ("2", "+64M"), ("3", "+64M"), ("", "")):
    send("n")
    expect("(1-4)")
    send("p")
    if number:                          # fdisk picks the fourth by itself
        expect("(1-4): ")
        send(number)
    expect("): ")
    send("")
    expect("): ")
    send(size)
    expect("(m for help): ")
send("p")
expect("(m for help): ")
send("w")
expect("/ # ")
run("mdev -s; cat /proc/partitions")
for number in range(1, 5):
    run(f"mkfs.relfs /dev/ffx01p{number} -NoConfirm")
run("sync; rmmod relfs; rmmod reliance; rmmod relos; rmmod ffxblk")
vm.terminate()
vm.wait()
print("provision: done, console in", log.name)
