#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""How fast the VM is and what the computer is like: speed.py DEVICES_LOG BUILD

Reads devices.log of a VM that runs or has run. Prints only what may be shown to
others: no names, paths or numbers of the computer or the radio.
"""
import os
import re
import subprocess
import sys

SCENE = re.compile(r"sgx: scene (\S+) done: \d+ draws, \d+ left out, (\d+) us, "
                   r"at (\d+) ms, guest (\d+) ms")
SHOWN = re.compile(r"display: (\d+) pictures in (\S+) s, (\S+) ms to show one")


def first_match(path, pattern, default="?"):
    try:
        with open(path, errors="replace") as f:
            match = re.search(pattern, f.read(), re.M)
    except OSError:
        return default
    return match[1] if match else default


def package(name):
    result = subprocess.run(["dpkg-query", "-W", "-f=${Version}", name],
                            capture_output=True, text=True)
    return result.stdout or "?"


def pictures(title, scenes):
    """Of one client: how many a second, and how the radio's time goes."""
    if len(scenes) < 2:
        return
    host = (scenes[-1][2] - scenes[0][2]) / 1000 or 0.001
    guest = (scenes[-1][3] - scenes[0][3]) / 1000 or 0.001
    print("%-17s %d pictures in %.1f s: %.2f a second. The radio's clock went on "
          "%.1f s (%.0f %%), drawing took %.0f ms for each"
          % (title, len(scenes), host, len(scenes) / host, guest,
             100 * guest / host,
             sum(s[1] for s in scenes) / len(scenes) / 1000))


def main():
    log, build = sys.argv[1:]
    kernel = os.uname().release
    print("computer          %s, %d of %d CPUs, %.0f GiB of memory, load %.1f"
          % (first_match("/proc/cpuinfo", r"^model name\s*: (.*)"),
             len(os.sched_getaffinity(0)), os.cpu_count(),
             int(first_match("/proc/meminfo", r"^MemTotal:\s*(\d+)", "0")) / 2**20,
             os.getloadavg()[0]))
    print("system            %s, kernel %s%s, Mesa %s"
          % (first_match("/etc/os-release", r'^PRETTY_NAME="?([^"\n]*)'),
             re.match(r"[\d.]*", kernel)[0],
             " (WSL)" if "microsoft" in kernel.lower() else "",
             package("mesa-vulkan-drivers")))
    print("QEMU              compiled with %s, SDL %s"
          % (first_match(build + "/build.ninja", r"^ ARGS = .* (-O\S+)"),
             "yes" if os.path.exists(build + "/libcommon.a.p/ui_sdl2.c.o")
             or first_match(build + "/build.ninja", r"(ui_sdl2\.c\.o)") != "?"
             else "no"))
    print("graphics          VP4R_GPU=%s, %s"
          % (os.environ.get("VP4R_GPU") or "auto",
             first_match(log, r"^sgx: drawing with (.*)")))
    scenes, shown = [], []
    try:
        with open(log, errors="replace") as f:
            for line in f:
                if match := SCENE.match(line):
                    scenes.append((match[1],) + tuple(map(int, match.groups()[1:])))
                elif match := SHOWN.match(line):
                    shown.append(tuple(map(float, match.groups())))
    except OSError:
        sys.exit("no log of this VM: start it first, and wait for a picture")
    if not scenes:
        sys.exit("this VM has not drawn a picture yet")
    # the start animation: the first client's pictures, until a pause
    animation = []
    for scene in scenes:
        if scene[0] == scenes[0][0]:
            if animation and scene[3] - animation[-1][3] > 2000:
                break
            animation.append(scene)
    pictures("start animation", animation)
    pictures("last minute", [s for s in scenes if scenes[-1][2] - s[2] < 60000])
    if shown:
        print("window or VNC     %.1f ms to show a picture, at most %.1f (means of "
              "50)" % (sum(s[2] for s in shown) / len(shown),
                       max(s[2] for s in shown)))


if __name__ == "__main__":
    main()
