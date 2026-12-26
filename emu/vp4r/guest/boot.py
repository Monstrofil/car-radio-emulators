#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Runs in the sandbox that vp4r-vm sets up: prepare the disks and start QEMU.

Disk stack: dump (read-only) <- cache.qcow2 (copy-on-read, only a speed-up)
<- state.qcow2 (everything the guest writes).

--resume starts from a VM snapshot of a booted system instead: its RAM and
device state, plus its own disk on top of the same cache. It is made on first
use, and again when QEMU, the machine, the options or the dump change.
"""
import argparse
import errno
import fcntl
import glob
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import threading
import time

import bt_boot
import scanout_test

IMAGE = "/dump/emmc_sd1.img"
CACHE = "/disks/cache.qcow2"
STATE = "/disks/state.qcow2"
DUMP_ID = "/disks/dump.id"
SNAPSHOTS = "/disks/snapshot"       # plus "-shell": one of each kind
SHELL_IFS = "/tmp/shell.ifs"
UNIT_IDENTITY = "/unit/die-id"
FUSES = "/tmp/fuses"
SECURE_KEY = "/disks/secure.key"   # the VM's own, kept with its disks
CONSOLE = "/tmp/console"
RH850_UART = "/tmp/rh850-uart"
RH850_SPI = "/tmp/rh850-spi"
RH850_PANEL = "/tmp/rh850-panel"
RH850_CONTROL = "/tmp/rh850-control"    # for drive.py
# the devices with a console: the radio's screen, and that with the front panel
SCREEN, PANEL = "screen", "panel"
INPUT_QMP = "/tmp/input-qmp"      # for tap.py and panel.py, while `run` runs
DISK_SIZE = "32G"           # the emulated eMMC needs a power of two
# --net: a USB Ethernet adapter on the first controller, behind QEMU user
# networking. The address is the one the vp4r layer of the dump gives ax0.
GUEST_IP = "192.168.2.8"
HOST_IP = "192.168.2.2"
# The network is the host's, so only 127.0.0.1 is bound.
FORWARD_PORT = int(os.environ.get("VP4R_VM_SSH_PORT") or 2222)
# --android-auto: the telephone in the first of the car's two USB sockets, which
# is port 3 of the car's hub (/pas/scfg/media_ports*.cfg, all car lines), and
# where the program that plays the app gets its data. 18d1 is Google's number:
# the firmware asks all makers' telephones the same.
PHONE_SOCKET = "/cable/usb"
PHONE = ["-device", "vp4r-media-hub,bus=usb-bus.0,port=1,ports=4",
         "-chardev", "socket,id=phone,server=on,wait=off,path=" + PHONE_SOCKET,
         "-device", "accessory-phone,id=telephone,bus=usb-bus.0,port=1.3,"
                    "vendorid=0x18d1,chardev=phone"]
TELEPHONE = "/machine/peripheral/telephone"     # for drive.py
MICROPHONE_FILE = "/mic/sound.wav"      # where vp4r-vm puts the file of --mic
# to the second request of this run: a resumed guest may still answer an old one
HEARTBEAT_ANSWER = r"heartbeat answered \(\d+ of (?!1\))[1-9]"
SETTLE_TIME = 30            # QEMU must survive this long after the last stage

# --display: the machine's screen, the board-info word that goes with it, and the
# marker file that the start script looks for. No program of the firmware makes
# such a file, so those screens need --shell. See docs/displays.md
DISPLAYS = {
    "built-in": (None, None, None),
    "external-10": ("external-10", "0x02000002", None),
    "external-12": ("external-12", "0x02000002", None),
    "mobis": ("mobis", "0x02030002", "MOBISDISP"),
    "melco": ("melco", "0x02030002", "MELCODISP"),
}

# console output that proves each stage, in boot order
MILESTONES = [
    ("QNX startup", r"board_info = 0x"),
    ("kernel and boot script", r"Welcome to QNX Neutrino"),
    ("eMMC root mounted", r"mount success for partition:/dev/sd1t177\.1\b"),
    ("startup script", r"System Manager Boot Mode : 0"),
    ("system manager launched", r"\*\*\* Launch System Manager \*\*\*"),
]


def dump_identity():
    stat = os.stat(IMAGE)
    return "%d %d" % (stat.st_size, stat.st_mtime_ns)


def create_overlay(path):
    subprocess.check_call(["qemu-img", "create", "-q", "-f", "qcow2",
                           path, DISK_SIZE])


def create_disks():
    identity = dump_identity()
    if os.path.exists(DUMP_ID) and open(DUMP_ID).read() != identity:
        # cached blocks and guest writes belong to the old image
        print("vp4r-vm: the dump changed, forgetting the disks of the old one",
              file=sys.stderr)
        for path in (CACHE, STATE):
            if os.path.exists(path):
                os.remove(path)
    with open(DUMP_ID, "w") as f:
        f.write(identity)
    if not os.path.exists(CACHE):
        subprocess.check_call(["qemu-img", "create", "-q", "-f", "qcow2", "-F",
                               "raw", "-b", IMAGE, CACHE, DISK_SIZE])
    if not os.path.exists(STATE):
        create_overlay(STATE)


def unit_fuses():
    """The chip identity of the dumped unit, in the machine's notation.

    The file is written by the unit bootstrap: DIE_ID=<5 words>, MAC=<16 digits>.
    """
    try:
        with open(UNIT_IDENTITY) as f:
            fields = dict(line.strip().split("=", 1) for line in f if "=" in line)
    except FileNotFoundError:
        print("vp4r-vm: no die-id for this dump: the chip identity reads as zero", file=sys.stderr, flush=True)
        return None
    mac = fields["MAC"]
    return ":".join(fields["DIE_ID"].split() + [mac[:8], mac[8:]])


def patience(command):
    """Seconds after which a start counts as failed. With the host's clock the
    firmware itself has given up by then; else the host may just be slow."""
    return 1500 if "-icount" in command else 420


def secure_key():
    """Create the keys of the secure world stand-in on first use."""
    if not os.path.exists(SECURE_KEY):
        with open(os.open(SECURE_KEY, os.O_WRONLY | os.O_CREAT, 0o600), "wb") as f:
            f.write(os.urandom(64))
    return SECURE_KEY


def fresh_secrets():
    """Forget the VM's keys and all that was written with them.

    The key, state.qcow2 and the snapshots go together: domain key files that
    the guest wrote are useless without the key. The caller holds the VM's lock,
    and the sandbox shows only the disks of this VM name and dump; the dump is
    read-only. The next boot is a first boot with other keys. The guest still
    finds the radio's own key files, from the dump, and still cannot read them.
    """
    removed = []
    for path in (SECURE_KEY, STATE):
        if os.path.exists(path):
            os.remove(path)
            removed.append(path)
    for path in (SNAPSHOTS, SNAPSHOTS + "-shell"):
        if os.path.isdir(path):
            shutil.rmtree(path)
            removed.append(path)
    print("vp4r-vm: removed %s"
          % (", ".join(map(os.path.basename, removed)) or "nothing"), flush=True)


def qemu_command(args, disk=STATE, discard=False):
    machine = "vp4r"
    screen, board_info, marker = DISPLAYS[args.display]
    if screen:
        machine += ",screen=" + screen
    if args.board_info or board_info:
        machine += ",board-info=" + (args.board_info or board_info)
    if args.boot_mode:
        machine += ",boot-mode=%d" % args.boot_mode
    machine += ",secure-key=" + secure_key()
    fuses = unit_fuses()
    if fuses:                       # a file: others see the command line in ps
        with open(os.open(FUSES, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600),
                  "w") as f:
            f.write(fuses)
        machine += ",fuses=" + FUSES
    if args.audio:
        os.makedirs("/work/audio", exist_ok=True)
        machine += ",audio=/work/audio"
    if args.mic:
        machine += ",microphone=" + MICROPHONE_FILE
    command = [
        "qemu-system-arm", "-M", machine, "-display", "none",
        # else QEMU makes a user network that reaches the outside. Nothing is
        # connected to it, but only as long as no network card is added
        "-nic", "none",
        "-blockdev", "driver=qcow2,node-name=cache,file.driver=file,"
                     "file.filename=" + CACHE,
        "-blockdev", "driver=copy-on-read,node-name=dump,file=cache",
        "-drive", "if=sd,driver=qcow2,file.driver=file,file.filename=%s,"
                  "backing=dump,snapshot=%s"
                  % (disk, "on" if discard else "off"),
        "-d", "unimp,guest_errors", "-D", "/work/devices.log",
        "-global", "saf775x.air=" + args.air,
    ]
    if args.clock == "counted" and "-icount" not in args.qemu_args:
        # 2 ns for each instruction: however slow the host is, the firmware does
        # not find its programs too slow and give up on them
        command += ["-icount", "shift=1"]
    if args.shell:
        subprocess.check_call([sys.executable,
                               os.path.join(os.path.dirname(__file__), "..",
                                            "ifs-shell.py"), IMAGE, SHELL_IFS]
                              + (["--marker", marker] if marker else []))
        command += ["-kernel", SHELL_IFS]
    if args.net:
        # restrict: the guest carries a unit's identity, it gets no way out
        command += [
            "-netdev", "user,id=net,restrict=on,net=%s/24,host=%s,"
                       "hostfwd=tcp:127.0.0.1:%d-%s:22"
                       % (GUEST_IP, HOST_IP, FORWARD_PORT, GUEST_IP),
            # port 1 is for the car's hub, see PHONE
            "-device", "usb-asix,netdev=net,bus=usb-bus.0,port=2"]
    if args.android_auto:
        command += PHONE
    if args.gdb:
        command += ["-gdb", "tcp:127.0.0.1:1234"]
    if args.sdl:
        # a touch screen has no pointer of its own to show
        command[command.index("-display") + 1] = (
            "sdl,show-cursor=on,device=" + (SCREEN if args.no_panel else PANEL))
        os.environ.setdefault("SDL_RENDER_SCALE_QUALITY", "linear")
    if args.vnc:
        # the network is the host's: the display stays on this machine
        port = int(os.environ.get("VP4R_VM_VNC_PORT", "5900"))
        # -L: the VNC server reads its keymap from the QEMU source tree
        command += ["-L", "/src/pc-bios",
                    "-vnc", "127.0.0.1:%d%s" % (port - 5900, ",display=" + PANEL
                                                if args.panel else "")]
    if os.environ.get("VP4R_SGX_CAPTURE") == "1":
        # keep the GPU's command streams for study; they hold firmware content
        os.makedirs("/work/sgx-capture", exist_ok=True)
        os.environ["VP4R_SGX_CAPTURE"] = "/work/sgx-capture"
    return command + args.qemu_args


def ssh_banner():
    try:
        with socket.create_connection(("127.0.0.1", FORWARD_PORT), 5) as tcp:
            tcp.settimeout(5)
            return tcp.recv(64).startswith(b"SSH-")
    except OSError:
        return False


def start_companions(rh850_options):
    """Start the chips that run outside QEMU; return the QEMU arguments for them.

    The arguments go after the console: it is the first -serial (UART3). UART1
    and 2 stay open, UART4 is wired to the RH850.
    """
    # the RH850 must listen before QEMU connects
    rh850 = subprocess.Popen(
        [sys.executable, os.path.join(os.path.dirname(__file__), "rh850.py"),
         "--uart", RH850_UART, "--spi", RH850_SPI, "--log", "/work/rh850.log",
         "--panel", RH850_PANEL, "--control", RH850_CONTROL] + rh850_options,
        stdout=subprocess.PIPE, text=True)
    if rh850.stdout.readline().strip() != "ready":
        sys.exit("the virtual RH850 did not start")
    return bt_boot.start() + [
        "-machine", "rh850=rh850spi,panel=rh850panel",
        "-chardev", "socket,id=rh850spi,path=" + RH850_SPI,
        "-chardev", "socket,id=rh850uart,path=" + RH850_UART,
        "-chardev", "socket,id=rh850panel,path=" + RH850_PANEL,
        "-serial", "null", "-serial", "null", "-serial", "chardev:rh850uart"]


def connect(path):
    """Connect to a unix socket that QEMU is about to create."""
    sock = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try:
            sock.connect(path)
            return sock
        except OSError:
            time.sleep(0.1)
    sys.exit("vp4r-vm: QEMU did not open " + path)


def collect(console):
    """Read the console in the background and return the growing output.

    The guest writes single characters, and an unread socket holds only a few
    hundred of them. Then QEMU, and the whole guest with it, waits.
    """
    output = bytearray()

    def read():
        try:
            while data := console.recv(65536):
                output.extend(data)
        except ConnectionResetError:        # QEMU was killed
            pass

    threading.Thread(target=read, daemon=True).start()
    return output


class Qmp:
    def __init__(self, path):
        self.lines = connect(path).makefile("rw")
        self.lines.readline()                       # greeting
        self("qmp_capabilities")

    def __call__(self, command, **arguments):
        self.lines.write(json.dumps({"execute": command,
                                     "arguments": arguments}) + "\n")
        self.lines.flush()
        while True:
            reply = json.loads(self.lines.readline())
            if "return" in reply:
                return reply["return"]
            if "error" in reply:
                sys.exit("vp4r-vm: %s: %s" % (command, reply["error"]["desc"]))


def snapshot_key(command, *options):
    """Changes with everything a saved machine state depends on."""
    digest = hashlib.sha256()
    files = [shutil.which(command[0]), __file__]
    files += sorted(glob.glob(os.path.dirname(__file__) + "/*.py"))
    files += [path for path in (FUSES, UNIT_IDENTITY) if os.path.exists(path)]
    if "-kernel" in command:
        files.append(SHELL_IFS)
    for path in files:
        with open(path, "rb") as f:
            while chunk := f.read(1 << 20):
                digest.update(chunk)
    # which sound the microphone hears is no part of the state
    command = [word.replace(",microphone=" + MICROPHONE_FILE, "")
               for word in command]
    digest.update(repr((command, options, dump_identity())).encode())
    return digest.hexdigest()


def save_snapshot(command, directory, settle, rh850_options):
    """Boot once to the system manager, let it settle, save the machine."""
    state = directory + "/vm.state"
    command = command + [
        "-chardev", "socket,id=con,path=%s,server=on,wait=on,"
                    "logfile=/work/console.log" % CONSOLE,
        "-serial", "chardev:con", "-monitor", "none",
        "-qmp", "unix:/tmp/qmp,server=on,wait=off"]
    link_state = directory + "/rh850.json"
    command += start_companions(rh850_options + ["--save-state", link_state])
    qemu = subprocess.Popen(command)
    try:
        console = connect(CONSOLE)
        output = collect(console)
        start = time.monotonic()
        while not re.search(MILESTONES[-1][1].encode(), bytes(output)):
            if (time.monotonic() - start > patience(command) or
                    qemu.poll() is not None):
                sys.exit("vp4r-vm: the system manager did not start, see "
                         "console.log")
            time.sleep(0.5)
        time.sleep(settle)
        qmp = Qmp("/tmp/qmp")
        # the guest keeps running while RAM is copied, so that it resumes
        # running; the long downtime limit stops it after one pass
        qmp("migrate-set-parameters",
            **{"max-bandwidth": 1 << 40, "downtime-limit": 60000})
        qmp("migrate", uri="file:" + state)
        while (status := qmp("query-migrate")["status"]) != "completed":
            if status == "failed":
                sys.exit("vp4r-vm: saving the VM state failed")
            time.sleep(0.2)
        qmp("quit")
        qemu.wait(60)
        for _ in range(100):            # rh850.py writes it when QEMU is gone
            if os.path.exists(link_state) and os.path.getsize(link_state):
                break
            time.sleep(0.1)
        else:
            sys.exit("vp4r-vm: the virtual RH850 did not save its state")
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()


def snapshot_directory(args):
    return SNAPSHOTS + ("-shell" if args.shell else "")


def resume_command(args):
    """Return the command that resumes a snapshot, making it first if needed."""
    directory = snapshot_directory(args)
    disk = directory + "/disk.qcow2"
    command = qemu_command(args, disk=disk)
    key = snapshot_key(command, args.rh850, args.settle)
    try:
        with open(directory + "/key") as f:
            current = f.read() == key
    except FileNotFoundError:
        current = False
    if not current:
        print("vp4r-vm: no current snapshot, booting once to make one",
              file=sys.stderr, flush=True)
        shutil.rmtree(directory, ignore_errors=True)
        os.makedirs(directory)
        create_overlay(disk)
        save_snapshot(command, directory, args.settle, args.rh850)
        with open(directory + "/key", "w") as f:    # last: it marks success
            f.write(key)
    # what the guest writes after resuming is discarded: the saved RAM only
    # matches the disk as it was when saved
    command = [word.replace(",snapshot=off", ",snapshot=on")
               if word.startswith("if=sd,") else word for word in command]
    return command + ["-incoming", "file:" + directory + "/vm.state"]


def run_resume_test(command, shell, rh850_options):
    start = time.monotonic()
    command += ["-monitor", "none", "-qmp", "unix:/tmp/qmp,server=on,wait=off",
                "-chardev", "socket,id=con,path=%s,server=on,wait=on,"
                "logfile=/work/console.log" % CONSOLE, "-serial", "chardev:con"]
    command += start_companions(rh850_options)
    qemu = subprocess.Popen(command)
    failed = True
    try:
        console = connect(CONSOLE)
        output = collect(console)
        qmp = Qmp("/tmp/qmp")
        while (status := qmp("query-status")["status"]) == "inmigrate":
            time.sleep(0.05)
        failed = status != "running"
        print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                    "snapshot resumed",
                                    time.monotonic() - start), flush=True)
        if shell and not failed:
            console.sendall(b"\necho shell-$((6*7))\n")
            while b"shell-42" not in output and time.monotonic() - start < 60:
                time.sleep(0.1)
            failed = b"shell-42" not in output
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                        "console shell",
                                        time.monotonic() - start), flush=True)
        if not failed:
            while not heartbeat_answered() and time.monotonic() - start < 60:
                time.sleep(0.5)
            failed = not heartbeat_answered() or not running(qemu)
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                        "RH850 heartbeat answered",
                                        time.monotonic() - start), flush=True)
    finally:
        qemu.kill()
        qemu.wait()
    return 1 if failed else 0


def log_contains(path, pattern, times=1):
    try:
        with open(path, errors="replace") as log:
            return sum(bool(re.search(pattern, line)) for line in log) >= times
    except OSError as error:
        if error.errno != errno.ENODATA:
            raise
        return False    # WSL's Windows drives do this now and then; ask again


def render_kicked():
    return log_contains("/work/devices.log", "^sgx: command 0000011b")


def splash_drawn():
    return log_contains("/work/devices.log", "^sgx: scene .* done: [1-9]")


def hmi_goes_on():
    # the client stops after three scenes if the GPU does not give its render
    # structures back
    return log_contains("/work/devices.log", "^sgx: scene .* done: [1-9]", 8)


def draws_left_out():
    return log_contains("/work/devices.log", "^sgx: .* is not complete")


def heartbeat_answered():
    return log_contains("/work/rh850.log", HEARTBEAT_ANSWER)


def running(process):
    if process.poll() is not None:
        return False
    # a crashed process stays around while its core is written, for minutes
    with open("/proc/%d/status" % process.pid) as status:
        return "CoreDumping:\t1" not in status.read()


def network_closed(net):
    """No network but the one of --net, and that without a way out."""
    text = Qmp(INPUT_QMP)("human-monitor-command", **{"command-line": "info network"})
    networks = [line for line in text.splitlines() if "type=user" in line]
    return (len(networks) == bool(net) and
            all("restrict=on" in line for line in networks))


def run_test(command, shell, net, rh850_options):
    start = time.monotonic()
    error = scanout_test.run(command)
    print("%s %-26s %4.0f s%s" % ("FAIL" if error else "ok  ", "display scanout",
                                  time.monotonic() - start,
                                  "  " + error if error else ""), flush=True)
    if error:
        return 1
    command = command + ["-monitor", "none", "-chardev",
                "socket,id=con,path=%s,server=on,wait=on,"
                "logfile=/work/console.log" % CONSOLE, "-serial", "chardev:con",
                "-qmp", "unix:%s,server=on,wait=off" % INPUT_QMP]
    command += start_companions(rh850_options)
    qemu = subprocess.Popen(command)
    console = connect(CONSOLE)
    start = time.monotonic()
    output = collect(console)

    def wait_for(pattern):
        while not re.search(pattern.encode(), bytes(output)):
            if time.monotonic() - start > patience(command) or not running(qemu):
                return False
            time.sleep(0.2)
        return True

    failed = not network_closed(net)
    print("%s %-26s" % ("FAIL" if failed else "ok  ", "no open network"), flush=True)
    try:
        for name, pattern in MILESTONES:
            if failed:
                break
            failed = not wait_for(pattern)
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ", name,
                                        time.monotonic() - start), flush=True)
            if failed:
                break
        if shell and not failed:
            # the digits are computed, so the echoed command cannot match
            console.sendall(b"\necho shell-$((6*7))\n")
            failed = not wait_for(r"shell-42")
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                        "console shell", time.monotonic() - start),
                  flush=True)
        if net and not failed:
            # user networking accepts at once, the banner needs the guest
            while not ssh_banner():
                if time.monotonic() - start > patience(command) or not running(qemu):
                    failed = True
                    break
                time.sleep(2)
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                        "sshd over USB Ethernet",
                                        time.monotonic() - start), flush=True)
        # a render kick means `screen` is up and a client draws through it
        for name, reached in (("Bluetooth chip init", bt_boot.chip_initialised),
                              ("RH850 heartbeat answered", heartbeat_answered),
                              ("GPU takes render kicks", render_kicked),
                              ("boot splash drawn", splash_drawn),
                              ("HMI goes on drawing", hmi_goes_on)):
            if failed:
                break
            while not reached():
                if (time.monotonic() - start > patience(command)
                        or not running(qemu)):
                    failed = True
                    break
                time.sleep(1)
            failed = failed or b"Screen startup failed" in output
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ", name,
                                        time.monotonic() - start), flush=True)
        if not failed:
            settled = time.monotonic() + SETTLE_TIME
            while time.monotonic() < settled and running(qemu):
                time.sleep(1)
            failed = not running(qemu)
            print("%s %-26s %4.0f s" % ("FAIL" if failed else "ok  ",
                                        "QEMU still running",
                                        time.monotonic() - start), flush=True)
        if not failed:
            failed = draws_left_out()
            print("%s %-26s" % ("FAIL" if failed else "ok  ",
                                "GPU draws everything"), flush=True)
    finally:
        qemu.kill()
        qemu.wait()
    return 1 if failed else 0


def lock_vm():
    """Two VMs in one folder would mix up their disks and sockets."""
    lock = os.open("/tmp/lock", os.O_CREAT | os.O_RDWR, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        sys.exit("vp4r-vm: this VM is already running; "
                 "set VP4R_VM_NAME to run another one")
    os.set_inheritable(lock, True)      # QEMU replaces this process and keeps it


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--shell", action="store_true")
    parser.add_argument("--snapshot", action="store_true")
    parser.add_argument("--test", action="store_true")
    parser.add_argument("--gdb", action="store_true")
    parser.add_argument("--net", action="store_true")
    parser.add_argument("--android-auto", metavar="HOST:PORT|stand-in",
                        help="an Android telephone in the car's USB socket")
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--settle", type=int, default=30,
                        help="seconds after the system manager before the "
                             "snapshot is taken")
    parser.add_argument("--vnc", action="store_true")
    parser.add_argument("--sdl", action="store_true")
    parser.add_argument("--clock", choices=("counted", "host"), default="counted",
                        help="the guest's time: what its processors have done, "
                             "or the host's")
    parser.add_argument("--display", choices=DISPLAYS, default="built-in",
                        help="the screen that is connected")
    parser.add_argument("--panel", action="store_true",
                        help="with --vnc: also the front panel")
    parser.add_argument("--no-panel", action="store_true",
                        help="with --sdl: only the radio's screen")
    parser.add_argument("--board-info")
    parser.add_argument("--air", default="/vm/guest/air-us.ini",
                        help="the stations that the radio receives")
    parser.add_argument("--audio", action="store_true",
                        help="write what the audio ports send to /work/audio")
    parser.add_argument("--mic", action="store_true",
                        help="the microphone hears " + MICROPHONE_FILE)
    parser.add_argument("--boot-mode", type=int, default=0)
    parser.add_argument("--fresh-secrets", action="store_true",
                        help="forget the VM's keys, disk and snapshots, and exit")
    parser.add_argument("--rh850", action="append", default=[],
                        help="option for rh850.py, as --rh850=--can=FILE")
    parser.add_argument("qemu_args", nargs="*")
    args = parser.parse_args()
    if DISPLAYS[args.display][2] and not args.shell:
        parser.error("the firmware as it is never chooses this screen: "
                     "--display %s needs --shell" % args.display)
    lock_vm()
    if args.fresh_secrets:
        fresh_secrets()
        return
    create_disks()
    if args.resume and args.net:
        parser.error("--net cannot be resumed: usb-asix saves no state")
    rh850_options = args.rh850
    if args.resume:
        command = resume_command(args)
        rh850_options = rh850_options + ["--load-state",
                                         snapshot_directory(args) + "/rh850.json"]
        if args.test:
            sys.exit(run_resume_test(command, args.shell, rh850_options))
    else:
        command = qemu_command(args, discard=args.snapshot or args.test)
        if args.test:
            sys.exit(run_test(command, args.shell, args.net, rh850_options))
    command += ["-chardev", "stdio,id=con,mux=on,signal=off,"
                            "logfile=/work/console.log",
                "-serial", "chardev:con", "-mon", "chardev=con",
                "-qmp", "unix:%s,server=on,wait=off" % INPUT_QMP]
    command += start_companions(rh850_options)
    if args.android_auto == "stand-in":     # else vp4r-vm has started the relay
        subprocess.Popen(
            [bt_boot.PYTHON, os.path.join(os.path.dirname(__file__),
                                          "aa_phone.py"),
             PHONE_SOCKET, "--log", "/work/android-auto.log"],
            stdin=subprocess.DEVNULL)
    os.execvp(command[0], command)


if __name__ == "__main__":
    main()
