"""MFnAnimCurve, MAnimControl, MAnimCurveChange and MAnimUtil, over the keyframe commands."""

import bisect

from .attrs import info_of
from .consts import MFn
from .core import Api, cmds, prim, strings, unsupported
from .fn import MFnDependencyNode
from .mods import Chunk
from .nodes import MDagPath, MSelectionList, make_object, node_ref, ref_of
from .plugs import MPlug, plug_named
from .units import MAngle, MTime, angle_ui, distance_ui, ui_time

_TYPES = ["animCurveTA", "animCurveTL", "animCurveTT", "animCurveTU", "animCurveUA", "animCurveUL", "animCurveUT", "animCurveUU"]
_TANGENTS = {
    0: "global", 1: "fixed", 2: "linear", 3: "flat", 4: "spline", 5: "step", 6: "slow", 7: "fast", 8: "clamped", 9: "plateau",
    10: "stepnext", 11: "auto", 26: "autoease", 27: "automix", 28: "autocustom",
}  # fmt: skip
_TANGENT_NUMBERS = {v: k for k, v in _TANGENTS.items()}
_INFINITY = {0: "constant", 1: "linear", 3: "cycle", 4: "cycleRelative", 5: "oscillate"}


class MAnimCurveChange(Api):
    """The edits made through it, to undo and redo as one."""

    def __init__(self):
        self._edits = []
        self._undone = False

    def _run(self, do, snapshot):
        before = snapshot()
        do()
        self._edits.append((before, snapshot(), snapshot.restore))

    def undoIt(self):
        if not self._undone:
            for before, _, restore in reversed(self._edits):
                restore(before)
            self._undone = True
        return self

    def redoIt(self):
        if self._undone:
            for _, after, restore in self._edits:
                restore(after)
            self._undone = False
        return self

    def isInteractive(self):
        return False

    def setInteractive(self, on):
        return self

    def clear(self):
        self._edits = []


class _Snapshot:
    """A curve's keys and tangents, whole."""

    def __init__(self, fn):
        self.fn = fn

    def __call__(self):
        fn = self.fn
        keys = []
        for i in range(fn.numKeys):
            keys.append(
                (fn._inputs()[i], fn._values()[i], fn._tangent(i, "inTangentType"), fn._tangent(i, "outTangentType"),
                 fn._tangent(i, "inAngle"), fn._tangent(i, "outAngle"))
            )  # fmt: skip
        return keys

    def restore(self, keys):
        fn = self.fn
        for t, v, i, o, ia, oa in keys:
            fn._key(t, v, i, o)
        fn._drop_others([k[0] for k in keys])
        for k, (t, v, i, o, ia, oa) in enumerate(keys):
            if "fixed" in (i, o):
                fn._put_tangent(k, inAngle=ia, outAngle=oa)
                fn._put_tangent(k, inTangentType=i, outTangentType=o)


class MFnAnimCurve(MFnDependencyNode):
    _type = "kAnimCurve"
    (kTangentGlobal, kTangentFixed, kTangentLinear, kTangentFlat, kTangentSmooth, kTangentStep, kTangentSlow, kTangentFast,
     kTangentClamped, kTangentPlateau, kTangentStepNext, kTangentAuto) = range(12)  # fmt: skip
    kTangentAutoEase, kTangentAutoMix, kTangentAutoCustom, kTangentTypeCount = 26, 27, 28, 29
    (kAnimCurveTA, kAnimCurveTL, kAnimCurveTT, kAnimCurveTU, kAnimCurveUA, kAnimCurveUL, kAnimCurveUT, kAnimCurveUU,
     kAnimCurveUnknown) = range(9)  # fmt: skip
    kConstant, kLinear, kCycle, kCycleRelative, kOscillate = 0, 1, 3, 4, 5

    def setObject(self, obj):
        if isinstance(obj, MPlug):
            src = [p for p in obj.connectedTo(True, False) if MFn.kAnimCurve in p._r.fns()]
            if not src:
                raise ValueError("(kInvalidParameter): The plug has no anim curve")
            self._r = src[0]._r
            return self
        return super().setObject(obj)

    # Keys are addressed by index, (i, i).

    def _keys(self, **query):
        return strings(cmds.keyframe(self._cmd(), query=True, **query))

    @property
    def _unitless(self):
        return self.animCurveType >= self.kAnimCurveUA

    @property
    def animCurveType(self):
        t = self._need().type()
        return _TYPES.index(t) if t in _TYPES else self.kAnimCurveUnknown

    @property
    def isTimeInput(self):
        return not self._unitless

    @property
    def isUnitlessInput(self):
        return self._unitless

    @property
    def numKeys(self):
        return int(cmds.keyframe(self._cmd(), query=True, keyframeCount=True) or 0)

    @property
    def isStatic(self):
        v = self._values()
        return all(abs(x - v[0]) < 1e-12 for x in v)

    def _inputs(self):
        return self._keys(**({"floatChange": True} if self._unitless else {"timeChange": True}))

    def _values(self):
        """Values as commands give them."""
        return self._keys(valueChange=True)

    def _scale(self):
        k = self.animCurveType % 4
        return angle_ui() if k == 0 else distance_ui() if k == 1 else MTime(1.0, MTime.uiUnit()).asUnits(MTime.kSeconds) if k == 2 else 1.0

    def _check(self, i):
        if not 0 <= i < self.numKeys:
            raise IndexError("(kInvalidParameter): Argument is out of range")
        return i

    def input(self, i):
        self._check(i)
        v = self._inputs()[i]
        return v if self._unitless else self._ns.MTime(v, MTime.uiUnit())

    def value(self, i):
        self._check(i)
        return self._values()[i] * self._scale()

    def _range(self, i):
        return {"index": (i, i)}

    def _edit(self, change, do):
        if change is None:
            do()
        else:
            change._run(do, _Snapshot(self))

    def setValue(self, i, value, change=None):
        self._check(i)
        self._edit(change, lambda: cmds.keyframe(self._cmd(), edit=True, valueChange=value / self._scale(), absolute=True, **self._range(i)))
        return self

    def setInput(self, i, at, change=None):
        self._check(i)
        flag = {"floatChange": float(at)} if self._unitless else {"timeChange": ui_time(at)}
        self._edit(change, lambda: cmds.keyframe(self._cmd(), edit=True, absolute=True, **flag, **self._range(i)))
        return self

    def _time_flag(self, at):
        return {"float": (at, at)} if self._unitless else {"time": (at, at)}

    def _key(self, at, value, tan_in=None, tan_out=None):
        flags = {"float": at} if self._unitless else {"time": at}
        if tan_in and tan_in not in ("global", "fixed"):
            flags["inTangentType"] = tan_in
        if tan_out and tan_out not in ("global", "fixed"):
            flags["outTangentType"] = tan_out
        cmds.setKeyframe(self._cmd(), value=value, **flags)

    def _drop_others(self, keep):
        """Removes the keys not at the inputs given. Never all at once: a curve left with no keys is deleted."""
        for i, at in reversed(list(enumerate(self._inputs()))):
            if not any(abs(at - k) < 1e-6 for k in keep):
                cmds.cutKey(self._cmd(), clear=True, **self._range(i))

    def _at_of(self, at):
        return float(at) if self._unitless else ui_time(at)

    def addKey(self, at, value, tangentIn=0, tangentOut=0, change=None):
        t = self._at_of(at)
        self._edit(change, lambda: self._key(t, value / self._scale(), _TANGENTS[tangentIn], _TANGENTS[tangentOut]))
        return self.find(at)

    def addKeys(self, times, values, tangentIn=0, tangentOut=0, keepExistingKeys=False, change=None):
        times, values = [self._at_of(t) for t in times], list(values)
        if len(times) != len(values) or not times:
            raise RuntimeError("(kInvalidParameter): As many times as values are needed")

        def do():
            s = self._scale()
            for t, v in zip(times, values):
                self._key(t, v / s, _TANGENTS[tangentIn], _TANGENTS[tangentOut])
            if not keepExistingKeys:
                self._drop_others(times)

        self._edit(change, do)
        return self

    def addKeysWithTangents(
        self, times, values, tangentIn=0, tangentOut=0, tangentInTypeArray=None, tangentOutTypeArray=None, tangentInXArray=None,
        tangentInYArray=None, tangentOutXArray=None, tangentOutYArray=None, tangentsLockedArray=None, weightsLockedArray=None,
        convertUnits=True, keepExistingKeys=False, change=None,
    ):  # fmt: skip
        if any(a for a in (tangentInXArray, tangentInYArray, tangentOutXArray, tangentOutYArray, weightsLockedArray)):
            raise unsupported("MFnAnimCurve.addKeysWithTangents with tangent vectors")

        def do():
            self.addKeys(times, values, tangentIn, tangentOut, keepExistingKeys)
            for k, t in enumerate(list(times)):
                i = self.find(t)
                if tangentInTypeArray:
                    self.setInTangentType(i, tangentInTypeArray[k])
                if tangentOutTypeArray:
                    self.setOutTangentType(i, tangentOutTypeArray[k])
                if tangentsLockedArray:
                    self.setTangentsLocked(i, tangentsLockedArray[k])

        self._edit(change, do)
        return self

    def insertKey(self, at, change=None):
        t = self._at_of(at)
        flag = {"float": (t, t)} if self._unitless else {"time": (t, t)}
        self._edit(change, lambda: cmds.setKeyframe(self._cmd(), insert=True, **flag))
        return self.find(at)

    def remove(self, i, change=None):
        self._check(i)
        self._edit(change, lambda: cmds.cutKey(self._cmd(), clear=True, **self._range(i)))
        return self

    def find(self, at):
        t = self._at_of(at)
        for i, v in enumerate(self._inputs()):
            if abs(v - t) < 1e-6:
                return i
        return None

    def findClosest(self, at):
        t, inputs = self._at_of(at), self._inputs()
        if not inputs:
            raise RuntimeError("(kFailure): The curve has no keys")
        k = bisect.bisect_left(inputs, t)
        near = [i for i in (k - 1, k) if 0 <= i < len(inputs)]
        return min(near, key=lambda i: abs(inputs[i] - t))

    def evaluate(self, at):
        if self._unitless:
            got = cmds.keyframe(self._cmd(), query=True, eval=True, float=(at, at))
        else:
            t = ui_time(at)
            got = cmds.keyframe(self._cmd(), query=True, eval=True, time=(t, t))
        return strings(got)[0] * self._scale()

    # Tangents

    def _tangent(self, i, what):
        got = strings(cmds.keyTangent(self._cmd(), query=True, **{what: True}, **self._range(i)))
        return got[0] if got else None

    def _put_tangent(self, i, change=None, **flags):
        self._check(i)
        self._edit(change, lambda: cmds.keyTangent(self._cmd(), edit=True, **flags, **self._range(i)))
        return self

    def inTangentType(self, i):
        return _TANGENT_NUMBERS[self._tangent(self._check(i), "inTangentType")]

    def outTangentType(self, i):
        return _TANGENT_NUMBERS[self._tangent(self._check(i), "outTangentType")]

    def setInTangentType(self, i, kind, change=None):
        return self._put_tangent(i, change, inTangentType=_TANGENTS[kind])

    def setOutTangentType(self, i, kind, change=None):
        return self._put_tangent(i, change, outTangentType=_TANGENTS[kind])

    def setTangentTypes(self, indices, tangentIn=1, tangentOut=1, change=None):
        for i in indices:
            self._put_tangent(i, change, inTangentType=_TANGENTS[tangentIn], outTangentType=_TANGENTS[tangentOut])
        return self

    @property
    def isWeighted(self):
        return bool(strings(cmds.keyTangent(self._cmd(), query=True, weightedTangents=True))[0])

    def setIsWeighted(self, on, change=None):
        self._edit(change, lambda: cmds.keyTangent(self._cmd(), edit=True, weightedTangents=bool(on)))
        return self

    def getTangentAngleWeight(self, i, isInTangent):
        self._check(i)
        side = "in" if isInTangent else "out"
        return self._ns.MAngle(float(self._tangent(i, side + "Angle")), MAngle.kDegrees), float(self._tangent(i, side + "Weight"))

    def setTangent(self, i, x, y, isInTangent, change=None, convertUnits=True):
        side = "in" if isInTangent else "out"
        if isinstance(x, MAngle):
            return self._put_tangent(i, change, **{side + "Angle": x.asDegrees(), side + "Weight": float(y)})
        raise unsupported("MFnAnimCurve.setTangent with a vector")

    def setAngle(self, i, angle, isInTangent, change=None):
        return self._put_tangent(i, change, **{("in" if isInTangent else "out") + "Angle": angle.asDegrees()})

    def setWeight(self, i, weight, isInTangent, change=None):
        return self._put_tangent(i, change, **{("in" if isInTangent else "out") + "Weight": float(weight)})

    def getTangentXY(self, i, isInTangent):
        raise unsupported("MFnAnimCurve.getTangentXY")

    def tangentsLocked(self, i):
        return bool(self._tangent(self._check(i), "lock"))

    def setTangentsLocked(self, i, on, change=None):
        return self._put_tangent(i, change, lock=bool(on))

    def weightsLocked(self, i):
        return bool(self._tangent(self._check(i), "weightLock"))

    def setWeightsLocked(self, i, on, change=None):
        return self._put_tangent(i, change, weightLock=bool(on))

    def isBreakdown(self, i):
        return i in [int(x) for x in self._keys(breakdown=True, indexValue=True)] if self._check(i) >= 0 else False

    def setIsBreakdown(self, i, on, change=None):
        self._check(i)
        self._edit(change, lambda: cmds.keyframe(self._cmd(), edit=True, breakdown=bool(on), **self._range(i)))
        return self

    def _infinity(self, which):
        got = strings(cmds.setInfinity(self._cmd(), query=True, **{which: True}))
        return {v: k for k, v in _INFINITY.items()}[got[0]]

    @property
    def preInfinityType(self):
        return self._infinity("preInfinite")

    @property
    def postInfinityType(self):
        return self._infinity("postInfinite")

    def setPreInfinityType(self, kind, change=None):
        cmds.setInfinity(self._cmd(), preInfinite=_INFINITY[kind])
        return self

    def setPostInfinityType(self, kind, change=None):
        cmds.setInfinity(self._cmd(), postInfinite=_INFINITY[kind])
        return self

    # Making

    @staticmethod
    def _group(plug):
        t = info_of(plug._need(), plug._segs[-1][0]).type
        if t in ("doubleAngle", "floatAngle"):
            return 0
        if t in ("doubleLinear", "floatLinear"):
            return 1
        return 2 if t == "time" else 3

    def timedAnimCurveTypeForPlug(self, plug):
        return self._group(plug)

    def unitlessAnimCurveTypeForPlug(self, plug):
        return 4 + self._group(plug)

    def create(self, *args):
        """create(type), create(plug[, type]) or create(node, attribute[, type]), each with an optional modifier."""
        args = list(args)
        modifier = args.pop() if args and args[-1].__class__.__name__ in ("MDGModifier", "MDagModifier") else None
        if isinstance(args[0], int):
            plug, kind = None, args[0]
        else:
            plug = args.pop(0) if isinstance(args[0], MPlug) else self._ns.MPlug(args.pop(0), args.pop(0))
            kind = args[0] if args and args[0] != self.kAnimCurveUnknown else self._group(plug)
        if modifier is not None:
            obj = modifier.createNode(_TYPES[kind])
            self._r = obj._p
            if plug is not None:
                modifier.connect(self.findPlug("output", True), plug)
            return obj
        self._r = ref_of(cmds.createNode(_TYPES[kind], skipSelect=True))
        if plug is not None:
            with Chunk("create anim curve"):
                cmds.connectAttr(self._at("output"), plug._path())
        return self.object()

    def quaternionW(self, i):
        raise unsupported("MFnAnimCurve.quaternionW")


class MAnimControl(Api):
    kPlaybackViewAll, kPlaybackViewActive = range(2)
    kPlaybackOnce, kPlaybackLoop, kPlaybackOscillate = range(3)

    @classmethod
    def _time(cls, v):
        return cls._ns.MTime(float(v), MTime.uiUnit())

    @classmethod
    def currentTime(cls):
        return cls._time(cmds.currentTime(query=True))

    @classmethod
    def setCurrentTime(cls, t):
        cmds.currentTime(ui_time(t), edit=True)

    @classmethod
    def play(cls):
        cmds.play(forward=True)

    playForward = play

    @classmethod
    def playBackward(cls):
        cmds.play(forward=False)

    @classmethod
    def stop(cls):
        cmds.play(state=False)

    @classmethod
    def isPlaying(cls):
        return bool(cmds.play(query=True, state=True))

    @classmethod
    def isScrubbing(cls):
        return prim("busy")("scrubbing")

    @classmethod
    def playbackMode(cls):
        return {"once": 0, "continuous": 1, "oscillate": 2}[cmds.playbackOptions(query=True, loop=True)]

    @classmethod
    def setPlaybackMode(cls, mode):
        cmds.playbackOptions(loop=("once", "continuous", "oscillate")[mode])

    @classmethod
    def playbackSpeed(cls):
        return float(cmds.playbackOptions(query=True, playbackSpeed=True))

    @classmethod
    def setPlaybackSpeed(cls, v):
        cmds.playbackOptions(playbackSpeed=v)

    @classmethod
    def playbackBy(cls):
        return float(cmds.playbackOptions(query=True, by=True))

    @classmethod
    def setPlaybackBy(cls, v):
        cmds.playbackOptions(by=v)

    @classmethod
    def viewMode(cls):
        return {"all": 0, "active": 1}[cmds.playbackOptions(query=True, view=True)]

    @classmethod
    def setViewMode(cls, mode):
        cmds.playbackOptions(view=("all", "active")[mode])

    @classmethod
    def autoKeyMode(cls):
        return bool(cmds.autoKeyframe(query=True, state=True))

    @classmethod
    def setAutoKeyMode(cls, on):
        cmds.autoKeyframe(state=bool(on))

    @classmethod
    def globalInTangentType(cls):
        return _TANGENT_NUMBERS[strings(cmds.keyTangent(query=True, g=True, inTangentType=True))[0]]

    @classmethod
    def globalOutTangentType(cls):
        return _TANGENT_NUMBERS[strings(cmds.keyTangent(query=True, g=True, outTangentType=True))[0]]

    @classmethod
    def weightedTangents(cls):
        return bool(strings(cmds.keyTangent(query=True, g=True, weightedTangents=True))[0])

    @classmethod
    def setAnimationStartEndTime(cls, a, b):
        cmds.playbackOptions(animationStartTime=ui_time(a), animationEndTime=ui_time(b))

    @classmethod
    def setMinMaxTime(cls, a, b):
        cmds.playbackOptions(minTime=ui_time(a), maxTime=ui_time(b))


def _range(name, flag):
    def get(cls):
        return cls._time(cmds.playbackOptions(query=True, **{flag: True}))

    def put(cls, t):
        cmds.playbackOptions(**{flag: ui_time(t)})

    setattr(MAnimControl, name, classmethod(get))
    setattr(MAnimControl, "set" + name[0].upper() + name[1:], classmethod(put))


for _f in ("minTime", "maxTime", "animationStartTime", "animationEndTime"):
    _range(_f, _f)


class MAnimUtil(Api):
    @classmethod
    def _curves(cls, plug):
        return [p._r for p in plug.connectedTo(True, False) if MFn.kAnimCurve in p._r.fns()]

    @classmethod
    def isAnimated(cls, what, checkParent=False):
        if isinstance(what, MPlug):
            if cls._curves(what):
                return True
            return checkParent and what.isChild and cls.isAnimated(what.parent())
        if isinstance(what, MSelectionList):
            return any(cls.isAnimated(make_object(cls._ns, i.ref)) for i in what._items)
        name = what.fullPathName() if isinstance(what, MDagPath) else node_ref(what).name(True)
        if strings(cmds.listConnections(name, type="animCurve", source=True, destination=False)):
            return True
        if checkParent and "|" in name[1:]:
            return cls.isAnimated(node_path(cls._ns, name.rsplit("|", 1)[0]), True)
        return False

    @classmethod
    def findAnimation(cls, plug):
        out = cls._ns.MObjectArray()
        for r in cls._curves(plug):
            out.append(make_object(cls._ns, r))
        return out

    @classmethod
    def findAnimatedPlugs(cls, what, checkParent=False):
        out = cls._ns.MPlugArray()
        if isinstance(what, MSelectionList):
            names = [i.ref.name(True) for i in what._items]
        else:
            names = [what.fullPathName() if isinstance(what, MDagPath) else node_ref(what).name(True)]
        for n in names:
            pairs = strings(cmds.listConnections(n, type="animCurve", source=True, destination=False, plugs=True, connections=True))
            for mine in pairs[::2]:
                out.append(plug_named(cls._ns, mine))
        return out


def node_path(ns, path):
    from .nodes import dag_path

    return dag_path(ns, path)
