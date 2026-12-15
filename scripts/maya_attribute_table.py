"""Finds the attributes Maya Compatibility and Lila's own getAttr and setAttr treat alike, by trying each on a real node.

lilabatch -b scripts/maya_attribute_table.py [--check]
Writes python/maya/_equivalents/attributes.json, {Maya type: {"get", "set", "part"}}:
  get   {attribute: "scalar", "vector" or "list"}, what reading it gives
  set   the attributes both set alike
  whole {attribute: n} for the ones they set alike only from the whole numbers below n, enums mostly
  into  {attribute: shape} for the ones a connection goes into alike
  part  {attribute: [the whole attribute it is of, which part of it or null]}, for both its names
  own   every attribute name Lila's node type uses itself (transform and joint)
An element of an array is "input1D[]", whatever its index. "ls" has the types ls lists alike, and "anywhere" {attribute: shape} for the ones of a transform that read alike on whatever
a name turns out to be but a shape, a constraint or a component included, where both fail. With --check it only compares, and fails when the file is out of date.
"""

import json
import os
import sys

import _lila
from maya import cmds

from lila import ops

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(cmds.__file__))), "maya", "_equivalents", "attributes.json")
SHAPED = {"mesh": lambda: cmds.polyCube(name="thing")[0], "curve": lambda: cmds.circle(name="thing", constructionHistory=False)[0],
          "locator": lambda: cmds.spaceLocator(name="thing")[0], "camera": lambda: cmds.camera()[0]}
# Left out: quatSlerp and lerp, which are mayaQuatSlerp and mayaLerp in Lila, so the two name their types differently.
# Lila's parentMatrix takes the node's own offset parent matrix in, Maya's leaves it out.
DIFFERENT = {"parentMatrix", "pm", "parentInverseMatrix", "pim"}
TYPES = ("transform", "joint", "addDoubleLinear", "angleBetween", "blendColors", "blendMatrix", "blendTwoAttr", "blendWeighted", "clamp", "composeMatrix", "condition",
         "curveInfo", "decomposeMatrix", "distanceBetween", "eulerToQuat", "floatConstant", "floatMath", "fourByFourMatrix", "holdMatrix", "inverseMatrix",
         "multDoubleLinear", "multMatrix", "multiplyDivide", "pairBlend", "pickMatrix", "plusMinusAverage", "pointMatrixMult", "quatToEuler", "remapValue",
         "reverse", "setRange", "transposeMatrix", "unitConversion", "vectorProduct", "wtAddMatrix", "aimMatrix", "addMatrix", "passMatrix", "quatInvert", "closestPointOnMesh", "motionPath", "nearestPointOnCurve", "pointOnCurveInfo", "choice",
         "quatProd", "quatNormalize", "quatAdd", "quatSub", "quatNegate", "quatConjugate", "multiply", "sum", "subtract", "divide", "absolute",
         "normalize", "crossProduct", "columnFromMatrix", "rowFromMatrix", "negate", "floor", "ceil", "round",
         "truncate", "min", "max", "average", "power", "modulo", "clampRange", "length", "lessThan", "greaterThan", "and", "or", "not",
         "translationFromMatrix", "determinant", "multiplyPointByMatrix", "multiplyVectorByMatrix", "network")


def new(maker):
    cmds.file(new=True, force=True)
    return maker()


def tried(fn):
    try:
        return fn()
    except RuntimeError:
        return None


def dump(node):
    return {a: tried(lambda a=a: ops.getAttr(f"{node}.{a}")) for a in ops.listAttr(node)}


def names(node):
    out = []
    for a in cmds.listAttr(node) or []:
        if "." in a or cmds.attributeQuery(a, node=node, multi=True):
            continue
        out += [a, cmds.attributeQuery(a, node=node, shortName=True)]
    return [n for n in dict.fromkeys(out) if n and n not in DIFFERENT]


def same(maya, lila):
    if isinstance(maya, (bool, int, float)) and type(maya) is type(lila) and maya == lila:
        return "scalar"
    if isinstance(maya, list) and isinstance(lila, list):
        if len(maya) == 1 and isinstance(maya[0], tuple) and len(maya[0]) == 3 and list(maya[0]) == lila:
            return "vector"
        if maya == lila and maya:
            return "list"
    return None


def part(node, a):
    long = cmds.attributeQuery(a, node=node, longName=True)
    parent = cmds.attributeQuery(a, node=node, listParent=True)
    if not parent:
        return [long, None]
    return [parent[0], cmds.attributeQuery(parent[0], node=node, listChildren=True).index(long)]


def listed(types):
    """The types ls(type=) gives the same objects for, in a scene holding one of everything."""
    cmds.file(new=True, force=True)
    for maker in SHAPED.values():
        maker()
    cmds.parentConstraint(cmds.createNode("joint"), cmds.createNode("transform"), maintainOffset=True)
    cmds.setKeyframe(cmds.createNode("transform") + ".tx", value=1)
    cmds.skinCluster("joint1", "thing")
    every = []
    for t in cmds.allNodeTypes():
        if tried(lambda: cmds.createNode(t, skipSelect=True)):
            every.append(t)
    made = {t: cmds.ls(type=t) for t in types}
    return sorted(t for t in types if t in every and made[t] and made[t] == ops.ls(type=t) and cmds.nodeType(made[t][0]) == t == ops.nodeType(made[t][0]))


def anywhere(attributes):
    """The attributes of a transform that read the same, or fail the same, on one of every kind of thing a name can be. A shape is left
    out: one that is a node of its own in Lila has a transform's attributes there."""
    cmds.file(new=True, force=True)
    things = []
    for maker in SHAPED.values():
        things.append(maker())
    things += cmds.parentConstraint(cmds.createNode("joint"), cmds.createNode("transform", name="held"), maintainOffset=True)
    things += ["thing.vtx[0]", "thing.vtx[0:3]", "thing.f[1]", "thing.tx", "thing.notThere", "nothing", "held", "joint1"]
    for t in cmds.allNodeTypes():
        n = tried(lambda: cmds.createNode(t, skipSelect=True))
        things += [n] if n and tried(lambda: cmds.objectType(n, isAType="shape")) is False else []
    things += ["persp", "top", "front", "side", "time1", "lambert1", "initialShadingGroup", "defaultRenderGlobals", "defaultResolution", "hardwareRenderingGlobals", "layerManager", "defaultLayer"]

    def alike(a, kind):
        for n in things:
            maya, lila = tried(lambda: cmds.getAttr(f"{n}.{a}")), tried(lambda: ops.getAttr(f"{n}.{a}"))
            if not (maya is None and lila is None) and same(maya, lila) != kind:
                return False
        return True

    return {a: kind for a, kind in attributes.items() if alike(a, kind)}


SAMPLES = {"scalar": [(1,), (0,), (2,), (2.5,), (-3,), (True,)], "vector": [(1, 2, 3), (0.5, -1, 0)]}


SOURCES = {"scalar": "from.tx", "vector": "from.t", "list": "from.matrix"}


def elements(node):
    """The first element of each array attribute and of each child of a compound array, by its own name."""
    out = []
    for a in cmds.listAttr(node) or []:
        if cmds.attributeQuery(a.split(".")[-1], node=node, exists=True) and tried(lambda: cmds.attributeQuery(a, node=node, multi=True)):
            children = cmds.attributeQuery(a, node=node, listChildren=True) or []
            out += [f"{a}[0]"] if "." not in a else []
            out += [f"{a}[0].{c.split('.')[-1]}" for c in children] if "." not in a else []
        elif "." in a:
            out.append(a.replace(".", "[0].", 1))
    return list(dict.fromkeys(out))


def both_connect(maker, a, source):
    """Connects a transform's channel to an attribute through each, and gives both outcomes."""
    seen = []
    for module in (cmds, ops):
        node = new(maker)
        cmds.createNode("transform", name="from", skipSelect=True)
        error = False
        try:
            module.connectAttr(source, f"{node}.{a}")
        except RuntimeError:
            error = True
        seen.append((error, dump(node), ops.listConnections(node, plugs=True, connections=True, destination=False), cmds.ls()))
    return seen


def both_set(maker, a, value):
    """Sets an attribute through each on a node of its own: the last node, [(whether it failed, the node after)] and whether it changed."""
    seen, changed = [], False
    for module in (cmds, ops):
        node = new(maker)
        before, error = dump(node), False
        try:
            module.setAttr(f"{node}.{a}", *value)
        except RuntimeError:
            error = True
        seen.append((error, dump(node)))
        changed = changed or seen[-1][1] != before
    return node, seen, changed


def probe(maker):
    node = new(maker)
    get = {}
    for a in names(node):
        kind = same(tried(lambda: cmds.getAttr(f"{node}.{a}")), tried(lambda: ops.getAttr(f"{node}.{a}")))
        if kind:
            get[a] = kind
    put, parts = [], {a: part(node, a) for a in get}
    into = {}
    for a in [*get, *elements(node)]:
        for kind in [get[a]] if a in get else SOURCES:
            seen = both_connect(maker, a, SOURCES[kind])
            if seen[0] == seen[1] and not seen[0][0] and seen[0][2]:
                into[a.replace("[0]", "[]")] = kind
                break
    for a in elements(new(maker)):
        for kind, value in (("scalar", (2.5,)), ("vector", (1, 2, 3))):
            node, seen, changed = both_set(maker, a, value)
            if seen[0] == seen[1] and not seen[0][0] and changed and same(tried(lambda: cmds.getAttr(f"{node}.{a}")), tried(lambda: ops.getAttr(f"{node}.{a}"))) == kind:
                put.append(a.replace("[0]", "[]"))
                into.setdefault(a.replace("[0]", "[]"), kind)
                break
    whole = {}
    for a, kind in list(get.items()):
        ok, changed = kind in SAMPLES, False
        for value in SAMPLES.get(kind, ()):
            node, seen, moved = both_set(maker, a, value)
            changed = changed or moved
            # What is read back has to agree as well, at values other than the default.
            if same(tried(lambda: cmds.getAttr(f"{node}.{a}")), tried(lambda: ops.getAttr(f"{node}.{a}"))) != kind:
                get.pop(a, None)
                ok = False
                break
            if seen[0] != seen[1]:
                ok = False
        if ok and changed:
            put.append(a)
        elif kind == "scalar" and changed and a in get:
            n = 0
            while n < 64:
                _, seen, _ = both_set(maker, a, (n,))
                if seen[0] != seen[1] or seen[0][0]:
                    break
                n += 1
            if n > 1:
                whole[a] = n
    return {"get": get, "set": put, "whole": whole, "into": into, "part": parts}


def table():
    out = {}
    for t in TYPES:
        if tried(lambda: new(lambda: cmds.createNode(t))):
            out[t] = probe(lambda: cmds.createNode(t, name="thing"))
    parts = [probe(m) for m in SHAPED.values()]
    bare = out["transform"]
    # Only a transform's own attributes: the rest belong to the shape.
    out["shaped"] = {"get": {a: k for a, k in bare["get"].items() if all(p["get"].get(a) == k for p in parts)},
                     "set": [a for a in bare["set"] if all(a in p["set"] for p in parts)], "part": bare["part"],
                     "whole": {a: n for a, n in bare["whole"].items() if all(p["whole"].get(a) == n for p in parts)},
                     "into": {a: k for a, k in bare["into"].items() if all(p["into"].get(a) == k for p in parts)}}
    for t in ("transform", "joint"):
        i = _lila.node_id(new(lambda: cmds.createNode(t)))
        out[t]["own"] = sorted({n for a in _lila.node_attrs(i) for n in (a["name"], a["short"], a["name"].partition(".")[0]) if n and n != "mayaData"})
    out["anywhere"] = anywhere(bare["get"])
    out["ls"] = listed([*TYPES, "animCurveTL", "animCurveTA", "animCurveTU", "animCurveUU", "skinCluster", "ikHandle", "deltaMush", "parentConstraint",
                        "pointConstraint", "orientConstraint", "aimConstraint", "scaleConstraint", "poleVectorConstraint", "objectSet", "displayLayer"])
    return out


text = json.dumps(table(), indent=1, sort_keys=True) + "\n"
if "--check" in sys.argv:
    with open(OUT, encoding="utf-8") as f:
        if f.read() != text:
            raise SystemExit("attributes.json is out of date: run scripts/maya_attribute_table.py")
else:
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print({t: (len(v["get"]), len(v["set"])) if "get" in v else len(v) for t, v in json.loads(text).items()})
