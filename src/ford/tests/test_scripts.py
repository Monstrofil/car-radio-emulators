#!/usr/bin/env python3
"""run.sh and mkemmc.py, without an emulator and without firmware.

    python3 -I tests/test_scripts.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

FORD = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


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


class Run(Case):
    def run_with(self, script, **variables):
        """run.sh with a shell script in the emulator's place"""
        qemu = self.path('qemu', b'#!/bin/sh\n' + script)
        os.chmod(qemu, 0o755)
        self.path('emmc.img', b'')
        environment = dict(
            PATH=os.environ['PATH'], HOME=self.directory, QEMU=qemu,
            EMMC=self.path('emmc.img'), STATE='', LOGS=self.path('logs'))
        environment.update(variables)
        return subprocess.run(
            [FORD + '/run.sh'], env=environment, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, timeout=60, check=True).stdout.decode()

    def test_commas(self):
        output = self.run_with(b'printf "%s\\n" "$@"\n',
                               AUDIO=self.path('sound'), DISPLAY_MODE='none',
                               VEHICLE=self.path('a.conf'))
        twice = self.directory.replace(',', ',,')
        for text in ('file=%s/emmc.img,snapshot=on' % twice,
                     'vehicle=%s/a.conf,audio-capture=%s/sound' % (twice,
                                                                   twice),
                     'unix:%s/logs/monitor.sock,server=on' % twice):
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
