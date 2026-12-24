#!/usr/bin/env python3
"""What could a guest reach that has taken over QEMU? Not much, and no network.

sandbox.py [PATH_OF_SUBARU_VM]

1. QEMU itself has no network back end (its default would be a user network that
   reaches the host and the Internet).
2. The process has a network namespace of its own with nothing but loopback.
3. It has no capabilities and cannot get any.
4. Of /etc it sees only what libraries read.
5. It cannot change its own program.
6. Its memory and tasks are limited (only with root and systemd).
Starts the machine without a processor (-accel qtest), no firmware.
"""
import atexit
import json
import os
import socket
import struct
import subprocess
import sys
import time
import types

HERE = os.path.dirname(os.path.abspath(__file__))
HOME = os.path.abspath(os.environ.get("SUBARU_HOME") or
                       os.path.expanduser("~/.cache/subaru-gen3"))
VM = os.path.join(HOME, "vm", "sandbox")


def qmp_link():
    for _ in range(100):
        link = socket.socket(socket.AF_UNIX)
        try:
            link.connect(os.path.join(VM, "qmp"))
            return link
        except OSError:
            link.close()
            time.sleep(0.1)
    sys.exit("no VM at " + VM)


def ask(link, lines, command, **arguments):
    link.sendall(json.dumps({"execute": command, "arguments": arguments}).encode() + b"\n")
    for line in lines:
        reply = json.loads(line)
        if "return" in reply or "error" in reply:
            return reply.get("return")
    sys.exit("QEMU ended")


# Runs in the sandbox. It opens the file, and never writes to it.
INSIDE = """
import ctypes, os
try:
    os.close(os.open("/proc/sys/kernel/core_pattern", os.O_WRONLY))
    print("core_pattern")
except OSError:
    pass
if ctypes.CDLL(None).unshare(0x10000000) == 0:
    print("user namespace")
try:
    if b"MADE_UP_SECRET" in open("/proc/1/environ", "rb").read():
        print("environment")
except OSError:
    pass
print("end")
"""


def inside(program):
    """What a process in the launcher's sandbox can do, one word a line"""
    launcher = types.ModuleType("launcher")
    with open(program) as source:
        exec(compile(source.read(), program, "exec"), launcher.__dict__)
    folder = os.path.join(HOME, "vm", "sandbox")
    run = subprocess.run(launcher.sandbox(folder, folder, folder,
                                          ["/usr/bin/python3", "-I", "-c", INSIDE]),
                         capture_output=True, text=True, timeout=30,
                         env=dict(os.environ, MADE_UP_SECRET="1"))
    return run.stdout.split("\n")[:-1] or [run.stderr]


def main():
    program = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "../subaru-vm")
    if os.path.exists(os.path.join(VM, "qmp")):
        os.remove(os.path.join(VM, "qmp"))
    process = subprocess.Popen(
        [program, "run", "--name", "sandbox", "--host-time", "--monitor", "--seconds", "60",
         "--", "-accel", "qtest"], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
        env=dict(os.environ, MADE_UP_SECRET="1", LANG="C.UTF-8"))
    atexit.register(process.terminate)
    link = qmp_link()
    link.settimeout(20)
    lines = link.makefile("r")
    lines.readline()                                    # greeting
    ask(link, lines, "qmp_capabilities")
    nets = ask(link, lines, "human-monitor-command", **{"command-line": "info network"})
    pid = struct.unpack("3i", link.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[0]
    with open("/proc/%d/net/dev" % pid) as devices:
        devices = [line.split(":")[0].strip() for line in devices if ":" in line]
    own = os.readlink("/proc/%d/ns/net" % pid) != os.readlink("/proc/self/ns/net")
    status = dict(line.rstrip("\n").split(":\t", 1) for line in open("/proc/%d/status" % pid)
                  if ":\t" in line)
    caps = [status[c] for c in ("CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb")]
    etc = "/proc/%d/root/etc" % pid
    etc = set(os.listdir(etc) if os.path.exists(etc) else ()) - {
        "ld.so.cache", "alternatives", "vulkan", "glvnd", "drirc", "fonts", "localtime"}
    source = [line.split()[5] for line in open("/proc/%d/mountinfo" % pid)
              if line.split()[4] == "/src"]
    group = "/sys/fs/cgroup" + open("/proc/%d/cgroup" % pid).read().split("::")[-1].strip()
    limits = []
    for name in ("memory.max", "pids.max"):
        try:
            limits.append(open(os.path.join(group, name)).read().strip())
        except OSError:
            limits.append("max")
    with open("/proc/%d/environ" % pid) as names:
        names = {v.split("=")[0] for v in names.read().split("\0")}
    ask(link, lines, "quit")
    process.wait(20)

    can = inside(program)

    results = [("QEMU has no network back end", not nets.strip(), nets.strip()),
               ("its namespace has only loopback", own and devices == ["lo"],
                "%s, %d devices" % ("own" if own else "the host's", len(devices))),
               ("no capabilities", not any(int(c, 16) for c in caps) and
                status["NoNewPrivs"] == "1", " ".join(caps)),
               ("/etc holds nothing else", not etc, "%d names" % len(etc)),
               ("the environment is not the caller's", "MADE_UP_SECRET" not in names and
                {"LANG", "LD_LIBRARY_PATH"} <= names, "%d names" % len(names)),
               ("nor can it be read from bwrap", "environment" not in can and
                can[-1] == "end", str(can)),
               ("the host's kernel settings are closed", "core_pattern" not in can and
                can[-1] == "end", str(can)),
               ("no user namespace in it", "user namespace" not in can and
                can[-1] == "end", str(can)),
               ("the program is read-only", len(source) == 1 and
                "ro" in source[0].split(","), str(source))]
    if os.getuid() == 0 and os.path.isdir("/run/systemd/system"):
        results.append(("memory and tasks are limited", "max" not in limits, str(limits)))
    for name, good, seen in results:
        print("%-6s %s%s" % ("ok" if good else "FAIL", name, "" if good else ": " + seen))
    sys.exit(not all(good for _, good, _ in results))


if __name__ == "__main__":
    main()
