#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What a guest may do to the models without hanging or harming the emulator.

usage: test_abuse.py [--qemu FILE] [--work DIR] [--fuzz ROUNDS] [--seed N] [TEST...]

Every test starts its own QEMU with -accel qtest: no guest code runs, the test
writes registers and memory as a driver would. No firmware is needed, the boot
image is made here. No network port is opened. After each abuse QEMU has to
answer on its control socket quickly, and must not have died.
"""
import argparse, json, os, random, re, shutil, signal, socket, struct, subprocess, sys
import tempfile, threading, time, zlib

RAM, RAM_END = 0x10000000, 0x50000000
GC3D, GC2D, VG = 0x00130000, 0x00134000, 0x02204000
APBH, GPMI, CAAM, SDMA = 0x00110000, 0x00112000, 0x02100000, 0x020ec000
BCH = 0x00114000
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
                 'ASAN_OPTIONS': 'detect_leaks=0:allocator_may_return_null=1:quarantine_size_mb=32'})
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
        """A qtest command; fails when QEMU works longer than SLOW for it, or
        when it sleeps that long."""
        self.q.settimeout(120)
        t, busy, queue = time.monotonic(), self.cpu(), self.queued()
        self.q.sendall(text.encode() + b'\n')
        b = b''
        while not b.endswith(b'\n') or b.rsplit(b'\n', 2)[-2][:3] == b'IRQ':
            d = self.q.recv(1 << 20)
            if not d:
                raise EOFError
            b += d
        took, busy = time.monotonic() - t, self.cpu() - busy
        # waiting for a CPU of a loaded host is not its fault
        idle = took - busy
        if took > SLOW:
            idle -= self.waited(queue)
        assert busy < SLOW, f'"{text[:40]}" kept QEMU busy for {busy:.1f} s'
        assert idle < SLOW, f'"{text[:40]}": QEMU slept for {idle:.1f} s'
        r = [x for x in b.decode().split('\n') if x and x[:3] != 'IRQ'][-1]
        assert r.startswith('OK'), r
        return r[3:]

    def w(self, a, v):
        self.cmd(f'writel {a:#x} {v & 0xffffffff:#x}')

    def r(self, a):
        return int(self.cmd(f'readl {a:#x}'), 16)

    def put(self, a, data):
        # in pieces: qtest searches all that it has for every KiB that comes
        for i in range(0, len(data), 0x4000):
            part = data[i:i + 0x4000]
            self.cmd(f'write {a + i:#x} {len(part):#x} 0x{part.hex()}')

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

    def cpu(self):
        """Seconds that QEMU has worked, all threads."""
        with open(f'/proc/{self.p.pid}/stat') as f:
            v = f.read().rsplit(')', 1)[1].split()
        return (int(v[11]) + int(v[12])) / os.sysconf('SC_CLK_TCK')

    def queued(self):
        """Seconds that each thread was ready to run and had no CPU."""
        r = {}
        for tid in os.listdir(f'/proc/{self.p.pid}/task'):
            try:
                with open(f'/proc/{self.p.pid}/task/{tid}/schedstat') as f:
                    r[tid] = int(f.read().split()[1]) / 1e9
            except OSError:             # the thread has ended
                pass
        return r

    def waited(self, before):
        """The same, all threads together, since queued() said that."""
        return sum(v - before.get(k, 0) for k, v in self.queued().items())

    def rss(self):
        with open(f'/proc/{self.p.pid}/status') as f:
            return int(next(x for x in f if x[:6] == 'VmHWM:').split()[1]) >> 10

    def logged(self, text):
        with open(self.log, errors='replace') as f:
            return f.read().count(text)

    def written(self):
        """How many bytes this QEMU has written to files so far."""
        with open(f'/proc/{self.p.pid}/io') as f:
            return int(next(x for x in f if x[:6] == 'wchar:').split()[1])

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


# ---- the tests themselves

def t_waits_are_seen(vm):
    """A QEMU that does nothing for longer than SLOW is found out, and so is
    one that works that long."""
    for what in 'sleep', 'work':
        if what == 'sleep':
            vm.p.send_signal(signal.SIGSTOP)
            threading.Timer(SLOW + .5, vm.p.send_signal,
                            [signal.SIGCONT]).start()
        else:
            real, spent = vm.cpu, iter((0, SLOW + .5))
            vm.cpu = lambda: next(spent)
        try:
            vm.r(RAM)
        except AssertionError:
            pass
        else:
            raise AssertionError(what + ' was not noticed')
    vm.cpu = real


# ---- no way out for the guest

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run_sh(vm, *words, program='import json, sys; print(json.dumps(sys.argv[1:]))',
           env=(), code=0, **how):
    """What a program says that run.sh starts in place of QEMU."""
    fake = vm.dir + '/fake'
    with open(fake, 'w') as f:
        f.write('#!/usr/bin/python3 -I\n' + program)
    os.chmod(fake, 0o755)
    r = subprocess.run(['sh', HERE + '/run.sh', *words], capture_output=True,
                       text=True, stdin=subprocess.DEVNULL, timeout=60,
                       env={**os.environ, 'TMPDIR': vm.dir, 'QEMU': fake,
                            'SDL_VIDEODRIVER': 'dummy', 'DISPLAY': '', **dict(env)},
                       **how)
    assert r.returncode == code, r.stderr[-800:]
    left = [x for x in os.listdir(vm.dir) if x.startswith('mazda-cmu.')]
    assert not left, left
    return json.loads(r.stdout) if not code else r.stderr


def make_store(path):
    os.mkdir(path)
    for name in 'nor', 'nand', 'emmc':
        open(f'{path}/{name}.img', 'w').close()
    return path


def t_no_network(vm):
    """Nothing starts QEMU with its default network, and it has none."""
    r = subprocess.run([vm.qemu, '-M', 'mazda-cmu', '-netdev', 'help'],
                       capture_output=True, text=True)
    assert 'user' not in (r.stdout + r.stderr).split(), 'QEMU with slirp'
    store = make_store(vm.dir + '/a store')
    lines = [run_sh(vm, *way, store) for way in (
        [], ['--realtime'], ['--headless', '--persist'], ['--no-sandbox'])]
    code = ('import importlib.util as u, sys; '
            's = u.spec_from_file_location("m", sys.argv[1]); '
            'm = u.module_from_spec(s); s.loader.exec_module(m); '
            'm.Console.sandbox = sys.argv[4] == "1"; '
            'm.Console(sys.argv[2], sys.argv[3]).vm.wait()')
    for cage in '01':
        r = subprocess.run([sys.executable, '-I', '-c', code,
                            HERE + '/make_storage.py', vm.dir + '/fake', store,
                            cage], check=True, stdout=subprocess.PIPE)
        lines.append(json.loads(r.stdout))
        assert (store in str(lines[-1])) == (cage == '0'), lines[-1]
    for words in lines:
        assert words[words.index('-nic') + 1] == 'none', words


def t_run_sh_words(vm):
    """Odd file names reach QEMU in one piece, in the sandbox and without."""
    d = vm.dir + '/my files, new * $x'
    os.mkdir(d)
    store = make_store(d + '/a:b, c')
    for name, to in ('unit', '-unit, us.ini'), ('air', '-r = 1.ini'):
        shutil.copy(f'{HERE}/{name}-us.ini', f'{d}/{to}')
    open(d + '/-stick, 1.img', 'w').close()
    sound = 'wav,path=/a b,out.frequency=48000'
    show = 'import json, sys; print(json.dumps([sys.argv[1:], ' \
           '[open(w.split("=", 1)[1]).read(99) for w in sys.argv ' \
           'if w[:8] == "cmu-vip."]]))'
    odd = ('--unit', '-unit, us.ini', '--air', '-r = 1.ini', '--sound', sound,
           '--usb', '-stick, 1.img', '--wav', '-out.wav', '--log', '-x.log')
    for way in [], ['--no-sandbox']:
        for where in 'a:b, c', './a:b, c', store:
            words, texts = run_sh(vm, *way, *odd, where, '-S', program=show, cwd=d)
            assert [t[-30:] in open(f'{HERE}/{n}-us.ini').read()
                    for t, n in zip(sorted(texts), ('air', 'unit'))]
            assert len(texts) == 2 and all('SPDX' in t for t in texts), texts
            for want in sound + ',id=cmu', 'tlv320aic310x.audiodev=cmu', '-S':
                assert words.count(want) == 1, (want, words)
            files = [w.split('file=')[1].split(',snap')[0] for w in words
                     if 'file=' in w]
            assert files == ([d.replace(',', ',,') + '/' + n for n in (
                'a:b,, c/nor.img', 'a:b,, c/nand.img', 'a:b,, c/emmc.img',
                '-stick,, 1.img')] if way else [f'/cmu/{n}.img' for n in (
                    'nor', 'nand', 'emmc', 'stick')]), files
            assert os.path.exists(d + '/-out.wav') and os.path.exists(d + '/-x.log')
    os.rename(store, d + '/-store')
    run_sh(vm, '--', '-store', cwd=d)
    assert 'unknown option' in run_sh(vm, '-store', cwd=d, code=2)
    # and QEMU takes such names
    unit, air = d + '/-unit, us.ini', d + '/-r = 1.ini'
    r = subprocess.run(
        [vm.qemu, '-M', 'mazda-cmu', '-accel', 'qtest', '-display', 'none',
         '-nic', 'none', '-serial', 'null', '-monitor', 'stdio', '-drive',
         f'if=mtd,index=0,format=raw,file={vm.dir}/nor.img,snapshot=on',
         '-global', f'cmu-vip.unit={unit}', '-global', f'cmu-vip.air={air}'],
        input='info qtree\nquit\n', capture_output=True, text=True, timeout=60,
        env={**os.environ, 'TMPDIR': vm.dir,
             'ASAN_OPTIONS': 'detect_leaks=0:allocator_may_return_null=1:quarantine_size_mb=32'})
    assert r.returncode == 0, r.stderr[-500:]
    assert f'unit = "{unit}"' in r.stdout and f'air = "{air}"' in r.stdout


LOOK = """
import errno, json, os, socket, subprocess, sys
r = {'env': sorted(os.environ), 'words': sys.argv[1:], 'proc': []}
def can(path, how):
    try:
        os.close(os.open(path, how | os.O_NONBLOCK))    # never written to
        return True
    except OSError as e:
        return errno.errorcode[e.errno]
r['core_pattern'] = can('/proc/sys/kernel/core_pattern', os.O_WRONLY)
r['fds'] = {n: os.readlink('/proc/self/fd/' + n) for n in os.listdir('/proc/self/fd')
            if os.path.islink('/proc/self/fd/' + n)}
for d, _, files in os.walk('/proc'):
    if '/fd' not in d:
        r['proc'] += [d + '/' + f for f in files if can(d + '/' + f, os.O_WRONLY) is True]
r['net'] = [n for i, n in socket.if_nameindex()]
s = socket.socket()
try:
    s.connect(('127.0.0.1', int(os.path.basename(sys.argv[-1]))))
    r['connect'] = True
except OSError as e:
    r['connect'] = errno.errorcode[e.errno]
r['home'] = [p for p in sys.argv[-2].split(':') if os.path.exists(p)]
r['roots'] = sorted(os.listdir('/'))
r['files'] = {f: can('/cmu/' + f, os.O_RDWR) for f in os.listdir('/cmu')}
r['tmp'] = can(os.environ['TMPDIR'] + '/x', os.O_RDWR | os.O_CREAT)
r['caps'] = [x.split()[1] for x in open('/proc/self/status') if x[:3] == 'Cap']
r['user'] = subprocess.run(['unshare', '-U', 'true'], capture_output=True).returncode
r['sockets'] = sorted(d + '/' + f for d, _, files in (*os.walk('/run'), *os.walk('/tmp'))
                      for f in files)
r['snd'] = os.path.exists('/dev/snd')
print(json.dumps(r))
"""


def t_run_sh_cage(vm):
    """What a program finds that took QEMU over."""
    store, home = make_store(vm.dir + '/store'), vm.dir + '/home'
    for d in home, home + '/run', home + '/run/pulse', home + '/share':
        os.mkdir(d)
    with open(home + '/secret', 'w') as f:
        f.write('x')
    port = socket.socket()              # somebody listens on this host
    port.bind(('127.0.0.1', 0))
    port.listen()
    pulse = socket.socket(socket.AF_UNIX)
    pulse.bind(home + '/run/pulse/native')
    env = {'HOME': home, 'SECRET_TOKEN': 'x', 'XDG_RUNTIME_DIR': home + '/run',
           'LANG': 'C.UTF-8', 'TERM': 'xterm', 'LD_LIBRARY_PATH': home}
    for v in 'PULSE_SERVER', 'WAYLAND_DISPLAY', 'SDL_AUDIODRIVER', 'TZ', 'LC_ALL':
        env[v] = ''
    x11 = '/tmp/.X11-unix'
    spy = os.open(home + '/secret', os.O_RDONLY)
    tail = f'{home}/secret:{home}:{store}:/etc/passwd:/root:/srv:/home', \
        str(port.getsockname()[1])

    def look(*way, **more):
        return run_sh(vm, *way, store, *tail, program=LOOK, env={**env, **more},
                      pass_fds=[spy])
    names = {'HOME', 'PATH', 'TMPDIR', 'XDG_RUNTIME_DIR', 'LANG', 'TERM', 'TZ',
             'LC_ALL', 'PWD', 'LC_CTYPE'}
    r = look('--headless')
    assert r['core_pattern'] == 'EROFS' and r['proc'] == [], r
    assert r['net'] == ['lo'] and r['connect'] != True, r
    assert r['home'] == [] and set(r['env']) <= names, r
    assert set(r['fds']) <= {'0', '1', '2', '3'}, r['fds']  # 3: the listing
    assert r['roots'] == ['bin', 'cmu', 'dev', 'etc', 'lib', 'lib64', 'proc',
                          'tmp', 'usr', 'work'], r['roots']
    assert set(r['caps']) == {'0' * 16} and r['user'] != 0 and r['tmp'], r
    assert r['files'] == {'qemu-system-arm': 'EROFS', 'nor.img': 'EROFS',
                          'nand.img': 'EROFS', 'emmc.img': 'EROFS'}, r['files']
    assert r['sockets'] == [] and not r['snd'], r
    r = look('--headless', '--persist', '--log', home + '/log')
    assert r['files'] == {'qemu-system-arm': 'EROFS', 'nor.img': True,
                          'nand.img': True, 'emmc.img': True}, r['files']
    assert set(r['fds']) - {'3'} == {'0', '1', '2', '9'}, r['fds']
    r = look('--headless', '--allow', home + '/share')
    assert set(r['home']) <= {home, '/root', '/srv', '/home'}   # empty ones
    r = look('--headless', '--sound', 'pa')
    assert r['sockets'] == ['/run/user/pulse/native'] and not r['snd'], r
    assert set(r['env']) <= names | {'PULSE_SERVER', 'PULSE_COOKIE'}, r['env']
    # a window: the socket of the named display, and only that
    free = next(n for n in range(200, 900) if not os.path.exists(f'{x11}/X{n}'))
    made = not os.path.isdir(x11)
    if made:
        os.mkdir(x11, 0o1777)
    window = socket.socket(socket.AF_UNIX)
    window.bind(f'{x11}/X{free}')
    try:
        r = look(DISPLAY=f':{free}.0')
        assert r['sockets'] == [f'{x11}/X{free}'], r['sockets']
        assert set(r['env']) - names == {'DISPLAY', 'XAUTHORITY',
                                         'SDL_VIDEODRIVER'}, r['env']
    finally:
        os.unlink(f'{x11}/X{free}')
        if made:
            os.rmdir(x11)
    assert 'on a network' in run_sh(vm, store, env={'DISPLAY': 'far:0'}, code=1)
    assert 'no bubblewrap' in run_sh(vm, store, env={'BWRAP': '/none'}, code=1)
    r = run_sh(vm, '--no-sandbox', '--headless', store, env=env)
    assert f'file={store}/nor.img' in ' '.join(r), r
    os.close(spy)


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
    g.state(0x0a28, 0x11)               # as OpenGL has it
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
    for _ in range(40):                 # a thread may wait long for a CPU
        vm.run()
        if not vm.threads or vm.logged('primitive type 4, 16777215 of them'):
            break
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
    g.state(0x125c, 0x20cccc)
    g.state(0x1298, 0, 0x20002000, 0x80000000, 0x7fffffff, 0, 0x7fff7fff)
    g.state(0x1294, 2)
    g.go()
    vm.run(turns=200)
    assert g.busy()
    g.reset()
    assert vm.rss() - before < 400, f'{vm.rss() - before} MiB'


def gc2d_blit(vm, extra=(), src=6, dst=6, filter=False, pixel=None):
    """8 x 8 pixels from RAM + 0x100000 to RAM + 0x280000, which is 0x11..."""
    size = {4: 2, 6: 4, 9: 1}
    at, out = RAM + 0x100000, RAM + 0x280000
    if pixel is not None:
        vm.put(at, pixel.to_bytes(size[src], 'little') * 64)
    vm.put(out, bytes([0x11]) * 256)
    g = GC(vm, GC2D)
    g.state(0x1200, at, 8 * size[src], 0, src << 24, 0, 8 | 8 << 16)
    g.state(0x1220, 0x10000, 0x10000)
    g.state(0x1228, out, 8 * size[dst], 0, dst | (5 if filter else 2) << 12)
    g.state(0x1260, 0, 0x7fff7fff)
    g.state(0x125c, 0x20cccc)
    for a in 0x127c, 0x12d4, 0x12bc, 0x12e4, 0x126c, 0x1300, 0x1218, 0x12dc:
        g.state(a, 0)
    taps = [0, 0, 0, 0, 0x4000, 0, 0, 0, 0] * 17 + [0]      # as it is
    g.state(0x1800, *(taps[i] | taps[i + 1] << 16 for i in range(0, 154, 2)))
    for e in extra:
        g.state(*e)
    if filter:
        g.state(0x1298, 0, 8 | 8 << 16, 0, 0, 0, 8 | 8 << 16)
        g.state(0x1294, 0)
    else:
        g.v += [4 << 27 | 1 << 8, 0, 0, 8 | 8 << 16]
    g.go()
    vm.run()
    raw = vm.get(out, 64 * size[dst])
    return [int.from_bytes(raw[i:i + size[dst]], 'little')
            for i in range(0, len(raw), size[dst])]


def t_gc2d_filter_mixes(vm):
    """A filter blit blends; what it leaves out it says, and draws nothing
    that would be wrong."""
    def said(text):
        return vm.logged('gc320: not carried out: ' + text)
    old = 0x11111111
    assert gc2d_blit(vm, filter=True, pixel=0x80402010) == [0x80402010] * 64
    # the source over the destination: As = 0 leaves it, 0xff replaces it
    over = (0x127c, 1), (0x1280, 1 << 24 | 3 << 28)
    for kind in False, True:
        assert gc2d_blit(vm, over, filter=kind, pixel=0) == [old] * 64
        assert gc2d_blit(vm, over, filter=kind, pixel=0xff332211) == [
            0xff332211] * 64
        half = gc2d_blit(vm, over, filter=kind, pixel=0x80402010)[0]
        for i, want in enumerate((0x10, 0x20, 0x40, 0x80)):
            want += 0x11 * 0x7f / 255
            assert abs((half >> i * 8 & 255) - want) <= 1, hex(half)
    assert vm.logged('not carried out') == 0
    gc2d_blit(vm, [(0x1260, 0, 2 | 2 << 16)], filter=True, pixel=0)
    assert said('clipping of a filter blit') == 1
    key = (0x1218, 0x40), (0x12dc, 0x40), (0x12d4, 2)
    assert gc2d_blit(vm, key, filter=True, pixel=0) == [old] * 64
    assert said('filter blit with transparency') == 1
    for n, rop in enumerate((0x205555, 0x100003, 0x0f)):
        got = gc2d_blit(vm, [(0x125c, rop)], filter=True, pixel=0)
        assert got == [old] * 64
        assert said('filter blit with raster operation') == n + 1


def t_gc2d_color_keys(vm):
    """A key is in the format of its surface, not in ARGB 8888."""
    # where the key matches, the second code: the destination stays
    def key(low, high):
        return ((0x125c, 0x30aacc), (0x1218, low), (0x12dc, high), (0x12d4, 2))

    def drawn(got):
        return sum(p not in (0x11111111, 0x1111) for p in got)
    for fmt, pixel, low, high, want in (
            (4, 0xf81f, 0xf81f, 0xf81f, 0),
            (4, 0xf81f, 0xffff00ff, 0xffff00ff, 64),
            (4, 0xf81f, 0xf81e, 0xf81e, 64), (4, 0x0821, 0x0000, 0x1042, 0),
            (4, 0x0863, 0x0000, 0x1042, 64),
            (6, 0xffff00ff, 0xffff00ff, 0xffff00ff, 0),
            (6, 0xffff00ff, 0x0000f81f, 0x0000f81f, 64)):
        got = drawn(gc2d_blit(vm, key(low, high), src=fmt, pixel=pixel))
        assert got == want, (fmt, hex(pixel), hex(low), got)
    # the destination key: drawn is only where it matches
    for low, want in (0x1111, 64), (0xff101010, 0):
        got = gc2d_blit(vm, [(0x125c, 0x30aacc), (0x12c4, low), (0x12e0, low),
                             (0x12d4, 2 << 8)], dst=4, pixel=0xff00ff00)
        assert drawn(got) == want, (hex(low), got[0])
    # a key for an index: not known what it is compared with
    assert drawn(gc2d_blit(vm, key(5, 5), src=9, pixel=5)) == 0
    assert vm.logged('colour key for source format 9') == 1


def t_gc_one_page_table(vm):
    """All units use the base and the table of the front end; other values
    for the others are not ignored in silence."""
    for r in 0x418, 0x41c, 0x420, 0x424, 0x428:
        vm.w(GC2D + r, RAM)
    for r in range(0x400, 0x414, 4):
        vm.w(GC2D + r, RAM + 0x100000)
    g = GC(vm, GC2D)

    def start():
        vm.words(g.at, 2 << 27, 0)
        vm.w(GC2D + 0x654, g.at - RAM)
        vm.w(GC2D + 0x658, 0x10000)
        vm.run()
        return vm.logged("table that is not the front end's")
    assert start() == 0
    vm.w(GC2D + 0x408, RAM + 0x200000)
    assert start() == 1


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


MOV_U = 9 | 1 << 12 | 15 << 23, 0, 0, 1 << 3 | 0xe4 << 14 | 2 << 28


def t_gc_draw_or_say(vm):
    """What the 3D engine cannot do is logged, and the picture stays."""
    out = RAM + 0x1000000

    def go(change=lambda g: None, z=0.0, shader=MOV_U):
        g = GC(vm, GC3D)
        draw_setup(g, shader, 1, 16.0)
        g.floats(0x7000, 1, 0, 1, 1)
        g.state(0x14a4, 0x000e400c)
        g.state(0x14a8, 0xffffffff, 0xffffffff)
        g.state(0x1008, 1)
        g.state(0x0a40, 0)
        g.state(0x1400, 0)
        vm.put(RAM, struct.pack('<12f', 0, 0, z, 1, 32, 0, z, 1, 0, 32, z, 1))
        vm.put(out, b'\x11' * 4096)
        change(g)
        g.v += [5 << 27, 4, 0, 1]
        g.go()
        vm.run()
        assert not g.busy()
        return vm.get(out, 4)
    old = b'\x11' * 4
    assert go() == b'\xff\x00\xff\xff'
    n = vm.logged('gc2000')
    for change, text in (
            (lambda g: g.state(0x14a4, 0x000e4000), 'logic operation 0'),
            (lambda g: g.state(0x14a4, 0x000e4006), 'logic operation 6'),
            (lambda g: g.state(0x14a4, 0x000c600c), 'colour channels'),
            (lambda g: g.state(0x0a28, 0), 'their centre at the corner'),
            (lambda g: g.state(0x1008, 2), 'flat shading'),
            (lambda g: g.state(0x1400, 0x1101), 'depth or stencil'),
            (lambda g: g.state(0x142c, 0x01000f06), 'colour format')):
        assert go(change) == old, text
        assert vm.logged(text) == 1, text
        n += 1
    for z in 5.0, -1.0:
        assert go(z=z) == old
    assert vm.logged('near or far plane') == 1
    texld = 0x18 | 1 << 12 | 15 << 23, 1 << 11 | 0xe4 << 22, 0, 0

    def texture(g):
        g.state(0x2000, 2 | 1 << 7 | 1 << 11 | 7 << 13)
        g.state(0x2040, 4 | 4 << 16)
        g.state(0x2400, RAM + 0x3000000)
        g.state(0x1720, status)
    vm.put(RAM + 0x3000000, b'\x33' * 64)
    status = 0
    assert go(texture, shader=texld) == b'\x33' * 4
    status = 1
    assert go(texture, shader=texld) == old
    assert vm.logged('texture with tile status') == 1
    assert vm.logged('gc2000') == n + 2


def t_gc2d_draw_or_say(vm):
    """The same for the 2D engine."""
    src, out = RAM + 0x100000, RAM + 0x280000
    picture = struct.pack('<64I', *(0xff000000 | i for i in range(64)))
    vm.put(src, picture)
    old, copy = b'\x11' * 256, 0x20cccc

    def go(*states, rop=copy):
        g = GC(vm, GC2D)
        g.state(0x1200, src, 32, 0, 6 << 24, 0, 8 | 8 << 16)
        g.state(0x1228, out, 32, 0, 6 | 2 << 12, RAM + 0x180000, 0)
        g.state(0x1260, 0, 0x7fff7fff)
        g.state(0x125c, rop)
        g.state(0x126c, 0)
        g.state(0x1300, 0)
        g.state(0x12bc, 0)
        g.state(0x12d4, 0)
        g.state(0x12e4, 0)
        for s in states:
            g.state(*s)
        vm.put(out, old)
        g.v += [4 << 27 | 1 << 8, 0, 0, 8 | 8 << 16]
        g.go()
        vm.run()
        assert not g.busy()
        return vm.get(out, 256)
    assert go() == picture
    # a pattern that the operation does not look at is no reason to stop
    assert go((0x123c, 0x16)) == picture
    assert not vm.logged('gc320')
    pattern = 0x20f0f0
    assert go((0x1254, 0x55555555), rop=pattern) == b'\x55' * 256
    for n, (text, rop, *states) in enumerate((
            ('colour pattern', pattern, (0x123c, 0x16)),
            ('colour pattern', 0x000c0c, (0x123c, 0x15)),
            ('rotation or mirror', copy, (0x12bc, 1)),
            ('rotation or mirror', copy, (0x12bc, 1 << 12)),
            ('rotation or mirror', copy, (0x126c, 1)),
            ('rotation or mirror', copy, (0x1208, 1 << 16)),
            ('super or minor tiles', copy, (0x1300, 8)),
            ('super or minor tiles', copy, (0x1234, 6 | 2 << 12 | 1 << 26)),
            ('byte order', copy, (0x120c, 6 << 24 | 1 << 30)),
            ('source format 11', copy, (0x120c, 11 << 24)),
            ('source format 19', copy, (0x120c, 19 << 24)),
            ('source in the command', copy, (0x120c, 6 << 24 | 1 << 8)),
            ('destination format 7', copy, (0x1234, 7 | 2 << 12)),
            ('transparency by', copy, (0x12d4, 1)),
            ('command 1', copy, (0x1234, 6 | 1 << 12)),
            ('command 5', copy, (0x1234, 6 | 5 << 12)))):
        assert go(*states, rop=rop) == old, text
        assert vm.logged(text) and vm.logged('gc320') == n + 1, text


def t_gc_unknown_states(vm):
    """A state or bit that nothing here looks at does not pass in silence."""
    g = GC(vm, GC2D)
    g.state(0x1234, 1 << 24 | 6)
    g.state(0x130c, 3)
    g.state(0x130c, 3)
    g.go()
    vm.run()
    assert vm.logged('gc320: state 0x1234 = 0x01000006: bits 0x01000000') == 1
    assert vm.logged('gc320: state 0x130c') == 1
    g = GC(vm, GC3D)
    g.state(0x14bc, 1 << 24)
    g.state(0x5000, 0xffffffff)
    g.state(0x3860, *[0xffffffff] * 40)
    g.v += [1 << 27 | 0xfff0 | 32 << 16, *[5] * 33]     # past the last one
    g.go()
    vm.run()
    assert vm.logged('gc2000: state 0x14bc') == 1
    assert vm.logged('gc2000: state 0x5000') == 0
    assert vm.logged('gc2000: state 0x38') == 40
    assert vm.logged('gc2000: state 0x3ffc0') == 1


def t_gc_states_cost_time(vm):
    """Streams of nothing but states, or events, come in small turns."""
    for base in GC3D, GC2D:
        for first, n in (0xc000, 1022), (0x3800, 1022), (0x3804, 1):
            g = GC(vm, base)
            g.state(first, *[0] * n)
            vm.words(g.at, *g.v, 8 << 27 | 1, g.at)
            vm.w(base + 0x654, g.at)
            vm.w(base + 0x658, 0x10000)
            for _ in range(4):
                queue, t = vm.queued(), time.monotonic()
                vm.run(.2, 1)
                t = time.monotonic() - t - vm.waited(queue)
                assert t < .15, f'{base:#x} {first:#x} {n}: {t * 1000:.0f} ms'
            g.reset()


def t_gc_stands_still(vm):
    """A stopped VM does not draw, with threads neither."""
    g, out = GC(vm, GC2D), RAM + 0x2000000
    g.state(0x1228, out, 0x400, 0, 6)
    g.state(0x1260, 0, 0x7fff7fff)
    g.state(0x12c0, 0xa5a5a5a5)
    g.v += [4 << 27 | 1 << 8, 0, 0, 64 | 64 << 16]
    vm.words(g.at, *g.v, 8 << 27 | 1, g.at)
    vm.w(GC2D + 0x654, g.at)
    vm.w(GC2D + 0x658, 0x10000)
    vm.run()
    for i in range(20):
        vm.qmp('stop')
        vm.put(out, b'\x11' * 64)
        time.sleep(.01)
        assert vm.get(out, 64) == b'\x11' * 64, 'drawn while stopped'
        if i == 10:
            vm.w(GC2D, 0x1000)          # a reset has to get through
            vm.w(GC2D, 0)
            vm.w(GC2D + 0x654, g.at)
            vm.w(GC2D + 0x658, 0x10000)
            assert vm.get(out, 64) == b'\x11' * 64
        vm.qmp('cont')
        vm.run()
        assert vm.get(out, 64) == b'\xa5' * 64, 'does not go on'
    g.reset()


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


def t_apbh_held(vm):
    """A chain that was frozen, or without a clock, goes on afterwards; and a
    channel that was reset can be used again at once."""
    a, b = RAM + 0x1000, RAM + 0x2000
    vm.w(APBH + 8, 0xc0000000)
    for reg, bit in (0x30, 1), (0, 0x40000000), (0, 1):
        vm.w(APBH + 0x18, 0xffff)
        vm.words(a, a, 4, 0)            # a ring
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 1)
        vm.run()
        vm.w(APBH + reg + 4, bit)
        vm.run()
        vm.words(a, 0, 0x48, 0)         # now with an end
        vm.run()
        assert vm.r(APBH + 0x140) >> 16 == 1, 'goes on while it is held'
        vm.w(APBH + reg + 8, bit)
        vm.run()
        assert vm.r(APBH + 0x140) >> 16 == 0, f'{reg:#x} {bit:#x}: stands still'
        assert vm.r(APBH + 0x10) & 1
    vm.w(APBH + 0x34, 1)                # a start while it is frozen
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    vm.run()
    assert vm.r(APBH + 0x140) >> 16 == 1
    vm.w(APBH + 0x38, 1)
    vm.run()
    assert vm.r(APBH + 0x140) >> 16 == 0
    vm.words(a, a, 4, 0)
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    vm.w(APBH + 0x34, 1 << 16)
    vm.words(b, 0, 0x48, 0)
    vm.w(APBH + 0x18, 0xffff)
    vm.w(APBH + 0x110, b)
    vm.w(APBH + 0x140, 1)               # no time has passed
    assert vm.r(APBH + 0x140) >> 16 == 0 and vm.r(APBH + 0x10) & 1


def t_gpmi_lengths(vm):
    """Transfers longer than announced, a rest that a reset ends, and page
    layouts that no page can have.
    A guard: it passes on the earlier versions of the machine too."""
    a = RAM + 0x1000
    vm.w(APBH + 8, 0xc0000000)
    for ctrl0 in 0x0000ffff, 0x0100ffff, 0x00000001, 0x0300ffff:
        for direction in 1, 2:
            vm.words(a, a + 0x40, 4 | 1 << 12 | direction, RAM, ctrl0)
            vm.words(a + 0x40, a + 0x80, 4 | direction, RAM)
            vm.words(a + 0x80, 0, 0x40 | 0xfff0 << 16 | direction, RAM)
            vm.w(APBH + 0x110, a)
            vm.w(APBH + 0x140, 1)
            vm.run()
            assert vm.r(APBH + 0x140) == 0
    vm.w(GPMI + 4, 0x80000000)
    vm.w(BCH + 8, 0xc0000000)
    vm.w(BCH + 0x70, 0)
    data, aux = RAM + 0x200000, RAM + 0x300000
    refused = 0
    for l0, l1, good in ((0xffffffff, 0xffffffff, False), (0, 0, True),
                         (0xff07ffff, 0xff07ffff, False),
                         (0x0000a880, 4320 << 16, False),       # 42 bits
                         (0x00000001, 0x4001 << 16, False),     # the page
                         (0x01000201, 4320 << 16, False),       # a chunk
                         (0x00ff0200, 2302 << 16, False),       # the sum
                         (0x00ff0200, 2303 << 16, True)):
        vm.put(data, bytes([0x55]) * 0x1000)
        vm.put(aux, bytes([0x55]) * 0x1000)
        vm.w(BCH + 0x80, l0)
        vm.w(BCH + 0x90, l1)
        vm.w(BCH + 8, 1)
        vm.words(a, 0, 0x40 | 6 << 12, 0, 0x01000000 | l1 >> 16, 0,
                 0x1000 | 0x1ff, l1 >> 16, data, aux)
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 1)
        vm.run()
        what = f'{l0:#x} {l1:#x}'
        assert vm.r(APBH + 0x140) == 0, what
        refused += not good
        assert vm.logged('page layout out of range') == refused, what
        assert vm.r(BCH) & 1 == good, what
        size = (l0 & 0x3ff) * 4 if good else 0
        got = vm.get(data, 0x1000)
        assert got == bytes([0xff]) * size + bytes([0x55]) * (0x1000 - size)
        meta = l0 >> 16 & 0xff if good else 0
        got = vm.get(aux, 0x1000)
        assert got[:meta] == bytes([0xff]) * meta, what
        assert got[meta + 4:] == bytes([0x55]) * (0xffc - meta), what


NAND_BLOCK = 128 * 4320


def nand_chain(vm, at, cle, following=0, data=RAM + 0x100000):
    """One descriptor: command bytes, the rest addresses."""
    vm.put(data, bytes(cle))
    n = len(cle)
    vm.words(at, following, (4 if following else 0x40) | n << 16 | 1 << 12 | 2,
             data, 1 << 17 | 1 << 16 | n)


class Bch:
    """The code from its definition: the generator is the product of the
    minimal polynomials of a, a^3, ... a^(2t-1); the parity is the remainder of
    the message times x^bits. The first bit is the highest power."""
    def __init__(self, m, t):
        prim, self.t = {13: 0x201b, 14: 0x4443}[m], t
        n, power, log = (1 << m) - 1, [1], {1: 0}
        for i in range(1, n):
            x = power[-1] << 1
            power.append(x ^ prim if x >> m else x)
            log[power[-1]] = i
        assert len(log) == n, 'not primitive'
        self.gen, used = 1, set()
        for i in range(1, 2 * t, 2):
            if i in used:
                continue
            minimal, r = [1], i         # coefficients in GF(2^m), x^0 first
            while r not in used:
                used.add(r)
                minimal = [(minimal[k - 1] if k else 0) ^
                           (power[(log[minimal[k]] + r) % n]
                            if k < len(minimal) and minimal[k] else 0)
                           for k in range(len(minimal) + 1)]
                r = r * 2 % n
            assert set(minimal) <= {0, 1}
            minimal = sum(c << k for k, c in enumerate(minimal))
            self.gen = times(self.gen, minimal)
        self.bits = self.gen.bit_length() - 1

    def parity(self, message):
        """Bits as a list of 0 and 1, of bytes that go lowest bit first."""
        r = 0
        for b in bits_of(message) + [0] * self.bits:
            r = r << 1 | b
            if r >> self.bits:
                r ^= self.gen
        return [r >> k & 1 for k in range(self.bits - 1, -1, -1)]


def times(a, b):
    """Product of two polynomials over GF(2)."""
    r = 0
    while b:
        r ^= a if b & 1 else 0
        a, b = a << 1, b >> 1
    return r


def bits_of(data):
    return [b >> k & 1 for b in data for k in range(8)]


class Page:
    """Pages of the NAND chip through GPMI and BCH, with one layout."""
    DATA, AUX, TO, TO_AUX = (RAM + i * 0x100000 for i in (2, 3, 4, 5))

    def __init__(self, vm, m, t, size, chunks, meta=10, page=4320):
        self.vm, self.size, self.chunks, self.meta = vm, size, chunks, meta
        self.page, self.t = page, t
        vm.w(APBH + 8, 0xc0000000)
        vm.w(BCH + 8, 0xc0000000)
        vm.w(BCH + 0x70, 0)
        rest = t // 2 << 11 | (m == 14) << 10 | size // 4
        vm.w(BCH + 0x80, chunks - 1 << 24 | meta << 16 | rest)
        vm.w(BCH + 0x90, page << 16 | rest)

    def chain(self, *steps):
        """Steps: bytes for the command latch, or the PIO words."""
        a, c = RAM + 0x1000, RAM + 0x100000
        for i, step in enumerate(steps):
            last = i == len(steps) - 1
            at, to = a + i * 0x40, 0 if last else a + i * 0x40 + 0x40
            end = 0x40 if last else 4
            if isinstance(step, bytes):
                self.vm.put(c + i * 16, step)
                self.vm.words(at, to, end | len(step) << 16 | 3 << 12 | 2,
                              c + i * 16, 3 << 16 | len(step), 0, 0)
            else:
                self.vm.words(at, to, end | len(step) << 12, 0, *step)
        self.vm.w(APBH + 0x110, a)
        self.vm.w(APBH + 0x140, 1)
        self.vm.run()
        assert self.vm.r(APBH + 0x140) == 0

    def address(self, row):
        return bytes([0, 0]) + row.to_bytes(3, 'little')

    def write(self, row, data, meta, count=0):
        self.vm.put(self.DATA, data)
        self.vm.put(self.AUX, meta)
        self.chain(b'\x60' + self.address(row)[2:], b'\xd0')
        self.chain(b'\x80' + self.address(row),
                   [count, 0, 0x3000 | 0x1ff, self.page, self.DATA, self.AUX],
                   b'\x10')

    def read(self, row, handle=0):
        """data, metadata, status of the chunks, STATUS0"""
        self.vm.put(self.TO, bytes([0xcc]) * 4096)
        self.vm.put(self.TO_AUX, bytes([0xcc]) * 512)
        self.vm.w(BCH + 8, 1)
        self.chain(b'\x00' + self.address(row), b'\x30',
                   [1 << 24 | self.page, 0, handle << 16 | 0x1000 | 0x1ff,
                    self.page, self.TO, self.TO_AUX])
        assert self.vm.r(BCH) & 1
        at = (self.meta + 3) // 4 * 4
        aux = self.vm.get(self.TO_AUX, at + self.chunks)
        return (self.vm.get(self.TO, self.size * self.chunks), aux[:self.meta],
                list(aux[at:]), self.vm.r(BCH + 0x10))

    def flip(self, row, bits):
        """Change bits of the chip behind the back of the controller."""
        with open(self.vm.nand, 'r+b') as f:
            f.seek(row * 4320)
            raw = bytearray(f.read(4320))
            for b in bits:
                raw[b // 8] ^= 1 << b % 8
            f.seek(row * 4320)
            f.write(raw)


def t_bch_corrects(vm):
    """What the unit writes has the parity of the definition, and what it reads
    has up to t wrong bits per chunk corrected and counted."""
    rnd = random.Random(8)
    for m, t, size, chunks in ((13, 16, 512, 8), (14, 24, 1024, 4),
                               (13, 40, 512, 7), (13, 2, 512, 8)):
        p, code = Page(vm, m, t, size, chunks), Bch(m, t)
        assert code.bits == m * t
        data, meta = rnd.randbytes(size * chunks), rnd.randbytes(10)
        row = 5 * 128 + 1
        p.write(row, data, meta)
        want, start = [], []            # bits of the page, chunks in it
        for i in range(chunks):
            message = (b'' if i else meta) + data[i * size:(i + 1) * size]
            start.append(len(want))
            want += bits_of(message) + code.parity(message)
        with open(vm.nand, 'rb') as f:
            f.seek(row * 4320)
            raw = bits_of(f.read(4320))
        assert raw[:len(want)] == want, f'parity, m {m}, t {t}'
        assert all(raw[len(want):])
        start.append(len(want))
        assert p.read(row, 0xabc) == (data, meta, [0] * chunks, 0xabc00000)

        def errors(chunk, n, first=0, last=None):
            """n places in a chunk, from bit first on, before bit last"""
            here = range(start[chunk], start[chunk + 1])[first:last]
            return rnd.sample(here, n)
        parity = -code.bits
        # one in the metadata; the most possible anywhere, in the parity only,
        # at both ends, and one in the parity
        wrong = [errors(0, 1, 0, 80), errors(1, t),
                 errors(2, t, parity), [start[3], start[4] - 1],
                 errors(chunks - 1, 1, parity)][:max(4, min(5, chunks))]
        count = [1, t, t, 2] + [0] * (chunks - 4)
        if chunks > 4:
            count[-1] = 1
        else:
            wrong = wrong[:4]
        flips = [b for w in wrong for b in w]
        p.flip(row, flips)
        assert p.read(row) == (data, meta, count, 1 << 8 | 8), (m, t)
        p.flip(row, flips)
        for n in range(1, t + 1):       # every number of errors
            flips = errors(n % chunks, n)
            p.flip(row, flips)
            got = p.read(row)
            status = [n if i == n % chunks else 0 for i in range(chunks)]
            assert got == (data, meta, status, status[0] << 8 | 8), (m, t, n)
            p.flip(row, flips)
        if t < 16:                      # often near to another code word
            continue
        flips = errors(1, t + 1)
        p.flip(row, flips)
        got = p.read(row)
        assert got[2] == [0, 0xfe] + [0] * (chunks - 2) and got[3] == 4, got[2]
        bad = bytearray(data)           # as it is on the chip
        for b in flips:
            b -= start[1]
            if b < size * 8:
                bad[size + b // 8] ^= 1 << b % 8
        assert got[0] == bytes(bad)
        p.flip(row, flips)
        assert p.read(row) == (data, meta, [0] * chunks, 0), 'still an error'
    assert vm.logged('bch: ') == vm.logged('wrong bits') == 3


t_bch_corrects.nand = True


def t_bch_erased(vm):
    """An erased page is told from data by the number of its zero bits."""
    p, row = Page(vm, 13, 16, 512, 8), 7 * 128
    ones = bytes([0xff])
    p.chain(b'\x60' + p.address(row)[2:], b'\xd0')
    assert p.read(row) == (ones * 4096, ones * 10, [255] * 8, 0xff10)
    chunk = 512 * 8 + 208
    zeros = [80 + 3 * chunk + 9, 80 + 4 * chunk - 1, 80 + 6 * chunk + 4]
    p.flip(row, zeros)                  # two in chunk 3, one of them parity
    page = bytearray(ones * 4096)
    page[3 * 512 + 1] ^= 1 << 1
    page[6 * 512] ^= 1 << 4
    got = p.read(row)
    assert got == (bytes(page), ones * 10,
                   [255] * 3 + [254, 255, 255, 254, 255], 0xff04), got[2:]
    for threshold, status in (1, [254, 255]), (2, [255, 255]):
        vm.w(BCH + 0x20, threshold)
        got = p.read(row)
        assert got[0] == page and got[2][3::3] == [*status], (threshold, got[2])
        assert got[3] == (0xff04 if threshold == 1 else 0xff00)
    # a page of data that has only ones is not an erased one
    vm.w(BCH + 0x20, 0)
    p.write(row, ones * 4096, ones * 10)
    assert p.read(row) == (ones * 4096, ones * 10, [0] * 8, 0x10)


t_bch_erased.nand = True


def t_bch_costs_time(vm):
    """Pages take the time of their bytes, whatever the byte count says; and
    correcting errors costs more than reading."""
    a = RAM + 0x1000

    def pages(ms, pio, l0, l1):
        """How many of a chain of 255 pages are done after so long"""
        vm.w(APBH + 0x34, 1 << 16)
        vm.run()
        vm.w(BCH + 0x80, l0)
        vm.w(BCH + 0x90, l1)
        vm.words(a, a, 0x44 | 6 << 12, 0, *pio, RAM + 0x200000, RAM + 0x300000)
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 255)
        vm.run(ms / 10, 10)
        return 255 - (vm.r(APBH + 0x140) >> 16)
    vm.w(APBH + 8, 0xc0000000)
    vm.w(BCH + 8, 0xc0000000)
    vm.w(BCH + 0x70, 0)
    # 16 KiB are 0.41 ms on the bus
    for l0, l1 in ((7 << 24 | 20 << 11 | 0x500, 0x4000 << 16 | 20 << 11 | 0x500),
                   (127 << 24 | 1 << 16 | 19 << 11 | 1,
                    0x4000 << 16 | 19 << 11 | 1)):
        for count in 0, 0x4000:
            n = pages(10, [count, 0, 0x3000 | 0x1ff, count], l0, l1)
            assert 5 <= n <= 28, f'{n} pages in 10 ms'
    assert vm.logged('bch: write of 0 bytes, the layout has 16384') == 1
    vm.w(APBH + 0x34, 1 << 16)
    # a page that is loaded and read again and again, 4 chunks with 24 bits
    p, row, rnd = Page(vm, 14, 24, 1024, 4), 128, random.Random(10)
    p.write(row, rnd.randbytes(4096), bytes(10))

    def reads(ms):
        vm.put(a + 0x800, b'\x00' + p.address(row) + b'\x30')
        vm.words(a, a + 0x40, 4 | 6 << 16 | 3 << 12 | 2, a + 0x800,
                 3 << 16 | 6, 0, 0)
        vm.words(a + 0x40, a + 0x80, 4 | 1 << 16 | 3 << 12 | 2, a + 0x806,
                 1 << 17 | 1, 0, 0)
        vm.words(a + 0x80, a, 0x44 | 6 << 12, 0, 1 << 24 | 4320, 0,
                 0x1000 | 0x1ff, 4320, p.TO, p.TO_AUX)
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 255)
        vm.run(ms / 10, 10)
        n = 255 - (vm.r(APBH + 0x140) >> 16)
        vm.w(APBH + 0x34, 1 << 16)
        return n, list(vm.get(p.TO_AUX + 12, 4))
    clean, status = reads(10)
    assert 30 < clean < 80 and status == [0] * 4, (clean, status)
    chunk = 1024 * 8 + 24 * 14
    p.flip(row, [80 + b for i in range(4)
                 for b in rnd.sample(range(i * chunk, (i + 1) * chunk), 24)])
    wrong, status = reads(10)
    assert status == [24] * 4, status
    assert wrong < clean / 5, f'{wrong} pages with errors, {clean} without'


t_bch_costs_time.nand = True


def t_apbh_channels_share(vm):
    """One bus and one BCH unit for all channels: empty rings on others, more
    rings of pages, resets and single pages do not make it do more; and every
    channel gets its turn."""
    a, to = RAM + 0x1000, RAM + 0x200000
    vm.w(APBH + 8, 0xc0000000)
    vm.w(BCH + 8, 0xc0000000)
    vm.w(BCH + 0x70, 0)
    vm.w(BCH + 0x80, 7 << 24 | 20 << 11 | 0x500)    # 16 KiB, 0.41 ms and more
    vm.w(BCH + 0x90, 0x4000 << 16 | 20 << 11 | 0x500)
    pio = 0, 0, 0x3000 | 0x1ff, 0x4000, to, RAM + 0x300000

    def pages(n):
        vm.words(a + n * 0x100, a + n * 0x100, 0x44 | 6 << 12, 0, *pio)
        vm.w(APBH + 0x110 + n * 0x70, a + n * 0x100)
        vm.w(APBH + 0x140 + n * 0x70, 255)

    def done(n):
        return 255 - (vm.r(APBH + 0x140 + n * 0x70) >> 16)

    def stop():
        vm.w(APBH + 0x34, 0xff << 16)
        vm.run(5, 4)

    def alone(ms=20):
        pages(0)
        vm.run(ms / 10, 10)
        n = done(0)
        stop()
        return n
    want = alone()
    assert 5 < want < 50, want
    vm.words(a + 0x800, a + 0x800, 4, 0)            # an empty ring
    for others in range(1, 8), range(1, 2):
        pages(0)
        for n in others:
            vm.w(APBH + 0x110 + n * 0x70, a + 0x800)
            vm.w(APBH + 0x140 + n * 0x70, 1)
        vm.run(2, 10)
        n = done(0)
        stop()
        assert want / 2 <= n <= want + 3, f'{n} pages, {want} without the rings'
    for n in range(8):
        pages(n)
    vm.run(4, 10)
    got = [done(n) for n in range(8)]
    stop()
    assert sum(got) <= 2 * want + 11 and min(got) > 0, (got, want)
    many = 0
    for i in range(20):                 # a new start after a reset, in 1 ms
        pages(0)
        many += done(0)
        vm.w(APBH + 0x34, 1 << 16)
    assert many <= want / 4 + 6, many
    vm.run(5, 4)
    vm.words(a, 0, 0x40 | 6 << 12, 0, *pio)
    vm.w(APBH + 0x18, 0xffff)
    n = 0
    for i in range(100):                # chains of one page
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 1)
        n += vm.r(APBH + 0x140) == 0
    assert n <= want / 4 + 6, f'{n} pages in no time'


def t_nand_power_on(vm):
    """The status and the features after power-on. A warm reset does not reach
    the chip, command 0xff ends what it does."""
    p, a, out = Page(vm, 13, 16, 512, 8), RAM + 0x1000, RAM + 0x200000

    def ask(command, n):
        vm.put(out, bytes([0xcc]) * 8)
        nand_chain(vm, a, command, a + 0x40)
        vm.words(a + 0x40, 0, 0x40 | n << 16 | 1 << 12 | 1, out, 1 << 24 | n)
        vm.w(APBH + 0x110, a)
        vm.w(APBH + 0x140, 1)
        vm.run()
        return vm.get(out, n)
    assert ask([0x70], 1) == b'\xe0', 'status at power-on'
    assert ask([0xee, 1], 4) == bytes(4)
    vm.put(out + 16, b'\x05\0\0\0')
    nand_chain(vm, a, [0xef, 1], a + 0x40)
    vm.words(a + 0x40, 0, 0x40 | 4 << 16 | 1 << 12 | 2, out + 16, 4)
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    vm.run()
    assert ask([0xee, 1], 4) == b'\x05\0\0\0'
    vm.qmp('system_reset')
    vm.run()
    vm.w(APBH + 8, 0xc0000000)
    assert ask([0xee, 1], 4) == b'\x05\0\0\0'
    assert ask([0x70], 1) == b'\xe0'


t_nand_power_on.nand = True


def t_nand_erases(vm):
    """A block is erased by the usual sequence, in one or in two transfers; and
    a command transfer full of erase commands does not do what no chip can."""
    a = RAM + 0x1000
    vm.w(APBH + 8, 0xc0000000)

    def page(block):
        with open(vm.nand, 'rb') as f:
            f.seek(block * NAND_BLOCK)
            return f.read(4096)

    def go(first=a):
        queue, t = vm.queued(), time.monotonic()
        vm.w(APBH + 0x110, first)
        vm.w(APBH + 0x140, 1)
        return time.monotonic() - t - vm.waited(queue)
    nand_chain(vm, a, [0x60, 0x80, 1, 0], a + 0x40)     # row 0x180: block 3
    vm.words(a + 0x40, 0, 0x40 | 1 << 16 | 1 << 12 | 2, RAM + 0x100100,
             1 << 17 | 1)
    vm.put(RAM + 0x100100, b'\xd0')
    go()
    assert page(3) == b'\xff' * 4096
    assert page(4) == bytes(4096)
    # commands only, 16 of them: the chip is busy after the first
    vm.put(RAM + 0x100000, b'\xd0' * 65535)
    vm.words(a, 0, 0x40 | 16 << 16 | 1 << 12 | 2, RAM + 0x100000, 1 << 17 | 16)
    go()
    assert vm.logged('nand: command 0xd0 while busy') == 15
    vm.words(a, 0, 0x40 | 65535 << 16 | 1 << 12 | 2, RAM + 0x100000,
             1 << 17 | 65535)
    assert go() < .1
    vm.run()
    assert vm.logged('65535 command and address bytes') == 1


t_nand_erases.nand = True


def t_nand_erase_ring(vm):
    """A ring of erases runs as fast as the chip would be, and QEMU answers."""
    a = RAM + 0x1000
    vm.w(APBH + 8, 0xc0000000)
    vm.put(RAM + 0x100000, b'\xd0')
    vm.words(a, a, 4 | 1 << 16 | 1 << 12 | 2, RAM + 0x100000, 1 << 17 | 1)
    vm.w(APBH + 0x110, a)
    vm.w(APBH + 0x140, 1)
    wrote = vm.written()
    for _ in range(10):
        queue, t = vm.queued(), time.monotonic()
        vm.cmd('clock_step 10000000')
        assert time.monotonic() - t - vm.waited(queue) < .5
    erases = (vm.written() - wrote) / NAND_BLOCK
    assert 100 < erases <= 160, f'{erases:.0f} erases in 100 ms'


t_nand_erase_ring.nand = True


def t_no_snapshots(vm):
    """Their state would be incomplete, so they are refused."""
    for command in 'savevm x', 'migrate -d exec:cat>/dev/null':
        r = vm.qmp('human-monitor-command', **{'command-line': command})
        assert 'cannot be saved' in r['return'], r
    assert vm.qmp('query-status')['return']['status'] == 'running'


def t_boot_flash_destroyed(vm):
    """The guest erases its boot flash and restarts: it hangs, QEMU does not."""
    e = ECSPI2 - 0x4000
    vm.w(0x020e008c, 1)                 # pad EIM_EB2: chip select 0
    for byte in 6, 0xc7:
        vm.w(e + 8, 0x00700019)
        vm.w(e + 4, byte)
        vm.w(e + 8, 0)
    vm.qmp('system_reset')
    vm.run()
    assert vm.qmp('query-status')['return']['status'] == 'running'
    vm.qmp('system_reset')
    vm.run()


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


def ipu_plane(vm, ch, base, width, height, stride, bpp, fmt):
    """A channel's parameters; BPP is the code, 0 for 32 bits, 3 for 16."""
    v = [0, 0]
    for word, bit, value in (
            (0, 125, width - 1), (0, 138, height - 1), (0, 107, bpp),
            (1, 102, stride - 1), (1, 85, fmt), (1, 0, base >> 3),
            (1, 116, 0o7777), (1, 128, 8 | 16 << 5 | 24 << 10 | 0 << 15)):
        v[word] |= value << bit
    for word in 0, 1:
        for i in range(5):
            vm.w(IPU + 0x100000 + ch * 64 + word * 32 + i * 4,
                 v[word] >> 32 * i)


def picture(vm):
    vm.qmp('screendump', filename=vm.dir + '/pic')
    with open(vm.dir + '/pic', 'rb') as f:
        magic, size, _, data = f.read().split(b'\n', 3)
    assert magic == b'P6'
    w, h = map(int, size.split())
    return w, h, [tuple(data[i:i + 3]) for i in range(0, w * h * 3, 3)]


def csc_words(a, b, codes):
    a = [x & 0x3ff for x in a]
    b = [x & 0x3fff for x in b]
    return [a[0] | a[1] << 16, a[2] | a[3] << 16, a[4] | a[5] << 16,
            a[6] | a[7] << 16, a[8] | b[0] << 16 | codes[0] << 30,
            b[1] | codes[1] << 14 | b[2] << 16 | codes[2] << 30]


def csc(pixel, a, b, codes):
    """Reference manual of the i.MX6, "Color Space Conversion unit"."""
    out = []
    for i in range(3):
        e = 2 - codes[i]
        total = ((sum(a[3 * i + j] * pixel[j] for j in range(3)) >> 4) +
                 (b[i] << 2) + (1 << (3 - e)))
        out.append(max(0, min(255, total >> (4 - e))))
    return tuple(out)


def t_ipu_csc(vm):
    """The display processor converts colours with the coefficients that are
    loaded, the plane that is named, and leaves the memory alone."""
    rnd = random.Random(8)
    w, h, fw, fh, fx, fy = 32, 16, 16, 8, 8, 4
    bg, fg = RAM + 0x100000, RAM + 0x200000
    below, above = rnd.randbytes(w * h * 4), rnd.randbytes(fw * fh * 2)
    vm.put(bg, below)
    vm.put(fg, above)
    ipu_plane(vm, 23, bg, w, h, w * 4, 0, 7)
    ipu_plane(vm, 27, fg, fw, fh, fw * 2, 3, 10)        # UYVY
    ipu_on(vm)
    dp = IPU + 0x140000
    vm.w(dp + 4, 0x80 << 24)
    vm.w(dp + 8, fx << 16 | fy)

    def pixel(plane, x, y):
        if plane == 'bg':
            q = below[(y * w + x) * 4:][:4]
            return q[2], q[1], q[0]
        q = above[(y * fw + (x & ~1)) * 2:][:4]
        return q[1 + 2 * (x & 1)], q[0], q[2]

    # what the stock kernel loads for YUV to RGB, and what it has for the
    # other direction; then anything
    to_rgb = ((0x95, 0, 0xcc, 0x95, -50, -104, 0x95, 0xff, 0),
              (-446, 266, -554), (1, 1, 1))
    to_yuv = ((0x4d, 0x96, 0x1d, -0x2b, -0x55, 0x80, 0x80, -0x6b, -0x15),
              (0, 512, 512), (2, 2, 2))
    assert csc((16, 128, 128), *to_rgb) == (0, 0, 0)
    # by hand from that formula: these coefficients do not give a pure white
    assert csc((235, 128, 128), *to_rgb) == (255, 253, 252)
    some = [(tuple(rnd.randrange(-512, 512) for _ in range(9)),
             tuple(rnd.randrange(-2048, 2048) for _ in range(3)),
             tuple(rnd.randrange(4) for _ in range(3))) for _ in range(6)]
    for alpha in 255, 0, 90:
        vm.w(dp + 4, alpha << 24)
        for i, c in enumerate([to_rgb, to_yuv, *some]):
            for j, v in enumerate(csc_words(*c)):
                vm.w(dp + 0x44 + 4 * j, v)
            for mode in 3, 2, 1, 0:             # foreground, background, both
                vm.w(dp, 1 | 2 | 4 | mode << 8)
                gw, gh, got = picture(vm)
                assert (gw, gh) == (w, h), (gw, gh, got[:3])
                for y in range(h):
                    for x in range(w):
                        want = pixel('bg', x, y)
                        if mode == 2:
                            want = csc(want, *c)
                        if fx <= x < fx + fw and fy <= y < fy + fh:
                            f = pixel('fg', x - fx, y - fy)
                            if mode == 3:
                                f = csc(f, *c)
                            a = alpha + (alpha >> 7)
                            want = tuple((p * a + q * (256 - a)) >> 8
                                         for p, q in zip(f, want))
                        if mode == 1:
                            want = csc(want, *c)
                        assert got[y * w + x] == want, (
                            f'table {i}, mode {mode}, alpha {alpha}, {x},{y}: '
                            f'{got[y * w + x]}, not {want}')
    # without a second plane the first one is converted just the same
    vm.w(dp, 0x100)
    c = some[-1]
    assert picture(vm)[2] == [csc(pixel('bg', x, y), *c)
                              for y in range(h) for x in range(w)]
    vm.w(dp, 0)
    assert picture(vm)[2] == [pixel('bg', x, y)
                              for y in range(h) for x in range(w)]
    assert vm.get(bg, len(below)) == below and vm.get(fg, len(above)) == above
    assert not vm.logged('DP_COM_CONF')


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
    RAM, to the port of the boot flash, a UART and the SSI's own set-up: the
    script serves the transmit registers of an SSI, so nothing else works."""
    before = vm.get(RAM + 0x20000, 64)
    vm.put(RAM + 0x10000, bytes([255]) * 4096)
    flash = vm.r(ECSPI2 - 0x4000 + 8), vm.r(UART1 + 0x84)
    for per in (SDMA + 12, I2C1 + 8, RAM + 0x20000, 0x0203fffe, 0xfffffffc,
                ECSPI2 - 0x4000 + 4, UART1 + 0x80, SSI1 + 4, SSI1 + 0x10):
        sound_on(vm, per=per)
        buffers(vm, (0x1000 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
        sound_go(vm)
        vm.run(1, 5)
        vm.w(SDMA + 0x24, 1)
        vm.w(SSI1 + 0x10, 0)
    assert vm.logged('it does not write to an SSI') == 9
    assert flash == (vm.r(ECSPI2 - 0x4000 + 8), vm.r(UART1 + 0x84))
    assert vm.get(RAM + 0x20000, 64) == before


def t_sound_unknown_script(vm):
    sound_on(vm, script=bytes(178))
    buffers(vm, (0x1800 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
    sound_go(vm)
    vm.run()
    assert vm.logged('that is not modelled')
    assert vm.r(RAM + 0x2000) >> 16 & 1, 'a buffer was taken'


def t_ssi_narrow(vm):
    """Bytes and half words of a register, not all of it."""
    s = SSI1
    vm.w(s + 0x10, 0x15a)
    vm.cmd(f'writeb {s + 0x11:#x} 0x3')
    assert vm.r(s + 0x10) == 0x35a
    vm.cmd(f'writew {s + 0x12:#x} 0')
    assert vm.r(s + 0x10) == 0x35a
    vm.w(s + 0x24, 0x12345678)
    for at in range(4):
        got = int(vm.cmd(f'readb {s + 0x24 + at:#x}'), 16)
        assert got == 0x12345678 >> at * 8 & 255, (at, hex(got))
    assert int(vm.cmd(f'readw {s + 0x26:#x}'), 16) == 0x1234
    vm.cmd(f'writew {s + 0x26:#x} 0xabcd')
    vm.cmd(f'writeb {s + 0x24:#x} 0xef')
    assert vm.r(s + 0x24) == 0xabcd56ef


def t_said_when_ignored(vm):
    """Functions that are only stored are named in the log, once."""
    vm.w(IPU + 0x140000, 1)
    assert not vm.logged('DP_COM_CONF')
    for _ in range(3):
        vm.w(IPU + 0x140000, 0xc01)
        vm.w(IPU + 0x140000, 0x1001)
        vm.w(IPU + 0x140000, 1)
    assert vm.logged('ipu: gamut mapping or narrow YUV range') == 1
    assert vm.logged('ipu: gamma correction') == 1
    sound_on(vm)
    sound_go(vm)
    assert not vm.logged('EVTOVR')
    vm.w(SDMA + 0x10, 2)
    sound_go(vm)
    assert vm.logged('channel 1 started with EVTOVR') == 1


def t_codec_clocks(vm):
    """Every divider at its end, changed while the clock runs; then the rates
    of the data sheet's examples, and buffers that take as long as they say.
    A guard: it passes on the earlier versions of the machine too."""
    rnd = random.Random(5)
    sound_on(vm)
    buffers(vm, (0xfffc | 0x0f << 16 | 2 << 24, RAM + 0x10000))
    sound_go(vm)
    for i in range(300):
        codec(vm, (rnd.choice((2, 3, 4, 5, 6, 7, 11, 101, 102)),
                   rnd.choice((0, 1, 0x80, 0x81, 0xff, rnd.randrange(256)))),
              (8, 0xc0), (37, 0xc0))
        vm.run(1, 1)
    assert vm.r(SSI1 + 0x10) & 1
    for (r, j, d), rate in (((1, 7, 5264), 44099), ((1, 8, 1920), 48000),
                            ((2, 4, 960), 48000)):
        for divide, by in (0, 1), (2, 2), (10, 6):
            codec(vm, (8, 0), (101, 0), (102, 2), (7, 0x0a), (11, r), (2, divide),
                  (3, 0x81), (4, j << 2), (5, d >> 6), (6, d << 2 & 255),
                  (8, 0xc0), (37, 0xc0))
            with open(vm.log, errors='replace') as f:
                said = [x for x in f if 'serial port runs at' in x][-1]
            assert abs(int(said.split()[-2]) - rate / by) <= 1, (said, rate, by)
    for divide, ms in (0, 32), (2, 64):     # 1536 frames at 48 and 24 kHz
        vm.w(SDMA + 0x24, 1)
        vm.w(SSI1 + 0x10, 0)
        sound_on(vm)
        codec(vm, (2, divide))
        buffers(vm, (0x1800 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
        sound_go(vm)
        for t in range(100):
            if not vm.r(RAM + 0x2000) >> 16 & 1:
                break
            vm.run(1, 1)
        assert ms - 3 <= t <= ms + 1, f'{t} ms, not {ms}'
    buffers(vm, (0x1800 | 0x0f << 16 | 2 << 24, RAM + 0x10000))
    vm.w(CCM + 0x60, 0)
    sound_go(vm)
    vm.run(10, 10)
    assert vm.r(RAM + 0x2000) >> 16 & 1, 'it plays without a clock'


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


def vip_talk(vm, frame, turns=12):
    """Send a frame to the VIP and collect what it sends; acknowledge it."""
    got = []
    ack = struct.pack('<H', 0x3c1) + bytes(17)
    for i in range(turns):
        f = frame + bytes(19 - len(frame)) if i == 0 else ack
        back = b''
        vm.w(ECSPI2 + 8, 0x700019)
        for b in f + bytes([sum(f) & 255]):
            vm.w(ECSPI2 + 4, b)
            back += bytes([vm.r(ECSPI2) & 255])
        assert sum(back[:19]) & 255 == back[19], back.hex()
        if any(back[:2]):
            got.append((back[0] | back[1] << 8, back[3:3 + back[2]]))
        vm.run(10, 2)
    return got


def t_vip_day(vm):
    """After the host's hello the VIP says whether it is day or night."""
    vm.w(0x020a0000 + 4, 1 << 26)
    vm.w(0x020a0000, 1 << 26)
    vm.w(0x020a0000, 0)
    got = vip_talk(vm, struct.pack('<HB', 2, 0), 16)
    assert (2, b'') in got, got
    assert [d for m, d in got if m == 0xe0] == [b'\x01'], got


t_vip_day.unit = True


def vip_settings(body):
    """The settings that the VIP reports; body: a byte of the vehicle or ff."""
    return [(int(m, 16), bytes.fromhex(d)) for m, d in (x.split(':') for x in (
        '124:ff3f0000ff00ffff00ffffffffffff00 17f:010e 17f:0203 '
        '134:ff1f000000000000000000000000 177:02 178:00 161:14 17f:0401 '
        '17d:00000000ffffffffffffffffffffffff 17d:01ffffffffffffffffffffffffff '
        '17d:02ffffffffffffffffffffffff 17d:03ffffffffffffffffffff%s%s '
        '17d:04ffffffffffffffffffff 12f:80800000 131:000401 17f:0401 103:010000'
        % (body, body)).split())]


def vip_start(vm):
    vm.w(0x020a0000 + 4, 1 << 26)
    vm.w(0x020a0000, 1 << 26)
    vm.w(0x020a0000, 0)


def vip_ask(vm, m, data=b'', turns=12):
    got = vip_talk(vm, struct.pack('<HB', m, len(data)) + data, turns)
    return [x for x in got if x[0] != 0x3c1]


def t_vip_unasked(vm):
    """What the VIP sends by itself: order, content and how often (a turn of
    vip_talk takes 20 ms)."""
    vip_start(vm)
    first = [(0xc0, bytes((1, 1, 1, 0, 1, 1, 1, 0))), (0xe2, b'\1'), (0xe0, b'\1')]
    hello = [(2, b'')]
    assert vip_ask(vm, 2, turns=16) == hello + [(0x44, b'\1\0'),
                                                (0x41, b'\1\0')] + first
    assert vip_ask(vm, 2, turns=16) == hello + first, 'only once'
    assert vip_ask(vm, 0x46) == [(0x41, b'\1\0')]
    assert vip_ask(vm, 0x4b, b'1') == [], 'the camera has power already'
    assert vip_ask(vm, 0x4b, b'0') == [(0xc0, bytes((1, 0, 1, 0, 1, 0, 1, 0)))]
    assert vip_ask(vm, 0x4b, b'x') == []
    body = (0x118, bytes((31, 0, 0, 0, 0, 0, 0, 0, 0, 5, 0)))
    assert vip_ask(vm, 0x1d5, b'\x18\1') == [body]
    got = vip_ask(vm, 0x144, b'\1', 200)
    often = {m: [d for n, d in got if n == m] for m in (0x100, 0x175)}
    for m, d in (0x100, b'\x0f' + 4 * b'\x10\x27'), (0x175, b'\2\x0f\xff\xff'):
        assert 36 <= len(often[m]) <= 41 and set(often[m]) == {d}, (hex(m), often)
    got = [x for x in got if x[0] not in often]
    want = [(0x144, b'\1')] + vip_settings('00') + [(0xe0, b'\1'), body]
    assert got[:len(want)] == want, got
    got = vip_ask(vm, 0x144, b'\1', 60)
    assert body in got and not [m for m, d in got if m == 0x17d], got
    got = [x for x in vip_ask(vm, 0x1d5, b'\x7f\1', 60) if x[0] not in often]
    assert [m for m, d in got] == [0x17f, 0x17f, 0x124, 0x177, 0x178, 0x161], got


t_vip_unasked.unit = True


def t_unit_values(vm):
    """A value that is not understood stops the start; it is not taken for 0."""
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(here + '/unit-us.ini') as f:
        good = f.read()
    path = vm.dir + '/unit.ini'

    def start(key, value):
        new = re.sub(f'(?m)^{key} = .*$', f'{key} = {value}', good)
        assert new != good or f'{key} = {value}\n' in good
        with open(path, 'w') as f:
            f.write(new)
        r = subprocess.run(
            [vm.qemu, '-M', 'mazda-cmu', '-accel', 'qtest', '-display', 'none',
             '-nic', 'none', '-serial', 'null', '-monitor', 'stdio', '-drive',
             f'if=mtd,index=0,format=raw,file={vm.dir}/nor.img,snapshot=on',
             '-global', f'cmu-vip.unit={path}'], input='quit\n', text=True,
            capture_output=True, timeout=60, env={
                **os.environ, 'TMPDIR': vm.dir, 'ASAN_OPTIONS':
                'detect_leaks=0:allocator_may_return_null=1'})
        return not r.returncode, r.stderr
    for key, value in (('night', 1), ('night', 0), ('speed', 12.5),
                       ('ignition', 0), ('sources', '3;3;3;'), ('volume', 63)):
        ok, err = start(key, value)
        assert ok, (key, value, err)
    for key, value in (('night', 'yes'), ('night', '1 # dim'), ('night', 2),
                       ('night', ''), ('speed', '10 km/h'), ('speed', -1),
                       ('speed', 'nan'), ('ignition', 16), ('ignition', 'on'),
                       ('sources', '0;x;0'), ('sources', '0;0;0;0'),
                       ('sources', '256;0;0'), ('rds', 'yes'), ('volume', 64),
                       ('fm', '87.7; 107.9'), ('am', '530; 1710; ten')):
        ok, err = start(key, value)
        assert not ok and key in err, (key, value, err)


def t_vip_night(vm):
    """With its lights on the vehicle says so, in both messages."""
    vip_start(vm)
    got = vip_ask(vm, 2, turns=16)
    assert [d for m, d in got if m == 0xe0] == [b'\0'], got
    got = vip_ask(vm, 0x1d5, b'\x18\1')
    assert got == [(0x118, bytes((31, 0, 0, 1, 0, 1, 0, 0, 0, 5, 0)))], got


t_vip_night.unit = {'night': 1}


def t_vip_no_vehicle(vm):
    """Without a vehicle the VIP makes none up, but goes on sending."""
    vip_start(vm)
    assert vip_ask(vm, 2, turns=16) == [
        (2, b''), (0x44, b'\1\0'), (0xc0, bytes((1, 1, 1, 0, 1, 1, 1, 1))),
        (0xe2, b'\0')]
    assert vip_ask(vm, 0x46) == [(0x41, b'\2\0')]
    assert vip_ask(vm, 0x1d5, b'\x18\1') == []
    got = vip_ask(vm, 0x144, b'\1', 100)
    assert 18 <= len([m for m, d in got if m == 0x175]) <= 21, got
    want = [(0x144, b'\1')] + vip_settings('ff')
    got = [x for x in got if x[0] != 0x175]
    assert got[:len(want)] == want, got
    assert not {m for m, d in got} & {0x41, 0xe0, 0x100, 0x118}, got


def t_display_messages(vm):
    """Registers of the two link chips, up to 255 in one message, around the
    end; messages to nobody, broken off or with a wrong sum get no answer.
    A guard: it passes on the earlier versions of the machine too."""
    rnd = random.Random(3)
    vm.w(UART1 + 0x80, 1)
    vm.w(UART1 + 0x84, 0x6007)

    def ask(data, want):
        for b in data:
            vm.w(UART1 + 0x40, b)
        got, quiet = b'', 0
        while quiet < 3:
            c = vm.r(UART1)
            if c & 0x8000:
                got, quiet = got + bytes([c & 255]), 0
            else:
                vm.run(2, 1)
                quiet += 1
        assert got == want, (data[:8].hex(), got[:8].hex(), len(got), len(want))
    chips = {0x80: {}, 0x90: {}}
    for i in range(24):
        chip, reg = rnd.choice((0x80, 0x90)), rnd.randrange(256)
        n = rnd.choice((1, 2, 253, 254, 255))
        data = rnd.randbytes(n)
        ask(bytes([0x79, chip, reg, n]) + data, b'\xc3')
        for k, b in enumerate(data):
            r = (reg + k) % 256         # the link stays locked
            chips[chip][r] = b | (0x80 if chip == 0x90 and r == 4 else 0)
        first = rnd.choice(sorted(chips[chip]))
        n = next(k for k in range(1, 256)
                 if k == 255 or (first + k) % 256 not in chips[chip])
        ask(bytes([0x79, chip | 1, first, n]), b'\xc3' + bytes(
            chips[chip][(first + k) % 256] for k in range(n)))

    def unit(*command):
        f = bytes([0x79, 4, 0, 6, 1, 1, *command])
        return f + bytes([sum(f) & 255])
    f = bytes([0x79, 2, 0, 12, 2, 2, 2, 0, 0, 0, 0, 0, 0, 0, 70, 90])
    ask(unit(1, 2, 0, 0), bytes([0x79, 2, 0, 12, 2, 1, 2]) + bytes(9) +
        bytes([0x79 + 2 + 12 + 2 + 1 + 2]))
    ask(unit(2, 0, 70, 90), f + bytes([sum(f) & 255]))      # brightness
    ask(unit(0, 0, 0, 0)[:-1] + b'\0', b'')
    assert vm.logged('display: bad message') == 1
    ask(b'\x79\x42\x00\x00', b'')
    assert vm.logged('display: nobody at address 0x42') == 1
    ask(b'\x79\x80\x00\xff\x01', b'')     # the rest never comes
    vm.run(30, 1)
    ask(unit(2, 0, 70, 90), f + bytes([sum(f) & 255]))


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


def sd_start(vm):
    """The card is selected and wants data."""
    for n, arg in (0, 0), (1, 0x40ff8000), (2, 0), (3, 1 << 16), (7, 1 << 16):
        sd_command(vm, n, arg, {0: 0, 1: 2, 2: 9}.get(n, 0x1a))


def t_emmc_erase_all(vm):
    sd_start(vm)
    vm.put(RAM, bytes(range(256)) * 2)
    sd_command(vm, 35, 0)
    sd_command(vm, 36, (4 << 30) // 512 - 1)
    sd_command(vm, 38, 0)
    sd_command(vm, 13, 1 << 16)
    status = vm.r(USDHC3 + 0x10)
    assert status >> 9 & 15 == 4 and not status >> 16, f'card status {status:#x}'


t_emmc_erase_all.emmc = True


def t_sdhc_adma_ring(vm):
    """A descriptor that points to itself, one in a ring with a piece of
    memory, and an ordinary transfer after both.
    A guard: it passes on the earlier versions of the machine too."""
    a, data, to = RAM + 0x1000, RAM + 0x10000, RAM + 0x20000
    blocks = random.Random(9).randbytes(8 * 512)
    sd_start(vm)
    vm.put(data, blocks)
    vm.w(USDHC3 + 0x34, 0xffffffff)
    vm.w(USDHC3 + 0x28, 2 << 8 | 0x20)

    def transfer(n, count, read, *table):
        vm.words(a, *table)
        vm.w(USDHC3 + 0x30, 0xffffffff)
        vm.w(USDHC3 + 0x58, a)
        vm.w(USDHC3 + 4, count << 16 | 512)
        vm.w(USDHC3 + 0x48, 0x27 | read << 4)
        vm.w(USDHC3 + 0x2c, 7)
        vm.w(USDHC3 + 8, 0)
        vm.w(USDHC3 + 0xc, n << 24 | 0x3a << 16)
        vm.run()
        return vm.r(USDHC3 + 0x30) & 0xffff0002     # errors, complete

    def back():
        vm.put(to, bytes(len(blocks)))
        assert transfer(18, 8, 1, 4096 << 16 | 0x23, to) == 2
        return vm.get(to, len(blocks))
    assert transfer(25, 8, 0, 4096 << 16 | 0x23, data) == 2
    assert back() == blocks
    assert transfer(18, 8, 1, 0x31, a) == 0, 'the ring has an end'
    vm.w(USDHC3 + 0x2c, 1 << 24 | 7)        # reset of the controller
    vm.run()
    sd_command(vm, 12, 0, 0xda)
    vm.w(USDHC3 + 0x34, 0xffffffff)
    vm.w(USDHC3 + 0x28, 2 << 8 | 0x20)
    vm.put(to, bytes(1024))
    # every block to the same place: the last one is left
    assert transfer(18, 8, 1, 512 << 16 | 0x21, to, 0x31, a) == 2
    assert vm.get(to, 1024) == blocks[-512:] + bytes(512)
    assert back() == blocks


t_sdhc_adma_ring.emmc = True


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
        g.state(0x125c, 0x20cccc)
        if rnd.random() < .7:           # one that is drawn, small and blended
            g.state(0x12d4, 0)
            g.state(0x1298, 0, 64 | 64 << 16, 0, 0, 0, 40 | 40 << 16)
            g.state(0x1294, rnd.randrange(3))
        g.state(0x1298, *(some() for _ in range(6)))
        g.state(0x1294, rnd.randrange(3))
    g.go()
    vm.run()
    g.reset()


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    build = os.environ.get('MAZDA_BUILD') or os.path.join(
        os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'), 'mazda-cmu')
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
        if hasattr(test, 'nand'):
            chip = tempfile.NamedTemporaryFile(dir=opts.work, suffix='.nand')
            chip.truncate(2048 * NAND_BLOCK)
            extra += ['-drive', f'if=mtd,index=1,format=raw,file={chip.name}']
        if hasattr(test, 'wav'):
            wav = tempfile.NamedTemporaryFile(dir=opts.work)
            extra += ['-global', f'tlv320aic310x.capture={wav.name}']
        if hasattr(test, 'unit'):
            here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
            path = here + '/unit-us.ini'
            if test.unit is not True:
                with open(path) as f:
                    text = f.read()
                for key, value in test.unit.items():
                    text = re.sub(f'(?m)^{key} = .*$', f'{key} = {value}', text)
                unit = tempfile.NamedTemporaryFile('w', dir=opts.work)
                unit.write(text)
                unit.flush()
                path = unit.name
            extra += ['-global', f'cmu-vip.unit={path}']
        vm = VM(opts, *extra)
        vm.nand = chip.name if hasattr(test, 'nand') else None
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
