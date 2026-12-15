"""MEL expression nodes. The whole script is worked through symbolically, so each channel it sets ends up with one Lila expression."""

import re

import _lila

import maya
from maya import cmds
from maya._commands.scene import lila

_FUNCTIONS = {"sin", "cos", "tan", "asin", "acos", "atan", "atan2", "abs", "sqrt", "pow", "exp", "log", "floor", "ceil", "min", "max", "clamp",
              "rand", "fmod", "sign", "deg_to_rad", "rad_to_deg", "smoothstep", "linstep", "hypot", "trunc"}
_INTEGER = {"trunc"}
_NAMES = {"time": False, "frame": False}
_MAX_LOOP = 1000
_MAX_SIZE = 200000

_TOKEN = re.compile(r"""\s+|//[^\n]*|/\*.*?\*/
    |(?P<num>(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?(?!\w))
    |(?P<var>\$\w+)
    |(?P<name>[A-Za-z_|:][\w:|]*(?:\[\d+\])?(?:\.[A-Za-z_]\w*(?:\[\d+\])?)*|\.[A-Za-z_]\w*(?:\[\d+\])?)
    |(?P<op>\+\+|--|[+\-*/%]=|&&|\|\||[=!<>]=|[-+*/%<>=!?:;,(){}\[\]^"`])""", re.X | re.S)


def _reject(text, why):
    raise maya.unsupported(f"cmds.expression: {why} in '{str(text).strip()[:60]}'")


class _Value:
    """Lila source for a value, and the number it is when that is known."""

    def __init__(self, text, integer=False, number=None):
        self.text, self.integer, self.number = text, integer, number
        if len(text) > _MAX_SIZE:
            _reject(text, "an expression too large to write out")


def _constant(n, integer):
    n = int(n) if integer else float(n)
    return _Value(f"({n!r})" if n < 0 else repr(n), integer, n)


def _trunc_div(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q


def _fold(op, a, b):
    if op in "+-*":
        return {"+": a + b, "-": a - b, "*": a * b}[op]
    if op == "/":
        return _trunc_div(a, b) if isinstance(a, int) and isinstance(b, int) else a / b
    return a - b * _trunc_div(a, b) if isinstance(a, int) and isinstance(b, int) else __import__("math").fmod(a, b)


def _binary(op, a, b):
    if op in ("&&", "||"):
        if a.number is not None and b.number is not None:
            return _constant(bool(a.number and b.number) if op == "&&" else bool(a.number or b.number), True)
        return _truth(f"({_test(a)} {'and' if op == '&&' else 'or'} {_test(b)})")
    if op in ("==", "!=", "<", ">", "<=", ">="):
        if a.number is not None and b.number is not None:
            return _constant({"==": a.number == b.number, "!=": a.number != b.number, "<": a.number < b.number, ">": a.number > b.number,
                              "<=": a.number <= b.number, ">=": a.number >= b.number}[op], True)
        return _truth(f"({a.text} {op} {b.text})")
    whole = a.integer and b.integer
    if a.number is not None and b.number is not None and (op not in "/%" or b.number):
        return _constant(_fold(op, a.number, b.number), whole)
    if op == "%":
        return _Value(f"fmod({a.text}, {b.text})", whole)
    if op == "/" and whole:
        return _Value(f"trunc({a.text} / {b.text})", True)
    return _Value(f"({a.text} {op} {b.text})", whole)


def _truth(test):
    return _Value(f"(1 if {test} else 0)", True)


def _test(v):
    m = re.fullmatch(r"\(1 if (.*) else 0\)", v.text, re.S)
    return m.group(1) if m and m.group(1).count(" else ") == 0 else f"({v.text} != 0)"


def _choose(test, yes, no):
    if test.number is not None:
        return yes if test.number else no
    if yes.text == no.text:
        return yes
    return _Value(f"(({yes.text}) if {_test(test)} else ({no.text}))", yes.integer and no.integer)


class _Script:
    """Runs a script on values that are source text. `vars` and `sets` hold what each variable and channel is so far."""

    def __init__(self, text, obj):
        self.text, self.obj, self.vars, self.kinds, self.sets = text, obj, {}, {}, {}
        self.tokens, at = [], 0
        while at < len(text):
            m = _TOKEN.match(text, at)
            if not m:
                _reject(text[at:], "something unreadable")
            if m.lastgroup:
                self.tokens.append((m.lastgroup, m.group(m.lastgroup)))
            at = m.end()
        self.tokens.append(("end", ""))
        self.i = 0

    def peek(self, *values):
        return self.tokens[self.i][0] != "end" and self.tokens[self.i][1] in values

    def take(self, *values):
        if self.peek(*values):
            self.i += 1
            return self.tokens[self.i - 1][1]
        return None

    def need(self, value):
        if not self.take(value):
            _reject(" ".join(t[1] for t in self.tokens[self.i : self.i + 6]) or self.text, f"something other than '{value}'")

    def run(self):
        while self.tokens[self.i][0] != "end":
            self.statement(True)
        return self.sets

    def statement(self, live):
        if self.take(";"):
            return
        if self.take("{"):
            while not self.take("}"):
                if self.tokens[self.i][0] == "end":
                    _reject(self.text, "an unclosed block")
                self.statement(live)
        elif self.take("if"):
            self.branch(live)
        elif self.take("for"):
            self.loop(live)
        elif self.take("int", "float"):
            self.declare(self.tokens[self.i - 1][1], live)
            self.finish()
        elif self.peek("while", "do", "switch", "proc", "global", "string", "vector", "matrix", "return", "break", "continue"):
            _reject(self.text, f"'{self.tokens[self.i][1]}'")
        else:
            self.assignment(live)
            self.finish()

    def finish(self):
        # The last statement's semicolon may be left out.
        if self.tokens[self.i][0] != "end":
            self.need(";")

    def declare(self, kind, live):
        while True:
            t, name = self.tokens[self.i]
            if t != "var":
                _reject(name, "a declaration")
            self.i += 1
            if self.peek("["):
                _reject(name, "an array")
            value = self.expr() if self.take("=") else _constant(0, kind == "int")
            if live:
                self.kinds[name] = kind
                self.vars[name] = self.cast(name, value)
            if not self.take(","):
                return

    def cast(self, name, v):
        # A variable takes the type it was declared with, or that of the first value given it.
        kind = self.kinds.setdefault(name, "int" if v.integer else "float")
        if kind == "float":
            return _constant(v.number, False) if v.number is not None else _Value(v.text, False)
        if v.integer:
            return v
        return _constant(int(v.number), True) if v.number is not None else _Value(f"trunc({v.text})", True)

    def snapshot(self):
        return dict(self.vars), dict(self.sets)

    def branch(self, live):
        self.need("(")
        test = self.expr()
        self.need(")")
        before = self.snapshot()
        self.statement(live and (test.number is None or bool(test.number)))
        yes = self.snapshot()
        self.vars, self.sets = dict(before[0]), dict(before[1])
        if self.take("else"):
            self.statement(live and (test.number is None or not test.number))
        if not live:
            return
        if test.number is not None:
            if test.number:
                self.vars, self.sets = yes
            return
        for mine, theirs, outer in ((self.vars, yes[0], before[0]), (self.sets, yes[1], before[1])):
            for k in list({**mine, **theirs}):
                a, b = theirs.get(k), mine.get(k)
                if a is None or b is None:
                    if mine is self.sets:
                        # Maya leaves the channel at whatever it last was, which a live expression has no way to know.
                        _reject(k, "a channel set on only one side of an 'if'")
                    mine.pop(k, None)
                else:
                    mine[k] = _choose(test, a, b)

    def loop(self, live):
        self.need("(")
        if not self.peek(";"):
            if self.take("int", "float"):
                self.declare(self.tokens[self.i - 1][1], live)
            else:
                self.assignment(live)
        if self.peek("in"):
            _reject(self.text, "'for ... in'")
        self.need(";")
        start, count = self.i, 0
        while True:
            self.i = start
            test = self.expr() if live else self.skip_expr()
            self.need(";")
            step = self.i
            self.skip_to_close()
            body = self.i
            if live and test.number is None:
                _reject(self.text, "a loop whose length isn't a constant")
            going = live and bool(test.number)
            self.statement(going)
            end = self.i
            if not going:
                return
            count += 1
            if count > _MAX_LOOP:
                _reject(self.text, f"a loop of more than {_MAX_LOOP} turns")
            self.i = step
            if not self.peek(")"):
                self.assignment(True)
            self.need(")")
            assert self.i == body
            self.i = end

    def skip_expr(self):
        while not self.peek(";"):
            if self.tokens[self.i][0] == "end":
                _reject(self.text, "an unfinished loop")
            self.i += 1
        return _constant(0, True)

    def skip_to_close(self):
        depth = 1
        while depth:
            if self.tokens[self.i][0] == "end":
                _reject(self.text, "an unfinished loop")
            depth += self.peek("(") - self.peek(")")
            self.i += 1

    def assignment(self, live):
        prefix = self.take("++", "--")
        kind, name = self.tokens[self.i]
        if kind not in ("var", "name"):
            _reject(name or self.text, "a statement that isn't an assignment")
        self.i += 1
        op = prefix or self.take("=", "+=", "-=", "*=", "/=", "%=", "++", "--")
        if not op:
            _reject(name, "a statement that isn't an assignment")
        if op in ("++", "--"):
            value = _constant(1, True)
        elif op == "=" and self.tokens[self.i + 1][1] == "=":
            _reject(name, "a chained assignment")
        else:
            value = self.expr()
        if not live:
            return
        key = name if kind == "var" else self.plug(name)
        into = self.vars if kind == "var" else self.sets
        if op != "=":
            if key not in into:
                # On a channel this reads its own last value.
                _reject(name, f"'{op}' on something not yet set")
            value = _binary(op[0], into[key], value)
        into[key] = self.cast(name, value) if kind == "var" else value

    def plug(self, name):
        if name.startswith("."):
            name = f"{self.obj}{name}"
        elif "." not in name:
            if not self.obj:
                _reject(name, "a channel with no object")
            name = f"{self.obj}.{name}"
        return _lila.maya.lila_plug(name)

    def read(self, name):
        plug = name if "." in name[1:] else f"{self.obj}{name}" if name.startswith(".") else f"{self.obj}.{name}"
        key = _lila.maya.lila_plug(plug)
        if key in self.sets:
            return _Value(self.sets[key].text, False, None)
        short = _lila.maya.lila_plug_short(plug)
        if "|" in short:
            _reject(self.text, f"'{short}', a name that isn't unique,")
        # An attribute reads as its type: long / long is an integer division.
        return _Value(short, cmds.getAttr(plug, type=True) in ("long", "short", "byte", "bool", "enum"))

    def expr(self):
        test = self.level(0)
        if not self.take("?"):
            return test
        yes = self.expr()
        self.need(":")
        return _choose(test, yes, self.expr())

    LEVELS = (("||",), ("&&",), ("==", "!="), ("<", ">", "<=", ">="), ("+", "-"), ("*", "/", "%"))

    def level(self, n):
        if n == len(self.LEVELS):
            return self.unary()
        left = self.level(n + 1)
        while op := self.take(*self.LEVELS[n]):
            left = _binary(op, left, self.level(n + 1))
        if self.peek("^"):
            _reject(self.text, "'^'")
        return left

    def unary(self):
        if self.take("-"):
            v = self.unary()
            return _constant(-v.number, v.integer) if v.number is not None else _Value(f"(-{v.text})", v.integer)
        if self.take("+"):
            return self.unary()
        if self.take("!"):
            v = self.unary()
            return _constant(not v.number, True) if v.number is not None else _truth(f"(not {_test(v)})")
        return self.primary()

    def primary(self):
        kind, text = self.tokens[self.i]
        self.i += 1
        if kind == "num":
            return _constant(text, True) if text.isdigit() else _constant(text, False)
        if kind == "var":
            if text not in self.vars:
                _reject(self.text, f"the undeclared variable {text}")
            return self.vars[text]
        if text == "(":
            if self.peek("int", "float") and self.tokens[self.i + 1][1] == ")":
                whole = self.take("int", "float") == "int"
                self.need(")")
                return self.as_type(self.unary(), whole)
            v = self.expr()
            self.need(")")
            return v
        if kind != "name":
            _reject(text or self.text, "something that isn't a value")
        if self.take("("):
            args = []
            while not self.take(")"):
                args.append(self.expr())
                if not self.peek(")"):
                    self.need(",")
            if text in ("int", "float") and len(args) == 1:
                return self.as_type(args[0], text == "int")
            if text == "noise":
                _reject(self.text, "noise(), whose values aren't Maya's")
            if text not in _FUNCTIONS:
                _reject(self.text, f"'{text}()'")
            return _Value(f"{text}({', '.join(a.text for a in args)})", text in _INTEGER)
        if text in _NAMES:
            return _Value(text, _NAMES[text])
        if "." in text or (self.obj and cmds.attributeQuery(text, node=self.obj, exists=True)):
            return self.read(text)
        _reject(self.text, f"'{text}'")

    @staticmethod
    def as_type(v, whole):
        if v.number is not None:
            return _constant(int(v.number) if whole else v.number, whole)
        return v if v.integer == whole else _Value(f"trunc({v.text})" if whole else v.text, whole)


def create(name, text, obj):
    node = cmds.createNode("network", name=name, skipSelect=True)
    _lila.maya.set_meta(node, "type", "expression")
    _lila.maya.set_meta(node, "object", obj or "")
    try:
        assign(node, text)
    except Exception:
        cmds.delete(node)
        raise
    return node


def assign(node, text):
    obj = _lila.maya.get_meta(node, "object") or ""
    # Worked out in full first: a script Lila can't take leaves the old one as it was.
    sets = _Script(text, obj).run()
    for plug in _lila.maya.get_meta(node, "drives") or []:
        lila("expression", plug, delete=True)
    for plug, value in sets.items():
        made = lila("expression", plug, string=value.text) or {}
        for n in made.get("nodes", []):
            _lila.maya.set_meta(n, "helper", "expression")
    _lila.maya.set_meta(node, "mel", text)
    _lila.maya.set_meta(node, "drives", list(sets))
