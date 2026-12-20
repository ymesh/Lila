"""Joints, constraints, IK, skinning and deformers."""

import _lila

import maya
from maya import cmds
from maya._commands.scene import _lila_name, lila
from maya._registry import command, flags


def _lila_short(name):
    """The shortest Lila path: commands that name what they make after it take no |."""
    return _lila.maya.om_name(_lila.maya.om_id(cmds.ls(name, long=True)[0])[0], False, False)


def free_name(name):
    """A name with its trailing # numbered."""
    if not name.endswith("#"):
        return name
    n = 1
    while cmds.objExists(f"{name[:-1]}{n}"):
        n += 1
    return f"{name[:-1]}{n}"


def maya_name(lila_path):
    """The Maya name of a Lila node's transform side."""
    return cmds.ls(lila_path)[0]


# ---------------------------------------------------------------------------------------------- joints


@command("joint", *flags("""
    name:n:s:c position:p:v:ceq absolute:a::ce relative:r::ce orientation:o:v:ceq radius:rad:f:ceq component:co::ce
    children:ch::ce orientJoint:oj:s:e secondaryAxisOrient:sao:s:e zeroScaleOrient:zso::e rotationOrder:roo:s:ceq
    scale:s:v:ceq scaleCompensate:sc::ceq scaleOrientation:so:v:ceq degreeOfFreedom:dof:s:ceq limitX:lx:t2:ceq
    limitY:ly:t2:ceq limitZ:lz:t2:ceq limitSwitchX:lsx::ceq limitSwitchY:lsy::ceq limitSwitchZ:lsz::ceq
    angleX:ax:f:ceq angleY:ay:f:ceq angleZ:az:f:ceq symmetry:sym::c symmetryAxis:sa:s:c assumePreferredAngles:apa::ce
    setPreferredAngles:spa::ce exists:ex:s:q! automaticLimits:al::ce stiffnessX:stx:f:ceq
    """), undo=True)
def _joint(c):
    c.unsupported("limitX", "limitY", "limitZ", "limitSwitchX", "limitSwitchY", "limitSwitchZ", "symmetry", "automaticLimits",
                  "stiffnessX", "degreeOfFreedom", "assumePreferredAngles")
    names = c.names()
    if c.query:
        n = (names or cmds.ls(selection=True))[0]
        if c.get("position"):
            if c.get("relative"):
                return list(cmds.getAttr(n + ".translate")[0])
            return cmds.xform(n, query=True, worldSpace=True, translation=True)
        if c.get("orientation"):
            return list(cmds.getAttr(n + ".jointOrient")[0])
        if c.get("radius"):
            return [cmds.getAttr(n + ".radius")]
        if c.get("rotationOrder"):
            return cmds.xform(n, query=True, rotateOrder=True)
        if c.get("scaleCompensate"):
            return cmds.getAttr(n + ".segmentScaleCompensate")
        for axis in "XYZ":
            if c.get("angle" + axis):
                return [cmds.getAttr(f"{n}.rotate{axis}")]
        return None
    if c.edit:
        targets = names or cmds.ls(selection=True, long=True)
        if c.get("children"):
            targets = list(dict.fromkeys(targets + (cmds.listRelatives(targets, allDescendents=True, type="joint", fullPath=True) or [])))
        if c.has("orientJoint"):
            _orient(c, [cmds.ls(t, long=True)[0] for t in targets])
        for n in targets:
            _joint_edit(c, n)
        return None
    if names and cmds.objExists(names[0]) and cmds.objectType(names[0]) == "joint" and not c.has("name"):
        for n in names:
            _joint_edit(c, n)
        return names[0]
    parent = [n for n in cmds.ls(selection=True, long=True) if cmds.objectType(n, isAType="transform")]
    parent = parent[-1] if parent else None
    node = cmds.createNode("joint", name=c.get("name") or "joint#", **({"parent": parent} if parent else {}))
    cmds.setAttr(node + ".segmentScaleCompensate", True)
    if parent and cmds.objectType(parent) == "joint":
        cmds.connectAttr(parent + ".scale", node + ".inverseScale")
    _joint_edit(c, node)
    if not c.has("position") and parent:
        cmds.setAttr(node + ".translate", 0, 0, 0)
    return node


def _joint_edit(c, n):
    if c.has("position"):
        p = list(c.get("position"))
        if c.get("relative"):
            cmds.setAttr(n + ".translate", *p)
        else:
            kids = cmds.listRelatives(n, children=True, type="transform", fullPath=True) if c.get("component") else None
            places = [cmds.xform(k, query=True, worldSpace=True, translation=True) for k in kids or []]
            cmds.xform(n, worldSpace=True, translation=p)
            for k, at in zip(kids or [], places):
                cmds.xform(k, worldSpace=True, translation=at)
    if c.has("orientation"):
        cmds.setAttr(n + ".jointOrient", *c.get("orientation"))
    if c.has("radius"):
        cmds.setAttr(n + ".radius", c.get("radius"))
    if c.has("rotationOrder"):
        cmds.setAttr(n + ".rotateOrder", ["xyz", "yzx", "zxy", "xzy", "yxz", "zyx"].index(c.get("rotationOrder")))
    if c.has("scale"):
        cmds.setAttr(n + ".scale", *c.get("scale"))
    if c.has("scaleCompensate"):
        cmds.setAttr(n + ".segmentScaleCompensate", bool(c.get("scaleCompensate")))
    if c.has("scaleOrientation"):
        cmds.setAttr(n + ".rotateAxis", *c.get("scaleOrientation"))
    if c.get("setPreferredAngles"):
        cmds.setAttr(n + ".preferredAngle", *cmds.getAttr(n + ".rotate")[0])
    for axis in "XYZ":
        if c.has("angle" + axis):
            cmds.setAttr(f"{n}.rotate{axis}", c.get("angle" + axis))


def _orient(c, joints):
    """Each joint's first axis down its bone, the second as near the secondary axis orient's world axis as it goes."""
    from maya._commands import vec

    order = c.get("orientJoint")
    sao = c.get("secondaryAxisOrient", "yup")
    for n in sorted(joints, key=lambda p: p.count("|")):
        kids = cmds.listRelatives(n, children=True, type="transform", fullPath=True) or []
        if order == "none" or not [k for k in kids if cmds.objectType(k) == "joint"]:
            if order == "none":
                places = [(k, cmds.xform(k, query=True, worldSpace=True, matrix=True)) for k in kids]
                cmds.setAttr(n + ".jointOrient", 0, 0, 0)
                cmds.setAttr(n + ".rotate", 0, 0, 0)
                for k, m in places:
                    cmds.xform(k, worldSpace=True, matrix=m)
            continue
        places = [(k, cmds.xform(k, query=True, worldSpace=True, matrix=True)) for k in kids]
        here = cmds.xform(n, query=True, worldSpace=True, translation=True)
        target = next(k for k in kids if cmds.objectType(k) == "joint")
        aim = vec.normal(vec.sub(cmds.xform(target, query=True, worldSpace=True, translation=True), here))
        up = [0.0, 0.0, 0.0]
        if sao != "none":
            up["xyz".index(sao[0])] = 1.0 if sao.endswith("up") else -1.0
        axes = {"xyz".index(order[0]): aim}
        second = vec.sub(up, vec.scale(aim, vec.dot(up, aim)))
        if vec.length(second) < 1e-6:
            second = vec.cross(aim, [0.0, 0.0, 1.0]) if abs(aim[2]) < 0.9 else vec.cross(aim, [1.0, 0.0, 0.0])
        second = vec.normal(second)
        axes["xyz".index(order[1])] = second
        third = vec.cross(aim, second)
        even = order in ("xyz", "yzx", "zxy")
        axes["xyz".index(order[2])] = third if even else vec.scale(third, -1.0)
        m = [*axes[0], 0.0, *axes[1], 0.0, *axes[2], 0.0, *here, 1.0]
        cmds.setAttr(n + ".rotate", 0, 0, 0)
        cmds.setAttr(n + ".rotateAxis", 0, 0, 0)
        cmds.setAttr(n + ".jointOrient", 0, 0, 0)
        parent = cmds.listRelatives(n, parent=True, fullPath=True)
        inverse = cmds.xform(parent[0], query=True, worldSpace=True, matrix=True) if parent else vec.IDENTITY
        local = vec.mul(vec.rotation_only(m), vec.transpose3(vec.rotation_only(inverse)))
        cmds.setAttr(n + ".jointOrient", *vec.euler_xyz(local))
        for k, w in places:
            cmds.xform(k, worldSpace=True, matrix=w)
            if cmds.objectType(k) == "joint":
                # The child's rotation belongs in its orient.
                cmds.makeIdentity(k, apply=True, rotate=True, translate=False, scale=False)


@command("removeJoint", *flags(""), undo=True)
def _remove_joint(c):
    for n in c.targets():
        parent = cmds.listRelatives(n, parent=True, fullPath=True)
        for k in cmds.listRelatives(n, children=True, type="transform", fullPath=True) or []:
            cmds.parent(k, parent[0]) if parent else cmds.parent(k, world=True)
        cmds.delete(n)


@command("mirrorJoint", *flags("mirrorXY:mxy::c mirrorYZ:myz::c mirrorXZ:mxz::c mirrorBehavior:mb::c searchReplace:sr:t2:c"), undo=True)
def _mirror_joint(c):
    axis = "z" if c.get("mirrorXY") else "y" if c.get("mirrorXZ") else "x"
    call = {"axis": axis, "behavior": bool(c.get("mirrorBehavior"))}
    if c.has("searchReplace"):
        call["searchReplace"] = list(c.get("searchReplace"))
    r = lila("mirrorJoints", _lila_name(c.targets()[0]), **call)
    out = r if isinstance(r, list) else [r]
    return [maya_name(x) for x in out]


# ---------------------------------------------------------------------------------------------- constraints

_AXES = {"x": "x", "y": "y", "z": "z"}


def _find_constraint(names, kind):
    """The constraint a query or edit means: named itself, or on the object named last."""
    for n in reversed(names):
        if not cmds.objExists(n):
            continue
        if cmds.objectType(n) == kind:
            return n
        kids = cmds.listRelatives(n, children=True, type=kind) or []
        if kids:
            return kids[0]
    return None


def _targets_of(node):
    """(element, target) of each target, in order."""
    out = []
    for attr in ("matrix", "scale"):
        if cmds.attributeQuery(f"targets.{attr}", node=node, exists=True):
            for i in cmds.getAttr(node + ".targets", multiIndices=True) or []:
                found = cmds.listConnections(f"{node}.targets[{i}].{attr}", source=True, destination=False)
                if found:
                    out.append((i, found[0]))
            return out
    return out


def alias(node, i, target):
    return f"{target.split('|')[-1].split(':')[-1]}W{i}"


def _alias_targets(node):
    for i, target in _targets_of(node):
        cmds.aliasAttr(alias(node, i, target), f"{node}.targets[{i}].weight")


_CONSTRAINT = """
    name:n:s:c weight:w:f:ceq maintainOffset:mo::ce targetList:tl::q weightAliasList:wal::q remove:rm::e layer:l:s:c
"""


def _constrain(c, kind, driven, call):
    names = c.picked(long=True)
    if c.query:
        node = _find_constraint(names, kind)
        if not node:
            return None
        if c.get("targetList"):
            return [t for _, t in _targets_of(node)] or None
        if c.get("weightAliasList"):
            return [alias(node, i, t) for i, t in _targets_of(node)] or None
        if c.has("weight"):
            wanted = [n for n in names if cmds.objExists(n) and cmds.objectType(n) != kind][:-1 if len(names) > 1 else None]
            values = [cmds.getAttr(f"{node}.targets[{i}].weight") for i, t in _targets_of(node)
                      if not wanted or t in [cmds.ls(w)[0] for w in wanted]]
            return values[0] if len(values) == 1 else values
        for f in ("aimVector", "upVector", "worldUpVector", "offset"):
            if c.get(f):
                return list(cmds.getAttr(f"{node}.{f}")[0])
        if c.get("worldUpType"):
            return cmds.getAttr(node + ".worldUpType", asString=True)
        if c.get("worldUpObject"):
            return cmds.listConnections(node + ".worldUpMatrix", source=True, destination=False)
        return None
    if c.edit:
        node = _find_constraint(names, kind)
        if not node:
            raise RuntimeError(f"{kind}: no constraint on {names[-1] if names else 'the selection'}")
        targets = [n for n in names if cmds.objExists(n) and cmds.objectType(n) != kind][:-1]
        if c.get("remove"):
            raise maya.unsupported(f"cmds.{kind}: flag 'remove'")
        if c.has("weight"):
            for i, t in _targets_of(node):
                if not targets or t in [cmds.ls(x)[0] for x in targets]:
                    cmds.setAttr(f"{node}.targets[{i}].weight", c.get("weight"))
        for f in ("aimVector", "upVector", "worldUpVector", "offset"):
            if c.has(f):
                cmds.setAttr(f"{node}.{f}", *c.get(f))
        if c.get("maintainOffset"):
            raise maya.unsupported(f"cmds.{kind}: flag 'maintainOffset' in edit mode")
        return None
    c.unsupported("layer")
    if len(names) < 2:
        raise RuntimeError(f"{kind}: Select at least one target and the object to constrain.")
    existing = _find_constraint([names[-1]], kind)
    skips = []
    for f in ("skip", "skipTranslate", "skipRotate"):
        axes = [a for a in (c.get(f) or []) if a != "none"]
        if axes:
            call[f] = axes
            skips += axes
    short = names[-1].split("|")[-1]
    call["name"] = free_name(c.get("name") or f"{short}_{kind}#")
    if c.has("weight"):
        call["weight"] = c.get("weight")
    call["maintainOffset"] = bool(c.get("maintainOffset"))
    r = lila(kind, *[_lila_name(n) for n in names], **call)
    node = r if isinstance(r, str) else (existing or r[0])
    _alias_targets(node)
    return [node]


@command("parentConstraint", *flags(_CONSTRAINT + "skipTranslate:st:s*:c skipRotate:sr:s*:c decompRotationToChild:dr::c createCache:cc:t2:e deleteCache:dc::e"), undo=True)
def _parent_constraint(c):
    c.unsupported("createCache", "deleteCache", "decompRotationToChild")
    return _constrain(c, "parentConstraint", "tr", {})


@command("pointConstraint", *flags(_CONSTRAINT + "skip:sk:s*:c offset:o:v:ceq"), undo=True)
def _point_constraint(c):
    return _constrain(c, "pointConstraint", "t", {"offset": list(c.get("offset"))} if c.has("offset") and not c.query else {})


@command("orientConstraint", *flags(_CONSTRAINT + "skip:sk:s*:c offset:o:v:ceq createCache:cc:t2:e deleteCache:dc::e"), undo=True)
def _orient_constraint(c):
    c.unsupported("createCache", "deleteCache")
    return _constrain(c, "orientConstraint", "r", {"offset": list(c.get("offset"))} if c.has("offset") and not c.query else {})


@command("aimConstraint", *flags(_CONSTRAINT + """
    skip:sk:s*:c offset:o:v:ceq aimVector:aim:v:ceq upVector:u:v:ceq worldUpType:wut:s:ceq worldUpVector:wu:v:ceq
    worldUpObject:wuo:s:ceq
    """), undo=True)
def _aim_constraint(c):
    call = {}
    if not c.query and not c.edit:
        for f in ("offset", "aimVector", "upVector", "worldUpVector"):
            if c.has(f):
                call[f] = list(c.get(f))
        if c.has("worldUpType"):
            kind = c.get("worldUpType")
            # The enum's index is as good as its name.
            if str(kind).isdigit():
                kind = ["scene", "object", "objectRotation", "vector", "none"][int(kind)]
            call["worldUpType"] = {"objectrotation": "objectRotation"}.get(kind, kind)
        if c.has("worldUpObject"):
            call["worldUpObject"] = _lila_name(c.get("worldUpObject"))
    return _constrain(c, "aimConstraint", "r", call)


def _weighted_node(c, kind, output, names):
    """scaleConstraint and poleVectorConstraint: plain nodes in Lila, wired here."""
    short = names[-1].split("|")[-1]
    node = cmds.createNode(kind, name=c.get("name") or f"{short}_{kind}#", skipSelect=True)
    return node


@command("scaleConstraint", *flags(_CONSTRAINT + "skip:sk:s*:c offset:o:v:ceq scaleCompensate:sc::c"), undo=True)
def _scale_constraint(c):
    c.unsupported("scaleCompensate")
    names = c.picked(long=True)
    if c.query or c.edit:
        return _constrain(c, "scaleConstraint", "s", {})
    if len(names) < 2:
        raise RuntimeError("scaleConstraint: Select at least one target and the object to constrain.")
    *targets, obj = names
    scale = list(cmds.getAttr(obj + ".scale")[0])
    existing = _find_constraint([obj], "scaleConstraint")
    node = existing or _weighted_node(c, "scaleConstraint", "constraintScale", names)
    start = len(_targets_of(node))
    for k, t in enumerate(targets):
        cmds.connectAttr(t + ".scale", f"{node}.targets[{start + k}].scale")
        cmds.setAttr(f"{node}.targets[{start + k}].weight", c.get("weight", 1.0))
    if not existing:
        cmds.setAttr(node + ".restScale", *scale)
        if c.has("offset"):
            cmds.setAttr(node + ".offset", *c.get("offset"))
        elif c.get("maintainOffset"):
            mean = [sum(cmds.getAttr(t + ".scale")[0][a] for t in targets) / len(targets) for a in range(3)]
            cmds.setAttr(node + ".offset", *[s / m if m else 1.0 for s, m in zip(scale, mean)])
        skip = set(c.get("skip") or [])
        for axis in "XYZ":
            if axis.lower() not in skip:
                cmds.connectAttr(f"{node}.constraintScale{axis}", f"{obj}.scale{axis}", force=True)
    _alias_targets(node)
    return [node]


@command("poleVectorConstraint", *flags(_CONSTRAINT), undo=True)
def _pole_vector(c):
    names = c.picked(long=True)
    if c.query or c.edit:
        return _constrain(c, "poleVectorConstraint", "p", {})
    *targets, handle = names
    node = _weighted_node(c, "poleVectorConstraint", "constraintTranslate", names)
    for k, t in enumerate(targets):
        cmds.connectAttr(t + ".worldMatrix[0]", f"{node}.targets[{k}].matrix")
        cmds.setAttr(f"{node}.targets[{k}].weight", c.get("weight", 1.0))
    start = cmds.listConnections(handle + ".startJoint", source=True, destination=False) if cmds.attributeQuery("startJoint", node=handle, exists=True) else None
    start = start or [_start_joint(handle)]
    up = cmds.listRelatives(start[0], parent=True, fullPath=True)
    if up:
        cmds.connectAttr(up[0] + ".worldMatrix[0]", node + ".pivotMatrix")
    # The pole is measured from where the chain starts, in the handle's parent space.
    cmds.setAttr(node + ".pivot", *cmds.getAttr(start[0] + ".translate")[0])
    above = cmds.listRelatives(handle, parent=True, fullPath=True)
    if above:
        cmds.connectAttr(above[0] + ".worldMatrix[0]", node + ".spaceMatrix")
    cmds.connectAttr(node + ".constraintTranslate", handle + ".poleVector", force=True)
    _alias_targets(node)
    return [node]


# ---------------------------------------------------------------------------------------------- IK


def _start_joint(handle):
    chain = _chain(handle)
    if not chain:
        raise RuntimeError(f"{handle} drives no joints")
    return chain[0]


def _chain(handle):
    joints = cmds.listConnections(handle, source=False, destination=True, type="joint") or []
    joints = [cmds.ls(j, long=True)[0] for j in dict.fromkeys(joints)]
    return sorted(joints, key=lambda p: p.count("|"))


@command("ikHandle", *flags("""
    name:n:s:ceq startJoint:sj:s:ceq endEffector:ee:s:ceq solver:sol:s:ceq curve:c:s:ceq createCurve:ccv::c parentCurve:pcv::c
    simplifyCurve:scv::c numSpans:ns:i:c rootOnCurve:roc::ce rootTwistMode:rtm::ceq twistType:tws:s:ceq priority:p:i:ceq
    weight:w:f:ceq positionWeight:pw:f:ceq sticky:s:s:ceq createRootAxis:cra::c snapCurve:snc::c jointList:jl::q
    exists:ex:s:q! autoPriority:ap::c freezeJoints:fj::c enableHandles:eh::e disableHandles:dh::e setupForRPsolver:srp::e
    forceSolver:fs::ceq snapHandleFlagToggle:shf::ceq snapHandleToEffector:see::e
    """), undo=True)
def _ik_handle(c):
    names = c.names()
    if c.query:
        n = (names or cmds.ls(selection=True))[0]
        if c.get("startJoint"):
            return _start_joint(n)
        if c.get("jointList"):
            return _chain(n)
        if c.get("endEffector"):
            return _effector(n)
        if c.get("solver"):
            kept = _lila.maya.get_meta(n, "solver")
            return kept or ("ikSplineSolver" if "Spline" in str(cmds.getAttr(n + ".ikSolver")) else "ikRPsolver")
        if c.get("curve"):
            return (cmds.listConnections(n + ".inCurve", source=True, destination=False, shapes=True) or [""])[0]
        if c.get("weight"):
            return cmds.getAttr(n + ".ikBlend")
        c.unsupported(*c.flags)
        return None
    if c.edit:
        n = (names or cmds.ls(selection=True))[0]
        if c.get("enableHandles"):
            cmds.setAttr(n + ".ikBlend", 1.0)
        if c.get("disableHandles"):
            cmds.setAttr(n + ".ikBlend", 0.0)
        c.unsupported(*[f for f in c.flags if f not in ("enableHandles", "disableHandles", "name")])
        return None
    picked = names or cmds.ls(selection=True, long=True)
    start = c.get("startJoint") or picked[0]
    end = c.get("endEffector") or picked[-1]
    if cmds.objectType(end) == "ikEffector" or _effector_joint(end):
        end = _effector_joint(end) or end
    solver = c.get("solver", "ikRPsolver")
    name = free_name(c.get("name") or "ikHandle#")
    if solver == "ikSplineSolver":
        return _spline_handle(c, start, end, name)
    if solver not in ("ikRPsolver", "ikSCsolver"):
        raise maya.unsupported(f"cmds.ikHandle: solver '{solver}'")
    count = len(_between_joints(start, end))
    if count != 3 and not (solver == "ikSCsolver" and count == 2):
        raise maya.unsupported(f"cmds.ikHandle: {solver} over {count} joints")
    if count != 3:
        raise maya.unsupported("cmds.ikHandle: ikSCsolver over 2 joints")
    bend = _bend(_between_joints(start, end)) if solver == "ikSCsolver" else None
    r = lila("ikHandle", startJoint=_lila_name(start), endEffector=_lila_name(end), name=name)
    node = r if isinstance(r, str) else r[0] if isinstance(r, list) else r["name"]
    effector = _make_effector(node, end)
    if solver == "ikSCsolver":
        _single_chain(maya_name(node), bend)
    return [maya_name(node), effector]


def _between_joints(start, end):
    """The chain from a joint down to one under it, both included."""
    for name in (start, end):
        if not cmds.ls(name):
            raise RuntimeError(f"No object matches name: {name}")
    chain = [cmds.ls(end, long=True)[0]]
    root = cmds.ls(start, long=True)[0]
    while chain[0] != root:
        up = cmds.listRelatives(chain[0], parent=True, fullPath=True)
        if not up:
            raise RuntimeError(f"ikHandle: {end} is not under {start}")
        chain.insert(0, up[0])
    return chain


def _bend(chain):
    """Where a three joint chain's middle points, off the line between its ends, in world space."""
    from maya._commands import vec

    a, b, c = (cmds.xform(j, query=True, worldSpace=True, translation=True) for j in chain)
    axis = vec.normal(vec.sub(c, a))
    out = vec.sub(vec.sub(b, a), vec.scale(axis, vec.dot(vec.sub(b, a), axis)))
    if vec.length(out) < 1e-9:
        raise RuntimeError("ikHandle: a straight chain has no plane for ikSCsolver to bend in")
    return vec.normal(out)


def _single_chain(handle, bend):
    """ikSCsolver: the bend plane turns with the handle. The pole vector is the rest bend carried by the handle's rotation."""
    from maya._commands import vec

    short = handle.split("|")[-1]
    world = vec.rotation_only(cmds.xform(handle, query=True, worldSpace=True, matrix=True))
    local = [vec.dot(bend, world[i * 4 : i * 4 + 3]) for i in range(3)]
    turn = cmds.createNode("composeMatrix", name=short + "_turn#", skipSelect=True)
    product = cmds.createNode("vectorProduct", name=short + "_bend#", skipSelect=True)
    cmds.setAttr(product + ".operation", 3)
    cmds.setAttr(product + ".input1", *local)
    cmds.connectAttr(handle + ".rotate", turn + ".inputRotate")
    cmds.connectAttr(handle + ".rotateOrder", turn + ".inputRotateOrder")
    cmds.connectAttr(turn + ".outputMatrix", product + ".matrix")
    cmds.connectAttr(product + ".output", handle + ".poleVector")
    for n in (turn, product):
        _lila.maya.set_meta(n, "helper", "singleChain")
    _lila.maya.set_meta(handle, "solver", "ikSCsolver")


def _make_effector(handle, end):
    """Lila's handles read the end joint directly, so the effector is a name scripts can hold and rename."""
    parent = cmds.listRelatives(end, parent=True, fullPath=True)
    node = cmds.createNode("transform", name="effector#", skipSelect=True, **({"parent": parent[0]} if parent else {}))
    _lila.maya.set_meta(cmds.ls(node, long=True)[0], "type", "ikEffector")
    cmds.addAttr(node, longName="effectorJoint", attributeType="message", hidden=True)
    cmds.connectAttr(end + ".message", node + ".effectorJoint")
    cmds.connectAttr(end + ".translate", node + ".translate")
    cmds.addAttr(node, longName="effectorHandle", attributeType="message", hidden=True)
    cmds.connectAttr(handle + ".message", node + ".effectorHandle")
    return node


def _effector_joint(node):
    if cmds.objExists(node) and cmds.attributeQuery("effectorJoint", node=node, exists=True):
        return (cmds.listConnections(node + ".effectorJoint", source=True, destination=False) or [None])[0]
    return None


def _effector(handle):
    for n in cmds.ls(type="ikEffector"):
        if cmds.ls(handle)[0] in (cmds.listConnections(n + ".effectorHandle", source=True, destination=False) or []):
            return n
    return None


def _spline_handle(c, start, end, name):
    created = c.get("createCurve", not c.has("curve"))
    chain = _between_joints(start, end)
    if created:
        points = [cmds.xform(j, query=True, worldSpace=True, translation=True) for j in chain]
        curve = cmds.curve(editPoint=points, degree=3 if len(points) > 3 else max(1, len(points) - 1))
    else:
        curve = c.get("curve")
        if cmds.objectType(curve, isAType="shape"):
            curve = cmds.listRelatives(curve, parent=True, fullPath=True)[0]
    r = lila("ikHandle", startJoint=_lila_name(start), endEffector=_lila_name(end), solver="spline", name=name)
    node = r if isinstance(r, str) else r[0]
    cmds.connectAttr(curve + ".worldSpace[0]", node + ".inCurve", force=True)
    out = [maya_name(node), _make_effector(node, end)]
    return out + [cmds.ls(curve)[0]] if created else out


# ---------------------------------------------------------------------------------------------- skinning


def mesh_shape(name):
    node = name.split(".")[0]
    if cmds.objectType(node) == "mesh":
        return node
    shapes = cmds.listRelatives(node, shapes=True, fullPath=True, type="mesh", noIntermediate=True) or []
    return shapes[0] if shapes else None


def skin_of(name):
    """The skinCluster a name means: itself, or the one on a mesh."""
    node = name.split(".")[0]
    if cmds.objectType(node) == "skinCluster":
        return node
    shape = mesh_shape(name)
    for h in (cmds.listHistory(shape, pruneDagObjects=True) or []) if shape else []:
        if cmds.objectType(h) == "skinCluster":
            return h
    return None


def influences(skin):
    """Influence joints in index order."""
    return [cmds.ls(_lila.maya.om_name(i, False, True))[0] for i in _lila.maya.skin_influences(_lila.maya.om_id(skin)[0])]


def _skinned(skin):
    found = _lila.maya.om_skin_geometry(_lila.maya.om_id(skin)[0])
    return [_lila.maya.om_name(i, s, True) for i, s in found]


@command("skinCluster", *flags("""
    name:n:s:c influence:inf:a:qce! geometry:g:s*:qe weightedInfluence:wi::q maximumInfluences:mi:i:ceq
    obeyMaxInfluences:omi::ceq normalizeWeights:nw:i:ceq toSelectedBones:tsb::c toSkeletonAndTransforms:tst::c
    bindMethod:bm:i:cq skinMethod:sm:i:ceq weightDistribution:wd:i:ceq dropoffRate:dr:f:ceq
    removeUnusedInfluence:rui::ce ignoreHierarchy:ih::c includeHiddenSelections:ihs::c addInfluence:ai:s*:e
    removeInfluence:ri:s*:e weight:wt:f:eq lockWeights:lw::ceq unbind:ub::e unbindKeepHistory:ubk::e
    ignoreBindPose:ibp::c moveJointsMode:mjm::e recacheBindMatrices:rbm::e forceNormalizeWeights:fnw::e
    selectInfluenceVerts:siv:s:e useGeometry:ug::ce baseShape:bsh:s:e heatmapFalloff:hmf:f:c frontOfChain:foc::c
    before:bf::ce after:af::ce prune:pr::ce deformerTools:dt::q
    """), undo=True)
def _skin_cluster(c):
    names = c.names()
    if c.query:
        skin = skin_of(names[0]) if names else None
        if not skin:
            return None
        if c.get("influence") or c.get("weightedInfluence"):
            return influences(skin) or None
        if c.get("geometry"):
            return _skinned(skin) and [cmds.ls(s)[0] for s in _skinned(skin)] or None
        if c.get("maximumInfluences"):
            return cmds.getAttr(skin + ".maxInfluences")
        if c.get("obeyMaxInfluences"):
            return True
        if c.get("normalizeWeights"):
            return int(cmds.getAttr(skin + ".normalizeWeights"))
        if c.get("skinMethod"):
            method = int(cmds.getAttr(skin + ".skinningMethod"))
            if method not in (0, 1):
                raise maya.unsupported("cmds.skinCluster: a skinning method Maya doesn't have (centres of rotation or direct delta mush)")
            return method
        if c.get("bindMethod"):
            return 0
        if c.has("lockWeights"):
            return bool(cmds.getAttr(_link(skin, names[-1]) + ".lockWeights"))
        c.unsupported(*c.flags)
        return None
    if c.edit:
        picked = names or cmds.ls(selection=True)
        return _skin_edit(c, skin_of(picked[0]) if picked else None)
    c.unsupported("ignoreHierarchy", "useGeometry", "weightDistribution" if c.get("weightDistribution") else "")
    picked = names or cmds.ls(selection=True, long=True)
    joints, geometry = [], []
    for n in picked:
        (joints if cmds.objectType(n.split(".")[0]) in ("joint",) or mesh_shape(n) is None else geometry).append(n)
    if not joints or not geometry:
        raise RuntimeError("skinCluster: select the influences and the geometry to bind.")
    if not c.get("toSelectedBones"):
        joints = list(dict.fromkeys([cmds.ls(j, long=True)[0] for j in joints] +
                                    [k for j in joints for k in cmds.listRelatives(j, allDescendents=True, type="joint", fullPath=True) or []]))
        for j in list(joints):
            up = cmds.listRelatives(j, parent=True, fullPath=True, type="joint")
            while up:
                for k in up + (cmds.listRelatives(up, allDescendents=True, type="joint", fullPath=True) or []):
                    if k not in joints:
                        joints.append(k)
                up = cmds.listRelatives(up[0], parent=True, fullPath=True, type="joint")
    call = {}
    if c.has("maximumInfluences"):
        call["maxInfluences"] = c.get("maximumInfluences")
    if c.has("dropoffRate"):
        call["dropoffRate"] = c.get("dropoffRate")
    methods = {0: "closest", 1: "hierarchy", 2: "heat", 3: "voxel"}
    if c.has("bindMethod") and c.get("bindMethod") in (2, 3):
        raise maya.unsupported(f"cmds.skinCluster: bindMethod {c.get('bindMethod')} ({methods[c.get('bindMethod')]})")
    if c.has("skinMethod"):
        if c.get("skinMethod") not in (0, 1):
            raise maya.unsupported(f"cmds.skinCluster: skinMethod {c.get('skinMethod')}")
        call["skinningMethod"] = ["linear", "dualQuaternion"][c.get("skinMethod")]
    if c.has("name"):
        call["name"] = c.get("name")
    out = []
    for g in geometry:
        call["name"] = free_name(c.get("name") or "skinCluster#")
        lila("skinCluster", *[_lila_name(j) for j in joints], _lila_name(mesh_shape(g)), **call)
        skin = skin_of(g)
        most = int(c.get("maximumInfluences", 2)) if c.get("obeyMaxInfluences", True) else len(influences(skin))
        _bind_weights(skin, mesh_shape(g), float(c.get("dropoffRate", 4.0)), max(1, most))
        lila("setAttr", skin + ".maxInfluences", int(c.get("maximumInfluences", 2)))
        cmds.setAttr(skin + ".heatmapFalloff", 0.0)
        out.append(skin)
    global _hierarchy_warned
    if c.get("bindMethod", 1) == 1 and not _hierarchy_warned:
        _hierarchy_warned = True
        cmds.warning("skinCluster binds to the nearest bones; which are related in the joint hierarchy isn't considered.")
    return out


_hierarchy_warned = False


def _bind_weights(skin, mesh, dropoff, most):
    """Weights by distance to each influence's bones, the segments to the influences parented under it."""
    import numpy as np

    joints = [cmds.ls(j, long=True)[0] for j in influences(skin)]
    at = {j: np.array(cmds.xform(j, query=True, worldSpace=True, translation=True)) for j in joints}
    points = np.array(cmds.xform(mesh + ".vtx[*]", query=True, worldSpace=True, translation=True)).reshape(-1, 3)
    columns = []
    for j in joints:
        d = np.linalg.norm(points - at[j], axis=1)
        for k in joints:
            if k.rpartition("|")[0] != j:
                continue
            bone = at[k] - at[j]
            length = bone @ bone
            if length > 0:
                t = np.clip((points - at[j]) @ bone / length, 0, 1)
                d = np.minimum(d, np.linalg.norm(points - (at[j] + t[:, None] * bone), axis=1))
        columns.append(d)
    d = np.maximum(np.stack(columns, axis=1), 1e-9)
    # Against the nearest bone, so no distance overflows the power.
    w = (d.min(axis=1, keepdims=True) / d) ** dropoff
    if most < len(joints):
        # A stable sort: of equally near bones, the first influences win.
        order = np.argsort(d, axis=1, kind="stable")
        np.put_along_axis(w, order[:, most:], 0.0, axis=1)
    w /= w.sum(axis=1, keepdims=True)
    _lila.maya.om_skin_set(_lila.maya.om_id(skin)[0], np.arange(len(points), dtype=np.uint32), np.arange(len(joints), dtype=np.uint32),
                           w.ravel(), False)


def _link(skin, joint):
    """The skinInfluence node carrying a joint, as a Lila name."""
    full = cmds.ls(joint, long=True)[0]
    wanted = _lila.maya.om_id(full)[0]
    for link, node in _lila.maya.skin_links(_lila.maya.om_id(skin)[0]):
        if node == wanted:
            return _lila.maya.om_name(link, False, True)
    raise RuntimeError(f"No influence object matches '{joint}'.")


def _skin_edit(c, skin):
    if not skin:
        raise RuntimeError("skinCluster: no skinCluster to edit")
    mesh = _skinned(skin)[0] if _skinned(skin) else None
    if c.get("unbind") or c.get("unbindKeepHistory"):
        c.unsupported("unbindKeepHistory")
        lila("removeModifier", skin)
        return None
    if c.has("addInfluence"):
        joints = c.get("addInfluence")
        weight = c.get("weight")
        before = None
        if weight not in (None, 0, 0.0):
            raise maya.unsupported("cmds.skinCluster: addInfluence with a weight")
        del before
        joints = joints if isinstance(joints, (list, tuple)) else [joints]
        if any(cmds.nodeType(j) != "joint" for j in joints):
            raise maya.unsupported("cmds.skinCluster: an influence that isn't a joint")
        lila("addInfluence", _lila_name(mesh), *[_lila_name(j) for j in joints])
        if c.get("lockWeights"):
            for j in joints:
                lila("setAttr", _link(skin, j) + ".lockWeights", True)
        return None
    if c.has("removeInfluence"):
        lila("removeInfluence", _lila_name(mesh), *[_lila_name(j) for j in c.get("removeInfluence")])
        return None
    if c.has("influence") and c.has("lockWeights"):
        joints = c.get("influence")
        for j in joints if isinstance(joints, (list, tuple)) else [joints]:
            lila("setAttr", _link(skin, j) + ".lockWeights", bool(c.get("lockWeights")))
        return None
    if c.has("normalizeWeights"):
        lila("setAttr", skin + ".normalizeWeights", c.get("normalizeWeights"))
    if c.has("skinMethod"):
        if c.get("skinMethod") not in (0, 1):
            raise maya.unsupported(f"cmds.skinCluster: skinMethod {c.get('skinMethod')}")
        lila("setAttr", skin + ".skinningMethod", c.get("skinMethod"))
    if c.has("maximumInfluences"):
        lila("setAttr", skin + ".maxInfluences", c.get("maximumInfluences"))
    if c.get("forceNormalizeWeights"):
        lila("normalizeWeights", _lila_name(mesh))
    if c.get("removeUnusedInfluence"):
        import numpy as np

        w = _lila.maya.om_skin_get(_lila.maya.om_id(skin)[0])
        unused = [j for j, used in zip(influences(skin), np.any(w > 0, axis=0)) if not used]
        if unused:
            lila("removeInfluence", _lila_name(mesh), *[_lila_name(j) for j in unused])
    if c.get("recacheBindMatrices"):
        raise maya.unsupported("cmds.skinCluster: flag 'recacheBindMatrices'")
    if c.has("selectInfluenceVerts"):
        import numpy as np

        w = _lila.maya.om_skin_get(_lila.maya.om_id(skin)[0])
        col = influences(skin).index(cmds.ls(c.get("selectInfluenceVerts"))[0])
        node = cmds.listRelatives(mesh, parent=True, fullPath=True)[0]
        cmds.select([f"{node}.vtx[{i}]" for i in np.nonzero(w[:, col] > 0)[0]], replace=True)
    c.unsupported("geometry", "baseShape", "moveJointsMode", "useGeometry", "before", "after", "prune")
    return None


def vertices(comps):
    """Vertex ids a list of components (or whole meshes) covers."""
    out = []
    for n in comps:
        if "." not in n:
            shape = mesh_shape(n)
            out += range(cmds.polyEvaluate(shape, vertex=True))
            continue
        kind = n.split(".")[1].split("[")[0]
        if kind != "vtx":
            n = cmds.polyListComponentConversion(n, toVertex=True)
        out += [int(v[v.rindex("[") + 1 : -1]) for v in cmds.ls(n, flatten=True)]
    return list(dict.fromkeys(out))


_weight_tables = {}


def _skin_table(ident):
    """A skin's weights, points by influences, read again only after the scene changes. Read-only: copy to change it."""
    version = _lila.maya.edit_version()
    cached = _weight_tables.get(ident)
    if cached is None or cached[0] != version:
        table = _lila.maya.om_skin_get(ident)
        table.flags.writeable = False
        if len(_weight_tables) > 64:
            _weight_tables.clear()
        cached = _weight_tables[ident] = (version, table)
    return cached[1]


@command("skinPercent", *flags("""
    transformValue:tv:t2*:c transform:t:s:cq! value:v::cq normalize:nrm::c relative:r::c zeroRemainingInfluences:zri::c
    pruneWeights:prw:f:c ignoreBelow:ib:f:cq! resetToDefault:rtd::c transformMoveWeights:tmw:s*:c
    """), undo=True)
def _skin_percent(c):
    import numpy as np

    names = c.names()
    skin, comps = names[0], names[1:] or cmds.ls(selection=True)
    ident = _lila.maya.om_id(skin)[0]
    joints = influences(skin)
    ids = vertices(comps)
    if c.query:
        rows = _lila.maya.om_skin_rows(ident, np.asarray(ids, dtype=np.uint32))
        mean = rows.mean(axis=0) if len(ids) else np.zeros(len(joints))
        below = c.get("ignoreBelow", -1.0)
        if c.get("transform") and c.get("transform") is not True:
            return float(mean[joints.index(cmds.ls(c.get("transform"))[0])])
        if c.get("transform") is True or (c.has("transform") and not c.get("value")):
            return [j for j, m in zip(joints, mean) if m > below and (below >= 0 or True)]
        return [float(m) for m in mean if m > below]
    c.unsupported("resetToDefault", "transformMoveWeights")
    if c.has("transformValue"):
        pairs = c.get("transformValue")
        cols = [joints.index(cmds.ls(j)[0]) for j, _ in pairs]
        values = np.array([[float(v) for _, v in pairs]] * len(ids))
        if c.get("relative"):
            values = _skin_table(ident)[np.ix_(ids, cols)] + values
        if c.get("zeroRemainingInfluences"):
            full = np.zeros((len(ids), len(joints)))
            full[:, cols] = values
            _lila.maya.om_skin_set(ident, np.array(ids, np.uint32), np.arange(len(joints), dtype=np.uint32), full, c.get("normalize", True) is not False)
        else:
            _lila.maya.om_skin_set(ident, np.array(ids, np.uint32), np.array(cols, np.uint32), values, c.get("normalize", True) is not False)
    if c.has("pruneWeights"):
        rows = _skin_table(ident)[ids].copy()
        rows[rows < c.get("pruneWeights")] = 0.0
        _lila.maya.om_skin_set(ident, np.array(ids, np.uint32), np.arange(len(joints), dtype=np.uint32), rows, c.get("normalize", True) is not False)
    elif c.get("normalize") and not c.has("transformValue"):
        _lila.maya.om_skin_set(ident, np.array(ids, np.uint32), np.arange(len(joints), dtype=np.uint32), _skin_table(ident)[ids].copy(), True)
    return None


@command("copySkinWeights", *flags("""
    sourceSkin:ss:s:c destinationSkin:ds:s:c surfaceAssociation:sa:s:c influenceAssociation:ia:s*:c noMirror:nm::c
    mirrorMode:mm:s:c mirrorInverse:mi::c normalize:nr::c smooth:sm::c uvSpace:uv:t2:c sampleSpace:spa:i:c
    """), undo=True)
def _copy_skin(c):
    c.unsupported("uvSpace", "smooth")
    names = c.picked()
    source = c.get("sourceSkin") or skin_of(names[0])
    target = c.get("destinationSkin") or skin_of(names[-1])
    if not source or not target or not _skinned(source) or not _skinned(target):
        raise RuntimeError("copySkinWeights: give a skinned source and destination")
    a, b = _skinned(source)[0], _skinned(target)[0]
    if not c.get("noMirror") and (c.has("mirrorMode") or source == target):
        axis = {"YZ": "x", "XZ": "y", "XY": "z"}[c.get("mirrorMode", "YZ")]
        lila("mirrorSkinWeights", _lila_name(a), axis=axis)
        return None
    for j in influences(source):
        if j not in influences(target):
            lila("addInfluence", _lila_name(b), _lila_name(j))
    lila("copySkinWeights", _lila_name(a), _lila_name(b))
    return None


@command("dagPose", *flags("""
    save:s::c restore:r::c bindPose:bp::cq global:g::c name:n:s:cq selection:sl::c reset:rs::e addToPose:a::e
    members:m::q atPose:ap::q worldParent:wp::ceq ignoreDetails:igd::q
    """), undo=True)
def _dag_pose(c):
    names = c.names()
    if c.query:
        if c.get("bindPose"):
            poses = [p for p in cmds.ls(type="dagPose")]
            return poses or None
        if c.get("members"):
            return [m for m, _ in _pose(names[0])] or None
        c.unsupported(*c.flags)
    if c.get("save"):
        nodes = c.targets()
        node = cmds.createNode("dagPose", name=c.get("name") or ("bindPose#" if c.get("bindPose") else "dagPose#"), skipSelect=True)
        _lila.maya.set_meta(node, "pose", [[cmds.ls(n, long=True)[0], cmds.getAttr(n + ".matrix")] for n in nodes])
        return node
    if c.get("restore"):
        poses = [n for n in names if cmds.objExists(n) and cmds.objectType(n) == "dagPose"] or cmds.ls(type="dagPose")[:1]
        if poses:
            for n, m in _pose(poses[0]):
                if cmds.objExists(n):
                    cmds.xform(n, matrix=m)
            return None
        for mesh in cmds.ls(type="skinCluster"):
            for s in _skinned(mesh):
                lila("goToBindPose", _lila_name(s))
        return None
    c.unsupported(*c.flags)


def _pose(node):
    return _lila.maya.get_meta(node, "pose") or []


# ---------------------------------------------------------------------------------------------- blend shapes


@command("blendShape", *flags("""
    name:n:s:c target:t:a*:ceq weight:w:t2*:ceq geometry:g:s*:eq frontOfChain:foc::c before:bf::c after:af::c
    origin:o:s:c topologyCheck:tc::ce weightCount:wc:i:ceq inBetween:ib::e inBetweenType:ibt:s:e remove:rm::e
    parallel:par::c split:sp::c exclusive:ex:s:c normalizationGroups:ng::q tangentSpace:ts::ce resetTargetDelta:rtd:t2*:e
    envelope:en:f:ceq automatic:at::c mergeTarget:mgt:a*:e suppressDialog:sd::e
    """), undo=True)
def _blend_shape(c):
    names = c.names()
    if c.query:
        node = _blend(names[0])
        targets = _targets(node)
        if c.get("target"):
            return targets or None
        if c.get("weight"):
            return [cmds.getAttr(f"{node}.{t}") for t in targets] or None
        if c.get("geometry"):
            return [cmds.ls(s)[0] for s in _skinned(node)] or None
        if c.get("weightCount"):
            return len(targets)
        if c.get("envelope"):
            return cmds.getAttr(node + ".envelope")
        c.unsupported(*c.flags)
        return None
    c.unsupported("inBetween", "split", "tangentSpace", "automatic", "mergeTarget", "resetTargetDelta", "parallel")
    if c.edit:
        node = _blend(names[0])
        if c.has("target"):
            for spec in _specs(c.get("target")):
                base, index, target, full = spec
                if c.get("remove"):
                    lila("removeMorphTarget", _morph_target(node, target))
                else:
                    lila("addMorphTarget", node, _lila_short(mesh_shape(target)), live=True)
                    _alias_morphs(node)
        if c.has("weight"):
            targets = _targets(node)
            for i, w in c.get("weight"):
                cmds.setAttr(f"{node}.{targets[int(i)]}", float(w))
        if c.has("envelope"):
            cmds.setAttr(node + ".envelope", c.get("envelope"))
        return None
    picked = names or cmds.ls(selection=True, long=True)
    call = {"live": True}
    if c.has("name"):
        call["name"] = c.get("name")
    r = lila("morph", *[_lila_short(mesh_shape(n)) for n in picked], **call)
    node = r if isinstance(r, str) else r.get("name") if isinstance(r, dict) else r[0]
    _alias_morphs(node)
    for i, w in c.get("weight") or []:
        cmds.setAttr(f"{node}.{_targets(node)[int(i)]}", float(w))
    return [node]


def _blend(name):
    if cmds.objectType(name.split(".")[0]) == "blendShape":
        return name.split(".")[0]
    for h in cmds.listHistory(name, pruneDagObjects=True) or []:
        if cmds.objectType(h) == "blendShape":
            return h
    raise RuntimeError(f"No blendShape on {name}")


def _specs(targets):
    flat = list(targets)
    if flat and not isinstance(flat[0], (list, tuple)):
        flat = [flat]
    return [tuple(t)[:4] for t in flat]


def _morphs(node):
    """(target node as Lila names it, target name) in index order."""
    found = lila("morphTargets", node) or []
    return [(t.get("node") or t.get("path") or t["name"], t["name"]) for t in found]


def _targets(node):
    return [name for _, name in _morphs(node)]


def _morph_target(node, name):
    short = name.split("|")[-1]
    found = [n for n, t in _morphs(node) if t == short]
    if not found:
        raise RuntimeError(f"blendShape: {node} has no target {name}")
    return found[0]


def _alias_morphs(node):
    _lila.maya.set_meta(node, "morphs", [[n, t] for n, t in _morphs(node)])


# ---------------------------------------------------------------------------------------------- other deformers


def _deform(c, kind, default, **extra):
    picked = c.targets()
    meshes = [_lila_name(mesh_shape(n)) for n in picked if mesh_shape(n)]
    if not meshes:
        raise RuntimeError(f"{c.name}: no geometry to deform")
    if "name" not in extra and default.endswith("#"):
        extra["name"] = free_name(default)
    before = set(cmds.ls())
    r = lila(kind, *meshes, **extra)
    new = [n for n in cmds.ls() if n not in before]
    return r, new


@command("deltaMush", *flags("name:n:s:c smoothingIterations:si:i:ceq smoothingStep:ss:f:ceq pinBorderVertices:pbv::ceq envelope:en:f:ceq geometry:g:s*:eq"), undo=True)
def _delta_mush(c):
    attrs = {"smoothingIterations": "iterations", "smoothingStep": "smoothStep", "pinBorderVertices": "pinBorders", "envelope": "envelope"}
    names = c.names()
    if c.query:
        for f, a in attrs.items():
            if c.get(f):
                return cmds.getAttr(f"{names[0]}.{a}")
        return None
    node = names[0] if c.edit else None
    if not c.edit:
        _, new = _deform(c, "deltaMush", "deltaMush#", **({"name": c.get("name")} if c.has("name") else {}))
        node = next(n for n in new if cmds.objectType(n) == "deltaMush")
    for f, a in attrs.items():
        if c.has(f):
            cmds.setAttr(f"{node}.{a}", c.get(f))
    return [node] if not c.edit else None


@command("cluster", *flags("""
    name:n:s:c weightedNode:wn:t2:ceq relative:rel::ceq bindState:bs::c envelope:en:f:ceq frontOfChain:foc::c
    geometry:g:s*:eq resetGeometry:rg::e before:bf::c after:af::c
    """), undo=True)
def _cluster(c):
    c.unsupported("weightedNode", "relative", "bindState", "resetGeometry", "geometry")
    if c.query:
        return cmds.getAttr(c.names()[0] + ".envelope") if c.get("envelope") else None
    if c.edit:
        if c.has("envelope"):
            cmds.setAttr(c.names()[0] + ".envelope", c.get("envelope"))
        return None
    picked = c.targets()
    shapes = {}
    for p in picked:
        node, _, part = p.partition(".")
        found = [x for x in cmds.ls(node, dagObjects=True, long=True, noIntermediate=True) if cmds.objectType(x) in ("mesh", "nurbsCurve")]
        if not found:
            raise maya.unsupported(f"cmds.cluster on '{cmds.objectType(node)}'")
        for shape in found:
            ids = shapes.setdefault(shape, [])
            if part:
                kind = part.split("[")[0]
                ids += vertices([p]) if cmds.objectType(shape) == "mesh" else [int(v[v.rindex("[") + 1 : -1]) for v in cmds.ls(p, flatten=True)]
                if kind not in ("cv", "vtx", "f", "e", "pt", "cp"):
                    raise maya.unsupported(f"cmds.cluster on {kind}[]")
    points = []
    for shape, ids in shapes.items():
        if not ids:
            kind = "vtx" if cmds.objectType(shape) == "mesh" else "cv"
            flat = cmds.xform(f"{shape}.{kind}[*]", query=True, worldSpace=True, translation=True)
        else:
            kind = "vtx" if cmds.objectType(shape) == "mesh" else "cv"
            flat = [x for i in ids for x in cmds.pointPosition(f"{shape}.{kind}[{i}]", world=True)]
        points += [flat[i : i + 3] for i in range(0, len(flat), 3)]
    # The handle's pivot is the middle of what it moves; its channels rest at zero.
    lo, hi = [min(p[i] for p in points) for i in range(3)], [max(p[i] for p in points) for i in range(3)]
    middle = [(x + y) / 2 for x, y in zip(lo, hi)]
    name = free_name(c.get("name") or "cluster#")
    handle = cmds.createNode("transform", name=name + "Handle", skipSelect=True)
    cmds.setAttr(handle + ".rotatePivot", *middle)
    cmds.setAttr(handle + ".scalePivot", *middle)
    node = None
    for shape, ids in shapes.items():
        made = _lila.maya.cluster(shape, cmds.ls(handle, long=True)[0], ids, name)
        node = node or made
    if c.has("envelope"):
        cmds.setAttr(node + ".envelope", c.get("envelope"))
    cmds.select(handle, replace=True)
    return [node, handle]


@command("reorderDeformers", *flags("name:n:s:c"), undo=True)
def _reorder_deformers(c):
    """Puts the second deformer directly after the first in the history order, so it deforms just before it."""
    names = c.names()
    if len(names) < 2:
        raise RuntimeError("reorderDeformers: expected two deformers")
    first, second, shapes = names[0], names[1], names[2:] or cmds.ls(selection=True)
    if not shapes:
        raise RuntimeError("reorderDeformers: no geometry given")
    for shape in shapes:
        mesh = mesh_shape(shape)
        if not mesh:
            raise maya.unsupported(f"cmds.reorderDeformers: deformers on '{shape}'")
        applied = [m["name"] for m in lila("modifierStack", _lila_name(mesh))["modifiers"]]
        a, b = _lila_short(first), _lila_short(second)
        for d, given in ((a, first), (b, second)):
            if d not in applied:
                raise RuntimeError(f"reorderDeformers: '{given}' does not deform '{shape}'")
        order = [m for m in applied if m != b]
        order.insert(order.index(a), b)
        steps = order.index(b) - applied.index(b)
        if steps:
            lila("moveModifier", b, by=steps)
    return None


@command("lattice", *flags("""
    name:n:s:c divisions:dv:t3:ceq objectCentered:oc::c ldivisions:ldv:t3:ceq outsideLattice:ol:i:ceq geometry:g:s*:eq
    position:pos:v:c scale:s:v:c removeTweaks:rt::e latticeReset:lr::e frontOfChain:foc::c
    """), undo=True)
def _lattice(c):
    c.unsupported("ldivisions", "outsideLattice", "geometry", "removeTweaks", "latticeReset")
    if c.has("objectCentered") and not c.get("objectCentered"):
        raise maya.unsupported("cmds.lattice: a lattice not centred on its objects")
    if c.query:
        if c.get("divisions"):
            cage = cmds.listConnections(c.names()[0] + ".lattice", shapes=True)[0]
            return [cmds.getAttr(f"{cage}.{a}Divisions") for a in "stu"]
        return None
    if c.edit:
        return None
    name = free_name(c.get("name") or "ffd#")
    r, _ = _deform(c, "lattice", "ffd1", divisions=[n - 1 for n in c.get("divisions", (2, 5, 2))], name=name + "Lattice")
    cage, *ffds = r
    ffds[0] = cmds.rename(ffds[0], name)
    cage = maya_name(cage)
    # The base is the lattice's rest box: moving the lattice away from it deforms, moving both together doesn't.
    base = cmds.createNode("transform", name=name + "Base", skipSelect=True)
    shape = cmds.createNode("baseLattice", name=name + "BaseShape", parent=base, skipSelect=True)
    cmds.xform(base, worldSpace=True, matrix=cmds.xform(cage, query=True, worldSpace=True, matrix=True))
    for ffd in ffds:
        cmds.connectAttr(shape + ".worldMatrix[0]", ffd + ".baseMatrix")
    for node in (cage, base):
        if c.has("position"):
            cmds.xform(node, worldSpace=True, translation=list(c.get("position")))
        if c.has("scale"):
            cmds.xform(node, scale=list(c.get("scale")))
    return [ffds[0], cage, base]


@command("nonLinear", *flags("type:typ:s:c name:n:s:c defaultScale:ds::c geometry:g:s*:eq"), undo=True)
def _nonlinear(c):
    c.unsupported("geometry", "defaultScale")
    r, _ = _deform(c, "nonlinear", c.get("type", "bend") + "#", type=c.get("type", "bend"), **({"name": c.get("name")} if c.has("name") else {}))
    handle, *nodes = r
    return [nodes[0], cmds.rename(maya_name(handle), maya_name(nodes[0]) + "Handle")]


@command("softMod", *flags("name:n:s:c falloffRadius:fr:f:ceq falloffCenter:fc:v:ceq weightedNode:wn:t2:c envelope:en:f:ceq"), undo=True)
def _soft_mod(c):
    c.unsupported("weightedNode")
    values = ("falloffRadius", "falloffCenter", "envelope")
    if c.query:
        asked = next((f for f in values if c.get(f)), None)
        if asked is None:
            c.unsupported(*c.flags)
            return None
        v = cmds.getAttr(f"{c.names()[0]}.{asked}")
        return list(v[0]) if asked == "falloffCenter" else v
    if c.edit:
        node = c.names()[0]
    else:
        r, _ = _deform(c, "softMod", "softMod#", **({"name": c.get("name")} if c.has("name") else {}))
        handle, *nodes = r
        node = nodes[0]
    for f in values:
        if c.has(f):
            cmds.setAttr(f"{node}.{f}", *(c.get(f) if f == "falloffCenter" else [c.get(f)]))
    return None if c.edit else [node, cmds.rename(maya_name(handle), maya_name(node) + "Handle")]


@command("deformer", *flags("type:typ:s:c name:n:s:c geometry:g:s*:eq geometryIndices:gi::q remove:rm::e before:bf::c after:af::c frontOfChain:foc::c"), undo=True)
def _deformer(c):
    names = c.names()
    if c.query and c.get("geometry"):
        return [cmds.ls(s)[0] for s in _skinned(names[0])] or None
    if c.query and c.get("geometryIndices"):
        return list(range(len(_skinned(names[0])))) or None
    if c.edit:
        c.unsupported("geometry", "remove")
        return None
    known = {"deltaMush": "deltaMush", "wrap": "wrap", "softMod": "softMod"}
    if c.get("type") not in known:
        raise maya.unsupported(f"cmds.deformer: type '{c.get('type')}'")
    return getattr(cmds, known[c.get("type")])(*names, **({"name": c.get("name")} if c.has("name") else {}))


@command("percent", *flags("value:v:f:cq relative:r::c multiplyPercent:mp::c addPercent:ap::c dropoffPosition:dp:v:c"), undo=True)
def _percent(c):
    names = c.names()
    node, ids = names[0], vertices(names[1:] or cmds.ls(selection=True))
    w = lila("deformerWeights", node) or []
    if c.query:
        return [float(w[i]) if i < len(w) else 1.0 for i in ids]
    c.unsupported("dropoffPosition", "relative")
    value = c.get("value", 1.0)
    if c.get("multiplyPercent") or c.get("addPercent"):
        # Each point's weight times the value, or plus it.
        whole = list(w) + [1.0] * (max(ids, default=-1) + 1 - len(w))
        for i in ids:
            whole[i] = whole[i] * value if c.get("multiplyPercent") else whole[i] + value
        lila("setDeformerWeights", node, weights=whole)
        return None
    lila("setDeformerWeights", node, points=ids, value=value)
    return None


@command("expression", *flags("""
    name:n:s:ceq string:s:s:ceq object:o:s:ceq alwaysEvaluate:ae::ceq unitConversion:uc:s:ceq animated:an:i:ceq
    timeDependent:td::ceq safe:sf::ceq
    """), undo=True)
def _expression(c):
    names = c.names()
    if c.query:
        if c.get("string"):
            return _lila.maya.get_meta(names[0], "mel") or ""
        if c.get("name"):
            return names[0]
        return None
    text = c.get("string")
    if c.edit:
        if text is not None:
            from maya._commands import expr

            expr.assign(names[0], text)
        return None
    from maya._commands import expr

    return expr.create(c.get("name") or "expression#", text or "", c.get("object"))


@command("setDrivenKeyframe", *flags("""
    attribute:at:s*:c currentDriver:cd:s:cq driverValue:dv:f:c value:v:f:c inTangentType:itt:s:c outTangentType:ott:s:c
    insert:i::c insertBlend:ib::c driven:dn::q driver:dr::q hierarchy:hi:s:c
    """), undo=True)
def _sdk(c):
    from maya._commands.anim import plugs_of

    names = c.targets()
    if c.query:
        c.unsupported(*c.flags)
    driver = c.get("currentDriver")
    if not driver:
        raise RuntimeError("setDrivenKeyframe: no current driver")
    at = c.get("driverValue")
    if at is None:
        at = cmds.getAttr(driver)
        if not isinstance(at, (int, float)):
            raise RuntimeError(f"setDrivenKeyframe: the driver {driver} is not a single number")
    for p in plugs_of(names, c.get("attribute") or []):
        value = c.get("value")
        if value is None:
            value = cmds.getAttr(p)
            if not isinstance(value, (int, float)):
                raise RuntimeError(f"setDrivenKeyframe: {p} is not a single number")
        _driven_key(p, driver, float(at), float(value), c.get("inTangentType"), c.get("outTangentType"))
    return len(names)


def _driver_of(curve):
    found = cmds.listConnections(curve + ".input", source=True, destination=False, plugs=True)
    return found[0] if found else None


def _same_plug(a, b):
    return _lila.maya.lila_plug(a) == _lila.maya.lila_plug(b)


def _driven_curves(plug):
    """Driven curves on a plug: feeding it, or through a blendWeighted adding several up."""
    out = []
    for n in cmds.listConnections(plug, source=True, destination=False) or []:
        if cmds.objectType(n).startswith("animCurveU"):
            out.append(n)
        elif cmds.objectType(n) == "blendWeighted":
            out += [m for m in cmds.listConnections(n, source=True, destination=False) or [] if cmds.objectType(m).startswith("animCurveU")]
    return out


def _driven_key(plug, driver, at, value, itt, ott):
    from maya._commands import anim

    curve = next((k for k in _driven_curves(plug) if _driver_of(k) and _same_plug(_driver_of(k), driver)), None)
    if curve is None:
        node, attr = plug.split(".", 1)
        kind = {"doubleLinear": "UL", "doubleAngle": "UA", "time": "UT"}.get(cmds.getAttr(plug, type=True), "UU")
        curve = cmds.createNode("animCurve" + kind, name=f"{node.split('|')[-1].split(':')[-1]}_{attr.replace('.', '_').replace('[', '').replace(']', '')}#", skipSelect=True)
        feeding = cmds.listConnections(plug, source=True, destination=False, plugs=True)
        if feeding:
            # A second driver adds to the first, as Maya blends them.
            first = feeding[0].split(".")[0]
            if cmds.objectType(first) == "blendWeighted":
                blend = first
            else:
                cmds.disconnectAttr(feeding[0], plug)
                blend = cmds.createNode("blendWeighted", skipSelect=True)
                cmds.connectAttr(feeding[0], blend + ".input[0]")
                cmds.connectAttr(blend + ".output", plug)
            used = cmds.getAttr(blend + ".input", multiIndices=True) or []
            cmds.connectAttr(curve + ".output", f"{blend}.input[{max(used, default=-1) + 1}]")
        else:
            cmds.connectAttr(curve + ".output", plug)
        cmds.connectAttr(driver, curve + ".input")
    keys = anim.Curve(curve)
    k = keys.at(at)
    if k is None:
        k = {"t": at, "v": value}
        keys.keys.append(k)
    k["v"] = value
    for side, kind in (("in", itt), ("out", ott)):
        anim._mark(k, side, anim.TANGENTS.get(kind or "auto") or "auto")
    keys.write()
