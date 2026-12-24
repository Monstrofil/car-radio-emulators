#!/usr/bin/env python3
"""run.sh and mkemmc.py, without an emulator and without firmware.

    python3 -I tests/test_scripts.py

The cage needs bwrap, from SYSROOT or build_qemu.sh's sysroot or the host.
"""
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

FORD = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SYSROOT = os.environ.get('SYSROOT') or os.path.join(
    os.environ.get('WORK') or os.path.join(
        os.environ.get('XDG_CACHE_HOME') or
        os.path.expanduser('~/.cache'), 'sync3-qemu'), 'sysroot')


class Case(unittest.TestCase):
    def setUp(self):
        # a comma and a space: both mean something to somebody on the way
        self.directory = tempfile.mkdtemp(prefix='sync3, test-')
        self.addCleanup(shutil.rmtree, self.directory)

    def path(self, name, data=None):
        path = os.path.join(self.directory, name)
        if data is not None:
            with open(path, 'wb') as f:
                f.write(data)
        return path


@unittest.skipUnless(os.path.exists(SYSROOT + '/usr/bin/bwrap') or
                     shutil.which('bwrap'), 'no bwrap')
class Run(Case):
    def start(self, script, arguments=(), **variables):
        """run.sh with a shell script in the emulator's place"""
        qemu = self.path('qemu', b'#!/bin/sh\n' + script)
        os.chmod(qemu, 0o755)
        self.path('emmc.img', b'image')
        environment = dict(
            PATH=os.environ['PATH'], HOME=self.directory, QEMU=qemu,
            EMMC=self.path('emmc.img'), STATE='', LOGS=self.path('logs'),
            SYSROOT=SYSROOT)
        environment.update(variables)
        return subprocess.Popen(
            [FORD + '/run.sh', *arguments], env=environment,
            cwd=self.directory, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)

    def run_with(self, script, arguments=(), code=0, **variables):
        process = self.start(script, arguments, **variables)
        output = process.communicate(timeout=60)[0].decode()
        self.assertEqual(process.returncode, code, output)
        return output

    # ---- the cage ----

    def test_environment(self):
        output = self.run_with(b'env', SECRET='x', LANG='C', DISPLAY=':77',
                               DISPLAY_MODE='none', SGX_VULKAN_FAULT='x')
        names = set(re.findall(r'^([A-Z_0-9]+)=', output, re.M))
        self.assertLessEqual(names, {'HOME', 'PATH', 'TMPDIR', 'LANG', 'PWD',
                                     'LD_LIBRARY_PATH', 'SHLVL', '_', 'OLDPWD'})
        self.assertIn('HOME=/tmp\n', output)

    def test_environment_of_the_others(self):
        """/proc shows also that of process 1"""
        output = self.run_with(b'''
for f in /proc/[0-9]*/environ; do echo "$f"; tr '\\0' '\\n' < "$f"; done
''', SECRET='canary')
        self.assertIn('/proc/1/environ', output)
        self.assertIn('HOME=/tmp\n', output)
        self.assertNotIn('canary', output)

    def test_environment_of_the_build(self):
        """the same for the cage of build_qemu.sh, taken out of the script"""
        with open(FORD + '/build_qemu.sh') as f:
            cage = re.search(r'^sandbox\(\) \{.*?^\}', f.read(), re.M | re.S)
        os.mkdir(self.path('tree'))
        bwrap = SYSROOT if os.path.exists(SYSROOT + '/usr/bin/bwrap') else '/'
        output = subprocess.run(
            ['sh', '-c', cage.group() + '''
sandbox sh -c 'for f in /proc/[0-9]*/environ; do echo "$f"; cat "$f"; done' '''],
            env=dict(PATH=os.environ['PATH'], SECRET='canary', root=bwrap,
                     tree=self.path('tree'), libs='/usr/lib', build='.'),
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
            check=False).stdout.decode()
        self.assertIn('/proc/1/environ', output)
        self.assertIn('HOME=/tmp', output)
        self.assertNotIn('canary', output)

    def test_kernel_settings(self):
        """uid 0 of the host is uid 0 for /proc/sys; opened, never written"""
        output = self.run_with(b'''
for f in /proc/sys/kernel/core_pattern /proc/sysrq-trigger /proc/self/oom_score_adj
do (exec 3>>$f) 2>/dev/null && echo "open $f"; done
grep -E 'Cap(Eff|Prm|Bnd|Amb)|NoNewPrivs' /proc/self/status
unshare -U true 2>/dev/null && echo "open namespaces"
echo end
''')
        self.assertIn('end', output)
        self.assertNotIn('open', output)
        self.assertEqual(re.findall(r'Cap\w+:\t(\w+)', output), ['0' * 16] * 4)
        self.assertIn('NoNewPrivs:\t1', output)

    def test_network(self):
        listener = socket.socket()
        self.addCleanup(listener.close)
        listener.bind(('127.0.0.1', 0))
        listener.listen(1)
        output = self.run_with(b'''
sed -n 's/^ *\\([^ ]*\\):.*/interface \\1/p' /proc/net/dev
python3 -I -c 'import socket, sys
try: socket.create_connection(("127.0.0.1", %d), 5); print("connected")
except OSError: print("refused")'
''' % listener.getsockname()[1])
        self.assertEqual(re.findall('interface (.*)', output), ['lo'])
        self.assertIn('refused', output)

    def test_files(self):
        """only those that it needs, and only the logs and overlay to write"""
        self.path('secret', b'')
        self.path('stick', b'usb')
        self.path('state', b'')
        script = b'''
ls "$OLDPWD" . | sort
cat stick
for f in emmc.img stick qemu state logs/new logs/console.log logs/cage/new; do
    (exec 3>>$f) 2>/dev/null && echo "writes $f"
done
ls /etc /home /root 2>/dev/null | grep -E "passwd|shadow" && echo open
[ "$(ls -d /proc/[0-9]* | wc -l)" -lt 9 ] && echo alone
'''
        output = self.run_with(script, FILES='stick', STATE=self.path('state'))
        self.assertNotIn('secret', output)
        self.assertNotIn('open', output)
        self.assertIn('usb', output)
        self.assertIn('alone', output)
        self.assertEqual(re.findall('writes (.*)', output),
                         ['state', 'logs/cage/new'])

    def test_descriptors(self):
        """the logs, and none that the caller left open"""
        end, other = os.pipe()
        self.addCleanup(os.close, end)
        self.addCleanup(os.close, other)
        os.set_inheritable(other, True)
        qemu = self.path('qemu', b'#!/bin/sh\nreadlink /proc/$$/fd/*\n')
        os.chmod(qemu, 0o755)
        output = subprocess.run(
            [FORD + '/run.sh'], stdout=subprocess.PIPE, pass_fds=[other],
            stderr=subprocess.STDOUT, timeout=60, check=False,
            env=dict(PATH=os.environ['PATH'], HOME=self.directory, QEMU=qemu,
                     EMMC=self.path('emmc.img', b''), STATE='', TRACE='1',
                     LOGS=self.path('logs'), SYSROOT=SYSROOT)).stdout.decode()
        self.assertNotIn(os.readlink('/proc/self/fd/%d' % other), output)
        # standard output and error are one pipe here, the logs seven
        self.assertEqual(len(re.findall('pipe:', output)), 9, output)

    def test_link_in_the_logs(self):
        """put there by an emulator that was taken over, or before"""
        target = self.path('precious', b'mine')
        script = b'''
sleep 0.3; rm -f logs/console.log; ln -s "$PWD/precious" logs/console.log; :'''
        self.run_with(script)
        self.assertFalse(os.path.islink(self.path('logs/console.log')))
        os.remove(self.path('logs/console.log'))
        os.symlink(target, self.path('logs/console.log'))
        self.run_with(b'sleep 0.5')
        with open(target, 'rb') as f:
            self.assertEqual(f.read(), b'mine')
        os.rmdir(self.path('logs/cage'))
        os.symlink(self.directory, self.path('logs/cage'))
        self.assertIn('is a link', self.run_with(b'', code=1))

    def test_signal(self):
        """goes on to the emulator, which ends as it wants"""
        for number in signal.SIGTERM, signal.SIGINT:
            # not in the shell: that never gets back a signal once ignored
            process = self.start(b'''exec python3 -I -c '
import signal, sys, time
def end(*_): time.sleep(0.3); print("written", flush=True); sys.exit(5)
signal.signal(signal.SIGTERM, end)
print("ready", flush=True)
while True: time.sleep(0.05)'
''')
            for line in process.stdout:
                if line == b'ready\n':
                    break
            time.sleep(0.2)
            process.send_signal(number)
            self.assertIn(b'written', process.communicate(timeout=30)[0])
            self.assertEqual(process.returncode, 5)

    def test_refused(self):
        self.path('other', b'')
        for variables in (dict(AUDIO=self.path('sound')),   # not only sound
                          dict(FILES='nothing'),
                          dict(DISPLAY='host:0', DISPLAY_MODE='sdl')):
            self.assertIn('run.sh: ', self.run_with(b'echo started', code=1,
                                                    **variables))

    def test_without(self):
        output = self.run_with(b'echo "home $HOME"', CAGE='0')
        self.assertIn('home ' + self.directory, output)
        self.assertIn('CAGE=0', output)

    # ---- the rest ----

    def test_commas(self):
        self.path('a.conf', b'')
        output = self.run_with(b'printf "%s\\n" "$@"\n',
                               AUDIO=self.path('wav/sound'),
                               DISPLAY_MODE='none', VEHICLE=self.path('a.conf'))
        twice = self.directory.replace(',', ',,')
        for text in ('file=%s/emmc.img,snapshot=on' % twice,
                     'vehicle=%s/a.conf,audio-capture=%s/wav/sound' % (twice,
                                                                       twice),
                     'unix:%s/logs/cage/monitor.sock,server=on' % twice):
            self.assertIn(text, output)

    def test_logs_end(self):
        # the first -serial gets more than the limit, the second a line
        self.run_with(b'''
while [ "$1" != -serial ]; do shift; done
head -c 300000 /dev/zero > "${2#file:}"
echo text > "${4#file:}"
''', LOG_MAX='100000')
        for name, size in ('console.log', 100000), ('uart1.log', 5):
            path = self.path('logs/' + name)
            for _ in range(100):        # the writers may end after run.sh
                if os.path.exists(path) and os.path.getsize(path) >= size:
                    break
                subprocess.run(['sleep', '0.05'], check=True)
            self.assertEqual(os.path.getsize(path), size)


class MakeImage(Case):
    def make(self, *arguments):
        return subprocess.run(
            [sys.executable, '-I', FORD + '/mkemmc.py', self.directory,
             self.path('out.img'), *arguments], stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, timeout=60, check=False)

    def test_size(self):
        for size in '0', '-8', '3', '12':
            result = self.make('--size', size)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b'power of two', result.stdout)

    def test_nothing_is_left(self):
        """an apps.img that ends too early, as from a broken archive"""
        self.path('MLO', bytes(0x14) + b'CHSETTINGS' + bytes(482))
        self.path('QNX-IFS', bytes(8) + struct.pack('<I', 0x00ff7eeb) +
                  bytes(500))
        self.path('apps.img', bytes(1 << 20))
        self.assertEqual(self.make('--size', '4').returncode, 0)
        self.assertTrue(os.path.exists(self.path('out.img')))
        os.unlink(self.path('out.img'))
        os.unlink(self.path('MLO'))
        self.path('MLO', bytes(0x14) + b'CHSETTINGS' + bytes(482))
        # a directory in the place of the result: the last step fails
        os.mkdir(self.path('out.img'))
        self.assertNotEqual(self.make('--size', '4').returncode, 0)
        self.assertFalse(os.path.exists(self.path('out.img.part')))


if __name__ == '__main__':
    unittest.main()
