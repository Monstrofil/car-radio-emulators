# SPDX-License-Identifier: GPL-2.0-or-later
"""Drives the harman-cmc machine through QEMU's qtest protocol, for the tests in this folder.

No firmware is involved: the start image is a few made-up bytes, or the ARM words that a test brings along. With
qtest the test is the bus master and moves the virtual clock itself; with TCG the words are executed. Without words
of its own and with accel="tcg" the test is the bus master and the clock runs.

CMC_QEMU names the program (default: what build.sh made).
"""
import json, os, shutil, socket, struct, subprocess, tempfile, time, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
QEMU = os.environ.get("CMC_QEMU") or os.path.join(HERE, "../../../emu/uconnect-vp4/vm/qemu/build/qemu-system-arm")
SRAM, RAM = 0x40200000, 0x80000000
INTC, CM, PRM = 0x48200000, 0x48004000, 0x48306000
TIMER1, UART3, SDMA, SPI3 = 0x48318000, 0x49020000, 0x48056000, 0x480B8000
GPIO = [0x48310000, 0x49050000, 0x49052000, 0x49054000, 0x49056000, 0x49058000]
DISPC, SGX, SCM, GPMC = 0x48050400, 0x50000000, 0x48002000, 0x6E000000


class Machine:
    def __init__(self, *args, code=None, options="", timeout=60, log="guest_errors", stdout=None, accel="qtest"):
        self.dir = tempfile.mkdtemp(prefix="cmc-test-")         # mode 0700
        self.timeout, self.monitor, self.errors = timeout, None, os.path.join(self.dir, "stderr")
        self.sockets = []
        code = code or [0xEAFFFFFE] * 16                        # b .
        payload = struct.pack("<%dI" % len(code), *code)
        with open(self.path("ipl"), "wb") as f:
            f.write(struct.pack("<II", len(payload), SRAM) + payload)
        self.log = self.path("qemu.log")
        command = [QEMU, "-M", "harman-cmc" + options, "-display", "none", "-nic", "none", "-bios", self.path("ipl"),
                   "-qmp", "unix:%s,server=on,wait=off" % self.path("qmp"), "-d", log, "-D", self.log]
        if "-serial" not in args:
            command += ["-serial", "null"]
        server = socket.socket(socket.AF_UNIX)
        if code[0] == 0xEAFFFFFE:
            server.bind(self.path("qtest"))
            server.listen(1)
            command += ["-accel", accel, "-qtest", "unix:" + self.path("qtest"), "-qtest-log", "/dev/null"]
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="print_stacktrace=1",
                   # what was freed does not keep its values
                   MALLOC_PERTURB_="165", GLIBC_TUNABLES="glibc.malloc.tcache_count=0")
        with open(self.errors, "wb") as err:
            self.process = subprocess.Popen(command + list(args), stdin=subprocess.DEVNULL, stdout=stdout, stderr=err, env=env)
        if code[0] == 0xEAFFFFFE:
            server.settimeout(60)
            try:
                self.socket = server.accept()[0]
            except TimeoutError:
                self.process.kill()
                raise RuntimeError("QEMU did not start: " + open(self.errors).read()) from None
            self.socket.settimeout(timeout)
            self.sockets.append(self.socket)
            self.buffer = b""
        server.close()

    def path(self, name):
        return os.path.join(self.dir, name)

    def connect(self, name):
        for _ in range(600):
            s = socket.socket(socket.AF_UNIX)
            try:
                s.connect(self.path(name))
                s.settimeout(self.timeout)
                self.sockets.append(s)
                return s
            except OSError:
                s.close()
                if self.process.poll() is not None:
                    raise RuntimeError("QEMU is gone: " + open(self.errors).read()) from None
                time.sleep(.1)
        raise TimeoutError(name)

    def command(self, line):
        self.socket.sendall(line.encode() + b"\n")
        while True:
            while b"\n" not in self.buffer:
                data = self.socket.recv(65536)
                if not data:
                    raise EOFError("QEMU ended: " + open(self.errors).read()[-3000:])
                self.buffer += data
            answer, self.buffer = self.buffer.split(b"\n", 1)
            if answer.startswith(b"OK"):
                return answer[2:].strip().decode()
            if not answer.startswith(b"IRQ"):
                raise RuntimeError(answer.decode())

    def write(self, address, value, size=4):
        self.command("write%s %#x %#x" % ({1: "b", 2: "w", 4: "l"}[size], address, value & (1 << 8 * size) - 1))

    def read(self, address, size=4):
        return int(self.command("read%s %#x" % ({1: "b", 2: "w", 4: "l"}[size], address)), 0)

    def store(self, address, data):
        self.command("write %#x %#x 0x%s" % (address, len(data), data.hex()))

    def load(self, address, length):
        return bytes.fromhex(self.command("read %#x %#x" % (address, length))[2:])

    def words(self, address, *values):
        self.store(address, struct.pack("<%dI" % len(values), *(v & 0xFFFFFFFF for v in values)))

    def step(self, ns):
        self.command("clock_step %d" % ns)

    def qmp(self, execute, **arguments):
        if not self.monitor:
            self.monitor = self.connect("qmp").makefile("rw")
            self.sockets.append(self.monitor)
            self.monitor.readline()
            self.qmp("qmp_capabilities")
        self.monitor.write(json.dumps({"execute": execute, "arguments": arguments}) + "\n")
        self.monitor.flush()
        while True:
            line = self.monitor.readline()
            if not line:
                raise EOFError("QEMU ended: " + open(self.errors).read()[-3000:])
            answer = json.loads(line)
            if "return" in answer or "error" in answer:
                return answer.get("return", answer.get("error"))

    def hmp(self, line):
        return self.qmp("human-monitor-command", **{"command-line": line})

    def logged(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def reset(self):
        self.qmp("system_reset")
        time.sleep(.3)

    def close(self):
        """Ends QEMU, also one that hangs; the text of its error output"""
        for s in self.sockets:
            s.close()
        self.process.terminate()
        try:
            self.process.wait(5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        with open(self.errors, errors="replace") as f:
            text = f.read()
        shutil.rmtree(self.dir)
        return text


class Test(unittest.TestCase):
    def machine(self, *args, **kw):
        m = Machine(*args, **kw)

        def end():
            text = m.close()
            fault = next((x for x in text.splitlines() if "ERROR: Address" in x or "runtime error" in x), None)
            self.assertIsNone(fault)
        self.addCleanup(end)
        return m
