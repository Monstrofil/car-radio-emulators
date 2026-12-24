# SPDX-License-Identifier: GPL-2.0-or-later
"""The tuners and the file with the stations"""
import os, shutil, struct, tempfile, threading, time, unittest
from cmc import *

BANK, TUNER_PIN, I2C1 = GPIO[2], 1 << 27, 0x48070000


class Tuner(Test):
    def transfer(self, m, control, count):
        m.write(I2C1 + 0x24, 0x8000, 2)
        m.write(I2C1 + 0x08, 0xFFFF, 2)
        m.write(I2C1 + 0x2C, 0x62, 2)
        m.write(I2C1 + 0x18, count, 2)
        m.write(I2C1 + 0x24, control, 2)

    def send(self, m, *command):
        self.transfer(m, 0x8603, len(command))
        for b in command:
            m.write(I2C1 + 0x1C, b, 2)

    def answer(self, m, count):
        self.transfer(m, 0x8403, count)
        return [m.read(I2C1 + 0x1C, 2) for _ in range(count)]

    def test_reload(self):
        """The file changes again while a station's sound is loaded for the question about the reception. The answer
        belongs to one state of the file; it was put together from a station that was freed meanwhile."""
        folder = tempfile.mkdtemp(prefix="cmc-test-")
        self.addCleanup(shutil.rmtree, folder)
        air, sound = os.path.join(folder, "air.ini"), os.path.join(folder, "sound.wav")
        changes = 0

        def stations(level, multipath, audio=""):
            nonlocal changes
            changes += 1
            with open(air + ".new", "w") as f:
                f.write("[one]\nband = fm\nfreq = 100.0\nlevel = %d\nmultipath = %d\n%s" % (level, multipath, audio))
            os.utime(air + ".new", (changes * 10,) * 2)
            os.rename(air + ".new", air)

        def reception():
            self.send(m, 0x32, 0)
            time.sleep(.05)
            answer = self.answer(m, 17)
            return answer[0], answer[6], answer[11]

        stations(40, 11)
        m = self.machine("-global", "si476x.air=" + air, accel="tcg")
        m.write(BANK + 0x3C, 0)
        m.write(BANK + 0x34, 0xFFFFFFFF & ~TUNER_PIN)
        m.write(BANK + 0x94, TUNER_PIN)
        self.send(m, 0x01, 0, 0, 0, 0x11, 0)                    # FM, 37.209 MHz
        time.sleep(.3)
        self.send(m, 0x30, 0, *struct.pack(">H", 10000))
        time.sleep(.3)
        self.assertEqual(reception(), (0x81, 40, 11))

        def feed():
            with open(sound, "wb") as f:                        # goes on when QEMU opens it
                time.sleep(1.3)                                 # the file is looked at once in a second
                stations(60, 33)
                f.write(b"RIFF....WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 48000, 96000, 2, 16) + b"data" + bytes(100))
        os.mkfifo(sound)
        thread = threading.Thread(target=feed, daemon=True)
        thread.start()
        stations(50, 22, "audio = sound.wav\n")
        time.sleep(1.1)
        self.assertEqual(reception(), (0x81, 50, 22))
        thread.join(5)
        self.assertFalse(thread.is_alive())
        time.sleep(1.1)
        self.assertEqual(reception(), (0x81, 60, 33))


if __name__ == "__main__":
    unittest.main()
