"""Rewriting one Python file: every Maya call is looked up in the command table, and changes when its Lila equivalent is exact."""

import ast
import collections
import io
import re
import tokenize

from maya import _registry
from maya._translate import facts

CMDS = "maya.cmds"
PYMEL = ("pymel.core", "pymel.all", "pymel")
OPENMAYA = ("maya.OpenMaya", "maya.OpenMayaUI", "maya.OpenMayaAnim", "maya.OpenMayaFX", "maya.OpenMayaMPx", "maya.OpenMayaRender", "maya.api.OpenMaya",
            "maya.api.OpenMayaUI", "maya.api.OpenMayaAnim", "maya.api.OpenMayaRender")
MODULES = (CMDS, "maya.mel", "maya.utils", "maya.standalone", *PYMEL, *OPENMAYA)
# pymel's functions that hand what they are given to the command of the same name and give back what it does.
PYMEL_PLAIN = {"undoInfo", "undo", "redo", "currentTime", "playbackOptions", "warning", "error", "select"}
QT = {"PySide2": "PySide6", "shiboken2": "shiboken6"}
# Names of Lila's that come from the package itself, not from its commands.
PACKAGE = {"node", "selected", "Node", "undo_chunk", "warning", "info", "error"}


# A suggestion's first doubt, as what to check before taking it.
_LILA_OBJECT = "that it names a Lila object, not a shape"
CHECKS = {"what the object is isn't known": _LILA_OBJECT, "the object may be a shape": _LILA_OBJECT, "a name written out can also be a shape's": _LILA_OBJECT,
          "a name can also be a shape's": _LILA_OBJECT, "something may drive or lock the attribute": "that nothing drives or locks the attribute",
          "there may be no object": "that it is given an object"}


def checkable(why):
    """Whether a reader can settle a doubt by looking at their own scene and code. A flag or attribute Lila lacks they can't."""
    return why in CHECKS or why.startswith(("the object may be", "Lila keeps", "Lila names", "Lila lists", "shapes and components"))


class Left(Exception):
    """Why a call stays as it is."""


class Call:
    """One call of a Maya command, as its Lila equivalent reads it. Flags are by their long names."""

    def __init__(self, rewriter, node, name, analysis, lenient=False):
        self.name, self.node, self.analysis, self._rewriter = name, node, analysis, rewriter
        # A call read only to suggest what it may become: what it needs is noted rather than refused.
        self.unsure = [] if lenient else None
        self.args = node.args
        entry = _registry.entry(name)
        self.mode, self.flags, self.problem = "create", {}, ""
        if entry is None:
            self.problem = "Lila's Maya layer lacks the command too"
            return
        if any(isinstance(a, ast.Starred) for a in node.args[:-1]):
            self.problem = "the number of arguments isn't known"
        for k in node.keywords:
            if k.arg is None:
                self.problem = "flags come from a dict"
            elif k.arg in ("q", "query", "e", "edit") and k.arg not in entry.flags:
                value = k.value.value if isinstance(k.value, ast.Constant) else None
                if value in (True, 1):
                    self.mode = "query" if k.arg[0] == "q" else "edit"
                elif value not in (False, 0):
                    self.problem = "the mode isn't known"
            elif k.arg not in entry.flags:
                self.problem = f"flag '{k.arg}' isn't supported"
            else:
                self.flags[entry.flags[k.arg]] = k

    # What the call is.

    def needs(self, condition, why):
        if not condition:
            if self.unsure is None:
                raise Left(why)
            if why and why not in self.unsure:
                self.unsure.append(why)

    def only(self, *flags):
        """Leaves the call when it has a flag its equivalent doesn't take."""
        extra = sorted(set(self.flags) - set(flags))
        self.needs(not extra, f"flag '{extra[0]}'" if extra else "")

    def has(self, flag):
        return flag in self.flags

    def value(self, flag):
        return self.flags[flag].value if flag in self.flags else None

    def literal(self, flag, default=None):
        """A flag's value when the source spells it. Leaves the call when the flag is given and its value isn't known."""
        if flag not in self.flags:
            return default
        node = self.flags[flag].value
        if isinstance(node, ast.Constant):
            return node.value
        fact = self.analysis.of(node)
        self.needs(isinstance(fact, facts.Lit) and len(fact.values) == 1, f"the value of '{flag}' isn't known")
        return fact.all()[0]

    def literal_arg(self, at):
        """An argument the source spells. Leaves the call when its value isn't known."""
        fact = self.fact(at)
        self.needs(isinstance(fact, facts.Lit) and len(fact.values) == 1, "what it is given isn't known")
        return fact.all()[0]

    def on(self, flag):
        return bool(self.literal(flag, False))

    def fact(self, at):
        """What an argument (by position) or a flag's value (by name) can be."""
        if isinstance(at, str):
            return self.analysis.of(self.flags[at].value) if at in self.flags else None
        return self.analysis.of(self.args[at]) if at < len(self.args) else None

    def types(self, at, allowed):
        """The types of the object an argument names. Leaves the call unless all are allowed."""
        fact = self.fact(at)
        self.needs(isinstance(fact, facts.Name), "what the object is isn't known")
        self.needs(not fact.none, "there may be no object")
        self.there(fact)
        other = sorted(fact.types - set(allowed))
        self.needs(not other, f"the object may be {a_kind(other)}" if other else "")
        return fact.types

    def there(self, fact):
        """Leaves the call when the object it names has been deleted, since another may have its name by now."""
        self.needs(fact.site not in self.analysis.gone(self.node), "the object is deleted")

    @property
    def site(self):
        """What a fact names this call by, for the object it makes."""
        return id(self.node)

    @property
    def made(self):
        """What has been done since to each object the code around this call made. See facts.Scope."""
        return self.analysis.made(self.node)

    @property
    def unused(self):
        """The result goes nowhere."""
        return isinstance(self._rewriter.parents.get(id(self.node)), ast.Expr)

    @property
    def parent(self):
        return self._rewriter.parents.get(id(self.node))

    def src(self, node):
        """An expression's text, what is inside it already translated."""
        return self._rewriter.source(node)

    def arg(self, at):
        return self.src(self.args[at])

    def flag(self, name):
        return self.src(self.flags[name].value)

    # What it becomes.

    def same(self, command=None, drop=(), names=None, mode=False):
        """The same call of a Lila command, its layout kept. Flags get the names they have in names, or their long ones. mode keeps query=True."""
        return Same(command or self.name, set(drop), names or {}, mode)

    def becomes(self, text, over=None):
        """The call replaced by an expression, its Lila names written lila("name"). over: a node around the call to replace instead."""
        return New(text, over)

    def ends(self, at, old, new):
        """Changes the end of the string an argument is: n + ".worldMatrix[0]". Leaves the call when its text isn't there to change."""
        node = self.args[at]
        while not isinstance(node, ast.Constant):
            if isinstance(node, ast.BinOp):
                node = node.right if isinstance(node.op, ast.Add) else node.left
            elif isinstance(node, ast.JoinedStr) and node.values:
                node = node.values[-1]
            elif isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == "format":
                node = node.func.value
            else:
                raise Left("the attribute's name is put together")
        a, b = self._rewriter.span(node)
        start = self._rewriter.text.rfind(old, a, b)
        self.needs(start >= 0 and isinstance(node.value, str) and node.value.endswith(old), "the attribute's name is put together")
        self._rewriter.edits.append((start, start + len(old), new))

    def index(self, number):
        """When the call is only indexed by this number, the node doing it; None otherwise."""
        up = self.parent
        if isinstance(up, ast.Subscript) and up.value is self.node and isinstance(up.slice, ast.Constant) and up.slice.value == number \
                and type(up.slice.value) is int:
            return up
        return None


def a_kind(types):
    """"a joint" for the first of some types, the plainest first."""
    first = min(types, key=lambda t: (["shape", "constraint", "component"].index(t) if t in ("shape", "constraint", "component") else 9, t))
    if first == "shaped":
        return "an object with a shape"
    return f"{'an' if first[0] in 'aeiou' else 'a'} {first}"


def _one_group(text):
    """Whether the first bracket of a text closes at its end."""
    depth = 0
    for i, c in enumerate(text):
        depth += (c == "(") - (c == ")")
        if depth == 0:
            return i == len(text) - 1
    return False


class Same:
    def __init__(self, command, drop, names, mode):
        self.command, self.drop, self.names, self.mode = command, drop, names, mode


class New:
    """Text in place of a call. over: a node around the call that the text stands for instead."""

    def __init__(self, text, over=None):
        self.text, self.over = text, over


def lila(name):
    """A Lila command or function in the text of an equivalent: the file gets its import, and another name where its own hides it."""
    return name + "\0"


class Rewriter:
    def __init__(self, text, tree, foreign=None, module=""):
        self.text, self.tree = text, tree
        self.foreign, self.module = foreign or facts.Foreign(), module
        # Only what Python ends a line at: a form feed or a Unicode separator is part of one.
        self.lines = re.findall(r"[^\r\n]*(?:\r\n|\r|\n)|[^\r\n]+", text)
        self.starts = [0]
        for line in self.lines:
            self.starts.append(self.starts[-1] + len(line))
        self.parents = {id(c): p for p in ast.walk(tree) for c in ast.iter_child_nodes(p)}
        self.edits = []
        self.uses = set()
        self.converted, self.changed = collections.Counter(), collections.Counter()
        self.left = []  # (line, api, name, reason)
        self.suggested = []  # (line, what the call may become, what to check first)
        self.values = []  # commands used without calling them
        self.modules, self.members = {}, {}
        self._imports()
        self.analysis = facts.Analysis(tree, self._command, self._fact, self.foreign.fields, self._asks_type)
        self.taken = self._taken()
        self.patched = {".".join(self.resolve(n)[1]) for n in ast.walk(tree) if isinstance(n, ast.Attribute) and isinstance(n.ctx, ast.Store) and self.resolve(n)}
        self.comments = self._comment_places()

    # ------------------------------------------------------------------------------------------ text

    def offset(self, line, column):
        # ast counts columns in UTF-8 bytes.
        text = self.lines[line - 1]
        return self.starts[line - 1] + (column if text.isascii() else len(text.encode("utf-8")[:column].decode("utf-8")))

    def span(self, node):
        return self.offset(node.lineno, node.col_offset), self.offset(node.end_lineno, node.end_col_offset)

    def source(self, node):
        a, b = self.span(node)
        return self._edited(a, b)

    def _edited(self, a, b):
        out = self.text[a:b]
        for s, e, new in sorted((e for e in self.edits if a <= e[0] and e[1] <= b), reverse=True):
            out = out[: s - a] + new + out[e - a :]
        return out

    def replace(self, a, b, new):
        self.edits = [e for e in self.edits if not (a <= e[0] and e[1] <= b and e[0] < e[1])]
        self.edits.append((a, b, new))

    def _comment_places(self):
        out = []
        try:
            for t in tokenize.generate_tokens(io.StringIO(self.text).readline):
                if t.type == tokenize.COMMENT:
                    out.append(self.starts[t.start[0] - 1] + t.start[1])
        except (tokenize.TokenError, IndentationError, IndexError):
            pass
        return out

    # ------------------------------------------------------------------------------------------ names

    def _imports(self):
        """Which names are Maya's modules or their members. A name that is also something else is followed scope by scope."""
        self.binders = {}
        for n in ast.walk(self.tree):
            for name, maya in self._bindings(n):
                home = self._function_of(n)
                seen = self.binders.setdefault(id(home), {})
                # Maya's, unless the same scope also binds it to something else.
                seen[name] = maya if name not in seen else seen[name] and maya

    def _bindings(self, n):
        """(name, whether it is Maya's) for each name a node binds. Maya's are noted as they are met."""
        if isinstance(n, ast.Import):
            for a in n.names:
                bound = a.asname or a.name.split(".")[0]
                if a.name in MODULES:
                    self.modules[a.asname or a.name] = a.name
                if not a.asname and a.name.split(".")[0] in ("maya", "pymel"):
                    # "import maya.cmds" binds maya, and maya.mel is found there too once anything has imported it.
                    for m in MODULES:
                        if m.split(".")[0] == bound and "." in m:
                            self.modules.setdefault(m, m)
                yield bound, a.name in MODULES or a.name.split(".")[0] in ("maya", "pymel")
        elif isinstance(n, ast.ImportFrom):
            for a in n.names:
                full = f"{n.module}.{a.name}"
                ours = not n.level and (full in MODULES or n.module in MODULES)
                if ours and full in MODULES:
                    self.modules[a.asname or a.name] = full
                elif ours and a.name == "*":
                    self.members["*"] = n.module
                elif ours:
                    self.members[a.asname or a.name] = (n.module, a.name)
                if a.name != "*":
                    yield a.asname or a.name, ours
        elif isinstance(n, ast.Assign) and len(n.targets) == 1 and isinstance(n.targets[0], ast.Name):
            value = self._dotted(n.value)
            if value in self.modules:
                self.modules[n.targets[0].id] = self.modules[value]
            # cmds = None where the import failed leaves nothing to call.
            nothing = isinstance(n.value, ast.Constant) and n.value.value is None
            yield n.targets[0].id, value in self.modules or nothing
        elif isinstance(n, ast.Name) and isinstance(n.ctx, (ast.Store, ast.Del)):
            up = self.parents.get(id(n))
            if not (isinstance(up, ast.Assign) and len(up.targets) == 1 and up.targets[0] is n):
                yield n.id, False
        else:
            for name in facts.binds(n):
                yield name, False

    def _function_of(self, node):
        """The function or module whose names a node binds or uses. A function's own name belongs outside it."""
        at = self.parents.get(id(node))
        child = node
        while at is not None and not isinstance(at, ast.Module):
            if isinstance(at, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)) and not (
                    child in getattr(at, "decorator_list", ()) or child in getattr(at.args, "defaults", ()) and not isinstance(child, ast.arguments)):
                return at
            child, at = at, self.parents.get(id(at))
        return at or self.tree

    def _is_maya(self, name_node):
        """Whether a name means Maya's module here, going out from the function it is in."""
        at = self._function_of(name_node)
        while True:
            seen = self.binders.get(id(at), {})
            if name_node.id in seen:
                return seen[name_node.id]
            if at is self.tree:
                return True
            at = self._function_of(at)

    def _dotted(self, node):
        parts = []
        while isinstance(node, ast.Attribute):
            parts.append(node.attr)
            node = node.value
        return ".".join([node.id, *reversed(parts)]) if isinstance(node, ast.Name) else None

    def resolve(self, func):
        """(module, member path) of a name from a Maya module, or None."""
        path = self._dotted(func)
        if path is None:
            return None
        parts = path.split(".")
        first = func
        while isinstance(first, ast.Attribute):
            first = first.value
        if not self._is_maya(first):
            return None
        for n in range(len(parts) - 1, 0, -1):
            module = self.modules.get(".".join(parts[:n]))
            if module:
                return module, parts[n:]
        if parts[0] in self.members and isinstance(self.members[parts[0]], tuple):
            module, name = self.members[parts[0]]
            return module, [name, *parts[1:]]
        star = self.members.get("*")
        if star and len(parts) == 1 and parts[0] not in self._own_names():
            if star == CMDS and _registry.entry(parts[0]) or star in PYMEL and (_registry.entry(parts[0]) or parts[0] in ("PyNode", "selected")):
                return star, parts
        return None

    def _own_names(self):
        if not hasattr(self, "_own"):
            import builtins

            self._own = set(dir(builtins)) | {name for n in ast.walk(self.tree) for name in facts.binds(n)}
        return self._own

    def _taken(self):
        """Names the file uses for things of its own, which would hide Lila's."""
        own = {name for n in ast.walk(self.tree) for name in facts.binds(n)}
        own |= {n.id for n in ast.walk(self.tree) if isinstance(n, ast.Name)}
        return own

    def _command(self, func):
        """The Maya command a call's function is, for the analysis."""
        hit = self.resolve(func)
        return hit[1][0] if hit and hit[0] == CMDS and len(hit[1]) == 1 else None

    def _asks_type(self, test, analysis):
        """A test of cmds.nodeType(x) or objectType(x) against types the source spells, as facts.Analysis reads it."""
        call, wanted, turned = test, None, False
        if isinstance(test, ast.Compare) and len(test.ops) == 1 and isinstance(test.ops[0], (ast.Eq, ast.NotEq, ast.In, ast.NotIn)):
            call, other = test.left, test.comparators[0]
            turned = isinstance(test.ops[0], (ast.NotEq, ast.NotIn))
            fact = analysis.of(other)
            if isinstance(test.ops[0], (ast.In, ast.NotIn)):
                each = fact.items if isinstance(fact, facts.Items) else ()
                wanted = [i.all()[0] for i in each if isinstance(i, facts.Lit) and len(i.values) == 1] if each else None
                if wanted is not None and len(wanted) != len(each):
                    return None
            else:
                wanted = fact.all() if isinstance(fact, facts.Lit) and len(fact.values) == 1 else None
        name = self._command(call.func) if isinstance(call, ast.Call) else None
        if name not in ("nodeType", "objectType") or len(call.args) != 1 or not isinstance(call.args[0], ast.Name):
            return None
        asked = Call(self, call, name, analysis)
        if asked.problem or asked.mode != "create":
            return None
        if wanted is None and name == "objectType" and set(asked.flags) == {"isType"} and call is test:
            fact = asked.fact("isType")
            wanted = fact.all() if isinstance(fact, facts.Lit) and len(fact.values) == 1 else None
        elif asked.flags:
            return None
        if not wanted or not all(isinstance(t, str) for t in wanted):
            return None
        from maya._equivalents import scene

        is_one, is_none = scene.types_named(wanted, name)
        return (call.args[0].id, is_none, is_one) if turned else (call.args[0].id, is_one, is_none)

    def _fact(self, name, node, analysis):
        """What a command gives back, and what it does to the objects made here."""
        equivalent = _registry.EQUIVALENTS.get(name)
        if not equivalent:
            return None, None
        call = Call(self, node, name, analysis)
        if call.problem:
            return None, None
        out = []
        for ask in (equivalent.returns, equivalent.does):
            try:
                out.append(ask(call) if ask else None)
            except Left:
                out.append(None)
        return tuple(out)

    # ------------------------------------------------------------------------------------------ calls

    def run(self):
        self.windows, self.unwrapped = set(), set()
        for n in ast.walk(self.tree):
            if isinstance(n, ast.Call) and self._is_main_window(n):
                self._held_window(n)
        self._visit(self.tree)
        self._rename_qt()

    def _visit(self, node):
        for child in ast.iter_child_nodes(node):
            self._visit(child)
        if isinstance(node, ast.Call):
            self._call(node)
        elif isinstance(node, (ast.Attribute, ast.Name)) and isinstance(node.ctx, ast.Load):
            up = self.parents.get(id(node))
            if isinstance(up, ast.Attribute) or isinstance(up, ast.Call) and up.func is node:
                return
            hit = self.resolve(node)
            if hit and hit[0] in (CMDS, *PYMEL) and hit[1]:
                self.values.append((node.lineno, hit[0], ".".join(hit[1])))

    def _call(self, node):
        func = node.func
        if isinstance(func, ast.Call) and isinstance(func.func, ast.Name) and func.func.id == "getattr" and func.args \
                and self.modules.get(self._dotted(func.args[0]) or "") == CMDS:
            self.left.append((node.lineno, "cmds", "getattr(cmds, ...)", "the command's name is made as it runs"))
            return
        hit = self.resolve(func)
        if not hit:
            self._other(node)
            return
        module, path = hit
        name = ".".join(path)
        if module in PYMEL and name not in PYMEL_PLAIN and name != "mel.eval":
            self.left.append((node.lineno, "pymel", name, "no rule"))
            return
        if id(node) in self.windows:
            return
        if module in OPENMAYA:
            if not self._message(node, path):
                self.left.append((node.lineno, "OpenMaya", name, "OpenMaya"))
            return
        if module in ("maya.mel", *PYMEL) and name in ("eval", "mel.eval"):
            try:
                self._evaluated(node)
                self.converted["mel"] += 1
            except Left as why:
                self.left.append((node.lineno, "mel", "mel.eval", str(why)))
            return
        if module != CMDS and module not in PYMEL:
            self.left.append((node.lineno, module.split(".")[-1], f"{module.split('.')[-1]}.{name}", "no rule"))
            return
        api = "cmds" if module == CMDS else "pymel"
        try:
            self._convert(node, name)
            self.converted[api] += 1
            self.changed[api, name] += 1
        except Left as why:
            self.left.append((node.lineno, api, name, str(why)))
            self._suggest(node, name)

    def _suggest(self, node, name):
        """What a call left on maya.cmds may become, and what to check first, for its mark. Nothing in the file changes."""
        call = Call(self, node, name, self.analysis, lenient=True)
        equivalent = _registry.EQUIVALENTS.get(name)
        if call.problem or name in self.patched or not equivalent or not equivalent.rule:
            return
        edits, uses = list(self.edits), set(self.uses)
        try:
            try:
                made = equivalent.rule(call)
            except Exception:
                # A rule stops where what it needs isn't there; the plain call of Lila's command is what remains.
                made = call.same()
                if not call.unsure:
                    return
            if made is None or not call.unsure:
                return
            self._apply(node, call, made)
            text = self.source(made.over if isinstance(made, New) and made.over is not None else node).replace("\0", "")
        except Exception:
            return
        finally:
            self.edits, self.uses = edits, uses
        # What a rule notes after its first unmet need may come of reading on past it, so only the first counts.
        first = call.unsure[0]
        if "\n" not in text and len(text) <= 120 and checkable(first):
            self.suggested.append((node.lineno, text, CHECKS.get(first, first)))

    def _convert(self, node, name):
        call = Call(self, node, name, self.analysis)
        call.needs(not call.problem, call.problem)
        call.needs(name not in self.patched, "the file replaces it with its own")
        equivalent = _registry.EQUIVALENTS.get(name)
        call.needs(equivalent and equivalent.rule, equivalent.note if equivalent and equivalent.note else "no rule")
        made = equivalent.rule(call)
        call.needs(made is not None, equivalent.note or "no rule for this form")
        self._apply(node, call, made)

    def _apply(self, node, call, made):
        """Writes a rule's result over the call."""
        if isinstance(made, Same):
            self._same(node, call, made)
            self.uses.add(made.command)
            return
        # A product needs no brackets where nothing binds tighter.
        up = self.parents.get(id(node))
        if made.text.startswith("(") and isinstance(up, (ast.Assign, ast.Return, ast.Expr, ast.Call, ast.keyword, ast.Tuple, ast.List, ast.Compare)) \
                and not (isinstance(up, ast.Call) and up.func is node) and made.over is None and _one_group(made.text):
            made.text = made.text[1:-1]
        a, b = self.span(made.over or node)
        if any(a <= c < b for c in self.comments):
            raise Left("there is a comment inside the call")
        self.replace(a, b, made.text)
        self.uses.update(re.findall(r"(\w+)\0", made.text))

    def _evaluated(self, node):
        """mel.eval of MEL the source spells, whose every statement has a Lila equivalent. What it sets would be MEL's own variables."""
        fact = self.analysis.of(node.args[0]) if len(node.args) == 1 and not node.keywords else None
        if not isinstance(fact, facts.Lit) or len(fact.values) != 1 or not fact.strings():
            raise Left("the MEL is made as it runs")
        if not isinstance(self.parents.get(id(node)), ast.Expr):
            raise Left("what the MEL gives back is used")
        from maya._translate import mel

        text, report = mel.python_of(fact.all()[0])
        if report["error"] or report["left"] or not text:
            raise Left("the MEL has no exact Python" + (f": {report['left'][0][2]}" if report["left"] else ""))
        tree = ast.parse(text)
        steps = [n for n in tree.body if not isinstance(n, ast.ImportFrom)]
        if not steps or not all(isinstance(n, ast.Expr) and isinstance(n.value, ast.Call) for n in steps):
            raise Left("the MEL sets variables or does more than run commands")
        inner = Rewriter(text, tree)
        inner.run()
        if inner.left:
            raise Left(f"its {inner.left[0][2]}: {inner.left[0][3]}")
        a, b = self.span(node)
        if any(a <= c < b for c in self.comments):
            raise Left("there is a comment inside the call")
        start = self.starts[node.lineno - 1]
        indent = self.text[start:a]
        if len(steps) > 1 and indent.strip():
            raise Left("other code is on its line")
        newline = "\r\n" if self.lines[0].endswith("\r\n") else "\n"
        self.replace(a, b, (newline + indent).join(inner.source(n) for n in steps))
        self.uses |= inner.uses

    def _same(self, node, call, made):
        """Edits the function's name and the flags' names in place, so the call keeps its layout and comments."""
        long = {id(k): flag for flag, k in call.flags.items()}
        items = sorted([*node.args, *(k for k in node.keywords)], key=lambda n: (n.lineno, n.col_offset))
        modes = [k for k in node.keywords if made.mode and id(k) not in long]
        long.update({id(k): {"q": "query", "e": "edit"}.get(k.arg, k.arg) for k in modes})
        kept = [n for n in items if not (isinstance(n, ast.keyword) and (long.get(id(n)) in made.drop or id(n) not in long))]
        if len(kept) != len(items):
            first, last = self.span(items[0])[0], self.span(items[-1])[1]
            if any(first <= c < last for c in self.comments):
                raise Left("there is a comment inside the call")
        a, b = self.span(node.func)
        self.edits.append((a, b, made.command + "\0"))
        for n in node.keywords:
            flag = long.get(id(n))
            wanted = made.names.get(flag, flag)
            if n in kept and wanted != n.arg:
                at = self.span(n)[0]
                self.edits.append((at, at + len(n.arg), wanted))
        for i, n in enumerate(items):
            if n in kept:
                continue
            a, b = self.span(n)
            before = [x for x in items[:i] if x in kept]
            if before:
                a = self.span(items[i - 1])[1]
            elif i + 1 < len(items):
                b = self.span(items[i + 1])[0]
            self.replace(a, b, "")

    def _message(self, node, path):
        """MGlobal.displayWarning and the others, which are Lila's own messages."""
        kind = {"displayInfo": "info", "displayWarning": "warning", "displayError": "error"}.get(path[-1])
        if path[:-1] != ["MGlobal"] or not kind or len(node.args) != 1 or node.keywords or not facts.is_text(self.analysis.of(node.args[0])):
            return False
        a, b = self.span(node.func)
        self.edits.append((a, b, lila(kind)))
        self.uses.add(kind)
        self.converted["OpenMaya"] += 1
        return True

    def _is_main_window(self, node):
        hit = self.resolve(node.func) if isinstance(node, ast.Call) else None
        return bool(hit) and hit[1][-2:] == ["MQtUtil", "mainWindow"]

    def _wrapped(self, node):
        """What a call of wrapInstance(int(x), QWidget) wraps, or None."""
        func = node.func if isinstance(node, ast.Call) else None
        name = func.attr if isinstance(func, ast.Attribute) else getattr(func, "id", "")
        if name != "wrapInstance" or len(node.args) != 2 or (self._dotted(node.args[1]) or "").split(".")[-1] not in ("QWidget", "QMainWindow"):
            return None
        inner = node.args[0]
        while isinstance(inner, ast.Call) and isinstance(inner.func, ast.Name) and inner.func.id in ("int", "long") and len(inner.args) == 1:
            inner = inner.args[0]
        return inner

    def _held_window(self, node):
        """ptr = MQtUtil.mainWindow(), then wrapInstance(int(ptr), QWidget): ptr is the window itself when nothing else uses it."""
        up, home = self.parents.get(id(node)), self._function_of(node)
        if home is self.tree or not isinstance(up, ast.Assign) or len(up.targets) != 1 or not isinstance(up.targets[0], ast.Name):
            return
        wraps = []
        for n in ast.walk(home):
            if not isinstance(n, ast.Name) or n.id != up.targets[0].id or n is up.targets[0]:
                continue
            over = [n]
            while len(over) < 4 and isinstance(self.parents.get(id(over[-1])), ast.Call):
                over.append(self.parents[id(over[-1])])
            wrap = next((w for w in over if self._wrapped(w) is n), None)
            test = self.parents.get(id(n))
            asked = isinstance(test, ast.Compare) and isinstance(test.ops[0], (ast.Is, ast.IsNot)) or isinstance(test, (ast.If, ast.IfExp)) and test.test is n \
                or isinstance(test, ast.UnaryOp) and isinstance(test.op, ast.Not)
            again = isinstance(n.ctx, ast.Store) and isinstance(test, ast.Assign) and isinstance(self._wrapped(test.value), ast.Name)
            if wrap:
                wraps.append((wrap, n.id))
            elif not asked and not again:
                return
        if not wraps:
            return
        self.windows.add(id(node))
        self.replace(*self.span(node), "main_window\0()")
        for wrap, name in wraps:
            self.replace(*self.span(wrap), name)
            self.unwrapped.add(id(wrap))
        self.uses.add("main_window")
        self.converted["OpenMaya"] += 1

    def _other(self, node):
        """The main window idiom in one line: wrapInstance(int(MQtUtil.mainWindow()), QWidget)."""
        inner = self._wrapped(node)
        if inner is None or not self._is_main_window(inner):
            return False
        a, b = self.span(node)
        self.replace(a, b, "main_window\0()")
        self.uses.add("main_window")
        self.unwrapped.add(id(node))
        self.left = [x for x in self.left if not (x[0] == inner.lineno and x[2].endswith("MQtUtil.mainWindow"))]
        self.converted["OpenMaya"] += 1
        return True

    # ------------------------------------------------------------------------------------------ Qt

    def _rename_qt(self):
        """PySide2 imports become PySide6 ones when everything the file uses is in PySide6 under the same module."""
        uses = [n for n in ast.walk(self.tree) if isinstance(n, (ast.Import, ast.ImportFrom)) and any(
            (a.name if isinstance(n, ast.Import) else n.module or "").split(".")[0] in QT for a in n.names)]
        if not uses:
            return
        problem = self._qt_problem(uses)
        for n in uses:
            if problem:
                self.left.append((n.lineno, "PySide2", "import", problem))
                continue
            self.converted["PySide2"] += 1
        if not problem:
            for n in ast.walk(self.tree):
                if isinstance(n, (ast.Import, ast.ImportFrom)):
                    a, b = self.span(n)
                    text = self.text[a:b]
                    for old, new in QT.items():
                        at = text.find(old)
                        while n in uses and at >= 0:
                            self.edits.append((a + at, a + at + len(old), new))
                            at = text.find(old, at + 1)
                elif isinstance(n, ast.Name) and n.id in QT and isinstance(n.ctx, ast.Load):
                    a, b = self.span(n)
                    self.edits.append((a, b, QT[n.id]))

    def _qt_problem(self, imports):
        """What keeps the file on the PySide2 name, which Lila serves with PySide6 and Qt 5's moved names patched in."""
        import importlib

        modules, stars = {}, False
        guarded = False
        for n in imports:
            up = self.parents.get(id(n))
            while up is not None:
                guarded = guarded or isinstance(up, ast.Try)
                up = self.parents.get(id(up))
            for a in n.names:
                name = a.name if isinstance(n, ast.Import) else f"{n.module}.{a.name}"
                stars = stars or a.name == "*"
                modules[a.asname or a.name] = name
        if guarded:
            return "it already tries PySide2 and PySide6 in turn"
        if stars:
            return "from PySide2 import *"
        texts = [n.value for n in ast.walk(self.tree) if isinstance(n, ast.Constant) and isinstance(n.value, str) and n.value in QT]
        if texts:
            return "the binding's name is also text"
        used = []
        for n in ast.walk(self.tree):
            path = self._dotted(n) if isinstance(n, ast.Attribute) else None
            if path:
                head = next((m for m in sorted(modules, key=len, reverse=True) if path == m or path.startswith(m + ".")), None)
                if head:
                    used.append(modules[head] + path[len(head):])
        for full in [*modules.values(), *used]:
            parts = full.split(".")
            if len(parts) < 2:
                continue
            parts[0] = QT[parts[0]]
            try:
                found = importlib.import_module(".".join(parts[:2])) if parts[0] == "PySide6" else importlib.import_module(parts[0])
            except ImportError:
                return f"{full} isn't in {parts[0]}"
            for member in parts[2 if parts[0] == "PySide6" else 1 :]:
                if not hasattr(found, member):
                    return f"{full} isn't in {parts[0]}"
                found = getattr(found, member)
        # An attribute by the name of a Qt 5 one, on anything, keeps the file as it is.
        text = self.text
        from maya import _pyside2

        for n in ast.walk(self.tree):
            if isinstance(n, ast.Attribute) and (n.attr in _pyside2.QT5_MEMBERS or n.attr == "width" and "ontMetrics" in text
                                                 or n.attr == "pos" and "wheelEvent" in text):
                return f"it uses .{n.attr}, which Qt 6 changed"
            if isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute) and n.func.attr == "setPixmap" and n.args and not (
                    isinstance(n.args[0], ast.Call) and (self._dotted(n.args[0].func) or "").split(".")[-1] in ("QPixmap", "QImage")):
                return "setPixmap may be given a path, which only Lila's PySide2 takes"
            if isinstance(n, ast.Call) and (self._dotted(n.func) or "").split(".")[-1] == "wrapInstance" and n.args and id(n) not in self.unwrapped:
                if not (isinstance(n.args[0], ast.Call) and isinstance(n.args[0].func, ast.Name) and n.args[0].func.id == "int"):
                    return "wrapInstance isn't given an int"
        return ""

    # ------------------------------------------------------------------------------------------ the file

    def result(self):
        """The whole file translated, with the imports it needs and a mark on each line with something left."""
        names = {}
        star = any(isinstance(n, ast.ImportFrom) and any(a.name == "*" for a in n.names) for n in ast.walk(self.tree))
        for n in sorted(self.uses):
            names[n] = f"lila_{n}" if n in self.taken or star else n
            # A file taking everything from this one would get these too, over names of its own. It doesn't get underscored ones.
            if self.module in self.foreign.stars:
                names[n] = f"_lila_{n}"
        self._mark_left()
        self._drop_imports()
        header = []
        for module, group in (("lila", self.uses & PACKAGE), ("lila.ops", self.uses - PACKAGE - {"main_window"}), ("lila.ui", self.uses & {"main_window"})):
            if group:
                listed = ", ".join(n if names[n] == n else f"{n} as {names[n]}" for n in sorted(group))
                header.append(f"from {module} import {listed}")
        if header:
            line = self._header_line()
            newline = "\r\n" if self.lines and self.lines[0].endswith("\r\n") else "\n"
            self.edits.append((self.starts[line], self.starts[line], "".join(h + newline for h in header)))
        out = self._edited(0, len(self.text))
        for n in sorted(names, key=len, reverse=True):
            out = out.replace(f"{n}\0", names[n])
        return out

    def _header_line(self):
        """The line imports go before: the first statement after the docstring and any __future__ imports."""
        for i, n in enumerate(self.tree.body):
            if i == 0 and isinstance(n, ast.Expr) and isinstance(n.value, ast.Constant) and isinstance(n.value.value, str):
                continue
            if isinstance(n, ast.ImportFrom) and n.module == "__future__":
                continue
            first = min([n.lineno] + [d.lineno for d in getattr(n, "decorator_list", [])])
            return first - 1
        return len(self.lines)

    def _statement_of(self, line):
        """The last line of the innermost statement a line is in."""
        if not hasattr(self, "_ends"):
            self._ends = {}
            for n in ast.walk(self.tree):
                if isinstance(n, ast.stmt):
                    body = getattr(n, "body", None)
                    last = body[0].lineno - 1 if isinstance(body, list) and body and body[0].lineno > n.lineno else n.end_lineno
                    for at in range(n.lineno, last + 1):
                        if at not in self._ends or self._ends[at][1] > last - n.lineno:
                            self._ends[at] = (last, last - n.lineno)
        return self._ends.get(line, (line, 0))[0]

    def _mark_left(self):
        by_line = {}
        for line, api, name, _ in self.left:
            if api in ("cmds", "pymel", "OpenMaya", "mel", "utils"):
                shown = {"cmds": f"maya.cmds.{name}", "pymel": f"pymel.{name}", "OpenMaya": f"OpenMaya.{name}", "utils": f"maya.{name}",
                         "mel": f"maya.{name}"}[api]
                by_line.setdefault(self._marked_line(line), []).append(shown)
        maybe = {}
        for line, text, checks in self.suggested:
            maybe.setdefault(self._marked_line(line), []).append(f"Maybe {text}; check {checks}" if checks.startswith("that ") else f"Maybe {text}; check: {checks}")
        for line, names in by_line.items():
            body = self.lines[line - 1].rstrip("\r\n")
            at = self.starts[line - 1] + len(body)
            if not any(self.starts[line - 1] <= c <= at for c in self.comments) and not body.endswith("\\"):
                hint = f". {'. '.join(maybe[line])}" if len(maybe.get(line, [])) == 1 else ""
                self.edits.append((at, at, f"  # TODO(lila): {', '.join(dict.fromkeys(names))}{hint}"))

    def _marked_line(self, line):
        """Where the mark for something on a line can go: that line, or its statement's last when a string or a replaced call
        runs over the line's end."""
        at = self.starts[line - 1] + len(self.lines[line - 1].rstrip("\r\n"))
        if not hasattr(self, "_long_strings"):
            self._long_strings = [self.span(n) for n in ast.walk(self.tree) if isinstance(n, (ast.Constant, ast.JoinedStr)) and n.lineno < n.end_lineno]
        blocked = any(a < at < b for a, b in self._long_strings) or any(a <= at < b for a, b, _ in self.edits if a < b)
        return self._statement_of(line) if blocked or self.lines[line - 1].rstrip("\r\n").endswith("\\") else line

    def _drop_imports(self):
        """Takes out the maya.cmds imports nothing uses any more."""
        if any(isinstance(n, ast.Constant) and isinstance(n.value, str) and ("cmds" in n.value or "mc." in n.value) for n in ast.walk(self.tree)):
            return  # code in a string may use it
        replaced = [(a, b) for a, b, _ in self.edits if a < b]
        live = set()
        for n in ast.walk(self.tree):
            if isinstance(n, ast.Name) and isinstance(n.ctx, ast.Load):
                a, b = self.span(n)
                if not any(s <= a and b <= e for s, e in replaced):
                    live.add(n.id)
        for n in self.tree.body:
            if not isinstance(n, (ast.Import, ast.ImportFrom)) or len(n.names) != 1 or n.lineno != n.end_lineno:
                continue
            a = n.names[0]
            full = a.name if isinstance(n, ast.Import) else f"{n.module}.{a.name}"
            bound = a.asname or a.name.split(".")[0]
            line = self.lines[n.lineno - 1]
            if bound in self.foreign.names or self.module in self.foreign.stars:
                continue
            if full not in (CMDS, "maya.mel", *OPENMAYA, *PYMEL) or bound in live or line.strip() != self.text[slice(*self.span(n))]:
                continue
            if not any(self.converted[api] for api in ("cmds", "pymel", "OpenMaya")):
                continue
            self.dropped.append(bound)
            self.edits.append((self.starts[n.lineno - 1], self.starts[n.lineno], ""))

    @property
    def dropped(self):
        if not hasattr(self, "_dropped"):
            self._dropped = []
        return self._dropped
