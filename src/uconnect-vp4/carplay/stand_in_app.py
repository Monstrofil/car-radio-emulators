#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The stand-in telephone of ../android-auto as an iPhone: the same screens, music, drive, calls and assistant that one can use and
press things in, but over CarPlay by the USB cable. What goes over the cable is iphone_usb.py's and stand_in_iphone.py's, and what they
say about themselves holds here too: it shows that our receiver works in the radio, and says nothing about an iPhone.

What this one decides, where CarPlay's public description leaves it open: it takes the screen when a session begins; music takes
the main sound for good; a call or the assistant takes main sound and screen for a while; directions come as the second sound. A
call has a voice here (a tone), since CarPlay carries it.

Usage: stand_in_app.py SOCKET --trust TEST.PEM [--state FILE] [--control SOCKET] [--events FILE] [--ipod] [--no-change]
       ../android-auto/stand_in_app.py --tell CONTROL_SOCKET COMMAND    presses things in it; "help" lists them
SOCKET is what "cmc-vm otg" prints. TEST.PEM is the certificate of the radio's test chip, see make-test-chip.sh."""
import argparse
import os
import plistlib
import signal
import socket
import struct
import sys
import threading
import time

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "../android-auto")]
import iphone_usb as usb                                            # noqa: E402
import stand_in_iphone as iphone                                    # noqa: E402
from phone import app, encoder, session as android                  # noqa: E402
from phone.control import Control                                   # noqa: E402
from phone.wire import first, pack                                  # noqa: E402

VIDEO, MUSIC, SPEECH, MICROPHONE, FINGER = 1, 2, 3, 4, 5            # channels, as the telephone knows them from Android Auto
SCREEN, SOUND = 1, 2                                                # what the phone writes down who has it
PHONE, RADIO = 1, 2
TAKE, GIVE_BACK, BORROW, BRING_BACK = 1, 2, 3, 4
FORMATS = {(16000, 1): 1 << 4, (24000, 1): 1 << 6, (48000, 1): 1 << 14, (48000, 2): 1 << 15}
SAMPLES, AHEAD = 352, .05                                           # in one packet; seconds that it is sent before its time
KEYS = {"Media keys": {1: 85, 2: 87, 3: 88}, "Telephone keys": {1: 5, 2: 6}}


class Out:
    """One stream of sound to the radio, and what its microphone sends back"""
    def __init__(self, s, kind, name, rate, voices, hear=None):
        self.s, self.kind, self.name, self.rate, self.voices, self.rest = s, kind, name, rate, voices, b""
        self.start, self.sent, self.over, sock, more = time.monotonic(), 0, False, None, {}
        if hear:
            sock = s.net.udp()
            more = {"input": True, "dataPort": sock.getsockname()[1]}
        got = s.stream(kind, audioType=name, audioFormat=FORMATS[rate, voices], **more)
        self.sound = iphone.Sound(s, got["dataPort"], got["id"], sock)
        if hear:
            threading.Thread(target=self.listen, args=(hear,), daemon=True).start()

    def listen(self, hear):
        while not self.over:
            try:
                hear(struct.pack("<%dh" % len(samples), *samples) if (samples := self.sound.hear(1)[1]) else b"")
            except socket.timeout:
                continue
            except (OSError, ValueError, EOFError, iphone.Wrong):
                return

    def put(self, data):
        """Goes by the clock"""
        data, size = self.rest + data, 2 * SAMPLES * self.voices
        if time.monotonic() > self.start + self.sent + .3:          # after a pause
            self.start = time.monotonic() - self.sent
        while len(data) >= size and not self.over:
            time.sleep(max(0, self.start + self.sent - AHEAD - time.monotonic()))
            try:
                self.sound.send(self.sound.packet(data[:size], self.voices))
            except (OSError, EOFError):
                if self.over:                                       # closed in the middle of a piece
                    return
                raise
            data, self.sent = data[size:], self.sent + SAMPLES / self.rate
        self.rest = data

    def close(self):
        self.over = True
        self.s.request("TEARDOWN", "/setup", {"streams": [{"type": self.kind}]})
        self.sound.sock.close()


class Session(iphone.Session):
    """A session that phone/app.py can use like one of Android Auto: the same calls, with the numbers from there"""
    def __init__(self, port, chip, identity, log, net, user, cable):
        self.line = threading.RLock()                               # the control connection, and who has what
        super().__init__(port, chip, identity, log, net)
        self.user, self.cable = user, cable
        self.over, self.picture, self.main, self.second, self.voice = False, None, None, None, None
        self.leaving = False                                        # the radio may close its end before its answer is read here
        self.who = {SCREEN: [RADIO, RADIO], SOUND: [RADIO, RADIO]}  # now, and for good
        self.borrowed, self.lent, self.down, self.devices = set(), set(), False, {}
        mode = pack((1, 1), (3, 0), (4, 0), (5, 175))               # 800x480, all of it seen
        self.kinds = {VIDEO: (android.SINK, [(1, 3), (4, mode)]),
                      MUSIC: (android.SINK, [(1, 1), (2, android.STREAM_MUSIC), (3, pack((1, 48000), (2, 16), (3, 2)))]),
                      SPEECH: (android.SINK, [(1, 1), (2, android.STREAM_SPEECH), (3, pack((1, 16000), (2, 16), (3, 1)))]),
                      MICROPHONE: (android.MIC, []), FINGER: (android.INPUT, [(2, pack((1, 800), (2, 480)))])}
        self.open = set(self.kinds)
        self.flows = {c: android.Flow(4, lambda: self.over) for c in (VIDEO, MUSIC, SPEECH)}

    alive = property(lambda self: not self.over)

    def request(self, *args, **more):
        with self.line:
            return super().request(*args, **more)

    # ---- the session ----

    def begin(self, known):
        """@known: called when the radio is paired for the first time"""
        if "radio" not in self.identity:
            self.pair_setup()
            known()
        self.pair_verify()
        self.auth_setup()
        info = self.request("GET", "/info")
        screen = info["displays"][0]
        self.size = screen["widthPixels"], screen["heightPixels"]
        self.devices = {d["uuid"]: d["name"] for d in info["hidDevices"]}
        self.log("the radio wants a picture of %dx%d" % self.size)
        if self.size != (800, 480):
            self.user.mistake(self, "a picture of %dx%d" % self.size)
        self.setup()
        self.request("RECORD", "/setup")

    def run(self):
        """Until the end of the session"""
        try:
            self.user.begun(self)
            self.change(SCREEN, PHONE, PHONE)
            for channel in FINGER, MICROPHONE:
                self.user.opened(self, channel, *self.kinds[channel])
            for channel in MUSIC, SPEECH, VIDEO:
                self.user.ready(self, channel, self.kinds[channel][1])
            self.user.video_focus(self, 1, False)
            while not self.over:
                try:
                    first_line, headers, body = self.event.read(2)
                except socket.timeout:
                    self.request("POST", "/feedback")
                    continue
                self.command(first_line, headers, plistlib.loads(body, fmt=plistlib.FMT_BINARY))
        except (OSError, EOFError):
            if not self.over and not self.leaving:
                raise                                               # else it is our own end
        finally:
            self.over = True
            for flow in self.flows.values():
                flow.came(0)
            self.user.ended(self)
            self.close()

    def end(self, reason=1):
        """The phone leaves CarPlay, but is still plugged in"""
        self.leaving = True
        try:
            self.request("TEARDOWN", "/setup")
        except (OSError, EOFError, iphone.Wrong):
            pass
        self.over = True

    def cut(self):
        self.cable.close()

    # ---- who has what ----

    def modes_list(self):
        return {"appStates": [], "resources": [{"resourceID": n, "entity": now, "permanentEntity": good} for n, (now, good) in self.who.items()]}

    def change(self, thing, now, good):
        with self.line:
            if self.who[thing] == [now, good]:
                return False
            self.who[thing] = [now, good]
            self.request("POST", "/command", {"type": "modesChanged", "params": self.modes_list()})
        return True

    def has(self, thing):
        return self.who[thing][0] == PHONE

    def lend_screen(self, why, on):
        """A call and the assistant want to be seen"""
        with self.line:
            (self.lent.add if on else self.lent.discard)(why)
            now, good = self.who[SCREEN]
            if SCREEN in self.borrowed or not self.change(SCREEN, PHONE if self.lent else good, good):
                return
        self.user.video_focus(self, 1 if self.has(SCREEN) else 2, False)

    # ---- what the radio says ----

    def command(self, first_line, headers, p):
        kind, answer, then = p["type"], None, []
        if first_line != "POST /command RTSP/1.0":
            self.user.mistake(self, first_line)
        if kind == "requestUI":
            with self.line:
                refused = SCREEN in self.borrowed
            if not refused:
                then = [lambda: self.change(SCREEN, PHONE, PHONE), lambda: self.user.video_focus(self, 1, False)]
        elif kind == "changeModes":
            for r in p["params"]["resources"]:                      # before "line" is held: who has the telephone's lock may wait for it
                self.user.event("transfer", what={SCREEN: "screen", SOUND: "sound"}.get(r["resourceID"], r["resourceID"]), how=r["transferType"])
            with self.line:
                for r in p["params"]["resources"]:
                    then += self.transfer(r["resourceID"], r["transferType"])
                answer = {"status": 0, "params": self.modes_list()}
        elif kind == "forceKeyFrame":
            then = [self.whole_picture]
        elif kind == "hidSendReport":
            then = [lambda: self.report(self.devices.get(p["uuid"]), p["hidReport"])]
        else:
            self.user.mistake(self, "command " + kind)
        out = plistlib.dumps(answer, fmt=plistlib.FMT_BINARY) if answer else b""
        head = "RTSP/1.0 200 OK\r\nCSeq: %s\r\n" % headers["CSeq"]
        head += "Content-Type: %s\r\nContent-Length: %d\r\n" % (iphone.PLIST, len(out)) if out else ""
        self.event.send(head.encode() + b"\r\n" + out)
        for act in then:
            act()

    def transfer(self, thing, how):
        """The radio takes or borrows. What is to be done about it, when it has its answer"""
        now, good = self.who[thing]
        if how == TAKE:
            self.who[thing] = [RADIO, RADIO]
        elif how == BORROW:
            self.borrowed.add(thing)
            self.who[thing] = [RADIO, good]
        elif how == BRING_BACK:
            self.borrowed.discard(thing)
            self.who[thing] = [PHONE if thing == SCREEN and self.lent else good, good]
        after = self.who[thing][0]
        if thing == SCREEN:
            return [lambda: self.user.video_focus(self, 1 if after == PHONE else 2, True)] if after != now else []
        if how in (TAKE, BORROW):                                   # no stream is left that could be heard
            return [self.no_main, lambda: self.user.sound_focus(self, 3 if how == TAKE or good != PHONE else 5, True)] if now == PHONE else []
        return [lambda: self.user.sound_focus(self, 1, True)] if after == PHONE and now != PHONE else []

    def whole_picture(self):
        self.user.event("whole_picture_wanted")
        with self.user.lock:
            self.user.fresh = True
            self.user.touch_up()

    def report(self, device, data):
        if device == "Touch screen":
            down, x, y = struct.unpack("<BHH", data)
            action = 1 if not down else 2 if self.down else 0
            self.down = bool(down)
            if max(x, y) > 32767:
                self.user.mistake(self, "a touch at %d, %d of 32767" % (x, y))
            if action == 0 and not self.has(SCREEN):
                self.user.mistake(self, "a touch while the radio has the screen")
            self.user.finger(action, round(x * 799 / 32767), round(y * 479 / 32767))
        elif data[0]:
            code = KEYS.get(device, {}).get(data[0])
            if code:
                self.user.key(code, True)
                self.user.key(code, False)
            else:
                self.user.mistake(self, "key %d of device %s" % (data[0], device))

    # ---- what the telephone says, in Android Auto's words ----

    def say(self, channel, number, data):
        pass                                                        # what CarPlay has no public words for

    def start(self, channel, number):
        return not self.over

    def tell(self, channel, number, *fields):
        if self.over:
            return False
        try:
            if channel == 0 and number == 18:
                self.wish(first(fields, 1))
            elif channel == VIDEO and number == android.FOCUS_REQUEST:
                to = PHONE if first(fields, 2) == 1 else RADIO
                if SCREEN not in self.borrowed and self.change(SCREEN, to, to):
                    self.user.video_focus(self, 1 if to == PHONE else 2, False)
            elif channel == MUSIC and number == android.STOP:
                with self.line:
                    if self.main and self.main.name == "media":
                        self.no_main()
            elif channel == SPEECH and number == android.STOP:
                self.no_second()
            elif channel == MICROPHONE and number == android.MIC_REQUEST:
                self.voice = first(fields, 1) == 1                  # the stream has it all the time
        except (OSError, EOFError, ValueError, iphone.Wrong) as error:
            self.log("the radio does not take that: %r" % error)
            return False
        return True

    def wish(self, what):
        """For sound: 1 music, 2 the assistant, 3 directions, 4 no more"""
        good, answer = self.who[SOUND][1], {1: 1, 2: 2, 3: 7, 4: 3}[what]
        if what == 1:
            if SOUND in self.borrowed:
                answer = 5
            else:
                if self.main and self.main.name != "media":
                    self.no_main()
                self.change(SOUND, PHONE, PHONE)
        elif what == 2:
            if SOUND in self.borrowed:
                answer = 3
            else:
                self.change(SOUND, PHONE, good)
                self.new_main("speechRecognition", 24000, 1, lambda data: self.voice and self.user.heard(self, MICROPHONE, data))
        elif what == 4:
            self.no_second()
            if self.main and self.main.name != "media":
                self.no_main()
            if SOUND not in self.borrowed:
                self.change(SOUND, good, good)
        self.user.sound_focus(self, answer, False)

    # ---- the streams ----

    def new_main(self, name, rate, voices, hear=None):
        with self.line:
            if not self.main or self.main.name != name:
                self.no_main()
                self.main = Out(self, 100, name, rate, voices, hear)
            return self.main

    def no_main(self):
        with self.line:
            if self.main and not self.over:
                self.main.close()
            self.main = None

    def no_second(self):
        with self.line:
            if self.second and not self.over:
                self.second.close()
            self.second = None

    def media(self, channel, data, when=None):
        flow = self.flows[channel]
        flow.went()
        try:
            if channel == VIDEO:
                self.show(data)
            elif channel == MUSIC:
                if self.has(SOUND):
                    self.new_main("media", 48000, 2).put(data)
            elif self.main and self.main.name == "speechRecognition":
                self.main.put(stretch(data, 24000))
            else:
                with self.line:
                    self.second = self.second or Out(self, 101, "default", 48000, 1)
                self.second.put(stretch(data, 48000))
        except (EOFError, iphone.Wrong) as error:
            raise OSError(str(error)) from None
        flow.came(1)                                                # there is no other acknowledgement than TCP's
        self.user.acknowledged(self, channel)

    def show(self, data):
        parts = {}
        for unit in iphone.units(data):
            parts.setdefault(unit[0] & 31, []).append(unit)
        if not self.picture:
            got = self.stream(110)
            self.picture = iphone.Picture(self, got["dataPort"], got["id"])
        if 7 in parts:
            self.picture.settings(parts[7][0], parts[8][0], *self.size)
        self.picture.picture(*parts.get(5, []), *parts.get(1, []))

    # ---- calls ----

    def call(self, what):
        try:
            if what in ("ringing", "dialling"):
                self.lend_screen("call", True)
            if what in ("answered", "dialling"):
                good = self.who[SOUND][1]
                if SOUND not in self.borrowed and not (self.main and self.main.name == "telephony"):
                    self.change(SOUND, PHONE, good)
                    self.heard = [0, 0]
                    self.new_main("telephony", 16000, 1, self.caller_hears)
                    threading.Thread(target=self.talk, args=(self.main,), daemon=True).start()
            elif what in ("ended", "refused"):
                if self.main and self.main.name == "telephony":
                    self.no_main()
                    self.user.event("call_sound", seconds=round(self.heard[0] / 16000, 2), peak=self.heard[1])
                    self.change(SOUND, self.who[SOUND][1], self.who[SOUND][1])
                self.lend_screen("call", False)
        except (OSError, EOFError, ValueError, iphone.Wrong) as error:
            self.log("the radio does not take the call: %r" % error)

    def caller_hears(self, data):
        self.heard[0] += len(data) // 2
        self.heard[1] = max(self.heard[1], *(abs(v) for v in struct.unpack("<%dh" % (len(data) // 2), data)))

    def talk(self, out):
        """The voice at the other end: a tone that comes and goes"""
        np, at = app.sound.np, 0
        try:
            while not out.over and not self.over:
                t = np.arange(at, at + SAMPLES) / 16000
                out.put((20000 * np.sin(2 * np.pi * 440 * t) * (t % 1 < .7)).astype("<i2").tobytes())
                at += SAMPLES
        except (OSError, EOFError):
            pass


def stretch(data, rate):
    """Speech of 16000 Hz for a stream with another rate"""
    np = app.sound.np
    samples = np.frombuffer(data, "<i2")
    count = len(samples) * rate // 16000
    return np.interp(np.arange(count) * 16000 / rate, np.arange(len(samples)), samples).astype("<i2").tobytes()


class Phone(app.Phone):
    """The telephone behind the screens. In CarPlay it is the phone that brings a call or the assistant before the user"""
    def calls_changed(self, what):
        super().calls_changed(what)
        if self.session:
            self.session.call(what)

    def talk(self):
        with self.lock:
            before = self.voice
            super().talk()
            if self.voice and not before and self.session:
                self.session.lend_screen("assistant", True)

    def finish_voice(self, text):
        with self.lock:
            before = self.voice
            super().finish_voice(text)
            if before and self.session:
                self.session.lend_screen("assistant", False)


class Plug:
    """Plugs the telephone in again and again; phone/control.py can pull it"""
    def __init__(self, args, log, user):
        self.args, self.log, self.user, self.refuse, self.cable = args, log, user, None, None
        self.chip, self.identity = iphone.Chip(args.trust), iphone.load_identity(args.state)
        self.here, self.over = threading.Event(), threading.Event()
        self.here.set()

    def stay_away(self): self.here.clear()                          # noqa: E704

    def come_back(self): self.here.set()                            # noqa: E704

    def cut(self):
        if self.cable:
            self.cable.close()

    def quit(self):
        self.over.set()
        self.here.set()
        self.cut()

    def save(self):
        if self.args.state:
            iphone.save_identity(self.args.state, self.identity)

    def run(self):
        while not self.over.is_set():
            self.here.wait()
            try:
                self.cable = cable = usb.Cable(self.args.socket, stage=self.stage, ipod=self.args.ipod)
            except OSError:
                self.over.wait(.3)
                continue
            try:
                self.plugged(cable)
            except (EOFError, OSError) as error:
                self.log("the link has ended: %s" % error)
            except (iphone.Wrong, ValueError, KeyError, IndexError, struct.error) as error:
                self.log("the link makes no sense: %r" % error)
                self.user.event("error", what=str(error))
            finally:
                cable.close()
            self.over.wait(.5)

    def stage(self, name):
        self.log("USB: " + name)
        self.user.event("usb", stage=name)

    def plugged(self, cable):
        """The radio takes the port back at the end; then it finds an ordinary device again, for which the plug goes out and in here"""
        if not self.args.no_change:
            cable.plug()
            while not cable.left.wait(.2):
                if cable.closed:
                    raise EOFError("unplugged")
            time.sleep(.05)
        cable.attach()
        radio = usb.Radio(cable)
        pipe = usb.Pipe(cable, radio.iap2)
        radio.card_on()
        net = usb.Net(radio)
        iphone.authenticate(iphone.Link(pipe), self.chip, self.log)
        port = net.names.look()[1]
        while True:
            s = Session(port, self.chip, self.identity, self.log, net, self.user, cable)
            try:
                s.begin(self.save)
                s.run()
            finally:
                s.over = True
            self.log("the session is over, the telephone stays plugged in")
            net.names.invited.clear()
            while not net.names.invited:
                if net.over or cable.closed or not cable.pulled:
                    raise EOFError("the radio is off the bus")
                time.sleep(.1)
            self.log("the radio invites the telephone")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("socket")
    parser.add_argument("--trust", required=True, help="the test chip's certificate")
    for name, text in (("state", "file for the phone's own key and the radio that it knows"), ("log", "instead of the screen"),
                       ("control", "make this UNIX socket for commands"), ("events", "write what happens to this file, a line of JSON each"),
                       ("ffmpeg", "the program that codes the pictures (AA_FFMPEG, ffmpeg)")):
        parser.add_argument("--" + name, help=text)
    parser.add_argument("--no-change", action="store_true", help="the radio is a device from the beginning")
    parser.add_argument("--ipod", action="store_true", help="has the interfaces of an iPod for a radio without CarPlay")
    parser.add_argument("--rate", type=int, default=30, help="pictures a second at most (30)")
    parser.add_argument("--baseline", action="store_true", help="simpler pictures, as Android Auto's. Otherwise as Apple asks for: High Profile, full range")
    args = parser.parse_args()
    log = android.aa_phone.Log(args.log)
    try:
        user = Phone(log, encoder.find(args.ffmpeg), args.events, args.rate, ignore_margins=True)
        if not args.baseline:
            user.coding = {"profile": "high", "full": True}
        plug = Plug(args, log, user)
        control = Control(user, plug, log)
        if args.control:
            control.serve(args.control)
    except RuntimeError as error:
        print("stand_in_app.py: %s" % error, file=sys.stderr)
        return 1
    signal.signal(signal.SIGTERM, lambda *_: plug.quit())
    try:
        plug.run()
    except KeyboardInterrupt:
        plug.quit()
    for _ in range(20):                                             # "quit" wants its answer
        time.sleep(.05)
        if not control.busy:
            break
    return 0


if __name__ == "__main__":
    sys.exit(main())
