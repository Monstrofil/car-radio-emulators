#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What a guest must not be able to do to the emulator: hang it, end it, or make
it grow without a limit; and what a reset has to reset.

Runs the machines without any firmware, and mostly without a CPU (-accel
qtest): all data and programs here are made up.
Usage: ./vp4r-vm check [NAME...]
"""
import itertools
import json
import math
import os
import random
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "guest"))
sys.dont_write_bytecode = True

QEMU = os.environ.get("VP4R_QEMU", "qemu-system-arm")
RAM = 0x80000000
MIB = 1 << 20


class Hang(Exception):
    pass


class Machine:
    """QEMU under qtest. An access or a monitor command that takes longer than
    `patience` seconds counts as a hang."""
    patience = 10

    def __init__(self, name, *options, program=None, kernel=True, start=None,
                 accel="tcg"):
        """With a program (for the vp4r's first Cortex-A15) the CPUs run. For another
        machine it is put at the address `start`."""
        self.directory = tempfile.TemporaryDirectory()
        path = self.directory.name
        listeners = {}
        for link in ("qtest", "qmp", "rh850"):
            listeners[link] = socket.socket(socket.AF_UNIX)
            listeners[link].bind("%s/%s" % (path, link))
            listeners[link].listen(1)
            listeners[link].settimeout(60)
        if name == "vp4r":              # boot image: branch, header, program
            with open(path + "/ifs", "wb") as f:
                f.write((struct.pack("<3I", 0xea00003e, 0, 0x00ff7eeb)
                         .ljust(0x100, b"\0") + (program or b""))
                        .ljust(0x1000, b"\0"))
            if kernel:
                options += ("-kernel", path + "/ifs")
            options += ("-machine", "rh850=spi",
                        "-chardev", "socket,id=spi,path=%s/rh850" % path)
        elif program:
            with open(path + "/program", "wb") as f:
                f.write(program)
            options += ("-device", "loader,cpu-num=0,force-raw=on,addr=0x%x,"
                        "file=%s/program" % (start, path))
        self.log = open(path + "/log", "w+")
        self.process = subprocess.Popen(
            [QEMU, "-M", name, "-accel", accel if program else "qtest",
             "-display", "none",
             "-nic", "none", "-qtest", "unix:%s/qtest" % path,
             "-qmp", "unix:%s/qmp" % path, *options],
            stdout=self.log, stderr=self.log)
        try:
            if name == "vp4r":
                self.rh850 = listeners["rh850"].accept()[0]
            self.qtest = listeners["qtest"].accept()[0]
            self.monitor = listeners["qmp"].accept()[0]
        except TimeoutError:
            self.close()
            sys.exit("QEMU did not start: " + self.output()[-500:])
        self.lines = self.monitor.makefile("rw")
        self.lines.readline()
        self.qmp("qmp_capabilities")
        self.raised = set()             # interrupt lines into the GIC
        if start is None:
            self.commands("irq_intercept_in /machine/mpcore")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        self.process.kill()
        self.process.wait()

    def output(self):
        with open(self.directory.name + "/log", errors="replace") as f:
            return f.read()

    def qmp(self, command, **arguments):
        self.monitor.settimeout(self.patience)
        self.lines.write(json.dumps({"execute": command,
                                     "arguments": arguments}) + "\n")
        self.lines.flush()
        while True:
            try:
                reply = json.loads(self.lines.readline())
            except TimeoutError:
                raise Hang("the monitor does not answer: %s" % command)
            if "return" in reply or "error" in reply:
                return reply

    def commands(self, *lines):
        """Send them all, then take the answers; return the last one."""
        self.qtest.settimeout(self.patience)
        reply, answers = b"", []
        try:
            self.qtest.sendall("".join(line + "\n" for line in lines).encode())
            while len(answers) < len(lines):
                data = self.qtest.recv(65536)
                assert data, "QEMU ended (%s) at: %s" % (self.process.wait(),
                                                         lines[0][:60])
                *full, reply = (reply + data).split(b"\n")
                for line in full:
                    if line.startswith(b"IRQ"):
                        _, action, number = line.split()
                        (self.raised.add if action == b"raise"
                         else self.raised.discard)(int(number))
                    else:
                        answers.append(line)
        except TimeoutError:
            raise Hang("no end of: " + lines[0][:60])
        assert answers[-1].startswith(b"OK"), answers[-1][:80]
        return answers[-1][3:].decode()

    def write(self, address, value):
        self.commands("writel 0x%x 0x%x" % (address, value & 0xffffffff))

    def read(self, address):
        return int(self.commands("readl 0x%x" % address), 16)

    def store(self, address, data):
        self.commands("write 0x%x 0x%x 0x%s" % (address, len(data), data.hex()))

    def load(self, address, size):
        return bytes.fromhex(self.commands("read 0x%x 0x%x"
                                           % (address, size))[2:])

    def step(self, ns=1000000):
        self.commands("clock_step %d" % ns)

    def reset(self):
        self.qmp("system_reset")
        time.sleep(0.3)
        self.qmp("query-status")

    def memory(self):
        """MiB of host memory in use"""
        with open("/proc/%d/statm" % self.process.pid) as f:
            return int(f.read().split()[1]) * os.sysconf("SC_PAGESIZE") // MIB

    def interrupt(self, spi):
        self.commands("clock_step 1")
        return spi in self.raised


def wait_for(what, condition, seconds=10):
    end = time.monotonic() + seconds
    while not condition():
        if time.monotonic() > end:
            raise AssertionError("does not come: " + what)
        time.sleep(0.01)


def equal(what, value, expected):
    form = "0x%x" if isinstance(value, int) and isinstance(expected, int) else "%s"
    assert value == expected, ("%s: " + form + ", expected " + form) % (
        what, value, expected)


# ---------------------------------------------------------------------- DMM

DMM, VIEW = 0x4e000000, 0x78000000
PAGES = 0x80008000      # an area of one slot: the page view starts in row 128


def refill(m, area, data, descriptor=0):
    m.write(DMM + 0x500, descriptor)
    m.write(DMM + 0x504, area)
    m.write(DMM + 0x50c, data)
    m.write(DMM + 0x508, 1)


def test_dmm_view_of_itself():
    """a page slot that leads back into the page view"""
    with Machine("subaru-gen3") as m:
        m.write(RAM + 0x1000, VIEW)
        refill(m, PAGES, RAM + 0x1000)
        equal("slot to itself", m.read(VIEW), 0)


def test_dmm_view_of_registers():
    with Machine("subaru-gen3") as m:
        m.store(RAM + 0x1000, struct.pack("<2I", 0x48032000, RAM + 0x5000))
        refill(m, PAGES | 0x00010000, RAM + 0x1000)
        m.write(RAM + 0x5004, 0x12345678)
        equal("slot to RAM", m.read(VIEW + 0x1004), 0x12345678)
        m.write(VIEW + 0x40, 0x55)
        equal("register behind a slot", m.read(0x48032040), 0)


def test_dmm_endless_chain():
    """a descriptor that is its own successor"""
    with Machine("subaru-gen3") as m:
        m.store(RAM + 0x1000, struct.pack("<4I", RAM + 0x1000, 0xffff8000, 0,
                                          RAM + 0x100000))
        start = time.monotonic()
        refill(m, 0xffff8000, RAM + 0x100000, RAM + 0x1000)
        took = time.monotonic() - start
        assert took < 0.2, "one register write took %.2f s" % took
        m.qmp("query-status")
        m.write(RAM + 0x2000, RAM + 0x5000)     # a new refill replaces it
        m.write(RAM + 0x5000, 0xcafe)
        refill(m, PAGES, RAM + 0x2000)
        time.sleep(0.2)
        equal("after a new refill", m.read(VIEW), 0xcafe)


def test_dmm_chain():
    """two linked refills"""
    with Machine("subaru-gen3") as m:
        m.store(RAM + 0x1000, struct.pack("<4I", 0, PAGES | 0x00010001, 0,
                                          RAM + 0x2004))
        m.store(RAM + 0x2000, struct.pack("<2I", RAM + 0x5000, RAM + 0x6000))
        m.write(RAM + 0x6000, 0xbeef)
        refill(m, PAGES, RAM + 0x2000, RAM + 0x1000)
        equal("status", m.read(DMM + 0x480), 3)
        equal("second area", m.read(VIEW + 0x1000), 0xbeef)


def test_dmm_rows():
    """rows 0 to 127 are the tiled views' and leave the page view alone"""
    with Machine("vp4r") as m:
        m.store(RAM + 0x1000, struct.pack("<2I", RAM + 0x5000, RAM + 0x6000))
        m.write(RAM + 0x5000, 0x1111)
        m.write(RAM + 0x6000, 0x2222)
        refill(m, 0xffffffff, RAM + 0x1000)     # the last slot
        refill(m, PAGES, RAM + 0x1004)
        refill(m, 0, RAM + 0x1000)
        equal("the first page", m.read(VIEW), 0x2222)
        equal("the last page", m.read(VIEW + 0x7fff000), 0x1111)


# ------------------------------------------------------------------ sandbox

def test_sandbox():
    """What vp4r-vm puts QEMU in. The files are opened, never written."""
    for path in "/proc/sys/kernel/core_pattern", "/proc/sys/vm/drop_caches", \
            "/proc/sysrq-trigger", "/proc/self/oom_score_adj":
        try:
            os.close(os.open(path, os.O_WRONLY))
        except OSError:
            continue
        raise AssertionError(path + " can be written")
    result = subprocess.run(["unshare", "-U", "true"], capture_output=True)
    assert result.returncode, "a nested user namespace"
    with open("/proc/self/status") as f:
        status = dict(line.split(":", 1) for line in f)
    equal("capabilities", int(status["CapEff"], 16) | int(status["CapBnd"], 16), 0)
    with open("/proc/net/dev") as f:
        equal("network interfaces", len(f.readlines()) - 2, 1)      # lo
    with open("/proc/1/environ", "rb") as f:    # bubblewrap itself
        assert not f.read(), "the caller's environment is in sight"


# --------------------------------------------------------------------- EDMA

EDMA, EDMA_SPI = 0x43300000, 49


def param(m, channel, options, source, a, b, destination, source_b=0,
          destination_b=0, link=0xffff, reload=0, c=1):
    m.store(EDMA + 0x4000 + 32 * channel, struct.pack(
        "<IIHHIhhHHhhI", options, source, a, b, destination, source_b,
        destination_b, link, reload, 0, 0, c))


def test_edma_copy():
    """copies that fit one turn of the main loop, and one that does not"""
    with Machine("subaru-gen3") as m:
        data = os.urandom(4096)
        m.store(RAM + 0x10000, data)
        param(m, 3, 1 << 2 | 1 << 20 | 3 << 12, RAM + 0x10000, 16, 256,
              RAM + 0x20000, 16, 16)
        m.write(EDMA + 0x1010, 1 << 3)
        equal("small copy is done at once", m.read(EDMA + 0x1068), 1 << 3)
        assert m.load(RAM + 0x20000, 4096) == data, "small copy differs"
        entry = EDMA + 0x4000 + 32 * 7          # as the sound driver writes it
        m.write(entry, 1 << 2 | 1 << 20 | 7 << 12)
        m.write(entry + 4, RAM + 0x10000)
        m.write(entry + 12, RAM + 0x28000)
        for offset, value in ((8, 16), (10, 256), (16, 16), (18, 16),
                              (22, 0), (20, 0xffff), (28, 1)):
            m.commands("writew 0x%x %d" % (entry + offset, value))
        equal("counts written by halves", m.read(entry + 8), 256 << 16 | 16)
        m.write(EDMA + 0x1010, 1 << 7)
        assert m.load(RAM + 0x28000, 4096) == data, "copy set up by halves differs"
        big = os.urandom(16 * MIB)
        for i in range(0, len(big), MIB):
            m.store(RAM + 0x1000000 + i, big[i:i + MIB])
        param(m, 40, 1 << 2, RAM + 0x1000000, 4096, 4096,
              RAM + 0x8000000, 4096, 4096, c=3)
        param(m, 5, 1 << 20 | 5 << 12, RAM + 0x10000, 64, 1, RAM + 0x30000)
        m.write(EDMA + 0x1014, 1 << 8)
        m.write(EDMA + 0x1010, 1 << 5)          # may have to wait for it
        for _ in range(500):
            if m.read(EDMA + 0x1068) >> 5 & 1:
                break
            time.sleep(0.01)
        else:
            raise AssertionError("the waiting copy does not come")
        assert m.load(RAM + 0x30000, 64) == data[:64], "waiting copy differs"
        for i in range(0, len(big), MIB):
            assert m.load(RAM + 0x8000000 + i, MIB) == big[i:i + MIB], \
                "large copy differs at %d MiB" % (i // MIB)
        equal("frames left", m.read(EDMA + 0x4000 + 32 * 40 + 28), 2)
        equal("source, at the frame's start again",
              m.read(EDMA + 0x4000 + 32 * 40 + 4), RAM + 0x1000000)


def test_edma_stops_with_the_machine():
    """After the monitor's `stop` nothing of the machine goes on"""
    page, pages, target = 4096, 0xffff, RAM + 0x10000000
    with Machine("subaru-gen3") as m:
        m.store(RAM, b"\xaa" * page)
        param(m, 3, 1 << 2 | 1 << 20 | 3 << 12, RAM, page, pages, target,
              0, page)

        def copied():
            low, high = 0, pages            # the first page without the pattern
            while low < high:
                middle = (low + high) // 2
                if m.read(target + middle * page) == 0xaaaaaaaa:
                    low = middle + 1
                else:
                    high = middle
            return low
        m.write(EDMA + 0x1010, 1 << 3)
        m.qmp("stop")
        before = copied()
        assert before < pages, "the copy ended too early for this test"
        time.sleep(0.5)
        equal("pages copied while the machine stood still", copied() - before, 0)
        m.qmp("cont")
        for _ in range(1000):
            if m.read(EDMA + 0x1068) >> 3 & 1:
                break
            time.sleep(0.01)
        equal("pages copied in the end", copied(), pages)


def test_edma_huge():
    """64 transfers of 4 GiB, started by two register writes"""
    with Machine("subaru-gen3") as m:
        for size in (0xffff, 1):
            for channel in range(64):
                param(m, channel, 1 << 2, RAM, size, 0xffff, RAM + 0x100000)
            start = time.monotonic()
            m.write(EDMA + 0x1010, 0xffffffff)
            m.write(EDMA + 0x1014, 0xffffffff)
            m.qmp("query-status")
            took = time.monotonic() - start
            assert took < 0.5, "%d-byte pieces: the emulator stood still for " \
                "%.1f s" % (size, took)
            m.reset()
            equal("parameters after a reset", m.read(EDMA + 0x4008), 0)


def test_edma_starts_refills():
    """65,535 full refills of the page table, each started by 16 bytes"""
    with Machine("subaru-gen3") as m:
        m.store(RAM + 0x1000, struct.pack("<4I", 0, 0x7fff0000, 1,
                                          RAM + 0x100000))
        param(m, 3, 1 << 2, RAM + 0x1000, 16, 0xffff, DMM + 0x500)
        start = time.monotonic()
        m.write(EDMA + 0x1010, 1 << 3)
        for _ in range(20):
            m.qmp("query-status")
        took = time.monotonic() - start
        assert took < 1, "the emulator stood still for %.1f s" % took


def test_edma_starts_card_commands():
    """65,535 reads of 64 KiB from the card, each started by 12 bytes"""
    with tempfile.NamedTemporaryFile() as image:
        image.truncate(64 * MIB)
        with Machine("subaru-gen3", "-drive",
                     "if=sd,index=1,format=raw,file=" + image.name) as m:
            sd_command(m, 7, sd_identify(m))
            sd_command(m, 16, 512)
            m.store(RAM + 0x1000, struct.pack("<HHI", 0x23, 0, RAM + 0x100000))
            m.write(MMC1 + 0x228, 0x10)
            m.write(MMC1 + 0x258, RAM + 0x1000)
            m.store(RAM + 0x2000, struct.pack(
                "<3I", 128 << 16 | 512, 0, 18 << 24 | 1 << 21 | 2 << 16 | 0x37))
            param(m, 3, 1 << 2, RAM + 0x2000, 12, 0xffff, MMC1 + 0x204)
            start = time.monotonic()
            m.write(EDMA + 0x1010, 1 << 3)
            for _ in range(20):
                m.step()
                m.qmp("query-status")
            took = time.monotonic() - start
            assert took < 1, "the emulator stood still for %.1f s" % took


def test_edma_not_modelled():
    """What the model leaves out is in the log, once."""
    with Machine("vp4r", "-d", "unimp") as m:
        for channel, option in ((3, 1 << 22), (4, 1 << 23), (5, 1)):
            param(m, channel, option | channel << 12, RAM + 0x1000, 4, 1,
                  RAM + 0x2000)
            m.write(EDMA + 0x1010, 1 << channel)
        m.write(EDMA + 0x108c, 1)
        text = m.output()
        for what in ("chaining", "constant address mode", "QDMA"):
            equal(what, text.count("not modelled: " + what), 1)


def test_edma_reset():
    """the interrupt line falls with a reset"""
    with Machine("subaru-gen3") as m:
        param(m, 3, 1 << 20 | 3 << 12, RAM, 4, 1, RAM + 0x100)
        m.write(EDMA + 0x1060, 1 << 3)
        m.write(EDMA + 0x1010, 1 << 3)
        equal("interrupt", m.interrupt(EDMA_SPI), 1)
        m.reset()
        equal("interrupt after the reset", m.interrupt(EDMA_SPI), 0)


# ---------------------------------------------------------------- SD, eMMC

MMC1, MMC2 = 0x4809c000, 0x480b4000


def adma(m, block=512):
    """Start an ADMA2 read from the table at RAM + 0x1000. The command is one
    without a response, so that no card is needed."""
    m.write(MMC2 + 0x228, 0x10)
    m.write(MMC2 + 0x22c, 5)
    m.write(MMC2 + 0x258, RAM + 0x1000)
    m.write(MMC2 + 0x204, block | 1 << 16)
    m.write(MMC2 + 0x20c, 1 << 21 | 0x33)


def test_adma_link_to_itself():
    with Machine("subaru-gen3") as m:
        m.store(RAM + 0x1000, struct.pack("<HHI", 0x31, 0, RAM + 0x1000))
        adma(m)
        equal("table address: it runs", m.read(MMC2 + 0x258), RAM + 0x1000)
        equal("data line busy", m.read(MMC2 + 0x224) >> 1 & 1, 0)
        m.step(1000000)
        m.qmp("query-status")


def test_adma_empty():
    """descriptors that transfer nothing, all over the memory; no block size"""
    with Machine("subaru-gen3") as m:
        m.commands("memset 0x%x 0x1000000 0x01" % RAM)
        adma(m)
        m.step(1000000)
        m.qmp("query-status")
        assert m.read(MMC2 + 0x258) > RAM + 0x1000, "it does not run"
        m.write(MMC2 + 0x22c, 7 << 24 | 5)
        m.store(RAM + 0x1000, struct.pack("<HHI", 0x23, 0, RAM + 0x2000))
        adma(m, block=0x1000)
        m.step(1000000)
        m.qmp("query-status")


def test_hsmmc_soft_reset():
    with Machine("subaru-gen3") as m:
        m.write(MMC2 + 0x208, 0x1234)
        m.write(MMC2 + 0x12c, 0x600)
        m.write(MMC2 + 0x110, 2)
        equal("SD_ARG", m.read(MMC2 + 0x208), 0)
        equal("SD_CON", m.read(MMC2 + 0x12c), 0)
        equal("SYSSTATUS", m.read(MMC2 + 0x114), 1)


def sd_command(m, number, argument, response=2):
    """Return the response, or None after a timeout."""
    m.write(MMC1 + 0x22c, 5)
    m.write(MMC1 + 0x234, 0x317f8033)
    m.write(MMC1 + 0x230, 0xffffffff)
    m.write(MMC1 + 0x208, argument)
    m.write(MMC1 + 0x20c, number << 24 | response << 16)
    return None if m.read(MMC1 + 0x230) & 1 << 16 else m.read(MMC1 + 0x210)


def sd_identify(m):
    """Return the card's address."""
    sd_command(m, 0, 0, 0)
    equal("CMD8", sd_command(m, 8, 0x1aa), 0x1aa)
    for _ in range(5):
        sd_command(m, 55, 0)
        if sd_command(m, 41, 0x40300000) >> 31:
            break
        m.step(100000000)
    sd_command(m, 2, 0, 1)
    return sd_command(m, 3, 0) & 0xffff0000


def test_hsmmc_reset_keeps_card():
    """the controller's soft reset is not one of the card"""
    with tempfile.NamedTemporaryFile() as image:
        image.truncate(64 * MIB)
        with Machine("subaru-gen3", "-drive",
                     "if=sd,index=1,format=raw,file=" + image.name) as m:
            address = sd_identify(m)
            before = sd_command(m, 13, address)
            assert before is not None, "the card does not answer"
            m.write(MMC1 + 0x110, 2)
            after = sd_command(m, 13, address)
            assert after is not None, "the card has lost its address"
            equal("card status", after, before)


# ----------------------------------------------------------- register file

def test_register_memory():
    """writes to 32 MiB of registers without a model"""
    with Machine("subaru-gen3") as m:
        m.patience = 120
        before = m.memory()
        for i in range(32):
            m.commands("memset 0x%x 0x100000 0x5a" % (0x50000000 + i * MIB))
        grown = m.memory() - before
        assert grown < 64, "the emulator grew by %d MiB" % grown
        m.reset()
        m.write(0x4a002e00, 0xa5a5)
        equal("a register after a reset", m.read(0x4a002e00), 0xa5a5)


# --------------------------------------------------------------------- I2C

I2C4, DIRANA3 = 0x4807a000, 0x1c


def i2c_start(m, address):
    m.write(I2C4 + 0xac, address)
    m.write(I2C4 + 0x98, 1)
    m.write(I2C4 + 0xa4, 0x8601)
    return m.read(I2C4 + 0x24) & 2              # NACK


def test_i2c_reset():
    """a reset in the middle of a transfer frees the bus"""
    with Machine("vp4r") as m:
        for name, reset in (("system", m.reset),
                            ("soft", lambda: m.write(I2C4 + 0x10, 2))):
            equal("address without a device", i2c_start(m, 0x7a), 2)
            m.write(I2C4 + 0xa4, 0)
            equal("the tuner", i2c_start(m, DIRANA3), 0)
            reset()
            equal(name + " reset: address without a device",
                  i2c_start(m, 0x7a), 2)
            m.write(I2C4 + 0xa4, 0)
        m.write(I2C4 + 0x10, 2)
        equal("address register after a soft reset", m.read(I2C4 + 0xac), 0)


def test_i2c_stop_after_no_answer():
    """Nobody answers: QNX' driver then sets the stop bit and waits for the bus."""
    with Machine("vp4r") as m:
        equal("address without a device", i2c_start(m, 0x7a), 2)
        m.write(I2C4 + 0xa4, 0x8602)
        equal("bus free after the stop", m.read(I2C4 + 0x88) & 0x100, 0x100)
        m.write(I2C4 + 0x88, 0xffff)
        equal("and that only once", m.read(I2C4 + 0x88), 0)


def test_tuner_trace():
    """starts without a stop, with the tuner's trace on"""
    with Machine("vp4r", "-global", "saf775x.trace=on") as m:
        i2c_start(m, DIRANA3)
        for _ in range(1000):
            m.commands(*["writel 0x%x 0x8601" % (I2C4 + 0xa4)] * 100)
        m.write(I2C4 + 0xa4, 0)
        longest = max(map(len, m.output().splitlines()))
        assert "saf775x" in m.output(), "no trace"
        assert longest < 1000, "a trace line of %d bytes" % longest


# ------------------------------------------------------ soft and hard resets

def test_timer_reset():
    timer, spi = 0x48032000, 38
    with Machine("subaru-gen3") as m:
        def run():
            m.write(timer + 0x2c, 2)
            m.write(timer + 0x3c, 0xffffff00)
            m.write(timer + 0x38, 1)
            m.step(1000000)
            equal("interrupt", m.interrupt(spi), 1)
        run()
        m.reset()
        equal("interrupt after a reset", m.interrupt(spi), 0)
        run()
        m.write(timer + 0x38, 1)
        m.write(timer + 0x10, 1)
        equal("TCLR", m.read(timer + 0x38), 0)
        equal("TCRR", m.read(timer + 0x3c), 0)
        equal("interrupt enable", m.read(timer + 0x2c), 0)


def test_timer_late_interrupts():
    """Overflows are kept for a late guest, but only while it wants them"""
    timer, reload = 0x48032000, 0x100000000 - 1000
    with Machine("vp4r") as m:
        def acknowledged():
            times = 0
            while m.read(timer + 0x24) & 2 and times < 100:
                m.write(timer + 0x28, 2)
                times += 1
            return times

        def run():
            m.write(timer + 0x40, reload)
            m.write(timer + 0x3c, reload)
            m.write(timer + 0x38, 3)
            m.step(10 ** 9)
        run()
        equal("overflows without an interrupt", acknowledged(), 1)
        m.write(timer + 0x38, 0)
        m.write(timer + 0x2c, 2)
        run()
        assert acknowledged() > 10, "late interrupts are lost"
        run()
        m.write(timer + 0x38, 0)
        equal("overflows after a stop", acknowledged(), 1)
        run()
        m.write(timer + 0x3c, 0)
        equal("overflows after a new count", acknowledged(), 1)
        run()
        m.write(timer + 0x38, 1)
        equal("overflows after a change to one shot", acknowledged(), 1)


# 1000 times: starts the timer 64 counts before its overflow, waits until the
# count has wrapped and writes another reload value at once. How often the count
# went on from that value goes to RAM + 0x10, then 1 to RAM + 0x14.
RELOAD_PROGRAM = bytes.fromhex(
    "0281a0e3000002e3030844e30221a0e30172a0e33f30e0e30050a0e3fa6fa0e30010a0e33810"
    "80e5402080e53c3080e50310a0e3381080e53c4090e5030054e1fcffff2a407080e53c4090e5"
    "020054e101508532016056e2f0ffff1a105088e50110a0e3141088e5feffffea")


def test_timer_new_reload_value():
    """It counts from the next overflow on, not for one that has happened"""
    with Machine("vp4r", program=RELOAD_PROGRAM) as m:
        wait_for("the guest's timer", lambda: m.read(RAM + 0x14) == 1)
        equal("overflows with the later value", m.read(RAM + 0x10), 0)


def test_timer_single_shot():
    """One overflow, then the timer stands at 0 with its start bit clear"""
    timer = 0x48032000
    with Machine("vp4r") as m:
        m.write(timer + 0x2c, 2)
        m.write(timer + 0x3c, 0x100000000 - 1000)
        m.write(timer + 0x38, 1)
        m.step(10 ** 9)
        equal("TCLR", m.read(timer + 0x38), 0)
        equal("TCRR", m.read(timer + 0x3c), 0)
        equal("status", m.read(timer + 0x28), 2)
        m.write(timer + 0x28, 2)
        m.step(10 ** 9)
        equal("status after the acknowledge", m.read(timer + 0x28), 0)


def test_uart_soft_reset():
    uart = 0x48020000
    with Machine("subaru-gen3") as m:
        m.write(uart + 0x04, 5)
        m.write(uart + 0x0c, 3)
        m.write(uart + 0x54, 2)
        equal("LCR", m.read(uart + 0x0c), 0)
        equal("IER", m.read(uart + 0x04), 0)
        equal("SYSS", m.read(uart + 0x58), 1)


def uart4(path):
    """The four ports before it have nothing at the other end."""
    return ("-chardev", "socket,id=line,path=" + path,
            *("-serial", "null") * 3, "-serial", "chardev:line")


def test_uart_reader_gone():
    """The reader of the console ends: bytes are dropped, nothing spins"""
    uart, full = 0x4806e000, 0x44
    with tempfile.TemporaryDirectory() as directory:
        os.mkfifo(directory + "/line")
        reader = os.open(directory + "/line", os.O_RDONLY | os.O_NONBLOCK)
        with Machine("vp4r", "-chardev", "file,id=line,path=%s/line" % directory,
                     *("-serial", "null") * 3, "-serial", "chardev:line") as m:
            os.close(reader)
            for _ in range(200):
                m.write(uart, 0x41)
            equal("FIFO full", m.read(uart + full) & 1, 0)

            def used():
                with open("/proc/%d/stat" % m.process.pid) as f:
                    return sum(map(int, f.read().rsplit(")", 1)[1].split()[11:13]))
            before = used()
            time.sleep(1)
            assert used() - before < 50, "QEMU spins"


def test_uart_snapshot():
    """A snapshot with bytes in the FIFO: they go out, and the interrupt comes."""
    uart, busy, full, spi = 0x4806e000, 0x68, 0x44, 70
    with tempfile.TemporaryDirectory() as directory, \
            socket.socket(socket.AF_UNIX) as listener:
        listener.bind(directory + "/line")
        listener.listen(2)
        state = "file:%s/state" % directory
        with Machine("vp4r", *uart4(directory + "/line")) as m:
            unread = listener.accept()[0]
            m.write(uart + 4, 2)
            while not m.read(uart + full) & 1:
                m.write(uart, 0x41)
            equal("interrupt with a full FIFO", m.interrupt(spi), 0)
            m.qmp("migrate", uri=state)
            wait_for("the snapshot", lambda: m.qmp("query-migrate")["return"]
                     .get("status") == "completed", 60)
            unread.close()
        with Machine("vp4r", *uart4(directory + "/line"), "-incoming",
                     state) as m:
            line = listener.accept()[0]
            line.settimeout(5)
            wait_for("the start", lambda: m.qmp("query-status")["return"]
                     ["status"] not in ("inmigrate", "prelaunch"), 60)
            equal("bytes of the FIFO", len(line.recv(65536)), 64)
            wait_for("an empty FIFO", lambda: m.read(uart + busy) == 0)
            wait_for("the interrupt", lambda: m.interrupt(spi))


def test_uart_slow_reader():
    """A program that does not read must not stop the emulator: the port's FIFO
    fills, the guest sees it, and nothing that it accepted is lost."""
    uart, busy, full = 0x4806e000, 0x68, 0x44
    with tempfile.TemporaryDirectory() as directory, \
            socket.socket(socket.AF_UNIX) as listener:
        listener.bind(directory + "/line")
        listener.listen(1)
        with Machine("vp4r", *uart4(directory + "/line")) as m:
            line = listener.accept()[0]
            sent = bytearray()
            while not m.read(uart + full) & 1:
                chunk = bytes((len(sent) + i) * 7 & 0xff for i in range(32))
                for i in range(0, 32):
                    if m.read(uart + full) & 1:
                        break
                    m.write(uart, chunk[i])
                    sent.append(chunk[i])
                assert len(sent) < 4 << 20, "the port never gets full"
            equal("bytes in a full FIFO", m.read(uart + busy), 64)
            equal("transmitter empty", m.read(uart + 0x14) & 0x60, 0)
            m.write(uart, 0x55)                     # one too many: not taken
            assert "return" in m.qmp("query-status")
            got = bytearray()
            line.settimeout(5)
            while len(got) < len(sent):
                got += line.recv(65536)
            equal("what the reader got", bytes(got) == bytes(sent), True)
            wait_for("an empty FIFO", lambda: m.read(uart + busy) == 0)
            equal("transmitter empty", m.read(uart + 0x14) & 0x60, 0x60)


def test_rh850_nobody_reads():
    """The program at the SPI link has stopped."""
    spi = 0x48098000
    with Machine("vp4r") as m:
        m.write(spi + 0x12c, 3 << 14)
        for _ in range(400):
            m.commands(*("writel 0x%x 1" % (spi + 0x134),
                         "writel 0x%x 0" % (spi + 0x134)) * 100)
        assert "return" in m.qmp("query-status")
        got = b""
        m.rh850.settimeout(1)
        try:
            while True:
                got += m.rh850.recv(65536)
        except TimeoutError:
            pass
        equal("messages dropped", 0 < len(got) < 80000 and not any(got), True)
        m.write(spi + 0x134, 1)
        equal("the next one", m.rh850.recv(10), b"\0\0")


def spi_frame(m, number):
    """64 bytes each way through the EDMA; what arrived wrong, if anything"""
    spi, out, back = 0x48098000, RAM + 0x10000, RAM + 0x20000

    def receive(count):
        data = b""
        while len(data) < count:
            data += m.rh850.recv(count - len(data))
        return data
    miso = bytes(number * 3 + i * 7 & 0xff for i in range(64))
    mosi = bytes(number * 5 + i * 11 + 1 & 0xff for i in range(64))
    m.store(out, miso)
    m.store(back, bytes(64))
    param(m, 34, 34 << 12, out, 1, 64, spi + 0x138, 1, 0)
    param(m, 35, 1 << 20 | 35 << 12, spi + 0x13c, 1, 64, back, 0, 1)
    m.write(EDMA + 0x1074, 1 << 3)
    m.write(EDMA + 0x1034, 3 << 2)
    m.write(spi + 0x134, 0)
    m.write(spi + 0x12c, 3 << 14)
    m.write(spi + 0x134, 1)
    equal("armed", receive(2), b"\0\0")
    m.rh850.sendall(struct.pack("<H", 64) + mosi)
    time.sleep(0.002)
    m.rh850.settimeout(0.005)
    for _ in range(1000):
        m.qmp("query-status")
        m.step()
        try:
            size = receive(2)
            break
        except TimeoutError:
            pass
    m.rh850.settimeout(10)
    faults = []
    if receive(struct.unpack("<H", size)[0]) != miso:
        faults.append("sent bytes")
    if m.load(back, 64) != mosi:
        faults.append("received bytes")
    if not m.read(EDMA + 0x106c) >> 3 & 1:
        faults.append("completion")
    return faults


def test_rh850_frames_on_a_busy_host():
    """The host takes the CPU away from QEMU in the middle of frames."""
    with Machine("vp4r") as m:
        done = threading.Event()

        def interrupt():
            while not done.wait(random.uniform(0.0005, 0.003)):
                m.process.send_signal(signal.SIGSTOP)
                time.sleep(0.004)
                m.process.send_signal(signal.SIGCONT)
        thread = threading.Thread(target=interrupt)
        thread.start()
        try:
            for number in range(800):
                faults = spi_frame(m, number)
                assert not faults, "frame %d: wrong %s" % (number,
                                                           ", ".join(faults))
        finally:
            done.set()
            thread.join()


def test_gpio_soft_reset():
    gpio = 0x48055000
    with Machine("subaru-gen3") as m:
        m.write(gpio + 0x134, 0)
        m.write(gpio + 0x13c, 0xffff)
        m.write(gpio + 0x34, 1)
        m.write(gpio + 0x10, 2)
        equal("OE", m.read(gpio + 0x134), 0xffffffff)
        equal("DATAOUT", m.read(gpio + 0x13c), 0)
        equal("interrupt enable", m.read(gpio + 0x34), 0)
        equal("SYSCONFIG", m.read(gpio + 0x10) & 2, 0)


def test_rh850_link():
    """McSPI1 as slave: a soft reset disarms it; frames of a bad length"""
    spi = 0x48098000
    with Machine("vp4r") as m:
        m.write(spi + 0x12c, 3 << 14)
        m.write(spi + 0x134, 1)
        m.rh850.settimeout(5)
        equal("armed, bytes", len(m.rh850.recv(2)), 2)
        m.write(spi + 0x110, 2)
        equal("CH0CONF", m.read(spi + 0x12c), 0)
        equal("CH0CTRL", m.read(spi + 0x134), 0)
        m.rh850.sendall(struct.pack("<H", 512) + bytes(512))    # nobody armed
        m.rh850.sendall(struct.pack("<H", 0xffff) + bytes(600))
        m.step(1000000)
        m.qmp("query-status")


# ------------------------------------------------------ the virtual RH850

def rh850():
    from rh850 import Rh850
    return Rh850(lambda text, show=False: None, 5.0)


def test_rh850_messages():
    """every message that it knows, in all lengths, with odd contents"""
    from rh850 import IPC_REPLIES, PAYLOAD_MAX
    for (module, message), (name, _) in IPC_REPLIES.items():
        for size in range(PAYLOAD_MAX + 1):
            odd = [bytes(size), b"\xff" * size, os.urandom(size)]
            if size:
                odd += [bytes([kind]) + os.urandom(size - 1)
                        for kind in range(6)]
            for payload in odd:
                r = rh850()
                try:
                    r.message(module, message, payload)
                    r.clock_wanted = True
                    r.periodic(time.monotonic())
                    r.wall_clock.message(3)
                except Exception as error:
                    raise AssertionError("%s, %d bytes: %r"
                                         % (name, size, error)) from error


def test_rh850_queue():
    """a guest that asks for more than it fetches"""
    r = rh850()
    for _ in range(100000):
        r.message(8, 0x27, b"")
    assert len(r.queue) <= 4096, "%d answers wait" % len(r.queue)


# ------------------------------------------------------ the front panel

I2C5, TOUCH = 0x4807c000, 0x4a


class Panel(Machine):
    """The machine with ourselves as the car behind its front panel"""
    def __init__(self, *options, **more):
        self.sockets = tempfile.TemporaryDirectory()
        path = self.sockets.name + "/panel"
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(path)
            listener.listen(1)
            listener.settimeout(60)
            super().__init__("vp4r", "-chardev", "socket,id=car,path=" + path,
                             "-machine", "panel=car", *options, **more)
            self.car = listener.accept()[0]
        self.car.settimeout(0.3)
        lines = self.qmp("qom-get", path="/machine/peripheral/panel",
                         property="controls")["return"].splitlines()
        self.places = {name: (int(x), int(y))
                       for name, x, y in map(str.split, lines)}
        self.size = self.places.pop("size")

    def heard(self):
        """What the car has heard: [(control, value)]"""
        data = b""
        try:
            while part := self.car.recv(4096):
                data += part
        except TimeoutError:
            pass
        assert len(data) % 2 == 0, "half a message: " + data.hex()
        return list(struct.iter_unpack("<Bb", data))

    def pointer(self, x, y, down=None, wheel=None):
        """The button comes first, as in SDL's events."""
        events = []
        if down is not None:
            events.append({"type": "btn", "data": {"button": "left",
                                                   "down": down}})
        if wheel:
            events.append({"type": "btn", "data": {"button": "wheel-" + wheel,
                                                   "down": True}})
        for axis, pixel, length in zip("xy", (x, y), self.size):
            events.append({"type": "abs", "data": {
                "axis": axis, "value": round((pixel + 0.5) * 32767 / length)}})
        reply = self.qmp("input-send-event", device="panel", events=events)
        assert "return" in reply, reply

    def click(self, name):
        self.pointer(*self.places[name], down=True)
        self.pointer(*self.places[name], down=False)

    def picture(self, device):
        """(width, height, pixels) of a console"""
        path = self.directory.name + "/picture"
        self.qmp("screendump", filename=path, device=device)
        with open(path, "rb") as f:
            _, width, height, _, pixels = f.read().split(maxsplit=4)
        return int(width), int(height), pixels

    def touches(self):
        """The messages that wait in the touch controller"""
        def transfer(count, control, data=()):
            self.write(I2C5 + 0xac, TOUCH)
            self.write(I2C5 + 0x98, count)
            self.write(I2C5 + 0xa4, control)
            for byte in data:
                self.write(I2C5 + 0x9c, byte)
        messages = []
        while True:
            transfer(2, 0x8601, (0x01, 0x01))   # the message processor
            transfer(9, 0x8403)
            message = bytes(self.read(I2C5 + 0x9c) & 0xff for _ in range(9))
            if message[0] == 0xff:
                return messages
            messages.append(message)


def test_panel_buttons():
    """Each control tells the car its number; a held one is released once."""
    with Panel() as m:
        equal("the start is told", (0, 0) in m.heard(), True)
        numbers = set()
        for name in m.places:
            if name in ("volume", "tune", "fan"):
                continue
            m.click(name)
            heard = m.heard()
            assert len(heard) == 2, "%s: %s" % (name, heard)
            (number, down), (released, up) = heard
            assert number == released and (down, up) == (1, 0), (name, heard)
            numbers.add(number)
        equal("controls with a number of their own", len(numbers), 16)
        m.pointer(*m.places["mute"], down=True)
        m.pointer(*m.places["ac"])              # the hand slips off
        m.pointer(*m.places["ac"], down=False)
        heard = m.heard()
        assert [value for _, value in heard] == [1, 0], heard
        equal("the same button", heard[0][0], heard[1][0])
        m.pointer(240, m.places["mute"][1], down=True)      # between them
        m.pointer(240, m.places["mute"][1], down=False)
        equal("beside the buttons", len(m.heard()), 0)


def test_panel_knobs():
    """The wheel, a click beside the cap, and dragging round"""
    with Panel() as m:
        m.heard()
        for name in ("volume", "tune", "fan"):
            x, y = m.places[name]
            m.pointer(x, y, wheel="up")
            m.pointer(x, y, wheel="down")
            (number, right), (_, left) = m.heard()
            assert (right, left) == (1, -1), name
            for side in (1, -1):
                m.pointer(x + side * 70, y, down=True)
                m.pointer(x + side * 70, y, down=False)
                assert m.heard() == [(number, side)], (name, side)
            m.pointer(x + 70, y, down=True)
            for dx, dy in ((50, 50), (0, 70), (-50, 50), (-70, 0)):
                m.pointer(x + dx, y + dy)
            m.pointer(x - 70, y, down=False)
            turned = m.heard()
            assert {control for control, _ in turned} == {number}, turned
            steps = sum(value for _, value in turned)
            assert 11 <= steps <= 12, "%s: %d steps in half a turn" % (name,
                                                                       steps)
        m.pointer(10, m.size[1] - 10, wheel="up")
        equal("the wheel beside the knobs", len(m.heard()), 0)


def test_panel_touch():
    """The radio's part of the picture is the touch panel, and only that."""
    with Panel() as m:
        m.touches()
        m.heard()
        m.click("mute")
        equal("touches by a button", len(m.touches()), 0)
        m.heard()
        m.pointer(300, 200, down=True)
        m.pointer(500, m.places["mute"][1])     # down onto the panel
        m.pointer(500, m.places["mute"][1], down=False)
        messages = m.touches()
        equal("contacts", [t[1] for t in messages] == [0x94, 0x91, 0x15], True)
        # the radio's picture is in the middle; the sensor has 1024x768 points
        width, height, _ = m.picture("screen")
        x, y = struct.unpack_from("<2H", messages[0], 2)
        x, y = x * width / 1024 + (m.size[0] - width) / 2, y * height / 768
        assert abs(x - 300) < 3 and abs(y - 200) < 3, "at %d, %d" % (x, y)
        equal("buttons by a touch", len(m.heard()), 0)
        # the radio's own console goes on as before
        events = [{"type": "btn", "data": {"button": "left", "down": True}}]
        m.qmp("input-send-event", events=events)
        equal("a touch without the panel", len(m.touches()), 1)
        equal("and the panel", len(m.heard()), 0)


def test_panel_lamps():
    """The lamps are as the car says; bytes that are no message change nothing"""
    def lamps(mask):
        return bytes((0x5a, mask, ~mask & 0xff))
    with Panel() as m:
        width, height, dark = m.picture("panel")
        equal("the radio alone is smaller", m.picture("screen")[1] < height,
              True)

        def shows(what):
            wait_for(what, lambda: m.picture("panel")[2] != dark)
        m.car.sendall(lamps(0x7f))
        shows("light")
        m.car.sendall(lamps(0))
        wait_for("dark", lambda: m.picture("panel")[2] == dark)
        m.car.sendall(bytes((0x5a, 0x7f, 0x7f)) + b"\0\0" + b"\x5a" * 999)
        m.car.sendall(bytes(n & 0x55 for n in range(65536)))
        time.sleep(0.3)
        equal("still dark", m.picture("panel")[2] == dark, True)
        m.car.sendall(b"\x5a" + lamps(1))       # and it finds the next one
        shows("light after rubbish")
        # nothing changes while the machine stands still
        lit = m.picture("panel")[2]
        m.qmp("stop")
        m.car.sendall(lamps(0))
        time.sleep(0.3)
        equal("the same in a stopped machine", m.picture("panel")[2] == lit,
              True)
        m.qmp("cont")
        wait_for("dark", lambda: m.picture("panel")[2] == dark)


def test_panel_reset():
    with Panel() as m:
        dark = m.picture("panel")[2]
        m.car.sendall(b"\x5a\x7f\x80")
        wait_for("light", lambda: m.picture("panel")[2] != dark)
        m.pointer(*m.places["driver-warmer"], down=True)
        m.heard()
        m.reset()
        equal("the car is told", m.heard()[-1] == (0, 0), True)
        equal("dark, nothing pressed", m.picture("panel")[2] == dark, True)
        m.pointer(*m.places["driver-warmer"], down=False)
        equal("a release of what is not pressed", len(m.heard()), 0)
        m.click("driver-warmer")
        equal("pressed again", len(m.heard()), 2)


def test_panel_stopped():
    """QEMU drops what the pointer does while the machine stands still, so the
    release of a button may get lost: it is let go when the machine goes on."""
    with Panel() as m:
        m.heard()
        m.pointer(*m.places["ac"], down=True)
        m.qmp("stop")
        equal("while it stands still", len(m.heard()), 1)
        m.qmp("cont")
        heard = m.heard()
        assert len(heard) == 1 and heard[0][1] == 0, heard


def test_panel_snapshot():
    """A button held and lamps lit: they stay lit, and the button is let go."""
    with tempfile.TemporaryDirectory() as directory:
        state = "file:%s/state" % directory
        with Panel() as m:
            m.car.sendall(b"\x5a\x08\xf7")
            m.pointer(*m.places["passenger-cooler"], down=True)
            number = m.heard()[-1][0]
            held = m.picture("panel")[2]
            m.qmp("migrate", uri=state)
            wait_for("the snapshot", lambda: m.qmp("query-migrate")["return"]
                     .get("status") == "completed", 60)
        with Panel("-incoming", state) as m:
            wait_for("the start", lambda: m.qmp("query-status")["return"]
                     ["status"] not in ("inmigrate", "prelaunch"), 60)
            m.qmp("cont")
            equal("released", (number, 0) in m.heard(), True)
            lit = m.picture("panel")[2]
            equal("not held any more", lit != held, True)
            m.car.sendall(b"\x5a\x00\xff")
            wait_for("dark", lambda: m.picture("panel")[2] != lit)


def test_panel_nobody_reads():
    """The car's program has stopped, and then it ends."""
    with Panel() as m:
        for _ in range(20000 // 20):
            events = [{"type": "btn", "data": {"button": "left", "down": down}}
                      for down in (True, False)]
            for event in events * 10:
                m.lines.write(json.dumps({
                    "execute": "input-send-event", "arguments": {
                        "device": "panel", "events": [event]}}) + "\n")
            m.lines.flush()
            for _ in range(20):
                m.lines.readline()
        m.pointer(*m.places["mute"], down=True)
        m.pointer(*m.places["mute"], down=False)
        before = m.memory()
        for _ in range(2000):
            m.click("mute")
        assert m.memory() - before < 16, "the emulator grows"
        assert "return" in m.qmp("query-status")
        m.car.close()
        for _ in range(100):
            m.click("mute")
        equal("the picture", m.picture("panel")[0], m.size[0])


def test_car():
    """The climate unit: any press and request leaves it in a state that the
    radio's message can carry, and that message has exactly its 36 bytes."""
    import car
    import rh850
    r = rh850.Rh850(lambda text, show=False: None, 5.0)
    here, r.panel_socket = socket.socketpair(socket.AF_UNIX)
    here.settimeout(1)
    r.message(6, 0x43, b"")
    module, message, info = r.queue.pop()
    equal("the climate is told", (module, message, len(info)) == (6, 0x41, 36),
          True)
    r.control(car.DRIVER_WARMER, 1)
    equal("half a degree more", r.queue.pop()[2][3], info[3] + 1)
    r.periodic(time.monotonic() + 1)
    equal("held", r.queue.pop()[2][3], info[3] + 2)
    r.control(car.DRIVER_WARMER, 0)
    r.periodic(time.monotonic() + 9)
    equal("released", r.car.climate.driver, info[3] + 2)
    r.control(car.REAR_DEFROST, 1)
    lamps = here.recv(4096)[-3:]
    equal("its lamp", lamps[1] >> car.LAMP_REAR_DEFROST & 1, 1)
    equal("the check byte", lamps[1] ^ lamps[2], 0xff)
    r.queue.clear()
    r.control(car.ESC_OFF, 1)
    equal("the lamp of ESC OFF", here.recv(4096)[1] >> car.LAMP_ESC_OFF & 1, 1)
    equal("the radio is not told", len(r.queue), 0)
    r.car.climate.sync = True
    r.message(6, 0x42, b"\x18\x20\0\0")
    equal("both zones", r.car.climate.passenger, 0x20)
    here.setblocking(False)
    for step in range(20000):
        if step & 1:
            r.panel_receive(os.urandom(random.randrange(5)))
        else:
            r.message(6, 0x42, bytes((random.randrange(256),
                                      random.randrange(256))) + bytes(2))
        r.queue.clear()
        info = r.car.climate.info()
        assert len(info) == 36 and info[10] <= 7 and info[11] in range(1, 6)
        assert 15 <= info[3] <= 41 and 15 <= info[5] <= 41, info.hex()
        try:
            here.recv(4096)
        except BlockingIOError:
            pass
    state = json.loads(json.dumps(r.car.save()))
    copy = car.Car()
    copy.load(state)
    equal("saved and loaded", copy.save() == r.car.save(), True)


def test_car_driving():
    """What "vp4r-vm car" says reaches vs_can, at once and then again and again;
    what it cannot mean is left out."""
    from rh850 import SIGNAL_PERIOD
    r = rh850()
    r.drive(b"gear D")
    equal("vs_can is not up yet", len(r.queue), 0)
    r.message(6, 0x96, b"\0\0\0\1")
    r.queue.clear()
    for text, signal, value in ((b"gear R", 385, "01000000"),
                                (b"light day", 391, "01000000"),
                                (b"light night", 391, "00000000"),
                                (b"speed 50", 55, "0000000000" "0000190000000000")):
        r.drive(text)
        data = bytes.fromhex(value)
        equal(text, r.queue.pop(), (6, 0x97, struct.pack("<HB", signal, len(data))
                                    + data))
    r.signal_at = 0
    r.periodic(time.monotonic())
    equal("repeated", sum(message[1] == 0x97 for message in r.queue), 3)
    r.queue.clear()
    late = rh850()                              # nothing was said before vs_can was up
    late.message(6, 0x96, b"\0\0\0\1")
    late.drive(b"speed 50")
    late.queue.clear()
    late.periodic(time.monotonic() + SIGNAL_PERIOD)
    equal("the first one repeated", [message[1] for message in late.queue
                                     if message[1] == 0x97], [0x97])
    for odd in (b"", b"gear", b"gear X", b"speed -1", b"speed nan", b"speed inf",
                b"light 1", b"wing up", b"\xff\xfe up", b"gear D D"):
        r.drive(odd)
        equal(odd, len(r.queue), 0)


# ------------------------------------------------------ Bluetooth

def test_bluetooth_vendor_commands():
    """the Qualcomm commands in all short lengths"""
    from bt_qca import OP_EDL, OP_SET_BAUD, SOC_VERSIONS, QcaVendor
    for soc in SOC_VERSIONS:
        for opcode in (OP_EDL, OP_SET_BAUD):
            chip = QcaVendor(lambda data: None, lambda delay, call: call(),
                             lambda text: None, soc, lambda address: None)
            for first in range(256):
                for size in range(6):
                    rest = [size - 2] + [0] * (size - 2) if size > 1 else []
                    chip.command(opcode, bytes([first, *rest][:size]))


# -------------------------------------------------------------------- McASP

MCASP3, MCASP3_DATA, DREQ = 0x48468000, 0x46000000, 0x4a002c78


def samples(name):
    """the data of a WAV file with 16-bit samples"""
    with open(name, "rb") as f:
        header, data = f.read(44), f.read()
    assert header[:4] == b"RIFF" and header[36:40] == b"data", "no WAV file"
    equal("bytes by the header", struct.unpack("<I", header[40:])[0], len(data))
    return data


def ring(m, channel, source, options, buffers, to_port):
    """two sets that link to each other, 1024 bytes each, 64 with each event"""
    m.commands("writew 0x%x %d" % (DREQ + channel * 2, source))
    for i, (entry, buffer) in enumerate(((channel, 0), (100 + channel, 1),
                                         (164 + channel, 0))):
        link = 0x4000 + 32 * ((164 if buffer else 100) + channel)
        if to_port:
            param(m, entry, options, buffers + buffer * 1024, 2, 32, MCASP3_DATA,
                  2, 0, link, 32, 16)
        else:
            param(m, entry, options, MCASP3_DATA, 2, 32, buffers + buffer * 1024,
                  0, 2, link, 32, 16)


def set_frame_steps(m, channel, source, destination):
    for entry in (channel, 100 + channel, 164 + channel):
        m.write(EDMA + 0x4000 + 32 * entry + 24, destination << 16 | source)


def test_mcasp():
    """what the EDMA feeds the port in a ring is in the WAV file, bit for bit"""
    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path) as m:
        data = os.urandom(2048)
        m.store(RAM + 0x10000, data)
        m.store(RAM + 0x20000, b"\xff" * 2048)
        options = 1 << 2 | 1 << 20
        ring(m, 58, 133, options | 58 << 12, RAM + 0x10000, True)
        ring(m, 59, 132, options | 59 << 12, RAM + 0x20000, False)
        set_frame_steps(m, 58, 64, 0)
        set_frame_steps(m, 59, 0, 64)
        for half in (0x60, 0xa0):               # I2S, 16 bits in slots of 32
            m.write(MCASP3 + half + 0x04, 0xffff)
            m.write(MCASP3 + half + 0x08, 0x80f4)
            m.write(MCASP3 + half + 0x0c, 0x110)
            m.write(MCASP3 + half + 0x18, 3)
        m.write(EDMA + 0x1064, 3 << 26)
        m.write(MCASP3 + 0x1000, 1 << 16 | 32 << 8 | 1)
        m.write(MCASP3 + 0x1008, 1 << 16 | 32 << 8 | 1)
        m.write(MCASP3 + 0x180, 1)
        m.write(MCASP3 + 0x184, 2)
        m.write(MCASP3 + 0xa0, 0x400)
        equal("asks for data", m.read(MCASP3 + 0xc0), 0x20)
        m.write(EDMA + 0x1034, 1 << 26)         # after the request
        equal("words in the FIFO", m.read(MCASP3 + 0x1004), 64)
        equal("has data", m.read(MCASP3 + 0xc0), 0)
        m.write(EDMA + 0x1034, 1 << 27)
        m.write(MCASP3 + 0xa0, 0xc00)
        m.write(MCASP3 + 0x60, 0x0c)
        completed = 0
        for _ in range(64):
            m.step(1000000)
            pending = m.read(EDMA + 0x106c)
            equal("completion interrupt", m.interrupt(EDMA_SPI), pending != 0)
            m.write(EDMA + 0x1074, pending)
            completed |= pending
        equal("both completed", completed, 3 << 26)
        assert m.load(RAM + 0x20000, 2048) == bytes(2048), "received no silence"
        equal("no underrun", m.read(MCASP3 + 0xc0) & 1, 0)
        m.write(EDMA + 0x102c, 1 << 26)         # stop: let it run dry
        m.write(MCASP3 + 0xbc, 1)
        m.step(5000000)
        equal("empty FIFO", m.read(MCASP3 + 0x1004), 0)
        equal("underrun", m.read(MCASP3 + 0xc0), 0x21)
        m.write(MCASP3 + 0xa0, 0)
        m.write(MCASP3 + 0x60, 0)
        m.qmp("quit")
        m.process.wait()
        sent = samples(path + "/mcasp3-1.wav")
        assert len(sent) > 64 * 192, "%d bytes in 64 ms" % len(sent)
        assert len(sent) < 75 * 192, "%d bytes in 69 ms" % len(sent)
        for i in range(0, 64 * 192, 2048):
            size = min(2048, 64 * 192 - i)
            assert sent[i:i + size] == data[:size], "differs at %d" % i


def test_mcasp_real_time():
    """the driver's own accesses raise the events; the emulator stands still
    for a while: nothing is lost and nothing comes at more than the bit rate"""
    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path,
                 program=struct.pack("<I", 0xeafffffe)) as m:       # b .
        data = os.urandom(2048)
        m.store(RAM + 0x10000, data)
        ring(m, 58, 133, 1 << 2 | 1 << 20 | 58 << 12, RAM + 0x10000, True)
        set_frame_steps(m, 58, 64, 0)
        m.write(EDMA + 0x1064, 1 << 26)
        m.write(EDMA + 0x1034, 1 << 26)         # first the event, then the port
        for offset, value in ((0xa4, 0xffff), (0xa8, 0x80f4), (0xac, 0x110),
                              (0xb8, 3), (0x1000, 1 << 16 | 32 << 8 | 1),
                              (0x180, 1)):
            m.write(MCASP3 + offset, value)
        start = time.monotonic()
        m.write(MCASP3 + 0xa0, 0x400)
        m.write(MCASP3 + 0xa0, 0xc00)
        for _ in range(3):
            for _ in range(300):
                m.write(MCASP3 + 0xc0, 0x1)
                m.write(EDMA + 0x1074, 1 << 26)
            m.process.send_signal(signal.SIGSTOP)
            time.sleep(0.3)
            m.process.send_signal(signal.SIGCONT)
        for _ in range(300):
            m.write(MCASP3 + 0xc0, 0x1)
            m.write(EDMA + 0x1074, 1 << 26)
        m.write(MCASP3 + 0xa0, 0)
        most = (time.monotonic() - start) * 192000 + 2048
        m.qmp("quit")
        m.process.wait()
        sent = samples(path + "/mcasp3-1.wav")
        assert 8192 < len(sent) < most, "%d bytes, at most %d fit" % (
            len(sent), most)
        for i in range(0, len(sent), 2048):
            piece = sent[i:i + 2048]
            assert piece == data[:len(piece)], "differs at %d of %d" % (
                i, len(sent))


def test_mcasp_slow_cpu():
    """a second block never ends before the CPU has handled the end of the first;
    without any handling the port goes on after a while"""
    def sent():
        return os.path.getsize(path + "/mcasp3-1.wav") - 44

    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path) as m:
        ring(m, 58, 133, 1 << 2 | 1 << 20 | 58 << 12, RAM + 0x10000, True)
        set_frame_steps(m, 58, 64, 0)
        m.write(EDMA + 0x1064, 1 << 26)
        m.write(EDMA + 0x1034, 1 << 26)
        for offset, value in ((0xa4, 0xffff), (0xa8, 0x80f4), (0xac, 0x110),
                              (0xb8, 3), (0x1000, 1 << 16 | 32 << 8 | 1),
                              (0x180, 1), (0xa0, 0x400), (0xa0, 0xc00)):
            m.write(MCASP3 + offset, value)
        m.step(6000000)                         # a block takes 5.3 ms
        equal("first block done", m.read(EDMA + 0x106c), 1 << 26)
        for mask in (False, True):
            if mask:                            # pending no more, but masked
                m.write(EDMA + 0x105c, 1 << 26)
                m.write(EDMA + 0x1074, 1 << 26)
            m.step(100000000)
            equal("arrays left", m.read(EDMA + 0x4000 + 32 * 58 + 28), 1)
            equal("no underrun", m.read(MCASP3 + 0xc0) & 1, 0)
        m.write(EDMA + 0x1064, 1 << 26)
        m.step(1000000)
        equal("second block done", m.read(EDMA + 0x106c), 1 << 26)
        for _ in range(500):                    # no more handling
            m.step(1000000)
        m.write(MCASP3 + 0xa0, 0)
        m.qmp("quit")
        m.process.wait()
        assert 0.2 * 192000 < sent() < 0.3 * 192000, "%d bytes" % sent()


def test_mcasp_restart():
    """stopped in the middle of a frame: the next start begins with a frame"""
    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path) as m:
        data = b"".join(struct.pack("<H", n + 1) for n in range(1024))
        m.store(RAM + 0x10000, data)
        for offset, value in ((0xa4, 0xffff), (0xa8, 0x80f4), (0xac, 0x110),
                              (0xb8, 3), (0x180, 1)):
            m.write(MCASP3 + offset, value)
        for turn in range(6):
            ring(m, 58, 133, 1 << 2 | 58 << 12, RAM + 0x10000, True)
            set_frame_steps(m, 58, 64, 0)
            m.write(MCASP3 + 0x1000, 1 << 16 | 32 << 8 | 1)
            m.write(EDMA + 0x1034, 1 << 26)
            m.write(MCASP3 + 0xa0, 0x400)
            m.write(MCASP3 + 0xa0, 0xc00)
            m.step(1000000 + turn * 10417)      # one slot more each time
            m.write(EDMA + 0x102c, 1 << 26)
            m.write(MCASP3 + 0xa0, 0)
            m.write(MCASP3 + 0x1000, 0)
        m.qmp("quit")
        m.process.wait()
        sent = samples(path + "/mcasp3-1.wav")
        starts = [i for i in range(0, len(sent), 2) if sent[i:i + 2] == data[:2]]
        equal("starts", len(starts), 6)
        assert not any(i % 4 for i in starts), "starts at %r" % starts
        pieces = [sent[i:j] for i, j in zip(starts, starts[1:] + [None])]
        odd = 0
        for piece in pieces:
            whole = piece.rstrip(b"\0")
            whole += b"\0" * (len(whole) % 2)
            equal("sent samples", whole, data[:len(whole)])
            assert len(piece) - len(whole) in (0, 2), "wrong filling"
            odd += len(whole) % 4 == 2
        assert odd, "no stop within a frame: nothing tested"


def wav(data, channels=1, rate=48000, bits=16, form=1, frame=None, size=None,
        before=b""):
    """A WAV file, also one that is wrong"""
    if frame is None:
        frame = channels * bits // 8
    header = struct.pack("<HHIIHH", form, channels, rate, rate * frame & 0xffffffff,
                         frame, bits)
    if size is None:
        size = len(data)
    return (b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE" + before +
            b"fmt " + struct.pack("<I", 16) + header +
            b"data" + struct.pack("<I", size) + data)


def pcm(values):
    return struct.pack("<%dh" % len(values), *values)


class Ear:
    """McASP3 as the radio uses it for the microphone: I2S, 16 bits in two slots
    of 32, in blocks of 256 frames"""

    def __init__(self, m):
        self.m, self.half = m, 0
        ring(m, 59, 132, 1 << 2 | 1 << 20 | 59 << 12, RAM + 0x20000, False)
        set_frame_steps(m, 59, 0, 64)
        for offset, value in ((0x64, 0xffff), (0x68, 0x180f4), (0x6c, 0x111),
                              (0x78, 3)):
            m.write(MCASP3 + offset, value)
        m.write(EDMA + 0x1064, 1 << 27)
        m.write(EDMA + 0x1034, 1 << 27)

    def open(self, on=True):
        for offset, value in ((0x1008, 1 << 16 | 32 << 8 | 1), (0x184, 2),
                              (0x60, 0xc)) if on else ((0x60, 0), (0x1008, 0)):
            self.m.write(MCASP3 + offset, value)

    def block(self):
        """The next block, which has to come within the time of two"""
        for _ in range(110):
            if self.m.read(EDMA + 0x106c) & 1 << 27:
                break
            self.m.step(100000)
        else:
            raise AssertionError("no block in 11 ms")
        self.m.write(EDMA + 0x1074, 1 << 27)
        data = self.m.load(RAM + 0x20000 + self.half * 1024, 1024)
        self.half ^= 1
        return struct.unpack("<512h", data)

    def hear(self, blocks):
        """left and right"""
        heard = sum((self.block() for _ in range(blocks)), ())
        return heard[::2], heard[1::2]


def say(m, name):
    return m.qmp("qom-set", path="/machine", property="microphone", value=name)


def test_microphone():
    """the port receives the file's own samples, from the first one on, in time and
    without a gap; then silence, and at the next opening the file again"""
    sound = [n * 7 % 60001 - 30000 for n in range(2000)]
    with tempfile.TemporaryDirectory() as path:
        with open(path + "/a.wav", "wb") as f:
            f.write(wav(pcm(sound)))
        with open(path + "/b.wav", "wb") as f:
            f.write(wav(pcm(sound), channels=2))
        with Machine("vp4r", "-machine", "microphone=%s/a.wav" % path) as m:
            ear = Ear(m)
            m.step(100000000)
            equal("listens", m.qmp("qom-get", path="/machine",
                                   property="microphone-listens")["return"], False)
            ear.open()
            start = int(m.commands("clock_step 1"))
            left, right = ear.hear(12)
            took = int(m.commands("clock_step 1")) - start
            assert abs(took - 3072 * 1e9 / 48000) < 2e6, "takes %d ns" % took
            equal("listens", m.qmp("qom-get", path="/machine",
                                   property="microphone-listens")["return"], True)
            for name, heard in (("left", left), ("right", right)):
                equal(name, list(heard), sound + [0] * 1072)
            equal("no overrun", m.read(MCASP3 + 0x80) & 1, 0)

            say(m, path + "/b.wav")             # now, and with two channels
            left, right = ear.hear(6)
            begin = left.index(sound[0])
            assert begin <= 288, "begins after %d frames" % begin
            equal("left", list(left[begin:begin + 1000]), sound[::2])
            equal("right", list(right[begin:begin + 1000]), sound[1::2])
            assert not any(left[:begin] + left[begin + 1000:]), "no silence"

            for part in range(8):               # wherever in a frame it is given
                say(m, "")
                ear.hear(3)
                m.step(1 + part * 2604)
                say(m, path + "/a.wav")
                left, right = ear.hear(4)
                begin = left.index(sound[0])
                for name, heard in (("left", left), ("right", right)):
                    equal(name, list(heard[begin:begin + 700]), sound[:700])
                    assert not any(heard[:begin]), "no silence before it"

            for pause, first in ((100000, None), (1500000000, sound[0])):
                say(m, path + "/a.wav")
                ear.hear(3)
                ear.open(False)                 # in a short break time goes on
                m.step(pause)
                ear = Ear(m)
                ear.open()
                left, _ = ear.hear(1)
                equal("in one piece", list(left), sound[sound.index(left[0]):][:256])
                if first is None:
                    assert left[0] > sound[400], "begins again"
                else:
                    equal("begins again", left[0], first)
            for part in range(8):               # given in a short break
                m.step(1 + part * 2604)
                ear.open(False)
                say(m, path + "/a.wav")
                m.step(100000000)
                ear = Ear(m)
                ear.open()
                equal("begins with the first", list(ear.hear(1)[0]), sound[:256])
            say(m, "")
            ear.hear(2)
            assert not any(ear.hear(4)[0]), "not silent"


def test_microphone_rates():
    """files with another rate and format: the right pitch and level, no gaps"""
    def tone(rate, scale, offset=0):
        return [offset + scale * math.sin(2 * math.pi * 1000 * n / rate)
                for n in range(rate // 5)]

    def packed(form, values):
        return struct.pack("<%d%s" % (len(values), form), *values)

    files = [
        (1, 16, 44100, packed("h", [round(v) for v in tone(44100, 8192)])),
        (1, 16, 8000, packed("h", [round(v) for v in tone(8000, 8192)])),
        (1, 8, 16000, packed("B", [round(v) for v in tone(16000, 32, 128)])),
        (1, 24, 96000, b"".join(packed("i", [round(v)])[:3]
                                for v in tone(96000, 1 << 21))),
        (1, 32, 192000, packed("i", [round(v) for v in tone(192000, 1 << 29)])),
        (3, 32, 48000, packed("f", tone(48000, 0.25))),
    ]
    with tempfile.TemporaryDirectory() as path, Machine("vp4r") as m:
        ear = Ear(m)
        ear.open()
        for form, bits, rate, data in files:
            with open(path + "/a.wav", "wb") as f:
                f.write(wav(data, rate=rate, bits=bits, form=form))
            assert "return" in say(m, path + "/a.wav"), "refused"
            heard = ear.hear(24)[0][1024:]      # past the start, 107 ms
            real, imaginary = (2 / len(heard) * sum(
                v * wave(2 * math.pi * n / 48) for n, v in enumerate(heard))
                for wave in (math.cos, math.sin))
            level = math.hypot(real, imaginary)
            assert abs(level - 8192) < 200, "%d Hz: level %.0f" % (rate, level)
            rest = max(abs(v - real * math.cos(2 * math.pi * n / 48) -
                           imaginary * math.sin(2 * math.pi * n / 48))
                       for n, v in enumerate(heard))
            assert rest < (200 if bits == 8 else 20), "%d Hz: %.0f is no tone" % (
                rate, rest)


def test_microphone_bad_files():
    """a wrong file is refused with a reason, and what plays goes on"""
    good = pcm([1000] * 48000)
    extensible = (b"RIFF\0\0\0\0WAVEfmt " + struct.pack("<I", 40) +
                  struct.pack("<HHIIHHHHIH14x", 0xfffe, 1, 48000, 96000, 2, 16,
                              22, 16, 4, 1) + b"data" + struct.pack("<I", 4) +
                  pcm([5, 6]))
    refused = {
        "empty": b"", "short": b"RIFF", "text": b"no sound at all, only text",
        "no chunks": wav(good)[:12], "half a chunk header": wav(good)[:15],
        "format cut off": wav(good)[:30], "no samples": wav(good)[:44],
        "no data chunk": wav(good)[:36], "half a sample": wav(good)[:45],
        "no channels": wav(good, channels=0),
        "no channels, some bytes": wav(good, channels=0, frame=2),
        "no bytes": wav(good, frame=0), "wrong bytes": wav(good, frame=4),
        "many channels": wav(good, channels=65535, frame=65534),
        "no bits": wav(good, bits=0), "12 bits": wav(good, bits=12),
        "65535 bits": wav(good, bits=65535, frame=2),
        "no rate": wav(good, rate=0), "rate": wav(good, rate=0xffffffff),
        "compressed": wav(good, form=2), "float of 16 bits": wav(good, form=3),
        "extensible, too short": wav(good, form=0xfffe),
        "samples first": b"RIFF\0\0\0\0WAVEdata" + struct.pack("<I", 4) + good[:4],
        "endless chunk": wav(good, before=b"LIST\xff\xff\xff\xff"),
        "endless chunks": b"RIFF\0\0\0\0WAVE" + b"junk\0\0\0\0" * 100000,
    }
    taken = {
        "cut off": wav(good)[:1044], "size unknown": wav(good, size=0xffffffff),
        "size too small": wav(good, size=1001),
        "a chunk before": wav(good, before=b"LIST\3\0\0\0abc\0"),
        "extensible": extensible,
        "not numbers": wav(b"\0\0\xc0\x7f\0\0\x80\xff\0\0\x80\x7f" * 500, bits=32,
                           form=3),
    }
    with tempfile.TemporaryDirectory() as path, Machine("vp4r") as m:
        ear = Ear(m)
        ear.open()
        name = path + "/sound.wav"

        def write(data):
            with open(name, "wb") as f:
                f.write(data)
            return say(m, name)

        for what, data in taken.items():
            assert "return" in write(data), what + " is refused"
            ear.hear(6)
        assert "return" in write(wav(good)), "refused"
        for what, data in refused.items():
            assert "error" in write(data), what + " is taken"
        os.mkfifo(path + "/pipe")
        with open(path + "/large", "wb") as f:
            f.truncate(1 << 40)
        for other in ("/pipe", "/large", "/nothing", ""):
            assert "error" in say(m, path + other), other + " is taken"
        ear.hear(2)
        equal("the good one", set(ear.hear(2)[0]), {1000})
        for seed in range(400):                 # and headers of any kind
            random.seed(seed)
            data = bytearray(random.choice(list(taken.values()))[:4096])
            for _ in range(random.randint(1, 6)):
                data[random.randrange(80 if len(data) > 80 else len(data))] = \
                    random.choice((0, 1, 2, 0x7f, 0x80, 0xff, random.randrange(256)))
            if "return" in write(data):
                ear.hear(1)
    with tempfile.TemporaryDirectory() as path:     # at the start: no VM
        with open(path + "/a.wav", "wb") as f:
            f.write(b"nothing")
        with open(path + "/ifs", "wb") as f:
            f.write(struct.pack("<3I", 0xea00003e, 0, 0x00ff7eeb).ljust(0x1000, b"\0"))
        done = subprocess.run([QEMU, "-M", "vp4r,microphone=%s/a.wav" % path,
                               "-kernel", path + "/ifs", "-display", "none",
                               "-nic", "none"], timeout=20,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        equal("exit status", done.returncode, 1)
        assert b"not a WAV file" in done.stdout, done.stdout


def test_microphone_odd_settings():
    """slots and serializers of any number, also ones that change at any time: never a
    standstill"""
    rng = random.Random(1)
    with tempfile.TemporaryDirectory() as path, Machine("vp4r") as m:
        with open(path + "/a.wav", "wb") as f:
            f.write(wav(bytes(384000 * 2), rate=192000))
        say(m, path + "/a.wav")
        ear = Ear(m)
        # without an interrupt, for which the port would wait
        param(m, 59, 1 << 2, MCASP3_DATA, 4, 32, RAM + 0x20000, 0, 0,
              0x4000 + 32 * 59, 0, c=0xffff)
        ear.open()
        for slots, size in itertools.product((0, 1, 2, 0x1ff), (0, 5, 15)):
            for dma in (0x1034, 0x102c):        # with it, and without: overruns
                m.write(EDMA + dma, 1 << 27)
                for i in range(16):
                    m.write(MCASP3 + 0x180 + 4 * i, 2)
                m.write(MCASP3 + 0x68, size << 4)
                m.write(MCASP3 + 0x6c, slots << 7)
                m.write(MCASP3 + 0x78, 0xffffffff)
                start = time.monotonic()
                m.step(20000000)
                m.qmp("query-status")
                took = time.monotonic() - start
                assert took < 3, "%d slots: 20 ms take %.1f s" % (slots, took)
        for _ in range(3000):
            offset = rng.choice((0x60, 0x68, 0x6c, 0x78, 0x180, 0x184, 0x1bc, 0x1008))
            m.write(MCASP3 + offset, rng.choice((0, 0xc, 2, 0x111, 0x1000c, 0x12001,
                                                 rng.getrandbits(32))))
            m.step(rng.randrange(1, 60000))
        m.write(MCASP3 + 0x1bc, 0)
        for i in range(16):
            m.write(MCASP3 + 0x180 + 4 * i, 0)
        with open(path + "/a.wav", "wb") as f:
            f.write(wav(pcm([1234] * 48000)))
        ear = Ear(m)
        ear.open(False)
        ear = Ear(m)
        say(m, path + "/a.wav")
        ear.open()
        ear.hear(2)
        equal("works again", set(ear.hear(2)[0]), {1234})


def test_microphone_snapshot():
    """a snapshot in the middle of the sound: it goes on there. One without a sound:
    what the next start brings begins at its beginning"""
    sound = [n * 3 - 9000 for n in range(6000)]
    with tempfile.TemporaryDirectory() as path:
        with open(path + "/a.wav", "wb") as f:
            f.write(wav(pcm(sound)))
        last = []

        def before(m):
            ear = Ear(m)
            ear.open()
            last.append(ear.hear(4)[0][-1])
            last.append(int(m.commands("clock_step 1")))

        def resumed(m):
            m.step(last[1] - int(m.commands("clock_step 1")))   # it starts at 0
            ear = Ear.__new__(Ear)
            ear.m, ear.half = m, 0
            return ear

        def after(m):
            equal("goes on", list(resumed(m).hear(4)[0]),
                  sound[sound.index(last[0]) + 1:][:1024])

        def begins(m):
            equal("begins", list(resumed(m).hear(4)[0]), sound[:1024])

        file = "-machine", "microphone=%s/a.wav" % path
        snapshot(file, before, after)
        last.clear()
        snapshot((), before, begins, file)


def tuner_write(m, *data):
    m.write(I2C4 + 0xac, DIRANA3)
    m.write(I2C4 + 0x98, len(data))
    m.write(I2C4 + 0xa4, 0x8603)
    for byte in data:
        m.write(I2C4 + 0x9c, byte)
    m.write(I2C4 + 0x28, 0xffff)


def test_speakers():
    """input, volume, balance and fader reach the approximated speakers"""
    port, port_data = 0x48478000, 0x48450000
    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path) as m:
        for address, *cells in ((0xf4406d, 0x400), (0xf44084, 0x7ff, 0x200),
                                (0xf44065, 0x400, 0x200),
                                (0xf44067, 0x400, 0x100)):
            tuner_write(m, *address.to_bytes(3, "big"),
                        *b"".join(c.to_bytes(2, "big") for c in cells))
        for offset, value in ((0xa4, 0xffffffff), (0xa8, 0x80f0), (0xac, 0x400),
                              (0xb8, 0xff), (0x180, 1),
                              (0x1000, 1 << 16 | 8 << 8 | 1)):
            m.write(port + offset, value)
        for source in (0x0d, 0x02):             # what plays, and a station
            tuner_write(m, 0x20, source)
            for word in [0x40000000, 0xc0000000] + [0x7fffffff] * 6:
                m.write(port_data, word)
            m.write(port + 0xa0, 0xc00)
            m.step(30000)
            m.write(port + 0xa0, 0)
        m.qmp("quit")
        m.process.wait()
        sent = samples(path + "/speakers-approximation.wav")
        frames = list(struct.iter_unpack("<4i", sent))
        volume = 0x400 / 2048 * 0x7ff / 2048 * 0x200 / 2048 * 0x400 / 2048
        left, right = 0x40000000 * volume * 0.5, -0x40000000 * volume * 0.125
        equal("music", frames[0], (int(left), int(right),
                                   int(left / 2), int(right / 2)))
        assert len(frames) > 1 and not any(map(any, frames[1:])), "%r" % frames


def test_mcasp_changed_by_its_event():
    """the EDMA answers the port's event with writes to the port's registers"""
    for register, value in ((0x180, 0), (0xa0, 0), (0x1000, 0), (0xb8, 0)):
        with Machine("vp4r") as m:
            m.commands("writew 0x%x 133" % (DREQ + 58 * 2))
            m.write(RAM + 0x1000, value)
            param(m, 58, 0, RAM + 0x1000, 4, 1, MCASP3 + register)
            for offset, word in ((0xa4, 0xffff), (0xa8, 0x80f4), (0xac, 0x1000),
                                 (0xb8, 0xffffffff), (0x180, 1),
                                 (0x1000, 1 << 16 | 1 << 8 | 1)):
                m.write(MCASP3 + offset, word)
            m.commands(*["writel 0x%x %d" % (MCASP3_DATA, i) for i in range(64)])
            m.write(EDMA + 0x1034, 1 << 26)
            m.write(MCASP3 + 0xa0, 0xc00)
            m.step(5000000)
            equal("register 0x%x" % register, m.read(MCASP3 + register), value)
            m.write(MCASP3 + register, 1)
            m.step(5000000)


def test_mcasp_odd_settings():
    """no slots, all slots, events of any size: never a standstill"""
    with Machine("vp4r") as m:
        param(m, 58, 1 << 2, RAM, 4, 0xffff, MCASP3_DATA, 4, 0, 0x4000 + 32 * 58,
              0, c=0xffff)
        m.commands("writew 0x%x 133" % (DREQ + 58 * 2))
        m.write(EDMA + 0x1034, 1 << 26)
        for i in range(16):
            m.write(MCASP3 + 0x180 + 4 * i, 1)
        for slots in (0, 1, 0x1ff):
            for event in (0, 1, 64, 255):
                m.write(MCASP3 + 0xa0, 0)
                m.write(MCASP3 + 0x1000, 0)
                m.write(MCASP3 + 0xac, slots << 7)
                m.write(MCASP3 + 0xb8, 0xffffffff)
                m.write(MCASP3 + 0x1000, 1 << 16 | event << 8)
                start = time.monotonic()
                m.write(MCASP3 + 0xa0, 0x1f00)
                m.step(20000000)
                m.qmp("query-status")
                took = time.monotonic() - start
                assert took < 0.5, "%d slots, %d words: 20 ms take %.1f s" \
                    % (slots, event, took)


# ----------------------------------------- mailbox, interrupt crossbar, IPU2

MAILBOX6, MPU_LINES, IPU2_LINES = 0x48842000, 0x4a002a48, 0x4a002854


def test_mailbox():
    """a queue of four; the interrupt goes where the crossbar sends it"""
    field = MPU_LINES + (140 - 8) * 2           # of shared interrupt 140
    with Machine("vp4r") as m:
        m.commands("writew 0x%x 254" % field)
        m.write(MAILBOX6 + 0x118, 1)            # user 1: message in queue 0
        equal("interrupt, empty queue", m.interrupt(140), 0)
        for i in range(100):
            m.write(MAILBOX6 + 0x40, 0x100 + i)
        equal("waiting messages", m.read(MAILBOX6 + 0xc0), 4)
        equal("full", m.read(MAILBOX6 + 0x80), 1)
        equal("interrupt", m.interrupt(140), 1)
        m.commands("writew 0x%x 0" % field)
        equal("interrupt, routed away", m.interrupt(140), 0)
        m.commands("writew 0x%x 0xffff" % field)
        m.commands("writew 0x%x 254" % field)
        equal("interrupt, routed again", m.interrupt(140), 1)
        equal("first message", m.read(MAILBOX6 + 0x40), 0x100)
        m.write(MAILBOX6 + 0x10, 1)             # soft reset
        equal("messages after a reset", m.read(MAILBOX6 + 0xc0), 0)
        equal("interrupt after a reset", m.interrupt(140), 0)
        equal("read of an empty queue", m.read(MAILBOX6 + 0x40), 0)


# str r0, [r0 = 0]; L2ECTLR to RAM + 0x10; clear it; again to RAM + 0x14;
# ldr r1, [r0]; its data abort writes 1 to RAM + 0x18
A15_PROGRAM = bytes.fromhex(
    "0000a0e30251a0e330408fe2104f0cee000080e5701f39ee101085e5700f29ee"
    "701f39ee141085e5001090e5feffffea00f020e300f020e300f020e300f020e3"
    "feffffeafeffffeafeffffeafeffffea0110a0e3181085e5feffffea")


def test_a15_failed_access():
    """nothing answers at 0: a store goes on and sets a bit, a load aborts"""
    with Machine("vp4r", program=A15_PROGRAM) as m:
        wait_for("the load's abort", lambda: m.read(RAM + 0x18) == 1)
        equal("L2ECTLR after the store", m.read(RAM + 0x10), 1 << 29)
        equal("L2ECTLR, cleared", m.read(RAM + 0x14), 0)


# Waits for a word at RAM + 0x10, then stores the pairs (address, value) from
# RAM + 0x100 on, up to an address 0: accesses of the guest itself, which qtest
# cannot make (it holds the big lock and has no CPU).
STORES_PROGRAM = bytes.fromhex(
    "0241a0e3100094e5000050e3fcffff0a015c84e20c00b5e8000052e300308215"
    "fbffff1a4ff07ff50010a0e3101084e5f3ffffea")


def guest_stores(m, *pairs):
    m.store(RAM + 0x100, b"".join(struct.pack("<2I", *pair) for pair in pairs)
            + bytes(8))
    m.write(RAM + 0x10, 1)
    wait_for("the guest's stores", lambda: m.read(RAM + 0x10) == 0)


# Fills half of the page table (area 0x7fff0000, list at RAM + 0x100000) six times
# in a row and clears the status before each; the status after the last goes to
# RAM + 0x10, then 1 to RAM + 0x14.
REFILLS_PROGRAM = bytes.fromhex(
    "004000e3004e44e3054c84e20251a0e30000a0e3000084e5000000e3ff0f47e3"
    "040084e5010685e20c0084e50660a0e30110a0e30330a0e3703004e5081084e5"
    "016056e2fbffff1a802014e5102085e50110a0e3141085e5feffffea")


def test_dmm_refills_in_a_row():
    """a CPU's refills are done when it looks, as the tiler driver expects"""
    with Machine("vp4r", program=REFILLS_PROGRAM) as m:
        wait_for("the guest's refills", lambda: m.read(RAM + 0x14) == 1)
        equal("status", m.read(RAM + 0x10), 3)


# The first CPU starts the second and counts its rounds of 3 instructions at
# RAM + 0x10. The second, with 11 in a round, notes at RAM + 0x14 between which
# bounds the difference of what both have done moves, in instructions.
TURNS_PROGRAM = bytes.fromhex(
    "0251a0e320108fe25c209fe5041082e52000a0e3000082e54ff07ff504f020e3013083e21030"
    "85e5fcffffea0251a0e3106095e5866086e00070a0e30080a0e3100095e5800080e00b6086e2"
    "060040e0070050e10070a0c1080050e10080a0b1081047e0141085e5f4ffffea00182848")


def test_icount_turns():
    """With -icount no CPU gets ahead of another by more than one turn"""
    timer = 0x48032000
    with Machine("vp4r", "-icount", "shift=1", program=TURNS_PROGRAM) as m:
        wait_for("the second CPU", lambda: m.read(RAM + 0x14))
        m.write(timer + 0x38, 1)
        end = time.monotonic() + 3
        while time.monotonic() < end:   # each interrupts somebody's turn
            m.write(timer + 0x3c, 0xffff0000)
        assert m.read(RAM + 0x10) > 1000, "the first CPU stands still"
        ahead = m.read(RAM + 0x14)
        assert ahead <= 2000 + 20, "%d instructions ahead" % ahead


# Each CPU does the steps of its list, at RAM + 0x10010 + 0x10000 * number: four words
# for each, which are its number in "table", two values, and room for a result. The word
# before the list starts it. A step that ends in an abort has 0xab000000 and the fault
# status as its result.
SPACES_PROGRAM = bytes.fromhex(
    "b09f10ee039019e20900001a000801e3280844e310108fe2041080e52010a0e3001080e54ff07ff5"
    "04f020e3b09f10ee039009e264008fe2100f0cee0241a0e3014884e2094884e0000094e5000050e3"
    "fcffff0a105084e20e00b5e8000051e30800000a74608fe2016286e00210a0e10320a0e10000a0e3"
    "00e08fe216ff2fe1040085e4f3ffffea4ff07ff5001084e5ecffffea00f020e300f020e300f020e3"
    "feffffeafeffffeafeffffea050000ea020000eafeffffeafeffffeafeffffea100f15ee000000ea"
    "300f15eeab0480e358e04fe20ef0b0e100f020e300f020e300f020e36ff07ff51eff2fe100f020e3"
    "000091e56ff07ff51eff2fe100f020e3002081e56ff07ff51eff2fe100f020e311ff2fe100f020e3"
    "00f020e300f020e3301f0dee6ff07ff51eff2fe100f020e3101f02ee6ff07ff51eff2fe100f020e3"
    "101f03ee6ff07ff51eff2fe100f020e3101f01ee6ff07ff51eff2fe100f020e3171f08ee6ff07ff5"
    "1eff2fe100f020e3571f08ee6ff07ff51eff2fe100f020e3371f08ee6ff07ff51eff2fe100f020e3"
    "771f08ee6ff07ff51eff2fe100f020e3131f08ee6ff07ff51eff2fe100f020e3531f08ee6ff07ff5"
    "1eff2fe100f020e3331f08ee6ff07ff51eff2fe100f020e3731f08ee6ff07ff51eff2fe100f020e3"
    "100f11ee6ff07ff51eff2fe100f020e3700040e16ff07ff51eff2fe1")

# For a Cortex-A15 with the virtualization extensions. From Hyp mode, CPU 0 first: a
# second stage of translation, whose table is 4 KiB behind this program, and PSCI to
# start CPU 1. What is 256 bytes behind it runs in SVC mode. An HVC from there does a
# TLBIALL in Hyp mode, or TLBIALLIS if r1 is not 0.
STAGE_2_PROGRAM = bytes.fromhex(
    "78008fe2100f8cee10004fe2010a80e20010a0e3620f41ec400503e3000048e3510f82ee0100a0e3"
    "110f81ee6ff07ff5b00f10ee030010e20500001a030000e3000448e30110a0e350204fe20030a0e3"
    "700060e1a4008fe200f32ee1d30100e300f06fe16e0060e100f020e300f020e300f020e300f020e3"
    "00f020e300f020e3feffffeafeffffeafeffffeafeffffeafeffffea010000eafeffffeafeffffea"
    "000051e3171f080e131f081e4ff07ff56ff07ff56e0060e100f020e300f020e3")
(LOAD, STORE, CALL, CONTEXTIDR, TTBR0, DACR, SCTLR, TLBIALL, TLBIASID, TLBIMVA,
 TLBIMVAA, TLBIALLIS, TLBIASIDIS, TLBIMVAIS, TLBIMVAAIS, READ_SCTLR,
 HYP_TLBIALL) = range(1, 18)
MANAGER, CLIENT, NOBODY = 3, 1, 0


def movw(value):
    return 0xe3000000 | value >> 12 << 16 | value & 0xfff       # movw r0, #value


class Spaces:
    """A guest with address spaces, each with a number of its own. All see the RAM
    at its address, and from 4 MiB on an area for each kind of page. SHARED ones are
    the same in all spaces. Every 4 KiB of the memory behind has a function that
    returns the number of its piece, and the number itself."""
    SMALL, LARGE, SHARED, SHARED_LARGE, SECTION = range(4 * MIB, 9 * MIB, MIB)
    TABLES, MEMORY = RAM + 0x100000, RAM + 0x4000000
    SIZES = {SMALL: 0x1000, LARGE: 0x10000, SHARED: 0x1000, SHARED_LARGE: 0x10000,
             SECTION: MIB}

    def __init__(self, count, *options, accel="tcg"):
        self.m = self.machine(*options, accel=accel)
        self.count = count
        ram = b"".join(struct.pack("<I", RAM + i * MIB | 3 << 10 | 1 << 5 | 2)
                       for i in range(256))
        for space in range(count):
            table = self.table(space)
            self.m.store(table + 4 * (RAM >> 20), ram)
            for area in range(self.SMALL, self.SECTION, MIB):
                self.m.write(table + (area >> 18), self.entries(space, area) | 1)
        for cpu in range(2):
            self.run(cpu, (DACR, 1 << 2 | CLIENT), (TTBR0, self.table(0)),
                     (CONTEXTIDR, 0), (TLBIALL,), (READ_SCTLR,))
            self.run(cpu, (SCTLR, self.results[-1] | 1))

    def machine(self, *options, **more):
        return Machine("vp4r", *options, program=SPACES_PROGRAM, **more)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.m.close()

    def shared(self, address):
        return self.SHARED <= address < self.SECTION

    def table(self, space):
        return self.TABLES + 0x8000 * space

    def entries(self, space, area):
        if self.shared(area):
            space = 0
        return self.table(space) + 0x4000 + (area - self.SMALL >> 10)

    def piece(self, area, number):
        """the memory behind: 16 pieces for each kind of page"""
        return self.MEMORY + (area - self.SMALL << 4) + number * self.SIZES[area]

    def fill(self, area, number, value):
        for page in range(0, self.SIZES[area], 0x1000):
            self.m.store(self.piece(area, number) + page, struct.pack(
                "<4I", movw(value), 0xe12fff1e, 0, value))              # bx lr

    def mapping(self, space, address, number, rights=3):
        """the words of the page table that map a piece there: (address, value)s"""
        area = address & -MIB
        piece = self.piece(area, number)
        if area == self.SECTION:
            return [(self.table(space) + (address >> 18),
                     piece | 1 << 17 | rights << 10 | 2)]
        entry = self.entries(space, area) + (address - area >> 12) * 4
        piece |= (not self.shared(area)) << 11 | rights << 4
        if self.SIZES[area] == 0x10000:
            return [(entry + 4 * i, piece | 1) for i in range(16)]
        return [(entry, piece | 2)]

    def map(self, *mapping):
        for address, value in self.mapping(*mapping):
            self.m.write(address, value)

    def run(self, cpu, *steps):
        """do the steps, return the last result"""
        base = RAM + 0x10000 + 0x10000 * cpu
        self.m.store(base + 0x10, b"".join(
            struct.pack("<4I", *step, *[0] * (4 - len(step)))
            for step in steps) + bytes(16))
        self.m.write(base, 1)
        wait_for("CPU %d's steps" % cpu, lambda: self.m.read(base) == 0)
        self.results = [struct.unpack_from("<I", self.m.load(
            base + 0x10, 16 * len(steps)), 16 * i + 12)[0]
            for i in range(len(steps))]
        return self.results[-1]

    def counter(self, name):
        """what the emulator has counted, for "info jit" in its monitor"""
        text = self.m.qmp("human-monitor-command",
                          **{"command-line": "info jit"})["return"]
        return int(text.split(name)[1].split()[0])

    def enter(self, space):
        """as a kernel does it: never a number with another space's table"""
        return ((CONTEXTIDR, 0xff), (TTBR0, self.table(space)),
                (CONTEXTIDR, space + 1), (TLBIASID, 0xff))


class SpacesInStage2(Spaces):
    """The same as the guest of a hypervisor, on another machine: the vp4r's CPUs
    have no Hyp mode in this emulator. All addresses are translated a second time, to
    themselves until a test changes "stage_2" (each word: 2 MiB of the RAM)."""
    TABLES = RAM + 0x2000000
    PROGRAM = RAM + 0x1000
    stage_2 = PROGRAM + 0x2000

    def machine(self, *options, **more):
        level_1 = [i << 30 | 0x7fd for i in range(4)]
        level_1[RAM >> 30] = self.stage_2 | 3
        level_2 = [self.block(RAM + i * 2 * MIB) for i in range(512)]
        return Machine("virt,virtualization=on", "-cpu", "cortex-a15", "-smp", "2",
                       "-m", "1536", *options, **more, start=self.PROGRAM, program=(
                           (STAGE_2_PROGRAM.ljust(0x100, b"\0") + SPACES_PROGRAM)
                           .ljust(0x1000, b"\0")
                           + struct.pack("<4Q", *level_1).ljust(0x1000, b"\0")
                           + struct.pack("<512Q", *level_2)))

    def block(self, address):
        return address | 0x7fd          # all rights, normal memory


CLOCKS = (), ("-icount", "shift=1")


def test_tlb_spaces():
    """the same addresses in more spaces than the emulator keeps"""
    for clock in CLOCKS:
        with Spaces(40, *clock) as s:
            for space in range(40):
                s.fill(s.SMALL, space, 0x100 + space)
                s.map(space, s.SMALL, space)
            for turns in range(3):
                for cpu in range(2):
                    before = s.counter("TLB partial flushes")
                    steps = [step for space in range(40) for step in (
                        *s.enter(space), (LOAD, s.SMALL + 12), (CALL, s.SMALL))]
                    s.run(cpu, *steps)
                    for space in range(40):
                        equal("space %d" % space, s.results[6 * space + 4:][:2],
                              [0x100 + space] * 2)
                    # they are not kept that long: tables are emptied for others
                    count = s.counter("TLB partial flushes") - before
                    assert turns == 0 or count >= 40, "%d flushes" % count


def test_tlb_invalidation():
    """Every invalidation reaches the entries of a space that is not in use. Without
    one they are still there: else this would not test anything."""
    invalidations(Spaces)


def invalidations(guest):
    names = dict(TLBIALL="", TLBIASID="n", TLBIMVA="n", TLBIMVAA="", TLBIALLIS="",
                 TLBIASIDIS="n", TLBIMVAIS="n", TLBIMVAAIS="", nothing="")
    for clock in CLOCKS:
        with guest(3, *clock) as s:
            for area in s.SIZES:
                far = s.SIZES[area] - 0x1000    # another part of the same page
                for number in range(2):
                    s.fill(area, number, 0x100 + number)
                for name in names:
                    if s.shared(area) and "ASID" in name:
                        continue                # does not concern it
                    for user in range(2):
                        for by in range(2) if name.endswith("IS") else (user,):
                            what = "%s of %x by CPU %d for CPU %d" % (
                                name, area, by, user)
                            s.map(1, area, 0)
                            s.run(user, *s.enter(1), (TLBIALL,), (LOAD, area + 12),
                                  (CALL, area), *s.enter(2))
                            equal(what + ", first", s.results[5:7], [0x100] * 2)
                            s.map(1, area, 1)
                            # a shared page goes with any space's number
                            number = 3 if s.shared(area) else 2
                            value = (number if "ASID" in name else
                                     area + far + (number if names[name] else 0))
                            if name != "nothing":
                                s.run(by, (globals()[name], value))
                            s.run(user, *s.enter(1), (LOAD, area + 12), (CALL, area))
                            equal(what, s.results[4:],
                                  [0x100 + (name != "nothing")] * 2)


def test_tlb_stage_2():
    """With a second stage of translation the invalidations do the same, and TLBIALL
    in Hyp mode also reaches the second stage, of the page tables too."""
    invalidations(SpacesInStage2)
    for clock in CLOCKS:
        with SpacesInStage2(3, *clock) as s:
            page, copy = s.SMALL, s.TABLES + 2 * MIB
            for number in range(2):
                s.fill(page, number, 0x100 + number)
            s.map(1, page, 0)               # in the copy it is the other piece
            s.m.store(copy, s.m.load(s.TABLES, 0x8000 * 3))
            (entry, value), = s.mapping(1, page, 1)
            s.m.write(entry + 2 * MIB, value)
            word = s.stage_2 + (s.TABLES - RAM) // (2 * MIB) * 8
            for turn in range(12):
                user, by, used = turn % 2, turn // 2 % 2, turn // 4 % 2
                now = turn % 2
                s.run(user, *s.enter(1), (LOAD, page + 12), *s.enter(1 + used))
                s.m.write(word, s.block((s.TABLES, copy)[now]))
                s.run(by, (HYP_TLBIALL, by != user))
                s.run(user, *s.enter(1), (LOAD, page + 12))
                equal("turn %d" % turn, s.results[-1], 0x100 + now)


def test_tlb_many_invalidations():
    """The first of many is not forgotten, also if none of the others matters."""
    with Spaces(3) as s:
        for number in range(2):
            s.fill(s.SMALL, number, 0x100 + number)
        for others in 0, 30, 31, 32, 33, 200:
            s.map(1, s.SMALL, 0)
            s.run(0, *s.enter(1), (TLBIALL,), (LOAD, s.SMALL + 12), *s.enter(2))
            equal("before", s.results[5], 0x100)
            s.map(1, s.SMALL, 1)
            s.run(0, *[(TLBIMVAA, s.SMALL + 0x1000 * i) for i in range(1 + others)])
            equal("with %d others" % others,
                  s.run(0, *s.enter(1), (LOAD, s.SMALL + 12)), 0x101)


def test_tlb_many_pages():
    """A space with more pages than its table has entries: the table grows and takes
    them along."""
    seed = random.randrange(1 << 32)
    r = random.Random(seed)
    for clock in CLOCKS:
        with Spaces(3, *clock) as s:
            for number in range(16):
                s.fill(s.SMALL, number, 0x100 + number)
            now, code = {}, [0x100 + number for number in range(16)]

            def new_mapping(space, i):
                now[space, i] = r.randrange(16)
                return s.mapping(space, s.SMALL + 0x1000 * i, now[space, i])
            for space in 1, 2:
                for i in range(256):
                    s.m.write(*new_mapping(space, i)[0])
            s.run(0, (TLBIALL,))
            for turn in range(12):
                for space in 1, 2:
                    steps, expected = [*s.enter(space)], {}
                    if turn % 4 == 3:
                        other = 3 - space
                        for i in r.sample(range(256), 5):
                            steps += ((STORE, *new_mapping(other, i)[0]),
                                      (TLBIMVA, s.SMALL + 0x1000 * i | other + 1))
                    # few: a space that misses many changes starts with no entries
                    written = r.sample(range(256), 6)
                    for i in r.sample(range(256), 256):
                        page, number = s.SMALL + 0x1000 * i, now[space, i]
                        if i in written:            # needs all of the entry
                            code[number] = r.randrange(0x1000)
                            steps.append((STORE, page, movw(code[number])))
                        if r.random() < 0.5:
                            expected[len(steps)] = 0x100 + number
                            steps.append((LOAD, page + 12))
                        else:
                            expected[len(steps)] = code[number]
                            steps.append((CALL, page))
                    s.run(0, *steps)
                    for i, value in expected.items():
                        equal("seed %d, turn %d, step %d" % (seed, turn, i),
                              s.results[i], value)


def test_tlb_blocks_flushed():
    """The emulator's memory for translated code is full and used again. Nothing of
    what a space called before may still lead there."""
    functions = RAM + 0x2000000             # movw r0, #i; bx lr
    for clock in CLOCKS:
        with Spaces(3, *clock, accel="tcg,tb-size=1") as s:
            def call(numbers, base=functions):
                s.run(0, *[(CALL, base + 8 * i) for i in numbers])
                for i, value in zip(numbers, s.results):
                    equal("function %d" % i, value, i)
            s.m.store(functions, b"".join(
                struct.pack("<2I", movw(i), 0xe12fff1e) for i in range(0x4000)))
            for page in range(8):           # the first 4096 in space 1
                s.m.write(s.entries(1, s.SMALL) + 4 * page,
                          functions + 0x1000 * page | 1 << 11 | 3 << 4 | 2)
            for turn in range(3):
                s.run(0, *s.enter(1))
                call(range(1000), s.SMALL)
                s.run(0, *s.enter(2))
                before, at = s.counter("TB flush count"), 0x1000
                while s.counter("TB flush count") == before:
                    assert at < 0x4000, "no flush"
                    call(range(at, at + 0x400))
                    at += 0x400
                call(range(0x1000, 0x1800))
                s.run(0, *s.enter(1))
                call(range(1000), s.SMALL)


def test_tlb_domains():
    """An entry has the rights of the domain at that time."""
    # what a load of 0x100 and a store give: 0xd permission, 0x9 domain (+ 2: of a
    # page), 0x800 a write
    results = ((CLIENT, 0x100, 0xab00080f), (MANAGER, 0x100, 0),
               (NOBODY, 0xab00000b, 0xab00080b))
    for clock in CLOCKS:
        with Spaces(2, *clock) as s:
            page = s.SMALL
            for number in range(2):
                s.fill(page, number, 0x100 + number)
            s.map(1, page, 0, 1 | 1 << 5)       # privileged code may read
            steps = *s.enter(1), (LOAD, page + 12), (STORE, page + 8, 1)
            for turn in range(3):
                for rights, *expected in results:
                    s.run(0, (DACR, 1 << 2 | rights), *steps)
                    equal("rights %d" % rights, s.results[-2:], expected)
            # an invalidation concerns the entries of all rights
            s.run(0, (DACR, 1 << 2 | CLIENT), (LOAD, page + 12),
                  (DACR, 1 << 2 | MANAGER))
            s.map(1, page, 1)
            s.run(0, (TLBIMVA, page | 2), (DACR, 1 << 2 | CLIENT), (LOAD, page + 12))
            equal("the new page", s.results[-1], 0x101)


def test_tlb_code_written():
    """Writes to code reach the blocks made of it, whatever space has them."""
    new = movw(0x222)
    for clock in CLOCKS:
        with Spaces(3, *clock) as s:
            page = s.SMALL
            for writer in range(2):
                # the code of a space that is not in use is changed
                s.fill(page, 0, 0x100)
                s.map(1, page, 0)
                s.map(2, page, 0)
                s.run(0, (TLBIALL,), *s.enter(1), (CALL, page), *s.enter(2))
                equal("before", s.results[5], 0x100)
                s.run(writer, *s.enter(2), (STORE, page, new))
                equal("after a write by CPU %d" % writer,
                      s.run(0, *s.enter(1), (CALL, page)), 0x222)
                # a space that is not in use has written to the page before it
                # became code of the other
                s.fill(page, 1, 0x100)
                s.map(1, page, 1)
                s.map(2, page, 1)
                s.run(0, (TLBIALL,), *s.enter(1), (STORE, page + 8, 1),
                      (STORE, page + 8, 2), *s.enter(2))
                s.run(writer, (TLBIALL,), *s.enter(2), (CALL, page), (CALL, page))
                equal("the code", s.results[-1], 0x100)
                s.run(0, *s.enter(1), (STORE, page, new))
                equal("after a write with an old entry, by CPU %d" % writer,
                      s.run(writer, *s.enter(2), (CALL, page)), 0x222)


def test_code_beside_data():
    """Data and code in the same pages: each write to code changes what runs."""
    seed = random.randrange(1 << 32)
    r = random.Random(seed)
    base = Spaces.MEMORY + 0x1000 - 0x400       # the middle is a page's start
    for clock in CLOCKS:
        with Spaces(1, *clock) as s:
            words, functions = [], []
            while len(words) < 512:
                start = len(words)
                words += [r.randrange(256) for _ in range(r.randrange(1, 60))]
                functions.append((start, len(words)))
                words += [None] * r.randrange(1, 40)        # bx lr, data
            ends = {end for _, end in functions}
            s.m.store(base, struct.pack("<%dI" % len(words), *(
                0xe12fff1e if i in ends else 0xe2800000 | (value or 0)
                for i, value in enumerate(words))))         # add r0, r0, #value
            for turn in range(60):
                steps, expected = [], {}
                for _ in range(100):
                    if r.random() < 0.5:
                        start, end = r.choice(functions)
                        if r.random() < 0.3:
                            start = r.randrange(start, end)
                        expected[len(steps)] = sum(words[start:end])
                        steps.append((CALL, base + 4 * start))
                    else:
                        i, value = r.randrange(len(words)), r.randrange(256)
                        if i in ends:
                            continue
                        if words[i] is not None:
                            words[i] = value
                        steps.append((STORE, base + 4 * i, 0xe2800000 | value))
                s.run(turn % 2, *steps)
                for i, value in expected.items():
                    equal("seed %d, turn %d, step %d" % (seed, turn, i),
                          s.results[i], value)
            # Thumb: only the second half of a branch is in this part of a page
            page = Spaces.MEMORY + 0x10000
            s.m.store(page - 4, struct.pack("<2H", 0xbf00, 0xf000))     # nop, b.w
            for value in 1, 2:                  # movs r0, #value; bx lr
                s.m.store(page + 0x100 * value,
                          struct.pack("<2H", 0x2000 | value, 0x4770))
            for turn in range(8):
                value = 1 + turn % 2
                s.run(turn // 2 % 2, (STORE, page, 0xb800 | (0x100 * value - 2) // 2))
                equal("branch %d" % turn, s.run(0, (CALL, page - 4 | 1)), value)


# Thumb: reads two registers of timer 2, one of them twice: in an IT block, and with
# a new value for the base register. Returns their sum.
IO_PROGRAM = bytes.fromhex(
    "42f20003c4f6030300220bbf196c01304018023053f8401f0844d96808447047")


def test_io_in_a_block():
    """An access to a device in the middle of a block is done once, and so is what is
    before it; the first time, when QEMU does not expect it, and later."""
    timer = 0x48032000
    for clock in CLOCKS:
        with Spaces(1, *clock) as s:
            s.m.write(s.table(0) + (timer >> 20) * 4,
                      timer & -MIB | 3 << 10 | 1 << 5 | 2)
            s.run(0, (TLBIALLIS,))
            # at a page's end, each instruction once as the first of the next page
            for n in range(20):
                code = s.MEMORY + 0x2000 * (n + 1) - 2 * n
                s.m.store(code, IO_PROGRAM)
                for value in range(3):
                    s.m.write(timer + 0x40, 0x1000 * value + n)
                    s.m.write(timer + 0x4c, 0x100000 + value)
                    s.run(n % 2, *[(CALL, code | 1)] * 4)
                    equal("from %x" % code, s.results,
                          [2 * (0x1000 * value + n) + 0x100000 + value] * 4)


def test_tlb_other_devices():
    """The DMM's page view changes under a space that is not in use."""
    for clock in CLOCKS:
        with Spaces(3, *clock) as s:
            m = s.m
            m.store(RAM + 0x1000, struct.pack("<2I", s.piece(s.SMALL, 1),
                                              s.piece(s.SMALL, 2)))
            for number in range(3):
                s.fill(s.SMALL, number, 0x100 + number)
            refill(m, PAGES, RAM + 0x1000)
            (entry, value), = s.mapping(1, s.SMALL, 0)
            m.write(entry, VIEW | value & 0xfff)
            s.run(0, *s.enter(1), (LOAD, s.SMALL + 12), *s.enter(2))
            equal("before", s.results[4], 0x101)
            refill(m, PAGES, RAM + 0x1004)
            equal("after a refill", s.run(0, *s.enter(1), (LOAD, s.SMALL + 12)),
                  0x102)


def test_tlb_random():
    """Random steps on both CPUs. What a page shows must be what the page table says
    now, or has said since the last invalidation that concerns it."""
    seed = random.randrange(1 << 32)
    r = random.Random(seed)
    spaces, places = 20, 4
    for clock in CLOCKS:
        with Spaces(spaces, *clock) as s:
            values = {(area, n): 0x1000 + 16 * i + n
                      for i, area in enumerate(s.SIZES) for n in range(16)}
            for (area, n), value in values.items():
                s.fill(area, n, value)
            pages = [(area, area + i * s.SIZES[area]) for area in s.SIZES
                     for i in range(1 if area == s.SECTION else places)]
            now, old = {}, {}       # page table; what else a CPU may still have

            def key(space, area, address):
                return (0 if s.shared(area) else space), address

            def new_mapping(space, area, address):
                n = r.randrange(16)
                where = key(space, area, address)
                for cpu in range(2):
                    if where in now:
                        old.setdefault((cpu, *where), set()).add(now[where])
                now[where] = n
                return s.mapping(space, address, n)
            for space in range(spaces):
                for area, address in pages:
                    for word in new_mapping(space, area, address):
                        s.m.write(*word)
            old.clear()
            current = [None, None]
            for turn in range(120):
                cpu = r.randrange(2)
                steps, expected = [], {}
                for _ in range(150):
                    kind = r.random()
                    space = r.randrange(spaces)
                    area, address = r.choice(pages)
                    if kind < 0.3 or current[cpu] is None:
                        steps += s.enter(space)
                        current[cpu] = space
                    elif kind < 0.8:
                        where = key(current[cpu], area, address)
                        allowed = {now[where]} | old.get((cpu, *where), set())
                        expected[len(steps)] = {values[area, n] for n in allowed}
                        inside = r.choice((0, s.SIZES[area] - 0x1000))
                        steps.append(r.choice(((LOAD, address + inside + 12),
                                               (CALL, address + inside))))
                    elif kind < 0.9:
                        steps += [(STORE, *word) for word in
                                  new_mapping(space, area, address)]
                    elif kind < 0.92:           # new code, through the RAM's address
                        n = r.randrange(16)
                        value = values[area, n] = r.randrange(0x1000, 0x10000)
                        for page in {0, s.SIZES[area] - 0x1000}:
                            start = s.piece(area, n) + page
                            steps += (STORE, start, movw(value)), (
                                STORE, start + 12, value)
                    else:
                        shared = r.random() < 0.5
                        what = r.choice((TLBIALL, TLBIASID, TLBIMVA, TLBIMVAA))
                        value = (space + 1 if what in (TLBIASID, TLBIMVA) else 0) | (
                            address if what in (TLBIMVA, TLBIMVAA) else 0)
                        steps.append((what + (TLBIALLIS - TLBIALL) * shared, value))
                        for one in (0, 1) if shared else (cpu,):
                            for name in list(old):
                                _, its_space, its_address = name
                                common = s.shared(its_address)
                                if name[0] == one and {
                                        TLBIALL: True,
                                        TLBIASID: its_space == space and not common,
                                        TLBIMVA: its_address == address and (
                                            its_space == space or common),
                                        TLBIMVAA: its_address == address}[what]:
                                    del old[name]
                s.run(cpu, *steps)
                for i, allowed in expected.items():
                    assert s.results[i] in allowed, (
                        "seed %d, turn %d, step %d %s: 0x%x, allowed %s" % (
                            seed, turn, i, steps[i], s.results[i],
                            ", ".join("0x%x" % value for value in allowed)))


def test_masters_and_gic():
    """DMA into the interrupt controller, from the main loop: an error"""
    gic, dispc = 0x48212000, 0x58001000
    with Machine("vp4r", program=STORES_PROGRAM) as m:
        # 32 MiB before it, so that its turn comes in the main loop
        param(m, 3, 1 << 2 | 3 << 12, RAM + 0x100000, 0x8000, 1000,
              RAM + 0x4000000)
        for channel, source, target in ((4, gic, RAM + 0x2000),
                                        (5, 0x40000000, RAM + 0x2004),
                                        (6, RAM + 0x2008, gic + 0x100)):
            param(m, channel, 1 << 2 | 1 << 20 | channel << 12, source, 4, 1,
                  target)
            m.write(RAM + 0x2000 + 4 * (channel - 4), 0x55aa55aa)
        guest_stores(m, (EDMA + 0x1010, 0xf << 3))
        wait_for("the transfers", lambda: m.read(EDMA + 0x1068) & 0x70 == 0x70)
        for word in range(2):
            assert m.read(RAM + 0x2000 + 4 * word) in (0, 0x55aa55aa), "leaked"
        # scan-out of the interrupt controller
        guest_stores(m, (dispc + 0x834, 63 << 16 | 63), (dispc + 0x80, gic),
                     (dispc + 0x8c, 63 << 16 | 63),
                     (dispc + 0xa0, 2 << 30 | 8 << 1 | 1), (dispc + 0xac, 1),
                     (dispc + 0xb0, 1), (dispc + 0x848, 1))
        m.qmp("screendump", filename=m.directory.name + "/screen")
        time.sleep(0.2)
        m.qmp("query-status")
        guest_stores(m, (RAM + 0x3000, 0x1234))
        equal("the guest goes on", m.read(RAM + 0x3000), 0x1234)


# Each core writes 0x100 + its number to 0x1000 + 4 * number. Core 0 writes
# 0x77 to 0x9004 and answers messages in mailbox 6, queue 0 (exception 77) with
# their complement in queue 1. Core 1 reads 0x70000000, which leads nowhere; its
# HardFault vector is 0, so it locks up.
M4_PROGRAM = bytes.fromhex(
    "1048016841f2000201f5807342f8213049b949f20402772313600b484ff00051"
    "016030bffde74ff0e0400168fee700bf0648016cc94341640121c0f81411bff3"
    "4f8f7047e0ff0fe004e100e000208448")


def test_ipu2():
    """two Cortex-M4 behind their two MMUs, next to the Cortex-A15"""
    prm, mmu, ammu = 0x4ae06910, 0x55082000, 0x55080800
    idle = struct.pack("<I", 0xeafffffe)        # b .
    with Machine("vp4r", program=idle) as m:
        table, memory = RAM + 0x4000, RAM + 0x200000
        vectors = [0x8000, 0x201] + [0] * 78
        vectors[77] = 0x231
        m.store(memory, struct.pack("<80I", *vectors))
        m.store(memory + 0x200, M4_PROGRAM)
        m.commands("writew 0x%x 254" % (IPU2_LINES + (77 - 23) * 2))
        m.write(MAILBOX6 + 0x118, 1)
        for life in range(2):
            m.write(prm, 7)
            m.store(memory + 0x1000, bytes(0x2000))
            m.write(prm, 3)                     # the MMUs, not the cores
            m.write(table, memory | 2)          # 1 MiB from address 0
            m.write(table + 0x488 * 4, 0x48800000 | 2)
            m.write(mmu + 0x4c, table)
            m.write(mmu + 0x1c, 0xf)
            m.write(mmu + 0x44, 6)
            m.write(ammu + 0x120 + 8, 0x9000)   # small page: 0x9000 is 0x2000
            m.write(ammu + 0x1a0 + 8, 0x2000)
            m.write(ammu + 0x220 + 8, 1)
            m.write(prm, 0)
            wait_for("core 0", lambda: m.read(memory + 0x1000) == 0x100)
            wait_for("core 1", lambda: m.read(memory + 0x1004) == 0x101)
            wait_for("a store through the AMMU",
                     lambda: m.read(memory + 0x2004) == 0x77)
            wait_for("the MMU's fault", lambda: m.read(mmu + 0x18) == 2)
            equal("fault address", m.read(mmu + 0x48), 0x70000000)
            m.write(MAILBOX6 + 0x40, 0x12345678 + life)
            wait_for("core 0's answer", lambda: m.read(MAILBOX6 + 0xc4) == 1)
            equal("answer", m.read(MAILBOX6 + 0x44), ~(0x12345678 + life)
                  & 0xffffffff)
        m.reset()
        m.store(memory + 0x1000, bytes(8))
        time.sleep(0.1)
        equal("core 0 after a system reset", m.read(memory + 0x1000), 0)


# Core 1 allows the interrupt of the other core (exception 19) and sleeps. Then
# core 0 raises and lowers it with halfword stores to 0x40001002, the way the
# radio's program does. The handler, at 0x50, writes 0x77 to 0x1014.
M4_SIGNAL_PROGRAM = bytes.fromhex(
    "1648006841f2100448b921680129fcd1134a012111800021118030bffde7114a"
    "0821116062b601212160f6e70000000000000000000000000000000000000000"
    "0000000000000000000000000000000041f214027721116070470000e0ff0fe0"
    "0210004000e100e0")


def test_ipu2_cores_signal():
    reset, mmu = 0x4ae06910, 0x55082000
    memory, table = RAM + 0x200000, RAM + 0x4000
    vectors = [0x8000, 0x201] + [0] * 78
    vectors[19] = 0x251
    with Machine("vp4r", program=struct.pack("<I", 0xeafffffe)) as m:   # b .
        m.store(memory, struct.pack("<80I", *vectors).ljust(0x200, b"\0")
                + M4_SIGNAL_PROGRAM)
        m.write(reset, 7)
        m.write(reset, 3)
        m.write(table, memory | 2)
        m.write(mmu + 0x4c, table)
        m.write(mmu + 0x44, 6)
        m.write(reset, 0)
        wait_for("core 1's handler", lambda: m.read(memory + 0x1014) == 0x77, 5)


# As above, but core 0 sends nothing. The handler is at 0x40.
M4_WAIT_PROGRAM = bytes.fromhex(
    "1348006841f2000140f2001343ea000341f8203018b10f4a0821116062b630bf"
    "fde700bfaff30080aff30080aff30080aff30080aff30080aff30080aff30080"
    "41f2140177220a60034900220a807047e0ff0fe000e100e002100040")


def test_ipu2_signal_before_release():
    """The signal for core 1 is on when that core's reset ends."""
    reset, mmu = 0x4ae06910, 0x55082000
    memory, table = RAM + 0x200000, RAM + 0x4000
    vectors = [0x8000, 0x201] + [0] * 78
    vectors[19] = 0x241
    with Machine("vp4r", program=struct.pack("<I", 0xeafffffe)) as m:   # b .
        m.store(memory, struct.pack("<80I", *vectors).ljust(0x200, b"\0")
                + M4_WAIT_PROGRAM)
        m.write(reset, 7)
        m.write(reset, 3)
        m.write(table, memory | 2)
        m.write(mmu + 0x4c, table)
        m.write(mmu + 0x44, 6)
        m.write(reset, 2)
        wait_for("core 0", lambda: m.read(memory + 0x1000) == 0x100)
        m.commands("writew 0x55081002 1")
        m.write(reset, 0)
        wait_for("core 1's handler", lambda: m.read(memory + 0x1014) == 0x77, 5)


# Core 0 signals core 1 without a pause; the handler, at 0x40, starts a timer. Core 1
# stops the timer, forbids interrupts with the next instruction and looks: at 0x1010
# it counts its rounds, at 0x1014 the signals, at 0x1018 how often the timer ran.
M4_STOP_PROGRAM = bytes.fromhex(
    "0548006820bb054901224a8000224a802823013bfdd1f7e7e0ff0fe000100040000000000000"
    "00000000000000000000000000000000000000000000000000008a6b42f001028a6362680132"
    "626070470a4941f210040a4a0823136062b6886b20f00100886372b6886b10f00100a3680344"
    "a360236801332360efe70060034800e100e0")


def test_ipu2_interrupt_before_access():
    """A core that waited for its turn at a device takes an interrupt first.
    The radio's program stops its watchdog like this before it sleeps."""
    reset, mmu = 0x4ae06910, 0x55082000
    memory, table = RAM + 0x200000, RAM + 0x4000
    vectors = [0x8000, 0x201] + [0] * 78
    vectors[19] = 0x241
    with Machine("vp4r", program=struct.pack("<I", 0xeafffffe)) as m:   # b .
        m.store(memory, struct.pack("<80I", *vectors).ljust(0x200, b"\0")
                + M4_STOP_PROGRAM)
        m.write(reset, 7)
        m.write(reset, 3)
        m.write(table, memory | 2)
        m.write(table + 0x480 * 4, 0x48000000 | 2)
        m.write(mmu + 0x4c, table)
        m.write(mmu + 0x44, 6)
        m.write(reset, 0)
        wait_for("10000 signals", lambda: m.read(memory + 0x1014) > 10000, 30)
        signals, late = m.read(memory + 0x1014), m.read(memory + 0x1018)
        # some do come in between; without patches/0014 it was one in 14
        assert late < signals / 50, "%d of %d too late" % (late, signals)


# Core 0 signals core 1 without a pause; the handler, at 0x40, counts at 0x1014. Core 1
# stores two registers to mailbox 6 with one STM, one for queue 0 and one for queue 1,
# and adds up at 0x1018 how many too many are in queue 0. Then it puts two messages into
# queue 0, loads from both queues with one LDM, and adds up at 0x101c how many too many
# were taken. At 0x1010 it counts its rounds.
M4_MULTIPLE_PROGRAM = bytes.fromhex(
    "0548006800bb054901224a8000224a802823013bfdd1f7e7e0ff0fe00010004000000000"
    "000000000000000000000000000000000000000000000000000000006368013363607047"
    "41f21004124901f18007124a0823136081e8600038680138a2680244a26000f010f80d60"
    "0d6091e80c003868c0f10100e2680244e26000f004f8226801322260e6e7086848683868"
    "0028fad1704700004020844800e100e0")


def test_ipu2_interrupt_in_multiple():
    """An interrupt does not repeat the first accesses of an LDM or STM: a real core
    goes on with the next register."""
    reset, mmu = 0x4ae06910, 0x55082000
    memory, table = RAM + 0x200000, RAM + 0x4000
    vectors = [0x8000, 0x201] + [0] * 78
    vectors[19] = 0x241
    with Machine("vp4r", program=struct.pack("<I", 0xeafffffe)) as m:   # b .
        m.store(memory, struct.pack("<80I", *vectors).ljust(0x200, b"\0")
                + M4_MULTIPLE_PROGRAM)
        m.write(reset, 7)
        m.write(reset, 3)
        m.write(table, memory | 2)
        m.write(table + 0x488 * 4, 0x48800000 | 2)
        m.write(mmu + 0x4c, table)
        m.write(mmu + 0x44, 6)
        m.write(reset, 0)
        wait_for("20000 rounds", lambda: m.read(memory + 0x1010) > 20000, 60)
        assert m.read(memory + 0x1014) > 1000, "hardly any interrupt"
        equal("messages stored twice", m.read(memory + 0x1018), 0)
        equal("messages loaded twice", m.read(memory + 0x101c), 0)


def test_ipu2_fast_reset():
    """The reset of a core goes on and off again within a few instructions."""
    reset, mmu = 0x4ae06910, 0x55082000
    memory, table = RAM + 0x200000, RAM + 0x4000
    with Machine("vp4r", program=STORES_PROGRAM) as m:
        m.store(memory, struct.pack("<2I", 0x8000, 0x201).ljust(0x200, b"\0")
                + M4_PROGRAM)
        m.write(reset, 7)
        m.write(reset, 3)
        m.write(table, memory | 2)
        m.write(mmu + 0x4c, table)
        m.write(mmu + 0x44, 6)
        m.write(reset, 2)

        def started():
            return m.read(memory + 0x1000) == 0x100
        wait_for("core 0", started)
        for turn in range(50):
            m.write(memory + 0x1000, 0)
            guest_stores(m, (reset, 3), (reset, 2))
            wait_for("core 0, time %d" % turn, started, 5)


def test_wav_files_limit():
    """The guest changes the format again and again."""
    with tempfile.TemporaryDirectory() as path, \
         Machine("vp4r", "-machine", "audio=" + path) as m:
        for offset, value in ((0xa4, 0xffffffff), (0xa8, 0x80f0), (0xac, 0x1000),
                              (0x1000, 1 << 16 | 32 << 8 | 1), (0x180, 1)):
            m.write(MCASP3 + offset, value)
        for turn in range(450):
            m.write(MCASP3 + 0xa0, 0)
            m.write(MCASP3 + 0xb8, 3 if turn & 1 else 15)
            m.write(MCASP3 + 0xa0, 0xc00)
            m.step(1000000)
        assert 100 < len(os.listdir(path)) <= 200, len(os.listdir(path))


def test_slow_picture():
    """Four layers of the largest size: one picture may be slow, but then the
    next ones have to wait for their turn."""
    dispc = 0x58001000
    pipes = ((0x080, 0x08c, 0x0a0, 0x0ac, 0x0b0, 0),
             (0x0bc, 0x0c8, 0x0cc, 0x0d8, 0x0dc, 0x0e4),
             (0x14c, 0x158, 0x15c, 0x168, 0x16c, 0x174),
             (0x308, 0x3a8, 0x370, 0x3a4, 0x398, 0x394))
    with Machine("vp4r") as m:
        for source, scale in ((RAM + 0x100000, 0), (0x4a002000, 0),
                              (RAM + 0x100000, 3 << 5)):
            m.write(dispc + 0x834, 2047 << 16 | 2047)
            m.write(dispc + 0x848, 1)
            for base, size, attributes, row, pixel, picture in pipes:
                m.write(dispc + base, source)
                m.write(dispc + size, 2047 << 16 | 2047)
                if picture:
                    m.write(dispc + picture, 2047 << 16 | 2047 if not scale
                            else 1000 << 16 | 1000)
                m.write(dispc + row, 1)
                m.write(dispc + pixel, 5)
                m.write(dispc + attributes, 2 << 30 | 12 << 1 | 1 |
                        (scale if picture else 0))
            start = time.monotonic()
            for _ in range(10):
                m.qmp("screendump", filename=m.directory.name + "/screen")
            taken = time.monotonic() - start
            assert taken < 4, "%.1f s for ten pictures" % taken


def test_picture_changes():
    """Only what has changed is given to the window: nothing may be missed."""
    dispc, width, height = 0x58001000, 64, 48
    frame = bytearray(random.Random(1).randbytes(width * height * 4))

    def shown(device):
        path = m.directory.name + "/screen"
        assert "return" in m.qmp("screendump", filename=path, device=device)
        with open(path, "rb") as f:
            _, size, _, pixels = f.read().split(b"\n", 3)
        across = int(size.split()[0])
        left = (across - width) // 2
        return b"".join(pixels[(y * across + left) * 3:][:width * 3]
                        for y in range(height))

    def expected():
        return b"".join(frame[i:i + 3][::-1] for i in range(0, len(frame), 4))

    with Machine("vp4r") as m:
        for register, value in ((0x834, height - 1 << 16 | width - 1),
                                (0x080, RAM + 0x100000),
                                (0x08c, height - 1 << 16 | width - 1),
                                (0x0ac, 1), (0x0b0, 1),
                                (0x0a0, 2 << 30 | 8 << 1 | 1), (0x848, 1)):
            m.write(dispc + register, value)
        m.store(RAM + 0x100000, bytes(frame))
        # all, nothing, a pixel of the first and last line, two far apart, a row
        for lines in range(height), (), (0,), (height - 1,), (3, 40), (20,):
            for y in lines:
                at = (y * width + y % width) * 4
                frame[at] ^= 0xff
                m.store(RAM + 0x100000 + at, bytes(frame[at:at + 4]))
            for device in "panel", "screen":
                equal("the picture of %s" % device, shown(device) == expected(),
                      True)


# ------------------------------------------------------- video accelerator

IVA_RESET, SL2, SL2_SIZE = 0x4ae06f10, 0x5b000000, 0x40000
ECD3, ECD3_BOX = 0x5a059800, 0x5a063800
ICONT1_IRQ, ICONT1_TASKS = 0x5a070424, 0x5a070c50
IVA_ERROR, IVA_SLICE, IVA_HALF = 1 << 12, 1 << 14, 1 << 15
SIDE, LINE = 3, 128             # a small picture, in macroblocks; bytes to a line


def pcm_picture(seed):
    """Macroblocks as raw samples (luma, Cb, Cr), and the picture that they make"""
    rng = random.Random(seed)
    blocks = [bytes(rng.randrange(4, 256) for _ in range(384))
              for _ in range(SIDE * SIDE)]
    luma, chroma = b"", b""
    for y in range(SIDE * 16):
        for block in blocks[y // 16 * SIDE:][:SIDE]:
            luma += block[y % 16 * 16:][:16]
    for y in range(SIDE * 8):
        for block in blocks[y // 8 * SIDE:][:SIDE]:
            cb, cr = block[256 + y % 8 * 8:][:8], block[320 + y % 8 * 8:][:8]
            chroma += bytes(value for pair in zip(cb, cr) for value in pair)
    return blocks, luma, chroma


def pcm_slice(blocks):
    """Slice data without a header: mb_type I_PCM, then the samples"""
    return b"".join(b"\x0d\x00" + block for block in blocks) + b"\x80"


class Decoder:
    """Does what the firmware's programs do to have a slice decoded."""

    def __init__(self, m):
        self.m = m

    def picture(self, luma, chroma, motion):
        self.m.write(IVA_RESET, 3)
        self.m.write(ECD3_BOX + 0x110, 0xfff0)  # one source: ICONT1's task 0
        self.m.store(SL2 + 0x366c0, struct.pack("<2I", LINE, luma))
        self.m.store(SL2 + 0x366e0, struct.pack("<2I", LINE, chroma))
        self.m.write(SL2 + 0xe34 + 0x1f4, motion)

    def reference(self, luma, chroma, motion):
        self.m.store(SL2 + 0xe34 + 0xae0, struct.pack("<2I", luma, chroma))
        self.m.write(SL2 + 0xe34 + 0xae0 + 0x3c, motion)

    def slice(self, data, first=0, kind=0, place=0, size=SIDE << 16 | SIDE,
              buffer=0, refs=1):
        m, self.buffer, self.place = self.m, buffer, place
        self.data = data + b"\0\0\1\x1f"
        for _ in range(2):
            self.fill()
        # no deblocking; the type; CAVLC
        m.store(SL2 + 0xe4b0 + first % 20 * 0x30,
                struct.pack("<2I", 1 << 22 | refs - 1, kind << 28 | 26 << 8))
        m.write(ECD3 + 0x18, buffer)
        m.write(ECD3 + 0x40, size)
        m.write(ECD3 + 0x58, first)
        m.write(ECD3 + 0x5c, 0)
        m.write(ECD3 + 0x54, first % SIDE | first // SIDE << 16)
        m.write(ECD3 + 0x1c, place << 8)

    def fill(self):
        """The next part of the data, up to the end of a half of the buffer"""
        count = 1024 - self.place % 1024
        part, self.data = self.data[:count], self.data[count:]
        part = part.ljust(count, b"\xff")
        start = (self.buffer + self.place) % SL2_SIZE
        self.m.store(SL2 + start, part[:SL2_SIZE - start])
        if len(part) > SL2_SIZE - start:
            self.m.store(SL2, part[SL2_SIZE - start:])
        self.place = (self.place + count) % 2048

    def go(self, macroblocks):
        self.m.commands(*["writel 0x%x 0" % (ECD3_BOX + 0x40)] * macroblocks)

    def run(self, steps=200):
        """Until the slice has ended; returns the interrupts at the end"""
        m = self.m
        for _ in range(steps):
            m.step(10000)
            status = m.read(ICONT1_IRQ)
            m.write(ICONT1_IRQ + 4, status)
            if status & IVA_HALF:
                self.fill()
                m.write(ECD3 + 0x40c, 6)
            if status & (IVA_SLICE | IVA_ERROR):
                m.write(ECD3 + 0x40c, 5 if status & IVA_SLICE else 4)
                return status & (IVA_SLICE | IVA_ERROR)
        return 0


def equal_picture(what, m, luma, chroma, expected_luma, expected_chroma):
    width = SIDE * 16
    for name, base, data, above in (("luma", luma, expected_luma, 24),
                                    ("chroma", chroma, expected_chroma, 12)):
        for y in range(len(data) // width):
            line = m.load(base + (above + y) * LINE + 32, width)
            assert line == data[y * width:][:width], (
                "%s: %s, line %d" % (what, name, y))
        unit = 24 // above
        top = m.load(base, width + 64)          # the corner of the border
        equal("%s: %s, border" % (what, name), top,
              data[:unit] * (32 // unit) + data[:width]
              + data[width - unit:width] * (32 // unit))
        last = data[-width:]
        equal("%s: %s, border below" % (what, name),
              m.load(base + (2 * above + len(data) // width - 1) * LINE + 32,
                     width + 32), last + last[-unit:] * (32 // unit))


A_LUMA, A_CHROMA, A_MOTION = RAM + 0x100000, RAM + 0x110000, RAM + 0x120000
B_LUMA, B_CHROMA, B_MOTION = RAM + 0x130000, RAM + 0x140000, RAM + 0x150000
SKIP_ALL = b"\x15"                      # mb_skip_run 9, and the end


def test_iva_pictures():
    """raw macroblocks in two slices, then a picture that repeats the first"""
    blocks, luma, chroma = pcm_picture(1)
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        decoder.picture(A_LUMA, A_CHROMA, A_MOTION)
        decoder.slice(pcm_slice(blocks[:5]), 0, place=1000)
        decoder.go(len(blocks))
        equal("first slice", decoder.run(), IVA_SLICE)
        equal("macroblocks", m.read(ECD3 + 0x58), 5)
        decoder.slice(pcm_slice(blocks[5:]), 5, place=2046)
        equal("second slice", decoder.run(), IVA_SLICE)
        equal("macroblocks at the end", m.read(ECD3 + 0x58), 0)
        equal_picture("first", m, A_LUMA, A_CHROMA, luma, chroma)
        decoder.picture(B_LUMA, B_CHROMA, B_MOTION)
        decoder.reference(A_LUMA, A_CHROMA, A_MOTION)
        decoder.slice(SKIP_ALL, kind=1)
        decoder.go(len(blocks))
        equal("skipped slice", decoder.run(), IVA_SLICE)
        equal_picture("second", m, B_LUMA, B_CHROMA, luma, chroma)


def test_iva_damaged():
    """a slice that breaks off, one of nonsense, a wrong size; then a good one"""
    blocks, luma, chroma = pcm_picture(2)
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        decoder.picture(A_LUMA, A_CHROMA, A_MOTION)
        for what, data, size in (
                ("broken off", pcm_slice(blocks)[:700], SIDE << 16 | SIDE),
                ("nonsense", bytes(1) + b"\x01" * 50, SIDE << 16 | SIDE),
                ("no size", pcm_slice(blocks), 0),
                ("too large", pcm_slice(blocks), 0x3fff3fff)):
            decoder.slice(data, size=size)
            decoder.go(len(blocks))
            equal(what, decoder.run(), IVA_ERROR)
            m.write(ECD3_BOX + 0x10, 6)         # resets of SyncBox and ECD3
            m.write(ECD3 + 0x408, 1)
        decoder.slice(pcm_slice(blocks))
        decoder.go(len(blocks))
        equal("good slice", decoder.run(), IVA_SLICE)
        equal_picture("after the errors", m, A_LUMA, A_CHROMA, luma, chroma)


def long_code(before, value, after):
    """Slice data with a code of 31 zeros, a one and 31 bits between other bits"""
    bits = before + "0" * 31 + "1" + format(value, "031b") + after + "1"
    data = bytes(int(bits[i:i + 8].ljust(8, "0"), 2)
                 for i in range(0, len(bits), 8))
    escaped = b""
    for byte in data:                       # no three bytes like a start code
        if escaped.endswith(b"\0\0") and byte < 4:
            escaped += b"\3"
        escaped += bytes((byte,))
    return escaped


def test_iva_long_codes():
    """numbers over 2^31 as reference of a P macroblock, and as sub_mb_type of a B
    one: damaged, not an index"""
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        for what, kind, before, values in (
                ("ref_idx", 1, "11", (1, 2, 0x47, 0x7fffffff)),
                ("sub_mb_type", 2, "1000010111", (1, 0x40000000, 0x7fffffff))):
            for value in values:
                decoder.picture(B_LUMA, B_CHROMA, B_MOTION)
                decoder.reference(A_LUMA, A_CHROMA, A_MOTION)
                # mb_skip_run 0, the type, the code; two vectors of 0, no residual
                decoder.slice(long_code(before, value, "111"), kind=kind, refs=3)
                decoder.go(1)
                equal("%s, 0x%x" % (what, value), decoder.run(), IVA_ERROR)
                m.write(ECD3_BOX + 0x10, 6)     # resets of SyncBox and ECD3
                m.write(ECD3 + 0x408, 1)


def test_iva_buffer_end():
    """a bitstream buffer that reaches over the end of the shared memory"""
    blocks, luma, chroma = pcm_picture(6)
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        for buffer in (SL2_SIZE - 1024, SL2_SIZE - 16):
            decoder.picture(A_LUMA, A_CHROMA, A_MOTION)
            decoder.slice(pcm_slice(blocks), buffer=buffer)
            decoder.go(len(blocks))
            equal("slice at 0x%x" % buffer, decoder.run(), IVA_SLICE)
            equal_picture("picture", m, A_LUMA, A_CHROMA, luma, chroma)


def test_iva_random():
    """streams, tables and registers at random: nothing ends or hangs QEMU"""
    rng = random.Random(3)
    addresses = (0, 0x5a000000, 0x4e000000, 0xfffffff0, RAM + 0x1000, 0x40000000)
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        for turn in range(150):
            m.store(SL2, rng.randbytes(0x8000))
            m.store(SL2 + 0xe34, rng.randbytes(0x1400))
            m.store(SL2 + 0x2b900, rng.randbytes(0x100))
            decoder.picture(*rng.choices(addresses, k=3))
            m.write(SL2 + 0x366c0, rng.getrandbits(32))
            for i in range(16):
                m.store(SL2 + 0x1914 + i * 0x80,
                        struct.pack("<2I", *rng.choices(addresses, k=2)))
            size = rng.choice((0x00030003, 0x00800080, 0x00010080, 0x001e0032))
            decoder.slice(rng.randbytes(3000), 0, size=size,
                          place=rng.randrange(2048),
                          buffer=rng.choice((0, SL2_SIZE - 16)))
            m.store(SL2 + 0xe4b0, rng.randbytes(0x30))
            m.write(SL2 + 0xe4b0, rng.getrandbits(32) & ~(1 << 20))
            m.write(SL2 + 0xe4b4, rng.getrandbits(32) & ~(3 << 26))
            decoder.go(30)
            decoder.run(8)
            for _ in range(60):                 # then any register
                m.write(0x5a040000 + rng.choice((
                    rng.randrange(0x10000), rng.randrange(0x11000, 0x12000),
                    rng.randrange(0x19800, 0x19c10), rng.randrange(0x20000, 0x24000),
                    rng.randrange(0x30000, 0x32000))) // 4 * 4,
                    rng.choice((rng.getrandbits(32), 1 << rng.randrange(32),
                                rng.choice(addresses))))
            m.step(100000)
        m.qmp("query-status")


def test_iva_circle():
    """two tasks that start each other, each with the largest vDMA transfers"""
    icont2 = 0x5a060800
    with Machine("vp4r") as m:
        for i in range(128):
            m.store(0x5a051000 + i * 0x20, struct.pack(
                "<8I", 0, 0, 0, 0, 0, 0x00800000, RAM,
                1 << 31 | 2 << 29 | (i == 127) << 22 | 0xffff))
        for box, other in ((0x5a060000, 1), (icont2, 0)):
            m.write(box + 0x300, 0x140 | other)
            m.write(box + 0x310, 0x0004fff0 | other)
        for tasks in (ICONT1_TASKS, ICONT1_TASKS + 0x1000):
            m.write(tasks + 4 * 4, 1 << 13 | 2)
        start = time.monotonic()
        m.write(icont2 + 0x40, 0x440)
        for _ in range(20):
            m.step(10000)
        took = time.monotonic() - start
        equal("nobody asks the programs", m.read(ICONT1_IRQ), 0)
        assert took < 3, "%.1f s for 0.2 ms" % took
        m.write(IVA_RESET, 3)
        m.write(IVA_RESET, 7)
        m.step(10000)
        equal("progress after a reset", m.read(icont2 + 0x314), 0)


def test_iva_waiting_messages():
    """Messages that came while the program was at work: when it ends the task they
    start it again, as often as it needs no program, and then once with it"""
    box, task = 0x5a060000, 4
    count, end, asked = 0x5a070c90, 0x5a070c0c, 0x10000 << task
    with Machine("vp4r") as m:
        m.write(box + 0x310, 0xfff7)            # one source: ECD3's task 0
        m.write(ICONT1_TASKS + task * 4, 1 << 22 | 1)
        for _ in range(6):
            m.write(box + 0x40, task << 8 | 7)
        for waiting, irq in ((5, asked), (2, asked), (0, 0)):
            equal("counter, then %d wait" % waiting, m.read(count), 0)
            equal("the program is asked, then %d wait" % waiting,
                  m.read(ICONT1_IRQ), irq)
            m.write(ICONT1_IRQ + 4, irq)
            m.write(count, 2)
            m.write(end, 1 << task)
            m.step(100000)
        equal("counter without messages", m.read(count), 2)


def test_iva_reset():
    """a reset in the middle of a slice, by the reset line and of the machine"""
    blocks, luma, chroma = pcm_picture(4)
    with Machine("vp4r") as m:
        decoder = Decoder(m)
        for reset in (lambda: m.write(IVA_RESET, 7), m.reset, lambda: None):
            decoder.picture(A_LUMA, A_CHROMA, A_MOTION)
            decoder.slice(pcm_slice(blocks))
            decoder.go(2)
            equal("end of a slice after two macroblocks", decoder.run(5), 0)
            equal("macroblocks", m.read(ECD3 + 0x58), 2)
            reset()
            if m.read(ECD3 + 0x40):
                break
            equal("interrupts after the reset", m.read(ICONT1_IRQ), 0)
        decoder.go(len(blocks) - 2)
        equal("the rest", decoder.run(), IVA_SLICE)
        equal_picture("last", m, A_LUMA, A_CHROMA, luma, chroma)


def test_iva_snapshot():
    """in the middle of a slice"""
    blocks, luma, chroma = pcm_picture(5)
    decoder = Decoder(None)

    def before(m):
        decoder.m = m
        decoder.picture(A_LUMA, A_CHROMA, A_MOTION)
        decoder.slice(pcm_slice(blocks), place=1500)
        decoder.go(4)
        equal("end of a slice after four macroblocks", decoder.run(5), 0)

    def after(m):
        decoder.m = m
        equal("macroblocks", m.read(ECD3 + 0x58), 4)
        decoder.go(len(blocks) - 4)
        equal("the rest", decoder.run(), IVA_SLICE)
        equal_picture("after the snapshot", m, A_LUMA, A_CHROMA, luma, chroma)

    snapshot((), before, after)


# Allows the interrupt of task 0, then writes 0x77 to SL2 + 0x100 and waits. The
# FIQ handler, at 0x60, copies the interrupts to SL2 + 0x104 and clears them.
ICONT_PROGRAM = struct.pack(
    "<8I", 0xea000006, *[0xeafffffe] * 6, 0xea00000f) + struct.pack(
    "<16I", 0xe3a00502, 0xe280480f, 0xe3a03801, 0xe584342c, 0xe10f2000,
    0xe3c22040, 0xe121f002, 0xe3a01077, 0xe5801100, *[0xeafffffe] * 7
    ) + struct.pack(
    "<6I", 0xe3a08502, 0xe288980f, 0xe599a424, 0xe588a104, 0xe589a428, 0xe25ef004)


def test_iva_core():
    """a program on ICONT1, started twice, with a task that the SyncBox starts"""
    idle = struct.pack("<I", 0xeafffffe)        # b .
    with Machine("vp4r", program=idle) as m:
        for life in range(2):
            m.write(IVA_RESET, 7)
            m.store(SL2 + 0x100, bytes(8))
            m.write(IVA_RESET, 3)
            m.store(0x5a008000, ICONT_PROGRAM)
            time.sleep(0.1)
            equal("in reset", m.read(SL2 + 0x100), 0)
            m.write(ICONT1_TASKS, 1)            # ask the program
            m.write(0x5a060110, 0xfff7)         # one source: ECD3's task 0
            m.write(IVA_RESET, 2)
            wait_for("the program", lambda: m.read(SL2 + 0x100) == 0x77)
            m.write(0x5a060040, 7)
            wait_for("its interrupt", lambda: m.read(SL2 + 0x104) == 0x10000)


# ---------------------------------------------------------- video pipelines

def screen_line(m, y):
    """A line of the screen as (red, green, blue)"""
    name = m.directory.name + "/screen"
    m.qmp("screendump", filename=name)
    with open(name, "rb") as f:
        kind, size, _ = f.readline(), f.readline(), f.readline()
        assert kind == b"P6\n", kind
        width = int(size.split()[0])
        f.seek(y * width * 3, 1)
        data = f.read(width * 3)
    return [tuple(data[x:x + 3]) for x in range(0, len(data), 3)]


def test_video_pipeline():
    """NV12 with the driver's conversion factors, and twice as large"""
    dispc = 0x58001000
    with Machine("vp4r") as m:
        m.store(RAM + 0x1000, bytes((16, 16, 235, 235)) * 2)
        m.store(RAM + 0x2000, bytes((128, 128, 128, 128)))
        m.write(dispc + 0x834, 63 << 16 | 63)
        # BT.601: RCR RY, GY RCB, GCB GCR, BCR BY, BCB
        for i, value in enumerate((409 << 16 | 298, 298 << 16, 0x79c0730, 298,
                                   516)):
            m.write(dispc + 0x130 + i * 4, value)
        m.write(dispc + 0x0bc, RAM + 0x1000)
        m.write(dispc + 0x600, RAM + 0x2000)
        m.write(dispc + 0x0c8, 1 << 16 | 3)
        m.write(dispc + 0x0e4, 1 << 16 | 3)
        m.write(dispc + 0x0d8, 1)
        m.write(dispc + 0x0dc, 1)
        m.write(dispc + 0x0cc, 2 << 30 | 1)
        m.write(dispc + 0x848, 1)
        black, white = (0, 0, 0), (255, 255, 255)
        equal("grey", screen_line(m, 0)[:4], [black, black, white, white])
        m.store(RAM + 0x2000, bytes((128, 240, 128, 240)))
        equal("red", screen_line(m, 0)[0], (179, 0, 0))
        m.store(RAM + 0x2000, bytes((128, 128, 128, 128)))
        m.write(dispc + 0x0c8, 3 << 16 | 7)
        m.write(dispc + 0x0cc, 2 << 30 | 3 << 5 | 1)
        line = [pixel[0] for pixel in screen_line(m, 1)[:8]]
        equal("scaled", line, sorted(line))
        equal("ends", (line[0], line[7]), (0, 255))
        assert 40 < line[3] < 90 and 160 < line[4] < 215, line


# ----------------------------------------------------------- other screens

GPIO2, GPIO3, TOUCH_LINE = 0x48055000, 0x48057000, 1 << 9
SERIALIZER, DESERIALIZER, DCSD = 0x0c, 0x2c, 0x70


def i2c5_write(m, address, *data):
    m.write(I2C5 + 0xac, address)
    m.write(I2C5 + 0x98, len(data))
    m.write(I2C5 + 0xa4, 0x8603)
    if m.read(I2C5 + 0x24) & 2:
        m.write(I2C5 + 0x28, 0xffff)
        return False
    for byte in data:
        m.write(I2C5 + 0x9c, byte)
    m.write(I2C5 + 0x28, 0xffff)
    return True


def i2c5_read(m, address, size):
    m.write(I2C5 + 0xac, address)
    m.write(I2C5 + 0x98, size)
    m.write(I2C5 + 0xa4, 0x8403)
    if m.read(I2C5 + 0x24) & 2:
        m.write(I2C5 + 0x28, 0xffff)
        return None
    data = bytes(m.read(I2C5 + 0x9c) for _ in range(size))
    m.write(I2C5 + 0x28, 0xffff)
    return data


def chip_read(m, chip, register):
    assert i2c5_write(m, chip, register), "nothing at 0x%02x" % chip
    return i2c5_read(m, chip, 1)[0]


def finger(m, x, y, down):
    """x and y from 0 to 1"""
    events = [{"type": "abs", "data": {"axis": axis, "value":
                                       round(value * 0x7fff)}}
              for axis, value in (("x", x), ("y", y))]
    events.append({"type": "btn", "data": {"button": "left", "down": down}})
    assert "return" in m.qmp("input-send-event", events=events)


def crc16(data):
    crc = 0xffff
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = (crc << 1 ^ (0x1021 if crc & 0x8000 else 0)) & 0xffff
    return struct.pack(">H", crc)


def dcsd_message(m, number, size):
    assert i2c5_write(m, DCSD, number), "the display does not answer"
    data = i2c5_read(m, DCSD, size)
    equal("checksum", data[-2:] == crc16(data[:-2]), True)
    return data


def dcsd_touch(m, eleven_bits=False):
    """sequence number, x, y, down"""
    d = dcsd_message(m, 1, 8)
    if eleven_bits:
        x, y = (d[3] >> 2) << 5 | d[4] & 0x1f, (d[4] >> 5) << 8 | d[5]
    else:
        x, y = (d[3] >> 4) << 6 | d[4] & 0x3f, (d[4] >> 6) << 8 | d[5]
    return d[0], x, y, d[3] & 1


def dcsd_start(m):
    """What libmtouch-dcsd-vp4.so does first"""
    for register, value in (3, 0xda), (0x17, 0xde), (0xc6, 0x21), (4, 0x82):
        assert i2c5_write(m, SERIALIZER, register, value), "no serializer"
    chip_read(m, SERIALIZER, 0xc7)
    m.write(GPIO3 + 0x14c, TOUCH_LINE)
    m.write(GPIO3 + 0x24, 0)
    m.write(GPIO3 + 0x2c, 0xffffffff)


def line_fell(m):
    fell = bool(m.read(GPIO3 + 0x24) & TOUCH_LINE)
    m.write(GPIO3 + 0x2c, TOUCH_LINE)
    return fell


def snapshot(options, before, after, later=()):
    """before(m) in one machine, after(m) in another that goes on from there"""
    with tempfile.TemporaryDirectory() as directory:
        state = "file:%s/state" % directory
        with Machine("vp4r", *options) as m:
            before(m)
            m.qmp("migrate", uri=state)
            wait_for("the snapshot", lambda: m.qmp("query-migrate")["return"]
                     .get("status") == "completed", 60)
        with Machine("vp4r", *options, *later, "-incoming", state) as m:
            wait_for("the start", lambda: m.qmp("query-status")["return"]
                     ["status"] not in ("inmigrate", "prelaunch"), 60)
            after(m)


def test_screen_straps():
    """what the board tells about its screen"""
    for screen, big in (("built-in", 0), ("external-10", 0),
                        ("external-12", 1), ("mobis", 0)):
        with Machine("vp4r", "-machine", "screen=" + screen) as m:
            equal(screen + ": size pin", m.read(GPIO2 + 0x138) >> 27 & 1, big)
            equal(screen + ": touch controller of the built-in screen",
                  i2c5_write(m, 0x4a, 0, 0), screen == "built-in")
            equal(screen + ": serializer", i2c5_write(m, SERIALIZER, 0),
                  screen == "mobis")
    with Machine("vp4r", "-machine",
                 "screen=melco,board-info=0x02010002") as m:
        equal("address with build status 1", chip_read(m, 0x0d, 0xf5), ord("5"))


def test_fpdlink():
    """the way to the display's I2C bus, and the serializer's registers"""
    with Machine("vp4r", "-machine", "screen=mobis") as m:
        for turn in "first start", "after a reset":
            equal(turn + ": pass-through off", i2c5_write(m, DCSD, 5), False)
            equal(turn + ": deserializer", chip_read(m, DESERIALIZER, 0xf5),
                  ord("6"))
            equal(turn + ": general status", chip_read(m, SERIALIZER, 0x0c), 5)
            dcsd_start(m)
            equal(turn + ": pass-through on", i2c5_write(m, DCSD, 5), True)
            equal(turn + ": no other address", i2c5_write(m, 0x71, 5), False)
            # another ID for the same chip, read only bits, a register of none
            assert i2c5_write(m, SERIALIZER, 0x00, 0x0f << 1 | 1)
            equal(turn + ": old ID", i2c5_write(m, SERIALIZER, 0), False)
            assert i2c5_write(m, 0x0f, 0xf0, 0xff)
            equal(turn + ": ID code", chip_read(m, 0x0f, 0xf0), ord("_"))
            assert i2c5_write(m, 0x0f, 0xee, 0xff)
            equal(turn + ": reserved", chip_read(m, 0x0f, 0xee), 0)
            m.reset()
        dcsd_start(m)
        # one remote address under another, without the others
        for register, value in (0x17, 0x5e), (0x07, DCSD << 1), (0x08, 0x40 << 1):
            i2c5_write(m, SERIALIZER, register, value)
        equal("the display's own address", i2c5_write(m, DCSD, 5), False)
        equal("its alias", i2c5_write(m, 0x40, 5), True)
        equal("version through it", i2c5_read(m, 0x40, 10)[4:6], b"\1\1")
        i2c5_write(m, SERIALIZER, 1, 2)             # digital reset
        equal("alias after a digital reset", i2c5_write(m, 0x40, 5), False)


def test_dcsd_touch():
    """touches in both formats, with the interrupt over the cable"""
    for screen, eleven_bits, width, height in (("mobis", False, 1024, 768),
                                               ("melco", True, 800, 1280)):
        with Machine("vp4r", "-machine", "screen=" + screen) as m:
            finger(m, 0.5, 0.5, True)               # nobody listens yet
            finger(m, 0.5, 0.5, False)
            dcsd_start(m)
            equal("one touch in a message", dcsd_message(m, 5, 10)[4:6],
                  b"\1\1")
            sequence = dcsd_touch(m, eleven_bits)[0]
            for x, y in (0, 0), (1, 0), (0, 1), (1, 1), (0.3, 0.7):
                at = round(x * (width - 1)), round(y * (height - 1))
                for down in True, False:
                    finger(m, x, y, down)
                    equal("interrupt", line_fell(m), True)
                    equal("line", m.read(GPIO3 + 0x138) & TOUCH_LINE, 0)
                    equal("cause", chip_read(m, SERIALIZER, 0xc7), 0x21)
                    equal("line after it was read",
                          m.read(GPIO3 + 0x138) & TOUCH_LINE, TOUCH_LINE)
                    sequence = sequence + 1 & 0xff
                    got = dcsd_touch(m, eleven_bits)
                    assert (got[0] == sequence and got[3] == down and
                            abs(got[1] - at[0]) <= 1 and
                            abs(got[2] - at[1]) <= 1), "%s, expected %s %s" % (
                                got, at, down)
                    equal("no more", line_fell(m), False)
            # both at once: the second brings an interrupt of its own
            finger(m, 0.1, 0.1, True)
            finger(m, 0.1, 0.1, False)
            line_fell(m)
            for down, more in (1, True), (0, False):
                chip_read(m, SERIALIZER, 0xc7)
                equal("contact", dcsd_touch(m, eleven_bits)[3], down)
                equal("another one", line_fell(m), more)


def test_dcsd_bad_requests():
    """messages that do not exist, too long ones, and a driver that sleeps"""
    with Machine("vp4r", "-machine", "screen=mobis") as m:
        dcsd_start(m)
        for number in 0, 2, 6, 0xff:
            i2c5_write(m, DCSD, number)
            equal("no message %d" % number, i2c5_read(m, DCSD, 21), b"\xff" * 21)
        i2c5_write(m, DCSD, 1)
        equal("behind the end", i2c5_read(m, DCSD, 200)[8:], b"\xff" * 192)
        for i in range(200):
            finger(m, i / 200, 0.5, i % 3 != 2)
        finger(m, 1, 1, False)
        last = None
        for _ in range(16):
            last = dcsd_touch(m)
        equal("the newest is last", last[1:], (1023, 767, 0))
        equal("the queue has an end", dcsd_touch(m)[0], last[0])
        m.reset()
        dcsd_start(m)
        equal("after a reset", dcsd_touch(m), (0, 0, 0, 0))


def test_dcsd_snapshot():
    options = "-machine", "screen=mobis"

    def before(m):
        dcsd_start(m)
        finger(m, 1, 1, True)

    def after(m):
        m.write(GPIO3 + 0x14c, TOUCH_LINE)
        equal("line", m.read(GPIO3 + 0x138) & TOUCH_LINE, 0)
        equal("cause", chip_read(m, SERIALIZER, 0xc7), 0x21)
        equal("touch", dcsd_touch(m)[1:], (1023, 767, 1))
        finger(m, 1, 1, False)
        equal("the next one", dcsd_touch(m)[1:], (1023, 767, 0))
    snapshot(options, before, after)


def test_reboot_reads_boot_area():
    """The guest switches to the other boot image; its restart starts that."""
    nvm, areas = 0x1700000, (0xa00000, 0x1100000)
    with tempfile.TemporaryDirectory() as path:
        with open(path + "/emmc", "wb") as f:
            f.truncate(4 << 30)
            for number, area in enumerate(areas):
                f.seek(area)
                f.write(struct.pack("<4I", 0xea00003e, 0, 0x00ff7eeb, number))
            f.seek(nvm + 0x2b * 4)
            f.write(struct.pack("<I", 1))
        drive = "if=sd,format=raw,file=" + path + "/emmc"
        with Machine("vp4r", "-drive", drive, kernel=False) as m:
            word = 0x80100000 + 12
            equal("first start", m.read(word), 0)
            m.write(word, 0x55)
            m.qmp("system_reset")
            wait_for("the same image", lambda: m.read(word) == 0)
            # what the guest does through the card
            m.qmp("human-monitor-command", **{
                "command-line": 'qemu-io sd0 "write -P 2 %d 1"' % (nvm + 0xac)})
            m.qmp("system_reset")
            wait_for("the other image", lambda: m.read(word) == 1)
            entry = 0x400000e0
            equal("entry", m.read(entry), 0x80100000)
            m.qmp("human-monitor-command", **{
                "command-line": 'qemu-io sd0 "write -P 0 %d 4096"' % areas[1]})
            m.qmp("system_reset")
            wait_for("no image: the CPU stays in the ROM",
                     lambda: m.read(entry) == 0x40000100)


# ------------------------------------------------- USB: the telephone and its hub

class Ring:
    """TRBs in guest memory, for commands or one endpoint"""
    SIZE = 64

    def __init__(self, xhci, address):
        self.xhci, self.address = xhci, address
        self.next, self.cycle = 0, 1
        xhci.m.commands("memset 0x%x 0x%x 0" % (address, 16 * self.SIZE))

    def add(self, address, status, control):
        at = self.address + 16 * self.next
        self.xhci.m.store(at, struct.pack("<QII", address, status,
                                          control | self.cycle))
        self.next += 1
        if self.next == self.SIZE - 1:      # link to the start
            self.xhci.m.store(self.address + 16 * self.next, struct.pack(
                "<QII", self.address, 0, 6 << 10 | 2 | self.cycle))
            self.next, self.cycle = 0, self.cycle ^ 1
        return at


class Xhci:
    """As much of a driver as one device at the first port of a controller needs."""
    BASE, AREA = 0x48890000, 0x90000000
    BUFFER = AREA + 0x100000
    SUCCESS, STALL, SHORT = 1, 6, 13
    OUT, IN = 2, 3                          # endpoint 1 in both directions

    def __init__(self, m):
        self.m = m
        self.op = self.BASE + (m.read(self.BASE) & 0xff)
        self.doorbell = self.BASE + m.read(self.BASE + 0x14)
        self.interrupter = self.BASE + m.read(self.BASE + 0x18) + 0x20
        self.pending = []
        self.start()

    def write64(self, register, value):
        self.m.write(register, value)
        self.m.write(register + 4, 0)       # the model acts on this half

    def start(self):
        m, area = self.m, self.AREA
        m.write(self.op, 2)
        wait_for("the controller's reset", lambda: not m.read(self.op) & 2)
        m.commands("memset 0x%x 0x10000 0" % area)
        self.ring = Ring(self, area + 0x1000)
        self.events, self.taken, self.cycle = area + 0x3000, 0, 1
        m.store(area + 0x2000, struct.pack("<QII", self.events, 256, 0))
        m.write(self.op + 0x38, 8)                      # slots
        self.write64(self.op + 0x30, area)
        self.write64(self.op + 0x18, self.ring.address | 1)
        m.write(self.interrupter + 8, 1)
        self.write64(self.interrupter + 0x18, self.events)
        self.write64(self.interrupter + 0x10, area + 0x2000)
        m.write(self.op, 1)
        self.pending.clear()

    def arrived(self, kind, address=None, pipe=None):
        """The completion of one TRB, if it is there already"""
        while True:
            at = self.events + 16 * self.taken
            where, status, control = struct.unpack("<QII", self.m.load(at, 16))
            if control & 1 != self.cycle:
                break
            self.pending.append((control >> 10 & 63, where, status, control))
            self.taken = (self.taken + 1) % 256
            self.cycle ^= not self.taken
            self.write64(self.interrupter + 0x18,
                         self.events + 16 * self.taken | 8)
        for entry in self.pending:
            if entry[0] == kind and address in (None, entry[1]) and \
                    pipe in (None, entry[3] >> 16 & 31):
                return entry
        return None

    def event(self, kind, address=None, seconds=10, pipe=None):
        """Take the completion of one TRB: its code and what was left over"""
        wait_for("event %d" % kind, lambda: self.arrived(kind, address, pipe),
                 seconds)
        found = self.arrived(kind, address, pipe)
        self.pending.remove(found)
        return found[2] >> 24, found[2] & 0xffffff, found[3] >> 24

    def command(self, kind, address=0, slot=0):
        at = self.ring.add(address, 0, kind << 10 | slot << 24)
        self.m.write(self.doorbell, 0)
        code, _, slot = self.event(33, at)
        equal("command %d" % kind, code, self.SUCCESS)
        return slot

    def port(self):
        return self.m.read(self.op + 0x400)

    def plugged(self):
        return bool(self.port() & 1)

    def wait_plugged(self, wanted):
        for _ in range(100):
            if self.plugged() == wanted:
                return
            self.m.step(10000000)
            time.sleep(0.005)
        raise AssertionError("the telephone is %splugged in"
                             % ("not " if wanted else "still "))

    def reset_port(self):
        self.m.write(self.op + 0x400, 1 << 4 | 1 << 9)
        self.m.step()

    def context(self, *endpoints):
        """The input context: the slot and the endpoints as (number, type, ring,
        packet size, interval)"""
        speed = self.port() >> 10 & 15
        data = bytearray(0x420)
        last = max(endpoint[0] for endpoint in endpoints)
        struct.pack_into("<II", data, 0, 0, 1 | sum(1 << endpoint[0]
                                                    for endpoint in endpoints))
        struct.pack_into("<II", data, 0x20, speed << 20 | last << 27, 1 << 16)
        for number, kind, ring, size, interval in endpoints:
            struct.pack_into("<IIQI", data, 0x20 * (number + 1), interval << 16,
                             3 << 1 | kind << 3 | size << 16, ring.address | 1,
                             size)
        self.m.store(self.AREA + 0x4000, bytes(data))
        return self.AREA + 0x4000

    def enumerate(self):
        """Give the device an address; return maker, product"""
        self.reset_port()
        self.slot = self.command(9)
        self.m.store(self.AREA + 8 * self.slot,
                     struct.pack("<Q", self.AREA + 0x5000))
        self.control_ring = Ring(self, self.AREA + 0x6000)
        self.command(11, self.context((1, 4, self.control_ring, 64, 0)), self.slot)
        _, data = self.control(0x80, 6, 0x100, 0, 18)
        return struct.unpack("<HH", data[8:12])

    def forget(self):
        self.command(10, slot=self.slot)

    def control(self, kind, request, value, index, length, data=b""):
        """The code and what came, which may be less than length"""
        m, ring, into = self.m, self.control_ring, kind & 0x80
        m.store(self.BUFFER, data.ljust(length, b"\0") or b"\0")
        transfer = (3 if into else 2) if length else 0
        ring.add(int.from_bytes(struct.pack("<BBHHH", kind, request, value,
                                            index, length), "little"),
                 8, 2 << 10 | 1 << 6 | transfer << 16)
        if length:
            ring.add(self.BUFFER, length, 3 << 10 | bool(into) << 16 |
                     (1 << 5 | 1 << 2 if into else 0))
        ring.add(0, 0, 4 << 10 | 1 << 5 | (not into) << 16)
        m.write(self.doorbell + 4 * self.slot, 1)
        code, left, _ = self.event(32)      # a refusal ends it at an earlier TRB
        if code not in (self.SUCCESS, self.SHORT):
            return code, b""
        if not length or not into:
            return code, b""
        code, _, _ = self.event(32)         # of the status, after that of the data
        return code, m.load(self.BUFFER, length - left)

    def open_pipes(self):
        self.pipes = {self.OUT: Ring(self, self.AREA + 0x8000),
                      self.IN: Ring(self, self.AREA + 0x9000)}
        equal("set configuration", self.control(0, 9, 1, 0, 0)[0], self.SUCCESS)
        self.command(12, self.context((2, 2, self.pipes[2], 512, 0),
                                      (3, 6, self.pipes[3], 512, 0)), self.slot)

    def submit(self, pipe, address, length):
        """One transfer, of TRBs of 64 KiB at most; return its last TRB"""
        ring = self.pipes[pipe]
        while length > 0x10000:
            ring.add(address, 0x10000, 1 << 10 | 1 << 4 | 1 << 2)
            address, length = address + 0x10000, length - 0x10000
        at = ring.add(address, length, 1 << 10 | 1 << 5 | 1 << 2)
        self.m.write(self.doorbell + 4 * self.slot, pipe)
        return at

    def mtp(self, code, *parameters):
        """What a car asks a telephone that only charges: answer and data"""
        self.send(struct.pack("<IHHI%dI" % len(parameters),
                              12 + 4 * len(parameters), 1, code, 7, *parameters))
        data = b""
        while True:
            size, kind, answer, _ = struct.unpack_from(
                "<IHHI", got := self.receive(512))
            equal("length of the container", len(got), size)
            if kind == 3:
                return answer, data
            data = got[12:]

    def send(self, data):
        self.m.store(self.BUFFER, data or b"\0")
        return self.event(32, self.submit(self.OUT, self.BUFFER, len(data)))[0]

    def receive(self, length=16384):
        """What comes in one transfer, if it is less than 64 KiB"""
        self.submit(self.IN, self.BUFFER, length)
        _, left, _ = self.event(32, pipe=self.IN)   # of the TRB where data ends
        return self.m.load(self.BUFFER, min(length, 0x10000) - left)


class Phone:
    """The machine, the driver, and the program in the place of the app"""

    def __init__(self, *options):
        self.directory = tempfile.TemporaryDirectory()
        self.path = self.directory.name + "/app"
        self.m = self.machine(*options)
        self.car = Xhci(self.m)

    def machine(self, *options):
        return Machine("vp4r", "-chardev", "socket,id=app,server=on,wait=off,"
                       "path=" + self.path, "-device", "accessory-phone,"
                       "bus=usb-bus.0,port=1,vendorid=0x18d1,chardev=app",
                       *options)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.m.close()

    def connect(self):
        self.app = socket.socket(socket.AF_UNIX)
        self.app.settimeout(5)
        self.app.connect(self.path)
        self.car.wait_plugged(True)

    def begin(self):
        """What a car does until the two pipes are there"""
        car = self.car
        equal("a telephone that charges", car.enumerate()[1], 1)
        equal("the protocol", car.control(0xc0, 51, 0, 0, 2)[1][0], 2)
        for index, text in enumerate((b"Maker\0", b"Model\0")):
            car.control(0x40, 52, 0, index, len(text), text)
        equal("start", car.control(0x40, 53, 0, 0, 0)[0], car.SUCCESS)
        car.wait_plugged(False)
        car.forget()
        car.wait_plugged(True)
        assert car.enumerate() == (0x18d1, 0x2d00), "not an accessory"
        car.open_pipes()

    def app_reads(self, length):
        data = b""
        while len(data) < length:
            more = self.app.recv(length - len(data))
            assert more, "the program was disconnected"
            data += more
        return data

    def app_is_gone(self):
        self.app.settimeout(5)
        try:
            while self.app.recv(65536):
                pass
        except ConnectionError:
            pass


def test_phone_session():
    """The way of a telephone: plugged in with the program, accessory after the
    car's requests, two pipes, and unplugged when the program ends"""
    with Phone() as phone:
        phone.m.step(2000000000)
        assert not phone.car.plugged(), "plugged in without a program"
        phone.connect()
        phone.begin()
        equal("sending", phone.car.send(b"version?"), Xhci.SUCCESS)
        assert phone.app_reads(8) == b"version?"
        phone.app.sendall(b"one")
        assert phone.car.receive() == b"one"
        at = phone.car.submit(Xhci.IN, Xhci.BUFFER, 512)    # it waits
        assert "return" in phone.m.qmp("query-status")
        phone.app.sendall(b"later")
        code, left, _ = phone.car.event(32, at)
        assert (code, left) == (Xhci.SHORT, 512 - 5), (code, left)
        data = random.randbytes(300000)
        writer = threading.Thread(target=phone.app.sendall, args=(data,))
        writer.start()
        got = b""
        while len(got) < len(data):
            got += phone.car.receive()
        writer.join()
        assert got == data, "bytes to the car are wrong"
        phone.app.close()
        phone.car.wait_plugged(False)
        phone.car.forget()
        phone.connect()
        assert phone.car.enumerate() == (0x18d1, 1), "it still is an accessory"


def test_phone_mtp():
    """Before the accessory mode it is a telephone that offers its files, as the
    USB launcher expects it, and has none while it is locked."""
    with Phone() as phone:
        phone.connect()
        car = phone.car
        car.enumerate()
        name = car.control(0x80, 6, 0x3ee, 0, 18)[1]
        assert name[2:16] == "MSFT100".encode("utf-16-le"), name
        function = car.control(0xc0, name[16], 0, 4, 40)[1][16:]
        assert function[2:10] == b"MTP\0\0\0\0\0", function
        car.open_pipes()
        equal("status", int.from_bytes(car.control(0xa1, 0x67, 0, 0, 4)[1],
                                       "little"), 0x20010004)
        equal("storages without a session", car.mtp(0x1004)[0], 0x2003)
        answer, data = car.mtp(0x1001)
        assert answer == 0x2001 and "Virtual Phone".encode("utf-16-le") in data
        equal("session", car.mtp(0x1002, 1)[0], 0x2001)
        equal("another one", car.mtp(0x1002, 2)[0], 0x201e)
        assert car.mtp(0x1004) == (0x2001, bytes(4)), "it has storage"
        equal("objects", car.mtp(0x1007, 0xffffffff, 0, 0)[0], 0x2008)
        equal("no such command", car.mtp(0x9999)[0], 0x2005)
        equal("data nobody wants", car.send(struct.pack(
            "<IHHI", 1 << 20, 2, 0x100d, 7) + bytes(60000)), Xhci.SUCCESS)
        # two commands and no reading: the second has to wait
        command = struct.pack("<IHHI", 12, 1, 0x1001, 8)
        car.send(command)
        phone.m.store(Xhci.BUFFER + 4096, command)
        at = car.submit(Xhci.OUT, Xhci.BUFFER + 4096, 12)
        car.receive(512)
        car.receive(512)
        equal("the second one", car.event(32, at)[0], Xhci.SUCCESS)
        car.receive(100)                    # and half of its answer is read
        equal("cancel", car.control(0x21, 0x64, 0, 0, 0)[0], Xhci.SUCCESS)
        equal("no session", car.mtp(0x1004)[0], 0x2003)
        equal("not a command", car.send(b"\xff" * 12), Xhci.STALL)


def test_phone_slow_app():
    """A program that does not read makes the car wait, not the emulator, and
    nothing gets lost"""
    with Phone() as phone:
        phone.connect()
        phone.begin()
        car, size, sent = phone.car, 0x10000, b""
        while True:
            chunk = random.randbytes(size)
            address = Xhci.BUFFER + len(sent)
            phone.m.store(address, chunk)
            sent += chunk
            at = car.submit(Xhci.OUT, address, size)
            try:
                equal("sending", car.event(32, at, 0.5)[0], Xhci.SUCCESS)
            except AssertionError as error:
                assert "does not come" in str(error), error
                break
            assert len(sent) < 8 * MIB, "it takes everything"
        assert "return" in phone.m.qmp("query-status")
        got = b""
        while len(got) < len(sent) - size:
            got += phone.app_reads(size)

        def rest():
            phone.m.step()                  # the guest's clock lets the car go on
            phone.app.setblocking(False)
            nonlocal got
            try:
                got += phone.app.recv(size)
            except BlockingIOError:
                pass
            return len(got) == len(sent)
        wait_for("the rest", rest)
        assert got == sent, "bytes from the car are wrong"
        equal("the last transfer", car.event(32, at)[0], Xhci.SUCCESS)


def test_phone_unplugged():
    """The program ends while transfers in both directions wait."""
    with Phone() as phone:
        for _ in range(3):
            phone.connect()
            phone.begin()
            car = phone.car
            car.submit(Xhci.IN, Xhci.BUFFER, 16384)
            for _ in range(24):             # more than fits
                car.submit(Xhci.OUT, Xhci.BUFFER, 0x10000)
            phone.app.close()
            car.wait_plugged(False)
            car.forget()
            car.start()
        assert phone.m.memory() < 1000


def test_phone_cable():
    """The cable is pulled out in a session, and as long as it is out nothing
    brings the telephone back."""
    with Phone() as phone:
        path = phone.m.qmp("qom-list",
                           path="/machine/peripheral-anon")["return"]
        path = "/machine/peripheral-anon/" + next(
            entry["name"] for entry in path
            if entry["type"] == "child<accessory-phone>")

        def cable(out):
            phone.m.qmp("qom-set", path=path, property="unplugged", value=out)

        def stays_out():
            for _ in range(100):
                phone.m.step(100000000)
                assert not phone.car.plugged(), "it came back by itself"

        for _ in range(3):
            phone.connect()
            phone.begin()
            equal("sending", phone.car.send(b"version?"), Xhci.SUCCESS)
            phone.car.submit(Xhci.IN, Xhci.BUFFER, 16384)
            cable(out=True)
            phone.car.wait_plugged(False)
            phone.app_is_gone()
            phone.app.close()
            stays_out()
            app = socket.socket(socket.AF_UNIX)
            app.connect(phone.path)             # a relay that tries again
            stays_out()
            cable(out=False)
            phone.car.wait_plugged(True)
            app.close()
            phone.car.wait_plugged(False)
            phone.car.forget()
            phone.car.start()


def test_phone_bad_requests():
    """Lengths and requests that no car sends"""
    with Phone() as phone:
        phone.connect()
        car = phone.car
        car.enumerate()
        for request in ((0x40, 53, 0, 0, 0),            # start without a name
                        (0x40, 52, 0, 6, 4, b"abc\0"),  # there are six strings
                        (0x40, 52, 0, 0xffff, 4, b"abc\0"),
                        (0x40, 58, 1, 0, 0), (0x40, 99, 0, 0, 0)):
            car.forget()
            car.enumerate()
            equal("request %d" % request[1], car.control(*request)[0], Xhci.STALL)
        car.forget()
        car.enumerate()
        equal("a string without an end",
              car.control(0x40, 52, 0, 2, 4096, b"%s" * 2048)[0], Xhci.SUCCESS)
        assert phone.m.qmp("query-status")
        car.forget()
        phone.begin()
        equal("nothing", car.send(b""), Xhci.SUCCESS)
        equal("one byte", car.send(b"x"), Xhci.SUCCESS)
        assert phone.app_reads(1) == b"x"
        phone.app.sendall(b"y")
        assert car.receive(MIB) == b"y"
        # more than the device ever keeps: refused, or the pipe would wait forever
        car.submit(Xhci.OUT, Xhci.BUFFER, 2 * MIB)
        equal("two MiB in one transfer", car.event(32)[0], Xhci.STALL)


def test_phone_reset():
    """A reset of the machine or of the bus ends the session: the program hears
    of it, and the telephone only charges again."""
    for reset in ("machine", "port"):
        with Phone() as phone:
            phone.connect()
            phone.begin()
            phone.car.send(b"hello")
            phone.app_reads(5)
            phone.app.sendall(b"not read by the car")
            time.sleep(0.2)
            if reset == "machine":
                phone.m.reset()
            else:
                phone.car.reset_port()
            phone.app_is_gone()
            phone.car.start()
            phone.car.wait_plugged(False)
            phone.connect()
            assert phone.car.enumerate() == (0x18d1, 1), "still an accessory"
    with Phone() as phone:                  # nothing said yet: no reason to end
        phone.connect()
        phone.m.reset()
        phone.car.start()
        phone.car.wait_plugged(True)
        phone.begin()


def test_phone_snapshot():
    """Loaded without a session it goes on; a session ends, because the program
    is not part of the snapshot."""
    for talked in (False, True):
        with Phone() as phone:
            state = "file:%s/state" % phone.directory.name
            phone.connect()
            phone.begin()
            if talked:
                phone.car.send(b"hello")
            phone.m.qmp("migrate", uri=state)
            wait_for("the snapshot", lambda: phone.m.qmp("query-migrate")["return"]
                     .get("status") == "completed", 60)
            phone.m.close()
            phone.app.close()
            phone.m = phone.car.m = phone.machine("-incoming", "defer")
            phone.app = socket.socket(socket.AF_UNIX)
            phone.app.settimeout(5)
            phone.app.connect(phone.path)
            time.sleep(0.2)
            assert "return" in phone.m.qmp("migrate-incoming", uri=state)
            wait_for("the start", lambda: phone.m.qmp("query-status")["return"]
                     ["status"] not in ("inmigrate", "prelaunch"), 60)
            if talked:
                phone.car.wait_plugged(False)
                phone.car.forget()
                phone.car.wait_plugged(True)
                assert phone.car.enumerate() == (0x18d1, 1), "still an accessory"
            else:
                equal("sending", phone.car.send(b"again"), Xhci.SUCCESS)
                assert phone.app_reads(5) == b"again"


def test_media_hub():
    """The hub of the car is one that the firmware knows, at port 1."""
    with Machine("vp4r", "-device", "vp4r-media-hub,bus=usb-bus.0,port=1") as m:
        car = Xhci(m)
        car.wait_plugged(True)
        assert car.enumerate() == (0x2996, 0x0116)


def test_android_auto_relay():
    """The app is called when the radio speaks. Without it, or when one side
    ends, the telephone is unplugged; when QEMU has gone, the relay ends."""
    relay = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                         "guest", "aa_relay.py")
    with tempfile.TemporaryDirectory() as directory:
        cable, app = socket.socket(socket.AF_UNIX), socket.socket()
        cable.bind(directory + "/usb")
        cable.listen(1)
        app.bind(("127.0.0.1", 0))              # nobody listens yet
        for side in cable, app:
            side.settimeout(20)
        process = subprocess.Popen(
            [sys.executable, relay, directory + "/usb",
             "127.0.0.1:%d" % app.getsockname()[1]], stderr=subprocess.DEVNULL)

        def radio():
            link = cable.accept()[0]
            link.settimeout(20)
            link.sendall(b"version?")
            return link

        def unplugged(link):
            try:
                return not link.recv(1)
            except ConnectionResetError:        # it had not read everything
                return True
        try:
            assert unplugged(radio()), "the telephone stays without the app"
            app.listen(1)
            link = radio()
            program = app.accept()[0]
            program.settimeout(20)
            assert program.makefile("rb").read(8) == b"version?"
            data = random.randbytes(1 << 20)
            sender = threading.Thread(target=program.sendall, args=(data,))
            sender.start()
            assert link.makefile("rb").read(len(data)) == data
            sender.join()
            program.close()
            assert unplugged(link), "the telephone stays when the app has ended"
            cable.accept()[0].close()
            cable.close()
            process.wait(20)
        finally:
            process.kill()
            process.wait()


class TouchScreen(Xhci):
    """A driver for the external screen's touch panel, on the second controller"""
    BASE = 0x488d0000

    def __init__(self, m):
        super().__init__(m)
        self.enumerate()
        self.reports = Ring(self, self.AREA + 0x8000)
        equal("set configuration", self.control(0, 9, 1, 0, 0)[0], self.SUCCESS)
        self.command(12, self.context((3, 7, self.reports, 8, 6)), self.slot)

    def ask_report(self, size=8):
        self.asked = self.reports.add(self.BUFFER, size, 1 << 10 | 1 << 5)
        self.m.write(self.doorbell + 4 * self.slot, 3)

    def report(self):
        """Tip switch, x, y; None if there is no news"""
        for _ in range(50):
            if self.arrived(32, self.asked):
                self.event(32, self.asked)
                return struct.unpack("<BHH", self.m.load(self.BUFFER, 5))
            self.m.step()
        return None


def test_usb_touchscreen():
    """A HID touch screen: what its driver sees, and wrong requests"""
    with Machine("vp4r", "-machine", "screen=external-10") as m:
        usb = TouchScreen(m)
        _, report = usb.control(0x81, 6, 0x2200, 0, 255)
        equal("usage: touch screen", report[:4], b"\x05\x0d\x09\x04")
        _, interface = usb.control(0x80, 6, 0x0200, 0, 255)
        equal("length of the report descriptor", interface[9 + 9 + 7],
              len(report))
        equal("report on request", usb.control(0xa1, 1, 0x100, 0, 5)[1][0], 0)
        equal("a short read", len(usb.control(0x81, 6, 0x2200, 0, 3)[1]), 3)
        # what the stock devi-hid makes of the raw values, see docs/displays.md
        across, down = (639 << 16) // 1023, (479 << 16) // 1023
        for x, y in (0, 0), (1023, 0), (0, 767), (1023, 767), (511, 200):
            for touched in True, False:
                usb.ask_report()
                equal("no report without a touch", usb.report(), None)
                finger(m, x / 1023, y / 767, touched)
                tip, raw_x, raw_y = usb.report()
                at = raw_x * across >> 16, raw_y * down >> 16
                assert (tip == touched and abs(at[0] - x) < 2 and
                        abs(at[1] - y) < 2), "%s, expected %d, %d" % (at, x, y)
        for bad in (0xa1, 0x55, 0, 0, 8), (0x21, 9, 0x200, 0, 8), \
                (0x81, 6, 0x2100, 9, 9), (0xc0, 1, 0, 0, 64):
            equal("request %s" % (bad,), usb.control(*bad)[0], usb.STALL)
            usb = TouchScreen(m)
        usb.ask_report(2)                           # a buffer too small for it
        finger(m, 0, 0, True)
        equal("the machine goes on", usb.report() is not None, True)
        for i in range(200):
            finger(m, i / 200, 0.5, i % 3 != 2)
        assert "return" in m.qmp("query-status")
        m.reset()
        usb = TouchScreen(m)
        usb.ask_report()
        equal("nothing of before the reset", usb.report(), None)


def test_usb_touchscreen_snapshot():
    def before(m):
        nonlocal usb
        usb = TouchScreen(m)
        finger(m, 1, 0, True)
        finger(m, 1, 0, False)

    def after(m):
        usb.m = m
        for down in 1, 0:
            usb.ask_report()
            equal("report", usb.report(), (down, 4095, 0))
    usb = None
    snapshot(("-machine", "screen=external-12"), before, after)


def main():
    tests = {name[5:]: function for name, function in globals().items()
             if name.startswith("test_")}
    failed = 0
    for name in sys.argv[1:] or tests:
        try:
            tests[name]()
            print("ok    " + name, flush=True)
        except Exception as error:      # any other is a finding too
            failed += 1
            print("FAIL  %s: %s" % (name, str(error) or repr(error)), flush=True)
    sys.exit(failed > 0)


if __name__ == "__main__":
    main()
