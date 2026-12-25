#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for a telephone with Android Auto, to test our own receiver (aa-receiver --insecure). It says nothing about
what the genuine app would do.

By itself it is a telephone that one can use: it draws its screens (music, a drive through a made-up town, calls, an
assistant, test values), codes them to H.264 as they change, and obeys the radio's touches, keys and sensors.
With --video or --sound it plays these files instead, and writes down what the radio says.

Usage: stand_in_app.py SOCKET [--control SOCKET] [--events FILE] [--ffmpeg PROGRAM]
       stand_in_app.py SOCKET [--video FILE.h264] [--sound FILE.raw] [--mic FILE.raw]
       stand_in_app.py --headless --script FILE         the screens without a radio
       stand_in_app.py --tell CONTROL_SOCKET COMMAND    presses things in one that runs; "help" lists them

A --video file is H.264 with one slice group a picture ("ffmpeg ... -bf 0 -bsf:v h264_metadata=aud=insert"), --sound
48 kHz, two voices, 16 bits. The telephone needs python3-numpy, libcairo2 and ffmpeg with libx264 (names of Ubuntu's
packages); both need python3-cryptography. See STAND-IN-PHONE.md beside this file."""
import argparse
import json
import re
import signal
import socket
import struct
import sys
import threading
import time

from phone import encoder
from phone.session import MIC, MIC_REQUEST, REFUSALS, SENSOR, SENSORS, INPUT, KINDS, Session, User, aa_phone    # noqa: F401
from phone.wire import first, numbers, pack, unpack, varint                                             # noqa: F401

VIDEO_FPS = 30


def pictures(stream):
    """The access units of an H.264 stream with access unit delimiters"""
    starts = [m.start() for m in re.finditer(rb"\x00\x00\x00\x01\x09", stream)] + [len(stream)]
    return [stream[a:b] for a, b in zip(starts, starts[1:])]


class Files(User):
    """Plays ready-made files"""
    def __init__(self, log, args):
        self.log = log
        self.mic = open(args.mic, "wb", 0) if args.mic else None
        self.video = pictures(open(args.video, "rb").read()) if args.video else []
        self.sound = open(args.sound, "rb").read() if args.sound else b""
        self.seen, self.may_play = threading.Event(), threading.Event()
        self.samples = self.loudest = 0

    def begun(self, s):
        self.seen.clear()
        self.may_play.clear()
        self.samples = self.loudest = 0
        s.say(0, 18, pack((1, 1)))                                          # the sound, please

    def opened(self, s, channel, kind, what):
        if kind == SENSOR:
            for n, sensor in what:
                s.say(channel, 0x8001, pack((1, first(unpack(sensor), 1)), (2, 0)))
        elif kind == INPUT:
            s.say(channel, 0x8002, pack(*((1, v) for v in numbers(what, 1))))

    def ready(self, s, channel, what):
        video = first(what, 1) == 3
        if video or first(what, 2) == 3:
            s.start(channel, channel)
            threading.Thread(target=self.play, args=(s, channel, video), daemon=True).start()

    def message(self, s, channel, kind, number, fields):
        if kind == MIC and number == 0x8003:
            s.say(channel, MIC_REQUEST, pack((1, 1), (2, 0), (3, 0), (4, 1)))
        elif not (kind == MIC and number == 0x8006):
            return super().message(s, channel, kind, number, fields)
        return True

    def heard(self, s, channel, data):
        samples = struct.unpack("<%dh" % (len(data) // 2), data[:len(data) // 2 * 2])
        self.samples += len(samples)
        self.loudest = max(self.loudest, *map(abs, samples)) if samples else self.loudest
        if self.mic:
            self.mic.write(data)

    def video_focus(self, s, focus, unasked):
        self.log("video focus: %d" % focus)
        self.seen.set() if focus == 1 else self.seen.clear()

    def sound_focus(self, s, state, unasked):
        self.log("sound focus: %d" % state)
        self.may_play.set() if state in (1, 2, 4, 6) else self.may_play.clear()

    def finger(self, action, x, y, count=1):
        self.log("touch %d at %d,%d" % (action, x, y))

    def key(self, code, down):
        self.log("key %d %s" % (code, "down" if down else "up"))

    def sensor(self, kind, values):
        self.log("sensor: %s %d" % (SENSORS.get(kind, kind), values[0] if values else 0))

    def ended(self, s):
        self.seen.set()
        self.may_play.set()
        self.log("microphone: %.2f s, loudest %d" % (self.samples / 16000, self.loudest))
        for channel, flow in sorted(s.flows.items()):
            if flow.acked:
                self.log("channel %d: %d messages acknowledged" % (channel, flow.acked))

    def play(self, s, channel, video):
        """Sends as fast as a phone does it: by the clock, and never more than the radio allows"""
        parts = self.video if video else [self.sound[i:i + 8192] for i in range(0, len(self.sound), 8192)]
        step = 1 / VIDEO_FPS if video else 8192 / 192000
        start, late = time.monotonic(), 0
        try:
            for i, part in enumerate(parts):
                gate = self.seen if video else self.may_play
                if not gate.is_set():
                    gate.wait()
                    start = time.monotonic() - i * step
                if not s.flows[channel].wait():
                    return
                wait = start + i * step - time.monotonic()
                if wait > 0:
                    time.sleep(wait)
                late = max(late, -wait)
                s.media(channel, part, i * step)
            if parts:
                self.log("channel %d: %d messages sent in %.1f s, at most %.2f s late"
                         % (channel, len(parts), time.monotonic() - start, late))
        except (OSError, ValueError):
            pass


class Cable:
    """Plugs the telephone in again and again; control.py can pull it"""
    def __init__(self, args, log, user):
        self.args, self.log, self.user, self.refuse = args, log, user, args.refuse
        self.link, self.here, self.over = None, threading.Event(), threading.Event()
        self.here.set()

    def stay_away(self): self.here.clear()                                  # noqa: E704
    def come_back(self): self.here.set()                                    # noqa: E704

    def cut(self):
        try:
            self.link.shutdown(socket.SHUT_RDWR)
        except (OSError, AttributeError):
            pass

    def quit(self):
        self.over.set()
        self.here.set()
        self.cut()

    def run(self):
        while not self.over.is_set():
            self.here.wait()
            with socket.socket(socket.AF_UNIX) as link:
                self.link = link
                try:
                    link.connect(self.args.socket)
                except OSError:
                    self.over.wait(.3)
                    continue
                if self.over.is_set():
                    return
                self.log("the telephone is plugged in")
                try:
                    Session(link, self.log, self.user, self.args.radio_cert, self.refuse, self.args.leave_out).run()
                except (EOFError, OSError):
                    self.log("the link has ended")
                except (ValueError, KeyError, IndexError, struct.error) as error:
                    self.log("the link makes no sense: %r" % error)
            if self.args.once:
                return
            self.over.wait(aa_phone.AGAIN_AFTER)


def tell(path, words):
    """One command to an app that runs. The status for the shell"""
    with socket.socket(socket.AF_UNIX) as s:
        try:
            s.connect(path)
        except OSError as error:
            print("%s: %s" % (path, error.strerror), file=sys.stderr)
            return 2
        with s.makefile("rw") as f:
            f.write(" ".join(json.dumps(w) if " " in w else w for w in words) + "\n")
            f.flush()
            answer = json.loads(f.readline() or '{"ok": false, "error": "the app has ended"}')
    result = answer.get("result")
    if result is not None:
        print(result if isinstance(result, str) else json.dumps(result, indent=1))
    if not answer["ok"]:
        print(answer["error"], file=sys.stderr)
    return 0 if answer["ok"] else 1


def arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("socket", nargs="?", help="where the radio's USB plug is: \"cmc-vm phone plug\" prints it")
    for name, text in (("video", "H.264 to show"), ("sound", "sound to play"), ("log", "instead of the screen"),
                       ("mic", "file for what the microphone hears: raw, 16 bit, 16 kHz, mono"),
                       ("radio-cert", "take only a radio with this certificate, or one signed with it"),
                       ("control", "make this UNIX socket for commands"), ("script", "do the commands of this file, then end"),
                       ("events", "write what happens to this file, a line of JSON each"),
                       ("ffmpeg", "the program that codes the pictures (AA_FFMPEG, ffmpeg)")):
        parser.add_argument("--" + name, help=text)
    parser.add_argument("--once", action="store_true", help="end after the first session")
    parser.add_argument("--headless", action="store_true", help="without a radio, for --script or --control")
    parser.add_argument("--tell", nargs="+", metavar=("CONTROL", "COMMAND"), help="a command for an app that runs")
    parser.add_argument("--refuse", choices=REFUSALS, help="end the start of the session there")
    parser.add_argument("--leave-out", action="append", default=[], choices=sorted(KINDS.values()), help="do not open this kind of channel")
    parser.add_argument("--navigation", choices=("old", "new", "both"), default="old", help="form of the messages about turns (old)")
    parser.add_argument("--unasked", action="store_true", help="tell about turns also if the radio has not asked for it")
    parser.add_argument("--rate", type=int, default=30, help="pictures a second at most (30)")
    parser.add_argument("--window", type=int, default=2, help="pictures under way at most, if the radio allows more (2)")
    args = parser.parse_args()
    files = args.video or args.sound or args.mic
    if args.tell:
        return args
    if not args.socket and not args.headless:
        parser.error("name the radio's socket, or --headless")
    if files and (args.control or args.script or args.events or args.headless):
        parser.error("--control, --script, --events and --headless are for the telephone, not for --video, --sound and --mic")
    if not 1 <= args.rate <= 60 or args.window < 1:
        parser.error("--rate 1 to 60, --window 1 or more")
    return args


def main():
    args = arguments()
    if args.tell:
        return tell(args.tell[0], args.tell[1:])
    log = aa_phone.Log(args.log)
    if args.video or args.sound or args.mic:
        Cable(args, log, Files(log, args)).run()
        return 0
    from phone.app import Phone
    from phone.control import Control
    try:
        user = Phone(log, None if args.headless else encoder.find(args.ffmpeg), args.events, args.rate, args.window,
                     args.navigation, args.unasked)
        cable = Cable(args, log, user)
        control = Control(user, cable, log)
        if args.control:
            control.serve(args.control)
    except RuntimeError as error:
        print("stand_in_app.py: %s" % error, file=sys.stderr)
        return 1
    signal.signal(signal.SIGTERM, lambda *_: cable.quit())
    signal.signal(signal.SIGTTIN, signal.SIG_IGN)                           # in the background of a terminal: no commands typed
    status, thread = [], None
    if args.script:
        def run():
            status.append(0 if control.script(args.script) else 1)
            cable.quit()
        thread = threading.Thread(target=run, daemon=True)
        thread.start()
    elif sys.stdin and sys.stdin.isatty():
        threading.Thread(target=control.typed, args=(sys.stdin, print), daemon=True).start()
    try:
        cable.over.wait() if args.headless else cable.run()
    except KeyboardInterrupt:
        cable.quit()
    for _ in range(20):                                                     # "end" and "quit" want their answers
        time.sleep(.05)
        if not control.busy:
            break
    if thread:
        thread.join(2)
        if not status:                                                      # the session ended before the script
            log("the script was not finished")
            return 1
    return status[0] if status else 0


if __name__ == "__main__":
    sys.exit(main())
