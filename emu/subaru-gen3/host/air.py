"""The air that the emulated tuners receive: stations from a text file, read again
when it changes. Nothing here receives real radio.

File format, channel filter and RDS groups are those of emu/vp4r/machine/radio_air.c,
so that this unit can be given the same stations as the VP4 and the VP4R; the keys
are explained in emu/vp4r/guest/air-us.ini. The signal to noise ratio is the one of
the VP4 emulator. This is a second version because the Si479xx stand-in is a host
program, not a device in QEMU: change both together.
"""
import configparser
import os
import time

LOSS = ((0, 0), (50, 3), (100, 25), (200, 60), (400, 100))     # kHz, dB [assumed]


class Station:
    def __init__(self, name, keys):
        def number(key, default):
            return int(keys.get(key, str(default)), 0)

        self.name = name
        self.am = keys.get("band", "fm").lower() == "am"
        self.khz = round(float(keys["freq"]) * (1 if self.am else 1000), 3)
        self.level = number("level", 50)
        self.multipath = number("multipath", 0)
        self.stereo = not self.am and number("stereo", 1) != 0
        self.pi = int(keys["pi"], 16) if "pi" in keys and not self.am else None
        self.pty, self.tp = number("pty", 0) & 31, number("tp", 0) & 1
        self.ps = keys.get("ps", "").encode("latin-1", "replace")[:8].ljust(8)
        self.rt = keys.get("rt", "").encode("latin-1", "replace")[:64]
        self.af = [round((float(f) - 87.5) * 10)
                   for f in keys.get("af", "").split(";") if f.strip()][:7]

    def group(self, n):
        """The n-th RDS group: blocks A to D."""
        common = self.tp << 10 | self.pty << 5
        if self.rt and n & 1:                                   # 2A: radio text
            segment = n // 2 % min(len(self.rt) // 4 + 1, 16)
            text = (self.rt + b"\r").ljust(68)[segment * 4:segment * 4 + 4]
            return (self.pi, 0x2000 | common | segment,
                    int.from_bytes(text[:2], "big"), int.from_bytes(text[2:], "big"))
        i = n // 2 if self.rt else n                            # 0A: name, frequencies
        segment = i % 4
        pair = i % (len(self.af) // 2 + 1) if self.af else 0
        codes = [224 + len(self.af)] + self.af + [205, 205]     # how many; 205: filler
        return (self.pi, common | 1 << 3 | (segment == 3 and self.stereo) << 2 | segment,
                codes[2 * pair] << 8 | codes[2 * pair + 1],
                int.from_bytes(self.ps[2 * segment:2 * segment + 2], "big"))


def off_channel(am, khz):
    """dB lost at a distance from the carrier."""
    khz *= 10 if am else 1
    for (d0, a0), (d1, a1) in zip(LOSS, LOSS[1:]):
        if khz <= d1:
            return a0 + (a1 - a0) * (khz - d0) / (d1 - d0)
    return LOSS[-1][1]


class Air:
    def __init__(self, path=None, note=print):
        self.path, self.note = path, note
        self.noise, self.stations = 3, []
        self.checked, self.changed = float("-inf"), None

    def refresh(self):
        if not self.path or time.monotonic() - self.checked < 1:
            return
        self.checked = time.monotonic()
        try:
            changed = os.stat(self.path).st_mtime
            if changed == self.changed:
                return
            self.changed = changed
            keys = configparser.ConfigParser(interpolation=None, strict=False)
            keys.read(self.path, "utf-8")
            stations = [Station(s, keys[s]) for s in keys.sections() if s != "air"]
            self.noise = int(keys.get("air", "noise", fallback="3"), 0)
            self.stations = stations
            self.note("air: %d stations" % len(stations))
        except (OSError, KeyError, ValueError, configparser.Error) as error:
            self.note("air: %s" % error)

    def heard(self, am, khz, but=None):
        """The strongest station at a frequency, or None, and its level."""
        self.refresh()
        best, level = None, self.noise
        for t in self.stations:
            strength = t.level - off_channel(am, abs(t.khz - khz))
            if t.am == am and t is not but and strength > level:
                best, level = t, strength
        return best, level

    def snr(self, t, khz):
        off = abs(t.khz - khz)
        if off >= (5 if t.am else 50):
            return 0
        return max(min(max(t.level - self.noise - 5, 0), 60) - round(off_channel(t.am, off)), 0)
