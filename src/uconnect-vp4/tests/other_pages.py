#!/usr/bin/env python3
"""Does the phone's music go on when the user looks at other pages of the emulated radio, and does it come back? By the recorded sound.

SPDX-License-Identifier: GPL-2.0-or-later
Starts the image that CMC_VM names (made with ../android-auto/overlay.sh --insecure) without keeping its changes, as journey.py does. After
"journey.py --overlay" for that image it also says whether the receiver heard the radio's news all the time. --carplay: as there.
The stand-in telephone plays one even tone, so each quarter of a second of the recording says whether it is heard. A step is a touch or
a button, and what must be heard afterwards:
    goes on      the tone, without a gap
    comes back   the tone, at the end of the step
    radio        something else
    nothing      silence
    no music     not the tone; a call may be heard
The pictures show the maker's interface: do not publish them. It takes about 10 minutes. Needs what journey.py needs.
"""
import argparse
import os
import sys
import time
import wave

import numpy

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from journey import APPS, ENTRY, MEDIA, RADIO, Car, Wrong, pixels  # noqa: E402

TONE, RATE, PART = 1000, 48000, .25                     # hertz; frames a second in the recording; seconds
STATIONS = 88.5, 94.7, 98.5, 107.9
SETTINGS, CLIMATE, OFF, PHONE = (230, 435), (410, 435), (501, 435), (591, 435)
PRESET, SEEK, FM, OURS = (54, 70), (444, 354), (43, 210), (44, 125)    # on the radio's page; on that of the media


BUTTONS = slice(330, 392)                               # rows of the radio's page that are the same whoever plays, and only there


def phone(carplay):
    """The stand-in with that tone, for an hour"""
    sys.path.insert(0, os.path.join(HERE, "../android-auto"))
    if carplay:
        sys.path.insert(0, os.path.join(HERE, "../carplay"))
    import stand_in_app
    from phone import sound
    sound.library = lambda: [sound.Steady("Steady Tone", "Workshop", "%d hertz" % TONE, 3600, TONE)]
    return stand_in_app.main()


class Drive(Car):
    def __init__(self, out, carplay):
        super().__init__(out, False, carplay=carplay)
        self.program = os.path.abspath(__file__)
        self.options = ["--phone"]
        self.wrong = 0

    def start(self):
        """The stations have another tone. Those of air-us.ini are silent, and nobody could tell them from no sound"""
        with wave.open(self.file("station.wav"), "wb") as w:
            w.setparams((2, 2, RATE, 0, "NONE", ""))
            t = numpy.arange(RATE) / RATE
            w.writeframes((9000 * numpy.sin(2 * numpy.pi * 600 * t)).astype("<i2").repeat(2).tobytes())
        with open(self.file("air.ini"), "w") as f:
            f.write("[air]\nnoise = 3\n" + "".join("\n[%s]\nfreq = %s\nlevel = 55\naudio = station.wav\n" % (n, n) for n in STATIONS))
        os.environ["CMC_AIR"] = self.file("air.ini")
        super().start()

    def size(self):
        return os.path.getsize(self.file("sound.wav"))

    def heard(self, since):
        """For each part of the recording since then: "tone", "other" or "silence" """
        with open(self.file("sound.wav"), "rb") as f:
            f.seek(since + -since % 4)
            data = f.read()
        data = numpy.frombuffer(data[:len(data) // 4 * 4], "<i2").reshape(-1, 2).astype(float)
        n, out = int(RATE * PART), []
        for i in range(len(data) // n):
            part = data[i * n:(i + 1) * n]
            level = numpy.abs(numpy.fft.rfft(part * numpy.hanning(n)[:, None], axis=0)).max(axis=1)
            at = round(TONE * PART)
            tone = level[at - 1:at + 2].max() / (n / 4)
            out.append("tone" if tone > 100 and tone > .5 * numpy.abs(part).max() else
                       "other" if numpy.abs(part).max() > 30 else "silence")
        return out

    def opened(self, page):
        """Is it this one? Otherwise a touch that got lost would count as music that goes on"""
        if page == "phone":
            self.seen()
        elif page and numpy.abs(pixels(self.last)[BUTTONS] - self.radio_page).mean() > 1:
            raise Wrong("not the page of the radio")

    def do(self, name, act, wanted, seconds=5, page=None):
        since = self.size()
        try:
            act() if callable(act) else self.touch(act)
            time.sleep(seconds)
            heard = self.heard(since)
            end = heard[-6:]
            gap = PART * (len(heard) - heard.count("tone"))
            ok = {"goes on": gap <= PART, "comes back": set(end) == {"tone"}, "radio": "tone" not in end and "other" in end,
                  "nothing": set(end) == {"silence"}, "no music": "tone" not in end}[wanted]
            facts = "at the end: %s; %.2f s without the tone" % (end[-1], gap)
            self.picture("".join(c for c in name.partition(":")[0].replace(" ", "-") if c.isalnum() or c == "-"))
            self.opened(page)
        except Wrong as error:
            ok, facts = False, str(error)
        self.wrong += not ok
        print("%-5s %-58s %-10s  %s" % ("ok" if ok else "WRONG", name, wanted, facts), flush=True)

    def wheel(self, button):
        return lambda: self.vm("wheel", button)

    def again(self):
        """The phone plays, wherever that was left"""
        self.touch(MEDIA)
        time.sleep(4)
        if self.heard(self.size() - 4 * RATE)[-1] != "tone":
            self.touch(OURS)
            time.sleep(5)

    def drive(self):
        self.touch(RADIO)
        time.sleep(2)
        self.do("FM", PRESET, "radio", 4)
        self.radio_page = pixels(self.last)[BUTTONS]
        self.plug()
        self.expect("session state=begun", 30)
        self.seen()
        time.sleep(2)
        self.do("the phone plays", lambda: self.press("play_bar"), "comes back")
        for name, place in ("media", MEDIA), ("settings", SETTINGS), ("climate", CLIMATE), ("phone", PHONE), ("apps", APPS):
            self.do(name, place, "goes on", page="phone" if place == PHONE else None)
        self.do("the radio's page", RADIO, "goes on", page="radio")
        self.do("back to the media", MEDIA, "goes on")
        self.do("the knob for stations", lambda: (self.vm("tune", 1), self.expect("key code=87")), "goes on")
        self.do("screen off", OFF, "goes on")
        self.do("screen on", (320, 200), "goes on")
        self.do("the phone's page", lambda: (self.touch(APPS), time.sleep(2), self.touch(ENTRY)), "goes on", page="phone")
        self.do("the radio's page again", RADIO, "goes on", page="radio")
        self.do("the same button a second time", RADIO, "radio")
        self.do("back to the media, the last one was the phone", MEDIA, "comes back", 7)
        self.touch(RADIO)
        time.sleep(3)
        self.do("a preset on the radio's page", PRESET, "radio")
        self.again()
        self.touch(RADIO)
        time.sleep(3)
        self.do("a search on the radio's page", SEEK, "radio", 4)
        self.again()
        self.touch(SETTINGS)
        time.sleep(2)
        came = 0
        for i in range(8):                                  # until the round has come to the phone twice: it is one of the sources
            since = self.size()
            self.vm("wheel", "mode")
            time.sleep(5)
            came += self.heard(since)[-3:] == ["tone"] * 3
            if came == 2:
                break
        self.do("the wheel's button for the source: %d presses, came %d times" % (i + 1, came), lambda: None, "comes back")
        self.again()
        self.do("ten times to the radio and back", self.changes, "comes back", 7)
        self.do("mute", lambda: self.vm("button", "mute"), "nothing", 3)
        self.do("mute off", lambda: self.vm("button", "mute"), "comes back", 3)
        self.do("ignition off", lambda: self.vm("key-off"), "nothing", 15)
        self.do("ignition on", lambda: self.vm("key-on"), "comes back", 25)
        self.do("the knob for stations after that", lambda: (self.vm("tune", 1), self.expect("key code=87")), "goes on")
        self.do("a call", lambda: (self.tell("call"), time.sleep(2), self.tell("answer")), "no music", 6)
        self.do("ignition off and on in the call", lambda: (self.vm("key-off"), time.sleep(8), self.vm("key-on")), "no music", 18)
        self.do("the end of the call", lambda: self.tell("hangup"), "comes back", 10)
        for place in RADIO, FM:                             # the source before the phone's: after the round that is another one
            self.touch(place)
            time.sleep(3)
        self.again()
        # From the media page to the phone's: that one closes by itself, and the page before would look for another source of its own
        self.do("the phone's page from the media", lambda: (self.touch(MEDIA), time.sleep(3), self.touch(OURS)), "goes on", page="phone")
        self.do("the phone's cable is pulled", self.unplug, "radio", 12)
        self.plug()
        self.expect("session state=begun", 30)
        time.sleep(3)
        self.again()
        self.do("mute with the phone", lambda: self.vm("button", "mute"), "nothing", 3)
        self.do("the cable is pulled, still mute", self.unplug, "nothing", 10)
        self.do("mute off, without the phone", lambda: self.vm("button", "mute"), "radio", 4)

    def changes(self):
        for _ in range(10):
            for place in RADIO, FM, MEDIA:
                self.touch(place)
                time.sleep(3)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", help="folder for the pictures and logs")
    p.add_argument("--carplay", action="store_true", help="an iPhone's stand-in; the image was made with overlay.sh --carplay")
    args = p.parse_args()
    car = Drive(args.out, args.carplay)
    try:
        car.start()
        car.step(car.wait_until_ready)
        car.drive()
        car.step(car.mistakes)
        car.step(car.listener)
    finally:
        car.stop()
    wrong = car.wrong + len(car.problems)
    print("%d pictures in %s; %s" % (car.count, car.out, "%d steps went wrong" % wrong if wrong else "all as it should be"))
    return 1 if wrong else 0


if __name__ == "__main__":
    if "--phone" in sys.argv:
        sys.argv.remove("--phone")
        sys.exit(phone("--trust" in sys.argv))
    sys.exit(main())
