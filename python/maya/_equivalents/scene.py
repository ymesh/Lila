"""Nodes, attributes, hierarchy and selection."""

import ast
import json
import os
import re

from maya._registry import equivalent, gives, harmless
from maya._translate.facts import Items, Lit, Name, Num, Plug, Seq, Str, is_number, is_text, sites
from maya._translate.rewrite import a_kind, lila

with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "attributes.json"), encoding="utf-8") as _f:
    ATTRIBUTES = json.load(_f)
LISTED = set(ATTRIBUTES.pop("ls"))
ANYWHERE = ATTRIBUTES.pop("anywhere")

# Types the layer and Lila call by the same name, whose objects are one plain node in both.
NODES = {t for t in ATTRIBUTES if t not in ("shaped", "network")}
DAG = {"transform", "joint", "shaped"}
# Every kind of thing a command can name.
OBJECTS = {"node", "shape", "constraint", *NODES, "shaped"}
ANYTHING = OBJECTS | {"component", "plug"}
SHAPES = {"mesh", "nurbsCurve", "nurbsSurface", "camera", "locator", "imagePlane", "lattice", "light", "pointLight", "spotLight", "areaLight",
          "directionalLight", "ambientLight", "shape", "geometryShape", "deformableShape", "controlPoint", "surfaceShape", "curveShape"}

VECTOR = Items([Num(), Num(), Num()])


def of_type(kind):
    """The objects ls -type lists for a Maya type."""
    if kind == "joint" or kind in NODES - DAG:
        return {kind}
    if kind in SHAPES:
        return {"shape"}
    if kind == "transform":
        return {"transform", "joint", "shaped", "constraint", "node"}
    return OBJECTS


def types_named(wanted, command):
    """What an object can be when nodeType or objectType gives one of these types, and when it gives another."""
    # nodeType looks past a plug's attribute. A component is its object's, and only what has a shape has any.
    is_one = {"plug"} if command == "nodeType" else set()
    if not all(t in NODES - {"transform"} for t in wanted):
        is_one.add("component")
    for t in wanted:
        is_one |= {"transform", "shaped"} if t == "transform" else {t} if t in NODES else {"shape"} if t in SHAPES else {"node", "constraint", "shape"}
    # Only these say all there is to say about a type: "shape" and "node" stand for many.
    ruled_out = {"transform", "shaped"} if "transform" in wanted else set()
    ruled_out |= {t for t in wanted if t in NODES}
    return is_one, ANYTHING - ruled_out


def object_types(c, flag="type"):
    if not c.has(flag):
        return None
    fact = c.fact(flag)
    texts = [fact] if isinstance(fact, Lit) else list(fact.items) if isinstance(fact, Items) else [None]
    if not texts or not all(isinstance(t, Lit) and t.strings() for t in texts):
        return OBJECTS
    return set().union(*(of_type(v) for t in texts for v in t.all()))


def plain_name(c, flag="name"):
    """A name both keep as it is written. Maya's turns what a name can't hold into _, and numbers a #, where Lila's refuses."""
    both_allow(c, c.fact(flag))


# Nodes every Maya scene has, which a name means there once nothing else has it.
DEFAULTS = {"persp", "top", "front", "side", "time1", "lambert1", "standardSurface1", "particleCloud1", "initialShadingGroup", "initialParticleSE", "defaultLayer",
            "layerManager", "defaultRenderLayer", "renderLayerManager", "lightLinker1", "renderPartition", "sequenceManager1"}


def both_allow(c, fact):
    c.needs(isinstance(fact, Lit) and all(isinstance(v, str) and re.fullmatch(r"[A-Za-z_]\w*", v, re.ASCII) for v in fact.all()),
            "the name may hold what Lila's names can't")
    c.needs(not any(re.search(r"Shape\d*$", v) for v in fact.all()), "a shape may have that name in Maya")
    c.needs(not any(v in DEFAULTS or v.startswith("default") for v in fact.all()), "every Maya scene has a node of that name")


# ------------------------------------------------------------------------------------------------ attributes


def any_plug(fact):
    """The shape of an attribute that reads the same on every object but a shape, when the object isn't one. None otherwise."""
    if not isinstance(fact, Plug) or "shape" in fact.types or not fact.attrs:
        return None
    shapes = {ANYWHERE.get(a) for a in fact.attrs}
    return shapes.pop() if len(shapes) == 1 else None


WORLD = {"worldMatrix[0]", "wm[0]"}


def world_matrix(fact):
    """Whether a plug is the world matrix as Maya numbers it. Lila's isn't an array."""
    return isinstance(fact, Plug) and fact.types <= DAG and fact.attrs is not None and len(fact.attrs) == 1 and fact.attrs <= WORLD


def plug(c, at, what):
    """The shape of the attribute an argument names. Leaves the call unless both read it ("get"), set it ("set") or connect into it
    ("into") alike on every object it may be."""
    fact = c.fact(at)
    if what == "get" and world_matrix(fact):
        c.there(fact)
        return "list"
    if what == "get" and any_plug(fact):
        c.there(fact)
        return any_plug(fact)
    if not isinstance(fact, Plug):
        c.needs(not isinstance(fact, Lit), "a name written out can also be a shape's")
        c.needs(False, "what the object is isn't known")
    c.there(fact)
    other = sorted(fact.types - set(ATTRIBUTES))
    c.needs(not other, f"the object may be {a_kind(other)}" if other else "")
    c.needs(fact.attrs is not None, "which attribute it is isn't known")
    shapes = set()
    for t in fact.types:
        for a in fact.attrs:
            table, name = ATTRIBUTES[t], element(a)
            shape = table["get"].get(name) if what == "get" else table["into"].get(name)
            if what == "set":
                shape = "whole" if name in table["whole"] else table["get"].get(name, shape) if name in table["set"] else None
            c.needs(shape, f"attribute '{a}' isn't the same in Lila")
            shapes.add(shape)
    if shapes == {"scalar", "whole"}:
        return "whole"
    c.needs(len(shapes) == 1, "the attributes hold different kinds of values")
    return shapes.pop()


def element(a):
    """An attribute as the table has it: every element of an array is the same one."""
    return re.sub(r"\[\d+\]", "[]", a)


def parts(fact):
    """The attributes a plug may be, each as (whole attribute, which part of it). An array element is whole by itself."""
    return {(a, None) if "[" in a else tuple(ATTRIBUTES[t]["part"][a]) for t in fact.types for a in fact.attrs}


def has_parts(fact):
    """Whether the table can say which attributes a plug may be."""
    return fact.attrs is not None and fact.types <= set(ATTRIBUTES) and all("[" in a or a in ATTRIBUTES[t]["part"] for t in fact.types for a in fact.attrs)


def overlaps(a, b):
    whole = "*" in (a[0], b[0]) or a[0] == b[0] or a[0].partition("[")[0] == b[0] or b[0].partition("[")[0] == a[0] or a[0].startswith(b[0] + ".") or b[0].startswith(a[0] + ".")
    return whole and (a[1] is None or b[1] is None or a[1] == b[1])


# What is kept of an object beside its driven and locked attributes: it feeds something, holds something, or is deleted.
MARKS = {"out", "child", "gone"}


def fills(c, *at):
    """What parenting does: each argument or flag named by at gets a child. An unknown one may be any object."""
    out = []
    for place in at:
        if isinstance(place, str) and not c.has(place):
            continue
        fact = c.fact(place)
        out.append((fact.site if isinstance(fact, Name) else None, "child"))
    return out


def untouched(c, at):
    """Leaves the call unless nothing can be driving the attribute or have locked it. On one that is driven or locked, the two
    setAttr differ in what they refuse."""
    fact = c.fact(at)
    c.needs(fact.site in c.made, "something may drive or lock the attribute")
    done = c.made[fact.site]
    c.needs(not any(overlaps(p, d) for p in parts(fact) for d in done - MARKS), "something may drive or lock the attribute")


def _sets(c):
    """What setAttr does: locks count as touching, for a name not followed on every object."""
    if not set(c.flags) & {"lock", "keyable", "channelBox"}:
        return ()
    fact = c.fact(0)
    if not isinstance(fact, Plug) or fact.site is None:
        return None
    return [(fact.site, p) for p in (parts(fact) if has_parts(fact) else [("*", None)])]


def _connects(c):
    source, target = c.fact(0), c.fact(1)
    if not isinstance(target, Plug) or target.site is None:
        return None
    return [(source.site if isinstance(source, Plug) else None, "out"), *((target.site, p) for p in (parts(target) if has_parts(target) else [("*", None)]))]


def _value_of(c):
    if c.flags:
        return Num() if set(c.flags) <= {"lock", "keyable", "channelBox", "settable", "size"} else Str() if set(c.flags) == {"type"} else None
    shape = plug(c, 0, "get")
    return Num() if shape == "scalar" else Items([VECTOR]) if shape == "vector" else Seq(Num())


@equivalent("getAttr", returns=_value_of, does=harmless)
def get_attr(c):
    c.only("lock")
    c.needs(len(c.args) == 1, "it reads several attributes")
    shape = plug(c, 0, "get")
    if c.has("lock"):
        c.needs(c.on("lock") and "shape" not in c.fact(0).types and c.fact(0).types <= set(ATTRIBUTES), "the object may be something else")
        c.needs(not world_matrix(c.fact(0)), "Lila's world matrix isn't an array")
        return c.same()
    if world_matrix(c.fact(0)):
        c.ends(0, next(iter(c.fact(0).attrs)), "worldMatrix")
        return c.same()
    if shape != "vector":
        return c.same()
    # Maya gives a list holding one tuple, Lila the list itself.
    first = c.index(0)
    if first is not None:
        return c.becomes(f"tuple({lila('getAttr')}({c.arg(0)}))", over=first)
    return c.becomes(f"[tuple({lila('getAttr')}({c.arg(0)}))]")


@equivalent("setAttr", returns=lambda c: Lit(None), does=_sets)
def set_attr(c):
    c.only("lock", "type")
    shape = plug(c, 0, "set")
    values = c.args[1:]
    if c.has("lock"):
        c.needs(is_number(c.fact("lock")), "the value of 'lock' isn't known")
    if c.has("type"):
        c.needs(c.literal("type") in ("double3", "float3") and shape == "vector" and values, f"type '{c.literal('type')}'")
    if not values:
        c.needs(c.has("lock"), "it sets nothing")
        c.needs(shape in ("scalar", "whole"), "it locks a whole vector")
    elif shape in ("scalar", "whole"):
        fact = c.fact(1)
        c.needs(len(values) == 1 and is_number(fact), "what it sets may not be a number")
        if shape == "whole":
            below = min(ATTRIBUTES[t]["whole"].get(a, 64) for t in c.fact(0).types for a in c.fact(0).attrs)
            c.needs(isinstance(fact, Lit) and all(isinstance(v, int) and 0 <= v < below for v in fact.all()), "Lila takes fewer values for it")
    else:
        facts = [c.fact(i + 1) for i in range(len(values))]
        star = c.fact(1) if len(values) == 1 else None
        if len(values) == 1 and type(values[0]).__name__ == "Starred":
            star = c.analysis.of(values[0].value)
        numbers = isinstance(star, Items) and len(star.items) == 3 and all(is_number(i) for i in star.items)
        c.needs(numbers or len(values) == 3 and all(is_number(f) for f in facts), "what it sets may not be three numbers")
    if values:
        untouched(c, 0)
    return c.same(drop=("type",))


@equivalent("connectAttr", returns=lambda c: Str(), does=_connects)
def connect_attr(c):
    c.only("force")
    c.needs(c.unused, "the text it gives back is used")
    c.needs(len(c.args) == 2, "it doesn't name two attributes")
    c.needs(plug(c, 0, "get") == plug(c, 1, "into"), "the attributes hold different kinds of values")
    if c.has("force"):
        c.needs(is_number(c.fact("force")), "the value of 'force' isn't known")
    source, target = c.fact(0), c.fact(1)
    untouched(c, 1)
    # Lila refuses a connection that closes a loop, which Maya allows. One through the hierarchy counts too.
    c.needs(not c.made[target.site] & MARKS, "it may close a loop")
    c.needs(source.site not in (None, target.site) or not source.types & target.types, "it may connect an object to itself")
    if world_matrix(source):
        c.ends(0, next(iter(source.attrs)), "worldMatrix")
    return c.same()


# ------------------------------------------------------------------------------------------------ nodes


def _created(c):
    kind = c.literal_arg(0)
    return Name(kind, site=c.site) if kind in NODES else Name("shape") if kind in SHAPES else Name("node")


@equivalent("createNode", returns=_created, does=lambda c: fills(c, "parent"))
def create_node(c):
    c.only("name", "parent", "skipSelect")
    kind = c.literal_arg(0)
    c.needs(kind in NODES, f"node type '{kind}'")
    # Maya numbers one whose name an object anywhere in the hierarchy has, and selects it.
    c.needs(kind in DAG, "Lila names a node outside the hierarchy differently when an object has its name")
    c.needs(c.has("name"), "Lila names a node differently when none is given")
    plain_name(c)
    if c.has("parent"):
        c.types("parent", DAG)
    return c.same()


@equivalent("objExists", returns=lambda c: Num(), does=harmless)
def obj_exists(c):
    c.types(0, NODES | {"shaped"})
    c.only()
    c.needs(len(c.args) == 1, "it asks about several things")
    return c.same()


@gives("nodeType", does=harmless, note="Lila refuses a name two objects share")
def _node_type(c):
    return Str() if not c.flags else Seq(Str())


@equivalent("objectType", returns=lambda c: Str() if not c.flags else Num(), does=harmless)
def object_type(c):
    c.only("isType")
    c.types(0, NODES)
    if c.has("isType"):
        c.needs(is_text(c.fact("isType")), "the type isn't known")
        return c.becomes(f"({lila('nodeType')}({c.arg(0)}) == {c.flag('isType')})")
    return c.same("nodeType")


def _deletes(c):
    """Every object made here that it names. Their names may go to other ones after."""
    return [] if c.flags else [(site, "gone") for i in range(len(c.args)) for site in sites(c.fact(i))]


@equivalent("delete", returns=lambda c: Lit(None), does=_deletes)
def delete(c):
    c.only()
    c.needs(len(c.args) == 1, "it deletes what is selected" if not c.args else "it deletes several things")
    if c.types(0, NODES | {"shaped"}) & DAG:
        # Maya takes the constraints on it and below it along. Lila leaves them.
        site = c.fact(0).site
        c.needs(site in c.made and "child" not in c.made[site],
                "Lila leaves the constraints of what it deletes")
    c.needs("out" not in c.made.get(c.fact(0).site, ()), "what it drives may be left with another value")
    return c.same()


@gives("rename", does=harmless, note="Lila gives another name when an object or a shape already has it")
def _renamed(c):
    return c.fact(0) if isinstance(c.fact(0), Name) and len(c.args) == 2 else Name(*OBJECTS)


@equivalent("group", returns=lambda c: Name("transform", site=c.site), does=lambda c: fills(c, "parent"))
def group(c):
    c.only("empty", "name", "parent", "world")
    c.needs(c.on("empty"), "Maya puts the group's pivot at the middle of what it holds")
    c.needs(not c.args, "it groups objects")
    c.needs(c.has("name"), "Lila names a group differently when no name is given")
    plain_name(c)
    if c.has("parent"):
        c.types("parent", DAG)
    if c.has("world"):
        c.needs(not c.has("parent") and is_number(c.fact("world")), "both a parent and the world")
    return c.same(drop=("world",))


@equivalent("spaceLocator", returns=lambda c: Items([Name("shaped", site=c.site)]) if c.mode == "create" else None, does=harmless)
def space_locator(c):
    c.only("name")
    c.needs(c.mode == "create", f"{c.mode} mode")
    c.needs(c.has("name"), "Lila names a locator differently when no name is given")
    plain_name(c)
    made = f"{lila('spaceLocator')}(name={c.flag('name')})"
    return c.becomes(made, over=c.index(0)) if c.index(0) is not None else c.becomes(made if c.unused else f"[{made}]")


# ------------------------------------------------------------------------------------------------ lists


def _listed(c):
    if c.has("uuid"):
        return Seq(Str())
    if c.has("showType"):
        return Seq(None)
    types = object_types(c)
    if types is None:
        types = {"shape"} if c.has("shapes") or c.has("cameras") or c.has("lights") else {"transform", "joint", "shaped", "constraint", "node"} if c.has(
            "transforms") else OBJECTS if not c.args and not c.has("selection") and not c.has("orderedSelection") and not c.has("hilite") \
            else ANYTHING if c.args else OBJECTS | {"component"}
    return Seq(Name(*types))


@equivalent("ls", returns=_listed, does=harmless)
def ls(c):
    c.only("type", "selection", "long", "shortNames")
    c.needs(not c.args, "a name can also be a shape's" if c.args else "")
    c.needs(c.has("type"), "shapes and components may be in it")
    kind = c.literal("type")
    c.needs(kind in LISTED, f"type '{kind}' lists other things in Maya")
    if c.has("selection"):
        c.needs(is_number(c.fact("selection")), "the value of 'selection' isn't known")
    c.on("shortNames")
    # Lila tells a node outside the hierarchy from an object of the same name by its path, which Maya never gives one.
    c.needs(kind == "joint", "Lila may give a path for a node outside the hierarchy")
    if not c.on("long"):
        return c.same(drop=("long", "shortNames"))
    chosen = f"selection={c.flag('selection')}, " if c.has("selection") else ""
    return c.becomes(f"[{lila('node')}(n).full_path for n in {lila('ls')}({chosen}type={c.flag('type')})]")


def _relatives(c):
    if c.has("shapes"):
        return Seq(Name("shape"), True)
    if c.has("parent"):
        return Seq(Name("transform", "joint", "shaped", "node"), True)
    return Seq(Name(*(object_types(c) or OBJECTS)), True)


gives("listRelatives", does=harmless)(_relatives)


@gives("listConnections", does=harmless)
def _connections(c):
    if c.has("plugs") and not c.has("connections"):
        return Seq(Plug(OBJECTS, None), True)
    return Seq(Name(*(object_types(c) or OBJECTS)), True) if not c.has("connections") and not c.has("plugs") else Seq(None, True)


# ------------------------------------------------------------------------------------------------ what other commands give back


def _copies(c):
    kinds = c.fact(0)
    if c.has("returnRootsOnly") or c.has("parentOnly"):
        return Seq(kinds if isinstance(kinds, Name) and "shape" not in kinds.types else Name(*OBJECTS))
    return Seq(Name(*OBJECTS))


@equivalent("parent", returns=lambda c: Seq(Name(*OBJECTS)), does=lambda c: () if c.has("world") or not c.args else fills(c, len(c.args) - 1))
def parent(c):
    c.only("world", "relative", "absolute")
    c.needs(c.unused, "Maya leaves what was already there out of the list it gives back")
    if c.has("world"):
        c.needs(c.on("world") and c.args, "it parents what is selected")
    else:
        c.needs(len(c.args) > 1, "it parents what is selected")
    for flag in ("relative", "absolute"):
        if c.has(flag):
            c.needs(is_number(c.fact(flag)), f"the value of '{flag}' isn't known")
    # Keeping its place, a joint takes the change into its joint orient in Maya and into its rotate in Lila.
    moved = DAG if c.on("relative") else DAG - {"joint"}
    for i in range(len(c.args)):
        fact = c.fact(i)
        child = i < len(c.args) - (not c.has("world"))
        if isinstance(fact, Items) and fact.items and child:
            c.needs(all(isinstance(f, Name) and f.types <= moved for f in fact.items), "one of the objects may be a shape or a joint")
        else:
            c.types(i, moved if child else DAG)
    return c.same(drop=("absolute",))


@gives("joint")
def _joint(c):
    return Name("joint") if c.mode == "create" else None


@gives("curve", does=harmless)
def _curve(c):
    return Name("shaped", site=c.site) if c.mode == "create" else None


@gives("polyCube", "polySphere", "polyCylinder", "polyPlane", "polyCone", "polyTorus", "polyPipe", "circle", does=harmless)
def _shaped(c):
    if c.mode != "create":
        return None
    if c.has("constructionHistory"):
        fact = c.fact("constructionHistory")
        if not (isinstance(fact, Lit) and len(fact.values) == 1):
            return Seq(Name("shaped", "node"))
        if not fact.all()[0]:
            return Items([Name("shaped", site=c.site)])
    return Items([Name("shaped", site=c.site), Name("node")])


@gives("parentConstraint", "pointConstraint", "orientConstraint", "aimConstraint", "scaleConstraint", "poleVectorConstraint")
def _constraint(c):
    return Items([Name("constraint")]) if c.mode == "create" else None


@gives("skinCluster", "blendShape", "deltaMush")
def _deformer(c):
    return Seq(Name("node")) if c.mode == "create" else None


@gives("shadingNode", does=harmless)
def _node(c):
    return _created(c)


@gives("listHistory", does=harmless)
def _history(c):
    return Seq(Name(*OBJECTS), True)


@gives("listAttr", does=harmless)
def _attributes(c):
    return Seq(Str(), True)


@gives("attributeQuery", does=harmless)
def _query(c):
    asks = set(c.flags) - {"node", "type", "typeExact"}
    plain = {"exists", "keyable", "hidden", "minExists", "maxExists", "softMinExists", "softMaxExists", "rangeExists", "message", "multi", "enum", "connectable",
             "readable", "writable", "storable", "channelBox", "usedAsColor"}
    return Num() if asks and asks <= plain else Str() if asks and asks <= {"longName", "shortName", "niceName", "attributeType"} else None


def _placed(c):
    if c.mode != "query":
        return Lit(None)
    asks = set(c.flags) - {"worldSpace", "objectSpace", "absolute"}
    if len(asks) == 1 and asks <= {"translation", "rotation", "scale", "rotatePivot", "scalePivot", "rotateAxis", "euler"}:
        # A range of points gives every point's position.
        fact = c.fact(0)
        return VECTOR if isinstance(fact, Name) and "component" not in fact.types else Seq(Num())
    return Seq(Num()) if asks <= {"matrix", "boundingBox", "pivots"} else None


LOCAL = {"translation": "translate", "rotation": "rotate", "scale": "scale"}


@equivalent("xform", returns=_placed, does=harmless)
def xform(c):
    """Local values and matrices. In world space Maya measures a translation from the pivots, and Lila from the origin."""
    c.only("translation", "rotation", "scale", "matrix", "worldSpace", "objectSpace")
    c.needs(len(c.args) == 1, "it takes what is selected" if not c.args else "it moves several objects")
    c.types(0, DAG)
    asks = set(c.flags) - {"worldSpace", "objectSpace"}
    world = c.on("worldSpace")
    c.on("objectSpace")
    c.needs(len(asks) == 1, "it asks for several things at once")
    what = asks.pop()
    c.needs(not world or what == "matrix", f"Lila's {what} in world space isn't measured the same way")
    if c.mode == "query":
        c.needs(c.on(what), f"'{what}' is off")
        return c.same(drop=("objectSpace",), mode=True)
    c.needs(c.mode == "create", "edit mode")
    fact = c.fact(what)
    if what == "matrix":
        c.needs(isinstance(fact, Items) and len(fact.items) == 16 and all(is_number(i) for i in fact.items), "the matrix may not be 16 numbers")
        for name in LOCAL.values():
            free(c, 0, name)
        return c.same(drop=("objectSpace",))
    c.needs(isinstance(fact, Items) and len(fact.items) == 3 and all(is_number(i) for i in fact.items), "what it sets may not be three numbers")
    site = c.fact(0).site
    c.needs(site in c.made and not any(overlaps(d, (LOCAL[what], None)) for d in c.made[site] - MARKS), "something may drive or lock the attribute")
    return c.same(drop=("objectSpace",))


@equivalent("select", returns=lambda c: Lit(None), does=harmless)
def select(c):
    c.only("clear")
    c.needs(c.on("clear"), "Lila keeps selected vertices, edges and faces")
    c.needs(not c.args, "it clears, and names objects")
    return c.same()


@equivalent("addAttr", returns=lambda c: Lit(None) if c.mode != "query" else None, does=harmless)
def add_attr(c):
    c.only("longName", "attributeType", "dataType", "keyable", "defaultValue", "minValue", "maxValue", "enumName")
    c.needs(c.mode == "create", f"{c.mode} mode")
    c.needs(c.unused, "what it gives back is used")
    c.needs(len(c.args) == 1, "it adds to what is selected" if not c.args else "it adds to several objects")
    types = c.types(0, DAG - {"shaped"})
    name = c.literal("longName")
    c.needs(isinstance(name, str) and re.fullmatch(r"[A-Za-z_]\w*", name, re.ASCII), "no long name")
    # A name Lila's own attributes use goes by another one on the Maya side.
    c.needs(not any(name in ATTRIBUTES[t]["own"] for t in types), f"Lila's nodes have a '{name}' of their own")
    if c.has("dataType"):
        c.needs(c.literal("dataType") == "string" and set(c.flags) <= {"longName", "dataType", "keyable"}, f"type '{c.literal('dataType')}'")
    else:
        kind = c.literal("attributeType")
        c.needs(kind in ("double", "float", "long", "short", "bool", "enum", "doubleAngle", "doubleLinear"), f"type '{kind}'")
        c.needs(c.has("enumName") == (kind == "enum"), "an enum without its names")
        if kind == "enum":
            names = c.literal("enumName")
            c.needs(isinstance(names, str) and re.fullmatch(r"[^:=]+(:[^:=]+)*", names), "enum names with values")
    for flag in ("keyable", "defaultValue", "minValue", "maxValue"):
        if c.has(flag):
            c.needs(is_number(c.fact(flag)), f"the value of '{flag}' isn't known")
    return c.same()


@gives("pointPosition", does=harmless)
def _position(c):
    return VECTOR


@gives("exactWorldBoundingBox", does=harmless)
def _box(c):
    return Items([Num()] * 6)


@gives("namespace", does=harmless)
def _namespace(c):
    return Num() if c.has("exists") else Str() if c.mode == "create" else None


@gives("fileDialog2", does=harmless)
def _files(c):
    return Seq(Str(), True)


@gives("polyEvaluate", does=harmless)
def _counts(c):
    return Num() if len(c.flags) == 1 and set(c.flags) <= {"vertex", "edge", "face", "triangle", "uvcoord", "shell"} else None


def _keys(c):
    asks = set(c.flags) & {"keyframeCount", "valueChange", "timeChange", "floatChange", "eval"}
    return None if c.mode != "query" or len(asks) != 1 else Num() if asks == {"keyframeCount"} else Seq(Num(), True)


# ------------------------------------------------------------------------------------------------ copies, moves, keys, sets

CHANNELS = {f"{v}{a}" for v in ("translate", "rotate", "scale") for a in ("", "X", "Y", "Z")} | {f"{v}{a}" for v in "trs" for a in ("", "x", "y", "z")}


def attribute_of(c, at, name):
    """The text of an argument's attribute: n + ".rotate"."""
    node = c.args[at]
    text = c.src(node)
    return f'{text if isinstance(node, (ast.Name, ast.Attribute, ast.Call, ast.Subscript, ast.Constant)) else f"({text})"} + ".{name}"'


def free(c, at, name):
    """Leaves the call unless nothing can be driving or have locked a whole attribute of an argument's object."""
    site = c.fact(at).site
    c.needs(site in c.made and not any(overlaps(d, (name, None)) for d in c.made[site] - MARKS), "something may drive or lock the attribute")


@equivalent("duplicate", returns=_copies, does=harmless)
def duplicate(c):
    c.only("name", "returnRootsOnly")
    c.needs(len(c.args) == 1, "it copies what is selected" if not c.args else "it copies several objects")
    c.types(0, DAG)
    c.needs(c.fact(0).site in c.made, "the object may carry links or an id that Maya leaves out of a copy")
    c.needs(c.on("returnRootsOnly") or c.index(0) is not None or c.unused, "Maya lists what is under the copy too")
    if c.has("name"):
        plain_name(c)
    return c.same(drop=("returnRootsOnly",))


def _numbers(c):
    c.needs(len(c.args) == 4 and all(is_number(c.fact(i)) for i in range(3)), "it isn't three numbers and one object")
    c.types(3, DAG)
    return f"[{', '.join(c.arg(i) for i in range(3))}]"


@equivalent("move", "rotate", "scale", returns=lambda c: Lit(None), does=harmless)
def move(c):
    c.only("relative", "absolute")
    c.needs(c.mode == "create" and c.unused, f"{c.mode} mode")
    by = _numbers(c)
    name = {"move": "translate"}.get(c.name, c.name)
    free(c, 3, name)
    if c.on("relative"):
        c.needs(c.name != "rotate" and not c.on("absolute"), "Lila turns it about other axes")
        return c.becomes(f"{lila(c.name)}({c.arg(3)}, by={by})")
    c.on("absolute")
    c.needs(c.name != "move", "Maya moves the pivot to the position, and Lila the origin")
    return c.becomes(f"{lila('setAttr')}({attribute_of(c, 3, name)}, {by})")


@equivalent("hide", "showHidden", returns=lambda c: Lit(None), does=harmless)
def hide(c):
    c.only()
    c.needs(len(c.args) == 1, "it takes what is selected" if not c.args else "it takes several objects")
    c.types(0, DAG)
    free(c, 0, "visibility")
    return c.becomes(f"{lila('setAttr')}({attribute_of(c, 0, 'visibility')}, {c.name != 'hide'})")


def _channels(c):
    """Leaves the call unless it names one object, and channels every transform has."""
    c.needs(len(c.args) == 1, "it takes what is selected" if not c.args else "it takes several objects")
    c.types(0, DAG)
    if c.has("attribute"):
        fact = c.fact("attribute")
        texts = [fact] if isinstance(fact, Lit) else fact.items if isinstance(fact, Items) else []
        c.needs(texts and all(isinstance(t, Lit) and set(t.all()) <= CHANNELS for t in texts), "which attribute it is isn't known")


@equivalent("keyframe", returns=_keys, does=harmless)
def keyframe(c):
    c.needs(c.mode == "query", f"{c.mode} mode")
    c.only("keyframeCount", "attribute")
    c.needs(c.on("keyframeCount"), "it asks for nothing")
    _channels(c)
    return c.same(names={"keyframeCount": "keyCount"}, mode=True)


@equivalent("sets", returns=lambda c: Name("node") if c.mode == "create" and set(c.flags) <= {"name", "empty", "renderable", "noSurfaceShader"} else None, does=harmless)
def sets(c):
    c.only("name", "empty")
    c.needs(c.mode == "create", f"{c.mode} mode")
    c.needs(c.has("name"), "Lila names a set differently when no name is given")
    plain_name(c)
    # With members, Lila makes the set before it finds that one is missing.
    c.needs(c.on("empty") and not c.args, "a set with members is left half made in Lila when one is missing")
    return c.same("createSet")
