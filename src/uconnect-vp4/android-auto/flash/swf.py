"""Flash files (SWF) and the ActionScript 3 code in them (ABC): read, change, write.

SPDX-License-Identifier: GPL-2.0-or-later
Written from Adobe's public "SWF File Format Specification" and "ActionScript Virtual Machine 2 Overview".
What is read and not changed is written back byte for byte.
"""
import struct
import zlib

END, SHOW_FRAME, FILE_ATTRIBUTES, SYMBOL_CLASS, DO_ABC = 0, 1, 69, 76, 82

# Kinds of namespaces and of names
PRIVATE, PUBLIC, INTERNAL, PROTECTED, EXPLICIT, STATIC_PROTECTED, PLAIN = 0x05, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x08
QNAME, MULTINAME, TYPENAME = 0x07, 0x09, 0x1d
# Kinds of traits, and their flags
SLOT, METHOD, GETTER, SETTER, CLASS, FUNCTION, CONST = range(7)
FINAL, OVERRIDE, METADATA = 1, 2, 4


class Bad(Exception):
    """The file is not what it should be."""


class Reader:
    def __init__(self, data, at=0):
        self.data, self.at = data, at

    def u8(self):
        self.at += 1
        return self.data[self.at - 1]

    def u16(self):
        return self.u8() | self.u8() << 8

    def u30(self):
        value = shift = 0
        while True:
            byte = self.u8()
            value |= (byte & 0x7f) << shift
            shift += 7
            if byte < 0x80 or shift == 35:
                return value & 0xffffffff

    def bytes(self, n):
        self.at += n
        if self.at > len(self.data):
            raise Bad("the file ends too early")
        return bytes(self.data[self.at - n:self.at])


def u30(value):
    value &= 0xffffffff
    out = bytearray()
    while value >= 0x80:
        out.append(value & 0x7f | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


class Swf:
    """header: what is before the first tag, without the first 8 bytes; tags: [code, content]"""

    def __init__(self, data=None):
        self.version, self.header, self.tags = 10, b"", []
        if data is None:
            return
        if data[:3] == b"CWS":
            body = zlib.decompress(data[8:])
        elif data[:3] == b"FWS":
            body = data[8:]
        else:
            raise Bad("not a Flash file, or one packed in a way that is not known here")
        self.version = data[3]
        rect = (5 + 4 * (body[0] >> 3) + 7) // 8
        self.header = body[:rect + 4]
        r = Reader(body, rect + 4)
        while r.at < len(body):
            code = r.u16()
            size = code & 63
            if size == 63:
                size = struct.unpack("<I", r.bytes(4))[0]
            self.tags.append([code >> 6, r.bytes(size)])
            if code >> 6 == END:
                break

    def write(self):
        out = bytearray(self.header)
        for code, content in self.tags:
            # The long form also for short tags of pictures and code: some readers want it, all take it
            if len(content) >= 63 or 6 <= code < 60 or code == DO_ABC:
                out += struct.pack("<HI", code << 6 | 63, len(content))
            else:
                out += struct.pack("<H", code << 6 | len(content))
            out += content
        return b"CWS" + bytes([self.version]) + struct.pack("<I", len(out) + 8) + zlib.compress(bytes(out), 9)

    @staticmethod
    def new(width, height, rate):
        """An empty film of one frame"""
        self, bits = Swf(), ""
        size = max(width, height) * 20
        n = size.bit_length() + 1
        bits = format(n, "05b") + "".join(format(v, f"0{n}b") for v in (0, width * 20, 0, height * 20))
        bits += "0" * (-len(bits) % 8)
        self.header = int(bits, 2).to_bytes(len(bits) // 8, "big") + struct.pack("<HH", rate << 8, 1)
        self.tags = [[FILE_ATTRIBUTES, struct.pack("<I", 8)], [SHOW_FRAME, b""], [END, b""]]
        return self

    def add_code(self, abc, name="android-auto"):
        """Before the tag that ends the frame, or that names the frame's classes"""
        at = next(i for i, (code, _) in enumerate(self.tags) if code in (SYMBOL_CLASS, SHOW_FRAME))
        self.tags.insert(at, [DO_ABC, struct.pack("<I", 1) + name.encode() + b"\0" + abc.write()])

    def name_class(self, name):
        """The class of the film itself"""
        at = next(i for i, (code, _) in enumerate(self.tags) if code == SHOW_FRAME)
        self.tags.insert(at, [SYMBOL_CLASS, struct.pack("<HH", 1, 0) + name.encode() + b"\0"])

    def code(self):
        """[(number of the tag, Abc)]"""
        found = []
        for i, (code, content) in enumerate(self.tags):
            if code == DO_ABC:
                found.append((i, Abc(content[content.index(b"\0", 4) + 1:])))
        return found

    def put_code(self, i, abc):
        old = self.tags[i][1]
        self.tags[i][1] = old[:old.index(b"\0", 4) + 1] + abc.write()


class Trait:
    def __init__(self, name, kind, **rest):
        self.name, self.kind, self.flags, self.slot, self.index = name, kind, 0, 0, 0   # slot: or disp_id
        self.type = self.value = self.value_kind = 0
        self.metadata = []
        self.__dict__.update(rest)


class Method:
    def __init__(self, result=0, params=(), name=0, flags=0, options=(), names=()):
        self.result, self.params, self.name, self.flags = result, list(params), name, flags
        self.options, self.names = list(options), list(names)


class Body:
    def __init__(self, method, stack, locals_, depth0, depth, code, handlers=(), traits=()):
        self.method, self.stack, self.locals, self.depth0, self.depth = method, stack, locals_, depth0, depth
        self.code, self.handlers, self.traits = bytes(code), list(handlers), list(traits)


class Abc:
    """The constant pool counts from 1. Numbers of ints, names and so on in here are numbers in that pool."""

    def __init__(self, data=None):
        self.ints, self.uints, self.doubles, self.strings = [0], [0], [b""], [b""]
        self.namespaces, self.sets, self.names = [None], [None], [None]
        self.methods, self.metadata, self.instances, self.classes, self.scripts, self.bodies = [], [], [], [], [], []
        self.version = (16, 46)
        if data is not None:
            self.read(data)

    # ---- reading ----
    def read(self, data):
        r = Reader(data)
        self.version = (r.u16(), r.u16())
        if self.version != (16, 46):
            raise Bad("code of a version that is not known")

        def pool(what, one):
            for _ in range(max(r.u30(), 1) - 1):
                what.append(one())

        pool(self.ints, r.u30)
        pool(self.uints, r.u30)
        pool(self.doubles, lambda: r.bytes(8))
        pool(self.strings, lambda: r.bytes(r.u30()))
        pool(self.namespaces, lambda: (r.u8(), r.u30()))
        pool(self.sets, lambda: tuple(r.u30() for _ in range(r.u30())))
        pool(self.names, lambda: self.read_name(r))
        self.methods = [self.read_method(r) for _ in range(r.u30())]
        self.metadata = [self.read_metadata(r) for _ in range(r.u30())]
        count = r.u30()
        for _ in range(count):
            name, base, flags = r.u30(), r.u30(), r.u8()
            protected = r.u30() if flags & 8 else 0
            interfaces = [r.u30() for _ in range(r.u30())]
            self.instances.append(dict(name=name, base=base, flags=flags, protected=protected, interfaces=interfaces,
                                       init=r.u30(), traits=self.read_traits(r)))
        self.classes = [dict(init=r.u30(), traits=self.read_traits(r)) for _ in range(count)]
        self.scripts = [dict(init=r.u30(), traits=self.read_traits(r)) for _ in range(r.u30())]
        for _ in range(r.u30()):
            method, stack, locals_, depth0, depth = (r.u30() for _ in range(5))
            code = r.bytes(r.u30())
            handlers = [tuple(r.u30() for _ in range(5)) for _ in range(r.u30())]
            self.bodies.append(Body(method, stack, locals_, depth0, depth, code, handlers, self.read_traits(r)))
        if r.at != len(data):
            raise Bad("something follows the code")

    @staticmethod
    def read_name(r):
        kind = r.u8()
        if kind in (QNAME, 0x0d, MULTINAME, 0x0e):
            return kind, r.u30(), r.u30()               # namespace, string; or string, set
        if kind in (0x0f, 0x10, 0x1b, 0x1c):
            return kind, r.u30()
        if kind in (0x11, 0x12):
            return (kind,)
        if kind == TYPENAME:
            base = r.u30()
            return (kind, base) + tuple(r.u30() for _ in range(r.u30()))
        raise Bad(f"a name of kind {kind:#x}")

    @staticmethod
    def read_method(r):
        count, result = r.u30(), r.u30()
        m = Method(result, [r.u30() for _ in range(count)], r.u30(), r.u8())
        if m.flags & 8:
            m.options = [(r.u30(), r.u8()) for _ in range(r.u30())]
        if m.flags & 0x80:
            m.names = [r.u30() for _ in range(count)]
        return m

    @staticmethod
    def read_metadata(r):
        name, count = r.u30(), r.u30()
        return name, [r.u30() for _ in range(2 * count)]

    @staticmethod
    def read_traits(r):
        traits = []
        for _ in range(r.u30()):
            name, kind = r.u30(), r.u8()
            t = Trait(name, kind & 15, flags=kind >> 4)
            t.slot = r.u30()
            if t.kind in (SLOT, CONST):
                t.type, t.value = r.u30(), r.u30()
                t.value_kind = r.u8() if t.value else 0
            else:
                t.index = r.u30()
            if t.flags & METADATA:
                t.metadata = [r.u30() for _ in range(r.u30())]
            traits.append(t)
        return traits

    # ---- writing ----
    def write(self):
        out = bytearray(struct.pack("<HH", *self.version))

        def many(what, one):
            out.extend(u30(len(what)))
            for x in what:
                out.extend(one(x))

        def pool(what, one):
            out.extend(u30(len(what) if len(what) > 1 else 0))
            for x in what[1:]:
                out.extend(one(x))

        def numbers(what):
            return u30(len(what)) + b"".join(map(u30, what))

        def name(n):
            rest = (n[1], len(n) - 2) + n[2:] if n[0] == TYPENAME else n[1:]
            return bytes([n[0]]) + b"".join(map(u30, rest))

        def method(m):
            text = u30(len(m.params)) + u30(m.result) + b"".join(map(u30, m.params)) + u30(m.name) + bytes([m.flags])
            if m.flags & 8:
                text += u30(len(m.options)) + b"".join(u30(v) + bytes([k]) for v, k in m.options)
            return text + (b"".join(map(u30, m.names)) if m.flags & 0x80 else b"")

        def traits(what):
            text = bytearray(u30(len(what)))
            for t in what:
                text += u30(t.name) + bytes([t.kind | t.flags << 4]) + u30(t.slot)
                if t.kind in (SLOT, CONST):
                    text += u30(t.type) + u30(t.value) + (bytes([t.value_kind]) if t.value else b"")
                else:
                    text += u30(t.index)
                if t.flags & METADATA:
                    text += numbers(t.metadata)
            return bytes(text)

        def instance(i):
            return (u30(i["name"]) + u30(i["base"]) + bytes([i["flags"]]) +
                    (u30(i["protected"]) if i["flags"] & 8 else b"") + numbers(i["interfaces"]) + u30(i["init"]) +
                    traits(i["traits"]))

        pool(self.ints, u30)
        pool(self.uints, u30)
        pool(self.doubles, bytes)
        pool(self.strings, lambda s: u30(len(s)) + s)
        pool(self.namespaces, lambda n: bytes([n[0]]) + u30(n[1]))
        pool(self.sets, numbers)
        pool(self.names, name)
        many(self.methods, method)
        many(self.metadata, lambda m: u30(m[0]) + u30(len(m[1]) // 2) + b"".join(map(u30, m[1])))
        many(self.instances, instance)
        for c in self.classes:
            out += u30(c["init"]) + traits(c["traits"])
        many(self.scripts, lambda s: u30(s["init"]) + traits(s["traits"]))
        many(self.bodies, lambda b: b"".join(map(u30, (b.method, b.stack, b.locals, b.depth0, b.depth, len(b.code)))) +
             b.code + u30(len(b.handlers)) + b"".join(u30(x) for h in b.handlers for x in h) + traits(b.traits))
        return bytes(out)

    # ---- the pool: the number of a value, which is added when it is new ----
    @staticmethod
    def add(what, value):
        # Not at 0: that place means "any" or "none"
        try:
            return what.index(value, 1)
        except ValueError:
            what.append(value)
            return len(what) - 1

    def string(self, text):
        return self.add(self.strings, text.encode())

    def number(self, value):
        return self.add(self.doubles, struct.pack("<d", value))

    def integer(self, value):
        return self.add(self.ints, value & 0xffffffff)

    def namespace(self, kind, text):
        return self.add(self.namespaces, (kind, self.string(text)))

    def qname(self, name, kind=PUBLIC):
        """The number of "package.Class", or of a public member"""
        package, _, name = name.rpartition(".")
        return self.add(self.names, (QNAME, self.namespace(kind, package), self.string(name)))

    # ---- looking things up ----
    def text(self, n):
        """What a name reads like, for searching and for messages"""
        name = self.names[n]
        if not name:
            return "*"
        if name[0] == QNAME:
            package = self.strings[self.namespaces[name[1]][1]].decode() if name[1] else ""
            own = self.strings[name[2]].decode()
            return f"{package}.{own}" if package and self.namespaces[name[1]][0] in (PUBLIC, INTERNAL) else own
        return self.strings[name[1]].decode() if name[0] == MULTINAME else "?"

    def find_class(self, name):
        for i, instance in enumerate(self.instances):
            if self.text(instance["name"]) == name:
                return i
        raise Bad(f"there is no class {name}")

    def body(self, method):
        return next(b for b in self.bodies if b.method == method)
