#!/usr/bin/env python3
"""Two telephones at one emulated radio, an iPhone's and an Android telephone's stand-in: who gets the screen, and what is left alone.

SPDX-License-Identifier: GPL-2.0-or-later
For the image that CMC_VM names, made with "overlay.sh --carplay" and with a root shell on its console ("Root shell" in the README).
Its changes are not kept. The iPhone hangs at the OTG port, the Android telephone at the other one, or at the OTG port when that is free.
The journey (journey.py) uses one telephone, this one the time between them. Each part starts the radio anew:
  chip      both telephones, with the stand-in for Apple's chip; 8 minutes
  none      without the chip; 3 minutes
  hub       with a hub at the OTG port; 4 minutes
  hostile   pictures of the iPhone that are damaged, or have another size; 6 minutes
  swaps     the telephones in turn, --swaps times, with a stick at either port in between
  drive     --minutes with both in turn: map, music, directions, calls, touches; what the receivers need of the radio
  killed    each receiver is killed while its telephone plays, speaks or has a call: FM comes back by itself, and then a session;
            or while the other telephone waits, which gets screen and sound then; 12 minutes
  camera    into R while the iPhone's session begins, during its call, its assistant, a swap, and while its receiver hangs or dies; 5 minutes
  stock     only what the radio does with the iPhone as an iPod, for an image without our programs, to compare with (built with examples/debug-shell)
swaps, drive, killed and camera need the helpers of "bench_android_auto.py --overlay DIR --watch aa_watch" in the image, for the numbers.
The pictures show the maker's interface: do not publish them.
"""
import argparse
import os
import random
import re
import socket
import subprocess
import sys
import time

import journey
from bench_android_auto import picture_file, tone_gaps, uses
from journey import Wrong

SHORT = {"apple": "carplay/stand_in_app.py", "android": "android-auto/stand_in_app.py"}


class Phone(journey.Car):
    """One of the two telephones, with the calls of the journey's"""

    def __init__(self, radio, kind):
        self.radio_, self.kind, self.app, self.out, self.cropped, self.lost = radio, kind, None, radio.out, False, 0
        self.link = None

    def file(self, name):
        return os.path.join(self.out, self.kind + "-" + name)

    def start(self, port=()):
        """Plugs it in, for the first time or again"""
        if self.kind == "apple" and self.app:
            return self.tell("connect")
        path = (self.vm("otg") if self.kind == "apple" else self.vm("phone", "plug", *port)).rpartition(": ")[2].strip()
        if self.app:
            return None
        more = ["--trust", self.radio_.file("chip/test.pem"), "--ipod"] if self.kind == "apple" else []
        self.app = subprocess.Popen([os.path.join(journey.VP4, SHORT[self.kind]), path, *more, "--control", self.file("app"),
                                     "--events", self.file("events"), "--log", self.file("app.log")], stdin=subprocess.DEVNULL)
        for _ in range(50):
            try:
                self.link = socket.socket(socket.AF_UNIX)
                self.link.connect(self.file("app"))
                self.answers = self.link.makefile("r")
                return None
            except OSError:
                time.sleep(.1)
        raise Wrong("the app does not start")

    def pull(self):
        if self.kind == "apple":
            self.tell("cut")
        else:
            self.vm("phone", "unplug")

    def runs(self):
        return self.app is not None and self.state()["session"]

    def sound(self, seconds=1.5):
        return self.radio_.sound(seconds)

    def to_page(self):
        """The user may have left it: he goes back to it"""
        if not self.state()["video"]:
            self.touch(journey.APPS)
            time.sleep(1.5)
            self.touch(journey.ENTRY)
        self.seen(seconds=20)


class Radio(journey.Car):
    def __init__(self, args, part, chip=True, **env):
        super().__init__(os.path.join(args.out, part), False, carplay=chip)
        self.args, self.dice, self.env = args, random.Random(args.seed), env
        os.makedirs(self.file("stick"), exist_ok=True)
        with open(self.file("stick/HELLO.TXT"), "w") as f:
            f.write("hello\n")
        self.first = None
        self.apple, self.android = Phone(self, "apple"), Phone(self, "android")

    def start(self):
        env = {**os.environ, "CMC_FILES": self.out, "CMC_OTG_ID": "low", "CMC_DISPLAY": "none", "CMC_AUDIO": "none", **self.env}
        subprocess.run([os.path.join(journey.VP4, "carplay/make-test-chip.sh"), self.file("chip")], check=True, stdout=subprocess.DEVNULL)
        if self.carplay:
            env["CMC_CHIP"] = self.file("chip")
        self.radio = subprocess.Popen([os.path.join(journey.VP4, "cmc-vm"), "run", "-n"], stdin=subprocess.PIPE,
                                      stdout=open(self.file("console.log"), "w"), stderr=subprocess.STDOUT, start_new_session=True, env=env)

    def stop(self):
        for phone in self.apple, self.android:
            if phone.app:
                phone.app.kill()
                phone.app.wait()
        super().stop()

    def log(self, at=0):
        with open(self.file("console.log"), errors="replace") as f:
            f.seek(at)
            return f.read()

    def sh(self, command, seconds=20):
        """What the command says in the radio. Other programs may talk in between"""
        mark, at = random.randrange(10 ** 8, 10 ** 9), os.path.getsize(self.file("console.log"))
        start, end = "B%d" % mark, "E%d" % mark                 # both, since another program's line can cut the echo of the command in two
        for c in "echo B\"\"%d; %s; echo E\"\"%d\n" % (mark, command, mark):   # the console's UART has a small buffer
            self.radio.stdin.write(c.encode())
            self.radio.stdin.flush()
            time.sleep(.002)
        for _ in range(seconds * 5):
            time.sleep(.2)
            lines = [line.strip() for line in self.log(at).splitlines()]
            if start in lines and end in lines:
                return "\n".join(line for line in lines[lines.index(start) + 1:lines.index(end)] if not re.match(r"(aa|cp) \d|WATCH|USE|test camera", line))
        raise Wrong("the radio's shell does not answer")

    def ready(self):
        """The radio starts"""
        end = time.time() + 240
        while "manager.AMS just appeared" not in self.log():
            if time.time() > end:
                raise Wrong("not ready after 4 minutes")
            time.sleep(1)
        time.sleep(8)

    def number_of(self, name):
        """The number of its process. Something else may be said on the console in between: the whole answer is no good to compare"""
        found = re.findall(r"^\d+$", self.sh("pidin -p %s -F %%a" % name), re.M)
        if len(found) != 1:
            raise Wrong("%d programs %s" % (len(found), name))
        return found[0]

    def programs(self):
        """Those that an iPod gets, by their command lines"""
        text = self.sh("pidin ar")
        return [name for name in ("io-fs-media", "io-audio") if re.search(r"%s -dipod" % name, text)]

    def wait(self, what, seconds, text):
        end = time.time() + seconds
        while not what():
            if time.time() > end:
                raise Wrong("not within %d s: %s" % (seconds, text))
            time.sleep(.5)

    def only(self, one, other, seconds=8):
        """@one has a session with a picture, and @other gets none"""
        end = time.time() + seconds
        while time.time() < end:
            if other.runs() or not one.runs():
                raise Wrong("%s: %s, %s: %s" % (one.kind, one.runs(), other.kind, other.runs()))
            time.sleep(.5)
        one.seen()

    # ---- with the chip ----

    def both_from_the_start(self):
        """Both telephones are plugged in before the radio starts: one gets the screen, the other none"""
        time.sleep(2)                                       # for the machine's sockets
        self.android.start()
        self.apple.start()
        start = time.time()
        self.wait(lambda: self.android.runs() or self.apple.runs(), 150, "a session")
        self.first = self.android if self.android.runs() else self.apple
        self.other = self.apple if self.first is self.android else self.android
        text = "%s, %.0f s after the start" % (self.first.kind, time.time() - start)
        self.only(self.first, self.other)
        self.picture("both")
        return text

    def quiet(self):
        """The rest of the start, with both plugged in"""
        self.ready()
        self.only(self.first, self.other)

    def swap(self):
        """The one with the screen is pulled out: the other one, which has waited, gets it"""
        self.first.pull()
        start = time.time()
        self.wait(self.other.runs, 30, "a session with the other one")
        text = "%s, %.1f s later" % (self.other.kind, time.time() - start)
        self.first, self.other = self.other, self.first
        self.only(self.first, self.other, 2)
        self.picture("swapped-to-" + self.first.kind)
        return text

    def back_in(self):
        """The one that was pulled out is plugged in again: it has to wait now"""
        self.other.start()
        time.sleep(4)
        self.only(self.first, self.other)

    def out_and_in(self):
        """The one without the screen is pulled out and plugged in again: nothing changes"""
        self.other.pull()
        time.sleep(2)
        self.other.start()
        time.sleep(4)
        self.only(self.first, self.other)

    def ends(self):
        """The one with the screen says goodbye, but stays plugged in: the other one gets it"""
        self.first.tell("end 1")
        start = time.time()
        self.wait(self.other.runs, 30, "a session with the other one")
        self.first, self.other = self.other, self.first
        text = "%s, %.1f s later" % (self.first.kind, time.time() - start)
        self.only(self.first, self.other, 2)
        if self.other is self.apple:
            time.sleep(25)                                  # if it could, it would be back
            self.only(self.first, self.other, 2)
        return text

    def quickly(self):
        """Pulled out and the other one plugged in at once, three times each way"""
        for phone in self.apple, self.android:
            phone.pull()
        time.sleep(3)
        times = []
        for phone, before in ((self.apple, None), (self.android, self.apple), (self.apple, self.android)) * 3:
            if before:
                before.pull()
            elif times:
                self.apple.pull()                       # the same telephone out and in
                time.sleep(.3)
            phone.start()
            start = time.time()
            self.wait(phone.runs, 40, "a session with " + phone.kind)
            times.append(time.time() - start)
            phone.seen()
        self.first, self.other = self.apple, self.android
        return "a session after %s s" % " ".join("%.1f" % t for t in times)

    def stick_in(self, port=""):
        """A stick is plugged in, and the radio reads its file. How long that took"""
        start = time.time()
        # the drive goes with the stick that had it
        self.vm("monitor", "drive_add 0 if=none,id=stick,format=raw,readonly=on,file=fat:16:" + self.file("stick"))
        said = self.vm("monitor", "device_add usb-storage,id=stick0,drive=stick" + (",bus=otg.0,port=" + port if port else ""))
        if "Error" in said:
            raise Wrong(said)
        try:
            self.wait(lambda: "hello.txt" in self.sh("ls /fs/usb0").lower(), 30, "the stick's file")
        except Wrong as error:
            raise Wrong("%s\n%s\n%s" % (error, self.vm("monitor", "info usb"), self.sh("ls /fs /fs/usb*; ls /dev/umass*")))
        return time.time() - start

    def stick_out(self):
        self.vm("monitor", "device_del stick0")
        self.wait(lambda: "usb0" not in self.sh("ls /fs"), 20, "the end of the stick")

    def stick(self):
        """A stick at the other port, while the iPhone has the screen"""
        self.stick_in()
        self.only(self.apple, self.android, 5)
        self.stick_out()
        return "read, and the session went on"

    def not_an_ipod(self):
        """The stock iPod programs did not run for an iPhone with CarPlay"""
        got = self.programs()
        if got:
            raise Wrong("they run: " + " ".join(got))

    def ignition(self):
        """Ignition off: the iPhone is an ordinary iPod. On again: it leaves the stock programs, and has the screen"""
        self.vm("key-off")
        time.sleep(15)
        off = self.programs()
        self.vm("key-on")
        self.wait(self.apple.runs, 60, "a session")
        self.apple.seen(seconds=20)
        time.sleep(5)
        self.not_an_ipod()
        return "while it was off there ran: " + (" ".join(off) or "none of them")

    # ---- without the chip ----

    def ipod(self):
        """An iPhone without the chip: the stock programs for an iPod get it"""
        self.apple.start()
        start = time.time()
        self.wait(lambda: len(self.programs()) == 2, 90, "both programs; there: " + " ".join(self.programs()))
        self.picture("ipod")
        return "%s after %.0f s" % (" and ".join(self.programs()), time.time() - start)

    def no_session(self):
        """... and nobody asks it for CarPlay"""
        with open(self.apple.file("app.log")) as f:
            text = f.read()
        if "asked" in text:
            raise Wrong(text[-300:])
        text = self.sh("pidin ar; ls /tmp")
        if "cp-receiver" in text or "cp-none" not in text:
            raise Wrong("the receiver still runs")

    def page(self):
        """Our page says so"""
        self.touch(journey.APPS)
        time.sleep(2)
        self.touch(journey.ENTRY)
        time.sleep(2)
        self.picture("no-chip")
        self.our_page()
        if "nochip" not in self.sh("cat /tmp/phone-state-apple; echo"):
            raise Wrong("the interface was not told")

    def android_too(self):
        """An Android telephone works beside it"""
        self.android.start()
        self.wait(self.android.runs, 30, "a session")
        self.android.seen()
        self.picture("android")
        if len(self.programs()) != 2:
            raise Wrong("the iPod's programs are gone")
        self.android.pull()

    # ---- with a hub ----

    def at_the_hub(self):
        """An iPhone behind a hub: it is only asked whether it could, and the page names the other socket"""
        self.apple.start()
        self.wait(lambda: "socket" in self.sh("cat /tmp/phone-state-apple; echo"), 30, "the word for it")
        self.touch(journey.APPS)
        time.sleep(2)
        self.touch(journey.ENTRY)
        time.sleep(2)
        self.picture("other-socket")
        self.our_page()
        if self.apple.runs():
            raise Wrong("it has a session")

    def android_at_the_hub(self):
        """An Android telephone at the same hub, and a stick there too"""
        self.android.start(("otg.2",))
        self.wait(self.android.runs, 30, "a session")
        self.android.seen()
        took = self.stick_in("otg.3")
        self.only(self.android, self.apple, 5)
        self.stick_out()
        self.android.pull()
        return "the stick was read after %.1f s" % took

    # ---- strange pictures ----

    def strange_pictures(self):
        """The iPhone sends pictures of other sizes, and damaged ones. The same cp-receiver goes on, and its picture comes back"""
        self.apple.start()
        self.wait(self.apple.runs, 60, "a session")
        self.apple.seen()
        number = self.number_of("cp-receiver")
        good = picture_file(self, "good", "800x480", 5, ("-profile:v", "high", "-preset", "medium", "-bf", "0"))
        films = [picture_file(self, size, size, 1 if size == "3840x2160" else 3) for size in ("1280x720", "3840x2160", "640x480", "320x240", "802x482")]
        for i, film in enumerate(films + [good] * self.args.rounds):
            self.apple.tell("feed %s%s" % (film, " %d" % (self.args.seed + i) if film == good else ""))
            try:
                self.apple.seen(seconds=20)
            except Wrong as error:
                raise Wrong("%s, %d: %s" % (os.path.basename(film), i, error))
        if self.number_of("cp-receiver") != number:
            raise Wrong("cp-receiver has started anew")
        return "%d sizes and %d damaged streams" % (len(films), self.args.rounds)

    # ---- in turn ----

    def start_with_both(self):
        """The radio starts with both telephones plugged in"""
        self.both_from_the_start()
        self.quiet()
        for phone in self.apple, self.android:
            phone.pull()
        time.sleep(4)
        self.kept = self.sh("pidin -p io-usb mem", 30).count("/dev/mem")
        self.first.start()
        self.wait(self.first.runs, 30, "a session")
        self.port = ()                                      # the Android telephone's
        self.number = self.receivers()

    def receivers(self):
        """The numbers of the receivers' programs: they stay the same if none of them dies"""
        return " ".join(sorted(re.findall(r"\d+", self.sh("pidin -p aa-receiver -F %a; pidin -p cp-receiver -F %a"))))

    def same_receivers(self):
        now = self.receivers()
        if now != self.number:
            raise Wrong("a receiver has started anew: %s, before %s" % (now, self.number))

    def one_swap(self, i):
        """In the middle of something the telephone is pulled out. A stick is read, then the other telephone has a session"""
        old, new, facts = self.first, self.other, []
        act = self.dice.choice(("nothing", "music", "a route", "a call", "another page", "goodbye"))
        if act == "music":
            old.tell("play")
        elif act == "a route":
            old.tell("drive lake")
        elif act == "a call":
            old.tell("call Ann")
        elif act == "another page":
            self.touch(journey.RADIO)
        elif act == "goodbye":
            old.tell("end 1")
        time.sleep(self.dice.choice((0, .3, 1, 3)))
        waits = i % 6 == 5 and self.port == () and act != "goodbye"     # the other one is plugged in already
        if waits:
            new.start()
            time.sleep(2)
        old.pull()
        stays = False
        if not waits:
            port = self.dice.choice(("", "otg"))
            facts.append("a stick at the %s read after %.1f s" % ("OTG port" if port else "other port", self.stick_in(port)))
            port_of_phone = () if new.kind == "apple" or port or self.dice.randrange(2) else ("otg",)
            stays = not port and (new.kind == "apple" or port_of_phone)     # nobody needs its socket
            if not stays:
                self.stick_out()
            if new.kind == "android":
                self.port = port_of_phone
            new.start(self.port if new.kind == "android" else ())
        start = time.time()
        self.wait(new.runs, 40, "a session with %s after %s" % (new.kind, act))
        self.took.append(time.time() - start)
        new.to_page()
        if stays:
            facts.append("it stayed in" if "hello.txt" in self.sh("ls /fs/usb0").lower() else "BUT IT IS GONE")
            self.stick_out()
        for phone in old, new:                              # nothing of the last time goes on
            phone.tell("pause")
            phone.tell("drive off")
            if phone.state()["call"]:
                phone.tell("hangup")
        self.first, self.other = new, old
        self.same_receivers()
        return "%d: %s, then %s%s, session after %.1f s; %s" % (i + 1, act, new.kind, " at the OTG port" * (new.kind == "android" and self.port != ()),
                                                               self.took[-1], ", ".join(facts) or "it had waited")

    def swaps(self):
        """The telephones in turn"""
        self.took = []
        if not self.first:
            raise Wrong("there was no session at the start")
        for i in range(self.args.swaps):
            def act():
                return self.one_swap(i)
            act.__doc__, act.__name__ = self.one_swap.__doc__, "swap-%d" % (i + 1)
            bad = len(self.problems)
            self.step(act)
            if len(self.problems) > bad:                    # begin again with what is known
                break
        if len(self.took) < self.args.swaps:
            raise Wrong("ended after %d" % len(self.took))
        return "%d times a session, half after %.1f s, the slowest after %.1f s" % (len(self.took), sorted(self.took)[len(self.took) // 2], max(self.took))

    def one_round(self, i):
        """Two minutes or so with one telephone: a tone, touches on the moving map, a direction, a call, FM and back"""
        phone, facts = self.first, []
        phone.tell("track 6")                               # the steady tone
        phone.tell("play")
        phone.tell("drive lake")
        phone.tell("speed 30")
        phone.to_page()
        phone.hears(500, "music")
        time.sleep(2)
        console, size, begin = os.path.getsize(self.file("console.log")), os.path.getsize(self.file("sound.wav")), time.time()
        while time.time() < begin + 25:
            phone.aim([(self.dice.randrange(60, 480, 10), self.dice.randrange(100, 200, 10))])
            self.touched += 1
            time.sleep(self.dice.random())
        with open(self.file("sound.wav"), "rb") as f:
            f.seek(size + -size % 4)
            level, gaps, jumps = tone_gaps(f.read())
        still = len(re.findall(r"^WATCH \S+ gap (?:1\.[1-9]|[2-9])", self.log(console), re.M))
        self.tone += 25
        self.gaps += [ms for _, ms in gaps if ms > 2]
        self.jumps += len(jumps)
        if gaps or jumps:
            facts.append("the tone: gaps of %s ms, %d pieces lost; the emulator stood still %d times" % ([ms for _, ms in gaps], len(jumps), still))
        rates = [e["rate"] for e in phone.tell("events 2000") if e["event"] == "second"][-20:]
        self.rates[phone.kind] += rates
        phone.tell("say in 300 metres turn left")
        time.sleep(4)
        phone.tell("call Ann")
        time.sleep(1)
        phone.phone_button("answered", again="call Ann")
        time.sleep(3)
        phone.phone_button("ended")
        time.sleep(1)
        self.touch(journey.MEDIA)
        time.sleep(3)
        for _ in range(2):                                  # the first touch only opens the page while the telephone plays
            self.touch(journey.RADIO)
            time.sleep(3)
        phone.expect("sound_focus state=3", 12)
        phone.hears(30, "FM")
        phone.to_page()
        if i % 3 == 2:
            self.vm("car", "gear", "R")
            time.sleep(3)
            self.vm("car", "gear", "P")
            phone.seen()
        self.picture("%s-%d" % (phone.kind, i + 1))
        self.same_receivers()
        return "; ".join(["%s, %.0f pictures a second" % (phone.kind, sum(rates) / len(rates)), *facts])

    def in_turn(self):
        """Both telephones in turn, for a long time"""
        if not self.first:
            raise Wrong("there was no session at the start")
        self.vm("volume", 20)
        self.touched, self.tone, self.gaps, self.jumps, self.took = 0, 0, [], 0, []
        self.rates = {"apple": [], "android": []}
        begin, i, bad = time.time(), 0, len(self.problems)
        while time.time() < begin + 60 * self.args.minutes and len(self.problems) == bad:
            def ride(i=i):
                return self.one_round(i)

            def swap(i=i):
                return self.one_swap(i)
            for act, like in (ride, self.one_round), (swap, self.one_swap):
                act.__doc__, act.__name__ = like.__doc__, "%s-%d" % (like.__name__, i + 1)
                self.step(act)
                if len(self.problems) > bad:
                    break
            i += 1
        rate = {k: "%.0f" % (sum(v) / len(v)) for k, v in self.rates.items() if v}
        return "%d rounds in %.0f minutes; %d touches, %d of them or of the button's presses once more; pictures a second %s; %d s of a tone: %d gaps, " \
            "the longest %d ms, %d pieces lost; sessions after %.1f s at most" % (
                i, (time.time() - begin) / 60, self.touched, self.apple.lost + self.android.lost, rate, self.tone, len(self.gaps),
                max(self.gaps, default=0), self.jumps, max(self.took, default=0))

    def memory(self):
        """What the programs need: at first, after half of the time and at last. And what io-usb has kept of telephones that are gone"""
        time.sleep(61)
        text, out, grown = self.log(), [], []
        for name in "aa-receiver", "cp-receiver", "adl", "lua", "io-audio", "io-usb", "screen", "dbus-daemon", "enum-devices":
            use = uses(text, name)
            if use:
                # A receiver needs twice as much from its first session on. That is no growth, so half of the time counts from there.
                # What it plays makes 1400 kB more or less
                first = re.search(r"^%s (\S+) the phone: running" % {"aa-receiver": "aa", "cp-receiver": "cp"}.get(name, "-"), text, re.M)
                since = [u for u in use if not first or u[0] > float(first[1])] or use
                half = since[(len(since) - 1) // 2]
                out.append("%-13s kB/threads/files %s, %s, %s" % (name, *("%d/%d/%d" % u[1:] for u in (use[0], half, use[-1]))))
                if "receiver" in name and (use[-1][1] > half[1] + 2000 or use[-1][3] > half[3] + 3):
                    grown.append(name)
        free = re.findall(r"^USE \S+ free=(\d+).* log=(\d+)", text, re.M)
        out.append("free memory %s kB at first, %s at last; both logs %s bytes" % (free[0][0], free[-1][0], free[-1][1]))
        self.first.pull()
        time.sleep(4)
        kept = self.sh("pidin -p io-usb mem", 30).count("/dev/mem")
        out.append("io-usb has %d pieces of memory of others, %d at the start" % (kept, self.kept))
        if kept > self.kept + 9:                            # one time costs 10, and after 16 times it takes no telephone any more
            grown.append("io-usb")
        out = "\n              ".join(out)
        if grown:
            raise Wrong("grown: %s\n              %s" % (" ".join(grown), out))
        return out

    # ---- a receiver that dies ----

    def killed(self, phone, what):
        """A receiver is killed in the middle of something: the radio plays FM again, and is not kept from it"""
        name = {"apple": "cp-receiver", "android": "aa-receiver"}[phone.kind]
        self.touch(journey.RADIO)
        time.sleep(3)
        self.hears(30, "FM")
        if not phone.app or not phone.runs():
            phone.start()
            self.wait(phone.runs, 40, "a session")
        phone.to_page()
        phone.tell({"music": "play", "a direction": "say " + "turn left at the next road " * 12, "the assistant": "talk", "a call": "call Ann"}[what])
        if what == "a call":
            phone.phone_button("answered", again="call Ann")
        time.sleep(3)
        self.receiver("KILL", name)
        start = time.time()
        time.sleep(1)                                       # the last of its sound
        phone.pull()
        for act in "pause", "hangup":
            try:
                phone.tell(act)
            except Wrong:
                pass
        while self.sound(1) < 30:
            if time.time() > start + 25:
                raise Wrong("no FM; the source is " + self.sh("cat /tmp/phone-source; echo; ls /tmp/phone*"))
        text = "FM after %.0f s" % (time.time() - start)
        self.touch(journey.RADIO)
        time.sleep(2)
        self.picture("%s-killed-%s" % (phone.kind, what.split()[-1]))
        level = self.hears(30, "FM")
        phone.start()
        self.wait(phone.runs, 40, "a session again")
        phone.to_page()
        phone.pull()
        time.sleep(3)
        return "%s; then %s, and a session" % (text, level)

    def takes_over(self, old, new):
        """A receiver is killed in a call after music, while the other telephone waits: that one gets the screen and the sound, and keeps both"""
        name = {"apple": "cp-receiver", "android": "aa-receiver"}[old.kind]
        self.touch(journey.RADIO)
        time.sleep(3)
        old.start()
        self.wait(old.runs, 40, "a session")
        new.start()
        time.sleep(3)
        old.to_page()
        old.tell("play")
        time.sleep(3)
        old.tell("call Ann")
        old.phone_button("answered", again="call Ann")
        time.sleep(2)
        self.receiver("KILL", name)
        start = time.time()
        self.wait(new.runs, 40, "a session with the other one")
        text = "%s, %.1f s later" % (new.kind, time.time() - start)
        new.to_page()
        new.tell("play")
        time.sleep(12)                                      # the killed one runs again, and has said so
        self.only(new, old)
        if not new.state()["music"]["sounding"]:
            raise Wrong("its music has lost the sound")
        text += "; " + self.hears(500, "its music")
        self.touch(journey.MEDIA)
        time.sleep(3)
        self.picture("%s-after-%s" % (new.kind, old.kind))  # its name and song, not the other one's
        if not new.state()["music"]["sounding"]:
            raise Wrong("its music stops at the media page")
        for phone in new, old:
            phone.pull()
            for act in "pause", "hangup":
                try:
                    phone.tell(act)
                except Wrong:
                    pass
        time.sleep(8)
        return text + "; then " + self.hears(30, "FM")

    # ---- the reversing camera ----

    def into_r(self, act=None, before=None, seconds=6):
        """The car goes into R, and @act happens then, @before just before. From 1 s after the radio was asked on nothing of ours is seen"""
        if before:
            before()
        at = os.path.getsize(self.file("console.log"))
        self.vm("car", "gear", "R")
        try:
            self.wait(lambda: "test camera: gear R" in self.log(at), 60, "the radio knows nothing of R")
            time.sleep(1)
            if act:
                act()
            end, looks = time.time() + seconds, 0
            while time.time() < end or not looks:
                looks += 1
                light = self.screen()[:journey.BAR].mean()
                if light > 40:                              # there is no camera: black
                    raise Wrong("something covers the camera (%.0f)" % light)
        finally:
            self.vm("car", "gear", "P")
        return "free in %d pictures of %d s" % (looks, seconds)

    def receiver(self, signal, name="cp-receiver"):
        self.sh("kill -%s %s" % (signal, self.number_of(name)))

    def camera_while(self, what):
        """The reversing camera with an iPhone"""
        phone = self.apple
        if what == "its session begins":
            phone.start()
            text = self.into_r(lambda: self.wait(phone.runs, 40, "a session"), seconds=4)
        elif what == "it rings":
            text = self.into_r(lambda: phone.tell("call Ann"))
            phone.tell("hangup")
            time.sleep(1)
            phone.to_page()
        elif what == "its assistant comes":
            text = self.into_r(lambda: phone.tell("talk"))
            self.wait(lambda: not phone.state()["assistant"], 30, "the end of the assistant")
            phone.to_page()
        elif what == "it rang before":
            text = self.into_r(before=lambda: (phone.tell("call Ann"), time.sleep(1)))
            phone.tell("hangup")
            time.sleep(1)
            phone.to_page()
        elif what == "an Android telephone takes its place":
            text = self.into_r(lambda: (phone.pull(), self.android.start(), self.wait(self.android.runs, 40, "a session")))
            self.android.seen(seconds=20)
            text += "; and back: " + self.into_r(lambda: (self.android.pull(), phone.start(), self.wait(phone.runs, 40, "a session")))
        elif what == "its receiver hangs":
            text = self.into_r(before=lambda: self.receiver("STOP"))
            self.receiver("KILL")
            phone.pull()
            time.sleep(4)
            phone.start()
            self.wait(phone.runs, 40, "a session")
        else:
            text = self.into_r(lambda: self.receiver("KILL"), seconds=12)
            self.wait(phone.runs, 40, "a session, with the phone still plugged in")
        phone.seen(seconds=20)
        return text + "; the picture is back"

    def drive(self, steps):
        try:
            self.start()
            for act in steps:
                self.step(act)
        finally:
            self.stop()
        return self.problems


def chip(args):
    r = Radio(args, "chip")
    return r.drive([r.both_from_the_start, r.quiet, r.swap, r.back_in, r.swap, r.back_in, r.ends, r.out_and_in, r.ends, r.quickly,
                    r.not_an_ipod, r.stick, r.ignition])


def none(args):
    r = Radio(args, "none", False)
    return r.drive([r.ready, r.ipod, r.no_session, r.page, r.android_too])


def stock(args):
    r = Radio(args, "stock", False)
    return r.drive([r.ready, r.ipod])


def hub(args):
    r = Radio(args, "hub", CMC_HUB="yes")
    return r.drive([r.ready, r.at_the_hub, r.android_at_the_hub])


def hostile(args):
    r = Radio(args, "hostile")
    return r.drive([r.ready, r.strange_pictures])


def swaps(args):
    r = Radio(args, "swaps")
    return r.drive([r.start_with_both, r.swaps, r.memory])


def drive(args):
    r = Radio(args, "drive")
    r.env["CMC_AUDIO"] = "wav,path=" + r.file("sound.wav")
    return r.drive([r.start_with_both, r.in_turn, r.memory])


def killed(args):
    r = Radio(args, "killed")
    r.env["CMC_AUDIO"] = "wav,path=" + r.file("sound.wav")
    steps = [r.ready, lambda: r.vm("volume", 20) and None]
    steps[1].__doc__, steps[1].__name__ = "The volume is turned up", "volume"
    for phone in r.android, r.apple:
        for what in "music", "a direction", "the assistant", "a call":
            def act(phone=phone, what=what):
                return r.killed(phone, what)
            act.__doc__, act.__name__ = "%s: its receiver is killed during %s" % (phone.kind, what), "%s-%s" % (phone.kind, what.split()[-1])
            steps.append(act)
    for old, new in (r.android, r.apple), (r.apple, r.android):
        def act(old=old, new=new):
            return r.takes_over(old, new)
        act.__doc__, act.__name__ = "%s: its receiver is killed, and the other telephone waits" % old.kind, old.kind + "-takes-over"
        steps.append(act)
    return r.drive(steps)


def camera(args):
    r = Radio(args, "camera")
    steps = [r.ready]
    for what in ("its session begins", "it rings", "its assistant comes", "it rang before", "an Android telephone takes its place", "its receiver hangs",
                 "its receiver dies", "its receiver dies", "its receiver dies"):        # the last one goes wrong by chance, see video_qnx.c
        def act(what=what):
            return r.camera_while(what)
        act.__doc__, act.__name__ = "The reversing camera, while " + what, what.replace(" ", "-")
        steps.append(act)
    return r.drive(steps)


PARTS = {f.__name__: f for f in (chip, none, hub, hostile, swaps, drive, killed, camera, stock)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", help="folder for the pictures and logs")
    p.add_argument("--parts", default="chip,none", help="of " + ",".join(PARTS))
    p.add_argument("--swaps", type=int, default=24)
    p.add_argument("--minutes", type=float, default=30, help="of the drive")
    p.add_argument("--rounds", type=int, default=20, help="of damaged pictures")
    p.add_argument("--seed", type=int, default=1, help="for what happens by chance")
    args = p.parse_args()
    args.out = os.path.abspath(args.out)
    if set(args.parts.split(",")) - set(PARTS):
        p.error("the parts are " + ",".join(PARTS))
    problems = []
    for part in args.parts.split(","):
        print("==== " + part, flush=True)
        problems += ["%s: %s" % (part, text) for text in PARTS[part](args)]
    print("went wrong: " + "; ".join(problems) if problems else "all as it should be")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
