# SPDX-License-Identifier: GPL-2.0-or-later
"""What the telephone shows, in a design of our own. Everything is laid out for 640x480 units; draw.Layout fits it into the
part of the picture that the radio shows.

draw() also notes where one can touch, as targets with names: "press NAME" of the control socket goes by them."""
import math
import threading
import time

from . import route
from .draw import Layout
from .session import FOCUS_NAMES, KEYS

DAY = {"ground": "#e6eaee", "panel": "#ffffff", "bar": "#cfd7de", "text": "#14202b", "faint": "#55636f", "accent": "#0a6a94",
       "on": "#ffffff", "land": "#dfe6d8", "park": "#b9d8ac", "water": "#9cc9e6", "edge": "#b2bcc4", "street": "#ffffff", "way": "#1f78c8"}
NIGHT = {"ground": "#0e141a", "panel": "#1e2933", "bar": "#17212a", "text": "#f2f6f9", "faint": "#a3b1bd", "accent": "#45b4de",
         "on": "#08131a", "land": "#17212a", "park": "#1d3a2a", "water": "#17405a", "edge": "#0c1218", "street": "#45535f", "way": "#4aa8f0"}
RED, GREEN = "#c23a3a", "#2b8a4e"
TILES = [("music", "Music", "music", "#b8405a"), ("map", "Map", "map", "#2c7d50"), ("contacts", "Phone", "phone", "#2d68ad"),
         ("voice", "Assistant", "mic", "#6f4a9f"), ("test", "Test", "test", "#55626e"), ("car", "Car radio", "car", "#96591f")]
COVERS = [("#14506e", "#f2b84b", "#e56b4e"), ("#5a3d2b", "#d9c38f", "#7fae8c"), ("#2d2f55", "#e8e3f0", "#c85f7d"),
          ("#7a2230", "#efc9a0", "#2c4b5f"), ("#1f5a45", "#f1e6b8", "#e08a3c"), ("#444c55", "#ffffff", "#45b4de")]
CONTACTS = [("Ada Sample", "+15550101", "Mobile"), ("Ben Placeholder", "+15550102", "Home"), ("Carla Testcase", "+15550103", "Work"),
            ("Dan Dummy", "+15550104", "Mobile"), ("Erin Example", "+15550105", "Mobile"), ("Workshop", "+15550106", "Work"),
            ("Frank Mockup", "+15550107", "Mobile")]
LETTERS = "qwertyuiop", "asdfghjkl", "zxcvbnm"
TOP, BOTTOM = 44, 400                                   # of what a screen has for itself
ZOOMS = .3, .5, .8, 1.3                                 # dots a metre


def clock(seconds):
    return "%d:%02d" % divmod(int(seconds), 60)


class Target:
    def __init__(self, name, box, act, slide=False):
        self.name, self.box, self.act, self.slide = name, box, act, slide

    def __contains__(self, point):
        x, y, w, h = self.box
        return x <= point[0] < x + w and y <= point[1] < y + h


class Screens:
    def __init__(self, phone):
        self.phone, self.name, self.before = phone, "home", []
        self.targets, self.pressed, self.ring = [], None, None
        self.page, self.zoom, self.typed = 0, 2, ""
        self.c, self.t = None, DAY

    # ---- where we are ----

    def show(self, name):
        if name == self.name:
            return
        if name == "home":
            self.before = []
        elif name in self.before:                           # there again: what came after it is left behind
            del self.before[self.before.index(name):]
        elif self.name not in ("search", "voice"):
            self.before.append(self.name)
        self.name, self.page, self.ring = name, 0, None
        self.phone.event("screen", name=name)
        self.phone.touch_up()

    def back(self):
        self.show(self.before[-1] if self.before else "home")

    def drive(self):
        """The car drives or stands: no keyboard and shorter lists while driving"""
        self.page = 0
        if self.name == "search" and self.phone.driving & 2:
            self.back()
            self.phone.message_shown("Keyboard", "Closed while driving")

    @property
    def rows(self):
        return 3 if self.phone.driving else 4

    # ---- finger and knob ----

    def target(self, name):
        return next((t for t in reversed(self.targets) if t.name == name), None)

    def finger(self, action, x, y):
        hit = next((t for t in reversed(self.targets) if (x, y) in t), None)
        if action == 0:
            self.pressed, self.ring = hit and hit.name, None
        held = self.pressed and self.target(self.pressed)
        if held and held.slide:
            held.act(max(0, min(1, (x - held.box[0]) / held.box[2])))
        elif action == 2 and hit is not held:
            self.pressed = None
        elif action == 1 and held and hit is held:
            self.press(held.name)
        if action == 1:
            self.pressed = None

    def press(self, name):
        """False: there is no such target now"""
        t = self.target(name)
        if t:
            self.phone.event("press", target=name)
            t.act(*(.5,) * t.slide)
            self.phone.touch_up()
        return bool(t)

    def knob(self, way):
        """The focus goes to the nearest target in this direction"""
        now = self.target(self.ring) if self.ring else None
        if way == "enter":
            if now:
                self.press(now.name)
            return
        if not now:
            self.ring = self.targets[0].name if self.targets else None
            return
        dx, dy = {"up": (0, -1), "down": (0, 1), "left": (-1, 0), "right": (1, 0)}[way]

        def middle(t):
            return t.box[0] + t.box[2] / 2, t.box[1] + t.box[3] / 2
        x, y = middle(now)
        found = []
        for t in self.targets:
            a, b = middle(t)
            along, aside = (a - x) * dx + (b - y) * dy, abs((a - x) * dy) + abs((b - y) * dx)
            if along > 8:
                found.append((along + 2 * aside, t.name))
        self.ring = min(found)[1] if found else self.ring

    def button(self, name, x, y, w, h, act, colour=None, label="", icon=None, ink=None, size=24, slide=False):
        """A place to touch, with what it looks like"""
        t, c = self.t, self.c
        colour, ink = colour or t["panel"], ink or t["text"]
        c.round(x, y, w, h, colour)
        if self.pressed == name:
            c.round(x, y, w, h, t["accent"], alpha=.45)
        if self.ring == name:
            c.round(x + 2, y + 2, w - 4, h - 4, colour, alpha=0, edge=t["accent"], edge_width=5)
        if icon and label:
            c.icon(icon, x + h * .45, y + h / 2, h * .42, ink)
            c.text(x + h * .8, y + h / 2, label, size, ink, True, width=w - h * .8 - 10)
        elif icon:
            c.icon(icon, x + w / 2, y + h / 2, min(w, h) * .5, ink)
        elif label:
            c.text(x + w / 2, y + h / 2, label, size, ink, True, .5, w - 12)
        self.targets.append(Target(name, (x, y, w, h), act, slide))

    # ---- the whole picture ----

    def draw(self, c):
        p = self.phone
        self.t, self.targets = NIGHT if p.dark else DAY, []
        c.clear("#000000")
        x, y, w, h = p.visible()
        # what no radio should show: a sign that the margin is not cut off
        c.text(x / 2, p.height / 2, "margin", 18, "#606060", align=.5)
        self.c = c = Layout(c, (x, y, w, h), p.unit)
        c.save()
        c.rectangle(0, 0, 640, 480)
        c.clip()
        c.rect(0, 0, 640, 480, self.t["ground"])
        getattr(self, "draw_" + self.name)()
        self.strip()
        self.bar()
        if p.note:
            self.message()
        if p.call and p.call["state"] == 4:
            self.incoming()
        if self.name == "test":
            self.crosshair()
        c.restore()

    def strip(self):
        c, t, p = self.c, self.t, self.phone
        titles = {"home": "Stand-in phone", "library": "Songs", "places": "Where to?", "search": "Search", "contacts": "Contacts",
                  "voice": "Assistant", "test": "Test", "music": "Music", "map": "Map", "call": "Call"}
        c.rect(0, 0, 640, 40, t["bar"])
        c.text(14, 20, time.strftime("%H:%M"), 24, t["text"], True)
        c.text(320, 20, titles[self.name], 22, t["text"], align=.5)
        if p.driving:
            c.round(452, 6, 82, 28, t["accent"], 8)
            c.text(493, 20, "driving", 18, t["on"], True, .5)
        for i in range(4):
            c.rect(546 + 9 * i, 28 - 5 * i, 6, 4 + 5 * i, t["text"], 1 if i < 3 else .3)
        c.round(594, 12, 30, 16, t["bar"], 3, edge=t["text"], edge_width=2)
        c.rect(597, 15, 24 * p.battery / 100, 10, t["text"])

    def bar(self):
        """At the bottom of every screen: home, what goes on elsewhere, the assistant"""
        c, t, p = self.c, self.t, self.phone
        c.rect(0, 402, 640, 78, t["bar"])
        self.button("home", 6, 408, 100, 66, lambda: self.show("home"), icon="home")
        self.button("talk", 534, 408, 100, 66, p.talk, icon="mic", colour="#6f4a9f", ink="#ffffff")
        if p.call and p.call["state"] == 1 and self.name != "call":
            self.button("call", 114, 408, 412, 66, lambda: self.show("call"), GREEN, "%s  %s" % (clock(p.call_seconds()), p.call["name"]),
                        "phone", "#ffffff")
        elif p.guide and self.name != "map":
            step = p.guide.step
            self.button("map", 114, 408, 412, 66, lambda: self.show("map"))
            self.sign(step, 150, 439, 46, t["text"], t["faint"])
            c.text(186, 441, route.shown(p.guide.distance)[2], 28, t["text"], True)
            c.text(306, 441, step.road, 22, t["faint"], width=210)
        else:
            song = p.song()
            self.button("music", 114, 408, 330, 66, lambda: self.show("music"))
            c.text(130, 428, song.title, 22, t["text"], True, width=300)
            c.text(130, 456, song.artist, 19, t["faint"], width=300)
            self.button("play_bar", 450, 408, 76, 66, lambda: p.play(not p.wish), icon="pause" if p.wish else "play")

    def sign(self, step, x, y, size, colour, faint):
        if step.end:
            self.c.icon("flag", x, y, size, colour)
        elif step.exit:
            self.c.roundabout(step.angle, x, y, size, colour, faint)
            self.c.text(x, y - size * .04, str(step.exit), size * .3, colour, True, .5)
        else:
            self.c.turn(step.angle, x, y, size, colour)

    # ---- home ----

    def draw_home(self):
        p = self.phone
        for i, (name, label, icon, colour) in enumerate(TILES):
            x, y = 16 + i % 3 * 206, 54 + i // 3 * 174
            act = p.screen_to_radio if name == "car" else lambda name=name: self.show("call" if name == "contacts" and p.call else name)
            self.button("tile_" + name, x, y, 196, 164, act, colour)
            self.c.icon(icon, x + 98, y + 66, 84, "#ffffff")
            self.c.text(x + 98, y + 136, label, 26, "#ffffff", True, .5, 184)

    # ---- music ----

    def cover(self, c, number, x, y, s):
        """Circles and stripes, others for each song"""
        dark, light, third = COVERS[number % len(COVERS)]
        c.save()
        c.round_path(x, y, s, s, s * .05)
        c.clip()
        c.rect(x, y, s, s, dark)
        for i in range(5):
            r = s * (.62 - .11 * i)
            c.circle(x + s * (.3 + .1 * (number % 4)), y + s * .62, r, light if i % 2 else third, .8 - .1 * i)
        for i in range(3):
            a = y + s * (.12 + .08 * i)
            c.line([(x, a + s * .02 * number), (x + s, a)], light, s * .025, .8)
        c.restore()

    def draw_music(self):
        c, t, p = self.c, self.t, self.phone
        song, at = p.song(), p.position
        c.save()
        c.translate(20, 58)
        self.cover(c, p.track, 0, 0, c.across(180))
        c.restore()
        c.text(220, 84, song.title, 32, t["text"], True, width=404)
        c.text(220, 126, song.artist, 26, t["text"], width=404)
        c.text(220, 162, song.album, 22, t["faint"], width=404)
        state = ("plays" if p.sounding else "waits" + (": " + ", ".join(sorted(p.holds)) if p.holds else " for the radio") if p.wish
                 else "pause")
        c.text(220, 206, "%d of %d, %s" % (p.track + 1, len(p.tracks), state), 22, t["faint"], width=404)
        done = 600 * at / song.seconds
        c.round(20, 262, 600, 12, t["edge"], 6)
        c.round(20, 262, max(12, done), 12, t["accent"], 6)
        c.circle(20 + max(6, done), 268, 14, t["accent"])
        c.text(20, 298, clock(at), 22, t["text"], True)
        c.text(620, 298, clock(song.seconds), 22, t["faint"], align=1)
        self.targets.append(Target("position", (20, 240, 600, 44), p.seek, True))
        self.button("songs", 20, 318, 104, 76, lambda: self.show("library"), icon="list")
        self.button("previous", 136, 318, 132, 76, lambda: p.next(-1), icon="previous")
        self.button("play", 280, 318, 164, 76, lambda: p.play(not p.wish), t["accent"], icon="pause" if p.wish else "play", ink=t["on"])
        self.button("next", 456, 318, 164, 76, lambda: p.next(1), icon="next")

    def list(self, name, items):
        """@items: (label, second line, icon, action). While driving only one page"""
        c, t, rows = self.c, self.t, self.rows
        high = (BOTTOM - TOP - 12) // rows
        more = len(items) > rows
        width = 520 if more else 616
        self.page = min(self.page, (len(items) - 1) // rows)
        for i, (label, second, icon, act) in enumerate(items[self.page * rows:][:rows]):
            y = TOP + 8 + i * high
            self.button("%s_%d" % (name, self.page * rows + i + 1), 12, y, width, high - 8, act)
            c.icon(icon, 52, y + (high - 8) / 2, 40, t["accent"])
            c.text(92, y + (high - 8) * .32, label, 26, t["text"], True, width=width - 92)
            c.text(92, y + (high - 8) * .72, second, 20, t["faint"], width=width - 92)
        if not more:
            return
        if self.phone.driving:
            for i, line in enumerate(("more", "when", "parked")):
                c.text(586, 190 + 26 * i, line, 20, t["faint"], align=.5)
            return
        pages = (len(items) - 1) // rows + 1

        def turn(by):
            self.page = (self.page + by) % pages
        self.button("up", 544, TOP + 8, 84, 130, lambda: turn(-1), icon="up")
        self.button("down", 544, BOTTOM - 142, 84, 130, lambda: turn(1), icon="down")
        c.text(586, 222, "%d of %d" % (self.page + 1, pages), 20, t["faint"], align=.5)

    def draw_library(self):
        p = self.phone

        def pick(number):
            p.next(0, number)
            p.play(True)
            self.show("music")
        self.list("song", [(s.title, "%s, %s" % (s.artist, clock(s.seconds)), "music", lambda i=i: pick(i)) for i, s in enumerate(p.tracks)])

    # ---- the map ----

    def go(self, place):
        self.phone.drive(place)
        self.show("map")

    def draw_places(self):
        def search():
            if self.phone.driving & 2:
                self.phone.message_shown("Keyboard", "Only when the car is parked")
            else:
                self.typed = ""
                self.show("search")
        self.list("place", [("Search", "with the keyboard", "list", search)] +
                  [(place[0], place[1], "flag", lambda place=place: self.go(place)) for place in route.PLACES])

    def draw_search(self):
        c, t = self.c, self.t
        c.round(12, TOP + 6, 616, 46, t["panel"], 10, edge=t["accent"])
        c.text(28, TOP + 29, (self.typed or "Name of a place") + ("|" if self.typed else ""), 24, t["text"] if self.typed else t["faint"])
        found = [p for p in route.PLACES if self.typed and self.typed in (p[0] + " " + p[1]).lower()]
        for i, place in enumerate(found[:2]):
            self.button("found_%d" % (i + 1), 12 + 312 * i, TOP + 60, 304, 62, lambda place=place: self.go(place), t["accent"], place[0], ink=t["on"])
        if not found:
            c.text(320, TOP + 90, "nothing found" if self.typed else "for example: mill", 22, t["faint"], align=.5)

        def write(letter):
            self.typed = (self.typed + letter)[:20]

        def remove():
            self.typed = self.typed[:-1]
        for row, letters in enumerate(LETTERS):
            for i, letter in enumerate(letters):
                self.button("key_" + letter, 12 + (0, 31, 62)[row] + 62 * i, TOP + 132 + 56 * row, 56, 50, lambda x=letter: write(x),
                            label=letter.upper())
        self.button("key_delete", 512, TOP + 132 + 112, 116, 50, remove, icon="back")
        self.button("key_space", 136, TOP + 132 + 168, 368, 50, lambda: write(" "), label="space")

    def draw_map(self):
        c, t, p = self.c, self.t, self.phone
        g = p.guide
        link, on = p.here
        x, y, heading = g.route.at(g.done) if g else (*route.between(*link, on), route.direction(*link))
        self.town(x, y, g.heading if g else heading, ZOOMS[self.zoom], g)
        for name, icon, by, yy in (("nearer", "plus", 1, 158), ("farther", "minus", -1, 236)):
            def zoom(by=by):
                self.zoom = max(0, min(len(ZOOMS) - 1, self.zoom + by))
            self.button(name, 560, yy, 70, 70, zoom, icon=icon)
        if not g:
            self.button("where", 150, 318, 340, 72, lambda: self.show("places"), t["accent"], "Where to?", "flag", t["on"], 28)
            return
        c.round(10, 50, 620, 98, t["accent"])
        if g.lost > 0:
            c.text(320, 99, "Looking for a new route", 30, t["on"], True, .5)
        else:
            self.sign(g.step, 66, 99, 78, t["on"], t["way"])
            c.text(128, 80, route.shown(g.distance)[2], 40, t["on"], True)
            c.text(128, 124, g.step.road, 26, t["on"], width=490)
        c.round(10, 324, 620, 70, t["panel"])
        left = g.left / g.speed
        c.text(28, 359, time.strftime("%H:%M", time.localtime(time.time() + left)), 30, t["text"], True)
        c.text(136, 346, "%d min, %s" % (math.ceil(left / 60), route.shown(g.left)[2]), 22, t["text"], width=200)
        c.text(136, 374, g.route.name, 20, t["faint"], width=200)
        self.button("other", 346, 330, 134, 58, lambda: self.show("places"), t["bar"], "Other")
        self.button("end_route", 488, 330, 134, 58, lambda: p.drive(None), RED, "End", ink="#ffffff")

    def town(self, x, y, heading, scale, guide):
        """The map, the car's direction up"""
        c, t = self.c, self.t
        c.save()
        c.rectangle(0, 40, 640, 362)
        c.clip()
        c.rect(0, 40, 640, 362, t["land"])
        c.translate(320, 290 if guide else 260)
        c.save()
        c.scale(scale, scale)
        c.rotate(math.radians(-heading))
        c.translate(-x, -y)
        c.shape(route.LAKE, t["water"])
        c.rect(*route.PARK, t["park"])
        c.line(route.LAKE, t["water"], 30, closed=True)
        links = [(a, b, name) for a, there in route.STREETS.items() for b, name in there.items() if a < b]
        for colour, extra in ((t["edge"], 5), (t["street"], 0)):
            for a, b, name in links:
                c.line([a, b], colour, (26 if name in ("Main Street", "Kiln Lane") else 19) + extra)
            if not extra:
                c.circle(*route.RING_AT, route.RING + 12, t["street"])
                c.circle(*route.RING_AT, route.RING - 10, t["park"])
            else:
                c.circle(*route.RING_AT, route.RING + 15, t["edge"])
        if guide:
            points = [guide.route.at(guide.done)[:2]] + [q for q, m in zip(guide.route.points, guide.route.lengths) if m > guide.done]
            c.line(points, t["way"], 13)
            c.icon("flag", *guide.route.points[-1], 60 / scale ** .5, RED)
        c.restore()
        turn = math.radians(-heading)
        for a, b, name in links:
            mx, my = ((a[0] + b[0]) / 2 - x) * scale, ((a[1] + b[1]) / 2 - y) * scale
            sx, sy = mx * math.cos(turn) - my * math.sin(turn), mx * math.sin(turn) + my * math.cos(turn)
            if abs(sx) < 330 and -260 < sy < 120 and scale * math.dist(a, b) > 120:
                along = (route.direction(a, b) - heading - 90 + 90) % 180 - 90
                c.save()
                c.translate(sx, sy)
                c.rotate(math.radians(along))
                c.text(0, -17 * scale - 10, name, 18, t["text"], align=.5)
                c.restore()
        c.shape([(0, -24), (17, 20), (0, 10), (-17, 20)], "#ffffff")
        c.shape([(0, -18), (12, 14), (0, 6), (-12, 14)], t["accent"] if t is DAY else "#d0632a")
        c.restore()

    # ---- the telephone ----

    def draw_contacts(self):
        def dial(who):
            self.phone.dial(*who)
            self.show("call")
        self.list("contact", [(who[0], "%s, %s" % (who[2], who[1]), "phone", lambda who=who: dial(who)) for who in CONTACTS])

    def draw_call(self):
        c, t, p = self.c, self.t, self.phone
        if not p.call:
            c.text(320, 180, "No call", 34, t["text"], True, .5)
            self.button("contacts", 170, 250, 300, 80, lambda: self.show("contacts"), t["accent"], "Contacts", ink=t["on"])
            return
        c.circle(88, 124, 56, "#2d68ad")
        c.text(88, 124, "".join(w[0] for w in p.call["name"].split()[:2]).upper(), 44, "#ffffff", True, .5)
        c.text(168, 92, p.call["name"], 34, t["text"], True, width=460)
        c.text(168, 132, "%s, %s" % (p.call["kind"], p.call["number"]), 24, t["faint"], width=460)
        state = "calling" if p.call["out"] and not p.call["since"] else clock(p.call_seconds())
        c.text(168, 172, state + (", microphone off" if p.muted else ""), 28, t["text"], width=460)
        c.text(320, 236, "Voices go over Bluetooth in a car.", 21, t["faint"], align=.5)
        c.text(320, 264, "There is no sound of the call in this test.", 21, t["faint"], align=.5)

        def mute():
            p.muted = not p.muted
            p.event("mute", on=p.muted)
        self.button("mute", 20, 296, 294, 96, mute, t["accent"] if p.muted else None, "Mute", "mic", t["on"] if p.muted else None, 28)
        self.button("hang_up", 326, 296, 294, 96, p.hang_up, RED, "End", "end", "#ffffff", 28)

    def incoming(self):
        """Over any screen, which cannot be touched then"""
        c, t, p = self.c, self.t, self.phone
        self.targets = []
        c.rect(0, 40, 640, 440, "#000000", .55)
        c.round(20, 60, 600, 400, t["panel"], 20)
        c.text(320, 104, "Incoming call", 26, t["faint"], align=.5)
        c.text(320, 164, p.call["name"], 42, t["text"], True, .5, 560)
        c.text(320, 216, "%s, %s" % (p.call["kind"], p.call["number"]), 26, t["faint"], align=.5, width=560)

        def answer():
            p.answer()
            self.show("call")
        self.button("refuse", 40, 290, 270, 140, p.hang_up, RED, "Refuse", "end", "#ffffff", 28)
        self.button("answer", 330, 290, 270, 140, answer, GREEN, "Answer", "answer", "#ffffff", 28)

    # ---- the assistant ----

    def draw_voice(self):
        c, t, p = self.c, self.t, self.phone
        v = p.voice
        state = v["state"] if v else ""
        c.circle(320, 144, 70 + (40 * min(1, v["level"] * 1.5) if state == "listening" else 0), "#6f4a9f", .35)
        self.targets.append(Target("listen", (230, 54, 180, 180), p.talk))
        c.circle(320, 144, 66, "#6f4a9f" if self.pressed != "listen" else t["accent"])
        c.icon("mic", 320, 144, 78, "#ffffff")
        text = {"asking": "One moment", "listening": "Listening. Say something", "answering": "Answer"}.get(state, "Touch and speak")
        c.text(320, 262, text, 30, t["text"], True, .5)
        if state == "listening":
            for i, level in enumerate(v["levels"]):
                h = max(3, 64 * min(1, level * 1.5))
                c.rect(26 + 10 * i, 330 - h / 2, 7, h, t["accent"])
            return
        c.text(320, 296, p.voice_last, 22, t["faint"], align=.5, width=600)
        if not v:
            def drive():
                self.go(route.PLACES[4])

            def call():
                self.phone.dial("Ada Sample", "+15550101", "Mobile")
                self.show("call")

            def play():
                p.play(True)
                self.show("music")
            for i, (name, label, act) in enumerate((("say_play", "Play music", play), ("say_drive", "To Workshop", drive),
                                                    ("say_call", "Call Ada", call))):
                self.button(name, 12 + 208 * i, 320, 200, 72, act, label=label, size=21)

    # ---- test ----

    def draw_test(self):
        c, t, p = self.c, self.t, self.phone
        words = [w for bit, w in ((1, "video"), (2, "keyboard"), (4, "voice"), (8, "settings"), (16, "texts")) if p.driving & bit]
        touch, s = p.last_touch, p.stats
        lines = [("Driving", "%d: no %s" % (p.driving, ", ".join(words)) if words else "0: all allowed" if "driving" in p.sensors else "not told"),
                 ("Light", "%s, look %s" % ("not told" if "night" not in p.sensors else "night" if p.night else "day", p.look)),
                 ("Touch", "%d, %d on the picture, %d, %d here" % (touch["x"], touch["y"], *touch["on"]) if touch else "none yet"),
                 ("Key", "%d: %s" % (p.last_key, KEYS.get(p.last_key, "?")) if p.last_key else "none yet"),
                 ("Pictures", "%d, %.0f a second, %d kbit/s" % (p.frames, s["rate"], s["kilobits"])),
                 ("Shown after", "%d ms, a touch after %d ms" % (s["shown_ms"], s["reaction_ms"])),
                 ("Sound", "%s, gaps: %d" % (FOCUS_NAMES.get(p.sound_state, p.sound_state), s["late"])),
                 ("Bluetooth", p.bluetooth)]
        for i, (name, value) in enumerate(lines):
            y = 60 + i * 31
            c.text(16, y, name, 20, t["faint"])
            c.text(152, y, value, 20, t["text"], True, width=476)
        if p.driving & 8:
            c.round(12, 312, 616, 80, t["panel"])
            c.text(320, 352, "Settings are locked while driving", 24, t["faint"], align=.5)
            return

        def look():
            p.look = {"auto": "day", "day": "night", "night": "auto"}[p.look]

        def end():
            s = p.session
            if s:
                threading.Thread(target=s.end, daemon=True).start()
        self.button("look", 12, 312, 200, 80, look, label="Look: " + p.look, size=22)
        self.button("test_call", 220, 312, 200, 80, p.ring, label="Test call", size=22)
        self.button("end_session", 428, 312, 200, 80, end, RED, "End session", ink="#ffffff", size=22)

    def crosshair(self):
        p = self.phone
        if p.trace:
            if len(p.trace) > 1:
                self.c.line(p.trace, "#e07b2c", 4)
            x, y = p.trace[-1]
            self.c.line([(x - 26, y), (x + 26, y)], "#e07b2c", 3)
            self.c.line([(x, y - 26), (x, y + 26)], "#e07b2c", 3)

    # ---- over the rest ----

    def message(self):
        c, t, p = self.c, self.t, self.phone
        who, text, _ = p.note
        lines, line = [], ""
        for word in text.split():
            if line and c.text_width(line + " " + word, 22) > 560:
                lines.append(line)
                line = word
            else:
                line = (line + " " + word).strip()
        lines = (lines + [line])[:4]
        h, y = 50 + 28 * len(lines), 154 if self.name == "map" and p.guide else 46      # not over the next turn
        c.round(14, y, 612, h, t["panel"], 16, edge=t["accent"])
        c.text(36, y + 24, who, 22, t["accent"], True, width=560)
        for i, line in enumerate(lines):
            c.text(36, y + 54 + 28 * i, line, 22, t["text"], width=570)

        def close():
            p.note = None
        self.targets.append(Target("message", (14, y, 612, h), close))
