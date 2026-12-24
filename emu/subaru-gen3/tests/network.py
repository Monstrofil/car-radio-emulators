#!/usr/bin/env python3
"""Is the VM without any network, also one that a later model could get by accident?

network.py [PATH_OF_SUBARU_VM]

1. QEMU itself has no network back end (its default would be a user network that
   reaches the host and the Internet).
2. The process has a network namespace of its own with nothing but loopback.
Starts the machine without a processor (-accel qtest), no firmware.
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
HOME = os.environ.get("SUBARU_HOME", "/srv/subaru-build")
VM = os.path.join(HOME, "vm", "network")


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


def main():
    program = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "../subaru-vm")
    if os.path.exists(os.path.join(VM, "qmp")):
        os.remove(os.path.join(VM, "qmp"))
    process = subprocess.Popen(
        [program, "run", "--name", "network", "--host-time", "--monitor", "--seconds", "60",
         "--", "-accel", "qtest"], stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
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
    ask(link, lines, "quit")
    process.wait(20)

    results = [("QEMU has no network back end", not nets.strip(), nets.strip()),
               ("its namespace has only loopback", own and devices == ["lo"],
                "%s, %d devices" % ("own" if own else "the host's", len(devices)))]
    for name, good, seen in results:
        print("%-6s %s%s" % ("ok" if good else "FAIL", name, "" if good else ": " + seen))
    sys.exit(not all(good for _, good, _ in results))


if __name__ == "__main__":
    main()
