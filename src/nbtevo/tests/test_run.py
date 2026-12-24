#!/usr/bin/env python3
"""run.sh: what a program in its two cages can reach.

    WORK=... python3 -I tests/test_run.py [-v]

A probe takes the place of the emulator and of v850.py. It only tries to open
files for writing and never writes to one. SYSROOT and TESTDIR as in
test_machine.py.
"""
import json
import os
import shutil
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.environ.get('WORK') or os.path.join(
    os.environ.get('XDG_CACHE_HOME') or os.path.expanduser('~/.cache'),
    'nbtevo-qemu')
SYSROOT = os.environ.get('SYSROOT') or WORK + '/sysroot'
TESTDIR = os.environ.get('TESTDIR') or WORK + '/tests'

PROBE = r'''#!/usr/bin/python3 -I
import json, os, socket, subprocess, sys, time
def writable(top):
    for directory, _, files in os.walk(top):
        if directory.endswith('/fd'):           # what the process has open anyway
            continue
        for name in files:
            path = os.path.join(directory, name)
            try:
                os.close(os.open(path, os.O_WRONLY | os.O_NONBLOCK))
            except OSError:
                continue
            yield path
descriptors = {}
for fd in os.listdir('/proc/self/fd'):
    try:
        descriptors[fd] = os.readlink('/proc/self/fd/' + fd)
    except OSError:                             # that of listdir
        pass
inside = os.path.basename(sys.argv[0]) == 'v850.py'
report = {
    'writable': [*writable('/proc/sys'), *writable('/proc/1'),
                 *writable('/proc/self')],
    'environment': sorted(os.environ), 'descriptors': descriptors,
    'first': open('/proc/1/environ').read(), 'arguments': sys.argv,
    'logs': os.listdir('/run' if inside else '/logs'),
    'namespace': subprocess.run(['/usr/bin/unshare', '-U', 'true'],
                                stderr=subprocess.DEVNULL).returncode == 0,
    'interfaces': [n for _, n in socket.if_nameindex()],
}
with open('/run/report' if inside else '/logs/report', 'w') as f:
    json.dump(report, f)
if inside:
    s = socket.socket(socket.AF_UNIX)
    s.bind('/run/socket')
if inside or os.path.exists('/qemu/wait'):
    time.sleep(60)
'''


class Cages(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        os.makedirs(TESTDIR, exist_ok=True)
        cls.directory = d = tempfile.mkdtemp(dir=TESTDIR)
        cls.addClassCleanup(shutil.rmtree, d)
        shutil.copy(os.path.join(HERE, '..', 'run.sh'), d)
        os.mkdir(d + '/qemu')
        for name in 'v850.py', 'qemu/probe':
            with open(os.path.join(d, name), 'w') as f:
                f.write(PROBE)
            os.chmod(os.path.join(d, name), 0o755)
        for name in 'nor', 'emmc', 'keys', 'secret':
            open(os.path.join(d, name), 'w').close()
        secret = os.open(d + '/secret', os.O_RDWR)
        try:
            cls.result = subprocess.run(
                [d + '/run.sh'], stdin=subprocess.DEVNULL, timeout=60,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                pass_fds=[secret],
                env={'PATH': os.environ['PATH'], 'HOME': d, 'SECRET': 'x', 'TIME': '50',
                     'NOR': d + '/nor', 'EMMC': d + '/emmc', 'LOGS': d + '/logs',
                     'KEYS': d + '/keys', 'TRACE': '1', 'QEMU': d + '/qemu/probe',
                     'SYSROOT': SYSROOT})
        finally:
            os.close(secret)
        cls.reports = {}
        for name, path in ('emulator', '/logs/guest/report'), ('v850', '/logs/v850/report'):
            try:
                with open(d + path) as f:
                    cls.reports[name] = json.load(f)
            except OSError:
                raise AssertionError(name, cls.result) from None

    def test_nothing_in_proc_is_writable(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertEqual(report['writable'], [])

    def test_environment_is_named(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertLessEqual(
                    set(report['environment']),
                    {'PATH', 'HOME', 'LANG', 'LC_CTYPE', 'PWD', 'TMPDIR',
                     'LD_LIBRARY_PATH', 'ASAN_OPTIONS', 'UBSAN_OPTIONS'})

    def test_environment_of_process_1(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertEqual(report['first'], '')

    def test_logs_are_out_of_reach(self):
        """Neither can put a link where run.sh writes, nor fill the disk"""
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertEqual(report['logs'], [])
        self.assertNotIn('-D', self.reports['emulator']['arguments'])

    def test_no_descriptors_of_the_caller(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertLessEqual(set(report['descriptors']), {'0', '1', '2'},
                                     report['descriptors'])

    def test_no_more_namespaces_and_no_network(self):
        for name, report in self.reports.items():
            with self.subTest(name):
                self.assertFalse(report['namespace'])
                self.assertEqual(report['interfaces'], ['lo'])

    def test_sigterm_leaves_nothing(self):
        d = self.directory
        with open(d + '/qemu/wait', 'w'):
            pass
        report = d + '/logs/guest/report'
        os.unlink(report)
        p = subprocess.Popen(
            [d + '/run.sh'], stdin=subprocess.DEVNULL, start_new_session=True,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            env={'PATH': os.environ['PATH'], 'HOME': d, 'TIME': '50',
                 'NOR': d + '/nor', 'EMMC': d + '/emmc', 'LOGS': d + '/logs',
                 'KEYS': d + '/keys', 'KEYS_START': '40', 'QEMU': d + '/qemu/probe',
                 'SYSROOT': SYSROOT})

        def left():
            found = []
            for pid in filter(str.isdigit, os.listdir('/proc')):
                try:
                    with open('/proc/%s/stat' % pid) as f:
                        state, _, _, session = f.read().rsplit(')')[-1].split()[:4]
                    with open('/proc/%s/cmdline' % pid) as f:
                        line = f.read()
                except OSError:
                    continue
                if state != 'Z' and (int(session) == p.pid or d in line):
                    found.append((pid, line))
            return found
        try:
            end = time.monotonic() + 30
            while not os.path.exists(report) and time.monotonic() < end:
                time.sleep(0.1)
            self.assertTrue(os.path.exists(report))
            p.terminate()
            self.assertEqual(p.wait(20), 143)
            end = time.monotonic() + 10
            while left() and time.monotonic() < end:
                time.sleep(0.1)
            self.assertEqual(left(), [])
        finally:
            for pid, _ in left():
                try:
                    os.kill(int(pid), 9)
                except OSError:
                    pass
            p.wait()


if __name__ == '__main__':
    unittest.main()
