# SPDX-License-Identifier: GPL-2.0-or-later
"""The transfer commands of the SGX model. The pixel programs are made up here, from the formats in gpu/usse/table.h"""
import os, random, re, struct, time, unittest
from cmc import *

with open(os.path.join(HERE, "../gpu/usse/table.h")) as f:
    FORMATS = dict(re.findall(r'^X\((\w+), +"([^"]{64})"', f.read(), re.M))

DIRECTORY, TABLE, MEMORY = 0x80100000, 0x80101000, 0x80400000     # GPU address v is MEMORY + v below 8 MiB
CONTROL, HOST, CTL, CCB, CONTEXT, POINTERS, CODE, EVENT, VERTEX, PDS = (i * 0x1000 for i in range(1, 11))
PROGRAM, RING, TARGET, SYNC, PALETTE, PICTURE = 0x10000, 0x20000, 0x400000, 0x40000, 0x50000, 0x100000
TEMP, OUTPUT, PRIMARY, CONSTANT = range(4)              # banks of registers
COLOUR = 0x12345678


def instruction(format, **fields):
    """The two words of an instruction, by the letters of its format"""
    value = 0
    for i, letter in enumerate(reversed(FORMATS[format])):
        if letter in fields:
            value |= (fields[letter] & 1) << i
            fields[letter] >>= 1
        elif letter == "1":
            value |= 1 << i
    assert not any(fields.values()), (format, fields)
    return [value & 0xFFFFFFFF, value >> 32]


def immediate(v, end=0):
    """into the first temporary register, or as the last instruction into the output"""
    return instruction("LIMM", v=v & 0x1FFFFF, m=v >> 21 & 31, i=v >> 26, e=end, t=OUTPUT if end else TEMP)


def bitwise(op, to, a, b, end=0, invert=0):
    """op: "and", "or", "xor"; to, a, b: (bank, number); invert: b"""
    o, other = {"and": (2, 0), "or": (2, 1), "xor": (3, 0)}[op]
    return instruction("VBW", o=o, b=other, a=1, i=invert, e=end, k=to[0], j=to[1], f=a[0], m=a[1], g=b[0], q=b[1])


def move(to, a, end=0):
    bank, more = (0, 1) if to[0] == CONSTANT else (to[0], 0)            # the target has the constants in a second set
    return instruction("MOVC", x=1, j=2, e=end, d=more, f=bank, u=to[1], g=a[0], o=a[1])


def texture(address, width, height, stride, kind=0xC):
    """The three state words. kind: 0 one byte for each pixel, 0xC 8888, 0x1C YUYV, 0x1D UYVY"""
    words = stride // 4 - 1
    return [1 << 31 | (words >> 3 & 63) << 3 | (words >> 9 & 7) << 18 | (words >> 12 & 3) << 1,
            (words & 7) << 29 | (words >> 14 & 1) << 23 | kind << 24 | (width - 1) << 12 | height - 1, address]


def corner(x, y):
    return (x + 0x400) << 20 | (y + 0x400) << 4


class Gpu:
    """A ring with one command that runs a program for each of the first width * height pixels of the target. The
    pictures (address, width, height, stride, format) are the textures, each as large as the target; without them
    there are as many small ones as layers."""
    def __init__(self, m, layers=0, width=16, height=16, size=0x128, program=None, commands=1, pictures=None,
                 constants=()):
        pictures = [(PICTURE, 8, 8, 32)] * layers if pictures is None else pictures
        layers = len(pictures)
        self.m = m
        entries = [MEMORY + i * 4096 | 1 for i in range(2048)]
        m.words(TABLE, *entries)
        m.words(DIRECTORY, TABLE | 1, TABLE + 0x1000 | 1)
        self.put(CONTROL, CONTROL, HOST, CTL)
        self.put(CONTROL + 0x68, CCB)
        self.put(CTL, 1, 0)
        self.put(CCB, 0x20D, 0, 0, CONTEXT, 0, 0, 0, 0)
        self.put(CONTEXT, 0, DIRECTORY, 0, RING, POINTERS)
        self.put(POINTERS, size * commands, 0)
        command = [0] * 0x4A
        command[0], command[0xF], command[0x1A] = VERTEX >> 4 | layers << 25, EVENT, size
        command[0x3E], command[0x3F], command[0x40] = 1, SYNC, 0x600D
        for i in range(commands):
            self.put(RING + i * size, *command)
        self.put(EVENT, 0, 0, 0, 0)
        last = (width - 1) | (height - 1) << 12
        self.put(CODE, *sum(map(immediate, (0, last, 0, TARGET, 0x3FFF & (width + 1) // 2 - 1)), []), 0, 0, 0, 0)
        self.put(PROGRAM, *(program or immediate(COLOUR, 1)))
        # The data sequencer's program for the constants: pairs (value, number << 8), an instruction for each, the end
        data = sum(([v, i << 8] for i, v in enumerate(constants)), [])
        data += [0] * (8 - len(data))
        self.put(PDS, *data, *(0x07000206 | i << 18 for i in range(len(constants))), 0xAF000000)
        # The one for the pixels. Words 0, 1, 8: the shader program. Then a word for each iterator, three for a texture
        data, code = [0] * 24, [0x07000305]
        at = PROGRAM - CODE
        data[0], data[8] = (at & 0x7FF0) << 4 | at >> 15 << 4, 0x10000000
        for i, picture in enumerate(pictures):
            pair, high = ((1, 0), (1, 1), (4, 0))[i]
            data[pair % 4 * 2 + pair // 4 * 16 + high] = 0xF000 | (i == layers - 1) << 11 | i
            code.append(0x07000002 | pair << 18 | high << 11)
            pair = (2, 3, 5)[i]
            at = pair % 4 * 2 + pair // 4 * 16
            data[at], data[at + 1], data[9 + i] = texture(*picture)
            code.append(0x07000304 | pair << 18 | (i + 1 >> 1) << 13 | (i + 1 & 1) << 7)
        self.put(PDS + 0x100, *data, *code, 0xAF000000)
        one = 0x3F800000
        self.put(VERTEX, 2 << 26, 0, 6 << 26 | 0x100 >> 4, *[0, 0] * layers, *[one, 0] * layers, *[0, one] * layers,
                 0, 0, corner(0, 0), one, corner(width, 0), one, corner(0, height), one, *[0x42424242] * 8)
        for register, value in ((0xC84, DIRECTORY), (0xAB8, PDS), (0xA0C, CODE >> 8), (0xAC4, CONTROL)):
            m.write(SGX + register, value)

    def put(self, address, *values):
        self.m.words(MEMORY + address, *values)

    def get(self, address):
        return self.m.read(MEMORY + address)

    def kick(self):
        self.m.write(SGX + 0xAC8, 1)

    def finished(self, seconds=30):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if self.get(SYNC) == 0x600D:
                return True
            time.sleep(.02)
        return False


class Sgx(Test):
    def test_three_layers(self):
        """The vertex data of three layers, the most that a command can name, has to fit"""
        for layers in range(4):
            gpu = Gpu(self.machine(), layers)
            gpu.kick()
            self.assertTrue(gpu.finished(), layers)
            self.assertEqual(gpu.get(TARGET), COLOUR, layers)

    def test_two_parts(self):
        """A copy onto itself is two commands and one operation: nobody is told of an end between them"""
        gpu = Gpu(self.machine(), commands=2)
        waiting = SYNC + 4, SYNC + 8                            # for the source and for the target
        first, second = RING, RING + 0x128
        gpu.put(first + 0x1B * 4, 1, 1, 6, waiting[0])
        gpu.put(first + 0x2D * 4, 1, 0, 0, 7, waiting[1])
        gpu.put(first + 0x3E * 4, 0)
        gpu.put(second + 0x1B * 4, 2, 1, 0, 0)
        gpu.put(second + 0x2D * 4, 1)
        gpu.put(*[SYNC] + [0] * 3)
        gpu.put(POINTERS, 0x128, 0)
        gpu.kick()
        time.sleep(.3)
        self.assertEqual([gpu.get(a) for a in waiting], [0, 0])
        gpu.put(POINTERS, 2 * 0x128)
        gpu.put(CCB + 32, 0x20D, 0, 0, CONTEXT, 0, 0, 0, 0)
        gpu.put(CTL, 2)
        gpu.kick()
        self.assertTrue(gpu.finished())
        self.assertEqual([gpu.get(a) for a in waiting], [7, 8])
        self.assertEqual(gpu.get(TARGET), COLOUR)

    def test_beside_the_cpu(self):
        """A kick returns at once, the interrupt comes at the end, and a soft reset or a reset ends the work"""
        for end in "soft", "reset":
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024, commands=200)
            gpu.kick()
            self.assertNotEqual(gpu.get(POINTERS), gpu.get(POINTERS + 4), "the register write did all the work")
            self.assertFalse(m.read(INTC + 0x80) & 1 << 21)
            if end == "soft":
                m.write(SGX + 0x80, 1)
                m.write(SGX + 0x80, 0)
            else:
                m.reset()
            left = gpu.get(POINTERS + 4)
            time.sleep(.5)
            self.assertEqual(gpu.get(POINTERS + 4), left, "goes on after the reset")
            self.works(m)

    def test_no_memory(self):
        """Addresses behind which there is no RAM: a reset, which holds the main lock and waits, does not hang"""
        pages = lambda m, target: m.words(TABLE + (TARGET >> 12) * 4, *[target | 1] * 1024)
        for name, change in (("target, nothing there", lambda m: pages(m, 0xC0000000)),
                             ("target, a device", lambda m: pages(m, INTC)),
                             ("page table", lambda m: m.words(DIRECTORY + 4, 0xC0000000 | 1))):
            for end in "soft", "reset":
                with self.subTest(name, end=end):
                    m = self.machine(timeout=10)
                    gpu = Gpu(m, width=1024, height=1024, commands=200)
                    change(m)
                    gpu.kick()
                    time.sleep(.2)
                    if end == "soft":
                        m.write(SGX + 0x80, 1)
                        m.write(SGX + 0x80, 0)
                    else:
                        m.reset()
                    self.works(m)

    def test_stopped(self):
        """After the monitor's stop the GPU writes nothing, cont goes on with the rest, and a reset still ends it"""
        for end in "cont", "reset":
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024, commands=40)
            gpu.kick()
            m.qmp("stop")
            seen = [gpu.get(TARGET + 4 * i) for i in range(0, 1 << 20, 4099)], gpu.get(POINTERS + 4)
            self.assertNotEqual(gpu.get(POINTERS), seen[1], "all done before the stop")
            time.sleep(.5)
            self.assertEqual(([gpu.get(TARGET + 4 * i) for i in range(0, 1 << 20, 4099)], gpu.get(POINTERS + 4)), seen)
            if end == "reset":
                m.reset()
            m.qmp("cont")
            finish = time.monotonic() + 30
            while end == "cont" and gpu.get(POINTERS) != gpu.get(POINTERS + 4):
                self.assertLess(time.monotonic(), finish)
                time.sleep(.05)
            self.works(m)
        m = self.machine()                                      # a kick while it is stopped
        gpu = Gpu(m)
        m.qmp("stop")
        gpu.kick()
        time.sleep(.3)
        self.assertEqual(gpu.get(POINTERS + 4), 0)
        m.qmp("cont")
        self.assertTrue(gpu.finished())

    def test_bad_sizes(self):
        """Commands whose sizes never lead to the write pointer"""
        for size in 0, 0x12A, 0x10000:
            m = self.machine(timeout=20)
            gpu = Gpu(m, width=1024, height=1024)
            gpu.put(RING + 0x1A * 4, size)
            gpu.kick()
            end = time.monotonic() + 10
            while gpu.get(POINTERS) != gpu.get(POINTERS + 4) and time.monotonic() < end:
                time.sleep(.05)
            self.assertEqual(gpu.get(POINTERS), gpu.get(POINTERS + 4), hex(size))
            self.assertIn("ring dropped", m.logged())
            self.works(m)

    def test_task_counter(self):
        """It stands still before the first kick and after a reset, and else follows the work and the time"""
        m = self.machine()
        count = lambda: m.read(SGX + 0xB10)
        m.step(10**8)
        self.assertEqual({count() for _ in range(5)}, {0})
        self.works(m)
        time.sleep(.1)
        before = count()
        self.assertGreater(before, 0)
        self.assertEqual({count() for _ in range(5)}, {before})     # reading is no work
        m.step(10**8)
        self.assertEqual(count(), before + 100)
        m.write(SGX + 0x80, 1)
        before = count()
        m.step(10**8)
        self.assertEqual(count(), before)

    def draw(self, program, constants=(), change=None):
        """The source of 32 * 8 random pixels, the target before (which the program may read) and after"""
        m, r, n = self.machine(), random.Random(1), 32 * 8
        source, before = [r.getrandbits(32) for _ in range(n)], [r.getrandbits(32) for _ in range(n)]
        source[::5] = [COLOUR] * len(source[::5])
        gpu = Gpu(m, width=32, height=8, program=program, constants=constants,
                  pictures=((PICTURE, 32, 8, 128), (TARGET, 32, 8, 128)))
        gpu.put(PICTURE, *source)
        gpu.put(TARGET, *before)
        if change:
            change(gpu)
        gpu.kick()
        self.assertTrue(gpu.finished())
        return m, source, before, [gpu.get(TARGET + i * 4) for i in range(n)]

    def test_programs(self):
        """A program computes what is written in it, from pixels, constants and temporary registers"""
        def over(a, b):
            rest = 255 - (a >> 24)
            return sum(min(255, (a >> c & 255) + ((b >> c & 255) * rest + 127) // 255) << c for c in (0, 8, 16, 24))
        s, d, out, temp, keep = (PRIMARY, 0), (PRIMARY, 1), (OUTPUT, 0), (TEMP, 3), 0xF0F0FF
        key = (bitwise("xor", temp, s, (CONSTANT, 0)) + bitwise("and", temp, temp, (CONSTANT, 1)) +
               instruction("MOVC", e=1, t=3, f=OUTPUT, k=0, q=3, g=PRIMARY, o=1, j=PRIMARY))
        blend = instruction("SOP2M", w=15, e=1, m=1, f=3, o=1, t=OUTPUT, k=PRIMARY, g=PRIMARY, i=1)
        for name, program, result in (
                ("source", move(out, s, 1), lambda a, b: a),
                ("target", move(out, d, 1), lambda a, b: b),
                ("and, xor", bitwise("and", temp, s, (CONSTANT, 1)) + bitwise("xor", out, temp, d, 1),
                 lambda a, b: a & keep ^ b),
                ("or not", bitwise("or", out, d, s, 1, invert=1), lambda a, b: b | ~a & 0xFFFFFFFF),
                ("key", key, lambda a, b: a if (a ^ COLOUR) & keep else b),
                ("over", blend, over)):
            with self.subTest(name):
                m, a, b, got = self.draw(program, (COLOUR, keep))
                self.assertEqual([hex(v) for v in got], [hex(result(x, y)) for x, y in zip(a, b)])
                self.assertNotIn("sgx:", m.logged())

    def test_turned(self):
        """The back end turns the picture within whole tiles"""
        width, height = 24, 5                                   # tiles: 32 x 16
        where = [lambda x, y: (x, y), lambda x, y: (15 - y, x), lambda x, y: (31 - x, 15 - y), lambda x, y: (y, 31 - x)]
        r = random.Random(4)
        for turn in range(4):
            m = self.machine()
            gpu = Gpu(m, width=width, height=height, program=move((OUTPUT, 0), (PRIMARY, 0), 1),
                      pictures=((PICTURE, width, height, 128),))
            gpu.put(CODE, *sum(map(immediate, (0, width - 1 | height - 1 << 12, 0, TARGET | turn, 15)), []))
            want = [0xEEEEEEEE] * 32 * 32
            gpu.put(TARGET, *want)
            for y in range(height):
                line = [r.getrandbits(32) for _ in range(width)]
                gpu.put(PICTURE + y * 128, *line)
                for x, pixel in enumerate(line):
                    tx, ty = where[turn](x, y)
                    want[ty * 32 + tx] = pixel
            gpu.kick()
            self.assertTrue(gpu.finished())
            self.assertEqual(m.load(MEMORY + TARGET, 4096), struct.pack("<1024I", *want), turn)
            self.assertNotIn("sgx:", m.logged())

    def test_formats(self):
        """Pictures with one byte for each pixel, alpha or index, and the two orders of 4:2:2 video"""
        red = 81, 90, 240                                       # Y, U and V by BT.601
        y, u, v = red
        for kind, alpha, data, want in ((0, 0, [0x5A] * 4, 0x5A), (0, 1, [0x5A] * 4, 0x5A000000),
                                        (0x1C, 0, [y, u, y, v], 0xFFFF0000), (0x1D, 0, [u, y, v, y], 0xFFFF0000)):
            m = self.machine()
            gpu = Gpu(m, width=16, height=4, program=move((OUTPUT, 0), (PRIMARY, 0), 1),
                      pictures=((PICTURE, 16, 4, 32, kind),))
            state = PDS + 0x100 + 4 * 4
            gpu.put(state, gpu.get(state) | alpha << 30)
            m.store(MEMORY + PICTURE, bytes(data) * 32)
            gpu.kick()
            self.assertTrue(gpu.finished())
            got = gpu.get(TARGET)
            for shift in range(0, 32, 8):                       # the matrix is rounded
                self.assertAlmostEqual(got >> shift & 255, want >> shift & 255, delta=2, msg="%x %x" % (kind, got))
            self.assertNotIn("sgx:", m.logged())

    def test_palette(self):
        """The program looks its colour up in a texture whose state is in the constants"""
        program = (bitwise("xor", (TEMP, 1), (TEMP, 1), (TEMP, 1)) +
                   instruction("VPCK", a=1, t=6, m=15, h=1, k=PRIMARY, l=2) +
                   instruction("SMP", a=1, d=1, i=CONSTANT, j=2, e=1) + instruction("WDF") +
                   move((OUTPUT, 0), (TEMP, 0), 1))
        r, m = random.Random(3), self.machine()
        colours, index = [r.getrandbits(32) for _ in range(256)], bytes(r.sample(range(256), 256))
        gpu = Gpu(m, width=256, height=1, program=program, pictures=((PICTURE, 256, 1, 256, 0),),
                  constants=texture(PALETTE, 256, 1, 1024))
        gpu.put(PALETTE, *colours)
        m.store(MEMORY + PICTURE, index)
        gpu.kick()
        self.assertTrue(gpu.finished())
        self.assertEqual([hex(gpu.get(TARGET + i * 4)) for i in range(256)], [hex(colours[i]) for i in index])
        self.assertNotIn("sgx:", m.logged())

    def test_unknown(self):
        """What the model does not know leaves the target as it was, and is in the default log, once"""
        s, out = (PRIMARY, 0), (OUTPUT, 0)
        for name, program, change, text in (
                ("instruction", [0x00C0FFEE, 0x00000BAD], None, "00c0ffee 00000bad"),
                ("field", instruction("MOVC", x=1, j=2, f=OUTPUT, g=PRIMARY, t=1, e=1), None, "program not known"),
                ("constant changed", move((CONSTANT, 0), s) + move(out, s, 1), None, "program not known"),
                ("no end", move(out, s) * 1100, None, "program not known"),
                ("sequencer", move(out, s, 1), lambda gpu: gpu.put(PDS + 0x160, 0x07000307), "PDS instruction not known"),
                ("input", move(out, s, 1), lambda gpu: gpu.put(PDS + 0x108, 0x0240000F), "inputs of the pixel program"),
                ("texture", move(out, s, 1), lambda gpu: gpu.put(PDS + 0x114, 0x1F000000), "texture not supported")):
            with self.subTest(name):
                m, a, b, got = self.draw(program, (1,), change)
                self.assertEqual(got, b)
                self.assertEqual(m.logged().count(text), 1, m.logged())
                self.works(m)
        m = self.machine()
        gpu = Gpu(m, program=[0x00C0FFEE, 0x00000BAD], commands=5)
        gpu.kick()
        while gpu.get(POINTERS) != gpu.get(POINTERS + 4):
            time.sleep(.05)
        self.assertEqual(m.logged().count("program not known"), 1)

    def test_long_program(self):
        """The longest program, for a million pixels that all differ: a reset does not wait for the end"""
        a, b, out = (PRIMARY, 0), (PRIMARY, 1), (OUTPUT, 0)
        m = self.machine(timeout=20)
        gpu = Gpu(m, width=1024, height=1024, program=bitwise("xor", a, a, b) * 1000 + move(out, a, 1),
                  pictures=((PICTURE, 1024, 512, 4096), (PICTURE, 1024, 256, 4096)))
        m.store(MEMORY + PICTURE, random.Random(1).randbytes(1 << 21))
        gpu.kick()
        time.sleep(.5)
        self.assertNotEqual(gpu.get(SYNC), 0x600D)
        start = time.monotonic()
        m.write(SGX + 0x80, 1)
        self.assertLess(time.monotonic() - start, 3)
        m.write(SGX + 0x80, 0)
        self.works(m)

    def works(self, m):
        gpu = Gpu(m)
        gpu.put(SYNC, 0)
        gpu.put(TARGET, 0)
        m.write(SGX + 0x130, 0x4000)
        gpu.kick()
        self.assertTrue(gpu.finished())
        self.assertEqual(gpu.get(TARGET), COLOUR)
        for _ in range(100):                                    # the interrupt follows
            if m.read(INTC + 0x80) & 1 << 21:
                break
            time.sleep(.05)
        self.assertTrue(m.read(INTC + 0x80) & 1 << 21)
        m.write(SGX + 0x134, 0x4000)
        self.assertFalse(m.read(INTC + 0x80) & 1 << 21)


if __name__ == "__main__":
    unittest.main()
