# SPDX-License-Identifier: GPL-2.0-or-later
"""Display controller: alpha blending and the order of the layers. TRM chapter 7"""
import unittest
from cmc import *

CONTROL, CONFIG, BACKGROUND, GLOBAL_ALPHA, SIZE_LCD = 0x40, 0x44, 0x4C, 0x74, 0x7C
W, H, GO, BLENDER = 64, 32, 1 << 5, 1 << 18
RGB24, ARGB32, PREMULTIPLIED = 8 << 1 | 1, 12 << 1 | 1, 1 << 28


class Display(Test):
    def setUp(self):
        self.m = self.machine()
        self.set(SIZE_LCD, (H - 1) << 16 | W - 1)
        self.set(BACKGROUND, 0x102030)

    def set(self, register, value):
        self.m.write(DISPC + register, value)

    def layer(self, n, colour, attributes):
        """0 is the graphics layer, 1 and 2 are the video layers"""
        memory = RAM + 0x10000 * n
        self.m.words(memory, *[colour] * (W * H))
        size = (H - 1) << 16 | W - 1
        base = 0xBC + 0x90 * (n - 1)
        values = {0x80: memory, 0x8C: size, 0xAC: 1, 0xB0: 1, 0xA0: attributes} if not n else \
                 {base: memory, base + 0xC: size, base + 0x28: size, base + 0x1C: 1, base + 0x20: 1, base + 0x10: attributes}
        for register, value in values.items():
            self.set(register, value)

    def pixel(self, go=True):
        self.set(CONTROL, 1 | (GO if go else 0))
        self.m.step(20000000)
        self.m.hmp("screendump %s" % self.m.path("s.ppm"))
        with open(self.m.path("s.ppm"), "rb") as f:
            data = f.read()
        self.assertTrue(data.startswith(b"P6\n%d %d\n" % (W, H)), data[:15])
        return int.from_bytes(data[-3:], "big")

    def test_global_alpha(self):
        """0 after reset, and 0 is transparent"""
        self.assertEqual(self.m.read(DISPC + GLOBAL_ALPHA), 0)
        self.layer(0, 0xFF00FF00, ARGB32)
        self.set(CONFIG, BLENDER)
        self.assertEqual(self.pixel(), 0x102030)
        self.set(GLOBAL_ALPHA, 0xFF)
        self.assertEqual(self.pixel(), 0x00FF00)
        self.set(GLOBAL_ALPHA, 0)
        self.set(CONFIG, 0)                             # without the blender the register means nothing
        self.assertEqual(self.pixel(), 0x00FF00)

    def test_premultiplied(self):
        """Colours that already contain their alpha are not multiplied again, figure 7-82"""
        self.set(CONFIG, BLENDER)
        self.set(GLOBAL_ALPHA, 0xFF)
        self.set(BACKGROUND, 0)
        self.layer(0, 0x80800000, ARGB32)
        plain = self.pixel() >> 16
        self.layer(0, 0x80800000, ARGB32 | PREMULTIPLIED)
        self.assertLessEqual(abs(plain - 0x40), 1)
        self.assertLessEqual(abs((self.pixel() >> 16) - 0x80), 1)

    def test_order(self):
        """The graphics are below the video layers, with the alpha blender above them"""
        self.set(GLOBAL_ALPHA, 0x00FF00FF)
        self.layer(0, 0xFF0000FF, ARGB32)
        self.layer(1, 0x00FF00, RGB24)
        self.assertEqual(self.pixel(), 0x00FF00)
        self.set(CONFIG, BLENDER)
        self.assertEqual(self.pixel(), 0x0000FF)

    def test_enable(self):
        """Enabling the panel takes the shadow registers over; later changes wait for GOLCD"""
        self.layer(0, 0x00FF00, RGB24)
        self.assertEqual(self.pixel(go=False), 0x00FF00)
        self.set(0xA0, 0)
        self.assertEqual(self.pixel(go=False), 0x00FF00)
        self.assertEqual(self.pixel(), 0x102030)

    def test_frame_rate(self):
        """Pixel clock and blanking make the frame; the line number follows the time"""
        self.set(CONFIG, 0)
        for register, value in ((CM + 0xD44, 384 << 8), (CM + 0xE40, 16), (PRM + 0x1270, 0x180)):
            self.m.write(register, value)                       # 13 MHz / 6.5 * 384 / 16 = 48 MHz
        self.set(0x70, 1 << 16 | 48)                            # 1 MHz, a line of 100 pixels, 40 lines: 4 ms
        self.set(0x64, 9 << 20 | 9 << 8 | 15)
        self.set(0x68, 2 << 20 | 2 << 8 | 3)
        self.set(CONTROL, 1)
        self.set(0x18, 2)
        seen = []
        for _ in range(400):                                    # 20 ms in steps of half a line
            self.m.step(50000)
            seen.append(self.m.read(DISPC + 0x5C))
            if self.m.read(DISPC + 0x18) & 2:
                self.set(0x18, 2)
                seen.append("v")
        frames = [i for i, x in enumerate(seen) if x == "v"]
        self.assertEqual(len(frames), 5)
        self.assertEqual({b - a for a, b in zip(frames, frames[1:])}, {81})
        frame = seen[frames[0] + 1:frames[1]]
        self.assertEqual(sorted(set(frame)), list(range(H)))
        self.assertGreater(frame.count(H - 1), 10)              # it stands still in the blanking

    def test_line_interrupt(self):
        """PROGRAMMEDLINENUMBER comes once a frame, at the start of its line; the firmware's display driver waits for it"""
        for register, value in ((CM + 0xD44, 384 << 8), (CM + 0xE40, 16), (PRM + 0x1270, 0x180)):
            self.m.write(register, value)
        self.set(0x70, 1 << 16 | 48)                            # as in test_frame_rate
        self.set(0x64, 9 << 20 | 9 << 8 | 15)
        self.set(0x68, 2 << 20 | 2 << 8 | 3)
        for line, expected in ((H - 1, 5), (3, 5), (H, 0)):
            self.set(CONTROL, 0)
            self.set(0x60, line)
            self.set(CONTROL, 1)
            self.set(0x18, 0x20)
            seen = []
            for _ in range(400):
                self.m.step(50000)
                if self.m.read(DISPC + 0x18) & 0x20:
                    self.set(0x18, 0x20)
                    seen.append(self.m.read(DISPC + 0x5C))
            self.assertEqual(seen, [line] * expected)


if __name__ == "__main__":
    unittest.main()
