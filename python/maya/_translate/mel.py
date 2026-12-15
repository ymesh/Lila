"""MEL scripts as Python that calls maya.cmds. Each proc becomes a function of the same name.

    text, report = python_of(open("tool.mel").read(), "tool.mel")

A proc is translated only when its Python gives what Lila's MEL interpreter gives. Any other proc stays in the .mel, and so does
what calls it. MEL is statically typed, so every expression here has a known type, and what the source doesn't settle (a type,
an index, a divisor that may be zero) leaves the proc, with a reason. The statements outside procs stay or go together.

A source can't show everything, so this much is assumed.

  - Whole numbers a proc is given, reads or counts to are under a million, so adding to them can't wrap. Floats stay in the range
    a float holds.
  - Text whose characters are counted or cased is ASCII, as node names are.
  - A name held in a variable doesn't spell a flag of the command it is given to.
  - Variables at the top of a script are its own and new, unless a "global" in the file names them.
  - No other script defines a proc by the name of one in the file.
"""

import functools
import itertools
import json
import keyword
import os
import re

import _lila

ORDINARY = 1 << 20
LARGEST = 1 << 31
WIDTH = 140
EMPTY = {"int": "0", "float": "0.0", "string": '""'}
# Names the translated code uses, which a variable can't take over.
USED = set("abs bool cmds dict Exception float int json len list math max mel min OpenMaya print range re sorted str utils".split())
TERNARY, OR, AND, NOT, COMPARE, SUM, PRODUCT, UNARY, POWER, ATOM = range(1, 11)
OPPOSITE = {"==": "!=", "!=": "==", "<": ">=", ">": "<=", "<=": ">", ">=": "<"}
MIRRORED = {"<": ">", ">": "<", "<=": ">=", ">=": "<=", "==": "==", "!=": "!="}


class Left(Exception):
    """Why a proc stays in MEL."""

    def __init__(self, reason, line=0):
        super().__init__(reason)
        self.reason, self.line = reason, line


class Var:
    """A variable and its MEL type. A shared one is a global of the interpreter."""

    def __init__(self, name, py, kind, param=False, shared=False):
        self.name, self.py, self.kind, self.param, self.shared = name, py, kind, param, shared


class Code:
    """A Python expression and what is known of its value.

    kind    its MEL type, "number" for an int or a float the source can't tell apart, "none", or "any"
    py      how Python holds it when that isn't the type's own way: "bool", "truthy" (right only as a condition),
            "maybe" (or None), "triple" ([(x, y, z)]), "three" (a list of three floats)
    const   its value when it is a constant
    size    an int's largest magnitude
    low     an int's least value, when known
    base    (int variable, n): the variable plus n
    length  (array variable, n): the array's length plus n
    least   an array's least length
    fresh   an array made here, so it needs no copy
    plain   text with no quote, backslash or line break
    pieces  the parts of text put together: strings, and Codes of ints, floats and strings
    parts   (before, items, after) of a call or a list, for breaking a long line
    whole   the same number as an int, when that is written shorter
    mel     the pieces of the MEL call it is the value of
    """

    def __init__(self, text, kind, prec=ATOM, **known):
        self.text, self.kind, self.prec = text, kind, prec
        self.py = self.const = self.low = self.base = self.length = self.pieces = self.parts = self.var = self.whole = self.mel = None
        self.size, self.least, self.fresh, self.plain = ORDINARY, 0, False, False
        self.__dict__.update(known)

    def at(self, prec):
        """The text, in parentheses when it binds looser than prec."""
        return self.text if self.prec >= prec else f"({self.text})"


class State:
    """What holds at one point of a proc."""

    def __init__(self):
        self.assigned = set()
        self.least = {}  # array: its least length
        self.exact = {}  # array: its length, as a number or (int variable, n)
        self.inside = set()  # (int variable, array): a valid index of it
        self.low = {}  # int variable: its least value
        self.size = {}  # int variable: its largest magnitude, when that is more than ordinary
        self.value = {}  # int variable: its value
        self.length = {}  # int variable: (array, n), that array's length plus n
        self.plain = set()
        self.nonzero = set()
        self.dead = False

    def copy(self):
        s = State()
        for k, v in self.__dict__.items():
            setattr(s, k, v if isinstance(v, bool) else v.copy())
        return s

    def forget(self, var):
        """After var changes."""
        for d in (self.least, self.exact, self.low, self.size, self.value, self.length):
            d.pop(var, None)
        for d in (self.exact, self.length):
            for k in [k for k, v in d.items() if isinstance(v, tuple) and v[0] is var]:
                del d[k]
        self.inside = {p for p in self.inside if var not in p}
        self.plain.discard(var)
        self.nonzero.discard(var)

    def join(self, other):
        """What holds whichever of the two happened."""
        if self.dead or other.dead:
            return (self if other.dead else other).copy()
        s = State()
        for k in ("assigned", "plain", "inside", "nonzero"):
            setattr(s, k, getattr(self, k) & getattr(other, k))
        for k in ("exact", "value", "length"):
            theirs = getattr(other, k)
            setattr(s, k, {a: v for a, v in getattr(self, k).items() if theirs.get(a) == v})
        s.size = {a: max(self.size.get(a, ORDINARY), other.size.get(a, ORDINARY)) for a in {*self.size, *other.size}}
        for k in ("least", "low"):
            theirs = getattr(other, k)
            setattr(s, k, {a: min(v, theirs[a]) for a, v in getattr(self, k).items() if a in theirs})
        return s


# ---------------------------------------------------------------------------------------------- text


def quote(s):
    """A Python string literal."""
    text = repr(s)
    if text[0] == "'" and '"' not in s:
        return '"' + text[1:-1].replace("\\'", "'") + '"'
    return text


def mel_text(s):
    """A MEL string literal."""
    for a, b in (("\\", "\\\\"), ('"', '\\"'), ("\n", "\\n"), ("\t", "\\t"), ("\r", "\\r")):
        s = s.replace(a, b)
    return f'"{s}"'


def formatted(pieces):
    """An f-string of text and expressions (already with their braces' contents), or None when an expression can't go in one."""
    words = [x for x in pieces if isinstance(x, str)]
    mark = "'" if any('"' in x for x in words) else '"'
    if any(mark in x.text or "\\" in x.text or re.search(r"[{}!]|lambda", x.text.removesuffix("!r")) for x in pieces if not isinstance(x, str)):
        return None
    out = ""
    for x in pieces:
        if not isinstance(x, str):
            out += f"{{{x.text}}}"
            continue
        for a, b in (("\\", "\\\\"), (mark, "\\" + mark), ("\n", "\\n"), ("\t", "\\t"), ("\r", "\\r"), ("{", "{{"), ("}", "}}")):
            x = x.replace(a, b)
        out += x
    return f"f{mark}{out}{mark}"


def raw(pattern):
    return f'r"{pattern}"' if '"' not in pattern and not pattern.endswith("\\") else quote(pattern)


def literal(value):
    if isinstance(value, str):
        return Code(quote(value), "string", const=value, plain=not re.search(r'["\\\n\r]', value), pieces=[value])
    prec = UNARY if value < 0 else ATOM
    if isinstance(value, float):
        return Code(repr(value), "float", prec, const=value)
    return Code(str(value), "int", prec, const=value, size=abs(value), low=value)


def shown(x):
    """A float as MEL prints it."""
    return "%.10g" % x


def is_array(kind):
    return kind.endswith("[]")


def element(kind):
    return kind[:-2]


def default(kind):
    return "[]" if is_array(kind) else "(0.0, 0.0, 0.0)" if kind == "vector" else EMPTY[kind]


def indented(lines):
    return ["    " + x if x else x for x in lines]


# ---------------------------------------------------------------------------------------------- the tree


def walk(node):
    """Every node in a piece of the tree, itself first."""
    if isinstance(node, list):
        for x in node:
            yield from walk(x)
    elif isinstance(node, dict):
        if "kind" in node:
            yield node
        for v in node.values():
            if isinstance(v, (list, dict)):
                yield from walk(v)


def root(node):
    """The variable an assignment changes."""
    while node["kind"] in ("index", "axis"):
        node = node["of"]
    return node["name"] if node["kind"] == "var" else None


def names_in(node):
    return {n["name"] for n in walk(node) if n["kind"] == "var"}


def reads_whole(node, name):
    """Whether code uses an array other than by element, so that it shows the array's length."""
    if isinstance(node, list):
        return any(reads_whole(x, name) for x in node)
    if not isinstance(node, dict):
        return False
    if node.get("kind") == "index" and node["of"].get("name") == name:
        return reads_whole(node["at"], name)
    return node.get("kind") == "var" and node["name"] == name or any(reads_whole(v, name) for v in node.values())


def int_node(n):
    return {"kind": "literal", "type": "int", "value": n, "line": 0}


def leaves(nodes):
    """Whether the last statement always goes elsewhere."""
    return bool(nodes) and (nodes[-1]["kind"] in ("return", "continue") or nodes[-1]["kind"] == "expr" and nodes[-1]["value"].get("name") == "error")


def jumps(nodes, kinds):
    """The break and continue statements that belong to the loop or switch these statements are the body of."""
    for n in nodes or ():
        kind = n["kind"]
        if kind in kinds:
            yield n
        elif kind == "switch":
            yield from jumps(n["body"], [k for k in kinds if k == "continue"])
        elif kind == "if":
            yield from jumps(n["yes"], kinds)
            yield from jumps(n["no"], kinds)
        elif kind == "block":
            yield from jumps(n["body"], kinds)


# Built-ins that change an array they are given, by the argument's place.
CHANGES = {"tokenize": -1, "tokenizeList": 1, "appendStringArray": 0, "AppendStringArray": 0, "clear": 0}
CHANGES.update({f"{kind}Array{what}AtIndex": 1 for kind in ("string", "int", "float") for what in ("Remove", "Insert")})


def changes(nodes, changed):
    """The names of the variables some code may change. changed: {proc: places of the parameters it changes}."""
    out = set()
    for n in walk(nodes):
        kind = n["kind"]
        if kind == "assign":
            out.add(root(n["to"]))
        elif kind == "step":
            out.add(root(n["of"]))
        elif kind == "declare":
            out |= {i["name"] for i in n["items"]}
        elif kind == "forIn":
            out.add(n["var"]["name"])
        elif kind == "call" and n["args"]:
            places = changed.get(n["name"], [CHANGES[n["name"]]] if n["name"] in CHANGES else [])
            out |= {root(n["args"][i]["value"]) for i in places if i < len(n["args"])}
    return out - {None}


def doubles(nodes, names):
    """One of these variables that some code, run again and again, adds to a value made from itself, or None."""
    made = {}  # {variable: the names its values are made from}
    for n in walk(nodes):
        if n["kind"] == "assign" and root(n["to"]):
            made.setdefault(root(n["to"]), set()).update(names_in(n["value"]))

    def comes_from(node, name):
        seen, new = set(), names_in(node)
        while new:
            seen |= new
            new = {x for n in new for x in made.get(n, ())} - seen
        return name in seen

    for n in walk(nodes):
        if n["kind"] != "assign" or root(n["to"]) not in names:
            continue
        name = root(n["to"])
        sums = [(x["a"], x["b"]) for x in walk(n["value"]) if x["kind"] == "binary" and x["op"] in "+-"]
        if n["op"] in ("+", "-") and comes_from(n["value"], name) or any(comes_from(a, name) and comes_from(b, name) for a, b in sums):
            return name
    return None


def grows(nodes, name):
    """Whether code only adds to an int variable, or sets it to a constant that isn't negative."""

    def fine(x):
        return x["kind"] == "literal" and isinstance(x["value"], int) and x["value"] >= 0

    for n in walk(nodes):
        if n["kind"] == "step" and root(n["of"]) == name and n["by"] < 0:
            return False
        if n["kind"] == "assign" and root(n["to"]) == name:
            x = n["value"]
            if n["op"] not in ("", "+") or not fine(x["b"] if x["kind"] == "binary" and x["op"] == "+" and x["a"].get("name") == name else x):
                return False
        if n["kind"] == "declare" and any(i["name"] == name for i in n["items"]):
            return False
    return True


# ---------------------------------------------------------------------------------------------- what commands return

NAME, TEXT, TEXT_OR_NONE = ("string", None, True), ("string", None, False), ("string", "maybe", False)
NAMES, NAMES_OR_NONE = ("string[]", None, True), ("string[]", "maybe", True)
BOOL, INT, FLOAT, NUMBER, FLOATS = ("int", "bool", False), ("int", None, False), ("float", None, False), ("number", None, False), ("float[]", None, False)
TRIPLE, THREE, VECTOR = ("float[]", "triple", False), ("float[]", "three", False), ("vector", None, False)
NOTHING, ANY = ("none", None, False), ("any", None, False)


def each(names, given):
    return dict.fromkeys(names.split(), given)


CREATES = {
    **each("createNode shadingNode rename group joint curve nodeType", NAME),
    **each("spaceLocator circle polyCube polySphere polyCylinder polyPlane polyCone polyTorus duplicate parentConstraint pointConstraint orientConstraint "
           "aimConstraint scaleConstraint cluster skinCluster ikHandle ls", NAMES),
    **each("listRelatives listConnections listHistory listAttr", NAMES_OR_NONE),
    **each("objExists isConnected", BOOL),
    **each("confirmDialog promptDialog", TEXT),
    **each("exactWorldBoundingBox pointPosition", FLOATS),
    **each("select delete setAttr addAttr deleteAttr warning", NOTHING),
    "arclen": FLOAT,
    **each("connectAttr disconnectAttr", TEXT),
}
QUERIES = {
    "currentTime": {"": FLOAT},
    "playbackOptions": each("minTime maxTime animationStartTime animationEndTime", FLOAT),
    "promptDialog": {"text": TEXT},
    "upAxis": {"axis": NAME},
    "undoInfo": {"state": BOOL},
    "pluginInfo": {"loaded": BOOL},
    "file": {"sceneName": TEXT, "modified": BOOL},
    "currentUnit": each("linear angle time", NAME),
    "xform": {**each("translation rotation scale rotatePivot scalePivot rotateTranslation scaleTranslation rotateAxis", THREE),
              **each("pivots matrix boundingBox", FLOATS), "rotateOrder": NAME},
}
XFORM_HOW = {"worldSpace", "objectSpace", "absolute", "relative", "euler"}
# Commands that answer a question by the flag they are given, without query mode.
ASKED = {
    "getAttr": {**each("lock keyable channelBox settable", BOOL), "type": NAME, "size": INT},
    "attributeQuery": {**each("exists keyable channelBox hidden multi message enum readable writable storable connectable minExists maxExists", BOOL),
                       **each("longName shortName niceName attributeType", NAME)},
    "objectType": {"": NAME, "isType": BOOL, "isAType": BOOL},
    "about": {**each("windows macOS linux ntOS win64 batch", BOOL), **each("version uiLanguage operatingSystem", TEXT)},
    "optionVar": {"exists": BOOL},
    "connectionInfo": {**each("isSource isDestination isLocked", BOOL), "sourceFromDestination": NAME},
    "namespace": {"exists": BOOL},
    "polyEvaluate": each("vertex edge face uvcoord triangle shell", INT),
    "internalVar": each("userPrefDir userScriptDir userAppDir userTmpDir userWorkspaceDir userBitmapsDir userShelfDir userMarkingMenuDir userPresetsDir", TEXT),
    "getPanel": {**each("withFocus underPointer", TEXT), "visiblePanels": NAMES_OR_NONE},
}
CONSTRAINTS = {"parentConstraint", "pointConstraint", "orientConstraint", "aimConstraint", "scaleConstraint"}
# What UI controls answer, where it isn't the type of the flag asked for.
UI_LISTS = set("childArray popupMenuArray collectionItemArray allItems itemArray menuArray itemListLong itemListShort".split())
UI_TEXT = set("fullPathName selection selectedText pane1 pane2 pane3 pane4 frontWindow".split())
UI_COUNTS = re.compile(r"numberOf(?!Buttons)\w+|scrollArea(Width|Height)")
UI_UNSURE = set("useTemplate selectionImage highlightImage disabledImage ltVersion mnemonic keyEquivalent status selectTab widthProperty "
                "heightProperty marginWidth "
                "marginHeight separatorThickness innerMarginWidth innerMarginHeight numberOfButtons initialWidth initialHeight minimumWidth "
                "minimumHeight itemExists "
                "step highlightColor overlayLabelColor scrollAreaValue children isItemExpanded itemSelected itemParent".split())
# Commands that read a list of names as they read the names one by one.
TAKES_LISTS = {"select", "delete", "parent", "group", "hide", "showHidden"}
# Commands whose objects are numbers, so a number after a bare flag is theirs.
TAKES_NUMBERS = {"move", "rotate", "scale", "undo", "redo", "polySplit", "softSelect"}
# Flags whose values the interpreter doesn't gather: it reads one, and takes the rest for objects.
UNREAD = {("xform", "matrix"), *(("scriptJob", f) for f in "event conditionTrue conditionFalse conditionChange attributeChange attributeAdded "
                                                            "attributeDeleted "
                                  "connectionChange nodeDeleted nodeNameChanged uiDeleted".split())}
MODES = {"q": "query", "query": "query", "e": "edit", "edit": "edit"}


@functools.cache
def _attribute_kinds():
    path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "_equivalents", "attributes.json")
    with open(path, encoding="utf-8") as f:
        table = json.load(f)
    seen = {}
    for of_type in table.values():
        if isinstance(of_type, dict):
            for attr, value in of_type.get("get", {}).items():
                seen.setdefault(attr, set()).add(value)
    return {attr: values.pop() for attr, values in seen.items() if len(values) == 1}


def is_ui(name):
    """Whether a command makes controls, whose callbacks may be callables."""
    try:
        from maya._ui import core
    except ImportError:
        return False
    return name in core.classes


class Flag:
    """A flag, as the command table has it."""

    def __init__(self, row):
        self.name, _, _, self.multi, self.type, self.count, self.query_value = row


@functools.cache
def flags_of(name):
    """{long or short name: Flag} of a command, or None when Lila has no such command."""
    table = _lila.maya.commands().get(name)
    return None if table is None else {key: Flag(r) for r in table for key in (r[1], r[0]) if key}


def in_python(name):
    """Whether a command is written in Python, which takes a flag's value as it is given."""
    from maya import cmds

    return name in cmds._python


# ---------------------------------------------------------------------------------------------- built-ins

CALLS = {}


def call(names, least, most=None):
    """A built-in as an expression: fn(body, name, *argument nodes)."""

    def decorate(fn):
        for n in names.split():
            CALLS[n] = fn, least, most or least
        return fn

    return decorate


@call("size", 1)
def _size(p, name, x):
    a = p.value(x)
    if a.kind == "string":
        p.ascii(name)
        return Code(f"len({p.to(a, 'string').text})", "int", low=0)
    if is_array(a.kind):
        if a.py == "triple":
            return literal(3)
        a = p.listed(a)
        return Code(f"len({a.text})", "int", low=a.least, length=(a.var, 0) if a.var else None)
    if a.kind in ("int", "float", "number"):
        return literal(1)
    if a.kind == "vector":
        return literal(3)
    raise Left(f"size of a value of type {a.kind}{p.source(a)}")


@call("substring", 3)
def _substring(p, name, s, first, last):
    p.ascii(name)
    s, a, b = p.text(s), p.int(first), p.int(last)
    if a.low is None or a.low < 1:
        raise Left("substring from a place that may be before the first character")
    begin = p.arithmetic("-", a, literal(1)) if a.const is None else literal(a.const - 1)
    end = re.fullmatch(r"len\((.*)\)(?: - (\d+))?", b.text)
    if end and end[1] == s.text:
        end = f"-{end[2]}" if end[2] else ""
    elif b.low is not None and b.low >= 0:
        end = b.text
    else:
        raise Left("substring to a place that may be before the first character")
    return Code(f"{s.at(ATOM)}[{'' if begin.const == 0 else begin.text}:{end}]", "string", plain=s.plain)


@call("startString endString", 2)
def _end(p, name, s, n):
    p.ascii(name)
    s, n = p.text(s), p.int(n)
    if n.low is None or n.low < (name == "endString"):
        raise Left(f"{name} with a length that may be too small")
    return Code(f"{s.at(ATOM)}[{'-' + n.at(ATOM) + ':' if name == 'endString' else ':' + n.text}]", "string", plain=s.plain)


@call("startsWith endsWith", 2)
def _starts(p, name, s, part):
    return Code(f"{p.text(s).at(ATOM)}.{name.lower()}({p.text(part).text})", "int", py="bool", low=0, size=1)


@call("substituteAllString", 3)
def _substitute_all(p, name, s, a, b):
    s, a, b = p.text(s), p.text(a), p.text(b)
    if not a.const:
        raise Left("substituteAllString of text that may be empty")
    return Code(f"{s.at(ATOM)}.replace({a.text}, {b.text})", "string", plain=s.plain and b.plain)


@call("strip toupper tolower", 1)
def _cased(p, name, s):
    p.ascii(name)
    s = p.text(s)
    return Code(f"{s.at(ATOM)}.{ {'toupper': 'upper', 'tolower': 'lower'}.get(name, name) }()", "string", plain=s.plain)


@call("capitalizeString", 1)
def _capitalize(p, name, s):
    p.ascii(name)
    s = p.text(s)
    if not s.var:
        raise Left("capitalizeString of more than a variable")
    return Code(f"{s.text}[:1].upper() + {s.text}[1:]", "string", SUM, plain=s.plain)


def words(p, s, separators):
    """The non-empty pieces of text."""
    if separators is None:
        p.ascii("tokenize")
        return Code(f"{s.at(ATOM)}.split()", "string[]", fresh=True, plain=s.plain)
    if not separators.const:
        raise Left("text is split at characters that aren't written out")
    marks = "".join(dict.fromkeys(separators.const))
    if len(marks) == 1:
        split = f"{s.at(ATOM)}.split({quote(marks)})"
    else:
        inner = "".join("\\" + c if c in r"\]^-[" else {"\n": "\\n", "\t": "\\t", "\r": "\\r"}.get(c, c) for c in marks)
        split = f're.split({raw("[" + inner + "]")}, {s.text})'
    word = p.spare("word")
    return Code(f"[{word} for {word} in {split} if {word}]", "string[]", fresh=True, plain=s.plain)


@call("stringToStringArray", 2)
def _string_to_array(p, name, s, separators):
    return words(p, p.text(s), p.text(separators))


@call("stringArrayToString", 2)
def _join(p, name, a, s):
    a, s = p.strings(a), p.text(s)
    return Code(f"{s.at(ATOM)}.join({a.text})", "string", plain=a.plain and s.plain)


@call("stringArrayContains intArrayContains", 2)
def _contains(p, name, x, a):
    kind = name.split("Array")[0]
    return Code(f"{p.to(p.value(x), kind).at(SUM)} in {p.to(p.value(a), kind + '[]').at(SUM)}", "int", COMPARE, py="bool", low=0, size=1)


@call("stringArrayCount", 2)
def _count(p, name, x, a):
    x = p.text(x)
    return Code(f"{p.strings(a).at(ATOM)}.count({x.text})", "int", low=0)


@call("stringArrayFind", 3)
def _find(p, name, x, start, a):
    x, start, a = p.text(x), p.int(start), p.strings(a)
    if start.const != 0 or not a.var or not (x.var or x.const is not None):
        raise Left("stringArrayFind of more than a variable from the first item")
    return Code(f"{a.text}.index({x.text}) if {x.text} in {a.text} else -1", "int", TERNARY, low=-1)


@call("stringArrayRemove", 2)
def _remove(p, name, gone, a):
    gone, a = p.strings(gone), p.strings(a)
    if not gone.var:
        raise Left("stringArrayRemove with more than a variable")
    item = p.spare("item")
    return Code(f"[{item} for {item} in {a.at(OR)} if {item} not in {gone.text}]", "string[]", fresh=True, plain=a.plain)


@call("stringArrayRemoveDuplicates", 1)
def _unique(p, name, a):
    a = p.strings(a)
    return Code(f"list(dict.fromkeys({a.text}))", "string[]", fresh=True, plain=a.plain)


@call("stringArrayCatenate", 2)
def _catenate(p, name, a, b):
    a, b = p.strings(a), p.strings(b)
    return Code(f"{a.at(SUM)} + {b.at(PRODUCT)}", "string[]", SUM, fresh=True, plain=a.plain and b.plain, least=a.least + b.least)


@call("stringArrayAddPrefix stringAddPrefix stringArrayRemovePrefix", 2)
def _prefixed(p, name, a, b):
    if name == "stringAddPrefix":
        x, a = p.text(a), p.strings(b)
    else:
        a, x = p.strings(a), p.text(b)
    if not x.var and x.const is None:
        raise Left(f"{name} with more than a variable")
    item = p.spare("item")
    made = f"{item}.removeprefix({x.text})" if name == "stringArrayRemovePrefix" else f"{x.at(SUM)} + {item}"
    return Code(f"[{made} for {item} in {a.at(OR)}]", "string[]", fresh=True, plain=a.plain and x.plain)


@call("sort", 1)
def _sort(p, name, a):
    a = p.listed(p.value(a))
    if a.kind not in ("string[]", "int[]", "float[]"):
        raise Left(f"sort of a value of type {a.kind}")
    return Code(f"sorted({a.text})", a.kind, fresh=True, plain=a.plain, least=a.least)


def python_pattern(pattern):
    """A MEL regular expression written for Python's re, or Left when the two may read it differently."""
    body = pattern.removeprefix("^").removesuffix("$")
    out = "^" if pattern.startswith("^") else ""
    for m in re.finditer(r"\[(\^?)([^\]\[\\^]+)\]|([\w ,;:#@%&=<>~/|'\"!-])|(\.)|([*+?])|(.)", body, re.S | re.A):
        negated, inside, char, dot, repeat, other = m.groups()
        doubled = repeat and (m.start() == 0 or body[m.start() - 1] in "*+?")
        if other or doubled or inside and re.search(r"\W-.|\w-\W|\w-\w-|&&|~~|\|\||--", inside, re.A):
            raise Left(f"the pattern {quote(pattern)} may match differently in Python")
        # MEL's "." matches a line break too.
        out += f"[{negated}{inside}]" if inside else r"[\s\S]" if dot else "\\|" if char == "|" else char or repeat
    return out + (r"\Z" if pattern.endswith("$") else "")


@call("match", 2)
def _match(p, name, pattern, s):
    pattern, s = p.text(pattern), p.text(s)
    if pattern.const is None:
        raise Left("match with a pattern that isn't written out")
    return Code(f'(re.search({raw(python_pattern(pattern.const))}, {s.text}) or [""])[0]', "string", plain=s.plain)


@call("substitute", 3)
def _substitute(p, name, pattern, s, by):
    pattern, s, by = p.text(pattern), p.text(s), p.text(by)
    if pattern.const is None or by.const is None or "\\" in by.const:
        raise Left("substitute with a pattern or replacement that isn't written out")
    return Code(f"re.sub({raw(python_pattern(pattern.const))}, {by.text}, {s.text}, count=1)", "string", plain=s.plain and by.plain)


def numbers(p, name, nodes):
    """The arguments of min, max and the like, as the type they share."""
    given = [p.value(x) for x in nodes]
    if any(v.kind not in ("int", "float") for v in given):
        raise Left(f"{name} of a value that isn't known to be a whole number or a float")
    kind = "int" if all(v.kind == "int" for v in given) else "float"
    return kind, [p.to(v, kind) for v in given]


@call("abs", 1)
def _abs(p, name, x):
    kind, (a,) = numbers(p, name, [x])
    return Code(f"abs({a.text})", kind, low=0 if kind == "int" else None, size=a.size)


@call("min max", 2)
def _extreme(p, name, a, b):
    kind, (a, b) = numbers(p, name, [a, b])
    lows = [x.low for x in (a, b) if x.low is not None]
    low = None if kind == "float" else max(lows, default=None) if name == "max" else min(lows) if len(lows) == 2 else None
    return Code(f"{name}({a.text}, {b.text})", kind, size=max(a.size, b.size), low=low)


@call("clamp", 3)
def _clamp(p, name, lo, hi, x):
    kind, (lo, hi, x) = numbers(p, name, [lo, hi, x])
    if lo.const is None or hi.const is None or lo.const > hi.const:
        raise Left("clamp between limits that may be the wrong way round")
    return Code(f"max({lo.text}, min({hi.text}, {x.text}))", kind, low=lo.const if kind == "int" else None, size=max(lo.size, hi.size))


@call("floor ceil trunc", 1)
def _rounded(p, name, x):
    a = p.float(x)
    if name == "trunc":
        return Code(f"math.modf({a.text})[1]", "float", whole=f"int({a.text})")
    # math.floor gives an int, which loses the sign of -0.0 that a float shows.
    text, prec = (f"{a.at(PRODUCT)} // 1", PRODUCT) if name == "floor" else (f"-(-{a.at(POWER)} // 1)", UNARY)
    return Code(text, "float", prec, whole=f"math.{name}({a.text})")


@call("sin cos tan atan rad_to_deg", 1)
def _math(p, name, x):
    return Code(f"math.{'degrees' if name == 'rad_to_deg' else name}({p.float(x).text})", "float")


@call("hypot atan2", 2)
def _math_of_two(p, name, a, b):
    return Code(f"math.{name}({p.float(a).text}, {p.float(b).text})", "float")


@call("sind cosd tand deg_to_rad", 1)
def _degrees(p, name, x):
    radians = f"{p.float(x).at(PRODUCT)} / (180.0 / math.pi)"
    return Code(radians, "float", PRODUCT) if name == "deg_to_rad" else Code(f"math.{name[:-1]}({radians})", "float")


@call("pow", 2)
def _pow(p, name, a, b):
    return p.power(p.value(a), p.value(b))


@call("fmod", 2)
def _fmod(p, name, a, b):
    a, b = p.float(a), p.float(b)
    if not b.const:
        raise Left("a divisor that may be zero")
    return Code(f"math.fmod({a.text}, {b.text})", "float")


@call("selectedNodes", 0)
def _selected(p, name):
    return Code("cmds.ls(selection=True, objectsOnly=True)", "string[]", fresh=True, plain=True)


@call("doDelete", 0)
def _do_delete(p, name):
    return Code("cmds.delete()", "none")


# Built-ins only the interpreter has, called through it, and what they return.
IN_MEL = {
    **each("dirname basename basenameEx fileBaseName fileExtension pwd toNativePath fromNativePath getenv interToUI encodeString formValidObjectName "
           "shortNameOf rootOf plugNode "
           "plugAttr fgetline fgetword whatIs date firstParentOf", TEXT),
    **each("exists fopen feof filetest sysFile gmatch isValidObjectName strcmp seed chdir putenv sign equivalent equivalentTol", INT),
    **each("fclose frewind fflush fprint trace python source", ANY),
    **each("rand gauss exp log log10 sqrt timerX getApplicationVersionAsFloat linstep smoothstep asind acosd atand asin acos atan2d mag dot angle", FLOAT),
    **each("unit cross rot sphrand", VECTOR),
    "getFileList": ("string[]", None, False),
}


def in_mel(p, name, args):
    """A call of a built-in as the MEL that makes it, with the values it is given written into the text."""
    function = all(a["as"] == "value" for a in args)
    pieces = [name + ("(" if function else " ")]
    for i, a in enumerate(args):
        pieces.append(", " if function and i else " " if i else "")
        if a["as"] != "value":
            pieces.append(a["text"])
            continue
        v = p.value(a["value"])
        if v.const is not None and v.kind in EMPTY:
            pieces.append(mel_text(v.const) if v.kind == "string" else v.text)
            continue
        if v.mel and function:
            pieces += v.mel
            continue
        if v.kind == "vector" and v.var:
            for part, axis in (("<<", 0), (", ", 1), (", ", 2)):
                pieces += [part, Code(f"{v.text}[{axis}]!r", "float")]
            pieces.append(">>")
            continue
        if v.kind not in EMPTY:
            raise Left(f"{name} is given a value of type {v.kind}, which can't be written into MEL{p.source(v)}")
        v = p.to(v, v.kind)
        if v.kind == "string":
            pieces.append(Code(f"json.dumps({v.text}, ensure_ascii=False)", "string"))
        else:
            made = Code(v.text + "!r" * (v.kind == "float"), v.kind)
            pieces += [made] if function else ["(", made, ")"]
    pieces.append(")" if function else "")
    text = quote("".join(pieces)) if all(isinstance(x, str) for x in pieces) else formatted(pieces)
    if text is None:
        raise Left(f"{name} is given a value that can't be written into MEL plainly")
    return Code(f"mel.eval({text})", *IN_MEL[name][:1], fresh=True, mel=pieces if function else None)


# ---------------------------------------------------------------------------------------------- a proc


class Loop:
    """A loop being written: the lines "continue" needs first, and the states it is reached in."""

    def __init__(self):
        self.before, self.continues = [], []


class Body:
    """Translates one proc."""

    def __init__(self, file, node=None):
        self.file, self.node = file, node
        self.scopes = [{}]
        self.state = State()
        self.loops = []
        self.ahead = []  # lines that go before the statement being written
        self.closed = {}  # variables of blocks already closed, by name
        self.walrus = False  # an assignment may be an expression here
        self.sure = None  # the expression being written, when the statement is sure to reach it once
        self.failing = None  # the part of it that may raise
        self.names = set()  # Python names taken
        self.comment = 0
        self.line = node["line"] if node else 0

    # -- names

    def spare(self, name):
        """A Python name nothing here uses."""
        while name in self.names or name in self.file.procs or name in self.file.others or name in USED or keyword.iskeyword(name):
            name += "_"
        return name

    def declare(self, name, kind, param=False, shared=False):
        """A variable in the innermost scope."""
        scope = self.scopes[-1]
        if name in scope:
            if scope[name].kind != kind:
                raise Left(f"${name} has two types")
            return scope[name]
        py = name
        if any(name in s for s in self.scopes[:-1]):
            n = 2
            while f"{name}_{n}" in self.names:
                n += 1
            py = f"{name}_{n}"
        while keyword.iskeyword(py) or py in USED or py in self.file.procs or py in self.file.others:
            py += "_"
        self.names.add(py)
        scope[name] = Var(name, py, kind, param, shared)
        return scope[name]

    def find(self, name):
        return next((s[name] for s in reversed(self.scopes) if name in s), None)

    def ascii(self, what):
        if not self.file.ascii:
            raise Left(f"{what} counts characters, and the file has text that isn't ASCII")

    # -- converting

    def listed(self, v):
        """An array as a Python list."""
        if v.py == "maybe":
            return Code(f"{v.at(OR)} or []", v.kind, OR, fresh=True, plain=v.plain)
        if v.py == "triple":
            return Code(f"list({v.at(ATOM)}[0])", "float[]", fresh=True, least=3)
        if v.py == "three":
            return Code(v.text, "float[]", fresh=True, least=3)
        return v

    def to(self, v, kind):
        """The value as MEL converts it to a type, in Python's own type for it."""
        if kind == "vector" and v.kind != kind:
            return self.vector(v)
        if v.kind == "any":
            raise Left(f"the type of what a command returns isn't known{self.source(v)}")
        if is_array(v.kind):
            v = self.listed(v)
        elif v.py == "maybe":
            v = Code(f'{v.at(OR)} or ""', "string", OR, plain=v.plain)
        if v.kind == kind and v.py is None:
            return v
        if kind == "int" and v.kind in ("int", "float", "number"):
            if v.const is not None:
                return literal(int(v.const))
            if v.py:
                return Code(f"int({v.text})" if v.py == "bool" else f"int(bool({v.text}))", "int", low=0, size=1)
            return Code(v.whole or f"int({v.text})", "int")
        if kind == "float" and v.kind == "vector" and v.var:
            return Code(f"math.sqrt({' + '.join(f'{v.text}[{i}] * {v.text}[{i}]' for i in range(3))})", "float")
        if kind == "float" and v.kind in ("int", "number"):
            if v.const is not None:
                return literal(float(v.const))
            return Code(f"float(bool({v.text}))" if v.py == "truthy" else f"float({v.text})", "float")
        if kind in ("int", "float") and v.kind == "string":
            if v.const is not None and re.fullmatch(r"-?\d+(\.\d+)?", v.const):
                return self.to(literal(float(v.const)), kind)
            raise Left(f"text is read as a number{self.source(v)}")
        if kind == "string":
            if v.kind in ("int", "float") and v.const is not None:
                return literal(shown(v.const) if v.kind == "float" else str(v.const))
            if v.kind == "int":
                v = self.to(v, "int")
                return Code(f"str({v.text})", "string", plain=True, pieces=[v])
            if v.kind == "float":
                return Code(formatted([Code(v.text + ":.10g", "")]) or f'"%.10g" % {v.at(POWER)}', "string", PRODUCT, plain=True, pieces=[v])
            if v.kind == "number":
                raise Left(f"a number that may be whole or not is written as text{self.source(v)}")
            if v.kind == "vector" and v.var:
                return self.concatenated([x for i in range(3) for x in (" " if i else "", Code(f"{v.text}[{i}]", "float"))], True)
        if kind == "float[]" and v.kind == "vector":
            return Code(f"list({v.text})", kind, fresh=True, least=3)
        if is_array(kind):
            if v.kind in EMPTY:
                item = self.to(v, element(kind))
                return Code(f"[{item.text}]", kind, fresh=True, least=1, plain=item.plain)
            if v.const == []:
                return Code("[]", kind, fresh=True, const=[])
            if v.kind in ("int[]", "float[]") and element(kind) in EMPTY:
                name = self.spare("item")
                item = self.to(Code(name, element(v.kind)), element(kind))
                return Code(f"[{item.text} for {name} in {v.at(OR)}]", kind, fresh=True, least=v.least, plain=True)
        raise Left(f"{v.kind} is converted to {kind}{self.source(v)}")

    def vector(self, v):
        """The value as a tuple of three floats."""
        if v.py == "triple":
            return Code(f"{v.at(ATOM)}[0]", "vector")
        if v.py == "three":
            return Code(f"tuple({v.text})", "vector")
        if v.kind in ("int", "float") and (v.var or v.const is not None):
            x = self.to(v, "float")
            return Code(f"({x.text}, {x.text}, {x.text})", "vector")
        raise Left(f"{v.kind} is converted to vector{self.source(v)}")

    def source(self, v):
        """The command a value comes from, for a reason."""
        m = re.match(r"\(?(?:cmds\.|mel\.eval\(f?.)(\w+)", v.text)
        return f" ({m[1]})" if m else ""

    def text(self, node):
        return self.to(self.value(node), "string")

    def int(self, node):
        return self.to(self.value(node), "int")

    def float(self, node):
        return self.to(self.value(node), "float")

    def strings(self, node):
        return self.to(self.value(node), "string[]")

    # -- expressions

    def value(self, node, kind=None):
        """An expression as a Code. kind: the type it is about to be converted to, which a ?: converts each side to."""
        if node["line"]:
            self.line = node["line"]
        if node["kind"] == "ternary":
            return self.on_ternary(node, kind if kind in EMPTY else None)
        return getattr(self, "on_" + node["kind"], self.untranslated)(node)

    def untranslated(self, node):
        raise Left(f"{node['kind']} isn't translated")

    def on_literal(self, node):
        return literal(node["value"])

    def on_var(self, node):
        var = self.find(node["name"])
        if var is None:
            raise Left(f"${node['name']} {'is used outside the block that sets it' if node['name'] in self.closed else 'is not declared'}")
        if var.shared:
            return self.shared(var)
        s = self.state
        if var not in s.assigned:
            raise Left(f"${node['name']} may be used before it has a value")
        v = Code(var.py, var.kind, var=var, plain=var in s.plain)
        if var.kind == "int":
            v.size = s.size.get(var, ORDINARY)
            v.low, v.base, v.length = s.low.get(var), (var, 0), s.length.get(var)
        elif is_array(var.kind):
            v.least = self.least(var)
        return v

    def least(self, var):
        exact = self.state.exact.get(var)
        return max(self.state.least.get(var, 0), exact if isinstance(exact, int) else 0)

    def shared(self, var, index=None):
        """A read of one of the interpreter's globals, or of an element of one."""
        kind = element(var.kind) if index else var.kind
        if kind.removesuffix("[]") not in EMPTY:
            raise Left(f"${var.name} is a global {kind}")
        return Code(f"mel.eval({self.in_global(var, index, [])})", kind, fresh=True)

    def in_global(self, var, index, rest):
        """The MEL text that declares a global and names it or an element of it."""
        pieces = [f"global {var.kind.removesuffix('[]')} ${var.name}{'[]' if is_array(var.kind) else ''}; ${var.name}"]
        if index:
            pieces += ["[", index.text if index.const is not None else index, "]"]
        pieces += rest
        if all(isinstance(x, str) for x in pieces):
            return quote("".join(pieces))
        text = formatted(pieces)
        if text is None:
            raise Left(f"the global ${var.name} is used with a value that can't be written into MEL plainly")
        return text

    def on_index(self, node):
        if node["column"]:
            raise Left("matrices aren't translated")
        var = self.find(node["of"]["name"]) if node["of"]["kind"] == "var" else None
        i = self.int(node["at"])
        if var and var.shared:
            if not is_array(var.kind):
                raise Left(f"an element of the global ${var.name}")
            return self.shared(var, i)
        a = self.value(node["of"])
        if a.kind == "vector":
            if i.const in (0, 1, 2):
                return Code(f"{a.at(ATOM)}[{i.const}]", "float")
            raise Left("an element of a vector that isn't written out")
        if not is_array(a.kind):
            raise Left(f"an element of a value of type {a.kind}{self.source(a)}")
        kind = element(a.kind)
        if kind not in EMPTY:
            raise Left("arrays of vectors aren't translated")
        if a.py == "triple" and i.const in (0, 1, 2):
            return Code(f"{a.at(ATOM)}[0][{i.const}]", "float")
        if self.within(a, i):
            return Code(f"{self.listed(a).at(ATOM)}[{self.place(a.var, i).text}]", kind, plain=a.plain)
        if not a.var:
            if i.const == 0 and a.least == 0 and a.py in (None, "maybe"):
                return Code(f"({a.at(OR)} or [{EMPTY[kind]}])[0]", kind, plain=a.plain)
            raise Left("an element that may be past the end of what a command returns")
        self.failing = node
        i = self.natural(i)
        if i.const is None and not i.base:
            raise Left("an array index that may be past the end")
        has = a.text if i.const == 0 else f"len({a.text}) > {i.at(SUM)}"
        return Code(f"{a.text}[{i.text}] if {has} else {EMPTY[kind]}", kind, TERNARY, plain=a.plain)

    def within(self, a, i):
        """Whether an index is surely one of the array's."""
        if i.const is not None:
            return 0 <= i.const < a.least
        s, var = self.state, a.var
        if var is None:
            return False
        if i.length and i.length[0] is var and i.length[1] < 0:
            return a.least + i.length[1] >= 0
        if not i.base:
            return False
        n, k = i.base
        if s.low.get(n, -1) + k < 0:
            return False
        exact = s.exact.get(var)
        return (n, var) in s.inside and k <= 0 or isinstance(exact, tuple) and exact[0] is n and k < exact[1]

    def place(self, var, i):
        """An index as Python writes it: counted from the end where MEL counts with size()."""
        return literal(i.length[1]) if var and i.length and i.length[0] is var and i.length[1] < 0 and not i.base else i

    def on_axis(self, node):
        a = self.value(node["of"])
        if a.kind != "vector":
            raise Left(f"the {'xyz'[node['axis']]} of a value of type {a.kind}")
        return Code(f"{a.at(ATOM)}[{node['axis']}]", "float")

    def on_vector(self, node):
        if len(node["rows"]) != 1 or len(node["rows"][0]) != 3:
            raise Left("matrices aren't translated")
        return Code(f"({', '.join(self.float(x).text for x in node['rows'][0])})", "vector")

    def on_array(self, node):
        items = [self.value(x) for x in node["items"]]
        if not items:
            return Code("[]", "string[]", fresh=True, const=[])
        kinds = {x.kind for x in items}
        if not kinds <= set(EMPTY):
            raise Left("an array of values that aren't single numbers or text")
        kind = next(k for k in ("string", "float", "int") if k in kinds)
        items = [self.to(x, kind) for x in items]
        texts = [x.text for x in items]
        return Code(f"[{', '.join(texts)}]", kind + "[]", fresh=True, least=len(items), plain=all(x.plain for x in items), parts=("[", texts, "]"))

    def on_negate(self, node):
        v = self.value(node["of"])
        if v.kind == "vector":
            x = self.spare("x")
            return Code(f"tuple(-{x} for {x} in {v.at(OR)})", "vector")
        if v.kind not in ("int", "float"):
            raise Left(f"minus a value of type {v.kind}{self.source(v)}")
        if v.const is not None:
            return literal(-v.const)
        v = self.to(v, v.kind)
        return Code(f"-{v.at(POWER)}", v.kind, UNARY, size=v.size)

    def on_cast(self, node):
        return self.to(self.value(node["of"], node["to"]), node["to"])

    def condition(self, node):
        """An expression whose truth is all that matters."""
        if node["kind"] == "not":
            return self.negated(node["of"])
        v = self.value(node)
        if v.kind in ("int", "float", "number"):
            return v
        raise Left(f"a value of type {v.kind} is used as a condition{self.source(v)}")

    def negated(self, node):
        if node["kind"] == "not":
            return self.condition(node["of"])
        if node["kind"] == "binary" and node["op"] in OPPOSITE:
            return self.on_binary({**node, "op": OPPOSITE[node["op"]]})
        v = self.condition(node)
        if v.prec == NOT:
            return Code(v.text.removeprefix("not "), "int", COMPARE, py="truthy", low=0, size=1)
        return Code(f"not {v.at(NOT)}", "int", NOT, py="bool", low=0, size=1)

    def on_not(self, node):
        v = self.negated(node["of"])
        return v if v.py else Code(v.text, "int", v.prec, py="truthy", low=0, size=1)

    def on_logical(self, node):
        both = node["op"] == "&&"
        a = self.condition(node["a"])
        b = self.aside(node["a"], both, lambda: self.condition(node["b"]))
        prec = AND if both else OR
        return Code(f"{a.at(prec)} {'and' if both else 'or'} {b.at(prec + 1)}", "int", prec, py="bool" if a.py == b.py == "bool" else "truthy", low=0, size=1)

    def aside(self, test, truth, run):
        """What run() gives for a part that is only reached when a condition went one way."""
        kept, walrus, sure = self.state, self.walrus, self.sure
        self.state, self.walrus, self.sure = kept.copy(), False, None
        self.learn(test, truth)
        try:
            return run()
        finally:
            self.state, self.walrus, self.sure = kept, walrus, sure

    def on_ternary(self, node, kind=None):
        test = self.condition(node["test"])
        a = self.aside(node["test"], True, lambda: self.value(node["yes"], kind))
        b = self.aside(node["test"], False, lambda: self.value(node["no"], kind))
        if kind is None and a.kind != b.kind:
            raise Left("a ?: whose two values have different types")
        a, b = self.to(a, kind or a.kind), self.to(b, kind or b.kind)
        low = None if a.low is None or b.low is None else min(a.low, b.low)
        return Code(f"{a.at(OR)} if {test.at(OR)} else {b.at(TERNARY)}", a.kind, TERNARY, size=max(a.size, b.size), low=low, plain=a.plain and b.plain,
                    least=min(a.least, b.least))

    def on_binary(self, node):
        op = node["op"]
        if op == "+":
            return self.added(node)
        a, b = self.value(node["a"]), self.value(node["b"])
        self.failing = node
        return self.compared(op, a, b) if op in OPPOSITE else self.arithmetic(op, a, b)

    def compared(self, op, a, b):
        if "string" in (a.kind, b.kind):
            if op not in ("==", "!=") and a.kind != b.kind:
                raise Left("text is compared with a number")
            a, b = self.to(a, "string"), self.to(b, "string")
        elif not (a.kind == b.kind == "vector" and op in ("==", "!=") or {a.kind, b.kind} <= {"int", "float", "number"}):
            raise Left(f"a value of type {a.kind} is compared with one of type {b.kind}{self.source(a)}")
        elif a.py == "bool" and b.const in (0, 1) and op in ("==", "!="):
            return a if (b.const == 1) == (op == "==") else Code(f"not {a.at(NOT)}", "int", NOT, py="bool", low=0, size=1)
        a, b = (self.to(x, "int") if x.py == "truthy" else x for x in (a, b))
        return Code(f"{a.at(SUM)} {op} {b.at(SUM)}", "int", COMPARE, py="bool", low=0, size=1)

    def power(self, a, b):
        if not {a.kind, b.kind} <= {"int", "float"}:
            raise Left("a power of a value that isn't known to be a whole number or a float")
        if b.const is None or b.const < 0 or b.const != int(b.const):
            raise Left("a power that isn't a whole number written out")
        return Code(f"{self.to(a, 'float').at(ATOM)} ** {int(b.const)}", "float", POWER)

    def arithmetic(self, op, a, b):
        """a op b for two numbers. An int wraps at 32 bits in MEL, so an int result has to stay within them."""
        if "vector" in (a.kind, b.kind):
            return self.on_vectors(op, a, b)
        if not {a.kind, b.kind} <= {"int", "float", "number"}:
            raise Left(f"arithmetic on values of type {a.kind} and {b.kind}{self.source(a) or self.source(b)}")
        if op == "^":
            return self.power(a, b)
        a, b = (self.to(x, "int") if x.py else x for x in (a, b))
        kind = "int" if a.kind == b.kind == "int" else "float" if "float" in (a.kind, b.kind) else "number"
        if op in "/%":
            return self.divided(op, a, b, kind)
        prec = PRODUCT if op == "*" else SUM
        out = Code(f"{a.at(prec)} {op} {b.at(prec + 1)}", kind, prec)
        if kind != "int":
            return out
        most = max(a.size, b.size)
        out.size = a.size * b.size if op == "*" else most if most < LARGEST // 2 else a.size + b.size
        if a.const is not None and b.const is not None:
            out.const = out.low = {"*": a.const * b.const, "+": a.const + b.const, "-": a.const - b.const}[op]
            out.size = abs(out.const)
        if out.size >= LARGEST:
            raise Left("whole numbers that may grow past 32 bits")
        if out.const is not None:
            return out
        if op == "*" and None not in (a.low, b.low) and min(a.low, b.low) >= 0:
            out.low = 0
        if op == "+" and None not in (a.low, b.low):
            out.low = a.low + b.low
        if op == "+" and a.const is not None:
            a, b = b, a
        if op != "*" and b.const is not None:
            k = b.const if op == "+" else -b.const
            out.low = None if a.low is None else a.low + k
            out.base = a.base and (a.base[0], a.base[1] + k)
            out.length = a.length and (a.length[0], a.length[1] + k)
            of = out.base or out.length
            if of:
                n = of[1]
                whole = of[0].py if out.base else f"len({of[0].py})"
                out.text, out.prec = (f"{whole} {'-' if n < 0 else '+'} {abs(n)}", SUM) if n else (whole, ATOM)
        return out

    def on_vectors(self, op, a, b):
        """a op b where one is a vector, part by part."""
        if a.kind == b.kind and op in "+-":
            x, y = self.spare("x"), self.spare("y")
            return Code(f"tuple({x} {op} {y} for {x}, {y} in zip({a.text}, {b.text}))", "vector")
        if a.kind == b.kind and op == "*" and a.var and b.var:
            return Code(" + ".join(f"{a.text}[{i}] * {b.text}[{i}]" for i in range(3)), "float", SUM)
        if a.kind != b.kind and (op == "*" or op == "/" and a.kind == "vector"):
            v, n = (a, b) if a.kind == "vector" else (b, a)
            if n.kind in ("int", "float") and (n.var or n.const is not None):
                if op == "/":
                    self.divisor(n, "Division")
                x = self.spare("x")
                return Code(f"tuple({x} {op} {self.to(n, n.kind).at(UNARY)} for {x} in {v.at(OR)})", "vector")
        raise Left(f"{op} on values of type {a.kind} and {b.kind} that aren't variables")

    # -- errors MEL raises

    def guard(self, test, message):
        """Raises MEL's error before the statement, which must reach the failing part without doing anything first."""
        calls = [n for n in walk(self.sure) if n["kind"] in ("call", "assign")] if self.sure else [None]
        if any(n is None or not any(x is self.failing for x in walk(n)) for n in calls):
            return False
        self.ahead += [f"if {test}:", f"    raise RuntimeError({message})"]
        return True

    def divisor(self, b, what):
        """Makes sure a divisor isn't zero."""
        if b.const or b.var in self.state.nonzero or b.low is not None and b.low > 0 and (b.base or b.var):
            return
        if b.const is not None or not b.var or not self.guard(f"{b.text} == 0", quote(f"{what} by zero.")):
            raise Left("a divisor that may be zero")
        self.state.nonzero.add(b.var)

    def natural(self, i):
        """An array index, once it is sure not to be negative."""
        if i.low is not None and i.low >= 0:
            return i
        if not i.base or not self.guard(f"{i.text} < 0", f'f"Array index {{{i.text}}} is negative."'):
            raise Left("an array index that may be negative")
        self.state.low[i.base[0]] = -i.base[1]
        i.low = 0
        return i

    def divided(self, op, a, b, kind):
        self.divisor(b, "Division" if op == "/" else "Modulus")
        if kind == "number":
            raise Left("a division that may be of whole numbers or not")
        if kind == "float":
            return Code(f"{a.at(PRODUCT)} / {b.at(UNARY)}", "float", PRODUCT) if op == "/" else Code(f"math.fmod({a.text}, {b.text})", "float")
        if a.low is not None and a.low >= 0 and b.low is not None and b.low > 0:
            return Code(f"{a.at(PRODUCT)} {'//' if op == '/' else '%'} {b.at(UNARY)}", "int", PRODUCT, low=0, size=a.size)
        if op == "/":
            return Code(f"int({a.at(PRODUCT)} / {b.at(UNARY)})", "int", size=a.size)
        return Code(f"int(math.fmod({a.text}, {b.text}))", "int", size=b.size)

    def added(self, node):
        """A chain of +, which adds numbers until the first text in it."""
        chain, at = [], node
        while at["kind"] == "binary" and at["op"] == "+":
            chain.append(at["b"])
            at = at["a"]
        total, pieces = self.value(at), None
        for x in reversed(chain):
            v = self.value(x, "string" if pieces or total.kind == "string" else None)
            if pieces is None and "string" not in (total.kind, v.kind):
                total = self.arithmetic("+", total, v)
                continue
            b = self.to(v, "string")
            if pieces is None:
                total = self.to(total, "string")
                pieces = list(self.pieces(total))
            pieces += self.pieces(b)
            total = Code("", "string", plain=total.plain and b.plain)
        return total if pieces is None else self.concatenated(pieces, total.plain)

    def pieces(self, v):
        return v.pieces or [v]

    def concatenated(self, pieces, plain=False):
        merged = []
        for x in pieces:
            if isinstance(x, str) and merged and isinstance(merged[-1], str):
                merged[-1] += x
            elif x != "":
                merged.append(x)
        if not merged:
            return literal("")
        if len(merged) == 1:
            return literal(merged[0]) if isinstance(merged[0], str) else self.to(merged[0], "string")
        if any(isinstance(x, str) for x in merged):
            text = formatted([x if isinstance(x, str) or x.kind != "float" else Code(x.text + ":.10g", "") for x in merged])
            if text and len(text) <= WIDTH:
                return Code(text, "string", plain=plain, pieces=merged)
        parts = [quote(x) if isinstance(x, str) else self.to(x, "string").at(SUM) for x in merged]
        return Code(" + ".join(parts), "string", SUM, plain=plain, pieces=merged, parts=("", parts, ""))

    def on_assign(self, node):
        """An assignment inside an expression."""
        to = node["to"]
        if not self.walrus or to["kind"] != "var" or node["op"]:
            raise Left("an assignment inside an expression")
        v = self.value(node["value"])
        var = self.target(to["name"], v)
        if var.shared or is_array(var.kind) and (var.param or not v.fresh):
            raise Left("an assignment inside an expression")
        v = self.to(v, var.kind)
        self.settle(var, v)
        return Code(f"({var.py} := {v.text})", var.kind, least=v.least, size=v.size, low=v.low, plain=v.plain)

    def on_step(self, node):
        raise Left("++ or -- inside an expression")

    def on_catch(self, node):
        raise Left("catch inside an expression")

    # -- calls

    def on_call(self, node):
        name, args, line = node["name"], node["args"], self.line
        try:
            return self.called(name, args)
        except Left as e:
            e.line = e.line or line
            raise

    def called(self, name, args):
        proc = self.file.procs.get(name)
        if proc is not None:
            return self.own(name, proc, args)
        if name in ("warning", "error"):
            return Code(f"cmds.{name}({self.message(args).text})", "none", parts=(f"cmds.{name}(", [self.message(args).text], ")"))
        if name == "eval":
            self.reaches(args)
            return Code(f"mel.eval({self.message(args).text})", "any")
        if name == "evalDeferred":
            return Code(f"utils.executeDeferred({self.deferred(args)})", "none")
        if name == "exists" and len(args) == 1 and args[0]["value"].get("value") in self.file.procs:
            return literal(1)
        if name in CALLS:
            fn, least, most = CALLS[name]
            if any(a["as"] == "flag" for a in args) or not least <= len(args) <= most:
                raise Left(f"{name} is called with other arguments than it takes")
            return fn(self, name, *(a["value"] for a in args))
        if name in IN_MEL:
            if name == "source":
                self.sourced(args)
            elif name == "python" and not all(a["value"]["kind"] == "literal" for a in args):
                raise Left("python with code that isn't written out")
            return in_mel(self, name, args)
        if name in self.file.builtins:
            raise Left(f"{name} isn't translated")
        table = flags_of(name)
        if table is None:
            other = self.file.others.get(name)
            if other is None:
                raise Left(f"{name} isn't in the file, nor a command Lila has")
            return self.passed(name, other["params"], other["returns"], other["changed"], args)
        return self.command(name, table, args)

    def own(self, name, proc, args):
        """A call of another proc of the file."""
        if name in self.file.left:
            raise Left(f"it calls {name}, which stays in MEL")
        if isinstance(self, Script) and name not in self.file.defined:
            raise Left(f"{name} is called before it is defined")
        return self.passed(name, proc["params"], proc["returns"], self.file.changed[name], args)

    def passed(self, name, params, returns, changed, args):
        """A call of a proc's function, given its parameters and the places of the arrays it changes."""
        if len(args) != len(params):
            raise Left(f"{name} is called with the wrong number of arguments")
        out = []
        for i, (a, param) in enumerate(zip(args, params)):
            v = self.value(a["value"], param["type"])
            out.append(self.to(v, param["type"]).text)
            if is_array(v.kind) and i in changed and a["value"]["kind"] == "var":
                if v.var is None:
                    raise Left(f"{name} changes the global ${a['value']['name']}")
                self.state.forget(v.var)
        return Code(f"{name}({', '.join(out)})", returns or "none", fresh=True, parts=(f"{name}(", out, ")"))

    def message(self, args):
        """What warning, error and eval join their arguments into."""
        if any(a["as"] == "flag" for a in args):
            raise Left("a message with flags")
        pieces = []
        for a in args:
            pieces += [" "] * bool(pieces) + self.pieces(literal(a["text"]) if a["as"] == "word" else self.text(a["value"]))
        return self.concatenated(pieces)

    def reaches(self, args):
        """MEL run as text finds the procs of the .mel, not the functions made of them."""
        for n in walk([a["value"] for a in args]):
            if n["kind"] == "literal" and isinstance(n["value"], str):
                found = self.file.procs.keys() & set(re.findall(r"\w+", n["value"]))
                if found:
                    raise Left(f"MEL run as text names {min(found)}")

    def deferred(self, args):
        ignored = ("-lowestPriority", "-lp", "-lowPriority", "-low", "-evaluateNext", "-en")
        given = [a for a in args if not (a["as"] == "flag" and a["text"] in ignored)]
        if len(given) != 1 or given[0]["as"] == "flag":
            raise Left("evalDeferred with other flags, or more than one piece of text")
        return self.callback(literal(given[0]["text"]) if given[0]["as"] == "word" else self.text(given[0]["value"]))

    def sourced(self, args):
        """While a file loads, MEL also looks beside it for what it sources."""
        path = args[0]["value"].get("value") if len(args) == 1 else None
        if isinstance(self, Script) and not (isinstance(path, str) and os.path.isabs(path)):
            raise Left("source of a script that may be beside this one")

    # -- commands

    def command(self, name, table, args):
        """A command's call, with its arguments read as the interpreter reads them."""
        items = []  # (flag name,) or (value, text of an unquoted word)
        for a in args:
            if a["as"] == "flag":
                items.append((a["text"][1:],))
            elif a["as"] == "word":
                items.append((literal(a["value"]["value"]), a["text"]))
            else:
                v = self.value(a["value"])
                if isinstance(v.const, str) and v.const[:1] == "-" and (v.const[1:] in table or v.const[1:] in MODES):
                    items.append((v.const[1:],))
                    continue
                if v.const is None and v.kind in ("string", "string[]") and any(f[1:] in table or f[1:] in MODES for f in self.file.spelled):
                    raise Left(f"{name} is given text that may spell one of its flags")
                items.append((v, None))
        query = any(len(x) == 1 and x[0] in ("q", "query") and x[0] not in table for x in items)
        objects, flags, i = [], {}, 0
        while i < len(items):
            item = items[i]
            i += 1
            if len(item) == 2:
                objects.append(item)
                continue
            flag = table.get(item[0])
            if flag is None:
                if item[0] not in MODES:
                    raise Left(f"{name}: Lila doesn't have the flag -{item[0]}")
                flags[MODES[item[0]]] = ["True"]
                continue
            if query and not flag.query_value:
                flags[flag.name] = ["True"]
                continue
            if (name, flag.name) in UNREAD:
                raise Left(f"{name} -{flag.name} isn't translated yet")
            text, i = self.flag_value(name, flag, items, i)
            if flag.multi:
                flags.setdefault(flag.name, []).append(text)
            elif flags.setdefault(flag.name, [text]) != [text]:
                raise Left(f"{name}: -{flag.name} is given twice")
        if any(keyword.iskeyword(k) for k in flags):
            raise Left(f"{name}: a flag's name is a word of Python")
        out = [self.object(name, *x) for x in objects]
        for key, values in flags.items():
            nested = key in table and table[key].multi and table[key].type == "list" and not query
            out.append(f"{key}={'[' + ', '.join(values) + ']' if len(values) > 1 or nested else values[0]}")
        mode = "query" if query else "edit" if "edit" in flags else "create"
        kind, py, plain = self.returns(name, mode, [f for f in flags if f in table], table, objects)
        return Code(f"cmds.{name}({', '.join(out)})", kind, py=py, plain=plain, fresh=True, parts=(f"cmds.{name}(", out, ")"),
                    least=3 if py == "three" else int(name == "spaceLocator" and kind == "string[]"))

    def object(self, name, v, word):
        if word is not None:
            return v.text
        if is_array(v.kind):
            if v.least and v.kind == "string[]" and name in TAKES_LISTS:
                return v.text
            return f"*{v.at(ATOM)}[0]" if v.py == "triple" else f"*{self.listed(v).at(ATOM)}"
        if v.kind == "vector":
            return f"*{v.at(ATOM)}"
        if v.kind == "number":
            return v.text
        if v.kind in EMPTY:
            return self.to(v, v.kind).text
        raise Left(f"{name} is given a value of type {v.kind}{self.source(v)}")

    def flag_value(self, name, flag, items, i):
        """(text, next item) of the value after a flag."""
        width = 3 if flag.type == "vec3" else flag.count if flag.type == "tuple" else 1
        given = 0
        while given < width and i + given < len(items) and len(items[i + given]) == 2:
            given += 1
        if flag.type == "bool":
            return self.switch_value(name, flag, *items[i], i) if given else ("True", i)
        if width > 1 and given:
            v = items[i][0]
            if width == 3 and (v.kind == "vector" or v.py == "triple"):
                return (f"{v.at(ATOM)}[0]" if v.py == "triple" else v.text), i + 1
            if is_array(v.kind) or v.kind == "vector":
                raise Left(f"{name}: -{flag.name} is given an array")
        if given < width:
            raise Left(f"{name}: -{flag.name} needs {width} value{'s' if width > 1 else ''}")
        got = [self.flag_item(name, flag, *items[i + k]) for k in range(width)]
        return (f"({', '.join(got)})" if width > 1 else f"({got[0]},)" if flag.type == "tuple" else got[0]), i + width

    def switch_value(self, name, flag, v, word, i):
        """As flag_value, for a flag that is on when nothing that reads as a switch follows."""
        if word is not None:
            return (str(v.const != 0), i + 1) if v.kind == "int" else ("True", i)
        if v.const is not None and v.kind == "string":
            on, off = v.const in ("true", "on", "yes"), v.const in ("false", "off", "no")
            return str(not off), i + (on or off)
        if v.kind == "string" or is_array(v.kind) or name in TAKES_NUMBERS:
            return "True", i
        if v.const is not None:
            return (str(v.const != 0), i + 1) if v.const in (0, 1) else ("True", i)
        if v.py == "bool":
            return v.text, i + 1
        if v.kind == "int" and (v.size <= 1 and v.low == 0 or v.var and self.file.is_switch(self, v.var.name)):
            return f"bool({self.to(v, 'int').text})", i + 1
        raise Left(f"{name}: -{flag.name} is given a number that may not be 0 or 1")

    def flag_item(self, name, flag, v, word):
        """One value of a flag, in the type the command table turns it into."""
        what = f"{name}: -{flag.name}"
        if flag.type == "list":
            return f"list({v.text})" if v.kind == "vector" else self.listed(v).text if is_array(v.kind) else f"[{self.to(v, v.kind).text}]"
        if v.kind not in EMPTY and v.kind != "number":
            raise Left(f"{what} is given a value of type {v.kind}{self.source(v)}")
        if flag.type == "script":
            if not is_ui(name) or flag.name in ("dragCallback", "dropCallback"):
                raise Left(f"{what} runs a script")
            return self.callback(literal(word) if word is not None else self.to(v, "string"))
        if flag.type == "string" or flag.type == "tuple" and word is not None:
            return (literal(word) if word is not None else self.to(v, "string")).text
        if flag.type == "range":
            if v.kind == "string":
                sides = (v.const or "").split(":")
                if v.const is None or len(sides) > 2 or not all(re.fullmatch(r"(-?\d+(\.\d+)?)?", x) for x in sides):
                    raise Left(f"{what} is given text")
                return f"({', '.join(repr(float(x)) if x else 'None' for x in (sides * 2)[:2])})"
            if v.const is None and not v.var:
                raise Left(f"{what} is given more than a variable")
            return f"({v.text}, {v.text})"
        if flag.type in ("int", "float", "vec3"):
            if v.kind == "string":
                raise Left(f"{what} is given text for a number")
            if flag.type != "int" and v.kind == "int" and v.const is not None and not in_python(name):
                return v.text
            return self.to(v, "int" if flag.type == "int" else "float").text
        return v.text if v.kind == "number" else self.to(v, v.kind).text

    def returns(self, name, mode, flags, table, objects):
        """(kind, py, plain) of what a command returns."""
        if is_ui(name):
            if "exists" in flags:
                return BOOL
            if mode != "query":
                return NAME
            flag = table[flags[0]] if len(flags) == 1 else None
            if flag is None or flag.name in UI_UNSURE:
                return ANY
            if flag.name in UI_LISTS:
                return NAMES_OR_NONE
            # An option menu with nothing in it has no value.
            if flag.name in UI_TEXT or flag.name == "value" and name.startswith("optionMenu"):
                return TEXT_OR_NONE
            if flag.type == "bool" and UI_COUNTS.fullmatch(flag.name):
                return INT
            return ANY if flag.multi else {"bool": BOOL, "int": INT, "float": NUMBER, "string": TEXT, "vec3": FLOATS}.get(flag.type, ANY)
        if name == "getAttr" and not flags:
            return self.attribute(objects)
        if name in ASKED:
            asked = [f for f in flags if name != "attributeQuery" or f not in ("node", "type")]
            return ASKED[name].get(asked[0] if asked else "", ANY) if len(asked) < 2 else ANY
        if mode == "query":
            if name in CONSTRAINTS and flags in (["weightAliasList"], ["targetList"]):
                return NAMES_OR_NONE
            asked = [f for f in flags if name != "xform" or f not in XFORM_HOW]
            return QUERIES.get(name, {}).get(asked[0] if asked else "", ANY) if len(asked) < 2 else ANY
        return ANY if mode == "edit" or name == "nodeType" and flags else CREATES.get(name, ANY)

    def attribute(self, objects):
        """What getAttr gives for an attribute whose name is written out and means the same on every type of node."""
        if len(objects) != 1 or objects[0][0].kind != "string":
            return ANY
        v = objects[0][0]
        end = (v.pieces or [None])[-1]
        m = re.search(r"\.(\w+)$", end) if isinstance(end, str) else None
        return {"scalar": NUMBER, "vector": TRIPLE, "list": FLOATS}.get(_attribute_kinds().get(m[1]) if m else None, ANY)

    # -- callbacks

    def callback(self, v):
        """The callable for a piece of MEL kept to run later."""
        if v.const == "":
            return '""'
        text, given = "", {}
        for x in self.pieces(v):
            if isinstance(x, str):
                text += x
                continue
            name = f"_given_{len(given)}"
            given[name] = x
            if len(re.findall(r'(?<!\\)"', text)) % 2:
                if x.kind != "int" and not x.plain:
                    raise Left("a callback's MEL is put together from text that may hold a quote")
                text += f"\x01{name}\x01"
            elif x.kind == "int":
                text += f"${name}"
            else:
                raise Left("a callback's MEL is put together from more than quoted text and whole numbers")
            if not x.var:
                raise Left("a callback's MEL is put together from more than variables")
        if re.search(r"#\d", text):
            raise Left("a callback's MEL takes arguments")
        try:
            tree = _lila.maya.mel_parse(text)
        except RuntimeError:
            raise Left("a callback isn't MEL that can be read") from None
        if not tree:
            raise Left("a callback with nothing to run")
        body = Callback(self, given)
        try:
            lines = body.statements(tree)
        except Left as e:
            raise Left(f"in a callback, {e.reason}", self.line) from None
        captured = "".join(f", {n}={n}" for n in body.captures)
        if len(tree) == 1 and tree[0]["kind"] == "expr" and len(lines) == 1 and not re.match(r"\w+(\[.*\])? [-+*/]?= |del |for ", lines[0]):
            return f"lambda *_{captured}: {lines[0]}"
        self.file.callbacks += 1
        name = self.spare(f"callback_{self.file.callbacks}")
        self.ahead += ["", f"def {name}(*_{captured}):", *indented(lines), ""]
        return name

    # -- variables

    def target(self, name, v):
        """The variable an assignment sets. One nothing declared is declared by it, with the value's type."""
        var = self.find(name)
        if var is not None:
            return var
        if v.kind.removesuffix("[]") not in EMPTY and v.kind != "vector":
            raise Left(f"the type of ${name} isn't known{self.source(v)}")
        if name in self.closed and self.closed[name].kind != v.kind:
            raise Left(f"${name} has two types")
        return self.declare(name, v.kind, shared=isinstance(self, Script) and name in self.file.globals)

    def settle(self, var, v):
        """What is known after var takes a value."""
        s = self.state
        s.forget(var)
        s.assigned.add(var)
        if v.plain:
            s.plain.add(var)
        if var.kind == "int":
            if v.size > ORDINARY:
                s.size[var] = v.size
            if v.low is not None:
                s.low[var] = v.low
            if v.const is not None:
                s.value[var] = v.const
            if v.length:
                s.length[var] = v.length
        elif is_array(var.kind):
            if v.const == []:
                s.exact[var] = 0
            if v.least:
                s.least[var] = v.least

    def set(self, var, v):
        """The lines that give a variable a value."""
        if var.shared:
            return self.set_shared(var, None, v)
        v = self.to(v, var.kind)
        if is_array(var.kind) and not var.param and not v.fresh:
            v = Code(f"list({v.text})", v.kind, plain=v.plain, least=v.least)
        self.settle(var, v)
        # A parameter is the caller's own array.
        return self.wrapped(f"{var.py}[:] = " if is_array(var.kind) and var.param else f"{var.py} = ", v)

    def set_shared(self, var, index, v):
        kind = element(var.kind) if index else var.kind
        if kind not in EMPTY:
            raise Left(f"the global ${var.name} is given a value of type {kind}")
        v = self.to(v, kind)
        if v.const is not None:
            value = mel_text(v.const) if kind == "string" else v.text
        else:
            value = Code(f"json.dumps({v.text}, ensure_ascii=False)" if kind == "string" else v.text + "!r" * (kind == "float"), kind)
        if v.const is None and re.search(r"[\"'{}!\\]", v.text):
            name = self.spare("value")
            return [f"{name} = {v.text}", *self.set_shared(var, index, Code(name, kind))]
        return [f"mel.eval({self.in_global(var, index, [' = ', value])})"]

    def wrapped(self, before, v, after=""):
        """A statement on as many lines as it needs."""
        text = f"{before}{v.text}{after}"
        if len(text) <= WIDTH or not v.parts:
            return [text]
        head, items, tail = v.parts
        joint = ","
        if not head:
            head, tail, joint = "(", ")", " +"
        if sum(map(len, items)) + len(v.parts[0]) > len(v.text):
            return [text]
        items = [x + joint for x in items[:-1]] + [items[-1] + tail + after]
        pad = " " * len(before + head)
        lines, row = [], before + head
        if len(pad) > 40:
            pad = "    "
            lines, row = [row], pad
        for x in items:
            if row.strip() and row != before + head and len(row) + 1 + len(x) > WIDTH:
                lines.append(row)
                row = pad
            row += x if row in (pad, before + head) else " " + x
        return [*lines, row]

    # -- statements

    def statements(self, nodes):
        out = []
        for n in nodes:
            if self.state.dead:
                break
            out += self.statement(n)
        return out

    def statement(self, node):
        self.line = node["line"]
        before = self.file.comments_before(self, node["line"])
        ahead, self.ahead = self.ahead, []
        try:
            lines = getattr(self, "do_" + node["kind"], self.untranslated)(node)
        except Left as e:
            e.line = e.line or self.line
            raise
        lines, self.ahead = self.ahead + lines, ahead
        beside = self.file.comment_beside(self, node["line"])
        if beside:
            lines = [f"{lines[0]}  {beside}" if lines else beside, *lines[1:]]
        return before + lines if lines else [x for x in before if x]

    def block(self, nodes, line):
        """A nested body. What it declares ends with it."""
        self.scopes.append({})
        out = self.statements(nodes) + self.file.comments_within(self, nodes, line)
        self.close()
        while out and not out[0]:
            out.pop(0)
        if all(not x or x.startswith("#") for x in out):
            out.append("pass")
        return indented(out)

    def close(self):
        for name, var in self.scopes.pop().items():
            self.closed[name] = var
            self.state.forget(var)
            self.state.assigned.discard(var)

    def do_block(self, node):
        self.scopes.append({})
        out = self.statements(node["body"])
        self.close()
        return out

    def do_expr(self, node):
        x = node["value"]
        kind = x["kind"]
        if kind == "assign":
            return self.assign(x)
        if kind == "step":
            return self.step(x)
        if kind == "catch":
            return self.caught(x)
        if kind == "call" and x["name"] in STATEMENTS and x["name"] not in self.file.procs:
            return STATEMENTS[x["name"]](self, x["name"], x["args"])
        v = self.valued(x)
        if kind in ("var", "literal", "index"):
            return []
        if kind == "call" and x["name"] == "error" and "error" not in self.file.procs:
            self.state.dead = True
        return self.wrapped("", v)

    def valued(self, node, kind=None):
        """value() where every part of the expression outside a && or a ?: is sure to happen."""
        self.walrus, self.sure = True, node
        try:
            return self.value(node, kind)
        finally:
            self.walrus, self.sure = False, None

    def assign(self, x):
        """to = value, as a statement"""
        to, value = x["to"], x["value"]
        if x["op"]:
            return self.change(to, x["op"], value)
        if value["kind"] == "assign":
            return self.assign(value) + self.assign({**x, "value": value["to"]})
        if value["kind"] == "catch":
            return self.caught(value, result=to)
        if value["kind"] == "call" and value["name"] == "tokenize" and "tokenize" not in self.file.procs:
            lines = self.do_expr({"value": value})
            return lines + self.assign({**x, "value": {"kind": "call", "name": "size", "args": [value["args"][-1]], "line": x["line"]}})
        if to["kind"] == "index":
            return self.store(to, value)
        if to["kind"] == "axis":
            return self.set_axis(to, value)
        known = self.find(to["name"])
        v = self.valued(value, known.kind if known else None)
        return self.set(self.target(to["name"], v), v)

    def set_axis(self, to, value):
        """vector.x = value"""
        var = self.find(to["of"]["name"]) if to["of"]["kind"] == "var" else None
        if var is None or var.shared or var.kind != "vector" or var not in self.state.assigned:
            raise Left("a component of something other than a vector variable is assigned")
        parts = [f"{var.py}[{i}]" for i in range(3)]
        parts[to["axis"]] = self.to(self.valued(value, "float"), "float").text
        return self.set(var, Code(f"({', '.join(parts)})", "vector"))

    def store(self, to, value):
        """array[index] = value"""
        if to["column"] or to["of"]["kind"] != "var":
            raise Left("matrices aren't translated")
        name, at = to["of"]["name"], to["at"]
        v, made = self.valued(value), []
        var = self.find(name)
        if var is None:
            var = self.target(name, Code("", v.kind + "[]") if v.kind in EMPTY else v)
            if not var.shared:
                made = self.set(var, Code("[]", var.kind, fresh=True, const=[], plain=True))
        if not is_array(var.kind) or element(var.kind) not in EMPTY:
            raise Left(f"an element of a {var.kind} is assigned")
        kind = element(var.kind)
        v = self.to(v, kind)
        after = None
        if at["kind"] == "step" and not at["prefix"] and at["of"]["kind"] == "var" and at["of"]["name"] not in names_in(value):
            after, at = at, at["of"]
        i = self.int(at)
        if var.shared:
            lines = self.set_shared(var, i, v)
        else:
            self.sure = {"kind": "store", "to": to, "value": value}
            lines = self.store_at(var, i, v, reads_whole([at, value], name), to)
            self.sure = None
        return made + lines + (self.step(after) if after else [])

    def store_at(self, var, i, v, reads, to):
        """var[i] = v, which makes the array longer when i is past its end."""
        s = self.state
        exact, least, kind = s.exact.get(var), self.least(var), element(var.kind)
        plain = v.plain and (var in s.plain or exact == 0)
        if self.within(Code(var.py, var.kind, var=var, least=least), i):
            lines = [f"{var.py}[{self.place(var, i).text}] = {v.text}"]
        elif i.length == (var, 0) and not i.base or exact is not None and exact in (i.const, i.base):
            lines = self.wrapped(f"{var.py}.append(", v, ")")
            s.forget(var)
            s.least[var] = least + 1
            if exact is not None:
                s.exact[var] = (exact[0], exact[1] + 1) if isinstance(exact, tuple) else exact + 1
        else:
            self.failing = to
            i = self.natural(i)
            if reads:
                raise Left(f"${var.name} may grow by a value read from it")
            size = literal(i.const + 1) if i.const is not None else self.arithmetic("+", i, literal(1))
            lines = [f"{var.py} += [{EMPTY[kind]}] * ({size.text} - len({var.py}))", f"{var.py}[{i.text}] = {v.text}"]
            plain = v.plain and var in s.plain
            s.forget(var)
            s.least[var] = max(least, i.low + 1)
            if i.base and i.base[1] == 0:
                s.inside.add((i.base[0], var))
        (s.plain.add if plain else s.plain.discard)(var)
        return lines

    def change(self, to, op, value):
        """to op= value"""
        old = {"kind": "binary", "op": op, "a": to, "b": value, "line": to["line"]}
        if to["kind"] == "index":
            if any(n["kind"] in ("call", "step", "assign") for n in walk(to)):
                raise Left("an element at a computed index is changed in place")
            return self.store(to, old)
        if to["kind"] == "axis":
            return self.set_axis(to, old)
        now, var = self.value(to), self.find(to["name"])
        if var.shared:
            return self.set(var, self.value(old))
        v = self.valued(value)
        self.sure, self.failing = (value, value) if op in "/%" else (None, None)
        if op == "+" and var.kind == "string":
            text = self.to(v, "string")
            self.settle(var, Code("", "string", plain=now.plain and text.plain))
            return self.wrapped(f"{var.py} += ", text)
        new = self.arithmetic(op, now, v)
        self.sure = None
        made = self.to(new, var.kind)
        self.settle(var, made)
        if var.kind != "vector" and op in "+-*" and made is new or op == "/" and var.kind == "float":
            return [f"{var.py} {op}= {(self.to(v, 'int') if v.py else v).text}"]
        return [f"{var.py} = {made.text}"]

    def step(self, x):
        """++ or --, as a statement"""
        of, by = x["of"], x["by"]
        if of["kind"] != "var":
            return self.change(of, "+", {**int_node(by), "line": x["line"]})
        now, var = self.value(of), self.find(of["name"])
        if var.kind not in ("int", "float"):
            raise Left(f"${var.name} isn't a number to count with")
        if var.shared:
            return self.set(var, self.arithmetic("+", now, literal(by)))
        s = self.state
        lengths = {a: (var, n[1] - by) for a, n in s.exact.items() if isinstance(n, tuple) and n[0] is var}
        low, value = s.low.get(var), s.value.get(var)
        s.forget(var)
        if now.size > ORDINARY:
            s.size[var] = now.size
        if low is not None:
            s.low[var] = low + by
        if value is not None:
            s.value[var] = value + by
        s.exact.update(lengths)
        return [f"{var.py} {'+' if by > 0 else '-'}= 1"]

    def do_declare(self, node):
        return [line for item in node["items"] for line in self.declared(item, node)]

    def declared(self, item, node):
        kind, name, value = item["type"], item["name"], item["value"]
        if item["global"] and (node["onlyNew"] or name in self.file.globals):
            if value and node["onlyNew"]:
                raise Left(f"the global ${name} is given its first value in a proc")
            if item["size"]:
                raise Left(f"the global ${name} is declared with a size")
            var = self.declare(name, kind, shared=True)
            return self.set(var, self.value(value, kind)) if value else []
        if kind.removesuffix("[]") not in EMPTY and kind != "vector":
            raise Left("matrices aren't translated" if kind == "matrix" else "arrays of vectors aren't translated")
        if value is None:
            if name in self.scopes[-1]:
                self.declare(name, kind)
                return []
            only_counts = self.file.only_counts(self, name)
            var = self.declare(name, kind)
            if only_counts:
                return []
            if item["size"]:
                n = self.int(item["size"])
                if n.const is None or n.const < 0:
                    raise Left(f"the size of ${name} isn't written out")
                self.settle(var, Code("", kind, plain=True))
                self.state.exact[var] = n.const
                return [f"{var.py} = [{EMPTY[element(kind)]}] * {n.const}" if n.const else f"{var.py} = []"]
            first = [] if is_array(kind) else {"int": 0, "string": ""}.get(kind)
            return self.set(var, Code(default(kind), kind, const=first, low=0, size=0, fresh=True, plain=True))
        to = {"kind": "var", "name": name, "line": value["line"]}
        if value["kind"] in ("catch", "assign") or value["kind"] == "call" and value["name"] == "tokenize":
            self.declare(name, kind)
            return self.assign({"to": to, "value": value, "op": "", "line": value["line"]})
        # The value comes first: in `int $x = $x` it is the outer $x.
        v = self.valued(value, kind)
        return self.set(self.declare(name, kind), v)

    def do_return(self, node):
        if not self.node:
            raise Left("a return outside a proc")
        kind, value = self.node["returns"], node["value"]
        if value is None:
            lines = [f"return {default(kind)}" if kind else "return"]
        elif not kind:
            raise Left("a proc that returns nothing returns a value")
        else:
            v = self.to(self.valued(value, kind), kind)
            # A parameter is the caller's own array.
            lines = self.wrapped("return ", Code(f"list({v.text})", kind) if is_array(kind) and v.var and v.var.param else v)
        self.state.dead = True
        return lines

    def do_break(self, node):
        if not self.loops:
            raise Left("a break outside a loop")
        self.state.dead = True
        return ["break"]

    def do_continue(self, node):
        if not self.loops:
            raise Left("a continue outside a loop")
        self.loops[-1].continues.append(self.state.copy())
        self.state.dead = True
        return [*self.loops[-1].before, "continue"]

    def do_if(self, node, word="if"):
        test, yes, no = node["test"], node["yes"], node["no"]
        inner = test["of"] if test["kind"] == "not" else test
        if inner["kind"] == "catch" and word == "if":
            return self.caught(inner, *((no, yes) if test["kind"] == "not" else (yes, no)), line=node["line"])
        if word == "if":
            v = self.valued(test) if test["kind"] != "not" else self.negated(test["of"])
            v = self.condition(test) if v.kind not in ("int", "float", "number") else v
        else:
            v = self.condition(test)
        before = self.state.copy()
        self.learn(test, True)
        out = [f"{word} {v.text}:", *self.block(yes, node["line"])]
        after, self.state = self.state, before
        self.learn(test, False)
        if no and len(no) == 1 and no[0]["kind"] == "if" and "catch" not in (no[0]["test"]["kind"], no[0]["test"].get("of", {}).get("kind")):
            comments = self.file.comments_before(self, no[0]["line"])
            self.line = no[0]["line"]
            self.scopes.append({})
            out += [x for x in comments if x] + self.do_if(no[0], "elif")
            self.close()
        elif no:
            out += ["else:", *self.block(no, node["line"])]
        self.state = after.join(self.state)
        return out

    def caught(self, x, failed=None, worked=None, result=None, line=0):
        """catch(x), then what runs when it failed and when it worked, or the variable that takes 1 or 0."""
        before = self.state.copy()
        self.scopes.append({})
        ahead, self.ahead = self.ahead, []
        tried = self.do_expr({"value": x["of"]})
        # What MEL raises before the statement is caught with it.
        tried, self.ahead = self.ahead + tried, ahead
        self.close()
        done = self.state
        done.dead = False
        # It may have failed anywhere.
        self.state = before
        for name in changes(x["of"], self.file.changed):
            if self.find(name):
                before.forget(self.find(name))
        lines = ["try:", *indented(tried or ["pass"]), "except Exception:" if x["quiet"] else "except Exception as error:"]
        handler = [] if x["quiet"] else ["    OpenMaya.MGlobal.displayError(str(error))"]
        otherwise = []
        if result:
            handler += indented(self.assign({"to": result, "value": int_node(1), "op": "", "line": x["line"]}))
        elif failed:
            handler += self.block(failed, line)
        after, self.state = self.state, done
        if result:
            otherwise = indented(self.assign({"to": result, "value": int_node(0), "op": "", "line": x["line"]}))
        elif worked:
            otherwise = self.block(worked, line)
        self.state = after.join(self.state)
        return lines + (handler or ["    pass"]) + (["else:", *otherwise] if otherwise else [])

    # -- what a condition tells

    def learn(self, node, truth):
        """Adds what follows from a condition being true, or false, to the state."""
        kind, s = node["kind"], self.state
        if kind == "not":
            return self.learn(node["of"], not truth)
        if kind == "logical":
            if truth == (node["op"] == "&&"):
                self.learn(node["a"], truth)
                self.learn(node["b"], truth)
            return None
        if kind in ("call", "var"):
            node = {"kind": "binary", "op": "!=", "a": node, "b": int_node(0)}
        if node["kind"] != "binary" or node["op"] not in OPPOSITE:
            return None
        op, a, b = node["op"], node["a"], node["b"]
        if a["kind"] == "literal":
            a, b, op = b, a, MIRRORED[op]
        if b["kind"] != "literal" or b["type"] != "int":
            return None
        op, n = op if truth else OPPOSITE[op], b["value"]
        least = n if op in ("==", ">=") else n + 1 if op == ">" else 1 if op == "!=" and n == 0 else None
        sized = a["kind"] == "call" and a["name"] == "size" and len(a["args"]) == 1
        at = a["args"][0]["value"] if sized else a
        var = self.find(at["name"]) if at["kind"] == "var" else None
        if var is None or var.shared or var not in s.assigned or least is None:
            return None
        if not sized and op == "!=":
            s.nonzero.add(var)
        if sized and is_array(var.kind):
            s.least[var] = max(self.least(var), least)
            if op == "==":
                s.exact.setdefault(var, n)
        elif not sized and var.kind == "int":
            array, less = s.length.get(var, (None, 0))
            if op != "!=" or s.low.get(var, -1) >= 0:
                s.low[var] = max(s.low.get(var, least), least)
                if array:
                    s.least[array] = max(self.least(array), least - less)
        return None

    # -- loops

    def looped(self, nodes, write, counter=None, first=None):
        """Writes a loop with write(), knowing only what holds at the start of every turn.

        An array that is as long as a counter at the start of every turn is appended to at that counter. Each way that could be is
        tried, and kept when the body bears it out. counter is a variable the loop itself moves, starting at first.
        """
        names, start, kept = changes(nodes, self.file.changed), self.state, self.kept()
        doubled = doubles(nodes, {v.name for v in start.assigned if v.kind == "int"} & names)
        if doubled:
            raise Left(f"${doubled} may grow past 32 bits")
        moving = {**start.value, counter: first}
        ways = {a: [v for v, n in moving.items() if n == length and (v is counter or v.name in names)]
                for a, length in start.exact.items() if a.name in names and isinstance(length, int)}
        known = {*start.assigned, *start.low, *start.least, *start.exact}
        steady = {v: low for v, low in start.low.items() if v.name in names and v is not counter and grows(nodes, v.name)}
        sizes = {v: n for v, n in start.size.items() if v.name in names}
        for turn in itertools.count():
            self.state = start.copy()
            for var in known:
                if var.name in names or var is counter:
                    self.state.forget(var)
            self.state.low.update(steady)
            self.state.size.update(sizes)
            pairs = {a: v[0] for a, v in ways.items() if v}
            for a, v in pairs.items():
                self.state.exact[a] = (v, 0)
            self.loops.append(Loop())
            lines = write()
            ends = [s for s in (self.state, *self.loops.pop().continues) if not s.dead]
            wrong = [a for a, v in pairs.items() if any(s.exact.get(a) != (v, int(v is counter)) for s in ends)]
            grown = {v: n for s in ends for v, n in s.size.items() if v in known and v.name in names and n > sizes.get(v, ORDINARY)}
            if not wrong and not grown:
                break
            # What still grows after a third turn is taken to grow on.
            sizes.update({v: n if turn < 2 else n * n for v, n in grown.items()})
            for a in wrong:
                ways[a].pop(0)
            self.restore(kept)
        after = start.copy()
        for var in known:
            if var.name in names or var is counter:
                after.forget(var)
        after.low.update(steady)
        after.size.update(sizes)
        if not any(n["kind"] == "break" for n in walk(nodes)):
            after.exact.update({a: (v, 0) for a, v in pairs.items() if v is not counter})
        self.state = after
        return lines

    def kept(self):
        return self.comment, list(self.ahead), dict(self.closed), [dict(s) for s in self.scopes], set(self.names), self.file.callbacks

    def restore(self, kept):
        self.comment, ahead, closed, scopes, names, self.file.callbacks = kept
        self.ahead, self.closed, self.scopes, self.names = list(ahead), dict(closed), [dict(s) for s in scopes], set(names)

    def do_while(self, node):
        test, body = node["test"], node["body"]
        if any(n["kind"] == "assign" for n in walk(test)):
            raise Left("an assignment inside a loop's condition")
        if node["bodyFirst"] and any(jumps(body, ["continue"])):
            raise Left("a continue in a do loop")

        def write():
            if not node["bodyFirst"]:
                v = self.condition(test)
                self.learn(test, True)
                return [f"while {v.text}:", *self.block(body, node["line"])]
            lines = self.block(body, node["line"])
            if not self.state.dead:
                lines += [f"    if {self.negated(test).text}:", "        break"]
            return ["while True:", *lines]

        out = self.looped([body, test], write)
        if not any(jumps(body, ["break"])):
            self.learn(test, False)
        return out

    def do_for(self, node):
        ranged = self.ranged(node)
        if ranged:
            return ranged
        out = []
        if node["declare"]:
            for item in node["declare"]["items"]:
                self.scopes[-1].pop(item["name"], None)
            out += self.do_declare(node["declare"])
        for x in node["init"]:
            out += self.do_expr({"value": x})
        test, steps, body = node["test"], node["step"], node["body"]

        def stepped(state):
            """The steps' lines, and the state after them."""
            at, self.state = self.state, state
            try:
                return [line for x in steps for line in self.do_expr({"value": x})]
            finally:
                self.state = at

        def write():
            v = self.condition(test) if test else Code("True", "int")
            if test:
                self.learn(test, True)
            loop = self.loops[-1]
            loop.before = stepped(self.state.copy()) if any(jumps(body, ["continue"])) else []
            lines = self.block(body, node["line"])
            for s in loop.continues:
                if stepped(s) != loop.before:
                    raise Left("a continue in a loop whose steps depend on the turn")
            last = [] if self.state.dead else indented(stepped(self.state))
            return [f"while {v.text}:", *([] if lines == ["    pass"] and last else lines), *last]

        return out + self.looped([body, steps, test], write)

    def ranged(self, node):
        """for ($i = a; $i < b; $i++) as a range, or None when something depends on how MEL counts."""
        test, steps, body = node["test"], node["step"], node["body"]
        declared = node["declare"]["items"] if node["declare"] else []
        if len(declared) + len(node["init"]) != 1 or len(steps) != 1 or not test or test["kind"] != "binary" or test["op"] not in ("<", "<=", ">", ">="):
            return None
        if declared:
            name, first, kind = declared[0]["name"], declared[0]["value"], declared[0]["type"]
        else:
            x = node["init"][0]
            if x["kind"] != "assign" or x["op"] or x["to"]["kind"] != "var":
                return None
            name, first = x["to"]["name"], x["value"]
            known = self.find(name)
            kind = known.kind if known else "int"
        by, changed, bound = counts_by(steps[0], name), changes(body, self.file.changed), test["b"]
        if not by or kind != "int" or first is None or test["a"]["kind"] != "var" or test["a"]["name"] != name or (by > 0) != (test["op"] in ("<", "<=")):
            return None
        if name in changed | names_in(bound) or names_in(bound) & changed or self.file.read_elsewhere(self, name, node):
            return None
        if any(n["kind"] in ("step", "assign", "catch") or n["kind"] == "call" and (n["name"] != "size" or "size" in self.file.procs)
               for n in walk([bound, first])):
            return None
        if any(v is None or v.shared for v in (self.find(n) for n in names_in(bound))) or (self.find(name) and self.find(name).shared):
            return None
        start, end = self.value(first), self.value(bound)
        if start.kind != "int" or start.py or end.kind != "int" or end.py:
            return None
        if declared:
            self.scopes[-1].pop(name, None)
        var = self.find(name) or self.target(name, literal(0))
        if var.shared:
            raise Left(f"a loop counts with the global ${name}")
        closed = test["op"] in ("<=", ">=")
        limit = self.arithmetic("+" if by > 0 else "-", end, literal(1)) if closed else end
        if limit.const is not None:
            limit = literal(limit.const)
        args = [limit.text] if start.const == 0 and by == 1 else [start.text, limit.text, *([str(by)] if by != 1 else [])]

        def write():
            s = self.state
            s.assigned.add(var)
            low = start.low if by > 0 else None if end.low is None else end.low + (not closed)
            if low is not None:
                s.low[var] = low
            array, more = (end if by > 0 else start).length or (None, 0)
            if array and array.name not in changed and (low or 0) >= 0 and more <= (0 if by > 0 and not closed else -1):
                s.inside.add((var, array))
            return [f"for {var.py} in range({', '.join(args)}):", *self.block(body, node["line"])]

        lines = self.looped([body], write, var, start.const if by == 1 else None)
        self.state.assigned.discard(var)
        return lines

    def do_forIn(self, node):
        name, body = node["var"]["name"], node["body"]
        items = self.value(node["list"])
        if items.kind in ("none", "any", "number"):
            raise Left(f"a loop over a value whose type isn't known{self.source(items)}")
        items = self.to(items, items.kind if is_array(items.kind) else items.kind + "[]")
        if element(items.kind) not in EMPTY:
            raise Left("arrays of vectors aren't translated")
        if node["declare"]:
            var = self.declare(name, node["declare"]["items"][0]["type"])
        else:
            var = self.target(name, Code("", element(items.kind)))
        if var.shared:
            raise Left(f"a loop sets the global ${name}")
        items = self.to(items, var.kind + "[]")
        if items.var and items.var.name in changes(body, self.file.changed):
            items = Code(f"list({items.text})", items.kind, plain=items.plain)
        had = var in self.state.assigned

        def write():
            self.state.assigned.add(var)
            if items.plain:
                self.state.plain.add(var)
            return [f"for {var.py} in {items.text}:", *self.block(body, node["line"])]

        lines = self.looped([body, {"kind": "step", "of": node["var"], "by": -1}], write)
        if not had:
            self.state.assigned.discard(var)
        return lines

    def do_switch(self, node):
        cases, body = node["cases"], node["body"]
        v, out = self.value(node["value"]), []
        if v.kind not in ("int", "string"):
            raise Left(f"a switch on a value of type {v.kind}{self.source(v)}")
        v = self.to(v, v.kind)
        if not v.var:
            name = self.spare("value")
            self.names.add(name)
            out.append(f"{name} = {v.text}")
            v = Code(name, v.kind)
        groups = {}  # {first statement: its case values}
        for c in cases:
            groups.setdefault(c["first"], []).append(c["value"])
        starts = [*groups, len(body)]
        arms, other, seen, theirs = [], None, set(), set()
        for first, end in zip(starts, starts[1:]):
            inside, labels = body[first:end], []
            # A switch is one scope, so a name declared in one case is that variable in the cases after it.
            for name in theirs:
                user = next((n for n in inside if name in names_in(n) or n["kind"] == "declare" and name in changes(n, {})), None)
                if user and not (user["kind"] == "declare" and name in changes(user, {})):
                    raise Left(f"a case uses ${name}, which another case declares")
            theirs |= {i["name"] for n in inside if n["kind"] == "declare" for i in n["items"]}
            if inside and inside[-1]["kind"] == "break":
                inside = inside[:-1]
            elif end < len(body) and not leaves(inside):
                raise Left("a case that runs on into the next")
            if any(jumps(inside, ["break"])):
                raise Left("a break inside a case")
            for x in groups[first]:
                if x is None:
                    other = inside
                    continue
                label = self.value(x)
                if label.const is None or label.kind != v.kind:
                    raise Left("a case that isn't written out as the type of its switch")
                if label.const not in seen:
                    labels.append(label.text)
                seen.add(label.const)
            if labels:
                arms.append((labels, inside))
        if other is not None:
            # The labels beside "default" need no arm of their own.
            arms = [(labels, inside) for labels, inside in arms if inside is not other]
        before, after = self.state, None
        if not arms:
            return out + self.do_block({"body": other or []})
        kept = self.comment
        for i, (labels, inside) in enumerate([*arms, (None, other or [])]):
            self.state = before.copy()
            if inside:
                self.comment = max(kept, self.file.comment_from(inside[0]["line"]))
            lines = self.block(inside, node["line"])
            if labels is not None:
                test = f"{v.at(SUM)} == {labels[0]}" if len(labels) == 1 else f"{v.at(SUM)} in ({', '.join(labels)})"
                out += [f"{'elif' if i else 'if'} {test}:", *lines]
            elif lines != ["    pass"]:
                out += ["else:", *lines]
            after = self.state if after is None else after.join(self.state)
        self.state = after
        return out


class Script(Body):
    """Translates the statements outside procs."""


class Callback(Body):
    """Translates a callback's MEL, which sees only what was put into its text."""

    def __init__(self, owner, given):
        super().__init__(owner.file)
        self.given, self.captures = given, {}

    def on_var(self, node):
        if node["name"] in self.given:
            return self.capture(node["name"])
        if not self.find(node["name"]):
            raise Left(f"it uses the global ${node['name']}")
        return super().on_var(node)

    def capture(self, name):
        v = self.given[name]
        self.captures[v.var.py] = None
        return Code(v.var.py, v.kind, plain=True, low=v.low, size=v.size)

    def on_literal(self, node):
        if not isinstance(node["value"], str) or "\x01" not in node["value"]:
            return super().on_literal(node)
        pieces = []
        for i, x in enumerate(node["value"].split("\x01")):
            pieces += self.pieces(self.to(self.capture(x), "string")) if i % 2 else [x]
        return self.concatenated(pieces, True)

    def declare(self, name, kind, param=False, shared=False):
        raise Left(f"it sets the global ${name}")

    def callback(self, v):
        raise Left("it makes callbacks of its own")


def counts_by(x, name):
    """What a for loop's step adds to its counter, when it is a constant."""
    if x["kind"] == "step" and x["of"].get("name") == name:
        return x["by"]
    if x["kind"] != "assign" or x["to"]["kind"] != "var" or x["to"]["name"] != name:
        return None
    op, by = x["op"], x["value"]
    if not op and by["kind"] == "binary" and by["a"]["kind"] == "var" and by["a"]["name"] == name:
        op, by = by["op"], by["b"]
    if op not in ("+", "-") or by["kind"] != "literal" or by["type"] != "int":
        return None
    return by["value"] if op == "+" else -by["value"]


# ---------------------------------------------------------------------------------------------- built-ins that are statements

STATEMENTS = {}


def statement(*names):
    """A built-in that gives lines: fn(body, name, arguments)."""

    def decorate(fn):
        STATEMENTS.update(dict.fromkeys(names, fn))
        return fn

    return decorate


def arguments(name, args, least, most=None):
    if any(a["as"] == "flag" for a in args) or not least <= len(args) <= (most or least):
        raise Left(f"{name} is called with other arguments than it takes")
    return [a["value"] for a in args]


def own_array(p, node, kind=None):
    """The array variable a built-in changes, with its value now."""
    var = p.find(node["name"]) if node["kind"] == "var" else None
    if var is None or var.shared or not is_array(var.kind) or kind and var.kind != kind:
        raise Left("a built-in changes an array that isn't a variable of the proc")
    return p.value(node)


def regrown(p, a, least, plain):
    """What is known of an array after a built-in changed its length."""
    p.state.forget(a.var)
    p.state.least[a.var] = max(least, 0)
    if plain and a.plain:
        p.state.plain.add(a.var)


@statement("print")
def _print(p, name, args):
    out = []
    for a in args:
        v = literal(a["text"]) if a["as"] != "value" else p.value(a["value"])
        if is_array(v.kind):
            v, item = p.listed(v), p.spare("item")
            out += [f"for {item} in {v.text}:", f"    print({p.to(Code(item, element(v.kind)), 'string').text})"]
            continue
        v = p.to(v, "string")
        pieces = list(p.pieces(v))
        if isinstance(pieces[-1], str) and pieces[-1].endswith("\n"):
            v = p.concatenated([*pieces[:-1], pieces[-1][:-1]])
            out += p.wrapped("print(", v, ")") if v.const != "" else ["print()"]
        elif v.const != "":
            out += p.wrapped("print(", v, ', end="")')
    return out


@statement("tokenize")
def _tokenize(p, name, args):
    args = arguments(name, args, 2, 3)
    s, separators = p.text(args[0]), p.text(args[1]) if len(args) == 3 else None
    return p.set(own_array(p, args[-1], "string[]").var, words(p, s, separators))


@statement("clear")
def _clear(p, name, args):
    a = own_array(p, *arguments(name, args, 1))
    p.settle(a.var, Code("[]", a.kind, const=[], plain=True))
    return [f"{a.text}.clear()"]


@statement("appendStringArray", "AppendStringArray")
def _append(p, name, args):
    args = arguments(name, args, 2, 3)
    a, more = own_array(p, args[0], "string[]"), p.strings(args[1])
    n = p.int(args[2]) if len(args) == 3 else None
    if n and not (n.length and n.length == (more.var, 0)):
        if n.low is None or n.low < 0:
            raise Left("appendStringArray with a count that may be negative")
        more = Code(f"{more.at(ATOM)}[:{n.text}]", "string[]", plain=more.plain)
    regrown(p, a, a.least, more.plain)
    return p.wrapped(f"{a.text}.extend(", more, ")")


@statement(*(f"{kind}ArrayRemoveAtIndex" for kind in ("string", "int", "float")))
def _remove_at(p, name, args):
    i, a = arguments(name, args, 2)
    i, a = p.int(i), own_array(p, a, name.split("Array")[0] + "[]")
    if p.within(a, i):
        at = p.place(a.var, i).text
    elif i.low is None or i.low < 0:
        raise Left("an array index that may be negative")
    else:
        at = f"{'' if i.const == 0 else i.text}:{i.const + 1 if i.const is not None else p.arithmetic('+', i, literal(1)).text}"
    regrown(p, a, a.least - 1, True)
    return [f"del {a.text}[{at}]"]


@statement(*(f"{kind}ArrayInsertAtIndex" for kind in ("string", "int", "float")))
def _insert_at(p, name, args):
    i, a, item = arguments(name, args, 3)
    kind = name.split("Array")[0]
    i, a, item = p.int(i), own_array(p, a, kind + "[]"), p.to(p.value(item), kind)
    if i.const != 0 and not p.within(a, i) and i.length != (a.var, 0):
        raise Left(f"{name} at a place that may be past the end")
    regrown(p, a, a.least + 1, item.plain)
    return [f"{a.text}.insert({i.text}, {item.text})"]


# ---------------------------------------------------------------------------------------------- comments


class Comment:
    """A comment: the lines it starts and ends on, its text by line, whether it has its line to itself, and the line of the
    innermost brace open around it."""

    def __init__(self, line, last, text, alone, inside):
        self.line, self.last, self.alone, self.inside = line, last, alone, inside
        rows = text.expandtabs(4).split("\n")
        while len(rows) > 1 and not rows[0].strip():
            rows.pop(0)
        while len(rows) > 1 and not rows[-1].strip():
            rows.pop()
        self.rows = ["#" + (x if x[:1] in (" ", "\t", "") else " " + x).rstrip() for x in rows]


def scanned(text):
    """(comments, [(line, closing line)] of the braces) of a script."""
    comments, braces, stack = [], [], []
    line, alone = 1, True
    token = re.compile(r'(\n)|("(?:\\.|[^"\\])*"?)|//([^\n]*)|/\*(.*?)(?:\*/|\Z)|([{}])|[ \t\r]|.', re.S)
    for m in token.finditer(text):
        newline, string, short, long, brace = m.groups()
        if newline:
            line, alone = line + 1, True
            continue
        if short is not None or long is not None:
            last = line + m[0].count("\n")
            body = short if long is None else re.sub(r"(?m)^[ \t]*\*+(?= |$)", "", long)
            comments.append(Comment(line, last, body, alone, stack[-1][0] if stack else 0))
            line = last
            continue
        line += m[0].count("\n")
        if brace == "{":
            stack.append([line, line])
            braces.append(stack[-1])
        elif brace and stack:
            stack.pop()[1] = line
        alone = alone and m[0].isspace()
    return comments, braces


# ---------------------------------------------------------------------------------------------- a file


class File:
    """A script being translated."""

    def __init__(self, text, others=None):
        self.tree = _lila.maya.mel_parse(text)
        self.others = others or {}
        self.rows = text.split("\n")
        self.comments, self.braces = scanned(text)
        self.builtins = set(_lila.maya.mel_builtins())
        self.procs, self.left = {}, {}
        for n in self.tree:
            if n["kind"] == "proc":
                name = n["name"]
                if name in self.procs:
                    self.left[name] = n["line"], "it is defined twice"
                elif keyword.iskeyword(name) or name in USED:
                    self.left[name] = n["line"], "its name means something else in Python"
                self.procs[name] = n
        self.script = [n for n in self.tree if n["kind"] != "proc"]
        texts = {n["value"] for n in walk(self.tree) if n["kind"] == "literal" and n["type"] == "string"}
        self.ascii = all(x.isascii() for x in texts)
        self.spelled = self.flag_text()
        self.globals = {i["name"] for p in self.procs.values() for n in walk(p["body"]) if n["kind"] == "declare" and n["onlyNew"] for i in n["items"]}
        for m in re.finditer(r"\bglobal\s+(?:string|int|float|vector|matrix)\b([^;]*)", text):
            self.globals.update(re.findall(r"\$(\w+)", re.sub(r"=[^,]*", "", m[1])))
        # {proc: the places of the arrays it changes}, settled by going round until nothing is added.
        self.changed = {name: set() for name in self.procs}
        while True:
            found = {name: {i for i, a in enumerate(p["params"]) if is_array(a["type"]) and a["name"] in changes(p["body"], self.changed)}
                     for name, p in self.procs.items()}
            if found == self.changed:
                break
            self.changed = found
        self.callbacks = 0
        self.defined = set()

    def flag_text(self):
        """Quoted text that reads like a flag and is kept in a variable or put together, rather than given to a command."""
        out, given = set(), set()
        for n in walk(self.tree):
            if n["kind"] == "call":
                given |= {id(a["value"]) for a in n["args"]}
            elif n["kind"] == "literal" and n["type"] == "string" and id(n) not in given and re.fullmatch(r"-[A-Za-z]\w*", n["value"]):
                out.add(n["value"])
        return out

    # -- questions about a whole proc

    def region(self, body):
        """The statements a variable of the body can be seen from."""
        return body.node["body"] if body.node else self.script

    def read_elsewhere(self, body, name, loop):
        """Whether a loop's counter is read outside the loops that set it first."""

        def sets(node):
            first = [x["value"] for x in node["init"] if x["kind"] == "assign" and not x["op"] and x["to"].get("name") == name]
            first += [i["value"] for i in (node["declare"] or {"items": []})["items"] if i["name"] == name and i["value"]]
            return bool(first) and not reads(first[0])

        def reads(node):
            if isinstance(node, list):
                return any(reads(x) for x in node)
            if not isinstance(node, dict) or node is loop:
                return False
            kind = node.get("kind")
            if kind == "var":
                return node["name"] == name
            # One around the loop counts on from where it leaves the variable.
            if kind == "for" and sets(node) and not any(n is loop for n in walk(node)):
                return False
            if kind == "assign" and not node["op"] and node["to"]["kind"] == "var":
                return reads(node["value"])
            return any(reads(v) for v in node.values())

        return reads(self.region(body))

    def only_counts(self, body, name):
        """Whether a variable is only the counter of loops that set it, so it needs no first value."""

        def outside(node):
            if isinstance(node, list):
                return any(outside(x) for x in node)
            if not isinstance(node, dict):
                return False
            if node.get("kind") == "for" and any(x["kind"] == "assign" and x["to"].get("name") == name for x in node["init"]):
                return False
            return node.get("kind") == "var" and node["name"] == name or any(outside(v) for v in node.values())

        region = self.region(body)
        return any(n["kind"] == "var" and n["name"] == name for n in walk(region)) and not outside(region) and not self.read_elsewhere(body, name, None)

    def is_switch(self, body, name):
        """Whether every value an int variable gets is 0 or 1."""
        if body.node is None or any(p["name"] == name for p in body.node["params"]):
            return False
        for n in walk(body.node["body"]):
            values = []
            if n["kind"] == "assign" and root(n["to"]) == name:
                values = [n["value"] if not n["op"] else {"kind": "none"}]
            elif n["kind"] == "step" and root(n["of"]) == name or n["kind"] == "forIn" and n["var"]["name"] == name:
                return False
            elif n["kind"] == "declare":
                values = [i["value"] for i in n["items"] if i["name"] == name and i["value"]]
            if not all(self.gives_switch(body, v) for v in values):
                return False
        return True

    def gives_switch(self, body, x):
        kind = x["kind"]
        if kind == "literal":
            return x["type"] == "int" and x["value"] in (0, 1)
        if kind == "ternary":
            return self.gives_switch(body, x["yes"]) and self.gives_switch(body, x["no"])
        if kind != "call":
            return kind in ("not", "logical", "catch") or kind == "binary" and x["op"] in OPPOSITE
        name = x["name"]
        if name in self.procs or name in self.builtins:
            return name not in self.procs and name in ("startsWith", "endsWith", "stringArrayContains", "intArrayContains", "exists")
        table = flags_of(name) or {}
        given = [a["text"][1:] for a in x["args"] if a["as"] == "flag"]
        flags = [table[f].name for f in given if f in table]
        return body.returns(name, "query" if {"q", "query"} & set(given) else "create", flags, table, []) == BOOL

    # -- comments

    def comment_from(self, line):
        """The place of the first comment at or after a line."""
        return next((i for i, c in enumerate(self.comments) if c.line >= line), len(self.comments))

    def comments_before(self, body, line):
        """The comments above a line that aren't written yet, and the blank line above it."""
        if isinstance(body, Callback):
            return []
        out = []
        while body.comment < len(self.comments) and self.comments[body.comment].line < line:
            c = self.comments[body.comment]
            out += self.gap(c.line) + c.rows
            body.comment += 1
        return out + self.gap(line)

    def gap(self, line):
        """A blank line where the script has one, unless it only opens a block."""
        if line < 2 or line > len(self.rows) or self.rows[line - 2].strip():
            return []
        above = next((x for x in reversed(self.rows[: line - 2]) if x.strip()), "{")
        return [] if above.rstrip().endswith("{") else [""]

    def comment_beside(self, body, line):
        """The comment after a statement on its line."""
        if isinstance(body, Callback) or body.comment >= len(self.comments):
            return ""
        c = self.comments[body.comment]
        if c.line != line or c.alone or c.last != line:
            return ""
        body.comment += 1
        return c.rows[0] if c.rows != ["#"] else ""

    def comments_within(self, body, nodes, line):
        """The comments between a block's last statement and its closing brace."""
        out = []
        if isinstance(body, Callback) or not nodes:
            return out
        last = max(n["line"] for n in walk(nodes))
        while body.comment < len(self.comments):
            c = self.comments[body.comment]
            if c.line < last or not c.alone or not line <= c.inside <= nodes[0]["line"]:
                break
            out += c.rows
            body.comment += 1
        return out

    def end_of(self, proc):
        """The line a proc's closing brace is on."""
        return next((b for a, b in self.braces if a >= proc["line"]), proc["line"])

    # -- translating

    def function(self, proc):
        """The lines of a proc."""
        for p in proc["params"]:
            if p["type"].removesuffix("[]") not in EMPTY and p["type"] != "vector":
                raise Left(f"it takes a {p['type']}", proc["line"])
        if proc["returns"].removesuffix("[]") not in EMPTY and proc["returns"] not in ("", "vector"):
            raise Left(f"it returns a {proc['returns']}", proc["line"])
        body = Body(self, proc)
        for p in proc["params"]:
            body.state.assigned.add(body.declare(p["name"], p["type"], param=True))
        head = f"def {proc['name']}({', '.join(v.py for v in body.scopes[0].values())}):"
        # The proc's own variables are in its block, apart from the parameters.
        body.scopes.append({})
        body.comment = self.comment_from(proc["line"])
        beside = self.comment_beside(body, proc["line"])
        lines = body.statements(proc["body"])
        last = self.end_of(proc)
        while body.comment < len(self.comments) and self.comments[body.comment].line <= last:
            lines += self.comments[body.comment].rows
            body.comment += 1
        while lines and not lines[0]:
            lines.pop(0)
        if proc["returns"] and not body.state.dead:
            lines.append(f"return {default(proc['returns'])}")
        if all(not x or x.startswith("#") for x in lines):
            lines.append("pass")
        return [f"{head}  {beside}" if beside else head, *indented(lines)]

    def translate(self):
        """(source, report). A proc that stays takes its callers with it, so it goes round until no more do."""
        while True:
            before, done, self.callbacks = len(self.left), {}, 0
            for name, proc in self.procs.items():
                if name not in self.left:
                    try:
                        done[name] = self.function(proc)
                    except Left as e:
                        self.left[name] = e.line or proc["line"], e.reason
            if len(self.left) == before:
                break
        chunks, why = self.chunks(done)
        left = [(line, name, reason) for name, (line, reason) in self.left.items()] + ([why] if why else [])
        report = {"procs": [n for n in self.procs if n in done], "left": sorted(left), "error": None}
        return assembled(chunks, self.others) if done or self.script and not why else "", report

    def chunks(self, done):
        """([(what, lines)] in the script's order, why the statements outside procs stay or None)."""
        out, why, body = [], None, Script(self)
        for n in self.tree:
            if n["kind"] != "proc":
                try:
                    out.append(("script", body.statement(n)))
                except Left as e:
                    why = e.line or n["line"], "", e.reason
                    break
                continue
            self.defined.add(n["name"])
            body.comment = self.comment_from(self.end_of(n) + 1)
        if not why:
            # Again with the comments above procs, now that the statements are known to go.
            return self.in_order(done, True), None
        return self.in_order(done, False), why

    def in_order(self, done, script):
        out, body = [], Script(self)
        self.defined, self.callbacks = set(), 0
        for n in self.tree:
            if n["kind"] != "proc":
                if script:
                    out.append(("script", body.statement(n)))
                continue
            name, above = n["name"], []
            while body.comment < len(self.comments) and self.comments[body.comment].line < n["line"]:
                above.append(self.comments[body.comment])
                body.comment += 1
            touching, line = [], n["line"]
            while above and above[-1].last >= line - 1:
                touching.insert(0, above.pop())
                line = touching[0].line
            out.append(("comment", [row for c in above if script or not c.inside for row in c.rows]))
            if name in done:
                out.append(("def", [row for c in touching for row in c.rows] + done[name]))
            self.defined.add(name)
            body.comment = self.comment_from(self.end_of(n) + 1)
        rest = self.comments[body.comment:] if script else []
        together = bool(out) and out[-1][0] == "script"
        out.append(("script" if together else "comment", [row for c in rest for row in (self.gap(c.line) if together else []) + c.rows]))
        return out


def assembled(chunks, others=None):
    """The file: its imports, then the chunks with the blank lines Python code has. others: the procs other files define, by name."""
    lines, last = [], None
    for what, rows in chunks:
        if not any(rows):
            continue
        if lines and (what != "script" or last != "script"):
            while not lines[-1]:
                lines.pop()
            while not rows[0]:
                rows = rows[1:]
            lines += ["", ""] if "def" in (what, last) else [""]
        lines += rows
        last = what
    text = "\n".join(lines).strip("\n")
    uses = [m for m in ("OpenMaya", "cmds", "json", "math", "mel", "re", "utils") if re.search(rf"(?<![\w.]){m}\.", text)]
    own = [f"import {m}" for m in uses if m in ("json", "math", "re")]
    maya = [m for m in uses if m not in ("json", "math", "re")]
    head = own + [""] * bool(own and maya) + ([f"from maya import {', '.join(maya)}"] if maya else [])
    modules = {}
    for name, other in sorted((others or {}).items()):
        if re.search(rf"(?<![\w.]){name}\(", text):
            modules.setdefault(other["module"], []).append(name)
    if modules:
        head += [""] * bool(head) + [f"from {m} import {', '.join(names)}" for m, names in sorted(modules.items())]
    first = next((what for what, rows in chunks if any(rows)), "")
    return "\n".join(head + ["", ""][: 2 if first == "def" else 1] * bool(head) + [text]) + "\n"


def python_of(text, filename="", others=None):
    """(Python source, report) of a MEL script.

    others: global procs of other files whose functions it may import, {name: {"module", "params", "returns", "changed"}}.

    The report's keys:
      procs  the procs that became functions
      left   what stays in MEL, as (line, proc, reason); the proc is "" for the statements outside procs
      error  why the script couldn't be read, or None
    The source is "" when nothing could be translated.
    """
    from maya import cmds  # noqa: F401  (fills the command table)

    text = text.removeprefix("\ufeff").replace("\r\n", "\n").replace("\r", "\n")
    try:
        file = File(text, others)
    except RuntimeError as e:
        why = str(e).split("\n")[-1]
        return "", {"procs": [], "left": [], "error": f"{filename}: {why}" if filename else why}
    return file.translate()
