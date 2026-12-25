# SPDX-License-Identifier: GPL-2.0-or-later
"""Music and speech made by calculation: no recording, nobody's song, nobody's voice."""
from functools import lru_cache

try:
    import numpy as np
except ImportError:
    np = None

MISSING = "the sound is calculated with numpy: install the package python3-numpy (Ubuntu)"
MUSIC_RATE, SPEECH_RATE = 48000, 16000


@lru_cache(maxsize=256)
def tone(half_tones, seconds, kind):
    """One note as an array; 0 half tones is 440 Hz"""
    f = 440 * 2 ** (half_tones / 12)
    t = np.arange(int(seconds * MUSIC_RATE)) / MUSIC_RATE
    parts, fade = {"pluck": ((1, .5, .25, .12, .06), 3.2), "bass": ((1, .35, .1), 1.6), "pad": ((1, .3, .3, .1), .5),
                   "bell": ((1, 0, .4, 0, .25, .1), 2.2)}[kind]
    wave = sum(a * np.sin(2 * np.pi * f * (i + 1) * t) for i, a in enumerate(parts) if f * (i + 1) < 16000)
    attack = .12 if kind == "pad" else .004
    out = np.minimum(1, t / attack) * np.exp(-fade * t) * np.minimum(1, (seconds - t) / .05) * wave
    return out.astype(np.float32)


class Track:
    """A song from a few chords and a number that decides its melody. Any part of it can be calculated at any time"""
    CHORDS = {"Am": (0, 3, 7), "F": (-4, 0, 3), "C": (-9, -5, -2), "G": (-14, -10, -7), "Dm": (-7, -4, 0), "Em": (-5, -2, 2)}
    SCALE = (0, 3, 5, 7, 10, 12, 15)

    def __init__(self, title, artist, album, seconds, tempo, chords, seed, lead="pluck"):
        self.title, self.artist, self.album, self.seconds = title, artist, album, seconds
        self.tempo, self.chords, self.seed, self.lead = tempo, chords.split(), seed, lead
        self.beat = 60 / tempo
        self.bar = int(4 * self.beat * MUSIC_RATE)
        self.frames = seconds * MUSIC_RATE
        self.bars = lru_cache(maxsize=4)(self.render)

    def render(self, number):
        """One bar with what still sounds of its notes in the next one"""
        out = np.zeros((2 * self.bar, 2), np.float32)
        chord = self.CHORDS[self.chords[number % len(self.chords)]]
        pick = np.random.default_rng((self.seed, number % 8, number // 16))

        def put(beat, note, seconds, kind, loud, side=0.0):
            wave, at = tone(note, seconds, kind) * loud, int(beat * self.beat * MUSIC_RATE)
            out[at:at + len(wave), 0] += (wave * (1 - side))[:len(out) - at]
            out[at:at + len(wave), 1] += (wave * (1 + side))[:len(out) - at]
        for beat in (0, 2, 2.5):
            put(beat, chord[0] - 24, .9, "bass", .26)
        for note in chord:
            put(0, note - 12, 3.8 * self.beat, "pad", .07)
        for step in range(8):
            put(step / 2, chord[(0, 1, 2, 1)[step % 4]], .6, "pluck", .08, .4 if step % 2 else -.4)
        if number % 8 != 7:
            for step in range(8):
                if pick.random() < .55:
                    put(step / 2, int(pick.choice(self.SCALE)), 1.0, self.lead, .13, .15)
        return out

    def part(self, at, count):
        """@count sample pairs from @at on, 16 bits, as an array of (left, right)"""
        out = np.zeros((count, 2), np.float32)
        done = 0
        while done < count and at + done < self.frames:
            number, inside = divmod(at + done, self.bar)
            n = min(self.bar - inside, count - done, self.frames - at - done)
            out[done:done + n] += self.bars(number)[inside:inside + n]
            if number:
                out[done:done + n] += self.bars(number - 1)[self.bar + inside:self.bar + inside + n]
            done += n
        t = np.arange(at, at + count) / MUSIC_RATE
        out *= np.clip(np.minimum(t / .5, (self.seconds - t) / 3), 0, 1)[:, None]
        return out


class Steady(Track):
    """One even tone: a gap in it can be measured"""
    def __init__(self, title, artist, album, seconds, hertz=1000):
        super().__init__(title, artist, album, seconds, 120, "Am", 0)
        self.hertz = hertz

    def part(self, at, count):
        t = np.arange(at, at + count)
        wave = .25 * np.sin(2 * np.pi * self.hertz * t / MUSIC_RATE) * (t < self.frames)
        return np.stack((wave, wave), 1).astype(np.float32)


def library():
    band, album = "The Stand-ins", "Bench Test"
    return [Track("Harbour Lamps", band, album, 154, 96, "Am F C G", 11),
            Track("Left at the Mill", band, album, 131, 112, "C G Am F", 23, "bell"),
            Track("Paper Streets", band, album, 187, 84, "Dm Am F G", 37),
            Track("Second Gear", "Nora Example", "Quiet Engine", 142, 124, "Am Em F G", 41),
            Track("Long Way Round", "Nora Example", "Quiet Engine", 205, 76, "F C Dm Am", 59, "bell"),
            Steady("Steady Tone", "Workshop", "1000 hertz", 120)]


def pcm(samples):
    return (np.clip(samples, -1, 1) * 32767).astype("<i2").tobytes()


# ---- speech: harmonics of a voice, louder where the mouth would resonate ----

# sound: three resonances in hertz, how much voice, how much hiss and its middle, seconds
SOUNDS = {
    "a": (730, 1090, 2440, 1, 0, 0, .13), "A": (660, 1720, 2410, 1, 0, 0, .13), "e": (530, 1840, 2480, 1, 0, 0, .10),
    "i": (390, 1990, 2550, 1, 0, 0, .09), "I": (270, 2290, 3010, 1, 0, 0, .13), "o": (570, 840, 2410, 1, 0, 0, .13),
    "u": (440, 1020, 2240, 1, 0, 0, .10), "U": (300, 870, 2240, 1, 0, 0, .13), "@": (500, 1500, 2500, 1, 0, 0, .07),
    "R": (490, 1350, 1690, 1, 0, 0, .12), "r": (330, 1200, 1500, .7, 0, 0, .07), "l": (360, 1050, 2700, .7, 0, 0, .07),
    "w": (300, 700, 2200, .7, 0, 0, .06), "j": (280, 2200, 3000, .7, 0, 0, .06), "m": (250, 1000, 2200, .45, 0, 0, .08),
    "n": (250, 1600, 2600, .45, 0, 0, .07), "N": (250, 2100, 2700, .45, 0, 0, .08), "v": (250, 1200, 2300, .35, .12, 3500, .06),
    "D": (260, 1500, 2600, .4, .08, 5000, .05), "z": (250, 1700, 2600, .3, .25, 6000, .08), "s": (0, 0, 0, 0, .5, 6200, .10),
    "S": (0, 0, 0, 0, .5, 3200, .10), "f": (0, 0, 0, 0, .2, 4500, .09), "T": (0, 0, 0, 0, .15, 5500, .08),
    "h": (0, 0, 0, 0, .12, 1500, .06), "t": (0, 0, 0, 0, .55, 5000, .03), "k": (0, 0, 0, 0, .5, 2200, .035),
    "p": (0, 0, 0, 0, .4, 1200, .025), "d": (260, 1700, 2600, .5, .25, 4500, .035), "g": (260, 2000, 2500, .5, .2, 2200, .035),
    "b": (260, 900, 2300, .5, .15, 1000, .03), "_": (0, 0, 0, 0, 0, 0, .05), " ": (0, 0, 0, 0, 0, 0, .06),
    ".": (0, 0, 0, 0, 0, 0, .25)}
WORDS = {
    "in": "in", "turn": "_tRn", "left": "lef_t", "right": "rait", "keep": "_kI_p", "sharp": "Sar_p", "slightly": "slait_lI",
    "metres": "mI_tRz", "kilometre": "_kilo_mI_tR", "kilometres": "_kilo_mI_tRz", "at": "A_t", "the": "D@", "on": "an", "onto": "an_tU",
    "roundabout": "raund@_baut", "take": "_teik", "first": "fRs_t", "second": "se_k@nd", "third": "TRd", "fourth": "forT",
    "exit": "eg_zi_t", "you": "jU", "have": "hAv", "arrived": "@raivd", "go": "_gou", "straight": "s_treit", "make": "mei_k",
    "a": "@", "u": "jU", "route": "rU_t", "changed": "_tSeind_Zd", "new": "nU", "ahead": "@hed", "then": "Den", "i": "ai",
    "heard": "hRd", "nothing": "nuTiN", "this": "Dis", "is": "iz", "test": "_tes_t", "playing": "_pleiiN", "music": "mjUzi_k",
    "message": "mesi_dZ", "from": "frum", "ok": "ou_kei", "hello": "helou", "one": "wun", "two": "_tU", "three": "TrI",
    "four": "for", "five": "faiv", "six": "si_ks", "seven": "sev@n", "eight": "ei_t", "nine": "nain", "ten": "_ten",
    "zero": "zI_rou", "twenty": "_twen_tI", "thirty": "TR_tI", "fifty": "fif_tI", "hundred": "hund_r@d", "half": "hAf", "end": "end", "of": "uv"}
NUMBERS = {0: "zero", 1: "one", 2: "two", 3: "three", 4: "four", 5: "five", 6: "six", 7: "seven", 8: "eight", 9: "nine", 10: "ten",
           20: "twenty", 30: "thirty", 50: "fifty"}


def said(number):
    if 100 <= number < 1000:
        return NUMBERS[number // 100] + " hundred" + (" " + said(number % 100) if number % 100 else "")
    return NUMBERS.get(number) or " ".join(NUMBERS[int(c)] for c in str(number))


def speak(text):
    """16 bits, 16 kHz, one voice. A crude robot, but its words can be told from each other; a word that is not in WORDS
    becomes a neutral sound of its length"""
    names = []
    for word in text.lower().replace(",", " .").split():
        stop = word.endswith(".")
        word = word.strip(".")
        if word.isdecimal():
            word = "".join(" ".join(WORDS[w] for w in said(int(word)).split()))
        else:
            word = WORDS.get(word, "" if not word else "m@" * max(1, len(word) // 3))
        names += [s for s in word if s in SOUNDS or s == "Z"] + [" "] + ["."] * stop
    rows = [SOUNDS.get(s, SOUNDS["S"]) for s in names]
    if not any(r[0] for r in rows):                 # nothing to say
        return b""
    ends = np.cumsum([r[6] for r in rows])
    middle = ends - np.array([r[6] for r in rows]) / 2
    count = int(ends[-1] * SPEECH_RATE)
    t = np.arange(count) / SPEECH_RATE
    table = np.array(rows, dtype=np.float64)
    for column in range(3):                         # a silent sound takes the resonances of its neighbours
        known = table[:, column] > 0
        table[:, column] = np.interp(middle, middle[known], table[known, column])
    f1, f2, f3, voice, hiss, centre = (np.interp(t, middle, table[:, c]) for c in range(6))
    pitch = 118 * (1 + .06 * np.sin(2 * np.pi * .7 * t)) * (1.08 - .2 * t / t[-1])
    phase = 2 * np.pi * np.cumsum(pitch) / SPEECH_RATE
    out = np.zeros(count)
    for k in range(1, 30):
        f = k * pitch
        loud = sum(a / (1 + ((f - r) / w) ** 2) for a, r, w in ((1, f1, 70), (.6, f2, 90), (.3, f3, 130)))
        out += (loud + .02) * np.sin(k * phase)
    out *= voice * .4
    noise = np.random.default_rng(3).standard_normal(count)
    carrier = 2 * np.pi * np.cumsum(centre) / SPEECH_RATE       # a slow noise, moved to its frequency
    slow = np.convolve(noise, np.ones(8) / 8, "same")
    out += hiss * slow * np.sin(carrier) * .9
    out *= .5 / max(.01, np.abs(out).max())
    return pcm(out)


def chime():
    """Two notes before a direction"""
    t = np.arange(int(.22 * SPEECH_RATE)) / SPEECH_RATE
    return pcm(np.concatenate([.25 * np.sin(2 * np.pi * f * t) * np.exp(-9 * t) for f in (784, 1047)]))
