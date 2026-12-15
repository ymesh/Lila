"""Curves, polygons, locators and cameras."""

import math

import _lila

import maya
from maya import cmds
from maya._commands import vec
from maya._commands.rig import mesh_shape
from maya._commands.scene import _lila_name, lila
from maya._registry import command, flags


def _finish(name, wanted):
    """The wanted name on a node Lila has just made, its naming conventions left out of it."""
    node = cmds.ls(name)[0]
    short = node.split("|")[-1]
    if wanted and short != wanted:
        node = cmds.rename(node, wanted)
    return node


# ---------------------------------------------------------------------------------------------- curves


def _curve_args(points, degree, periodic, knots, weights=None):
    """setAttr -type nurbsCurve's argument list."""
    count = len(points)
    spans = count - degree
    if not knots:
        knots = [float(min(max(k - degree + 1, 0), spans)) for k in range(count + degree - 1)] if not periodic else [
            float(k - degree + 1) for k in range(count + degree - 1)]
    out = [degree, spans, 2 if periodic else 0, bool(weights), 3, len(knots), *knots, count]
    for i, p in enumerate(points):
        out += [p[0], p[1], p[2]] + ([weights[i]] if weights else [])
    return out


@command("curve", *flags("""
    point:p:v*:ce editPoint:ep:v*:c pointWeight:pw:a*:c degree:d:f:c knot:k:f*:c periodic:per::c name:n:s:c append:a::ce
    replace:r::ce worldSpace:ws::c objectSpace:os::c bezier:bez::c
    """), undo=True)
def _curve(c):
    c.unsupported("append", "bezier")
    if c.get("replace") and c.get("worldSpace"):
        c.unsupported("worldSpace")
    if c.edit:
        raise maya.unsupported("cmds.curve in edit mode")
    degree = c.get("degree", 3)
    if degree != int(degree):
        raise RuntimeError(f"curve: degree {degree} isn't a whole number")
    degree = int(degree)
    points = [list(p) for p in c.get("point") or []]
    weights = None
    if c.has("pointWeight"):
        points = [list(p[:3]) for p in c.get("pointWeight")]
        weights = [p[3] for p in c.get("pointWeight")]
    name = c.get("name") or "curve#"
    if c.has("editPoint"):
        points = [list(p) for p in c.get("editPoint")]
        if degree != 1 and len(points) > 2:
            r = lila("curve", points=points, type="nurbs", degree=degree, editPoints=True, closed=bool(c.get("periodic")))
            return _finish(r if isinstance(r, str) else r[0], name)
        degree = min(degree, len(points) - 1) if len(points) > 1 else 1
    if len(points) < degree + 1:
        raise RuntimeError(f"curve: {len(points)} points can't make a degree {degree} curve")
    args = _curve_args(points, degree, bool(c.get("periodic")), c.get("knot"), weights)
    if c.get("replace"):
        target = c.names()[0] if c.names() else None
        shapes = target and (cmds.listRelatives(target, shapes=True, type="nurbsCurve", fullPath=True) or
                             cmds.ls(target, type="nurbsCurve", long=True))
        if not shapes:
            raise RuntimeError("curve: -replace needs an existing curve")
        cmds.setAttr(shapes[0] + ".create", *args, type="nurbsCurve")
        return target
    node = cmds.createNode("transform", name=name)
    shape = cmds.createNode("nurbsCurve", name=node.split("|")[-1] + "Shape", parent=node, skipSelect=True)
    cmds.setAttr(shape + ".create", *args, type="nurbsCurve")
    cmds.select(node, replace=True)
    return node


@command("circle", *flags("""
    name:n:s:c radius:r:f:ceq normal:nr:v:ceq center:c:v:ceq sections:s:i:ceq degree:d:i:ceq sweep:sw:f:ceq
    constructionHistory:ch::c object:o::c first:fp:v:c useTolerance:ut::c tolerance:tol:f:c caching:cch::c nodeState:nds:i:c
    centerX:cx:f:c centerY:cy:f:c centerZ:cz:f:c normalX:nrx:f:c normalY:nry:f:c normalZ:nrz:f:c
    """), undo=True)
def _circle(c):
    if c.query or c.edit:
        raise maya.unsupported("cmds.circle in query and edit modes")
    c.unsupported("first")
    sections, degree, radius = c.get("sections", 8), c.get("degree", 3), c.get("radius", 1.0)
    sweep = c.get("sweep", 360.0)
    normal = list(c.get("normal", (0, 0, 1)))
    centre = list(c.get("center", (0, 0, 0)))
    for i, a in enumerate("XYZ"):
        if c.has("normal" + a):
            normal[i] = c.get("normal" + a)
        if c.has("center" + a):
            centre[i] = c.get("center" + a)
    n = vec.normal(normal)
    # Maya starts a circle off the axis the normal turns X onto.
    x = [1.0, 0.0, 0.0] if abs(n[0]) < 0.99 else [0.0, 0.0, -1.0] if n[0] > 0 else [0.0, 0.0, 1.0]
    x = vec.normal(vec.sub(x, vec.scale(n, vec.dot(x, n))))
    y = vec.cross(n, x)
    place = lambda a, r: [centre[i] + r * (math.cos(a) * x[i] + math.sin(a) * y[i]) for i in range(3)]  # noqa: E731
    if sections < 1:
        raise RuntimeError("circle: sections must be at least 1")
    if abs(sweep) < 360.0:
        count = sections + 1
        pts = [place(math.radians(sweep) * k / (count - 1), radius) for k in range(count)]
        node = cmds.curve(editPoint=pts, degree=degree, name=c.get("name") or "nurbsCircle#") if degree > 1 else cmds.curve(
            point=pts, degree=1, name=c.get("name") or "nurbsCircle#")
    else:
        step = 2.0 * math.pi / sections
        # CVs of a uniform cubic whose edit points lie on the circle.
        r = radius * 3.0 / (2.0 + math.cos(step)) if degree == 3 else radius
        first = step if degree == 3 else 0.0
        pts = [place(first - k * -step, r) for k in range(sections)]
        pts += pts[:degree]
        node = cmds.createNode("transform", name=c.get("name") or "nurbsCircle#")
        shape = cmds.createNode("nurbsCurve", name=node.split("|")[-1] + "Shape", parent=node, skipSelect=True)
        cmds.setAttr(shape + ".create", *_curve_args(pts, degree, True, None), type="nurbsCurve")
    cmds.select(node, replace=True)
    return [node] if c.get("constructionHistory") is False or c.get("constructionHistory") == 0 else [node, _maker(node)]


def _maker(node):
    """The creation node a command with history returns: scripts hold its name, usually only to delete it."""
    return cmds.createNode("network", name="makeNurbCircle#", skipSelect=True)


@command("rebuildCurve", *flags("""
    name:n:s:c constructionHistory:ch::c replaceOriginal:rpo::c rebuildType:rt:i:c endKnots:end:i:c keepRange:kr:i:c
    keepControlPoints:kcp::c keepEndPoints:kep::c keepTangents:kt::c spans:s:i:c degree:d:i:c tolerance:tol:f:c object:o::c
    fitRebuild:fr::c smartSurfaceCurveRebuild:scr::c
    """), undo=True)
def _rebuild_curve(c):
    if c.get("rebuildType", 0) != 0:
        c.unsupported("rebuildType")
    call = {"kind": "nurbs", "degree": c.get("degree", 3)}
    if c.get("spans"):
        call["spans"] = c.get("spans")
    if c.get("replaceOriginal") is False:
        call["replaceOriginal"] = False
    out = []
    for n in c.targets():
        lila("rebuildCurve", _lila_name((cmds.listRelatives(n, shapes=True, fullPath=True) or [n])[0]), **call)
        out.append(n)
    return out


@command("arclen", *flags("constructionHistory:ch::c name:n:s:c"))
def _arclen(c):
    c.unsupported("constructionHistory")
    total = 0.0
    for n in c.targets():
        pts = [sample(n, t) for t in _params(n, 64)]
        total += sum(vec.length(vec.sub(b, a)) for a, b in zip(pts, pts[1:]))
    return total


def _params(curve, per_span):
    shape = _curve_shape(curve)
    lo, hi = cmds.getAttr(shape + ".minValue"), cmds.getAttr(shape + ".maxValue")
    count = max(1, cmds.getAttr(shape + ".spans")) * per_span
    return [lo + (hi - lo) * i / count for i in range(count + 1)]


def _shape_of_type(name, kind):
    """The node itself when it is of the type, or its shape of the type; Maya's error otherwise."""
    if cmds.objectType(name) == kind:
        return name
    shapes = cmds.listRelatives(name, shapes=True, fullPath=True, type=kind)
    if not shapes:
        raise RuntimeError(f"{name} is not a {kind}")
    return shapes[0]


def _curve_shape(name):
    node = name.split(".")[0]
    if cmds.objectType(node) == "nurbsCurve":
        return node
    shapes = cmds.listRelatives(node, shapes=True, fullPath=True, type="nurbsCurve")
    if not shapes:
        raise RuntimeError(f"{node} is not a curve")
    return shapes[0]


def sample(curve, u, world=True):
    """A curve's point at a parameter, by de Boor on the cvs and knots Maya would store."""
    shape = _curve_shape(curve)
    form, degree, cvs, knots = _lila.maya.om_curve_get(_lila.maya.om_id(shape)[0])
    u = min(max(u, knots[degree - 1]), knots[len(knots) - degree])
    full = [knots[0]] + list(knots) + [knots[-1]]
    k = degree
    while k < len(cvs) - 1 and u >= full[k + 1]:
        k += 1
    d = [[*(cvs[k - degree + j][:3] * cvs[k - degree + j][3]), cvs[k - degree + j][3]] for j in range(degree + 1)]
    for r in range(1, degree + 1):
        for j in range(degree, r - 1, -1):
            a, b = full[j + k - degree], full[j + 1 + k - r]
            t = 0.0 if b == a else (u - a) / (b - a)
            d[j] = [(1 - t) * p + t * q for p, q in zip(d[j - 1], d[j])]
    p = [x / d[degree][3] for x in d[degree][:3]]
    if not world:
        return p
    m = cmds.getAttr(shape + ".worldMatrix[0]")
    return [sum(p[i] * m[i * 4 + c] for i in range(3)) + m[12 + c] for c in range(3)]


@command("pointOnCurve", *flags("""
    parameter:pr:f:c turnOnPercentage:top::c position:p::c normal:no::c normalizedNormal:nn::c tangent:t::c
    normalizedTangent:nt::c constructionHistory:ch::c curvatureCenter:cc::c curvatureRadius:cr::c
    """))
def _point_on_curve(c):
    c.unsupported("constructionHistory", "normal", "normalizedNormal", "curvatureCenter", "curvatureRadius")
    n = c.targets()[0]
    shape = _curve_shape(n)
    lo, hi = cmds.getAttr(shape + ".minValue"), cmds.getAttr(shape + ".maxValue")
    u = c.get("parameter", 0.0)
    if c.get("turnOnPercentage"):
        u = lo + (hi - lo) * u
    if c.get("tangent") or c.get("normalizedTangent"):
        h = (hi - lo) * 1e-5
        a, b = max(lo, u - h), min(hi, u + h)
        t = vec.scale(vec.sub(sample(n, b), sample(n, a)), 1.0 / (b - a))
        return vec.normal(t) if c.get("normalizedTangent") else t
    return sample(n, u)


@command("spaceLocator", *flags("name:n:s:c position:p:v:ceq absolute:a::ce relative:r::ce"), undo=True)
def _locator(c):
    if c.query:
        return cmds.xform(c.targets()[0], query=True, translation=True, worldSpace=True)
    node = cmds.createNode("locator", name="locatorTmp_Shape", skipSelect=True)
    top = cmds.listRelatives(node, parent=True, fullPath=True)[0]
    name = c.get("name") or "locator#"
    _lila.maya.set_meta(top, "shape", None)
    top = cmds.rename(top, name)
    if c.has("position"):
        cmds.xform(top, worldSpace=True, translation=list(c.get("position")))
    cmds.select(top, replace=True)
    return [top]


@command("camera", *flags("""
    name:n:s:c startupCamera:sc::qe orthographic:o::ceq orthographicWidth:ow:f:ceq focalLength:fl:f:ceq
    nearClipPlane:ncp:f:ceq farClipPlane:fcp:f:ceq horizontalFilmAperture:hfa:f:ceq verticalFilmAperture:vfa:f:ceq
    aspectRatio:ar:f:ceq clippingPlanes:cp::q horizontalFieldOfView:hfv:f:ceq verticalFieldOfView:vfv:f:ceq
    lensSqueezeRatio:lsr:f:ceq fStop:fs:f:ceq cameraScale:cs:f:ceq position:p:v:ceq rotation:rot:v:ceq
    worldCenterOfInterest:wci:v:ceq centerOfInterest:coi:f:ceq lockTransform:lt::ceq displayResolution:dr::ceq
    displayFilmGate:dfg::ceq displayGateMask:dgm::ceq overscan:ovr:f:ceq filmFit:ff:s:ceq depthOfField:dof::ceq
    """), undo=True)
def _camera(c):
    attrs = {"orthographic": "orthographic", "orthographicWidth": "orthographicWidth", "focalLength": "focalLength",
             "nearClipPlane": "nearClipPlane", "farClipPlane": "farClipPlane", "horizontalFilmAperture": "horizontalFilmAperture",
             "verticalFilmAperture": "verticalFilmAperture", "fStop": "fStop", "displayResolution": "displayResolution",
             "displayFilmGate": "displayFilmGate", "displayGateMask": "displayGateMask", "overscan": "overscan", "depthOfField": "depthOfField"}
    inches = ("horizontalFilmAperture", "verticalFilmAperture")
    names = c.names()
    if c.query or c.edit:
        n = (names or cmds.ls(selection=True))[0]
        startup = n.split("|")[-1].replace("Shape", "") in ("persp", "top", "front", "side")
        shape = _shape_of_type(n, "camera")
        if c.query:
            if c.has("startupCamera"):
                return startup
            for f, a in attrs.items():
                if c.get(f):
                    v = cmds.getAttr(f"{shape}.{a}")
                    return v / 25.4 if f in inches else v
            if c.get("position"):
                return cmds.xform(n, query=True, worldSpace=True, translation=True)
            if c.get("rotation"):
                return cmds.xform(n, query=True, worldSpace=True, rotation=True)
            h, v = (cmds.getAttr(f"{shape}.{a}") for a in inches)
            f = cmds.getAttr(shape + ".focalLength")
            if c.get("aspectRatio"):
                return h / v
            if c.get("horizontalFieldOfView"):
                return math.degrees(2 * math.atan(h / (2 * f)))
            if c.get("verticalFieldOfView"):
                return math.degrees(2 * math.atan(v / (2 * f)))
            if c.get("clippingPlanes"):
                return [cmds.getAttr(shape + ".nearClipPlane"), cmds.getAttr(shape + ".farClipPlane")]
            if c.get("lensSqueezeRatio") or c.get("cameraScale"):
                return 1.0
            if c.get("lockTransform"):
                return cmds.getAttr(shape + ".locked")
            c.unsupported(*c.flags)
            return None
    else:
        node = cmds.createNode("camera", name="cameraTmp_Shape", skipSelect=True)
        n = cmds.listRelatives(node, parent=True, fullPath=True)[0]
        _lila.maya.set_meta(n, "shape", None)
        n = cmds.rename(n, c.get("name") or "camera#")
        shape = cmds.listRelatives(n, shapes=True, fullPath=True)[0]
    for f, a in attrs.items():
        if c.has(f):
            cmds.setAttr(f"{shape}.{a}", c.get(f) * 25.4 if f in inches else c.get(f))
    if c.has("horizontalFieldOfView"):
        h = cmds.getAttr(shape + ".horizontalFilmAperture")
        cmds.setAttr(shape + ".focalLength", h / (2 * math.tan(math.radians(c.get("horizontalFieldOfView")) / 2)))
    if c.has("lockTransform"):
        cmds.setAttr(shape + ".locked", bool(c.get("lockTransform")))
    if c.has("position"):
        cmds.xform(n, worldSpace=True, translation=list(c.get("position")))
    if c.has("rotation"):
        cmds.xform(n, worldSpace=True, rotation=list(c.get("rotation")))
    c.unsupported("worldCenterOfInterest", "centerOfInterest", "startupCamera", "filmFit")
    if c.edit:
        return None
    cmds.select(n, replace=True)
    return [n, cmds.listRelatives(n, shapes=True)[0]]


# ---------------------------------------------------------------------------------------------- polygons

_PRIM = "name:n:s:c axis:ax:v:ceq constructionHistory:ch::cq createUVs:cuv:i:ceq object:o::c texture:tx:i:ceq nodeState:nds:i:c"


# Lila's primitive settings Maya's nodes name differently.
_MAYA_NAMES = {
    "polyCube": {"subdivisionsX": "subdivisionsWidth", "subdivisionsY": "subdivisionsHeight", "subdivisionsZ": "subdivisionsDepth"},
    "polyPlane": {"subdivisionsX": "subdivisionsWidth", "subdivisionsZ": "subdivisionsHeight", "depth": "height"},
}


def _primitive(c, kind, attrs, defaults):
    if c.query or c.edit:
        n = c.names()[0]
        if cmds.objectType(n) != kind:
            found = [h for h in cmds.listHistory(n) or [] if cmds.objectType(h) == kind]
            n = found[0] if found else n
        for f, a in attrs.items():
            a = _MAYA_NAMES.get(kind, {}).get(a, a)
            if c.query and c.get(f):
                return cmds.getAttr(f"{n}.{a}")
            if c.edit and c.has(f):
                cmds.setAttr(f"{n}.{a}", c.get(f))
        return None
    call = {a: c.get(f, defaults.get(f)) for f, a in attrs.items() if c.get(f, defaults.get(f)) is not None}
    # A cap with no rings is one n-gon; with rings it fans to a centre vertex.
    caps = call.get("subdivisionsCaps", call.get("subdivisionsCap"))
    if caps is not None:
        call["capType"] = "fan" if caps else "ngon"
    before = set(cmds.ls())
    r = lila(kind, **call)
    _number(kind, r if isinstance(r, str) else r[0], call)
    top = r if isinstance(r, str) else r[0]
    top = _finish(top, c.get("name") or {"polyCube": "pCube#", "polySphere": "pSphere#", "polyCylinder": "pCylinder#", "polyPlane": "pPlane#",
                                         "polyCone": "pCone#", "polyTorus": "pTorus#", "polyPipe": "pPipe#"}[kind])
    axis = list(c.get("axis", (0, 1, 0)))
    cmds.select(top, replace=True)
    if axis != [0, 1, 0]:
        _reaxis(top, axis, kind)
    if c.has("constructionHistory") and not c.get("constructionHistory"):
        cmds.delete(top, constructionHistory=True)
        return [top]
    gen = [n for n in cmds.ls() if n not in before and cmds.objectType(n) == kind]
    return [top] + [cmds.rename(g, kind + "#") for g in gen[:1]]


_numbered_apart = set()


def _number(kind, top, call):
    """Numbers a new primitive's components as Maya does, or says once that this kind's differ."""
    node = next((n for n in cmds.listHistory(top) or [] if cmds.objectType(n) == kind), None)
    known = kind in ("polyPlane", "polySphere") or (kind == "polyCube" and not (call.get("subdivisionsY", 1) > 1 and call.get("subdivisionsZ", 1) > 1)) or (
        kind in ("polyCylinder", "polyCone") and call.get("subdivisionsCaps", call.get("subdivisionsCap", 0)) <= 1)
    if node and known:
        lila("setAttr", _lila.maya.lila_plug(f"{node}.mayaOrder"), True)
    elif kind not in _numbered_apart:
        _numbered_apart.add(kind)
        cmds.warning(f"{kind}: Lila numbers the vertices, edges and faces of this one differently from Maya.")


def _reaxis(top, axis, kind):
    """Turns a primitive's points so its own up runs along another axis."""
    n = vec.normal(axis)
    # Along +x or +z the primitive's own upAxis turns it the same way, and keeps its history.
    node = next((h for h in cmds.listHistory(top) or [] if cmds.objectType(h) == kind), None)
    if node and n in ([1.0, 0.0, 0.0], [0.0, 0.0, 1.0]):
        lila("setAttr", _lila.maya.lila_plug(f"{node}.upAxis"), 0 if n[0] else 2)
        return
    shape = mesh_shape(top)
    if n == [1.0, 0.0, 0.0]:
        rows = [[0, -1, 0], [1, 0, 0], [0, 0, 1]]
    elif n == [0.0, 0.0, 1.0]:
        rows = [[1, 0, 0], [0, 0, 1], [0, -1, 0]]
    else:
        x = vec.normal(vec.cross([0.0, 0.0, 1.0], n)) if abs(n[2]) < 0.9 else [1.0, 0.0, 0.0]
        rows = [vec.scale(x, -1.0) if abs(n[2]) >= 0.9 else vec.cross(n, vec.cross(x, n)), n, vec.cross(x, n)]
    import numpy as np

    cmds.delete(top, constructionHistory=True)
    pts = _lila.mesh_points_array(_lila_name(shape)) @ np.array(rows, float)
    _lila.set_mesh_points(_lila_name(shape), pts)


@command("polyCube", *flags(_PRIM + " width:w:f:ceq height:h:f:ceq depth:d:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsZ:sz:i:ceq subdivisionsWidth:sw:i:ceq subdivisionsHeight:sh:i:ceq subdivisionsDepth:sd:i:ceq"), undo=True)
def _poly_cube(c):
    for a, b in (("subdivisionsWidth", "subdivisionsX"), ("subdivisionsHeight", "subdivisionsY"), ("subdivisionsDepth", "subdivisionsZ")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polyCube", {k: k for k in ("width", "height", "depth", "subdivisionsX", "subdivisionsY", "subdivisionsZ")},
                      {"width": 1.0, "height": 1.0, "depth": 1.0, "subdivisionsX": 1, "subdivisionsY": 1, "subdivisionsZ": 1})


@command("polySphere", *flags(_PRIM + " radius:r:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsAxis:sa:i:ceq subdivisionsHeight:sh:i:ceq"), undo=True)
def _poly_sphere(c):
    for a, b in (("subdivisionsX", "subdivisionsAxis"), ("subdivisionsY", "subdivisionsHeight")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polySphere", {k: k for k in ("radius", "subdivisionsAxis", "subdivisionsHeight")},
                      {"radius": 1.0, "subdivisionsAxis": 20, "subdivisionsHeight": 20})


@command("polyCylinder", *flags(_PRIM + " radius:r:f:ceq height:h:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsZ:sz:i:ceq subdivisionsAxis:sa:i:ceq subdivisionsHeight:sh:i:ceq subdivisionsCaps:sc:i:ceq roundCap:rcp::ceq"), undo=True)
def _poly_cylinder(c):
    c.unsupported("roundCap")
    for a, b in (("subdivisionsX", "subdivisionsAxis"), ("subdivisionsY", "subdivisionsHeight"), ("subdivisionsZ", "subdivisionsCaps")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polyCylinder", {k: k for k in ("radius", "height", "subdivisionsAxis", "subdivisionsHeight", "subdivisionsCaps")},
                      {"radius": 1.0, "height": 2.0, "subdivisionsAxis": 20, "subdivisionsHeight": 1, "subdivisionsCaps": 1})


@command("polyPlane", *flags(_PRIM + " width:w:f:ceq height:h:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsWidth:sw:i:ceq subdivisionsHeight:sh:i:ceq"), undo=True)
def _poly_plane(c):
    for a, b in (("subdivisionsWidth", "subdivisionsX"), ("subdivisionsHeight", "subdivisionsY")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polyPlane", {"width": "width", "height": "depth", "subdivisionsX": "subdivisionsX", "subdivisionsY": "subdivisionsZ"},
                      {"width": 1.0, "height": 1.0, "subdivisionsX": 10, "subdivisionsY": 10})


@command("polyCone", *flags(_PRIM + " radius:r:f:ceq height:h:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsZ:sz:i:ceq subdivisionsAxis:sa:i:ceq subdivisionsHeight:sh:i:ceq subdivisionsCap:sc:i:ceq roundCap:rcp::ceq"), undo=True)
def _poly_cone(c):
    c.unsupported("roundCap")
    for a, b in (("subdivisionsX", "subdivisionsAxis"), ("subdivisionsY", "subdivisionsHeight"), ("subdivisionsZ", "subdivisionsCap")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polyCone", {k: k for k in ("radius", "height", "subdivisionsAxis", "subdivisionsHeight", "subdivisionsCap")},
                      {"radius": 1.0, "height": 2.0, "subdivisionsAxis": 20, "subdivisionsHeight": 1, "subdivisionsCap": 0})


@command("polyTorus", *flags(_PRIM + " radius:r:f:ceq sectionRadius:sr:f:ceq subdivisionsX:sx:i:ceq subdivisionsY:sy:i:ceq subdivisionsAxis:sa:i:ceq subdivisionsHeight:sh:i:ceq"), undo=True)
def _poly_torus(c):
    for a, b in (("subdivisionsX", "subdivisionsAxis"), ("subdivisionsY", "subdivisionsHeight")):
        if c.has(a):
            c.flags[b] = c.flags.pop(a)
    return _primitive(c, "polyTorus", {k: k for k in ("radius", "sectionRadius", "subdivisionsAxis", "subdivisionsHeight")},
                      {"radius": 1.0, "sectionRadius": 0.5, "subdivisionsAxis": 20, "subdivisionsHeight": 20})


def _selected_counts(c):
    comps = [n for n in c.targets() if "." in n]
    count = lambda kind: len([n for n in cmds.ls(comps, flatten=True) if f".{kind}[" in n])  # noqa: E731
    return count


@command("polyEvaluate", *flags("""
    vertex:v::c edge:e::c edge:e::c face:f::c triangle:t::c uvcoord:uv::c shell:s::c uvShell:us::c vertexComponent:vc::c
    edgeComponent:ec::c faceComponent:fc::c triangleComponent:tc::c uvComponent:uvc::c worldArea:wa::c area:a::c
    boundingBox:b::c boundingBox2d:b2::c worldFaceArea:wfa::c faceArea:fa::c uvSetName:uvs:s:c uvArea:uva::c
    displayStats:ds::c format:fmt::c accurateEvaluation:ae::c
    """))
def _poly_evaluate(c):
    import numpy as np

    c.unsupported("boundingBox2d", "uvArea", "uvSetName")
    everything = not any(c.get(f) for f in c.flags if f not in ("format", "accurateEvaluation"))
    names = c.targets()
    selected = _selected_counts(c)
    count = (lambda kind: selected(kind)) if everything or any(c.get(f) for f in ("vertexComponent", "edgeComponent", "faceComponent", "uvComponent")) else (lambda kind: 0)
    shapes = list(dict.fromkeys(s for s in (mesh_shape(n) for n in names) if s))
    if not shapes:
        return "Nothing counted : no polygonal object is selected."
    points = edges = faces = tris = uvs = 0
    area = world_area = 0.0
    face_areas = []
    lo, hi = np.full(3, np.inf), np.full(3, -np.inf)
    shells = uv_shells = 0
    for s in shapes:
        path = _lila_name(s)
        p, e, f, k = _lila.mesh_counts(path)
        points, edges, faces, tris = points + p, edges + e, faces + f, tris + k - 2 * f
        if c.get("uvcoord") or everything:
            uvs += uv_count(path)
        if c.get("area") or c.get("worldArea") or c.get("faceArea") or c.get("worldFaceArea"):
            for world in (False, True):
                a = _face_areas(path, world)
                if world:
                    world_area += a.sum()
                else:
                    area += a.sum()
                if c.get("worldFaceArea" if world else "faceArea"):
                    face_areas += a.tolist()
        if c.get("boundingBox"):
            pts = _lila.mesh_points_array(path, world=True)
            lo, hi = np.minimum(lo, pts.min(axis=0)), np.maximum(hi, pts.max(axis=0))
        if c.get("shell") or everything:
            shells += _shells(path)
        if c.get("uvShell") or everything:
            uv_shells += _uv_shells(path)
    answers = {"vertex": points, "edge": edges, "face": faces, "triangle": tris, "uvcoord": uvs, "shell": shells, "uvShell": uv_shells,
               "vertexComponent": count("vtx"), "edgeComponent": count("e"), "faceComponent": count("f"), "uvComponent": count("map"),
               "area": float(area), "worldArea": float(world_area)}
    asked = [f for f in answers if c.get(f)]
    if c.get("boundingBox"):
        return tuple((float(a), float(b)) for a, b in zip(lo, hi))
    if c.get("faceArea") or c.get("worldFaceArea"):
        return face_areas
    if c.get("triangleComponent"):
        c.unsupported("triangleComponent")
    if c.get("format"):
        if not asked:
            c.unsupported("format")
        return " ".join(f"{f}={answers[f]}" for f in sorted(asked))
    if len(asked) == 1:
        return answers[asked[0]]
    every = ["edge", "edgeComponent", "face", "faceComponent", "shell", "triangle", "uvComponent", "uvShell", "uvcoord", "vertex", "vertexComponent"]
    return {f: answers[f] for f in (asked or every)}


def uv_count(path):
    """Maya's uvs: distinct coordinates per vertex, shared by the face corners that agree on them."""
    import numpy as np

    if not _lila.mesh_uv_sets(path):
        return 0
    corners = np.asarray(_lila.mesh_face_arrays(path)[1])
    uvs = np.asarray(_lila.mesh_uv_array(path), dtype=np.float64)
    if len(uvs) != len(corners):
        return len(uvs)
    return len(np.unique(np.column_stack([corners, np.round(uvs, 6)]), axis=0))


def _face_layout(path):
    """Each face's first corner (with one past the last at the end) and the corners' vertices."""
    import numpy as np

    arrays = _lila.mesh_face_arrays(path)
    starts, corners = np.asarray(arrays[0], dtype=np.int64), np.asarray(arrays[1], dtype=np.int64)
    if len(starts) and starts[0] != 0 or len(starts) == _lila.mesh_counts(path)[2]:
        starts = np.concatenate([[0], np.cumsum(starts)]).astype(np.int64)
    return starts, corners


def _uv_shells(path):
    """Maya's uv shells: faces joined through corners sharing a vertex and its uv."""
    import numpy as np

    if not _lila.mesh_uv_sets(path):
        return 0
    starts, corners = _face_layout(path)
    uvs = np.asarray(_lila.mesh_uv_array(path), dtype=np.float64)
    keys = np.column_stack([corners, np.round(uvs, 6)]) if len(uvs) == len(corners) else corners[:, None]
    _, key = np.unique(keys, axis=0, return_inverse=True)
    face = np.repeat(np.arange(len(starts) - 1), np.diff(starts))
    parent = list(range(len(starts) - 1))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    first = {}
    for k, f in zip(key.ravel().tolist(), face.tolist()):
        if k in first:
            parent[find(f)] = find(first[k])
        else:
            first[k] = f
    return len({find(f) for f in range(len(parent))})


def _face_areas(path, world):
    import numpy as np

    pts = _lila.mesh_points_array(path, world=world)
    starts, corners = _face_layout(path)
    out = np.zeros(len(starts) - 1)
    for f in range(len(out)):
        loop = pts[corners[starts[f] : starts[f + 1]]]
        n = np.cross(loop[1:-1] - loop[0], loop[2:] - loop[0]).sum(axis=0) if len(loop) > 2 else np.zeros(3)
        out[f] = 0.5 * np.linalg.norm(n)
    return out


def _edges(path):
    import numpy as np

    found = _lila.mesh_edge_arrays(path)
    return np.asarray(found[0] if isinstance(found, tuple) else found).reshape(-1, 2)


def _shells(path):
    import numpy as np

    edges = _edges(path)
    parent = list(range(_lila.mesh_counts(path)[0]))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for a, b in edges:
        parent[find(int(a))] = find(int(b))
    return len({find(i) for i in range(len(parent))})


@command("polyListComponentConversion", *flags("""
    toVertex:tv::c toEdge:te::c toFace:tf::c toUV:tuv::c toVertexFace:tvf::c fromVertex:fv::c fromEdge:fe::c fromFace:ff::c
    fromUV:fuv::c fromVertexFace:fvf::c internal:in::c border:bo::c allBorder:ab::c uvShell:uvs::c vertexFaceAllEdges:vfa::c
    """))
def _convert(c):
    c.unsupported("toVertexFace", "border", "allBorder", "uvShell", "toUV", "fromUV", "fromVertexFace")
    target = next((f for f in ("toVertex", "toEdge", "toFace") if c.get(f)), None)
    sources = {k for f, k in (("fromVertex", "vtx"), ("fromEdge", "e"), ("fromFace", "f")) if c.get(f)}
    out = []
    by_node = {}
    for n in c.targets():
        node, _, part = n.partition(".")
        kind = part.split("[")[0] if part else "all"
        if sources and kind not in sources and kind != "all":
            continue
        for full in cmds.ls(n, flatten=True) if part else [n]:
            ids = by_node.setdefault(node, {}).setdefault(kind, set())
            if part:
                ids.add(int(full[full.rindex("[") + 1 : -1]))
    want = {"toVertex": "vtx", "toEdge": "e", "toFace": "f", None: "vtx"}[target]
    for node, kinds in by_node.items():
        shape = mesh_shape(node)
        if not shape:
            continue
        topo = _topology(_lila_name(shape))
        for kind, ids in kinds.items():
            if kind == "all":
                out.append(f"{node}.{want}[*]")
                continue
            out += _ranges(node, want, sorted(_convert_ids(topo, kind, ids, want, bool(c.get("internal")))))
    return out


def _topology(path):
    import numpy as np

    arrays = _lila.mesh_face_arrays(path)
    starts, corners = np.asarray(arrays[0]).tolist(), np.asarray(arrays[1]).tolist()
    count = _lila.mesh_counts(path)[2]
    if len(starts) == count:
        at, full = 0, [0]
        for n in starts:
            at += n
            full.append(at)
        starts = full
    faces = [corners[starts[f] : starts[f + 1]] for f in range(count)]
    edges = _edges(path).tolist()
    return faces, edges


def _convert_ids(topo, kind, ids, want, internal):
    faces, edges = topo
    if kind == want:
        return ids
    index = {(min(a, b), max(a, b)): i for i, (a, b) in enumerate(edges)}
    loops = lambda f: [index[(min(a, b), max(a, b))] for a, b in zip(faces[f], faces[f][1:] + faces[f][:1])]  # noqa: E731
    if want == "vtx":
        if internal:
            around = {}
            for f, loop in enumerate(faces):
                for v in loop:
                    around.setdefault(v, set()).add(f)
            return {v for v, fs in around.items() if fs <= ids} if kind == "f" else {v for e in ids for v in edges[e]}
        return {v for i in ids for v in (edges[i] if kind == "e" else faces[i])}
    if want == "e":
        if kind == "f":
            return {e for f in ids for e in loops(f)}
        test = all if internal else any
        return {i for i, e in enumerate(edges) if test(v in ids for v in e)}
    test = all if internal else any
    if kind == "vtx":
        return {f for f, loop in enumerate(faces) if test(v in ids for v in loop)}
    return {f for f in range(len(faces)) if test(e in ids for e in loops(f))}


def _ranges(node, kind, ids):
    out, i = [], 0
    ids = list(ids)
    while i < len(ids):
        j = i
        while j + 1 < len(ids) and ids[j + 1] == ids[j] + 1:
            j += 1
        out.append(f"{node}.{kind}[{ids[i]}]" if i == j else f"{node}.{kind}[{ids[i]}:{ids[j]}]")
        i = j + 1
    return out


@command("polyInfo", *flags("""
    faceToVertex:fv::c vertexToFace:vf::c edgeToVertex:ev::c faceToEdge:fe::c edgeToFace:ef::c vertexToEdge:ve::c
    nonManifoldVertices:nmv::c nonManifoldEdges:nme::c laminaFaces:lf::c faceNormals:fn::c invalidVertices:iv::c
    """))
def _poly_info(c):
    import numpy as np

    c.unsupported("invalidVertices")
    out = []
    for n in c.targets():
        node, _, part = n.partition(".")
        shape = mesh_shape(node)
        path = _lila_name(shape)
        faces, edges = _topology(path)
        ids = [int(x[x.rindex("[") + 1 : -1]) for x in cmds.ls(n, flatten=True)] if part else None
        index = {(min(a, b), max(a, b)): i for i, (a, b) in enumerate(edges)}
        face_edges = [[index[(min(a, b), max(a, b))] for a, b in zip(f, f[1:] + f[:1])] for f in faces]
        row = lambda label, i, values: f"{label}{i:>7}:{''.join(f'{v:>7}' for v in values)} \n"  # noqa: E731
        edge_faces, vert_faces, vert_edges = {}, {}, {}
        for f, es in enumerate(face_edges):
            for e in es:
                edge_faces.setdefault(e, []).append(f)
            for v in faces[f]:
                vert_faces.setdefault(v, []).append(f)
        for e, pair in enumerate(edges):
            for v in pair:
                vert_edges.setdefault(v, []).append(e)
        tables = {"faceToVertex": ("FACE", faces), "faceToEdge": ("FACE", face_edges), "edgeToVertex": ("EDGE", edges),
                  "edgeToFace": ("EDGE", edge_faces), "vertexToFace": ("VERTEX", vert_faces), "vertexToEdge": ("VERTEX", vert_edges)}
        for f, (label, table) in tables.items():
            if c.get(f):
                count = len(table) if isinstance(table, list) else max(table, default=-1) + 1
                for i in ids if ids is not None else range(count):
                    out.append(row(label, i, table[i] if isinstance(table, list) else table.get(i, [])))
        if c.get("faceNormals"):
            pts = _lila.mesh_points_array(path)
            for i in ids if ids is not None else range(len(faces)):
                loop = pts[faces[i]]
                nrm = np.cross(loop[1:-1] - loop[0], loop[2:] - loop[0]).sum(axis=0)
                nrm = nrm / (np.linalg.norm(nrm) or 1.0)
                out.append(f"FACE_NORMAL{i:>7}: {nrm[0]:f} {nrm[1]:f} {nrm[2]:f}\n")
        if c.get("nonManifoldEdges"):
            out += _ranges(node, "e", sorted(e for e, fs in edge_faces.items() if len(fs) > 2))
        if c.get("nonManifoldVertices"):
            out += _ranges(node, "vtx", sorted({v for e, fs in edge_faces.items() if len(fs) > 2 for v in edges[e]}))
        if c.get("laminaFaces"):
            seen, dup = {}, set()
            for f, loop in enumerate(faces):
                key = tuple(sorted(loop))
                if key in seen:
                    dup |= {f, seen[key]}
                seen[key] = f
            out += _ranges(node, "f", sorted(dup))
    return out or None


@command("polyUVSet", *flags("""
    create:cr::c delete:d::c rename:rn::c copy:cp::c currentUVSet:cuv::cq allUVSets:auv::cq uvSet:uvs:s:cq newUVSet:nuv:s:c
    allUVSetsIndices:uvn::q perInstance:pi::cq
    """), undo=True)
def _uv_set(c):
    out = []
    for n in c.targets():
        shape = mesh_shape(n)
        if not shape:
            continue
        path = _lila_name(shape)
        sets = list(_lila.mesh_uv_sets(path))
        names = ["map1" if i == 0 else s for i, s in enumerate(sets)] or ["map1"]
        real = lambda s: sets[names.index(s)] if s in names and sets else s  # noqa: E731
        if c.query:
            if c.get("allUVSets"):
                out += names
            elif c.get("currentUVSet"):
                out.append(names[0])
            elif c.get("allUVSetsIndices"):
                out += list(range(len(names)))
            continue
        c.unsupported("rename")
        if c.get("delete"):
            lila("polyUVSet", path, uvSet=real(c.get("uvSet", names[0])), delete=True)
        elif c.get("copy"):
            lila("polyUVSet", path, uvSet=real(c.get("uvSet", names[0])), newUvSet=c.get("newUVSet"), copy=True)
        elif c.get("create"):
            c.unsupported("create")
        elif c.get("currentUVSet") and c.get("uvSet") not in (None, names[0]):
            c.unsupported("currentUVSet")
    return (out or None) if c.query else None


def _edit(name, spec, fn):
    command(name, *flags(spec), undo=True)(fn)


_HISTORY = "constructionHistory:ch::c name:n:s:c caching:cch::c nodeState:nds:i:c worldSpace:ws::c"


def _bake(c, names):
    if c.has("constructionHistory") and not c.get("constructionHistory"):
        for n in names:
            cmds.delete(n.split(".")[0], constructionHistory=True)


def _triangulate(c):
    names = c.targets()
    for n in names:
        cmds.select(n, replace=True)
        lila("polyTriangulate")
    _bake(c, names)
    return None


_edit("polyTriangulate", _HISTORY, _triangulate)


def _soft_edge(c):
    names = c.targets()
    angle = c.get("angle", 30.0)
    for n in names:
        cmds.select(n, replace=True)
        lila("polySoftEdge", angle=angle)
    return None


_edit("polySoftEdge", _HISTORY + " angle:a:f:ceq", _soft_edge)


_split_warned = []


@command("polyConnectComponents", *flags(_HISTORY + " adjustEdgeFlow:aef:f:ceq insertWithEdgeFlow:ief::ceq"), undo=True)
def _connect_components(c):
    c.unsupported("adjustEdgeFlow", "insertWithEdgeFlow")
    if c.query or c.edit:
        raise maya.unsupported("cmds.polyConnectComponents in query or edit mode")
    names = cmds.ls(c.targets(), flatten=True)
    kinds = {n.partition(".")[2].split("[")[0] for n in names}
    if not names or len(kinds) != 1 or kinds - {"vtx", "e"} or len({n.partition(".")[0] for n in names}) != 1:
        raise maya.unsupported("cmds.polyConnectComponents other than vertices, or edges, of one mesh")
    cmds.select(names, replace=True)
    lila("polyConnect")
    _bake(c, names[:1])
    if not _split_warned:
        _split_warned.append(True)
        cmds.warning("polyConnectComponents: the faces it splits may be numbered differently from Maya's; vertices keep their numbers.")
    return ["polyConnectComponents1"]


def _unite(c):
    names = c.targets()
    shapes = [s for n in names for s in (cmds.listRelatives(n, allDescendents=True, type="mesh", fullPath=True) or [])]
    r = lila("polyCombine", *dict.fromkeys(_lila_name(s) for s in shapes))
    top = r if isinstance(r, str) else r[0] if isinstance(r, list) else r["name"]
    node = _finish(top, c.get("name"))
    return [node, node]


_edit("polyUnite", _HISTORY + " mergeUVSets:muv:i:c centerPivot:cp::c objectPivot:op::c", _unite)


def _separate(c):
    n = c.targets()[0]
    r = lila("polySeparate", _lila_name(mesh_shape(n)))
    return [cmds.ls(x)[0] for x in (r if isinstance(r, list) else [r])]


_edit("polySeparate", _HISTORY, _separate)


@command("polyNormal", *flags(_HISTORY + " normalMode:nm:i:c userNormalMode:unm::c"), undo=True)
def _normal(c):
    if c.get("normalMode", 0) not in (0, 1):
        c.unsupported("normalMode")
    for n in c.targets():
        cmds.select(n, replace=True)
        lila("polyFlip")


@command("polyReduce", *flags(_HISTORY + " percentage:p:f:c version:ver:i:c keepBorder:kb::c termination:trm:i:c triangleCount:tct:i:c vertexCount:vct:i:c replaceOriginal:rpo::c"), undo=True)
def _reduce(c):
    c.unsupported("triangleCount", "vertexCount", "termination")
    for n in c.targets():
        lila("polyReduce", _lila_name(mesh_shape(n)), percent=c.get("percentage", 50.0))


@command("polyCreateFacet", *flags(_HISTORY + " point:p:v*:c texture:tx:i:c subdivision:s:i:c"), undo=True)
def _create_facet(c):
    import numpy as np

    if not c.get("point"):
        raise RuntimeError("polyCreateFacet: give the points with -point")
    if any(len(p) == 0 for p in c.get("point")):
        raise maya.unsupported("cmds.polyCreateFacet with holes (an empty point)")
    pts = np.array([list(p) for p in c.get("point")], float)
    shape = _lila.maya.om_mesh_create(pts, np.array([len(pts)], np.uint32), np.arange(len(pts), dtype=np.uint32), "")
    top = cmds.listRelatives(shape, parent=True, fullPath=True)[0]
    _lila.maya.set_meta(top, "shape", None)
    top = cmds.rename(top, c.get("name") or "polySurface#")
    cmds.select(top, replace=True)
    return [top]


@command("imagePlane", *flags("name:n:s:c camera:c:s:ceq fileName:fn:s:ceq width:w:f:ceq height:h:f:ceq lookThrough:lt:s:c showInAllViews:sia::ceq detach:d::e maintainRatio:mr::ceq"), undo=True)
def _image_plane(c):
    c.unsupported("showInAllViews", "lookThrough", "detach")
    names = c.names()
    if c.query:
        shape = _shape_of_type(names[0], "imagePlane")
        for f, a in (("fileName", "imageName"), ("width", "width"), ("height", "height")):
            if c.get(f):
                return cmds.getAttr(f"{shape}.{a}")
        return None
    if c.edit:
        shape = _shape_of_type(names[0], "imagePlane")
        for f, a in (("width", "width"), ("height", "height")):
            if c.has(f):
                cmds.setAttr(f"{shape}.{a}", c.get(f))
        if c.has("fileName"):
            cmds.setAttr(shape + ".imageName", c.get("fileName"), type="string")
        return None
    call = {}
    if c.has("camera"):
        call["camera"] = _lila_name(c.get("camera"))
    r = lila("imagePlane", c.get("fileName", ""), **call)
    top = _finish(r if isinstance(r, str) else r[0], c.get("name"))
    return [top, cmds.listRelatives(top, shapes=True)[0]]


@command("polyPipe", *flags(_PRIM + " radius:r:f:ceq height:h:f:ceq thickness:t:f:ceq subdivisionsAxis:sa:i:ceq subdivisionsHeight:sh:i:ceq subdivisionsCaps:sc:i:ceq roundCap:rcp::ceq"), undo=True)
def _poly_pipe(c):
    c.unsupported("roundCap")
    if c.has("height") and not c.query and not c.edit:
        # Maya's pipe is half its height attribute tall.
        c.flags["height"] = c.get("height") * 0.5
    return _primitive(c, "polyPipe", {k: k for k in ("radius", "height", "thickness", "subdivisionsAxis", "subdivisionsHeight")},
                      {"radius": 1.0, "height": 1.0, "thickness": 0.5, "subdivisionsAxis": 20, "subdivisionsHeight": 1})


@command("polyExtrudeFacet", *flags(_HISTORY + """
    keepFacesTogether:kft::ce localTranslate:lt:v:ce localTranslateX:ltx:f:ce localTranslateY:lty:f:ce localTranslateZ:ltz:f:ce
    thickness:tk:f:ce offset:off:f:ce divisions:d:i:ce translate:t:v:ce scale:s:v:ce rotate:ro:v:ce localScale:ls:v:ce
    smoothingAngle:sma:f:ce inputComponents:ics:a:e twist:twt:f:ce taper:tp:f:ce pivot:pvt:v:ce
    """), undo=True)
def _extrude(c):
    c.unsupported("translate", "scale", "rotate", "localScale", "twist", "taper", "localTranslateX", "localTranslateY", "inputComponents",
                  "divisions" if c.get("divisions", 1) != 1 else "")
    if c.edit:
        raise maya.unsupported("cmds.polyExtrudeFacet in edit mode")
    faces = [f for f in c.targets() if ".f[" in f] or [f"{n}.f[*]" for n in c.targets()]
    distance = c.get("localTranslateZ", 0.0) + c.get("thickness", 0.0)
    if c.has("localTranslate"):
        x, y, z = c.get("localTranslate")
        if x or y:
            c.unsupported("localTranslate")
        distance += z
    cmds.select(faces, replace=True)
    lila("polyExtrude", thickness=distance, offset=c.get("offset", 0.0), individual=c.get("keepFacesTogether") is False or c.get("keepFacesTogether") == 0)
    return ["polyExtrudeFace1"]
