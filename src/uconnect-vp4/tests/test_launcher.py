# SPDX-License-Identifier: GPL-2.0-or-later
"""cmc-vm: the sandbox, the sockets, the logs. A stand-in for QEMU looks around in the place where QEMU would run"""
import os, shutil, socket, stat, subprocess, tempfile, time, unittest
from cmc import HERE, QEMU

LAUNCHER = os.path.join(HERE, "..", "cmc-vm")
BWRAP = os.environ.get("CMC_BWRAP") or shutil.which("bwrap")
STAND_IN = r"""#!/usr/bin/python3 -I
import os, socket, sys
a = sys.argv
if "-M" in a and a[a.index("-M") + 1] == "harman-cmc,help": sys.exit(print("  tuners=<string>\n  audiodev=<string>"))
if "help" in a: sys.exit(print("sdl"))
if a[1:3] == ["-M", "none"]: sys.exit(1)
os.chdir(@OUT@)
report = open("report", "w")
def say(*x): print(*x, file=report, flush=True)
say("arguments", a[1:])
say("environment", sorted(os.environ))
say("first", [b"SECRET_TOKEN" in open("/proc/1/environ", "rb").read()] if os.getppid() < 9 else [])
say("network", [n for _, n in socket.if_nameindex()])
say("capabilities", [l.split()[1] for l in open("/proc/self/status") if l.startswith("Cap")])
say("home", os.path.exists(@HOME@))
for name in ("nand.img", "ipl.bin"):
    try: open(@VM@ + "/" + name, "r+b").close(); say(name, "writable")
    except OSError: say(name, "read-only")
log = open(a[a.index("-D") + 1], "wb", 0)
for i in range(300): log.write(b"%d " % i + b"x" * 1000 + b"\n")
def opened(name, how):
    try: os.close(os.open(name, how)); return True
    except OSError: return False
# only opened, nothing is written
say("settings", [n for n in ("kernel/core_pattern", "kernel/hostname", "vm/drop_caches", "kernel/modprobe",
                             "user/max_user_namespaces") if opened("/proc/sys/" + n, os.O_WRONLY)])
say("proc", [n for n in ("sysrq-trigger", "self/uid_map", "self/oom_score_adj") if opened("/proc/" + n, os.O_WRONLY)])
say("beside", opened(@BESIDE@, os.O_RDONLY), opened(@DATA@, os.O_RDONLY))
def target(n):
    try: return os.readlink("/proc/self/fd/" + n)
    except OSError: return ""
say("files", [t for t in map(target, os.listdir("/proc/self/fd")) if t.endswith("/secret")])
import ctypes
say("namespace", ctypes.CDLL(None).unshare(0x10000000) == 0)
ready = open("ready", "w"); sys.stdin.read()
"""


class Launcher(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="cmc-")
        self.addCleanup(shutil.rmtree, self.dir)
        self.vm, self.home = self.path("vm"), self.path("home")
        for d in ("vm", "home", "runtime", "qemu", "out"):
            os.mkdir(self.path(d), 0o700)
        for name in ("ipl.bin", "nand.img", "fram.img", "emmc.qcow2"):
            open(os.path.join(self.vm, name), "wb").close()
        self.stand_in = self.path("qemu/qemu")
        with open(self.stand_in, "w") as f:
            f.write(STAND_IN.replace("@OUT@", repr(self.path("out"))).replace("@HOME@", repr(self.home))
                    .replace("@BESIDE@", repr(self.path("qemu/secret")))
                    .replace("@DATA@", repr(self.path("qemu/qemu-bundle/map")))
                    .replace("@VM@", repr(self.vm)))
        os.chmod(self.stand_in, 0o755)
        os.makedirs(self.path("qemu/qemu-bundle"))
        for name in "secret", "qemu/secret", "qemu/qemu-bundle/map":
            open(self.path(name), "w").close()
        self.env = {"PATH": os.environ["PATH"], "HOME": self.home, "XDG_RUNTIME_DIR": self.path("runtime"),
                    "TMPDIR": self.dir, "CMC_VM": self.vm, "CMC_QEMU": self.stand_in, "CMC_BWRAP": BWRAP or "",
                    "CMC_FILES": self.path("out"), "CMC_LOG_LIMIT": "100000", "SECRET_TOKEN": "x", "LANG": "C"}

    def path(self, name):
        return os.path.join(self.dir, name)

    def start(self, *args, pass_fds=(), **env):
        p = subprocess.Popen([LAUNCHER, "run", *args], env=dict(self.env, **env), stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, pass_fds=pass_fds)

        def end():
            p.stdin.close()
            p.wait(30)
            p.stdout.close()
            p.stderr.close()
        self.addCleanup(end)
        return p

    def report(self, p):
        end = time.monotonic() + 30
        while not os.path.exists(self.path("out/ready")):
            self.assertLess(time.monotonic(), end)
            self.assertIsNone(p.poll(), p.stderr.read().decode() if p.poll() is not None else "")
            time.sleep(.05)
        with open(self.path("out/report")) as f:
            return dict((k, eval(v) if v[0] in "[" or v in ("True", "False") else v) for k, v in (l.strip().split(" ", 1) for l in f))

    @unittest.skipUnless(BWRAP, "bwrap is not installed")
    def test_sandbox(self):
        """No network, no capabilities, no home folder, a short environment, and the start image is read-only"""
        seen = self.report(self.start())
        self.assertEqual(seen["network"], ["lo"])
        self.assertEqual(set(seen["capabilities"]), {"0" * 16})
        self.assertFalse(seen["home"])
        self.assertNotIn("SECRET_TOKEN", seen["environment"])
        self.assertEqual(seen["first"], [False])                # bwrap, which stays as process 1
        self.assertEqual((seen["nand.img"], seen["ipl.bin"]), ("writable", "read-only"))
        self.assertEqual(seen["beside"], "False True")          # QEMU's own data, but not all that lies there

    @unittest.skipUnless(BWRAP, "bwrap is not installed")
    def test_kernel(self):
        """Also for root: no setting of the kernel can be written, and there is no way to a user namespace"""
        seen = self.report(self.start())
        self.assertEqual((seen["settings"], seen["proc"], seen["namespace"]), ([], [], False))

    def test_open_files(self):
        """What the caller of the launcher has open is not open for QEMU"""
        with open(self.path("secret")) as f:
            for sandbox in ["no"] + ["yes"] * bool(BWRAP):
                p = self.start(CMC_SANDBOX=sandbox, pass_fds=(f.fileno(),))
                self.assertEqual(self.report(p)["files"], [])
                p.stdin.close()
                p.wait(30)
                os.unlink(self.path("out/ready"))

    @unittest.skipUnless(BWRAP, "bwrap is not installed")
    def test_discard(self):
        self.assertEqual(self.report(self.start("-n"))["nand.img"], "read-only")

    def test_sockets(self):
        """In a folder for the owner only; none is a TCP port; a second start is refused"""
        first = self.start(CMC_SANDBOX="no")
        arguments = self.report(first)["arguments"]
        sockets = [part.split(":")[-1].split("=")[-1] for a in arguments for part in a.split(",")
                   if part.startswith(("unix:", "path=", "vnc="))]
        self.assertEqual(len(sockets), 4, arguments)          # screen, monitor, V850, OTG port
        for s in sockets:
            folder = os.stat(os.path.dirname(s))
            self.assertEqual((stat.S_IMODE(folder.st_mode), folder.st_uid), (0o700, os.getuid()), s)
            self.assertTrue(s.startswith(self.path("runtime")), s)
        second = self.start(CMC_SANDBOX="no")
        self.assertNotEqual(second.wait(30), 0)
        self.assertIn(b"runs already", second.stderr.read())
        self.assertIsNone(first.poll())

    def test_usb_and_chip(self):
        """The chip's folder may have a comma in its name"""
        os.mkdir(self.path("a,chip"))
        a = self.report(self.start(CMC_OTG_ID="high", CMC_HUB="yes", CMC_CHIP=self.path("a,chip")))["arguments"]
        self.assertTrue(a[1].endswith(",otg-id=high,test-chip=" + self.path("a,,chip")), a[1])
        self.assertIn("cmc-usb-hub,bus=otg.0,port=otg", a)

    def test_usb_and_chip_off(self):
        a = self.report(self.start(CMC_SANDBOX="no"))["arguments"]
        self.assertEqual([x for x in a if "otg-id" in x or "chip" in x or "hub" in x], [])

    def test_sound_file(self):
        """A link in the place of the sound file, which the sandbox could have left, is not followed"""
        with open(self.path("secret"), "w") as f:
            f.write("keep")
        os.symlink(self.path("secret"), self.path("out/sound.wav"))
        p = self.start(CMC_SANDBOX="no", CMC_AUDIO="wav,path=" + self.path("out/sound.wav"))
        p.stdin.close()
        self.assertNotEqual(p.wait(30), 0)
        with open(self.path("secret")) as f:
            self.assertEqual(f.read(), "keep")

    def test_no_tcp(self):
        p = self.start(CMC_DISPLAY="vnc=127.0.0.1:5", CMC_SANDBOX="no")
        self.assertNotEqual(p.wait(30), 0)

    def test_files(self):
        """Nothing that a silent radio fills without end, and logs with a limit"""
        p = self.start(CMC_SANDBOX="no")
        self.assertNotIn("wav", " ".join(self.report(p)["arguments"]))
        p.stdin.close()
        p.wait(30)
        time.sleep(.5)
        logs = [n for n in os.listdir(self.vm) if n.startswith("qemu.log")]
        self.assertEqual(sorted(logs), ["qemu.log", "qemu.log.old"])
        self.assertLess(sum(os.path.getsize(os.path.join(self.vm, n)) for n in logs), 200001)
        with open(os.path.join(self.vm, "qemu.log")) as f:
            self.assertTrue(f.read().splitlines()[-1].startswith("299 "))      # the end is there, not the start


if __name__ == "__main__":
    unittest.main()
