# SPDX-License-Identifier: GPL-2.0-or-later
"""The tool that changes the radio's Flash files: platform/flash. All films are made here, none is the maker's.

Player runs the compiled code: only the instructions that compiler.py makes, and nothing of the Flash player's library.
It also checks what the real one refuses: a stack that is deeper than the code says, or names from outside their class."""
import collections
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
FLASH = os.path.join(HERE, "../platform/flash")
sys.path.insert(0, FLASH)
sys.dont_write_bytecode = True
import build                                                                    # noqa: E402
from compiler import Module                                                     # noqa: E402
from swf import GETTER, METHOD, PROTECTED, PUBLIC, SETTER, SLOT, Abc, Bad, Swf  # noqa: E402

UNDEFINED = type("Undefined", (), {"__repr__": lambda _: "undefined", "__bool__": lambda _: False})()


class Thing(dict):
    """An object: its fields, and its class as (Abc, number)"""
    kind = None


class Player:
    def __init__(self, *codes):
        self.classes, self.statics = {}, {}
        for abc in codes:
            for i, x in enumerate(abc.instances):
                self.classes[abc.text(x["name"])] = abc, i
        for name, (abc, i) in self.classes.items():
            self.statics[name] = Thing(self.fields(abc, abc.classes[i]["traits"]))
            self.statics[name].static = name
        for name, (abc, i) in self.classes.items():
            self.run(abc, abc.classes[i]["init"], self.statics[name], [])

    @staticmethod
    def constant(abc, value, kind):
        return {0: lambda: UNDEFINED, 1: lambda: abc.strings[value].decode(), 6: lambda: struct.unpack("<d", abc.doubles[value])[0],
                0x0a: lambda: False, 0x0b: lambda: True, 0x0c: lambda: None}[kind]()

    def fields(self, abc, traits):
        return {abc.text(t.name): self.constant(abc, t.value, t.value_kind) for t in traits if t.kind == SLOT}

    def new(self, name, *args):
        thing, at = Thing(), name
        thing.kind = name
        while at in self.classes:
            abc, i = self.classes[at]
            thing.update({k: v for k, v in self.fields(abc, abc.instances[i]["traits"]).items() if k not in thing})
            at = abc.text(abc.instances[i]["base"])
        abc, i = self.classes[name]
        self.run(abc, abc.instances[i]["init"], thing, args)
        return thing

    def find(self, thing, name, kind, seen=None, above=None):
        """(Abc, method). @seen: the namespaces in which it is looked for; @above: only in the base of this class"""
        at, static = getattr(thing, "static", None) or thing.kind, hasattr(thing, "static")
        if above:
            abc, i = self.classes[above]
            at = abc.text(abc.instances[i]["base"])
        while at in self.classes:
            abc, i = self.classes[at]
            for t in (abc.classes if static else abc.instances)[i]["traits"]:
                if t.kind == kind and abc.text(t.name) == name:
                    space = abc.namespaces[abc.names[t.name][1]]
                    space = space[0], abc.strings[space[1]]
                    if seen is not None and space not in seen and (above or space[0] != PROTECTED):
                        raise AssertionError(f"{name} cannot be seen from there")
                    return abc, t.index
            if static:
                break
            at = abc.text(abc.instances[i]["base"])
        return None

    def get(self, thing, name, seen=None, above=None):
        if isinstance(thing, Thing):
            found = self.find(thing, name, GETTER, seen, above)
            if found:
                return self.run(*found, thing, [])
            if self.find(thing, name, METHOD, seen, above):
                return lambda *a: self.call(thing, name, *a)
            return thing.get(name, UNDEFINED)
        if isinstance(thing, dict):
            return thing.get(name, UNDEFINED)
        if isinstance(thing, list):
            return len(thing) if name == "length" else thing[name]
        return getattr(thing, name)

    def set(self, thing, name, value, seen=None, above=None):
        found = isinstance(thing, Thing) and self.find(thing, name, SETTER, seen, above)
        if found:
            self.run(*found, thing, [value])
        else:
            thing[name] = value

    def call(self, thing, name, *args, seen=None, above=None):
        found = isinstance(thing, Thing) and self.find(thing, name, METHOD, seen, above)
        if found:
            return self.run(*found, thing, list(args))
        if isinstance(thing, list) and name in ("push", "unshift"):
            thing[len(thing) if name == "push" else 0:0] = args
            return len(thing)
        return self.get(thing, name)(*args)

    def run(self, abc, method, this, args):
        m, b = abc.methods[method], abc.body(method)
        missing = len(m.params) - len(args)
        assert 0 <= missing <= len(m.options), "the number of arguments"
        local = [this, *args] + [self.constant(abc, *o) for o in m.options[len(m.options) - missing:]]
        local += [UNDEFINED] * (b.locals - len(local))
        stack, scope, at, owner = [], 0, 0, next(
            (n for n, (a, i) in self.classes.items() if a is abc and method in
             [a.instances[i]["init"]] + [t.index for t in a.instances[i]["traits"] if t.kind != SLOT]), None)
        code = b.code

        def number():
            nonlocal at
            value = shift = 0
            while True:
                at += 1
                value |= (code[at - 1] & 127) << shift
                shift += 7
                if code[at - 1] < 128:
                    return value

        def pops(n):
            taken = stack[len(stack) - n:]
            del stack[len(stack) - n:]
            return taken

        def name():
            """(name, where it is looked for), the name perhaps from the stack"""
            entry = abc.names[number()]
            spaces = {0x07: lambda: (entry[1],), 0x09: lambda: abc.sets[entry[2]], 0x1b: lambda: abc.sets[entry[1]]}[entry[0]]()
            seen = {(abc.namespaces[n][0], abc.strings[abc.namespaces[n][1]]) for n in spaces}
            own = stack.pop() if entry[0] == 0x1b else abc.strings[entry[1 if entry[0] == 0x09 else 2]].decode()
            return own, seen

        def outside(full):
            return {"String": lambda x: str(x).lower() if x is True or x is False else str(x), "Array": lambda *a: list(a),
                    "int": int}.get(full) or self.statics[full]

        def same(x, y):                                     # nothing at all is also equal to null
            return x == y or x in (None, UNDEFINED) and y in (None, UNDEFINED)

        two = {0xa0: lambda x, y: x + y, 0xa1: lambda x, y: x - y, 0xa2: lambda x, y: x * y, 0xa3: lambda x, y: x / y,
               0xa4: lambda x, y: x % y, 0xa8: lambda x, y: x & y, 0xa9: lambda x, y: x | y, 0xab: same,
               0xac: lambda x, y: x is y, 0xad: lambda x, y: x < y, 0xae: lambda x, y: x <= y, 0xaf: lambda x, y: x > y,
               0xb0: lambda x, y: x >= y, 0xb4: lambda x, y: x in y}
        while True:
            start, op = at, code[at]
            at += 1
            assert len(stack) <= b.stack and scope <= b.depth, "deeper than the code says"
            try:
                if op == 0x47:
                    return UNDEFINED
                elif op == 0x48:
                    return stack.pop()
                elif op == 0xd0:
                    stack.append(this)
                elif op == 0x30:
                    stack.pop()
                    scope += 1
                elif op in (0x02, 0x09, 0x82):
                    pass
                elif op == 0x29:
                    stack.pop()
                elif op == 0x2a:
                    stack.append(stack[-1])
                elif op == 0x96:
                    stack.append(not stack.pop())
                elif op == 0x90:
                    stack.append(-stack.pop())
                elif op in two:
                    stack.append(two[op](*pops(2)))
                elif op in (0x10, 0x11, 0x12):
                    distance = int.from_bytes(code[at:at + 3], "little", signed=True)
                    at += 3
                    if op == 0x10 or bool(stack.pop()) == (op == 0x11):
                        at += distance
                elif op in (0x20, 0x21, 0x26, 0x27):
                    stack.append({0x20: None, 0x21: UNDEFINED, 0x26: True, 0x27: False}[op])
                elif op == 0x24:
                    stack.append(code[at])
                    at += 1
                elif op == 0x2c:
                    stack.append(abc.strings[number()].decode())
                elif op == 0x2d:
                    value = abc.ints[number()]
                    stack.append(value - (value >> 31 << 32))
                elif op == 0x2f:
                    stack.append(struct.unpack("<d", abc.doubles[number()])[0])
                elif op == 0x62:
                    stack.append(local[number()])
                elif op == 0x63:
                    local[number()] = stack.pop()
                elif op == 0x60:
                    stack.append(outside(abc.text(number())))
                elif op == 0x5d:
                    number()
                    stack.append("the place of a name")
                elif op == 0x55:
                    parts = pops(2 * number())
                    stack.append(dict(zip(parts[::2], parts[1::2])))
                elif op == 0x56:
                    stack.append(pops(number()))
                elif op == 0x66:
                    own, seen = name()
                    stack.append(self.get(stack.pop(), own, seen))
                elif op in (0x61, 0x68):
                    value = stack.pop()
                    own, seen = name()
                    self.set(stack.pop(), own, value, seen)
                elif op == 0x04:
                    own, seen = name()
                    stack.append(self.get(stack.pop(), own, seen, owner))
                elif op == 0x05:
                    value = stack.pop()
                    own, seen = name()
                    self.set(stack.pop(), own, value, seen, owner)
                elif op in (0x45, 0x46, 0x4a):
                    full = abc.text(code[at]) if code[at] < 128 else None
                    before = at
                    kind = abc.names[number()][0]
                    full, after = abc.text(self.number_at(code, before)), at
                    at = before
                    own, seen = name()
                    assert at == after
                    given = pops(number())
                    on = stack.pop()
                    if kind == 0x07:                # a function of the player, or a new object
                        stack.append(outside(full)(*given) if op == 0x46 else
                                     self.new(full, *given) if full in self.classes else outside(full)(*given))
                    else:
                        stack.append(self.call(on, own, *given, seen=seen, above=owner if op == 0x45 else None))
                elif op == 0x49:
                    given = pops(number())
                    base = abc.text(abc.instances[self.classes[owner][1]]["base"])
                    if base in self.classes:
                        up, i = self.classes[base]
                        self.run(up, up.instances[i]["init"], stack[-1], given)
                    stack.pop()
                elif op == 0x32:                    # hasnext2: the places of the object and of the count
                    what, where = number(), number()
                    local[where] = local[where] + 1 if local[where] < len(local[what]) else 0
                    stack.append(local[where] > 0)
                elif op == 0x23:
                    what, where = pops(2)
                    stack.append(what[where - 1] if isinstance(what, list) else list(what.values())[where - 1])
                elif op == 0x03:
                    raise stack.pop()
                else:
                    raise AssertionError(f"instruction {op:#x}")
            except (KeyError, TypeError, ZeroDivisionError) as e:       # what a program can catch
                for first, end, to, _, _ in b.handlers:
                    if first <= start < end:
                        stack[:], scope, at = [e], 0, to
                        break
                else:
                    raise

    @staticmethod
    def number_at(code, at):
        value = shift = 0
        while True:
            value |= (code[at] & 127) << shift
            shift += 7
            at += 1
            if code[at - 1] < 128:
                return value


class Clock:
    """A Timer that never comes by itself"""
    currentCount, running = 0, False

    def __init__(self, delay, count=0):
        self.start = mock.Mock(side_effect=lambda: setattr(self, "running", True))

    def reset(self):
        self.currentCount, self.running = 0, False

    def addEventListener(self, name, listener):
        self.listener = listener


def compiled(source, abc=None):
    module = Module(source, "test", abc)
    module.run()
    return module.abc


def again(abc):
    """Written and read once more"""
    data = abc.write()
    new = Abc(data)
    assert new.write() == data
    return new


RADIO = """
package("radio")

class Base:
    log = ""
    def __init__(self, first="a"):
        self.log = first
    @protected
    def secret(self):
        return "secret of " + self.log
    @property
    def size(self):
        return 3

class Screen(Base):
    def __init__(self):
        super().__init__("screen")
        self.log += "!"
    def names(self, more, last="z"):
        return ["one", more, last]
    @override
    @property
    def size(self):
        return super().size * 2
    @size.setter
    def size(self, v):
        self.log = "size " + String(v)
    @protected
    @override
    def secret(self):
        return super().secret() + " and more"
    def ask(self):
        return self.secret()
"""
CHANGE = """
class _(change("radio.Screen")):
    count = 0
    def names(self, more, last):
        self.count += 1
        if more == "none":
            return []
        all = original(more, last)
        all.push("new")
        return all
    @property
    def size(self):
        return original() + 1
    @size.setter
    def size(self, v):
        original(v * 10)
    @protected
    def secret(self):
        return "[" + original() + "]"
    def added(self):
        return self.names("x").length
"""


class Language(unittest.TestCase):
    def test_changed_class(self):
        """A class of "the radio" does what it did, and after the change what the change says"""
        abc = compiled(RADIO)
        old = Player(again(abc))
        screen = old.new("radio.Screen")
        self.assertEqual(screen["log"], "screen!")
        self.assertEqual(old.call(screen, "names", "two"), ["one", "two", "z"])
        self.assertEqual(old.get(screen, "size"), 6)
        self.assertEqual(old.call(screen, "ask"), "secret of screen! and more")
        self.assertEqual(Module(CHANGE, "test", abc).run(["another.Class"]), [])
        self.assertEqual(Module(CHANGE, "test", abc).run(["radio.Screen"]), ["radio.Screen"])
        new = Player(again(abc))
        screen = new.new("radio.Screen")
        self.assertEqual(new.call(screen, "names", "two"), ["one", "two", "z", "new"])
        self.assertEqual(new.call(screen, "names", "none"), [])
        self.assertEqual(new.call(screen, "added"), 4)
        self.assertEqual(screen["count"], 3)
        self.assertEqual(new.get(screen, "size"), 7)
        new.set(screen, "size", 4)
        self.assertEqual(screen["log"], "size 40")
        self.assertEqual(new.call(screen, "ask"), "[secret of size 40 and more]")

    def test_statements(self):
        player = Player(again(compiled("""
class T:
    LIST = static([1, 2, 300, -5, 2.5])
    TEXTS = static({"a": ["b"]})
    a = None
    b = 7
    @staticmethod
    def sum(all):
        n = 0
        for x in all:
            if x == 2:
                continue
            if x < 0:
                break
            n += x
        return n
    def count(self, to):
        self.a = self.b = 0
        n = text = ""
        while self.a < to and not self.b == 4:
            self.a += 1
            self.b = self.a if self.a != 3 else 4
            n += String(self.a)
        return n
    def safe(self, what):
        try:
            return "" + what.x.y
        except Error:
            return "none"
    def passes(self, what):
        try:
            return "" + what.x
        except Error as wrong:
            self.a = 9
            raise wrong
        return "never"
    def logic(self, x, y):
        return [x or y, x and y, x is None, x != y, -1 if x else 70000]
""")))
        thing, statics = player.new("T"), player.statics["T"]
        self.assertEqual(statics["TEXTS"], {"a": ["b"]})
        self.assertEqual(player.call(statics, "sum", statics["LIST"]), 301)
        self.assertEqual(player.call(statics, "sum", []), 0)
        self.assertEqual(thing["b"], 7)
        self.assertEqual(player.call(thing, "count", 2), "12")
        self.assertEqual(player.call(thing, "count", 9), "123")
        self.assertEqual(player.call(thing, "safe", {"x": {"y": "fine"}}), "fine")
        self.assertEqual(player.call(thing, "safe", {"x": {"y": None}}), "none")
        with self.assertRaises(TypeError):
            player.call(thing, "passes", {"x": None})
        self.assertEqual(thing["a"], 9)
        self.assertEqual(player.call(thing, "logic", None, 5), [5, None, True, True, 70000])
        self.assertEqual(player.call(thing, "logic", 4, 5), [4, 5, False, True, -1])

    def test_mistakes(self):
        for source in ("class A(B):\n    pass", "x = 1", "class A:\n    def f(self):\n        import os",
                       "class A:\n    def f(self):\n        return unknown", "class A:\n    def f(self):\n        return original()",
                       "class A:\n    def f(self, x):\n        a = b = x", "class A:\n    def f(self):\n        raise"):
            with self.subTest(source), self.assertRaisesRegex(Bad, "test:"):
                compiled(source)
        abc = compiled(RADIO)
        for change in "def names(self):\n        pass", "def other(self):\n        original()":
            with self.subTest(change), self.assertRaisesRegex(Bad, "test:"):
                Module('class _(change("radio.Screen")):\n    ' + change, "test", abc).run()
        with self.assertRaisesRegex(Bad, "no class radio.Other"):
            Module('class _(change("radio.Other")):\n    pass', "test", abc).run()


class Films(unittest.TestCase):
    def test_film(self):
        """Tags that nobody touches stay as they are; the code can be found and put back"""
        film = Swf.new(640, 480, 24)
        film.tags.insert(1, [9, b"\1\2\3"])
        film.tags.insert(1, [2, bytes(range(200))])
        film.add_code(compiled(RADIO))
        film.name_class("radio.Screen")
        data = film.write()
        film = Swf(data)
        self.assertEqual(film.write(), data)
        (i, abc), = film.code()
        self.assertEqual(abc.find_class("radio.Screen"), 1)
        Module(CHANGE, "test", abc).run()
        film.put_code(i, abc)
        new = Swf(film.write())
        self.assertEqual([t for t in new.tags if t[0] != 82], [t for t in Swf(data).tags if t[0] != 82])
        self.assertEqual(Player(new.code()[0][1]).new("radio.Screen")["log"], "screen!")
        for bad in b"", b"ZWS" + data[3:], b"FWS\x0a\0\0\0\0\0\0\0\0\0\0\xbf\x14\xff\0\0\0":
            with self.assertRaises(Bad):
                Swf(bad)

    def test_ours(self):
        """Our own page and classes can be compiled without a file of the radio"""
        (_, abc), = Swf(build.page().write()).code()
        self.assertEqual(abc.find_class("smartphone.SmartphoneScreen"), 0)
        film = Swf.new(640, 480, 24)
        build.add(film, "smartphone.py")
        (_, abc), = film.code()
        self.assertEqual(abc.find_class("smartphone.AppSmartphone"), 1)

    def test_unknown_version(self):
        """A file that is missing or is of another version: a clear message, and nothing is written"""
        with tempfile.TemporaryDirectory() as tmp:
            films, out = os.path.join(tmp, "films"), os.path.join(tmp, "out")
            os.mkdir(films)
            for text in "No such file", "not the version":
                r = subprocess.run([os.path.join(FLASH, "build.py"), films, out], capture_output=True, text=True)
                self.assertEqual(r.returncode, 1)
                self.assertIn(text, r.stderr)
                self.assertNotIn("Traceback", r.stderr)
                self.assertFalse(os.path.exists(out))
                with open(os.path.join(films, "MainSupplement.swf"), "wb") as f:
                    f.write(Swf.new(640, 480, 24).write())


class Behaviour(unittest.TestCase):
    """The class that decides what is seen, with a radio of a few lines around it"""

    def setUp(self):
        self.sent, self.shown, self.history = [], [], ["Media.swf"]
        self.radio = radio = mock.MagicMock()
        self.peripheral = mock.MagicMock(audioManager=mock.MagicMock(source="usb1", isSourceRadio=lambda source: source == "fm"))
        self.peripheral.appStateManager.branchNameFromSource = lambda source: source + ".swf"
        radio.structure.currentBranch = "Media.swf"
        radio.structure.goto = self.goto
        radio.structure.returnTo = self.return_to
        radio.structure.historyIndexOf = lambda p: self.history[::-1].index(p) if p in self.history else -1
        radio.popupManager.active = -1
        film = Swf.new(640, 480, 24)
        build.add(film, "smartphone.py")
        abc = film.code()[0][1]
        self.player = player = Player()
        player.classes = {"smartphone.Smartphone": (abc, 0)}
        ours = Thing(player.fields(abc, abc.classes[0]["traits"]))
        ours.static = "smartphone.Smartphone"
        connection = mock.MagicMock()
        connection.share().span.send = self.sent.append
        player.statics = collections.defaultdict(mock.MagicMock, {
            "smartphone.Smartphone": ours, "com.nfuzion.framework.global.Framework": radio,
            "com.nfuzion.moduleLink.Connection": connection, "flash.utils.Timer": Clock,
            "ancillary.Screens": mock.Mock(MAIN_MEDIA="Media.swf", DISPLAY_OFF="Off.swf", SCREEN_CAMERA="Camera.swf"),
            "peripheral.Peripheral": self.peripheral})
        self.aa = player.new("smartphone.Smartphone")
        self.aa["dispatchEvent"] = mock.Mock()
        player.run(abc, abc.classes[0]["init"], ours, [])
        ours["shared"] = self.aa
        self.sent.clear()

    @property
    def page(self):
        return self.radio.structure.currentBranch

    def goto(self, page):
        self.shown.append(page)
        self.history.append(page)
        self.radio.structure.currentBranch = page

    def return_to(self, page):
        del self.history[self.history.index(page):]
        self.goto(page)

    def call(self, name, *args):
        return self.player.call(self.aa, name, *args)

    def say(self, **what):
        news = {"state": None, "song": None, "leave": None, "turn": None, "ask": None, "play": None, "call": None, "voice": None, "phone": None, "busy": None, **what}
        self.call("onRequest", {"data": {"smartphone": news}})

    def last(self):
        text, phone = self.sent[-1].split('{"smartphone":{')[1].rstrip("}").rsplit(",", 1)
        self.assertEqual(phone, '"phone":"%s"' % self.aa["phone"])
        return text.removesuffix(',"wanted":true')

    def test_leaves_to_what_plays(self):
        """The media page, from which ours was opened, would take the sound from a station"""
        for source, page in ("usb1", "Media.swf"), ("fm", "fm.swf"):
            self.goto("Media.swf")
            self.call("show")
            self.peripheral.audioManager.source = source
            self.call("leave")
            self.assertEqual(self.page, page)

    def test_phone(self):
        """Comes, is shown once, not again when the user has left, and goes"""
        self.say(state="found")
        self.assertEqual(self.shown, [])                    # the page with the warning is still open
        self.call("onAccept", None)
        self.call("look")
        self.assertEqual(self.shown, ["Smartphone.swf"])
        self.assertEqual(self.last(), '"page":true,"free":true,"bar":false')
        self.goto("Radio.swf")
        self.say(state="connecting")
        self.say(state="running")
        self.assertEqual(self.page, "Radio.swf")
        self.assertEqual(self.last(), '"page":false,"free":false,"bar":false')
        self.say(turn=True)
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(state="unplugged")
        self.call("onLeave", None)
        self.assertEqual(self.page, "Radio.swf")

    def test_two_phones(self):
        """The page is for the phone that has more to show, and what the other one says changes nothing"""
        self.call("onAccept", None)
        self.say(phone="apple", state="nochip")
        self.assertEqual((self.aa["phone"], self.aa["state"]), ("android", "none"))
        self.say(phone="apple", state="none")
        self.say(phone="apple", state="found")
        self.assertEqual((self.aa["phone"], self.aa["state"], self.page), ("apple", "found", "Smartphone.swf"))
        self.assertEqual(self.last(), '"page":true,"free":true,"bar":false')
        self.say(phone="apple", state="running")
        for state in "none", "found", "refused":
            self.say(phone="android", state=state)
            self.assertEqual((self.aa["phone"], self.aa["state"]), ("apple", "running"))
        self.say(phone="android", turn=True)                # both hear the button at the wheel
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(phone="android", leave=True)
        self.say(phone="android", play={"state": "playing", "seconds": 1})
        self.assertEqual((self.page, self.aa["plays"]), ("Smartphone.swf", False))
        self.say(phone="apple", turn=True)
        self.assertEqual(self.page, "Media.swf")
        self.say(phone="apple", state="unplugged")          # the other one is still there, refused
        self.assertEqual((self.aa["phone"], self.aa["state"], self.page), ("android", "refused", "Media.swf"))
        self.say(phone="android", state="unplugged")
        self.say(phone="android", state="found")
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(phone="android", state="news from later")
        self.assertEqual(self.aa["state"], "found")

    def test_receiver_dies(self):
        """The other phone's session begins while this one's call still stands there: its receiver was killed, and says so only when it runs again"""
        self.call("onAccept", None)
        self.say(phone="android", state="running")
        self.say(phone="android", song={"title": "One", "artist": "", "album": "", "length": 9})
        self.say(phone="android", play={"state": "playing", "seconds": 1})
        self.say(phone="android", call={"state": "active", "where": "phone"})
        self.say(phone="android", voice=True)
        for state in "found", "connecting", "running":
            self.say(phone="apple", state=state)
        self.say(phone="apple", play={"state": "paused", "seconds": 0})
        self.sent.clear()
        self.say(phone="android", state="none")
        self.assertEqual((self.aa["phone"], self.aa["state"]), ("apple", "running"))
        self.assertEqual((self.aa["title"], self.aa["plays"], self.aa["calling"], self.aa["talks"]), ("", False, "none", False))
        self.assertFalse(self.call("interrupted"))
        self.assertTrue(any('"hello":true' in t for t in self.sent))        # so the iPhone's receiver says all of it again

    def test_socket(self):
        """An iPhone where it cannot change over opens nothing; the page says why"""
        self.call("onAccept", None)
        self.say(phone="apple", state="socket")
        self.assertEqual((self.shown, self.aa["state"]), ([], "socket"))
        self.say(phone="apple", state="unplugged")
        self.say(phone="apple", state="found")
        self.assertEqual(self.page, "Smartphone.swf")

    def test_call(self):
        """A call opens the page and closes it again, unless the user was there or wants to stay; the button at the wheel refuses it"""
        def call(state, where="phone"):
            self.say(call={"state": state, "where": where})
        self.call("onAccept", None)
        self.say(state="running")
        self.goto("Radio.swf")
        call("incoming")
        self.assertEqual(self.page, "Smartphone.swf")
        call("active")
        call("none")
        self.assertEqual(self.page, "Radio.swf")
        call("incoming")
        self.sent.clear()
        self.say(turn=True)
        self.assertIn('{"smartphone":{"key":6,"phone":"android"}}', self.sent[0])
        self.assertEqual(self.page, "Smartphone.swf")
        call("none")
        self.assertEqual(self.page, "Radio.swf")
        call("incoming", "radio")                           # the radio shows it itself
        self.assertEqual(self.page, "Radio.swf")
        call("none")
        self.radio.popupManager.active = 3
        call("incoming")
        call("none")                                        # over before there was room for it
        self.radio.popupManager.active = -1
        self.call("look")
        self.assertEqual(self.page, "Radio.swf")
        self.say(turn=True)
        call("incoming")
        call("none")
        self.assertEqual(self.page, "Smartphone.swf")
        self.goto("Off.swf")                                # dark stays dark
        call("incoming")
        self.goto("Radio.swf")
        self.call("look")
        self.assertEqual(self.page, "Radio.swf")

    def test_assistant(self):
        """The assistant opens the page as a call does; if a call comes meanwhile it stays until both are over"""
        self.call("onAccept", None)
        self.say(state="running")
        self.goto("Radio.swf")
        self.say(voice=True)
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(call={"state": "incoming", "where": "phone"})
        self.say(voice=False)
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(call={"state": "none", "where": "phone"})
        self.assertEqual(self.page, "Radio.swf")

    def test_time(self):
        self.say(state="running")
        self.say(song={"title": "A", "artist": "B", "album": "C", "length": 154})
        self.say(play={"state": "playing", "seconds": 65})
        self.assertEqual((self.aa["plays"], self.aa["seconds"], self.aa["length"]), (True, 65, 154))
        statics = self.player.statics["smartphone.Smartphone"]
        self.assertEqual([self.player.call(statics, "clock", s) for s in (0, 65, 154, 600)], ["0:00", "1:05", "2:34", "10:00"])
        self.say(play={"state": "paused", "seconds": 65})
        self.assertFalse(self.aa["plays"])

    def test_first_screen(self):
        """The screen after the start is not always in the radio's history: leaving goes there all the same"""
        self.history[:] = ["Apps.swf"]
        self.call("onAccept", None)
        self.say(state="connecting")
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(leave=True)
        self.assertEqual(self.page, "Media.swf")

    def test_screen_off(self):
        self.radio.structure.currentBranch = "Off.swf"
        self.call("onAccept", None)
        self.say(state="found")
        self.assertEqual(self.shown, [])

    def test_popup_and_bar(self):
        self.call("onAccept", None)
        self.say(state="connecting")
        count = len(self.sent)
        self.call("look")
        self.assertEqual(len(self.sent), count)             # nothing new, nothing said
        self.radio.popupManager.active = 5
        self.call("look")
        self.assertEqual(self.last(), '"page":true,"free":false,"bar":false')
        self.radio.popupManager.active = -1
        self.call("onVolume", None)
        self.assertEqual(self.last(), '"page":true,"free":true,"bar":true')
        self.call("onBar", None)
        self.assertEqual(self.last(), '"page":true,"free":true,"bar":false')
        self.say(ask=True)
        self.assertEqual(len(self.sent), count + 5)         # said again when radio.lua starts anew
        self.assertIn('"hello":true', self.sent[-2])        # and asked for the state, which it may have missed

    def test_slow(self):
        """The page does not stay for a phone that never comes back in the accessory mode"""
        self.call("onAccept", None)
        self.say(state="found")
        self.call("onSlow", None)
        self.assertEqual((self.page, self.aa["slow"]), ("Smartphone.swf", True))
        self.call("onSlow", None)
        self.assertEqual(self.page, "Media.swf")

    def test_late_interface(self):
        """An interface that starts late hears of the phone only that it runs"""
        self.call("onAccept", None)
        self.say(state="running")
        self.assertEqual(self.page, "Smartphone.swf")
        self.say(leave=True)
        for state in "ended", "connecting", "running":      # another try with the same phone
            self.say(state=state)
        self.assertEqual(self.page, "Media.swf")

    def test_over_the_page(self):
        """A camera or a call comes over the page and goes: back leads to where the page was opened, not to the camera"""
        self.goto("Apps.swf")
        self.say(turn=True)
        for page in "Camera.swf", "Phone.swf", "Off.swf":
            self.goto(page)
            self.call("look")
            self.assertEqual(self.last(), '"page":false,"free":false,"bar":false')
            self.return_to("Smartphone.swf")
            self.call("look")
        self.say(turn=True)
        self.assertEqual(self.page, "Apps.swf")

    def test_nothing_is_covered(self):
        """Neither a phone that comes nor the button at the wheel brings the page over a camera, a call or a dark screen"""
        self.call("onAccept", None)
        for page in "Camera.swf", "mainbackground/menu/emergencycall", "Off.swf":
            with self.subTest(page):
                self.goto(page)
                self.say(turn=True)
                self.say(state="unplugged")
                self.say(state="connecting")
                self.assertEqual(self.page, page)
                self.goto("Radio.swf")
                self.call("look")
                self.assertEqual(self.page, "Radio.swf" if page == "Off.swf" else "Smartphone.swf")
        self.goto("Radio.swf")
        self.radio.popupManager.active = 3                  # the reversing camera is a popup
        self.say(state="unplugged")
        self.say(state="found")
        self.assertEqual(self.page, "Radio.swf")
        self.radio.popupManager.active = -1
        self.call("look")
        self.assertEqual(self.page, "Smartphone.swf")


# Classes with the names and the order of the radio's own, in a few lines
SOURCES = """
package("com.nfuzion.moduleLink")
class AudioManager:
    SOURCE_FM = "fm"
    SOURCE_AM = "am"
    SOURCE_SAT = "sat"
    mSource = "fm"
    mRadio = "fm"
    mMedia = "btsa"
    heard = None
    there = None
    asked = 0
    @property
    def source(self):
        return self.mSource
    @property
    def lastRadioSource(self):
        return self.mRadio
    @property
    def lastMediaSource(self):
        return self.mMedia
    def onAudioManagerMessage(self, e):
        if e.data.audioSource != None:
            self.heard = self.isSOURCE_HTTPSTREAMER(e.data.audioSource.source)
            self.cacheLastSourceDomain(e.data.audioSource.source)
            self.mSource = e.data.audioSource.source
    def getSource(self):
        self.asked += 1
    def isSOURCE_HTTPSTREAMER(self, source=""):
        return (source or self.mSource) == "audioApp1"
    def isSourceRadio(self, source=""):
        return source == "fm" or source == "am" or source == "sat"
    def isSourceMedia(self, source=""):
        now = source or self.mSource
        return now == "usb1" or now == "btsa"
    def isSourceAvailable(self, source):
        return source == self.there
    def setSource(self, source):
        self.cacheLastSourceDomain(source)
        self.mSource = source
    def cacheLastSourceDomain(self, source):
        if self.isSourceRadio(source):
            self.mRadio = source
        if self.isSourceMedia(source):
            self.mMedia = source
    @property
    def mediaSources(self):
        return ["usb1"]
package("com.harman.moduleLink")
class AppManager:
    seen = 0
    def appMgrMessageHandler(self, e):
        self.seen += 1
package("peripheral")
class AppStateManager:
    def branchNameFromSource(self, source):
        return "page of " + source
class HardControls:
    mediaICSEnabled = False
    listens = 0
    tuned = 0
    def enableICSMedia(self):
        was = self.mediaICSEnabled
        self.mediaICSEnabled = False
        return was
    def onSource(self, e):
        self.enableICSMedia()
    def onTuneKnob(self, e):
        self.tuned += e.data
    def addEventListener(self, name, listener, capture, priority):
        self.listens += 1
package("apps")
class AppRadio:
    def press(self):
        Peripheral.audioManager.setSource(Peripheral.audioManager.lastRadioSource)
        Framework.structure.goto("FM.swf")
class AppPhone:
    def press(self):
        Framework.structure.goto("Phone.swf")
    def isEmergencyCall(self):
        return False
package("screens.NA_EU.RES_640x480")
class FMHomeScreen:
    drawn = None
    marked = None
    seeks = ""
    assets = None
    mSourceChangeInProgress = False
    def initScreen(self):
        self.onStationInfo(None)
        self.highlightModeButton(Peripheral.audioManager.source)
    def onStationInfo(self, e):
        self.drawn = Peripheral.audioManager.source
        if e != None:
            self.drawn = "" + e.nothing
    def screenOut(self):
        self.drawn = "closed"
    def onStationStereo(self, e):
        pass
    def updateHDIconStatus(self):
        pass
    def updateSPS(self, channel):
        pass
    def highlightModeButton(self, mode):
        self.marked = mode
    def onPresetButtonLongPress(self, e):
        self.drawn = Peripheral.audioManager.source
    def onSourceCLICK(self, e):
        self.marked = "goes on"
    def onPresetButtonClick(self, e):
        self.seeks += "preset "
    def onTunerSeekUpButtonPress(self, e):
        self.seeks += "up "
    def onTunerSeekDownButtonPress(self, e):
        self.seeks += "down "
    def onTune(self, e):
        self.seeks += "tune "
    def onBrowse(self, e):
        self.seeks += "browse "
class SatHomeScreen:
    def initScreen(self):
        Peripheral.audioManager.setSource("sat")
    def onSourceCLICK(self, e):
        pass
    def onPresetButtonClick(self, e):
        pass
    def onSatSeekUpButtonPress(self, e):
        pass
    def onSatSeekDownButtonPress(self, e):
        pass
    def onTune(self, e):
        pass
    def onBrowse(self, e):
        pass
    def onReplay(self, e=None):
        pass
    def onPlayPause(self, e):
        pass
    def onLive(self, e):
        pass
    def onReplaySeekBackward(self, e):
        pass
    def onReplaySeekForward(self, e):
        pass
    def onTraffic(self, e):
        pass
"""
USES = 'use("com.nfuzion.framework.global.Framework")\nuse("peripheral.Peripheral")\n'


class Sources(unittest.TestCase):
    """The phone as one of the radio's sources of sound: changes.py and smartphone.py on classes like the radio's"""

    def setUp(self):
        fakes = compiled(USES + SOURCES)
        with open(os.path.join(FLASH, "changes.py")) as f:
            Module(f.read(), "changes.py", fakes).run([fakes.text(x["name"]) for x in fakes.instances])
        film = Swf.new(640, 480, 24)
        build.add(film, "smartphone.py")
        self.sent, self.shown = [], []
        self.player = player = Player(fakes, film.code()[0][1])
        self.audio = player.new("com.nfuzion.moduleLink.AudioManager")
        self.radio, self.peripheral = mock.MagicMock(), mock.MagicMock(audioManager=self.audio)
        self.radio.structure.currentBranch = "Media.swf"
        self.radio.structure.goto = self.goto
        self.radio.mapping.getDomain = lambda page: "tuner" if page in ("FM.swf", "Sat.swf") else "other"
        self.peripheral.bluetooth.currentHFPDevice = None
        self.peripheral.appStateManager.isAssistAppRunningInBkgd = lambda: False
        connection = mock.MagicMock()
        connection.share().span.send = self.sent.append
        screens = mock.Mock(MAIN_MEDIA="Media.swf", MAIN_FM="FM.swf", MAIN_SAT="Sat.swf", DOMAIN_TUNER="tuner", DISPLAY_OFF="Off.swf")
        player.statics = collections.defaultdict(mock.MagicMock, {
            **player.statics, "com.nfuzion.framework.global.Framework": self.radio, "peripheral.Peripheral": self.peripheral,
            "com.nfuzion.moduleLink.Connection": connection, "flash.utils.Timer": Clock, "ancillary.Screens": screens, "Global": mock.Mock(market="us"),
            "com.nfuzion.moduleLinkAPI.TunerRegion": mock.Mock(NORTH_AMERICA="us")})
        self.ours = player.statics["smartphone.Smartphone"]
        self.aa = self.ours["shared"] = player.new("smartphone.Smartphone")
        self.aa["dispatchEvent"] = mock.Mock()
        self.sent.clear()

    def goto(self, page, *options):
        self.shown.append(page)
        self.radio.structure.currentBranch = page

    def says(self, **what):
        news = {k: None for k in ("state", "song", "leave", "turn", "ask", "play", "call", "voice", "phone", "busy", "source")}
        self.player.call(self.aa, "onRequest", {"data": {"smartphone": {**news, **what}}})

    def comes(self, source, **app):
        """The radio says that it has changed its source"""
        news = {"audioSource": {"source": source, source: None, **app}}
        self.player.call(self.audio, "onAudioManagerMessage", {"data": {"availableAudioSources": None, "getAvailableAudioSources": None, **news}})

    def phone(self, play="playing"):
        """There is a session, and the phone has the sound"""
        self.says(state="running")
        self.comes("audioApp1", audioApp1={"name": "Android Auto", "appId": "smartphone"})
        self.says(play={"state": play, "seconds": 1})
        self.sent.clear()

    def keys(self):
        keys = [int(t.split('"key":')[1].split(",")[0]) for t in self.sent if '"key":' in t]
        self.sent.clear()
        return keys

    def source(self):
        return self.player.get(self.audio, "source")

    def page(self, name):
        page = self.player.new("screens.NA_EU.RES_640x480." + name)
        page["assets"] = mock.MagicMock()
        return page

    def test_our_source(self):
        """The radio's own apps with sound share the source with the phone. Theirs come with a name of their own"""
        audio, call, pages = self.audio, self.player.call, self.player.new("peripheral.AppStateManager")

        def state(source):
            return (audio["heard"], call(audio, "isSourceMedia"), call(audio, "isSourceAvailable", source),
                    call(pages, "branchNameFromSource", source))

        self.says(state="running")
        self.comes("audioApp1", audioApp1={"name": "Tunes", "appId": "tunes"})
        self.assertEqual(state("audioApp1"), (True, False, False, "page of audioApp1"))
        self.comes("audioApp1", audioApp1={"name": "Android Auto", "appId": "smartphone"})
        self.assertEqual(state("audioApp1"), (False, True, True, "Media.swf"))
        self.comes("audioApp1", audioApp1={"available": False})
        self.assertEqual(state("audioApp1"), (False, True, True, "Media.swf"))
        self.says(state="unplugged")                        # the radio is still on its way to another source
        self.comes("audioApp1")
        self.assertEqual(state("audioApp1"), (False, True, False, "Media.swf"))
        self.comes("fm")
        self.assertEqual(state("fm"), (False, False, False, "page of fm"))
        # One of the radio's own stops: the list without it comes while it is still the source
        self.comes("audioApp1", audioApp1={"name": "Tunes", "appId": "tunes"})
        call(audio, "onAudioManagerMessage", {"data": {"audioSource": None, "getAvailableAudioSources": None, "availableAudioSources": {
            "audioApp1": {"available": False, "name": None, "appId": None}}}})
        self.assertEqual(call(pages, "branchNameFromSource", "audioApp1"), "page of audioApp1")
        for name, bare in ("tunes", False), ("smartphone", True):       # also from the list of all sources
            call(audio, "onAudioManagerMessage", {"data": {"audioSource": None, "getAvailableAudioSources": None, "availableAudioSources": {
                "audioApp1": {"name": "x", "appId": name}}}})
            self.assertEqual(self.ours["bare"], bare)

    def test_ask_for_it(self):
        """Without a phone the radio asks for that source as ever. With one the phone is asked to play, and that brings the source"""
        self.player.call(self.audio, "setSource", "audioApp1")
        self.assertEqual((self.source(), self.keys()), ("audioApp1", []))
        self.comes("fm")
        self.says(state="running")
        self.keys()
        self.player.call(self.audio, "setSource", "audioApp1")
        self.assertEqual((self.source(), self.keys()), ("fm", [126]))
        self.assertEqual(self.player.get(self.audio, "mediaSources"), ["audioApp1", "usb1"])

    def test_last_media(self):
        """The page of the media goes back to the phone if that was the last one of them, or if the last one is not there"""
        last = lambda: self.player.get(self.audio, "lastMediaSource")       # noqa: E731
        self.assertEqual(last(), "btsa")
        self.phone()
        self.comes("fm")
        self.assertEqual(last(), "audioApp1")
        self.audio["there"] = "usb1"
        self.comes("usb1")
        self.comes("fm")
        self.assertEqual(last(), "usb1")
        self.audio["there"] = None
        self.assertEqual(last(), "audioApp1")
        self.comes("usb1")                                  # chosen, though it is empty
        self.assertEqual(last(), "usb1")
        self.phone()
        self.says(state="unplugged")
        self.comes("fm")
        self.assertEqual(last(), "usb1")

    def test_radio_button(self):
        """While the phone plays the first touch opens the radio's page, the second one is for the sound"""
        radio = self.player.new("apps.AppRadio")
        self.phone()
        self.player.call(radio, "press")
        self.assertEqual((self.shown, self.source()), (["FM.swf"], "audioApp1"))
        self.player.call(radio, "press")
        self.assertEqual(self.source(), "fm")
        for play, market in ("paused", "us"), ("playing", "elsewhere"):
            self.goto("Media.swf")
            self.phone(play)
            self.player.statics["Global"].market = market
            self.player.call(radio, "press")                # nothing to lose, or a page that is not known: as ever
            self.assertEqual(self.source(), "fm")
        self.player.statics["Global"].market = "us"
        self.comes("sat")
        self.goto("Media.swf")
        self.phone()
        self.player.call(radio, "press")
        self.assertEqual((self.shown[-1], self.source()), ("Sat.swf", "audioApp1"))
        self.player.call(self.page("SatHomeScreen"), "initScreen")
        self.assertEqual((self.source(), self.ours["asRadio"]), ("audioApp1", False))
        self.comes("fm")
        self.player.call(self.page("SatHomeScreen"), "initScreen")
        self.assertEqual(self.source(), "sat")              # without the phone it takes the sound by itself, as ever

    def test_radio_page(self):
        """It shows the radio's station while the phone plays, and whoever does something with a station hears the radio"""
        call = self.player.call
        self.phone()
        page = self.page("FMHomeScreen")
        call(page, "initScreen")
        self.assertEqual((page["drawn"], self.source(), self.ours["asRadio"]), ("fm", "audioApp1", False))
        page["assets"].group_sources.button_fm.setHighlight.assert_called_with(False)
        with self.assertRaises(TypeError):
            call(page, "onStationInfo", {"nothing": None})         # an error in there: the rest of the interface sees the phone
        self.assertEqual((self.source(), self.ours["asRadio"]), ("audioApp1", False))
        for name in "onPresetButtonClick", "onTune", "onBrowse", "onTunerSeekUpButtonPress", "onTunerSeekDownButtonPress":
            self.phone()
            call(page, name, None)
            self.assertEqual(self.source(), "fm", name)
        self.assertEqual(page["seeks"], "preset tune browse ")      # the search waits for the source
        self.peripheral.tuner.setSeekPress.assert_not_called()
        call(page, "seekUp", None)
        self.peripheral.tuner.setSeekPress.assert_called_once()
        self.phone()
        call(page, "seekUp", None)                          # the user went back to the phone meanwhile
        self.peripheral.tuner.setSeekPress.assert_called_once()
        call(page, "onSourceCLICK", {"data": {"name": "button_sxm"}})
        self.assertEqual((self.source(), page["marked"]), ("sat", "goes on"))
        call(page, "onTunerSeekUpButtonPress", None)        # the radio plays: as ever
        self.assertEqual(page["seeks"], "preset tune browse up ")
        page["later"].start()
        call(page, "screenOut")                             # and nothing is searched for a page that is closed
        self.assertEqual((page["later"].running, page["drawn"]), (False, "closed"))
        call(self.page("FMHomeScreen"), "screenOut")
        self.peripheral.tuner.setSeekPress.reset_mock()
        call(page, "seekUp", None)                          # nor when SXM plays
        self.peripheral.tuner.setSeekPress.assert_not_called()
        page = self.page("SatHomeScreen")
        for name in ("onPresetButtonClick", "onSatSeekUpButtonPress", "onSatSeekDownButtonPress", "onTune", "onBrowse", "onReplay", "onPlayPause",
                     "onLive", "onReplaySeekBackward", "onReplaySeekForward", "onTraffic"):
            self.phone()
            call(page, name, None)
            self.assertEqual(self.source(), "sat", name)

    def test_knob(self):
        knob = self.player.new("peripheral.HardControls")
        self.phone()
        self.assertTrue(self.player.call(knob, "enableICSMedia"))
        self.assertFalse(self.player.call(knob, "enableICSMedia"))
        self.player.call(knob, "onTuneKnob", {"data": 2})
        self.assertEqual((self.keys(), knob["listens"]), ([87, 87], 1))
        self.player.call(knob, "onTuneKnob", {"data": -1})
        self.assertEqual((self.keys(), knob["tuned"]), ([88], 0))
        self.comes("usb1")
        self.player.call(knob, "enableICSMedia")
        self.player.call(knob, "onTuneKnob", {"data": 2})
        self.assertEqual((self.keys(), knob["tuned"]), ([], 2))

    def test_knob_after_the_ignition(self):
        """The source comes back before the phone's session does, and nothing tells the radio of the source after that"""
        knob = self.peripheral.hardControls = self.player.new("peripheral.HardControls")
        self.phone()
        self.player.call(knob, "onSource", None)
        self.says(state="ended")
        self.comes("poweroff")
        self.player.call(knob, "onSource", None)
        self.comes("audioApp1", audioApp1={"name": "Android Auto", "appId": "smartphone"})
        self.player.call(knob, "onSource", None)
        self.assertFalse(knob["mediaICSEnabled"])
        self.says(state="running")
        self.assertTrue(knob["mediaICSEnabled"])
        self.says(state="ended")
        self.assertFalse(knob["mediaICSEnabled"])

    def test_other_source_than_it_seems(self):
        """radio.lua has seen a change that the interface takes no notice of"""
        self.phone()
        self.assertEqual(self.audio["asked"], 0)
        self.says(source=True, phone="android")
        self.assertEqual(self.audio["asked"], 1)

    def test_phone_button(self):
        """Opens the page of the phone at the cable, unless the radio has one of its own"""
        app = self.player.new("apps.AppPhone")
        self.player.call(app, "press")
        self.phone()
        self.player.call(app, "press")
        self.peripheral.bluetooth.currentHFPDevice = mock.Mock(HfpConnected=True)
        self.player.call(app, "press")
        self.assertEqual(self.shown, ["Phone.swf", "Smartphone.swf", "Phone.swf"])

    def test_apps(self):
        """What radio.lua says for the list of sources is not an app for the interface"""
        apps = self.player.new("com.harman.moduleLink.AppManager")
        for name in "smartphone", "tunes":
            self.player.call(apps, "appMgrMessageHandler", {"data": {"operStatus": {"appId": name}}})
        self.player.call(apps, "appMgrMessageHandler", {"data": {"operStatus": None}})
        self.assertEqual(apps["seen"], 2)

    def ignition(self):
        """The keys that the phone gets after it"""
        self.says(state="ended")
        self.comes("poweroff")
        self.says(play={"state": "paused", "seconds": 0})   # with an iPhone this comes only now
        self.comes("audioApp1", audioApp1={"name": "Android Auto", "appId": "smartphone"})
        self.says(state="running")
        self.keys()
        return self.resume()

    def resume(self, *times):
        """What a second and a half of the timer brings, and another one"""
        clock = self.aa["resumes"]
        for clock.currentCount in times or (1, 2):
            if clock.running:
                clock.listener(None)
        return self.keys()

    def test_plays_on(self):
        """After the ignition was off the phone plays again if it did before, and nothing else was chosen"""
        self.phone()
        self.assertEqual(self.ignition(), [126])
        self.says(play={"state": "playing", "seconds": 1})
        self.assertEqual(self.resume(), [])                 # it does
        self.assertEqual(self.ignition(), [126])
        self.says(play={"state": "playing", "seconds": 1})
        self.comes("fm")
        self.says(play={"state": "paused", "seconds": 1})
        self.assertFalse(self.aa["rests"].running)          # not the user: the radio has another source
        self.says(state="ended")
        self.says(state="running")
        self.assertEqual(self.resume(), [])
        self.assertTrue(self.aa["wanted"])

    def test_paused(self):
        """Not if the user had paused it, long ago or just before"""
        for long in True, False:
            self.phone()
            self.says(play={"state": "paused", "seconds": 1})
            self.assertTrue(self.aa["rests"].running)
            if long:
                self.aa["rests"].listener(None)
                self.assertIn('"wanted":false', self.sent[-1])      # radio.lua goes by it at a complete stop
            self.assertEqual((self.ignition(), self.aa["wanted"]), ([], False))
            self.says(play={"state": "playing", "seconds": 1})
            self.assertTrue(self.aa["wanted"])

    def test_interrupted(self):
        """A call or a warning of the radio pauses the phone too. That is not the user's wish, whatever the ignition does meanwhile"""
        for on, off in (({"busy": True}, {"busy": False}), ({"call": {"state": "active", "where": "phone"}}, {"call": {"state": "none", "where": "phone"}})):
            for first in True, False:                       # which of the two is told first?
                self.phone()
                if first:
                    self.says(**on)
                self.says(play={"state": "paused", "seconds": 1})
                self.assertEqual(self.aa["rests"].running, not first)
                self.says(**on)
                self.assertFalse(self.aa["rests"].running)
                self.says(state="ended")
                self.comes("audioApp1", audioApp1={"name": "Android Auto", "appId": "smartphone"})
                self.says(state="running")
                self.says(**on)
                self.keys()
                self.assertEqual(self.resume(), [])         # no key into the call
                self.says(**off)
                self.assertEqual(self.resume(), [126])

    def test_iphone_interrupted(self):
        """There a call and the assistant are "lent", and "voice" is only a wish for the page"""
        self.says(phone="apple", state="running")
        self.comes("audioApp1", audioApp1={"name": "CarPlay", "appId": "smartphone"})
        says = lambda state: self.says(phone="apple", play={"state": state, "seconds": 0})
        says("playing")
        says("lent")
        self.assertFalse(self.aa["rests"].running)
        self.says(phone="apple", state="ended")
        self.says(phone="apple", state="running")
        self.says(phone="apple", voice=True)
        self.assertFalse(self.player.call(self.aa, "interrupted"))
        says("lent")
        self.keys()
        self.assertEqual(self.resume(), [])
        says("paused")
        self.assertEqual(self.resume(), [])                 # it has time to go on by itself: "play" twice would be a pause
        self.assertEqual(self.resume(3), [126])
        says("playing")
        says("stopped")                                     # with the session
        self.assertFalse(self.aa["rests"].running)
        self.assertTrue(self.aa["wanted"])

    def test_assistant_stops_it(self):
        self.phone()
        self.says(voice=True)
        self.says(play={"state": "paused", "seconds": 1})
        self.assertFalse(self.aa["rests"].running)
        self.says(voice=False)                              # it plays on by itself, or was told not to
        self.assertTrue(self.aa["rests"].running)
        self.assertEqual(self.resume(), [])


if __name__ == "__main__":
    unittest.main()
