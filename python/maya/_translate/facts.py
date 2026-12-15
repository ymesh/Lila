"""What each expression of a Python file can be, as far as the source shows it.

A call converts only when its Lila version gives the same result for every value its arguments can have. Lila's commands take
Lila's objects, while a string in a Maya script can also name a shape ("pCube1Shape"), a node only Maya scenes have ("persp"),
components, or nothing. So the analysis follows names from the calls that made them. What it can't follow is None, "anything".

It assumes that a name held in a variable still means the object it was returned for, and that no object is given a name some
shape already has. Maya scripts that do either fail or work on another object.
"""

import ast
import re
import string

LIMIT = 24  # literal values followed before a string is just "a string"
CONSTANTS = (str, int, float, bool, type(None))


class Fact:
    def __eq__(self, other):
        return type(self) is type(other) and self.__dict__ == other.__dict__

    def __hash__(self):
        return hash(type(self))

    def __repr__(self):
        return f"{type(self).__name__}({', '.join(f'{k}={v}' for k, v in self.__dict__.items())})"


class Lit(Fact):
    """One of these constants."""

    def __init__(self, *values):
        self.values = frozenset((type(v).__name__, v) for v in values)

    def all(self):
        return [v for _, v in sorted(self.values, key=repr)]

    def strings(self):
        return all(t == "str" for t, _ in self.values)

    def numbers(self):
        return all(t in ("int", "float", "bool") for t, _ in self.values)


class Str(Fact):
    """Some string."""


class Num(Fact):
    """Some number or bool."""


class Name(Fact):
    """The name of one object, as a command returned it. types: the Maya types it can be. "shaped" is the transform of an
    object with a shape, which Lila keeps as one node. site: the call that made it, when it is the last object that call made.
    none: it may be None instead."""

    def __init__(self, *types, site=None, none=False):
        self.types, self.site, self.none = frozenset(types), site, none


class Plug(Fact):
    """An object's name, a dot, and an attribute: one of attrs, or any when attrs is None."""

    def __init__(self, types, attrs, site=None):
        self.types, self.attrs, self.site = frozenset(types), None if attrs is None else frozenset(attrs), site


class Seq(Fact):
    """A list or tuple of any length whose items are all `item` (None: anything). none: it may be None instead."""

    def __init__(self, item, none=False):
        self.item, self.none = item, none


class Items(Fact):
    """A list or tuple written out, item by item."""

    def __init__(self, items):
        self.items = tuple(items)


def is_text(f):
    return isinstance(f, (Str, Name, Plug)) or isinstance(f, Lit) and f.strings()


def is_number(f):
    return isinstance(f, Num) or isinstance(f, Lit) and f.numbers()


def is_list(f):
    return isinstance(f, (Seq, Items))


def sites(f):
    """The calls whose objects a fact names."""
    if isinstance(f, (Name, Plug)):
        return {f.site} - {None}
    return set().union(*(sites(i) for i in f.items)) if isinstance(f, Items) else sites(f.item) if isinstance(f, Seq) else set()


def without(f, gone=None):
    """The same fact with no word on which call made the object: any call, or this one."""
    if not sites(f) & ({gone} if gone else sites(f)):
        return f
    if isinstance(f, Name):
        return Name(*f.types, none=f.none)
    if isinstance(f, Plug):
        return Plug(f.types, f.attrs)
    return Items(without(i, gone) for i in f.items) if isinstance(f, Items) else Seq(without(f.item, gone), f.none)


def literals(values):
    values = list(values)
    return Lit(*values) if 0 < len(values) <= LIMIT else Str() if values else None


def item_of(f):
    """What iterating f gives."""
    if isinstance(f, Seq):
        return f.item
    if isinstance(f, Items):
        return join_all(f.items) if len(f.items) < 2 else without(join_all(f.items))
    if isinstance(f, Lit) and f.strings():
        return literals({c for v in f.all() for c in v})
    return Str() if is_text(f) else None


def join(a, b):
    """What something is that is a or b."""
    if a is None or b is None:
        return None
    if a == b:
        return a
    if isinstance(a, Lit) and isinstance(b, Lit):
        values = [v for _, v in a.values | b.values]
        if len(values) <= LIMIT:
            return Lit(*values)
    if is_number(a) and is_number(b):
        return Num()
    if isinstance(a, Name) and isinstance(b, Name):
        return Name(*a.types, *b.types, site=a.site if a.site == b.site else None, none=a.none or b.none)
    if isinstance(a, Plug) and isinstance(b, Plug):
        return Plug(a.types | b.types, None if a.attrs is None or b.attrs is None else a.attrs | b.attrs, a.site if a.site == b.site else None)
    if is_text(a) and is_text(b):
        return Str()
    if is_list(a) and is_list(b):
        if isinstance(a, Items) and isinstance(b, Items) and len(a.items) == len(b.items):
            return Items(join(x, y) for x, y in zip(a.items, b.items))
        none = getattr(a, "none", False) or getattr(b, "none", False)
        return Seq(_either_item(a, b), none)
    for x, y in ((a, b), (b, a)):
        if isinstance(x, Lit) and x.all() == [None] and is_list(y):
            return Seq(item_of(y), True)
        if isinstance(x, Lit) and x.all() == [None] and isinstance(y, Name):
            return Name(*y.types, site=y.site, none=True)
    return None


def _either_item(a, b):
    """The items of two lists put together: an empty one adds none."""
    if isinstance(a, Items) and not a.items:
        return item_of(b)
    if isinstance(b, Items) and not b.items:
        return item_of(a)
    return join(item_of(a), item_of(b))


def join_all(facts):
    facts = list(facts)
    out = facts[0] if facts else None
    for f in facts[1:]:
        out = join(out, f)
    return out


def concat(parts):
    """The fact of strings put one after another."""
    parts = [p for p in parts if not (isinstance(p, Lit) and p.all() == [""])]
    if not parts:
        return Lit("")
    if len(parts) == 1:
        return parts[0] if is_text(parts[0]) else Str()
    if all(isinstance(p, Lit) for p in parts):
        out = {""}
        for p in parts:
            out = {o + str(v) for o in out for v in p.all()}
            if len(out) > LIMIT:
                return Str()
        return Lit(*out)
    head, rest = parts[0], parts[1:]
    tail = concat(rest)
    if isinstance(head, Name):
        if isinstance(tail, Lit) and all(v.startswith(".") for v in tail.all()):
            return Plug(head.types, {v[1:] for v in tail.all()}, head.site)
        if isinstance(rest[0], Lit) and all(v.startswith(".") for v in rest[0].all()):
            return Plug(head.types, None, head.site)
    elif isinstance(head, Plug):
        if isinstance(tail, Lit) and head.attrs is not None and len(head.attrs) * len(tail.values) <= LIMIT:
            return Plug(head.types, {a + v for a in head.attrs for v in tail.all()}, head.site)
        return Plug(head.types, None, head.site)
    return Str()


def shown(fact):
    """str() of something."""
    if isinstance(fact, Lit):
        return Lit(*[str(v) for v in fact.all()])
    return fact if is_text(fact) and not getattr(fact, "none", False) else Str()


def percent(text, given):
    """text % given."""
    parts, values, last = [], list(given.items) if isinstance(given, Items) else [given], 0
    for m in re.finditer(r"%(%|[sdi]|[^%a-zA-Z]*[a-zA-Z])", text):
        parts.append(Lit(text[last : m.start()]))
        last = m.end()
        if m.group(1) == "%":
            parts.append(Lit("%"))
        elif m.group(1) in ("s", "d", "i") and values:
            value = values.pop(0)
            whole = isinstance(value, Lit) and all(type(v) is int for v in value.all())
            parts.append(shown(value) if m.group(1) == "s" or whole else Str())
        else:
            return Str()
    parts.append(Lit(text[last:]))
    return concat(parts) if not values else Str()


def formatted(text, args, named):
    """text.format(*args, **named)."""
    parts, at = [], 0
    try:
        fields = list(string.Formatter().parse(text))
    except ValueError:
        return Str()
    for literal, field, spec, conversion in fields:
        parts.append(Lit(literal))
        if field is None:
            continue
        if field == "":
            field, at = str(at), at + 1
        value = args[int(field)] if field.isdigit() and int(field) < len(args) else named.get(field)
        parts.append(shown(value) if not spec and not conversion else Str())
    return concat(parts)


NUMBERS = {"len", "int", "float", "abs", "round", "bool", "isinstance", "hasattr", "any", "all", "callable", "ord", "hash", "id", "issubclass"}
TEXT_METHODS = {"replace", "strip", "lstrip", "rstrip", "lower", "upper", "title", "capitalize", "join", "zfill", "rjust", "ljust", "center",
                "removeprefix", "removesuffix", "swapcase", "format"}
TEXT_LISTS = {"split", "rsplit", "splitlines", "partition", "rpartition"}
TEXT_NUMBERS = {"startswith", "endswith", "find", "rfind", "index", "count", "isdigit", "isalpha", "isalnum", "isupper", "islower", "isspace"}
# Calls that only read a list given to them.
READERS = {"len", "enumerate", "zip", "reversed", "sorted", "set", "list", "tuple", "str", "print", "range", "any", "all", "isinstance", "repr", "bool",
           "min", "max", "sum", "type", "dict", "frozenset"}


GOES_THROUGH = {"enumerate", "zip", "reversed", "sorted", "set", "list", "tuple", "any", "all", "min", "max", "sum", "dict", "frozenset"}


class Scope:
    """Names of one function (or the module) and what they hold at the point the analysis is at.

    made: {the call that made an object: what may drive or lock it since}, as a set of attributes, with "out" when it may drive
    something itself. An object missing from it may have had anything done to it.
    gone: the calls whose object may be deleted since.
    """

    def __init__(self, local=(), outer=None, module=False, inner=False):
        self.local, self.outer, self.module, self.inner = local, outer, module, inner
        self.at, self.made, self.gone = {}, {}, frozenset()

    def copy(self):
        s = Scope(self.local, self.outer, self.module, self.inner)
        s.at, s.made, s.gone = dict(self.at), dict(self.made), self.gone
        return s

    def home(self):
        """The function's own scope, from inside a comprehension."""
        s = self
        while s.inner:
            s = s.outer
        return s

    def take(self, other):
        self.at, self.made, self.gone = other.at, other.made, other.gone

    def same(self, other):
        return self.at == other.at and self.made == other.made and self.gone == other.gone


def merged(scopes):
    """What holds after any of several branches. A name one branch never bound can only be read where another bound it."""
    out = scopes[0].copy()
    for s in scopes[1:]:
        out.gone |= s.gone
        for k, v in s.at.items():
            out.at[k] = join(out.at[k], v) if k in out.at else v
        # An object one branch lost track of is lost. One it never made can only be used where another made it.
        for k in set(out.made) | set(s.made):
            if k in out.made and k in s.made:
                out.made[k] = out.made[k] | s.made[k]
            elif k in out.made and any(k in sites(v) for v in s.at.values()):
                del out.made[k]
            elif k in s.made and not any(k in sites(v) for v in scopes[0].at.values()):
                out.made[k] = s.made[k]
    return out


class Analysis:
    """Runs over one module in order, giving facts for its expressions: of(node).

    resolve(func) names the Maya command a call's function is, or None. command(name, node, analysis) gives that call's fact, and
    what it does to the objects made here: [(call that made one, attribute)], or None when it may do anything. foreign: the
    attributes other files of the tool set on objects. asks_type(test, analysis) is what an if's test asks about an object's type, as
    (variable, the types it can be when true, when false), or None.
    """

    def __init__(self, tree, resolve, command, foreign=(), asks_type=None):
        self.asks_type = asks_type
        self.resolve, self.command = resolve, command
        self.tree = tree
        self.parents = {id(c): p for p in ast.walk(tree) for c in ast.iter_child_nodes(p)}
        self.shared = {name for n in ast.walk(tree) if isinstance(n, (ast.Global, ast.Nonlocal)) for name in n.names}
        self.captured = captured(tree)
        # Code run from text can change any of the file's names.
        self.opaque = any(isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id in ("exec", "execfile") for n in ast.walk(tree))
        self.reflects = any(isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id in ("globals", "locals", "vars") for n in ast.walk(tree))
        self.defined = {n.name for n in ast.walk(tree) if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))}
        self.private, self.plain = private_functions(tree), plain_functions(tree)
        self.fields = steady_fields(tree, foreign)
        self.steady = {}
        self.globals, self.parameters, self.returns, self.held = {}, {}, {}, {}
        for _ in range(8):
            before = (self.globals, self.parameters, self.returns, self.held)
            self._module()
            if before == (self.globals, self.parameters, self.returns, self.held):
                return
        self.private, self.plain, self.fields = {}, {}, set()
        self.globals, self.parameters, self.returns, self.held = {}, {}, {}, {}
        self.trust_globals = False
        self._module()

    trust_globals = True

    def made(self, node):
        """Scope.made as a call finds it."""
        return self.states.get(id(node), ({}, frozenset()))[0]

    def gone(self, node):
        """Scope.gone as a call finds it."""
        return self.states.get(id(node), ({}, frozenset()))[1]

    def of(self, node):
        return self.known.get(id(node))

    # ------------------------------------------------------------------------------------------ scopes

    def _module(self):
        self.known, self.states, self.loops, self.returned = {}, {}, [], []
        self.passed, self.gave, self.assigned, self.put = {}, {}, {}, {}
        body = self.tree.body
        self._block(body, Scope(module=True))
        self.globals = {k: without(v) for k, v in self.assigned.items() if self._steady(k, v)} if self.trust_globals else {}
        self.parameters, self.returns, self.held = self.passed, self.gave, {k: None if is_list(v) else without(v) for k, v in self.put.items()}

    def _steady(self, name, fact):
        """Whether code running later finds a name of an outer scope as it was assigned. A list must only ever be read."""
        if name in self.shared or fact is None or self.opaque or self.reflects:
            return False
        if not is_list(fact):
            return True
        if name not in self.steady:
            self.steady[name] = all(self._only_read(n) for n in ast.walk(self.tree) if isinstance(n, ast.Name) and n.id == name)
        return self.steady[name]

    def _only_read(self, node):
        if isinstance(node.ctx, ast.Store):
            return not isinstance(self.parents[id(node)], ast.AugAssign)
        up = self.parents[id(node)]
        if isinstance(up, (ast.For, ast.comprehension)):
            return up.iter is node
        if isinstance(up, ast.Subscript):
            return up.value is node and isinstance(up.ctx, ast.Load)
        if isinstance(up, ast.Compare):
            return True
        if isinstance(up, ast.Call) and up.func is not node:
            return isinstance(up.func, ast.Name) and up.func.id in READERS and up.func.id not in self.defined or self.resolve(up.func) is not None
        return False

    def _function(self, node, outer):
        args = node.args
        names = [a.arg for a in args.posonlyargs + args.args + args.kwonlyargs] + [a.arg for a in (args.vararg, args.kwarg) if a]
        bound = bound_in(node.body) if not isinstance(node, ast.Lambda) else set()
        scope = Scope(frozenset(names) | bound, outer)
        given = self.parameters.get(id(node), {})
        for n in names:
            scope.at[n] = given.get(n) if n not in self.shared else None
        loops, self.loops = self.loops, []
        self.returned.append([])
        if isinstance(node, ast.Lambda):
            self._ev(node.body, scope)
        elif not self._block(node.body, scope):
            self.returned[-1].append(Lit(None))
        self.loops = loops
        fact = join_all(self.returned.pop())
        if not isinstance(node, ast.Lambda) and node in (self.private.get(node.name), self.plain.get(node.name)) and not generator(node):
            # A list it returns may also be held by it.
            self.gave[node.name] = without(fact)

    def _closure(self, scope, node):
        """What a function defined here finds in the scopes around it whenever it runs: the names bound in one place only."""
        if scope.module:
            return None
        out = Scope(scope.local, scope.outer)
        home = node
        while not isinstance(home, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda, ast.Module)) or home is node:
            home = self.parents[id(home)]
        places = {}
        for n in ast.walk(home):
            for name in binds(n):
                places[name] = places.get(name, 0) + 1
        for k, v in scope.at.items():
            out.at[k] = without(v) if places.get(k, 0) == 1 and self._steady(k, v) else None
        return out

    def _look_up(self, name, scope):
        while scope is not None:
            if name in scope.at:
                return scope.at[name]
            if name in scope.local:
                return None
            scope = scope.outer
        return self.globals.get(name)

    def _set(self, name, fact, scope):
        if name in self.shared or self.opaque:
            fact = None
        # A list that a function inside this one, or any function for the module's, could add to.
        if is_list(fact) and name in self.captured and not self._steady(name, fact):
            fact = None
        scope.at[name] = fact
        if scope.module:
            self.assigned[name] = join(self.assigned[name], fact) if name in self.assigned else fact

    # ------------------------------------------------------------------------------------------ statements

    def _block(self, body, scope):
        """Runs statements; True when control never reaches the end."""
        ended = False
        for s in body:
            ended = self._statement(s, scope) or ended
        return ended

    def _loop(self, loop, scope, start):
        top = scope.copy()
        for turn in range(9):
            if turn == 8:
                for n in bound_in([loop]):
                    top.at[n] = None
                top.made = {}
            self.loops.append(([], []))
            inner = top.copy()
            start(inner)
            ended = self._block(loop.body, inner)
            leaves, again = self.loops.pop()
            new = merged([top, *again, *([] if ended else [inner])])
            if new.same(top):
                break
            top = new
        after = top.copy()
        start(after) if isinstance(loop, ast.While) else None
        self._block(loop.orelse, after)
        scope.take(merged([after, *leaves]))

    def _statement(self, s, scope):
        if isinstance(s, (ast.FunctionDef, ast.AsyncFunctionDef)):
            for d in s.decorator_list + s.args.defaults + [d for d in s.args.kw_defaults if d]:
                self._ev(d, scope)
            self._function(s, self._closure(scope, s))
            self._set(s.name, None, scope)
        elif isinstance(s, ast.ClassDef):
            for e in s.decorator_list + s.bases + [k.value for k in s.keywords]:
                self._ev(e, scope)
            inner = Scope(frozenset(bound_in(s.body)), scope)
            for b in s.body:
                if isinstance(b, (ast.FunctionDef, ast.AsyncFunctionDef)):
                    for d in b.decorator_list + b.args.defaults + [d for d in b.args.kw_defaults if d]:
                        self._ev(d, inner)
                    # Methods don't see the names of the class body.
                    self._function(b, self._closure(scope, s))
                else:
                    self._statement(b, inner)
            self._set(s.name, None, scope)
        elif isinstance(s, ast.Return):
            fact = self._ev(s.value, scope) if s.value else Lit(None)
            if self.returned:
                self.returned[-1].append(fact)
            return True
        elif isinstance(s, ast.Raise):
            for e in (s.exc, s.cause):
                if e:
                    self._ev(e, scope)
            return True
        elif isinstance(s, (ast.Break, ast.Continue)):
            if self.loops:
                self.loops[-1][isinstance(s, ast.Continue)].append(scope.copy())
            return True
        elif isinstance(s, ast.Assign):
            fact = self._ev(s.value, scope)
            self._escape(s.value, scope)
            for t in s.targets:
                self._target(t, fact if len(s.targets) == 1 or not is_list(fact) else None, scope)
        elif isinstance(s, ast.AnnAssign):
            if s.value:
                fact = self._ev(s.value, scope)
                self._escape(s.value, scope)
                self._target(s.target, fact, scope)
        elif isinstance(s, ast.AugAssign):
            a, b = self._ev(s.target, scope), self._ev(s.value, scope)
            self._target(s.target, self._operator(s.op, a, b), scope)
        elif isinstance(s, ast.If):
            self._ev(s.test, scope)
            yes, no = scope.copy(), scope.copy()
            self._narrow(s.test, yes, no)
            ends = [self._block(s.body, yes), self._block(s.orelse, no)]
            live = [b for b, ended in zip((yes, no), ends) if not ended]
            scope.take(merged(live or [yes, no]))
            return all(ends)
        elif isinstance(s, (ast.For, ast.AsyncFor)):
            fact = self._ev(s.iter, scope)

            def turn(inner):
                # What isn't known to be a list may be a generator, which runs its own code at each turn.
                if fact is None:
                    inner.home().made.clear()
                self._target(s.target, item_of(fact), inner)

            self._loop(s, scope, turn)
        elif isinstance(s, ast.While):
            self._loop(s, scope, lambda inner: self._ev(s.test, inner))
        elif isinstance(s, (ast.With, ast.AsyncWith)):
            for item in s.items:
                self._ev(item.context_expr, scope)
                if item.optional_vars:
                    self._target(item.optional_vars, None, scope)
            scope.home().made.clear()
            ended = self._block(s.body, scope)
            scope.home().made.clear()
            if ended:
                # A context manager may swallow an error, and then what follows runs.
                for n in bound_in(s.body):
                    scope.at[n] = None
            return ended and not any(isinstance(n, ast.Raise) for b in s.body for n in ast.walk(b))
        elif isinstance(s, ast.Try) or type(s).__name__ == "TryStar":
            # An error can come at any point of the body.
            broken = scope.copy()
            for n in bound_in(s.body):
                broken.at[n] = None
            broken.made = {}
            ended = self._block(s.body, scope)
            broken.gone |= scope.gone
            ended = self._block(s.orelse, scope) or ended
            branches = [(scope.copy(), ended)]
            for h in s.handlers:
                inner = broken.copy()
                if h.type:
                    self._ev(h.type, inner)
                if h.name:
                    inner.at[h.name] = None
                branches.append((inner, self._block(h.body, inner)))
            live = [b for b, over in branches if not over]
            scope.take(merged(live or [b for b, _ in branches]))
            over = not live
            if s.finalbody:
                # It also runs on the way out of an error, so only what holds everywhere is known in it.
                last = scope.copy()
                for n in bound_in(s.body) | {x for h in s.handlers for x in bound_in(h.body)}:
                    last.at[n] = None
                last.made = {}
                over = self._block(s.finalbody, last) or over
                for n in bound_in(s.finalbody):
                    scope.at[n] = last.at.get(n)
                scope.made = {}
            return over
        elif isinstance(s, ast.Delete):
            for t in s.targets:
                if isinstance(t, ast.Name):
                    self._set(t.id, None, scope)
                else:
                    self._target(t, None, scope)
        elif isinstance(s, (ast.Import, ast.ImportFrom)):
            for name in binds(s):
                self._set(name, None, scope)
        elif type(s).__name__ == "Match":
            self._ev(s.subject, scope)
            branches = [scope.copy()]
            for c in s.cases:
                inner = scope.copy()
                for n in bound_in([c]):
                    inner.at[n] = None
                if c.guard:
                    self._ev(c.guard, inner)
                if not self._block(c.body, inner):
                    branches.append(inner)
            scope.take(merged(branches))
        else:
            for child in ast.iter_child_nodes(s):
                if isinstance(child, ast.expr):
                    self._ev(child, scope)
        return False

    def _narrow(self, test, yes, no):
        """What an if's test says about a name in each branch."""
        if isinstance(test, ast.UnaryOp) and isinstance(test.op, ast.Not):
            return self._narrow(test.operand, no, yes)
        if isinstance(test, ast.BoolOp) and isinstance(test.op, ast.And):
            for v in test.values:
                self._narrow(v, yes, no.copy())
        if isinstance(test, ast.Name):
            fact = yes.at.get(test.id)
            if isinstance(fact, Seq) and fact.none:
                yes.at[test.id] = Seq(fact.item)
            elif isinstance(fact, Name) and fact.none:
                yes.at[test.id] = Name(*fact.types, site=fact.site)
        # if cmds.nodeType(x) == "joint": the file's own word on what x is.
        asked = self.asks_type(test, self) if self.asks_type else None
        if asked:
            name, is_one, is_none = asked
            for scope, types in ((yes, is_one), (no, is_none)):
                fact = scope.at.get(name)
                if isinstance(fact, Name) and types and fact.types & types:
                    scope.at[name] = Name(*(fact.types & types), site=fact.site)

    def _target(self, t, fact, scope):
        if isinstance(t, ast.Name):
            self._set(t.id, fact, scope)
            self.known[id(t)] = scope.at[t.id]
        elif isinstance(t, ast.Starred):
            self._target(t.value, None, scope)
        elif isinstance(t, (ast.Tuple, ast.List)):
            for i, e in enumerate(t.elts):
                exact = isinstance(fact, Items) and len(fact.items) == len(t.elts) and not any(isinstance(x, ast.Starred) for x in t.elts)
                self._target(e, fact.items[i] if exact else item_of(fact), scope)
        else:
            self._ev(t, scope)
            # Setting something on another object, or a property here, can run code.
            if not (isinstance(t, ast.Attribute) and isinstance(t.value, ast.Name) and t.value.id == "self" and t.attr not in self.defined):
                if not (isinstance(t, ast.Subscript) and isinstance(t.value, ast.Name)):
                    scope.home().made.clear()
            if isinstance(t, ast.Attribute) and t.attr in self.fields:
                self.put[t.attr] = join(self.put[t.attr], fact) if t.attr in self.put else fact
            while isinstance(t, (ast.Attribute, ast.Subscript)):
                t = t.value
            # A list changed in place is no longer known.
            if isinstance(t, ast.Name) and is_list(self._look_up(t.id, scope)):
                self._set(t.id, None, scope)

    def _escape(self, node, scope):
        """A list that gets another holder can change unseen."""
        if isinstance(node, ast.Name):
            if is_list(self._look_up(node.id, scope)):
                self._set(node.id, None, scope)
        elif isinstance(node, (ast.Tuple, ast.List, ast.Set, ast.Dict, ast.IfExp, ast.BoolOp, ast.Starred)):
            for child in ast.iter_child_nodes(node):
                self._escape(child, scope)

    # ------------------------------------------------------------------------------------------ expressions

    def _ev(self, node, scope):
        fact = self._expression(node, scope)
        self.known[id(node)] = fact
        return fact

    def _children(self, node, scope):
        for child in ast.iter_child_nodes(node):
            if isinstance(child, ast.expr):
                self._ev(child, scope)

    def _expression(self, node, scope):
        if isinstance(node, ast.Constant):
            return Lit(node.value) if isinstance(node.value, CONSTANTS) else None
        if isinstance(node, ast.Name):
            return self._look_up(node.id, scope)
        if isinstance(node, ast.JoinedStr):
            parts = []
            for v in node.values:
                if isinstance(v, ast.Constant):
                    parts.append(Lit(v.value))
                else:
                    fact = self._ev(v.value, scope)
                    parts.append(shown(fact) if v.conversion in (-1, 115) and v.format_spec is None else Str())
            return concat(parts)
        if isinstance(node, (ast.List, ast.Tuple)):
            facts = [self._ev(e, scope) for e in node.elts]
            for e in node.elts:
                self._escape(e, scope)
            return Seq(None) if any(isinstance(e, ast.Starred) for e in node.elts) else Items(facts)
        if isinstance(node, ast.Starred):
            self._ev(node.value, scope)
            return None
        if isinstance(node, ast.BinOp):
            return self._operator(node.op, self._ev(node.left, scope), self._ev(node.right, scope))
        if isinstance(node, ast.UnaryOp):
            fact = self._ev(node.operand, scope)
            if isinstance(node.op, ast.Not):
                return Num()
            if isinstance(node.op, ast.USub) and isinstance(fact, Lit) and fact.numbers():
                return Lit(*[-v for v in fact.all()])
            return Num() if is_number(fact) else None
        if isinstance(node, ast.Compare):
            self._children(node, scope)
            plain = all(isinstance(o, (ast.In, ast.NotIn, ast.Is, ast.IsNot)) for o in node.ops)
            return Num() if plain or all(self.of(x) is not None for x in [node.left, *node.comparators]) else None
        if isinstance(node, ast.BoolOp):
            facts = [self._ev(v, scope) for v in node.values]
            if isinstance(node.op, ast.Or):
                # Only a true value comes out of every side but the last.
                first = [Seq(f.item) if isinstance(f, Seq) else f for f in facts[:-1] if not (isinstance(f, Lit) and not any(f.all()))]
                return join_all(first + facts[-1:])
            return join_all(facts)
        if isinstance(node, ast.IfExp):
            self._ev(node.test, scope)
            return join(self._ev(node.body, scope), self._ev(node.orelse, scope))
        if isinstance(node, ast.Subscript):
            return self._index(node, scope)
        if isinstance(node, (ast.ListComp, ast.GeneratorExp, ast.SetComp, ast.DictComp)):
            inner = Scope(frozenset(), scope, inner=True)
            elements = [node.key, node.value] if isinstance(node, ast.DictComp) else [node.elt]
            # Twice, because each turn finds what the one before did to the scene.
            for _ in range(2):
                for g in node.generators:
                    items = self._ev(g.iter, inner)
                    if items is None:
                        inner.home().made.clear()
                    self._target(g.target, item_of(items), inner)
                    for test in g.ifs:
                        self._ev(test, inner)
                facts = [self._ev(e, inner) for e in elements]
            return None if isinstance(node, ast.DictComp) else Seq(without(facts[0]))
        if isinstance(node, ast.Lambda):
            for d in node.args.defaults + [d for d in node.args.kw_defaults if d]:
                self._ev(d, scope)
            self._function(node, self._closure(scope, node))
            return None
        if isinstance(node, ast.NamedExpr):
            fact = self._ev(node.value, scope)
            self._target(node.target, None if is_list(fact) else fact, scope)
            return fact
        if isinstance(node, ast.Call):
            return self._call(node, scope)
        self._children(node, scope)
        if isinstance(node, ast.Attribute) and node.attr in self.defined:
            parent = self.parents[id(node)]
            if not (isinstance(parent, ast.Call) and parent.func is node):
                scope.home().made.clear()  # it may be a property
        if isinstance(node, ast.Attribute) and isinstance(node.ctx, ast.Load) and node.attr in self.fields:
            return self.held.get(node.attr)
        if isinstance(node, (ast.Yield, ast.YieldFrom, ast.Await)):
            scope.home().made.clear()
        return None

    def _operator(self, op, a, b):
        if isinstance(op, ast.Add):
            # Only a string adds to a string, so with one on either side both are.
            if is_text(a) or is_text(b):
                return concat([a if is_text(a) else Str(), b if is_text(b) else Str()])
            if isinstance(a, Items) and isinstance(b, Items):
                return Items(a.items + b.items)
            if is_list(a) and is_list(b):
                return Seq(_either_item(a, b))
        if isinstance(op, ast.Mod) and isinstance(a, Lit) and a.strings():
            return join_all(percent(text, b) for text in a.all())
        return Num() if is_number(a) and is_number(b) else None

    def _index(self, node, scope):
        fact = self._ev(node.value, scope)
        if isinstance(node.slice, ast.Slice):
            self._children(node.slice, scope)
            return Seq(item_of(fact)) if is_list(fact) else Str() if is_text(fact) else None
        at = self._ev(node.slice, scope)
        if isinstance(fact, Items) and isinstance(at, Lit) and len(at.values) == 1 and type(at.all()[0]) is int:
            i = at.all()[0]
            return fact.items[i] if -len(fact.items) <= i < len(fact.items) else None
        return item_of(fact) if is_list(fact) else Str() if is_text(fact) else None

    def _call(self, node, scope):
        func = node.func
        name = self.resolve(func)
        base = self._ev(func.value, scope) if isinstance(func, ast.Attribute) else None
        if not isinstance(func, (ast.Attribute, ast.Name)):
            self._ev(func, scope)
        args = [self._ev(a, scope) for a in node.args]
        for k in node.keywords:
            self._ev(k.value, scope)
        if name:
            return self._maya(name, node, scope)
        called = func.id if isinstance(func, ast.Name) else ""
        if called in READERS | NUMBERS and called not in self.defined and not self._bound(called, scope):
            # These can run code: a key function, or a generator read to its end.
            if node.keywords or called in GOES_THROUGH and any(a is None for a in args):
                scope.home().made.clear()
            return self._builtin(called, args)
        if isinstance(func, ast.Attribute):
            named = {k.arg: self.of(k.value) for k in node.keywords}
            if is_text(base):
                if func.attr == "format" and isinstance(base, Lit):
                    return join_all(formatted(text, args, named) for text in base.all())
                return Str() if func.attr in TEXT_METHODS else Seq(Str()) if func.attr in TEXT_LISTS else Num() if func.attr in TEXT_NUMBERS else None
            if is_list(base) and isinstance(func.value, ast.Name):
                return self._list_method(node, func.value.id, func.attr, base, args, scope)
        for a in [*node.args, *(k.value for k in node.keywords)]:
            self._escape(a, scope)
        # It can run anything.
        scope.home().made.clear()
        target = None
        if called:
            target = self.private.get(called)
        elif isinstance(func, ast.Attribute) and isinstance(func.value, ast.Name) and func.value.id in ("self", "cls"):
            target = self.private.get(func.attr)
        if target is None:
            return self.returns.get(called) if called in self.plain and not self._bound_inside(called, scope) else None
        self._pass(target, node, args, not called)
        return self.returns.get(target.name)

    def _maya(self, name, node, scope):
        """A Maya command: its fact, and what it does to the objects made here."""
        home = scope.home()
        self.states[id(node)] = dict(home.made), home.gone
        fact, does = self.command(name, node, self)
        if does is None:
            home.made.clear()
        for site, attribute in does or ():
            if attribute == "gone":
                home.gone |= {site}
            for at in home.made if site is None else [site] if site in home.made else []:
                home.made[at] = home.made[at] | {attribute}
        if id(node) in sites(fact):
            # The object this call made the time before is no longer the last one.
            s = scope
            while s is not None:
                s.at = {k: without(v, id(node)) for k, v in s.at.items()}
                s = s.outer if s.inner else None
            home.made[id(node)] = frozenset()
            home.gone -= {id(node)}
        return fact

    def _bound(self, name, scope):
        while scope is not None:
            if name in scope.at or name in scope.local:
                return True
            scope = scope.outer
        return name in self.assigned or name in self.globals

    def _bound_inside(self, name, scope):
        while scope is not None and not scope.module:
            if name in scope.at or name in scope.local:
                return True
            scope = scope.outer
        return False

    def _builtin(self, called, args):
        if called in NUMBERS:
            return Num()
        if called == "str" and len(args) == 1:
            return shown(args[0])
        if called == "range":
            return Seq(Num())
        if called == "zip":
            return Seq(Items([item_of(a) for a in args]))
        if called == "enumerate" and args:
            return Seq(Items([Num(), item_of(args[0])]))
        if called in ("list", "tuple", "sorted", "reversed", "set", "frozenset"):
            if not args:
                return Items([])
            if called in ("list", "tuple") and isinstance(args[0], Items):
                return args[0]
            return Seq(item_of(args[0]))
        return None

    def _list_method(self, node, held, method, base, args, scope):
        """A method of a list a variable holds. Lists of outer scopes are only ever read, so only a local one can change."""
        if method == "append" and len(args) == 1:
            self._escape(node.args[0], scope)
            self._set(held, Seq(without(_either_item(base, Items([args[0]])))), scope)
            return Lit(None)
        if method == "extend" and len(args) == 1:
            self._set(held, Seq(_either_item(base, Seq(item_of(args[0])))), scope)
            return Lit(None)
        if method in ("index", "count"):
            return Num()
        if method in ("remove", "sort", "reverse", "clear"):
            self._set(held, Seq(item_of(base)), scope)
            return Lit(None)
        if method == "pop":
            self._set(held, Seq(item_of(base)), scope)
            return item_of(base)
        if method == "copy":
            return base
        self._set(held, None, scope)
        return None

    def _pass(self, target, node, args, method):
        """Notes what a private function is given here."""
        a = target.args
        places = [x.arg for x in a.posonlyargs + a.args]
        if method and not any(isinstance(d, ast.Name) and d.id == "staticmethod" for d in target.decorator_list):
            places = places[1:]
        given = {}
        if not any(isinstance(x, ast.Starred) for x in node.args) and all(k.arg for k in node.keywords):
            given = dict(zip(places, args))
            given.update({k.arg: self.of(k.value) for k in node.keywords})
            defaults = dict(zip([x.arg for x in a.posonlyargs + a.args][::-1], a.defaults[::-1]))
            defaults.update({x.arg: d for x, d in zip(a.kwonlyargs, a.kw_defaults) if d})
            for n, d in defaults.items():
                if n not in given and isinstance(d, ast.Constant) and isinstance(d.value, CONSTANTS):
                    given[n] = Lit(d.value)
        every = [x.arg for x in a.posonlyargs + a.args + a.kwonlyargs]
        # Lists are shared with the caller, who may change them.
        new = {n: None if is_list(given.get(n)) else without(given.get(n)) for n in every}
        old = self.passed.get(id(target))
        self.passed[id(target)] = new if old is None else {n: join(old[n], new[n]) for n in every}


def binds(n):
    """The names one node binds in the scope it is in."""
    if isinstance(n, ast.Name):
        return [n.id] if isinstance(n.ctx, (ast.Store, ast.Del)) else []
    if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
        return [n.name]
    if isinstance(n, ast.ExceptHandler):
        return [n.name] if n.name else []
    if isinstance(n, ast.arg):
        return [n.arg]
    if isinstance(n, (ast.Import, ast.ImportFrom)):
        return [(a.asname or a.name).split(".")[0] for a in n.names]
    if type(n).__name__ in ("MatchAs", "MatchStar"):
        return [n.name] if n.name else []
    if type(n).__name__ == "MatchMapping":
        return [n.rest] if n.rest else []
    return []


def bound_in(body):
    """Names a block of statements gives a value or changes in place. Functions inside it keep theirs."""
    out, stack = set(), list(body)
    while stack:
        n = stack.pop()
        out.update(binds(n))
        if isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute) and isinstance(n.func.value, ast.Name):
            if n.func.attr in ("append", "extend", "insert", "remove", "pop", "sort", "reverse", "clear"):
                out.add(n.func.value.id)
        if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
            continue
        stack.extend(ast.iter_child_nodes(n))
    return out


def generator(function):
    stack = list(function.body)
    while stack:
        n = stack.pop()
        if isinstance(n, (ast.Yield, ast.YieldFrom)):
            return True
        if not isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
            stack.extend(ast.iter_child_nodes(n))
    return False


def captured(tree):
    """Names that functions use without binding them, which are some outer scope's."""
    out = set()
    for f in ast.walk(tree):
        if isinstance(f, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            body = f.body if isinstance(f.body, list) else [f.body]
            own = {a.arg for a in ast.walk(f.args) if isinstance(a, ast.arg)}
            stack = list(body)
            used = set()
            while stack:
                n = stack.pop()
                own.update(binds(n))
                if isinstance(n, ast.Name) and isinstance(n.ctx, ast.Load):
                    used.add(n.id)
                if not isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
                    stack.extend(ast.iter_child_nodes(n))
            out |= used - own
    return out


def plain_functions(tree):
    """A module's own functions by name, the ones nothing in the file replaces or wraps. A call by name gives what they return."""
    found, bound = {}, {}
    for n in ast.walk(tree):
        for name in binds(n):
            bound[name] = bound.get(name, 0) + 1
    for n in tree.body:
        if isinstance(n, ast.FunctionDef) and not n.decorator_list and bound.get(n.name) == 1:
            found[n.name] = n
    return found


def stored_fields(tree):
    """The attribute names a file sets on objects, "*" when setattr may set any."""
    out = set()
    for n in ast.walk(tree):
        if isinstance(n, ast.Attribute) and isinstance(n.ctx, (ast.Store, ast.Del)):
            out.add(n.attr)
        elif isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "setattr":
            name = n.args[1] if len(n.args) > 1 else None
            out.add(name.value if isinstance(name, ast.Constant) else "*")
    return out


class Foreign:
    """What the tool's other files do with one of its files. fields: the attributes they set on objects. names: what they take from
    modules that aren't Maya's. stars: the modules they import everything from."""

    def __init__(self, fields=(), names=(), stars=()):
        self.fields, self.names, self.stars = frozenset(fields), frozenset(names), frozenset(stars)


def seen_from_outside(tree):
    """What one file does with the tool's others, as Foreign."""
    names, stars = set(), set()
    for n in ast.walk(tree):
        if isinstance(n, ast.ImportFrom) and (n.level or (n.module or "").split(".")[0] not in ("maya", "pymel")):
            names.update(a.name for a in n.names)
            if any(a.name == "*" for a in n.names):
                stars.add((n.module or "").split(".")[-1])
        elif isinstance(n, ast.Attribute) and not (isinstance(n.value, ast.Name) and n.value.id in ("maya", "pymel")):
            names.add(n.attr)
    return Foreign(stored_fields(tree), names, stars)


def steady_fields(tree, foreign):
    """The attributes whose every value the file shows: set only as self.name = value, and nowhere else in the tool."""
    parents = {id(c): p for p in ast.walk(tree) for c in ast.iter_child_nodes(p)}
    good, bad = set(), set(foreign)
    for n in ast.walk(tree):
        if isinstance(n, ast.Attribute) and isinstance(n.ctx, (ast.Store, ast.Del)):
            ours = isinstance(parents[id(n)], (ast.Assign, ast.AnnAssign)) and isinstance(n.value, ast.Name) and n.value.id == "self"
            (good if ours else bad).add(n.attr)
        elif isinstance(n, ast.ClassDef):
            # A class's own value, a property or a method of that name is another one it can have.
            bad.update(bound_in(n.body))
        elif isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "setattr":
            name = n.args[1] if len(n.args) > 1 else None
            bad.add(name.value if isinstance(name, ast.Constant) else "*")
    if "*" in bad:
        return set()
    for n in ast.walk(tree):
        # A list read for anything but its items may be changed there.
        if isinstance(n, ast.Attribute) and n.attr in good and isinstance(n.ctx, ast.Load):
            up = parents[id(n)]
            if isinstance(up, ast.Attribute) and up.attr in ("append", "extend", "insert", "remove", "pop", "sort", "reverse", "clear") \
                    or isinstance(up, ast.Subscript) and not isinstance(up.ctx, ast.Load):
                bad.add(n.attr)
    return good - bad


def private_functions(tree):
    """Functions only this file calls, by name. They are underscored or nested ones, defined once and only ever called."""
    found, nested = {}, set()

    def walk(node, inside):
        for child in ast.iter_child_nodes(node):
            if isinstance(child, (ast.FunctionDef, ast.AsyncFunctionDef)):
                found.setdefault(child.name, []).append(child)
                if inside:
                    nested.add(child.name)
                walk(child, True)
            else:
                walk(child, inside)

    walk(tree, False)
    calls, uses, texts = {}, {}, []
    for n in ast.walk(tree):
        if isinstance(n, ast.Call):
            called = n.func.id if isinstance(n.func, ast.Name) else None
            if isinstance(n.func, ast.Attribute) and isinstance(n.func.value, ast.Name) and n.func.value.id in ("self", "cls"):
                called = n.func.attr
            calls[called] = calls.get(called, 0) + 1
        if isinstance(n, ast.Name) and not isinstance(n.ctx, ast.Del):
            uses[n.id] = uses.get(n.id, 0) + 1
        elif isinstance(n, ast.Attribute):
            uses[n.attr] = uses.get(n.attr, 0) + 1
        elif isinstance(n, ast.Constant) and isinstance(n.value, str):
            texts.append(n.value)
    texts = "\n".join(texts)
    out = {}
    for name, defs in found.items():
        hidden = name in nested or name.startswith("_") and not name.endswith("__")
        plain = all(isinstance(x, ast.Name) and x.id in ("staticmethod", "classmethod") for x in defs[0].decorator_list)
        # A name in a string may be a callback or an __all__ entry.
        if hidden and plain and len(defs) == 1 and uses.get(name, 0) == calls.get(name, 0) and name not in texts:
            out[name] = defs[0]
    return out
