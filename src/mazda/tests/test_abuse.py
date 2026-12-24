#!/usr/bin/env python3
"""What a guest may do to the models without hanging or harming the emulator.

usage: test_abuse.py [--qemu FILE] [--work DIR] [--fuzz ROUNDS] [--seed N] [TEST...]

Every test starts its own QEMU with -accel qtest: no guest code runs, the test
writes registers and memory as a driver would. No firmware is needed, the boot
image is made here. No network port is opened. After each abuse QEMU has to
answer on its control socket quickly, and must not have died.
"""
import argparse, json, os, random, shutil, signal, socket, struct, subprocess, sys
import tempfile, time, zlib

RAM, RAM_END = 0x10000000, 0x50000000
GC3D, GC2D, VG = 0x00130000, 0x00134000, 0x02204000
APBH, GPMI, CAAM, SDMA = 0x00110000, 0x00112000, 0x02100000, 0x020ec000
VPU, IPU, USDHC3, ECSPI2, UART1 = (0x02040000, 0x02600000, 0x02198000,
                                   0x0200c000, 0x02020000)
SSI1, AUDMUX, I2C1, CCM, UART4 = (0x02028000, 0x021d8000, 0x021a0000,
                                  0x020c4000, 0x021f0000)
SLOW = 2.0              # seconds that QEMU may keep its main lock, at most


def f2u(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


class VM:
    def __init__(self, opts, *extra):
        self.threads, self.qemu = opts.threads, opts.qemu
        self.dir = tempfile.mkdtemp(prefix='abuse.', dir=opts.work)
        nor = self.dir + '/nor.img'
        start, offset = 0x907000, 0x400
        ivt = struct.pack('<8I', 0x402000d1, start, 0, 0, start + offset + 32,
                          start + offset, 0, 0)
        with open(nor, 'wb') as f:
            f.seek(offset)
            f.write(ivt + struct.pack('<3I', start, 0x1000, 0))
            f.truncate(8 << 20)
        ends = []
        for name in 'qtest', 'qmp':
            s = socket.socket(socket.AF_UNIX)
            s.bind(self.dir + '/' + name)
            s.listen(1)
            s.settimeout(60)
            ends.append(s)
        self.log = self.dir + '/log'
        self.err = open(self.dir + '/err', 'w+')
        self.p = subprocess.Popen(
            ['nice', opts.qemu, '-M', 'mazda-cmu', '-accel', 'qtest',
             '-display', 'none', '-nic', 'none', '-serial', 'null',
             '-global', f'imx6-gc.threaded={"on" if opts.threads else "off"}',
             '-d', 'guest_errors,unimp', '-D', self.log,
             '-drive', f'if=mtd,index=0,format=raw,file={nor},snapshot=on',
             '-qtest', f'unix:{self.dir}/qtest',
             '-qtest-log', '/dev/null', '-qmp',
             f'unix:{self.dir}/qmp', *extra],
            stdout=self.err, stderr=self.err,
            env={**os.environ, 'TMPDIR': self.dir,
                 'ASAN_OPTIONS': 'detect_leaks=0:allocator_may_return_null=1'})
        try:
            self.q = ends[0].accept()[0]
            self.m = ends[1].accept()[0].makefile('rw')
        except socket.timeout:
            raise SystemExit('QEMU does not start: ' + self.end())
        finally:
            for s in ends:
                s.close()
        self.m.readline()
        self.qmp('qmp_capabilities')

    def qmp(self, command, **arguments):
        self.m.write(json.dumps({'execute': command, 'arguments': arguments}))
        self.m.write('\n')
        self.m.flush()
        while True:
            line = self.m.readline()
            if not line:
                raise EOFError
            r = json.loads(line)
            if 'return' in r or 'error' in r:
                return r

    def cmd(self, text):
        """A qtest command; fails when QEMU needs longer than SLOW for it."""
        self.q.settimeout(120)
        t = time.monotonic()
        self.q.sendall(text.encode() + b'\n')
        b = b''
        while not b.endswith(b'\n') or b.rsplit(b'\n', 2)[-2][:3] == b'IRQ':
            d = self.q.recv(1 << 20)
            if not d:
                raise EOFError
            b += d
        took = time.monotonic() - t
        assert took < SLOW, f'"{text[:40]}" held QEMU for {took:.1f} s'
        r = [x for x in b.decode().split('\n') if x and x[:3] != 'IRQ'][-1]
        assert r.startswith('OK'), r
        return r[3:]

    def w(self, a, v):
        self.cmd(f'writel {a:#x} {v & 0xffffffff:#x}')

    def r(self, a):
        return int(self.cmd(f'readl {a:#x}'), 16)

    def put(self, a, data):
        self.cmd(f'write {a:#x} {len(data):#x} 0x{data.hex()}')

    def words(self, a, *v):
        self.put(a, struct.pack(f'<{len(v)}I', *(x & 0xffffffff for x in v)))

    def get(self, a, n):
        return bytes.fromhex(self.cmd(f'read {a:#x} {n:#x}')[2:])

    def run(self, ms=1, turns=5):
        """Let guest time pass in small pieces."""
        for _ in range(turns):
            self.cmd(f'clock_step {int(ms * 1e6)}')
            for _ in range(10 if self.threads else 0):
                time.sleep(.005)
                if all(self.r(g + 4) & 0xfff for g in (GC3D, GC2D, VG)):
                    break

    def rss(self):
        with open(f'/proc/{self.p.pid}/status') as f:
            return int(next(x for x in f if x[:6] == 'VmHWM:').split()[1]) >> 10

    def logged(self, text):
        with open(self.log, errors='replace') as f:
            return f.read().count(text)

    def end(self):
        self.p.kill()
        self.p.wait()
        self.err.seek(0)
        text = self.err.read()[-3000:]
        if os.path.exists(self.log):
            with open(self.log, errors='replace') as f:
                text += f.read()[-1000:]
        shutil.rmtree(self.dir)
        return text


# ---- no way out for the guest

def t_no_network(vm):
    """Nothing starts QEMU with its default network, and it has none."""
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    r = subprocess.run([vm.qemu, '-M', 'mazda-cmu', '-netdev', 'help'],
                       capture_output=True, text=True)
    assert 'user' not in (r.stdout + r.stderr).split(), 'QEMU with slirp'
    fake, said = vm.dir + '/fake', vm.dir + '/said'
    with open(fake, 'w') as f:
        f.write(f'#!/bin/sh\necho "$*" >> {said}\n')
    os.chmod(fake, 0o755)
    store = vm.dir + '/a store'
    os.mkdir(store)
    for name in 'nor', 'nand', 'emmc':
        open(f'{store}/{name}.img', 'w').close()
    ways = [], ['--realtime'], ['--headless', '--persist']
    for way in ways:
        subprocess.run(['sh', here + '/run.sh', *way, store], check=True,
                       env={**os.environ, 'QEMU': fake})
    os.rename(store, store + ',b')
    r = subprocess.run(['sh', here + '/run.sh', store + ',b'],
                       stderr=subprocess.PIPE, env={**os.environ, 'QEMU': fake})
    assert r.returncode == 2, 'a comma in the path'
    code = ('import importlib.util as u, sys; '
            's = u.spec_from_file_location("m", sys.argv[1]); '
            'm = u.module_from_spec(s); s.loader.exec_module(m); '
            'm.Console(sys.argv[2], sys.argv[3]).vm.wait()')
    subprocess.run([sys.executable, '-I', '-c', code,
                    here + '/make_storage.py', fake, vm.dir], check=True)
    with open(said) as f:
        lines = f.read().splitlines()
    assert len(lines) == len(ways) + 1
    for line in lines:
        assert ' -nic none ' in line, line


# ---- the GPU cores

class GC:
    """Builds a command stream and starts the front end on it."""
    def __init__(self, vm, base, at=RAM + 0x200000):
        self.vm, self.base, self.at, self.v = vm, base, at, []

    def state(self, address, *values):
        self.v += [1 << 27 | (len(values) & 1023) << 16 | address // 4, *values]
        self.v += [0] * (len(self.v) & 1)

    def floats(self, address, *values):
        self.state(address, *map(f2u, values))

    def go(self):
        self.vm.words(self.at, *self.v, 2 << 27, 0)
        self.v = []
        self.vm.w(self.base + 0x654, self.at)
        self.vm.w(self.base + 0x658, 0x10000)

    def busy(self):
        return self.vm.r(self.base + 4) & 0xfff != 0xfff

    def reset(self):
        self.vm.w(self.base, 0x1000)
        assert not self.busy(), 'still at work after a reset'
        assert self.vm.r(self.base) & 0x70000 == 0x70000


def t_gc_link_to_itself(vm):
    g = GC(vm, GC3D)
    vm.words(g.at, 8 << 27 | 1, g.at)
    vm.w(GC3D + 0x654, g.at)
    vm.w(GC3D + 0x658, 0x10000)
    vm.run()
    assert g.busy()
    g.reset()


def t_vg_fetch_itself(vm):
    a = RAM + 0x1000
    vm.words(a, 5 << 28 | 1, a)
    vm.w(VG + 0x500, a)
    vm.w(VG + 0x504, 1)
    vm.run()
    vm.words(a, 3 << 28, 0)             # 4096 states, again and again
    vm.words(a + 4100, 5 << 28, a, 5 << 28, a)
    vm.run()
    GC(vm, VG).reset()


def t_gc_resolve_huge(vm):
    for clear in 0, 0x1000f:
        g = GC(vm, GC3D)
        g.state(0x1604, 6 | 6 << 8)
        g.state(0x1620, 0xffffffff)
        g.state(0x163c, clear)
        g.state(0x16c0, RAM, RAM)
        g.state(0x16e0, RAM, RAM)
        g.state(0x1600, 0xbadabeeb)
        g.go()
        vm.run()
        assert g.busy()
        g.reset()


def t_gc_yuv_huge(vm):
    g = GC(vm, GC3D)
    g.state(0x1678, 1, 0xffffffff, RAM, 0, RAM, 0, RAM, 0, RAM, 0)
    g.state(0x1600, 1)
    g.go()
    vm.run()
    assert g.busy()
    g.reset()


def draw_setup(g, shader=(0x11 | 1 << 12 | 15 << 23, 0, 0, 0), length=512, size=8192.0):
    g.state(0x0600, 8)                  # one attribute of 4 floats
    g.state(0x0680, RAM)
    g.state(0x06a0, 16)
    g.vm.put(RAM, struct.pack('<12f', 0, 0, 0, 1, 2 * size, 0, 0, 1, 0,
                              2 * size, 0, 1))
    g.vm.put(RAM + 0x10000, struct.pack('<6H', 0, 1, 2, 0, 1, 2) * 0x8000)
    g.state(0x0644, RAM + 0x10000, 1)   # indices, 16 bit
    g.state(0x0808, 1)
    g.state(0x085c, 511 << 16 | 511)    # vertex shader: nothing
    g.floats(0x0a00, 1, 1, 1, 0, 0, 0)
    g.state(0x0a34, 0x2000)
    g.floats(0x0c00, 0, 0, size, size)
    g.state(0x101c, (length - 1) << 16)
    g.state(0x142c, 6 | 15 << 8)
    g.state(0x1434, 0x2000)
    g.state(0x1460, RAM + 0x1000000, RAM + 0x2000000)
    for i in range(0, length, 128):
        g.state(0xc000 + i * 16, *shader * min(128, length - i))
    g.state(0xc000 + 511 * 16, 0, 0, 0, 0)


def t_gc_draw_huge(vm):
    g = GC(vm, GC3D)
    draw_setup(g)
    g.v += [6 << 27, 4, 0, 0x10000, 0, 0]
    g.go()
    vm.run()
    assert g.busy()
    g.reset()
    draw_setup(g)
    g.v += [5 << 27, 4, 0, 0xffffff]
    g.go()
    vm.run()
    assert vm.logged('primitive type 4, 16777215 of them') == 1


def t_gc_draw_works(vm):
    """The set-up of the two tests around this one does draw."""
    g = GC(vm, GC3D)
    draw_setup(g, (9 | 1 << 12 | 15 << 23, 0, 0, 1 << 3 | 0xe4 << 14 |
                   2 << 28), 1, 16.0)
    g.floats(0x7000, 1, 0, 1, 1)
    g.v += [5 << 27, 4, 0, 1]
    g.go()
    vm.run()
    assert not g.busy()
    assert vm.get(RAM + 0x1000000, 4) == bytes([255, 0, 255, 255])


def t_gc_textures_huge(vm):
    before = vm.rss()
    g = GC(vm, GC3D)
    draw_setup(g, length=1)
    g.state(0x101c, 11 << 16)
    code = []
    for i in range(12):
        code += [0x18 | i << 27, 1 << 11, 0, 0]
        g.state(0x2000 + i * 4, 2 | 1 << 7 | 1 << 11 | 7 << 13)
        g.state(0x2040 + i * 4, 8192 << 16 | 8192)
        g.state(0x2400 + i * 4, RAM)
    g.state(0xc000, *code)
    g.v += [5 << 27, 4, 0, 1]
    g.go()
    vm.run(turns=300)
    assert vm.logged('texels in a draw') == 1
    assert vm.rss() - before < 400, f'{vm.rss() - before} MiB'


def t_gc_page_crossing(vm):
    """The last bytes of the guest's memory, and not aligned."""
    g = GC(vm, GC3D)
    for clear in 0, 0x1000f:
        g.state(0x1604, 6 | 6 << 8)
        g.state(0x1620, 4 << 16 | 4)
        g.state(0x163c, clear)
        g.state(0x16c0, RAM_END - 2, RAM_END - 2)
        g.state(0x16e0, RAM_END - 2, RAM_END - 2)
        g.state(0x1600, 1)
    g.state(0x1678, 1, 4 << 16 | 4, RAM_END - 4, 0, RAM_END, 0, RAM_END, 0,
            RAM_END - 2, 0)
    g.state(0x1600, 1)
    g.go()
    vm.run()
    assert vm.logged('is not aligned') >= 2


def t_gc_only_memory(vm):
    """Not to registers, not its own either, and not to the boot ROM."""
    rom = vm.get(0x40, 64)
    vm.w(GC2D + 0x14, 0x55)
    for target in GC2D, GC3D, 0:
        g = GC(vm, GC3D)
        g.state(0x1604, 6 | 6 << 8)
        g.state(0x1620, 4 << 16 | 64)
        g.state(0x163c, 0x1000f, 0xffffffff)
        g.state(0x16e0, target, target)
        g.state(0x1600, 1)
        g.go()
        vm.run()
    assert vm.get(0x40, 64) == rom
    assert vm.r(GC2D + 0x14) == 0x55
    vm.w(GC3D + 0x654, GC3D + 0x600)    # commands out of its own registers
    vm.w(GC3D + 0x658, 0x10000)
    vm.run()
    assert vm.r(GC3D + 4) & 1


def t_gc_log_flood(vm):
    g = GC(vm, GC3D)
    for turn in range(4):
        for i in range(500):
            g.state(0x1604, 0x60 | (turn * 500 + i) << 8)
            g.state(0x1600, 1)
        g.go()
        vm.run()
    assert vm.logged('not carried out') <= 200


def t_gc2d_stretch_overflow(vm):
    for fx in 0xffffffff, 0x80000000, 0x7fffffff, 0x20000:
        g = GC(vm, GC2D)
        g.state(0x1200, RAM, 0x3ffff, 0, 6 << 24, 0x7fff7fff)
        g.state(0x1220, fx, fx)
        g.state(0x1228, RAM + 0x1000000, 0x3ffff, 0, 6 | 4 << 12)
        g.state(0x125c, 0xcccc | 3 << 20)
        g.state(0x1260, 0, 0x7fff7fff)
        g.v += [4 << 27 | 1 << 8, 0, 0x00000000, 0x7fff7fff]
        g.go()
        vm.run()
        g.reset()
    assert vm.logged('gc2d: source from') >= 3


def t_gc2d_fill_huge(vm):
    g = GC(vm, GC2D)
    g.state(0x1228, RAM, 0, 0, 6)
    g.state(0x1260, 0, 0x7fff7fff)
    g.v += [4 << 27, 0] + [0, 0x7fff7fff] * 256
    g.go()
    vm.run()
    assert g.busy()
    g.reset()


def t_gc2d_filter_huge(vm):
    before = vm.rss()
    g = GC(vm, GC2D)
    g.state(0x1200, RAM, 0, 0, 6 << 24)
    g.state(0x1220, 0xffffffff, 0xffffffff)
    g.state(0x1228, RAM + 0x1000000, 0, 0, 6)
    g.state(0x1298, 0, 0x20002000, 0x80000000, 0x7fffffff, 0, 0x7fff7fff)
    g.state(0x1294, 2)
    g.go()
    vm.run(turns=200)
    assert g.busy()
    g.reset()
    assert vm.rss() - before < 400, f'{vm.rss() - before} MiB'


def t_gc_write_to_rom(vm):
    """A fill of the boot ROM, and a reset while it goes on."""
    g = GC(vm, GC2D)
    before = vm.get(0, 4096)
    for _ in range(300):
        g.state(0x1228, 0, 0, 0, 6)
        g.state(0x1260, 0, 0x7fff7fff)
        g.v += [4 << 27, 0] + [0, 0x7fff7fff] * 256
        g.go()
        vm.cmd('clock_step 1000')
        g.reset()
    assert vm.get(0, 4096) == before


def t_gc_stop_and_start(vm):
    """A second start, a stop and a machine reset, all during a draw."""
    g = GC(vm, GC3D)
    for how in 'start', 'stop', 'system_reset':
        draw_setup(g)
        g.v += [6 << 27, 4, 0, 0x10000, 0, 0]
        g.go()
        vm.run()
        assert g.busy()
        if how == 'start':
            vm.words(g.at, 2 << 27 | 0x103, 0)
            vm.w(GC3D + 0x14, 0xffffffff)
            vm.w(GC3D + 0x658, 0x10000)
            vm.run()
            assert vm.r(GC3D + 0x10) == 8
        elif how == 'stop':
            vm.w(GC3D + 0x658, 0)
        else:
            vm.qmp('system_reset')
        assert not g.busy(), how


# ---- the other bus masters

def t_apbh_ring(vm):
    """A DMA chain that points to itself and never counts down."""
    a = RAM + 0x1000
    vm.words(a, a, 4, 0)
    vm.w(APBH + 8, 0xc0000000)
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    vm.run()
    assert vm.r(APBH + 0x140) >> 16 == 1
    vm.w(APBH + 0x34, 1 << 16)          # reset of the channel
    vm.run()
    assert vm.r(APBH + 0x140) == 0
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    vm.w(APBH + 4, 0x80000000)          # reset of the controller
    vm.run()
    assert vm.r(APBH + 0x140) == 0


def t_gpmi_lengths(vm):
    """Transfers longer than announced, and a rest that a reset ends."""
    a = RAM + 0x1000
    vm.w(APBH + 8, 0xc0000000)
    for ctrl0 in 0x0000ffff, 0x0100ffff, 0x00000001, 0x0300ffff:
        for direction in 1, 2:
            vm.words(a, a + 0x40, 4 | 1 << 12 | direction, RAM, ctrl0)
            vm.words(a + 0x40, a + 0x80, 4 | direction, RAM)
            vm.words(a + 0x80, 0, 0x40 | 0xfff0 << 16 | direction, RAM)
            vm.w(APBH + 0x110, a)
            vm.w(APBH + 0x140, 1)
            assert vm.r(APBH + 0x140) == 0
    vm.w(GPMI + 4, 0x80000000)
    for bits in 0xffffffff, 0x00000000, 0xff07ffff:     # page layouts
        vm.w(0x00114000 + 0x80, bits)
        vm.w(0x00114000 + 0x90, bits)
        vm.words(a, 0, 0x40 | 3 << 12, RAM, 0x0100ffff, 0, 0x1000 | 0x1ff)
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 1)


def t_caam_ring(vm):
    j, a, out = CAAM + 0x1000, RAM + 0x1000, RAM + 0x100000
    store = [0x82500000, 0xf800ffff, RAM + 0x200000] + [0x6834ffff,
             0xf800ffff, RAM + 0x200000] * 20
    vm.words(a, 0xb0800000 | len(store) + 1, *store)
    vm.put(RAM + 0x10000, struct.pack('<I', a) * 1024)
    vm.w(j + 0x04, RAM + 0x10000)
    vm.w(j + 0x0c, 0xffffffff)
    vm.w(j + 0x24, out)
    vm.w(j + 0x2c, 0xffffffff)
    assert vm.r(j + 0x0c) == 1023
    vm.w(j + 0x1c, 0xffffffff)
    left = vm.r(j + 0x14)
    assert 0 < left < 100, f'{left} slots free at once'
    vm.run()
    assert vm.r(j + 0x14) > left
    vm.w(CAAM + 4, 0x80000000)          # software reset
    assert vm.r(CAAM + 4) == 0 and vm.r(j + 0x3c) == 0
    vm.run()
    assert vm.r(j + 0x3c) == 0


def t_caam_short_descriptor(vm):
    """The last word is a command that wants one more."""
    j, a = CAAM + 0x1000, RAM + 0x1000
    vm.words(a, 0xb0800040, *[0xa0000001] * 62, 0xf8000010)
    vm.words(RAM + 0x10000, a)
    for r, v in (4, RAM + 0x10000), (12, 1), (0x24, RAM + 0x20000), (0x2c, 1):
        vm.w(j + r, v)
    vm.w(j + 0x1c, 1)
    status = struct.unpack('<2I', vm.get(RAM + 0x20000, 8))
    assert status == (a, 0x40003f04), status


def vpu_stream(vm, size, dims=(64, 64), run=True):
    ring = RAM + 0x1000000
    head = b'DKIF' + struct.pack('<HH4sHHIIII', 0, 32, b'VP80', 64, 64, 30, 1,
                                 1, 0)
    key = bytes([0x10, 0, 0, 0x9d, 1, 0x2a]) + struct.pack('<HH', *dims)
    vm.put(ring, head + struct.pack('<IQ', size, 0) + key + bytes(100))
    vm.w(VPU, 1)
    vm.w(VPU + 0x120, ring)
    vm.w(VPU + 0x124, ring - 0x800)
    vm.w(VPU + 0x16c, 7)
    vm.w(VPU + 0x178, 2)
    vm.w(VPU + 0x180, ring)
    vm.w(VPU + 0x184, 0x3fffff)
    vm.w(VPU + 0x164, 1)
    vm.run()
    assert vm.r(VPU + 0x1c0) == 1
    vm.w(VPU + 0x180, 4)
    vm.w(VPU + 0x184, 64)
    vm.w(VPU + 0x108, RAM)
    vm.w(VPU + 0x164, 4)
    vm.run()
    vm.w(VPU + 0x164, 3)
    vm.run()


def t_vpu_lengths(vm):
    before = vm.rss()
    vpu_stream(vm, 0xfffff000)
    assert vm.logged('vpu: picture of') == 1
    vpu_stream(vm, 110, (16383, 16383))
    assert vm.logged('vpu: picture of 16383x16383') == 1
    assert vm.rss() - before < 100


def t_vpu_reset(vm):
    vm.w(VPU + 0x170, 0xffffffff)
    vpu_stream(vm, 110)
    assert vm.r(VPU + 0x10) == 1
    vm.w(VPU + 0x24, 0xff)
    assert vm.r(VPU + 0x10) == 0 and vm.r(VPU + 0x160) == 0


def t_sdma(vm):
    a = RAM + 0x1000
    vm.words(RAM, a, a)
    vm.words(a, *[0x01010001 | 0xffff, 0x020ec000, 0x800] * 300)
    vm.w(SDMA, RAM)
    vm.w(SDMA + 12, 1)
    assert vm.r(SDMA + 4) & 1
    vm.w(SDMA + 0x24, 1)
    assert vm.r(SDMA + 4) == 0 and vm.r(SDMA) == 0


def ipu_on(vm):
    """The display processor scans out channel 23, with 27 above it."""
    vm.w(0x020e0000 + 8, 1)
    vm.w(IPU, 0x260)
    vm.w(IPU + 0x58000 + 0x5c, 4 << 5)
    vm.w(IPU + 0x8004, 1 << 23 | 1 << 27)
    vm.w(IPU + 0x140000, 1)


def t_ipu_buffers(vm):
    """One, two and three buffers, in every order of getting ready."""
    ipu_on(vm)
    for mode in 0, 1, 2, 3, 0:
        vm.w(IPU + 0x150, 0xffffffff * (mode & 1))
        vm.w(IPU + 0x178, 0xffffffff * (mode >> 1))
        for ready in range(8):
            for n, r in enumerate((0x268, 0x270, 0x288)):
                if ready >> n & 1:
                    vm.w(IPU + r, 1 << 23 | 1 << 27)
            vm.run(20, 3)
            assert vm.r(IPU + 0x258 + 4) >> 14 & 3 < 3
    assert vm.r(IPU + 0x200) & 1 << 23


def t_ipu_formats(vm):
    """Every pixel format and size, also those that are reserved."""
    cp = IPU + 0x100000
    ipu_on(vm)
    rnd = random.Random(1)
    for bpp in range(8):
        for fmt in range(16):
            for ch in 23, 27:
                for i in range(16):
                    vm.w(cp + ch * 64 + i * 4, rnd.getrandbits(32))
                v = vm.r(cp + ch * 64 + 12)
                vm.w(cp + ch * 64 + 12, v & ~0x3800 | bpp << 11)
                v = vm.r(cp + ch * 64 + 32 + 8)
                vm.w(cp + ch * 64 + 32 + 8, v & ~(15 << 21) | fmt << 21)
            vm.qmp('screendump', filename=vm.dir + '/pic')
    assert 0 < vm.logged('ipu: pixel format') <= 256


# ---- sound

# mcu_2_ssish is known by its checksum; this has the same and does nothing
SCRIPT = bytes(174) + bytes.fromhex('837780ad')


def codec(vm, *pairs):
    """Registers of the codec, over I2C1."""
    for reg, value in pairs:
        vm.cmd(f'writew {I2C1 + 8:#x} 0x80')
        vm.cmd(f'writew {I2C1 + 8:#x} 0xb0')
        for b in 0x18 << 1, reg, value:
            vm.cmd(f'writew {I2C1 + 16:#x} {b:#x}')
        vm.cmd(f'writew {I2C1 + 8:#x} 0x80')


def sound_on(vm, per=SSI1, burst=12, ccb=RAM, script=SCRIPT):
    """48 kHz from a master clock of 12 MHz, SSI1 at port 4, channel 1."""
    assert zlib.crc32(SCRIPT) == 0x12d9162a
    vm.w(CCM + 0x60, 1 << 24 | 1 << 21 | 14 << 16)
    vm.w(AUDMUX, 0x9cc00800)
    vm.w(SSI1 + 0x2c, 0x00460046)
    vm.w(SSI1 + 0x1c, 0x38d)
    vm.w(SSI1 + 0x24, 0xe000)
    c = RAM + 0x1000
    vm.put(c + 0x100, script)
    context = [6242, 0, 0x40, 0, 0, 0, 0, 0, per, burst] + [0] * 22
    vm.words(c + 0x200, *context)
    vm.words(c, 89 | 0x04010000, c + 0x100, 6242,
             32 | 0x01030000, c + 0x200, 0x820)
    vm.words(RAM, c, c)
    vm.w(SDMA, RAM)
    vm.w(SDMA + 0x14, 3)
    vm.w(SDMA + 0xc, 1)
    vm.w(SDMA + 4, 1)
    vm.w(SDMA + 0x104, 3)
    vm.w(SDMA + 0x200 + 4 * 38, 2)
    codec(vm, (2, 0), (3, 0x81), (4, 8 << 2), (5, 30), (6, 0), (11, 1),
          (102, 2), (7, 0x0a), (8, 0xc0), (43, 0), (44, 0), (37, 0xc0))
    vm.w(SDMA, ccb)


def sound_go(vm):
    vm.w(SDMA + 0xc, 2)
    vm.w(SSI1 + 0x10, 0x15b)
    vm.w(SSI1 + 0x18, 1 << 20)


def buffers(vm, *bds):
    at = RAM + 0x2000
    vm.words(at, *(x for b in bds for x in (*b, 0)))
    vm.words(RAM + 16, at, at)


def t_sound_works(vm):
    """What is in the buffers is what the codec plays, sample by sample."""
    rnd = random.Random(4)
    data = [rnd.randbytes(n) for n in (0x1800, 0x1800, 0x604)]
    sound_on(vm)
    for i, d in enumerate(data):
        vm.put(RAM + 0x10000 * (i + 1), d)
    buffers(vm, *((len(d) | (0x0f if i == 2 else 0x0d) << 16 | 2 << 24,
                   RAM + 0x10000 * (i + 1)) for i, d in enumerate(data)))
    sound_go(vm)
    vm.run(1, 90)
    assert vm.r(SDMA + 4) & 2, 'no interrupt'
    assert not vm.r(SDMA + 8) & 2, 'the channel ran past the last buffer'
    codec(vm, (37, 0))                  # DAC off: the clock stops
    with open(vm.wav, 'rb') as f:
        got = f.read()[44:]
    assert got[:len(b''.join(data))] == b''.join(data), 'not the same sound'
    assert not any(got[len(b''.join(data)):])


t_sound_works.wav = True


def t_sound_descriptors(vm):
    """Empty buffers, a ring of them, no memory, a burst of 0 or 4 GiB."""
    empty = (0x0f << 16 | 2 << 24, RAM + 0x10000)
    full = (0xfffc | 0x0f << 16 | 2 << 24, RAM + 0x10000)
    for burst in 0, 1, 3, 12, 0xffffffff:
        for bds in ((empty,), ((0x0d << 16, 0),) * 100, (full,),
                    ((0xffff | 0x0f << 16 | 2 << 24, RAM_END - 2),),
                    ((0x1801 | 0x0f << 16 | 1 << 24, 0),),
                    ((0x1801 | 0x0f << 16, 0xfffffff0),)):
            sound_on(vm, burst=burst)
            buffers(vm, *bds)
            sound_go(vm)
            vm.run(1, 5)
            vm.w(SDMA + 8, 2)
            assert not vm.r(SDMA + 8) & 2
    for ccb in 0, SDMA, 0xfffffff0, RAM_END - 16:
        sound_on(vm, ccb=ccb)
        sound_go(vm)
        vm.run(1, 5)


def t_sound_peripheral(vm):
    """The channel writes to a register of the SDMA, of the codec's bus, to
    RAM: only the shared peripherals can be reached."""
    before = vm.get(RAM + 0x20000, 64)
    vm.put(RAM + 0x10000, bytes([255]) * 4096)
    for per in SDMA + 12, I2C1 + 8, RAM + 0x20000, 0x0203fffe, 0xfffffffc:
        sound_on(vm, per=per)
        buffers(vm, (0x1000 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
        sound_go(vm)
        vm.run(1, 5)
        assert vm.logged('is no shared peripheral')
        vm.w(SDMA + 0x24, 1)
    assert vm.get(RAM + 0x20000, 64) == before


def t_sound_unknown_script(vm):
    sound_on(vm, script=bytes(178))
    buffers(vm, (0x1800 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
    sound_go(vm)
    vm.run()
    assert vm.logged('that is not modelled')
    assert vm.r(RAM + 0x2000) >> 16 & 1, 'a buffer was taken'


def t_codec_clocks(vm):
    """Every divider at its end, changed while the clock runs."""
    rnd = random.Random(5)
    sound_on(vm)
    buffers(vm, (0xfffc | 0x0f << 16 | 2 << 24, RAM + 0x10000))
    sound_go(vm)
    for i in range(300):
        codec(vm, (rnd.choice((2, 3, 4, 5, 6, 7, 11, 101, 102)),
                   rnd.choice((0, 1, 0x80, 0x81, 0xff, rnd.randrange(256)))),
              (8, 0xc0), (37, 0xc0))
        vm.run(1, 1)
    vm.w(CCM + 0x60, 0)
    vm.run(1, 3)


t_codec_clocks.wav = True


# ---- the links to other processors

def spi_bytes(vm, data):
    vm.w(ECSPI2 + 8, 0x700019)          # 8 bit bursts, start at a write
    for b in data:
        vm.w(ECSPI2 + 4, b)
        vm.r(ECSPI2)


def t_vip_frames(vm):
    rnd = random.Random(2)
    spi_bytes(vm, rnd.randbytes(997))
    vm.w(0x020a0000 + 4, 1 << 26)       # chip select: a new frame
    vm.w(0x020a0000, 1 << 26)
    vm.w(0x020a0000, 0)
    for i in range(300):
        f = bytes([rnd.choice((0x41, 0x44, 0x02, 0x92, 0x90, 0x8b)), rnd.choice(
            (0, 1, 2)), 255, 0xa0]) + rnd.randbytes(15)
        spi_bytes(vm, f + bytes([sum(f) & 255]))
    f = bytes([0x44, 1, 1, 1]) + bytes(15)      # "report everything"
    for i in range(50):
        spi_bytes(vm, f + bytes([sum(f) & 255]))
    vm.run(100, 10)
    assert vm.logged('queue full'), 'the frames did not arrive'


def t_display_messages(vm):
    rnd = random.Random(3)
    vm.w(UART1 + 0x80, 1)
    vm.w(UART1 + 0x84, 0x6007)
    for i in range(60):
        address = rnd.choice((0x80, 0x81, 0x90, 0x91, 4))
        for b in bytes([0x79, address, rnd.randrange(256), 255 - i % 3]) + (
                rnd.randbytes(257)):
            vm.w(UART1 + 0x40, b)
    vm.run(10)


def t_bluetooth_packets(vm):
    """Commands of every length, none of the answers collected."""
    rnd = random.Random(6)
    vm.w(UART4 + 0x80, 1)
    vm.w(UART4 + 0x84, 0x6007)

    def send(data):
        for b in data:
            vm.w(UART4 + 0x40, b)
    for op in 0x0c14, 0x1002, 0x0401, 0x0405, 0xfc06, 0x0c13, 0x0c18, 0x2002:
        for n in 0, 1, 5, 255:
            send(struct.pack('<BHB', 1, op, n) + rnd.randbytes(n))
    for i in range(100):
        send(struct.pack('<BHB', 1, rnd.randrange(65536), i % 7) + bytes(i % 7))
    for i in range(20):
        send(struct.pack('<BHB', 1, 0x0c14, 0))
    send(struct.pack('<BHH', 2, 1, 700) + bytes(700))
    send(bytes([3, 1, 0, 255]) + bytes(255) + bytes([0x30, 0x32, 0x99]))
    vm.run(2000, 10)
    assert vm.logged('not collected')
    assert vm.logged('bluetooth: command') <= 64


def sd_command(vm, n, arg, kind=0x1a):
    vm.w(USDHC3 + 0x2c, 7)              # the clock runs
    vm.w(USDHC3 + 8, arg)
    vm.w(USDHC3 + 0xc, n << 24 | kind << 16)
    vm.w(USDHC3 + 0x30, 0xffffffff)


def t_emmc_erase_all(vm):
    for n, arg in (0, 0), (1, 0x40ff8000), (2, 0), (3, 1 << 16), (7, 1 << 16):
        sd_command(vm, n, arg, {0: 0, 1: 2, 2: 9}.get(n, 0x1a))
    vm.put(RAM, bytes(range(256)) * 2)
    sd_command(vm, 35, 0)
    sd_command(vm, 36, (4 << 30) // 512 - 1)
    sd_command(vm, 38, 0)
    sd_command(vm, 13, 1 << 16)
    status = vm.r(USDHC3 + 0x10)
    assert status >> 9 & 15 == 4 and not status >> 16, f'card status {status:#x}'


t_emmc_erase_all.emmc = True


def t_sdhc_adma_ring(vm):
    a = RAM + 0x1000
    vm.words(a, 0x31, a)                # link to itself
    vm.w(USDHC3 + 0x28, 2 << 8 | 0x20)
    vm.w(USDHC3 + 0x58, a)
    vm.w(USDHC3 + 4, 8 << 16 | 512)
    sd_command(vm, 18, 0, 0x3a)
    vm.run()


# ---- at random

def fuzz_round(vm, rnd):
    """States near to valid ones, then a draw, in all three cores."""
    def address():
        return rnd.choice((RAM, RAM, RAM + 0x1000000, RAM_END - 4096,
                           RAM_END - 16, 0, GC3D, 0x80000000,
                           rnd.getrandbits(32))) + rnd.choice((0, 0, 0, 1, 4,
                                                               64, 4094))

    def some():
        return rnd.choice((0, 1, 2, 6, 0xffff, 0x7fff7fff, 0xffffffff,
                           rnd.getrandbits(4), rnd.getrandbits(16),
                           rnd.getrandbits(32), f2u(rnd.uniform(-9e3, 9e3))))

    g = GC(vm, GC3D)
    vm.w(GC3D + 0x400, RAM)
    if rnd.random() < .5:
        draw_setup(g, length=rnd.randrange(1, 9), size=rnd.uniform(1, 300))
    for _ in range(rnd.randrange(12)):
        a = rnd.choice((0x600, 0x644, 0x680, 0x808, 0x810, 0xa00, 0xa34,
                        0xc00, 0x1000, 0x1008, 0x1400, 0x1428, 0x142c, 0x1434,
                        0x1460, 0x1604, 0x1620, 0x163c, 0x1654, 0x1678,
                        0x16a0, 0x16c0, 0x16e0, 0x1700, 0x2000, 0x2040,
                        0x21c0, 0x2400, 0xc000))
        g.state(a, *(address() if rnd.random() < .4 else some()
                     for _ in range(rnd.randrange(1, 9))))
    if rnd.random() < .5:
        g.state(0x1600, 1)
    kind = rnd.choice((5, 6))
    g.v += [kind << 27, rnd.randrange(3, 8), 0, rnd.choice((1, 2, 40, some())),
            some(), 0]
    g.go()
    vm.run()
    g.reset()

    g = GC(vm, GC2D)
    g.state(0x1200, address(), some(), some(), rnd.choice((some(), rnd.randrange(
        20) << 24)), some(), 0, some(), some(), some(), some(), address(),
        some(), 0, rnd.randrange(16) | rnd.randrange(5) << 12)
    g.state(0x125c, some(), 0, 0x7fff7fff)
    for a in 0x1278, 0x1284, 0x128c, 0x12bc, 0x12d0:
        if rnd.random() < .4:
            g.state(a, some(), some())
    g.v += [4 << 27 | 1 << 8, 0, some(), some()]
    if rnd.random() < .5:
        g.state(0x1298, *(some() for _ in range(6)))
        g.state(0x1294, rnd.randrange(3))
    g.go()
    vm.run()
    g.reset()


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    build = os.environ.get('MAZDA_BUILD', '/srv/mazda-build')
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--qemu', default=build + '/base/build/qemu-system-arm')
    p.add_argument('--work', default=build + '/tmp')
    p.add_argument('--fuzz', type=int, default=0, metavar='ROUNDS')
    p.add_argument('--threads', action='store_true', help='GPU cores with '
                   'threads of their own, as in run.sh --realtime')
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('tests', nargs='*')
    opts = p.parse_args()
    tests = {n[2:]: f for n, f in globals().items() if n[:2] == 't_'}
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # stops the VM too
    failed = 0

    if opts.fuzz:
        def fuzz(vm):
            for i in range(opts.fuzz):
                try:
                    fuzz_round(vm, random.Random(opts.seed + i))
                except Exception:
                    print(f'seed {opts.seed + i}:')
                    raise
        tests = {'fuzz': fuzz}
    for name, test in tests.items():
        if opts.tests and name not in opts.tests:
            continue
        extra = []
        if hasattr(test, 'emmc'):
            image = tempfile.NamedTemporaryFile(dir=opts.work)
            image.truncate(4 << 30)
            extra = ['-drive', f'if=sd,format=raw,file={image.name},'
                     'snapshot=on']
        if hasattr(test, 'wav'):
            wav = tempfile.NamedTemporaryFile(dir=opts.work)
            extra += ['-global', f'tlv320aic310x.capture={wav.name}']
        vm = VM(opts, *extra)
        vm.wav = wav.name if hasattr(test, 'wav') else None
        t, why = time.monotonic(), ''
        try:
            test(vm)
            t0 = time.monotonic()
            vm.qmp('query-status')
            assert time.monotonic() - t0 < SLOW, 'the main loop is blocked'
        except (EOFError, ConnectionError):
            why = 'QEMU died'
        except TimeoutError:
            why = 'no answer in 120 s'
        except AssertionError as e:
            why = str(e) or 'line %d' % e.__traceback__.tb_next.tb_lineno
        finally:
            err = vm.end()              # also after an error in the test
        t = time.monotonic() - t
        if not why and ('ERROR: Addr' in err or 'runtime error' in err):
            why = 'sanitizer'
        print(f'{"FAIL" if why else "ok":4} {name} ({t:.1f} s) {why}')
        if why:
            failed += 1
            print('     ' + err.strip().replace('\n', '\n     '))
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
