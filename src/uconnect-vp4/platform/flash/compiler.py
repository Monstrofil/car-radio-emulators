"""A small compiler for code that runs in the radio's Flash player (AVM2).

SPDX-License-Identifier: GPL-2.0-or-later
The sources look like Python, so that Python's own "ast" reads them, but they mean ActionScript 3: the names are those of
the player and of the radio's own classes. What there is:
    use("flash.events.Event")               from here on, Event is this class
    package("smartphone")                   where the classes of this file go
    class A(B):  def, @staticmethod, @property, @x.setter, @override, @protected, fields; x = static(0) is the class's
    class _(change("some.Class")):          new members for a class of the radio. A method that it has already is replaced;
                                            original(...) in there calls the old one
    def f(self, a: String, b=None) -> void  no type means any. An override needs the types that the radio's class has
    if while for-in try-except raise return break continue, = += -= *= /=, and expressions; f(x) with a class makes a new object
"""
import ast

from swf import (Abc, Bad, Body, CLASS, GETTER, INTERNAL, METHOD, MULTINAME, Method, OVERRIDE, PRIVATE, PROTECTED,
                 PUBLIC, SETTER, SLOT, STATIC_PROTECTED, Trait, u30)

OPS = {ast.Add: 0xa0, ast.Sub: 0xa1, ast.Mult: 0xa2, ast.Div: 0xa3, ast.Mod: 0xa4, ast.BitAnd: 0xa8, ast.BitOr: 0xa9,
       ast.LShift: 0xa5, ast.RShift: 0xa6}
COMPARE = {ast.Eq: 0xab, ast.Is: 0xac, ast.Lt: 0xad, ast.LtE: 0xae, ast.Gt: 0xaf, ast.GtE: 0xb0, ast.In: 0xb4}
NOT, POP, DUP, SWAP, LABEL, ANY = 0x96, 0x29, 0x2a, 0x2b, 0x09, 0x82
JUMP, IF_TRUE, IF_FALSE = 0x10, 0x11, 0x12
PLAYER = {"Array", "Boolean", "Date", "Error", "Math", "Number", "Object", "String", "int", "parseInt", "uint"}
CASTS = {"Boolean", "Number", "String", "int", "parseInt", "uint"}


class Module:
    """One source and the Abc that takes its code"""

    def __init__(self, source, file, abc=None):
        self.abc, self.file, self.package = abc or Abc(), file, ""
        self.used = {}
        self.tree = ast.parse(source, file)
        if not self.abc.scripts:
            self.abc.scripts = []
        for node in self.tree.body:
            if isinstance(node, ast.ClassDef) and node.name != "_":
                self.used[node.name] = None                 # its full name is known when the package is

    def wrong(self, node, why):
        raise Bad(f"{self.file}:{getattr(node, 'lineno', 0)}: {why}")

    def full(self, name, node=None):
        """The full name of a class"""
        if name in self.used:
            return self.used[name] or f"{self.package}.{name}".lstrip(".")
        if name not in PLAYER:
            self.wrong(node, f"{name} is not known")
        return name

    def type(self, node):
        if node is None:
            return 0
        if isinstance(node, ast.Constant) and node.value is None:
            return self.abc.qname("void")
        return self.abc.qname("void" if node.id == "void" else self.full(node.id, node))

    @staticmethod
    def called(node, name):
        """The arguments of name(...), or None"""
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == name:
            return node.args

    def run(self, only=None):
        """@only: change these classes, and skip those that other files hold. Returns the names of the changed classes"""
        changed = []
        for node in self.tree.body:
            value = node.value if isinstance(node, ast.Expr) else None
            if isinstance(value, ast.Constant):
                continue
            if self.called(value, "use"):
                name = self.called(value, "use")[0].value
                self.used[name.rpartition(".")[2]] = name
            elif self.called(value, "package"):
                self.package = self.called(value, "package")[0].value
            elif isinstance(node, ast.ClassDef):
                target = node.bases and self.called(node.bases[0], "change")
                if not target:
                    self.make_class(node)
                elif only is None or target[0].value in only:
                    self.change_class(node, target[0].value)
                    changed.append(target[0].value)
            else:
                self.wrong(node, "only use(), package() and classes stand here")
        return changed

    # ---- classes ----
    def members(self, node):
        """[(what, name, node, set of its marks)]"""
        for part in node.body:
            if isinstance(part, ast.Assign):
                yield "field", part.targets[0].id, part, {"static"} if self.called(part.value, "static") else set()
            elif isinstance(part, ast.FunctionDef):
                marks = {d.id if isinstance(d, ast.Name) else d.attr for d in part.decorator_list}
                kind = GETTER if "property" in marks else SETTER if "setter" in marks else METHOD
                yield kind, part.name, part, {"static"} if "staticmethod" in marks else marks
            elif not (isinstance(part, ast.Pass) or isinstance(part, ast.Expr) and isinstance(part.value, ast.Constant)):
                self.wrong(part, "not known in a class")

    def field(self, part, public):
        """Its trait, and what the constructor has to set"""
        value = part.value
        value = value.args[0] if self.called(value, "static") else value
        t, abc = Trait(public(part.targets[0].id), SLOT), self.abc
        if not isinstance(value, ast.Constant):
            return t, (part.targets[0].id, value)
        v = value.value
        if v is None or v is True or v is False:
            t.value = t.value_kind = {None: 0x0c, True: 0x0b, False: 0x0a}[v]
        elif isinstance(v, str):
            t.value, t.value_kind = abc.string(v), 0x01
        else:
            t.value, t.value_kind = abc.number(v), 0x06
        return t, None

    def method(self, node, names, static=False, like=None, original=None, before=(), constructor=False):
        """Compiles a function, returns its number. @like: a Method whose types it takes"""
        abc, args = self.abc, node.args.args if node else []
        args = args if static else args[1:]
        m = Method()
        if like:
            m = Method(like.result, like.params, 0, like.flags & ~0x81, like.options)
            if len(args) != len(like.params):
                self.wrong(node, f"the radio's method takes {len(like.params)} arguments")
        elif node:
            m.result = self.type(node.returns)
            m.params = [self.type(a.annotation) for a in args]
            for d in node.args.defaults:
                f, _ = self.field(ast.Assign([ast.Name("x")], d), lambda _: 0)
                m.options.append((f.value, f.value_kind))
                m.flags |= 8
        number = len(abc.methods)
        abc.methods.append(m)
        abc.bodies.append(Function(self, names, self.above, [a.arg for a in args], original).build(
            number, node.body if node else [], before, constructor))
        return number

    def names_above(self, base):
        """Where super() looks: what is protected there goes by the name of that class"""
        package, _, name = base.rpartition(".")
        return self.abc.add(self.abc.sets, (self.abc.namespace(PUBLIC, ""), self.abc.namespace(
            PROTECTED, f"{package}:{name}" if package else name)))

    def make_class(self, node):
        abc, full, own = self.abc, self.full(node.name), []
        name = abc.qname(full)
        base = self.full(node.bases[0].id, node) if node.bases else "Object"
        space = f"{self.package}:{node.name}" if self.package else node.name
        hidden = abc.namespace(PROTECTED, space)
        public = abc.namespace(PUBLIC, "")
        names = abc.add(abc.sets, (public, hidden))
        self.above = self.names_above(base)

        def member(text):
            return abc.add(abc.names, (0x07, public, abc.string(text)))

        traits, statics, before, static_before, init = [], [], [], [], None
        for kind, text, part, marks in self.members(node):
            place = statics if "static" in marks else traits
            if kind == "field":
                t, later = self.field(part, member)
                place.append(t)
                if later:
                    (static_before if "static" in marks else before).append(later)
            elif text == "__init__":
                init = part
            else:
                number = self.method(part, names, "static" in marks)
                t = Trait(member(text), kind, index=number, flags=OVERRIDE if "override" in marks else 0)
                if "protected" in marks:
                    t.name = abc.add(abc.names, (0x07, hidden, abc.string(text)))
                place.append(t)
        init = self.method(init, names, before=before, constructor=True)
        index = len(abc.instances)
        abc.instances.append(dict(name=name, base=abc.qname(base), flags=9, protected=hidden, interfaces=[], init=init,
                                  traits=traits))
        abc.classes.append(dict(init=self.method(None, names, before=static_before), traits=statics))
        # The script that makes the class: with the base on the stack of scopes, as the makers' compilers do
        base = u30(abc.qname(base))
        code = (b"\xd0\x30\x5d" + u30(name) + b"\x60" + base + b"\x30\x60" + base + b"\x58" + u30(index) + b"\x1d\x68" +
                u30(name) + b"\x47")
        abc.methods.append(Method())
        abc.bodies.append(Body(len(abc.methods) - 1, 2, 1, 1, 3, code))
        abc.scripts.append(dict(init=len(abc.methods) - 1, traits=[Trait(name, CLASS, slot=1, index=index)]))

    def change_class(self, node, target):
        abc = self.abc
        i = abc.find_class(target)
        instance = abc.instances[i]
        both = instance["traits"] + abc.classes[i]["traits"]
        # Everything that the class itself can see
        spaces = {abc.names[t.name][1] for t in both} | {instance["protected"]} - {0}
        spaces = [n for n in sorted(spaces) if n and abc.namespaces[n][0] in (PRIVATE, INTERNAL, PROTECTED,
                                                                              STATIC_PROTECTED)]
        public = abc.namespace(PUBLIC, "")
        names = abc.add(abc.sets, tuple([public] + [n for n in spaces if n != public]))
        self.above = self.names_above(abc.text(instance["base"]))

        def member(text):
            return abc.add(abc.names, (0x07, public, abc.string(text)))

        for kind, text, part, marks in self.members(node):
            traits = abc.classes[i]["traits"] if "static" in marks else instance["traits"]
            if kind == "field":
                t, later = self.field(part, member)
                if later:
                    self.wrong(part, "a new field of the radio's class begins as a plain value")
                traits.append(t)
                continue
            old = next((t for t in traits if t.kind == kind and abc.text(t.name) == text), None)
            if not old:
                if self.uses_original(part):
                    self.wrong(part, f"{target} has no {text}")
                traits.append(Trait(member(text), kind, index=self.method(part, names, "static" in marks)))
                continue
            kept = "aa_" + text
            number = self.method(part, names, "static" in marks, abc.methods[old.index], (kept, kind))
            traits.append(Trait(member(kept), kind, index=old.index, flags=old.flags & ~OVERRIDE & ~4))
            old.index = number

    @staticmethod
    def uses_original(node):
        return any(isinstance(n, ast.Name) and n.id == "original" for n in ast.walk(node))


class Function:
    def __init__(self, module, names, above, params, original):
        self.m, self.abc, self.names, self.above = module, module.abc, names, above
        self.params, self.original = params, original
        self.code, self.now, self.most, self.handlers, self.loops = bytearray(), 0, 0, [], []
        self.locals = {p: i + 1 for i, p in enumerate(params)}
        self.free = len(params) + 1

    def build(self, number, body, before, constructor):
        self.op(0xd0, 1)
        self.op(0x30, -1)                                   # getlocal0, pushscope
        for node in ast.walk(ast.Module(body, [])):         # an argument that changes: of any type from the start on
            if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store) and node.id in self.params:
                self.get(node.id)
                self.set(node.id)
        for name, value in before:
            self.op(0xd0, 1)
            self.value(value)
            self.op(0x68, -2, self.member(name))            # initproperty
        if constructor and not any(self.is_super(n) for n in body):
            self.op(0xd0, 1)
            self.op(0x49, -1, 0)
        for node in body:
            self.statement(node)
        self.op(0x47, 0)
        return Body(number, self.most, self.free, 0, 1, self.code, self.handlers)

    @staticmethod
    def is_super(node):
        call = node.value if isinstance(node, ast.Expr) else node
        return (isinstance(call, ast.Call) and isinstance(call.func, ast.Attribute) and call.func.attr == "__init__")

    # ---- code ----
    def op(self, code, change, *numbers):
        self.code.append(code)
        for n in numbers:
            self.code += u30(n)
        self.now += change
        self.most = max(self.most, self.now)

    def jump(self, code, change, to=None):
        """Returns its place, for land(); or goes back to @to"""
        self.op(code, change)
        at = len(self.code)
        self.code += b"\0\0\0"
        if to is not None:
            self.land(at, to)
        return at

    def land(self, at, to=None):
        distance = (len(self.code) if to is None else to) - at - 3
        self.code[at:at + 3] = (distance & 0xffffff).to_bytes(3, "little")

    def member(self, name, above=False):
        return self.abc.add(self.abc.names, (MULTINAME, self.abc.string(name), self.above if above else self.names))

    def index(self):
        return self.abc.add(self.abc.names, (0x1b, self.names))

    def local(self, name):
        if name not in self.locals:
            self.locals[name] = self.new()
        return self.locals[name]

    def new(self):
        self.free += 1
        return self.free - 1

    def get(self, name):
        self.op(0x62, 1, self.locals[name])

    def set(self, name):
        self.op(ANY, 0)
        self.op(0x63, -1, self.local(name))

    # ---- statements: each begins and ends with an empty stack ----
    def block(self, nodes):
        for node in nodes:
            self.statement(node)

    def statement(self, node):
        name = "do_" + type(node).__name__
        if not hasattr(self, name):
            self.m.wrong(node, f"{type(node).__name__} is not known")
        getattr(self, name)(node)

    def do_Pass(self, node):
        pass

    def do_Expr(self, node):
        if isinstance(node.value, ast.Constant):
            return
        self.value(node.value)
        self.op(POP, -1)

    def do_Return(self, node):
        if node.value is None:
            self.op(0x47, 0)
        else:
            self.value(node.value)
            self.op(0x48, -1)

    def do_Raise(self, node):
        if node.exc is None or node.cause:
            self.m.wrong(node, "raise needs the error, and only that")
        self.value(node.exc)
        self.op(0x03, -1)

    def do_Assign(self, node):
        if len(node.targets) > 1 and not isinstance(node.value, ast.Constant):
            self.m.wrong(node, "a = b = c is for plain values")
        for target in node.targets:
            self.assign(target, lambda: self.value(node.value))

    def do_AugAssign(self, node):
        read = ast.parse(ast.unparse(node.target), mode="eval").body
        ast.copy_location(read, node)
        self.assign(node.target, lambda: (self.value(read), self.value(node.value), self.op(OPS[type(node.op)], -1)))

    def assign(self, target, push):
        if isinstance(target, ast.Name):
            push()
            self.set(target.id)
        elif isinstance(target, ast.Attribute):
            if self.m.called(target.value, "super") is not None:
                self.op(0xd0, 1)
                push()
                self.op(0x05, -2, self.member(target.attr, True))
                return
            self.value(target.value)
            push()
            self.op(0x61, -2, self.member(target.attr))
        elif isinstance(target, ast.Subscript):
            self.value(target.value)
            self.value(target.slice)
            push()
            self.op(0x61, -3, self.index())
        else:
            self.m.wrong(target, "cannot be set")

    def do_If(self, node):
        self.value(node.test)
        other = self.jump(IF_FALSE, -1)
        self.block(node.body)
        if node.orelse:
            end = self.jump(JUMP, 0)
            self.land(other)
            self.block(node.orelse)
            self.land(end)
        else:
            self.land(other)

    def loop(self, body, check):
        """The body, then the check, which leaves true or false"""
        first = self.jump(JUMP, 0)
        top = len(self.code)
        self.op(LABEL, 0)
        self.loops.append(([], []))
        body()
        self.land(first)
        ends, nexts = self.loops.pop()
        for at in nexts:
            self.land(at)
        check()
        self.jump(IF_TRUE, -1, top)
        for at in ends:
            self.land(at)

    def do_While(self, node):
        self.loop(lambda: self.block(node.body), lambda: self.value(node.test))

    def do_For(self, node):
        what, where = self.new(), self.new()
        self.value(node.iter)
        self.op(ANY, 0)
        self.op(0x63, -1, what)
        self.op(0x24, 1, 0)
        self.op(0x63, -1, where)

        def body():
            self.op(0x62, 1, what)
            self.op(0x62, 1, where)
            self.op(0x23, -1)                               # nextvalue
            self.set(node.target.id)
            self.block(node.body)

        self.loop(body, lambda: self.op(0x32, 1, what, where))

    def do_Break(self, node):
        self.loops[-1][0].append(self.jump(JUMP, 0))

    def do_Continue(self, node):
        self.loops[-1][1].append(self.jump(JUMP, 0))

    def do_Try(self, node):
        start = len(self.code)
        self.op(0x02, 0)                                    # a place of its own, also for an empty body
        self.block(node.body)
        end, over = len(self.code), self.jump(JUMP, 0)
        self.handlers.append((start, end, len(self.code), 0, 0))
        self.now += 1                                       # the error; the scopes are gone
        self.most = max(self.most, self.now + 1)
        self.op(0xd0, 1)
        self.op(0x30, -1)
        if node.handlers[0].name:
            self.set(node.handlers[0].name)
        else:
            self.op(POP, -1)
        self.block(node.handlers[0].body)
        self.land(over)

    # ---- expressions: each leaves one value ----
    def value(self, node):
        name = "get_" + type(node).__name__
        if not hasattr(self, name):
            self.m.wrong(node, f"{type(node).__name__} is not known")
        getattr(self, name)(node)

    def get_Constant(self, node):
        v = node.value
        if v is None or v is True or v is False:
            self.op({None: 0x20, True: 0x26, False: 0x27}[v], 1)
        elif isinstance(v, str):
            self.op(0x2c, 1, self.abc.string(v))
        elif isinstance(v, int) and 0 <= v < 128:
            self.op(0x24, 1, v)
        elif isinstance(v, int):
            self.op(0x2d, 1, self.abc.integer(v))
        else:
            self.op(0x2f, 1, self.abc.number(v))

    def get_Name(self, node):
        if node.id == "self":
            self.op(0xd0, 1)
        elif node.id in self.locals:
            self.get(node.id)
        elif node.id == "undefined":
            self.op(0x21, 1)
        else:
            self.op(0x60, 1, self.abc.qname(self.m.full(node.id, node)))

    def get_Attribute(self, node):
        if self.m.called(node.value, "super") is not None:
            self.op(0xd0, 1)
            self.op(0x04, 0, self.member(node.attr, True))
        else:
            self.value(node.value)
            self.op(0x66, 0, self.member(node.attr))

    def get_Subscript(self, node):
        self.value(node.value)
        self.value(node.slice)
        self.op(0x66, -1, self.index())

    def get_List(self, node):
        for x in node.elts:
            self.value(x)
        self.op(0x56, 1 - len(node.elts), len(node.elts))

    def get_Dict(self, node):
        for key, x in zip(node.keys, node.values):
            self.value(key)
            self.value(x)
        self.op(0x55, 1 - 2 * len(node.keys), len(node.keys))

    def get_BinOp(self, node):
        self.value(node.left)
        self.value(node.right)
        self.op(OPS[type(node.op)], -1)

    def get_UnaryOp(self, node):
        if isinstance(node.op, ast.USub) and isinstance(node.operand, ast.Constant):
            self.value(ast.copy_location(ast.Constant(-node.operand.value), node))
            return
        self.value(node.operand)
        self.op({ast.Not: NOT, ast.USub: 0x90}[type(node.op)], 0)

    def get_Compare(self, node):
        if len(node.ops) != 1:
            self.m.wrong(node, "one comparison at a time")
        op, turned = type(node.ops[0]), False
        if op in (ast.NotEq, ast.IsNot, ast.NotIn):
            op, turned = {ast.NotEq: ast.Eq, ast.IsNot: ast.Is, ast.NotIn: ast.In}[op], True
        self.value(node.left)
        self.value(node.comparators[0])
        self.op(COMPARE[op], -1)
        if turned:
            self.op(NOT, 0)

    def get_BoolOp(self, node):
        ends = []
        for x in node.values[:-1]:
            self.value(x)
            self.op(ANY, 0)
            self.op(DUP, 1)
            ends.append(self.jump(IF_FALSE if isinstance(node.op, ast.And) else IF_TRUE, -1))
            self.op(POP, -1)
        self.value(node.values[-1])
        self.op(ANY, 0)
        for at in ends:
            self.land(at)

    def get_IfExp(self, node):
        self.value(node.test)
        other = self.jump(IF_FALSE, -1)
        self.value(node.body)
        self.op(ANY, 0)
        end = self.jump(JUMP, -1)
        self.land(other)
        self.value(node.orelse)
        self.op(ANY, 0)
        self.land(end)

    def get_Call(self, node):
        f, args, n = node.func, node.args, len(node.args)

        def push():
            for x in args:
                self.value(x)

        if isinstance(f, ast.Attribute) and self.m.called(f.value, "super") is not None:
            self.op(0xd0, 1)
            push()
            if f.attr == "__init__":
                self.op(0x49, -n - 1, n)
                self.op(0x21, 1)                            # a value, as every expression has
            else:
                self.op(0x45, -n, self.member(f.attr, True), n)
        elif isinstance(f, ast.Attribute):
            self.value(f.value)
            push()
            self.op(0x46, -n, self.member(f.attr), n)
        elif not isinstance(f, ast.Name):
            self.m.wrong(node, "cannot be called")
        elif f.id == "original":
            if not self.original:
                self.m.wrong(node, "there is no old method")
            kept, kind = self.member(self.original[0]), self.original[1]
            self.op(0xd0, 1)
            push()
            if kind == METHOD:
                self.op(0x46, -n, kept, n)
            elif kind == GETTER:
                self.op(0x66, 0, kept)
            else:
                self.op(0x61, -2, kept)
                self.op(0x21, 1)
        elif f.id == "isinstance":
            push()
            self.op(0xb3, -1)                               # istypelate
        elif f.id in self.locals:
            self.get(f.id)
            self.op(0x20, 1)
            push()
            self.op(0x41, -n - 1, n)
        else:
            name = self.abc.qname(self.m.full(f.id, f))
            self.op(0x5d, 1, name)                          # findpropstrict
            push()
            self.op(0x46 if f.id in CASTS else 0x4a, -n, name, n)
