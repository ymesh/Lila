"""Time, keys and animation curves."""

import json
import math

import _lila

import maya
from maya import cmds
from maya._commands.scene import lila
from maya._registry import command, flags

UNITS = {"game": 15.0, "film": 24.0, "pal": 25.0, "ntsc": 30.0, "show": 48.0, "palf": 50.0, "ntscf": 60.0, "sec": 1.0}
TANGENTS = {"auto": "auto", "spline": "spline", "linear": "linear", "flat": "flat", "step": "step", "clamped": "clamped", "fixed": "fixed",
            "plateau": "auto", "stepnext": None, "fast": None, "slow": None, "autoease": None, "automix": None, "autocustom": None}


def playback():
    return lila("playbackOptions", query=True)


def fps():
    return float(playback().get("fps", 24.0))


def unit_rate(name):
    if name in UNITS:
        return UNITS[name]
    if name.endswith("fps") and name[:-3].replace(".", "", 1).isdigit():
        return float(name[:-3])
    raise RuntimeError(f"Invalid time unit: {name}")


def frames(value):
    """A time given as a number, "12", or "12f"/"1sec"."""
    if isinstance(value, str):
        text = value.strip()
        for unit in sorted(UNITS, key=len, reverse=True):
            if text.endswith(unit) and text[: -len(unit)].replace(".", "", 1).lstrip("-").isdigit():
                return float(text[: -len(unit)]) / UNITS[unit] * fps()
        return float(text.rstrip("f"))
    return float(value)


@command("currentUnit", *flags("linear:l:s:ceq angle:a:s:ceq time:t:s:ceq updateAnimation:ua::ce fullName:f::q"))
def _current_unit(c):
    if c.query:
        if c.get("linear"):
            return "centimeter" if c.get("fullName") else "cm"
        if c.get("angle"):
            return "degree" if c.get("fullName") else "deg"
        if c.get("time"):
            rate = fps()
            return next((k for k, v in UNITS.items() if v == rate), f"{rate:g}fps")
        return None
    if c.get("linear") not in (None, "cm", "centimeter"):
        raise maya.unsupported(f"cmds.currentUnit: linear unit '{c.get('linear')}'")
    if c.get("angle") not in (None, "deg", "degree"):
        raise maya.unsupported(f"cmds.currentUnit: angle unit '{c.get('angle')}'")
    if c.get("time"):
        rate = unit_rate(c.get("time"))
        if rate != fps():
            lila("playbackOptions", fps=rate)
    return c.get("linear") or c.get("angle") or c.get("time")


@command("currentTime", *flags("update:u::ce"), undo=True)
def _current_time(c):
    if c.query:
        return lila("currentTime") * fps()
    if not c.objects:
        return lila("currentTime") * fps()
    t = frames(c.objects[0])
    before = lila("currentTime")
    lila("currentTime", t / fps(), **({"update": False} if c.has("update") and not c.get("update") else {}))
    _lila.maya.record_time_change(before, t / fps())
    return t


_RANGES = {"minTime": "minTime", "maxTime": "maxTime", "animationStartTime": "animationStartTime", "animationEndTime": "animationEndTime"}


# Maya's playbackSpeed numbers: 0 plays every frame, the rest are multiples of real time.
_SPEEDS = {"everyFrame": 0.0, "everyFrameMaxRealTime": 0.0, "realTime": 1.0, "half": 0.5, "twice": 2.0}


def _speed_call(c, now):
    cap = c.get("maxPlaybackSpeed") if c.has("maxPlaybackSpeed") else (1.0 if now.get("playbackSpeed") == "everyFrameMaxRealTime" else 0.0)
    if cap not in (0, 1):
        raise maya.unsupported(f"cmds.playbackOptions: maxPlaybackSpeed {cap:g}")
    speed = c.get("playbackSpeed") if c.has("playbackSpeed") else _SPEEDS.get(now.get("playbackSpeed"), 1.0)
    if speed == 0:
        return {"playbackSpeed": "everyFrameMaxRealTime" if cap == 1 else "everyFrame"}
    named = {1.0: "realTime", 0.5: "half", 2.0: "twice"}.get(float(speed))
    return {"playbackSpeed": named} if named else {"playbackSpeed": "custom", "speedMultiplier": float(speed)}


@command("playbackOptions", *flags("""
    minTime:min:a:ceq maxTime:max:a:ceq animationStartTime:ast:a:ceq animationEndTime:aet:a:ceq loop:l:s:ceq
    playbackSpeed:ps:f:ceq by:by:f:ceq framesPerSecond:fps::q view:v:s:ceq maxPlaybackSpeed:mps:f:ceq
    """), undo=True)
def _playback(c):
    now = playback()
    if c.query:
        for long, key in _RANGES.items():
            if c.get(long):
                return float(now.get(key, 0.0)) * _time_scale()
        if c.get("loop"):
            return now.get("loop", "continuous") if isinstance(now.get("loop"), str) else ("continuous" if now.get("loop", True) else "once")
        if c.get("playbackSpeed"):
            speed = now.get("playbackSpeed", "realTime")
            if speed == "custom":
                return float(now.get("speedMultiplier", 1.0))
            return _SPEEDS.get(speed, 1.0)
        if c.get("maxPlaybackSpeed"):
            return 1.0 if now.get("playbackSpeed") == "everyFrameMaxRealTime" else 0.0
        if c.get("by"):
            return 1.0
        if c.get("framesPerSecond"):
            return fps()
        c.unsupported(*c.flags)
        return None
    call = {}
    for long, key in _RANGES.items():
        if c.has(long):
            call[key] = frames(c.get(long)) / _time_scale()
    if c.has("by") and c.get("by") != 1.0:
        c.unsupported("by")
    if c.has("loop"):
        call["loop"] = c.get("loop") == "continuous" if isinstance(now.get("loop"), bool) else c.get("loop")
    if c.has("playbackSpeed") or c.has("maxPlaybackSpeed"):
        call.update(_speed_call(c, now))
    if call:
        lila("playbackOptions", **call)
    return None


@command("timeControl", *flags("rangeVisible:rv::q rangeArray:ra::q range:rng::q forceRedraw:fd::ce exists:ex::c"))
def _time_control(c):
    """The time slider's highlighted range, which is Lila's Shift + drag selection on it."""
    names = c.names()
    if c.get("exists"):
        return names == ["timeSlider"]
    if names != ["timeSlider"]:
        raise RuntimeError(f"Object '{names[0] if names else ''}' not found.")
    if not c.query:
        return None
    picked = lila("timeRange")
    if c.get("rangeVisible"):
        return bool(picked["active"])
    # Maya gives the frame after the last one highlighted, and the current frame alone when nothing is.
    if picked["active"]:
        start, end = round(picked["start"] * fps(), 6), round(picked["end"] * fps(), 6) + 1.0
    else:
        start = float(cmds.currentTime(query=True))
        end = start + 1.0
    if c.get("rangeArray"):
        return [start, end]
    return f'"{start:g}:{end:g}"'


def _time_scale():
    return fps() if _RANGE_SECONDS else 1.0


_RANGE_SECONDS = True


# ---------------------------------------------------------------------------------------------- curves


class Curve:
    """One animCurve node's keys, read and written as a whole. Times are frames."""

    def __init__(self, node):
        self.node = node
        self.lila = node
        text = lila("getAttr", node + ".keys")
        self.keys = json.loads(text) if text else []
        # A driven curve's keys are on its input's value.
        self.driven = is_driven(node)
        self.rate = 1.0 if self.driven else fps()
        self.weighted = bool(lila("getAttr", node + ".weightedTangents"))

    def write(self):
        self.keys.sort(key=lambda k: k["t"])
        lila("setAttr", self.node + ".keys", json.dumps(self.keys))

    def time(self, k):
        t = k["t"] * self.rate
        return round(t, 6)

    def at(self, frame):
        for k in self.keys:
            if abs(k["t"] * self.rate - frame) < 1e-4:
                return k
        return None

    def slope(self, i, side):
        """Value per second at key i as evaluated, from the tangent type."""
        k = self.keys[i]
        kind = k.get("i" if side == "in" else "o", "auto")
        prev = self.keys[i - 1] if i > 0 else None
        nxt = self.keys[i + 1] if i + 1 < len(self.keys) else None
        if kind == "fixed":
            return math.tan(math.radians(k.get("ia" if side == "in" else "oa", 0.0)))
        if kind in ("flat", "step"):
            return 0.0
        if kind == "linear":
            other = prev if side == "in" else nxt
            return 0.0 if other is None else (k["v"] - other["v"]) / (k["t"] - other["t"])
        if prev is None or nxt is None:
            other = nxt if prev is None else prev
            if other is None or kind == "auto":
                return 0.0
            return (k["v"] - other["v"]) / (k["t"] - other["t"])
        if kind == "auto" and (k["v"] - prev["v"]) * (nxt["v"] - k["v"]) <= 0:
            return 0.0
        if kind == "clamped" and (k["v"] == prev["v"] or k["v"] == nxt["v"]):
            return 0.0
        return (nxt["v"] - prev["v"]) / (nxt["t"] - prev["t"])

    def angle(self, i, side):
        # Maya's angles are in value per frame at 24 fps, whatever the scene's rate.
        return math.degrees(math.atan(self.slope(i, side) / (1.0 if self.driven else 24.0)))

    def set_angle(self, i, side, degrees):
        k = self.keys[i]
        k["i" if side == "in" else "o"] = "fixed"
        k["ia" if side == "in" else "oa"] = math.degrees(math.atan(math.tan(math.radians(degrees)) * (1.0 if self.driven else 24.0)))


def is_driven(node):
    return cmds.objectType(node).startswith("animCurveU")


def _is_curve(node):
    return cmds.objExists(node) and cmds.objectType(node, isAType="animCurve")


def curve_for(plug):
    """The animCurve node driving a plug, or None."""
    found = cmds.listConnections(plug, source=True, destination=False)
    for f in found or []:
        if cmds.objectType(f, isAType="animCurve") and not is_driven(f):
            return _euler(f, plug)
    return None


def _euler(node, plug):
    """Rotation curves hold whole rotations: scripts need the three Euler curves they stand for."""
    if lila("nodeType", node) != "animCurveRQ":
        return node
    target = cmds.ls(plug.split(".")[0], long=True)[0]
    lila("setAttr", target + ".rotationInterpolation", 0)
    return curve_for(plug)


def plugs_of(names, attributes, shape=True):
    """The scalar plugs a key command's objects and -attribute mean."""
    out = []
    for n in names:
        node, _, attr = n.partition(".")
        if attr:
            kids = cmds.attributeQuery(attr.split(".")[-1].split("[")[0], node=node, listChildren=True) if "[" not in attr else None
            out += [f"{node}.{k}" for k in kids] if kids else [n]
            continue
        if attributes:
            for a in attributes:
                short = a.lstrip(".")
                if not cmds.attributeQuery(short.split("[")[0], node=node, exists=True):
                    continue
                kids = cmds.attributeQuery(short, node=node, listChildren=True) if "[" not in short else None
                out += [f"{node}.{k}" for k in kids] if kids else [f"{node}.{short}"]
            continue
        for a in cmds.listAttr(node, keyable=True) or []:
            out.append(f"{node}.{a}")
    return out


def curves_of(c):
    """(curve, plug or None) pairs a command's objects name: curves themselves or the curves on their plugs."""
    out = []
    names = c.targets()
    plugs = []
    for n in names:
        base = n.split(".")[0]
        if _is_curve(base):
            out.append((Curve(base), None))
        else:
            plugs.append(n)
    for p in plugs_of(plugs, c.get("attribute") or []):
        node = curve_for(p)
        if node and all(node != x.node for x, _ in out):
            out.append((Curve(node), p))
    return out


def _between(c, curve):
    """Keys of a curve the -time and -index flags pick."""
    ranges = c.get("time") or []
    indices = c.get("index") or []
    floats = c.get("float") or []
    if floats:
        c.unsupported("float")
    if not ranges and not indices:
        return list(curve.keys)
    out = []
    for i, k in enumerate(curve.keys):
        t = k["t"] * curve.rate
        for r in ranges:
            lo, hi = _range(r)
            if lo - 1e-4 <= t <= hi + 1e-4:
                out.append(k)
                break
        else:
            for r in indices:
                lo, hi = _range(r)
                if lo <= i <= hi:
                    out.append(k)
                    break
    return out


def _range(r):
    if isinstance(r, (list, tuple)) and len(r) == 1 and isinstance(r[0], str) and ":" in r[0]:
        r = r[0]
    if isinstance(r, (list, tuple)):
        lo = -math.inf if not r or r[0] is None else frames(r[0])
        hi = (math.inf if r[1] is None else frames(r[1])) if len(r) > 1 else lo
        return lo, hi
    if isinstance(r, str) and ":" in r:
        a, b = r.split(":")
        return (frames(a) if a else -math.inf), (frames(b) if b else math.inf)
    return frames(r), frames(r)


def _tangent(c, name):
    kind = TANGENTS.get(name)
    if kind is None:
        raise maya.unsupported(f"cmds.{c.name}: tangent type '{name}'")
    return kind


_defaults = {"in": "auto", "out": "auto"}


def _mark(k, side, kind):
    key = "i" if side == "in" else "o"
    if kind == "auto":
        k.pop(key, None)
    else:
        k[key] = kind
    if kind != "fixed":
        k.pop("ia" if side == "in" else "oa", None)


def _set_key(plug, frame, value, itt=None, ott=None, breakdown=False):
    node = curve_for(plug)
    if node is None:
        driven = cmds.listConnections(plug, source=True, destination=False)
        if driven:
            lila("setKeyframe", _lila_plug(plug), time=frame / fps(), **({"value": value} if value is not None else {}))
            return
        target, attr = plug.split(".", 1)
        full = cmds.ls(target, long=True)[0]
        long = cmds.attributeQuery(attr.split("[")[0].split(".")[-1], node=target, longName=True)
        if long.startswith("rotate") and cmds.attributeQuery("rotate", node=target, exists=True):
            lila("setAttr", _lila_node(full) + ".rotationInterpolation", 0)
        call = {"time": frame / fps()}
        if value is not None:
            call["value"] = value
        lila("setKeyframe", _lila_plug(plug), **call)
        node = curve_for(plug)
        if node is None:
            raise RuntimeError(f"setKeyframe: '{plug}' can't be keyed")
        curve = Curve(node)
        k = curve.at(frame)
    else:
        curve = Curve(node)
        k = curve.at(frame)
        if value is None:
            value = _number(cmds.getAttr(plug))
        if k is None:
            k = {"t": frame / fps(), "v": value}
            curve.keys.append(k)
        k["v"] = value
    if k is not None:
        _mark(k, "in", itt or _defaults["in"])
        _mark(k, "out", ott or _defaults["out"])
        if breakdown:
            k["bd"] = True
    curve.write()


def _number(v):
    if isinstance(v, bool):
        return 1.0 if v else 0.0
    if isinstance(v, (int, float)):
        return float(v)
    raise RuntimeError(f"not a number: {v!r}")


def _lila_node(name):
    return _lila.maya.om_name(_lila.maya.om_id(name)[0], False, True)


def _lila_plug(plug):
    return _lila.maya.lila_plug(plug)


@command("setKeyframe", *flags("""
    attribute:at:s*:c time:t:a*:c value:v:f:ce insert:i::c inTangentType:itt:s:ce outTangentType:ott:s:ce
    breakdown:bd::ceq hierarchy:hi:s:c shape:s::c controlPoints:cp::c respectKeyable:rk::c animated:an::c
    preserveCurveShape:pcs::c minimizeRotation:mr::c identity:id::c float:f:f*:c dirtyDG:dd::c noResolve:nr::c
    animLayer:al:s:c useCurrentLockedWeights:lw::c clip:c:s:c
    """), undo=True)
def _set_keyframe(c):
    c.unsupported("controlPoints", "identity", "float", "animLayer", "clip", "useCurrentLockedWeights")
    if c.query or c.edit:
        raise maya.unsupported(f"cmds.setKeyframe in {c.mode} mode")
    names = c.targets()
    if not names:
        raise RuntimeError("setKeyframe: no objects to key")
    if c.get("hierarchy") in ("below", "both"):
        names = names + (cmds.listRelatives(names, allDescendents=True, type="transform", fullPath=True) or [])
    times = [_key_time(t) for t in (c.get("time", []) if isinstance(c.get("time", []), list) else [c.get("time")])]
    times = times or [_current_frame()]
    itt = _tangent(c, c.get("inTangentType")) if c.has("inTangentType") else None
    ott = _tangent(c, c.get("outTangentType")) if c.has("outTangentType") else None
    count = 0
    for n in list(names):
        if _is_curve(n):
            curve = Curve(n)
            for t in times:
                k = curve.at(t)
                if k is None:
                    k = {"t": t / curve.rate, "v": 0.0}
                    curve.keys.append(k)
                k["v"] = c.get("value", k["v"])
                _mark(k, "in", itt or _defaults["in"])
                _mark(k, "out", ott or _defaults["out"])
                count += 1
            curve.write()
            names.remove(n)
    for plug in plugs_of(names, c.get("attribute") or []):
        if cmds.getAttr(plug, lock=True):
            continue
        if c.get("respectKeyable") and not cmds.getAttr(plug, keyable=True):
            continue
        if c.get("animated") and not curve_for(plug):
            continue
        for t in times:
            value = c.get("value")
            if value is None and (t != _current_frame() or c.get("insert")):
                value = _number(cmds.getAttr(plug, time=t))
            if c.get("insert"):
                count += _insert(plug, t)
            else:
                try:
                    current = _number(cmds.getAttr(plug)) if value is None else value
                except RuntimeError:
                    continue
                _set_key(plug, t, current, itt, ott, bool(c.get("breakdown")))
                count += 1
    return count


def _key_time(t):
    """A time to key at; a range from a time to itself is that time."""
    if isinstance(t, (tuple, list)):
        if len(t) == 2 and frames(t[0]) == frames(t[1]):
            return frames(t[0])
        raise maya.unsupported("cmds.setKeyframe: a time range")
    return frames(t)


def _current_frame():
    return round(lila("currentTime") * fps(), 6)


def _insert(plug, frame):
    """A key on the curve as it runs, its neighbours' tangents fixed so the shape stays."""
    node = curve_for(plug)
    if node is None:
        return 0
    value = _number(cmds.getAttr(plug, time=frame))
    ahead = [_number(cmds.getAttr(plug, time=frame + d)) for d in (-1e-3, 1e-3)]
    slope = (ahead[1] - ahead[0]) / 2e-3
    curve = Curve(node)
    if curve.at(frame) is None:
        for i in range(len(curve.keys)):
            for side in ("in", "out"):
                kind = curve.keys[i].get("i" if side == "in" else "o", "auto")
                if kind not in ("step", "linear", "fixed"):
                    curve.set_angle(i, side, curve.angle(i, side))
        k = {"t": frame / curve.rate, "v": value, "i": "fixed", "o": "fixed"}
        k["ia"] = k["oa"] = math.degrees(math.atan(slope * curve.rate))
        curve.keys.append(k)
        curve.write()
    return 1


_selected_keys = {}


@command("keyframe", *flags("""
    attribute:at:s*:ceq! time:t:r*:ceq! index:index:r*:ceq! float:f:r*:ceq! timeChange:tc:a:ceq valueChange:vc:a:ceq
    floatChange:fc:a:ceq absolute:a::ce relative:r::ce option:o:s:ce keyframeCount:kc::q name:n::q selected:sl::q
    eval:ev::q lastSelected:lsl::q breakdown:bd::ceq hierarchy:hi:s:ceq controlPoints:cp::ceq shape:s::ceq
    includeUpperBound:iub::ceq indexValue:iv::q tickDrawSpecial:tds::ceq animation:an:s:ceq clipboard:cb:s:ceq
    """), undo=True)
def _keyframe(c):
    # Given no objects, it works on the selected keys, as the Graph Editor does.
    on_selected = not c.names() and any(_selected_keys.values()) and (
        (c.query and (c.get("selected") or c.get("lastSelected"))) or (not c.query and not c.has("time") and not c.has("index")))
    found = [(Curve(n), None) for n, times in _selected_keys.items() if times and cmds.objExists(n)] if on_selected else curves_of(c)
    if c.query:
        if c.get("eval"):
            out = []
            times = c.get("time") or [_current_frame()]
            for curve, plug in found:
                for t in times:
                    at = _range(t)[0]
                    out.append(float(evaluate(curve, at)))
            return out or None
        if c.get("name"):
            return [curve.node for curve, _ in found if not c.get("selected") or _selected_keys.get(curve.node)] or None
        picked = []
        for curve, _ in found:
            keys = _between(c, curve)
            if c.get("selected") or c.get("lastSelected"):
                have = _selected_keys.get(curve.node, set())
                keys = [k for k in keys if curve.time(k) in have]
            picked.append((curve, keys))
        if c.get("keyframeCount"):
            return sum(len(k) for _, k in picked)
        if c.get("timeChange") and c.get("valueChange"):
            return [x for curve, keys in picked for k in keys for x in (curve.time(k), float(k["v"]))] or None
        if c.get("valueChange"):
            return [float(k["v"]) for _, keys in picked for k in keys] or None
        if c.get("indexValue"):
            return [curve.keys.index(k) for curve, keys in picked for k in keys] or None
        if c.get("breakdown"):
            return [curve.time(k) for curve, keys in picked for k in keys if k.get("bd")] or None
        out = [curve.time(k) for curve, keys in picked for k in keys]
        return out or None
    count = 0
    for curve, _ in found:
        keys = _between(c, curve)
        if on_selected:
            keys = [k for k in keys if curve.time(k) in _selected_keys[curve.node]]
            _selected_keys[curve.node] = set(_selected_keys[curve.node]) - {curve.time(k) for k in keys}
        for k in keys:
            if c.has("valueChange"):
                k["v"] = k["v"] + float(c.get("valueChange")) if c.get("relative") else float(c.get("valueChange"))
            if c.has("timeChange"):
                t = frames(c.get("timeChange")) / curve.rate
                k["t"] = k["t"] + t if c.get("relative") else t
            if c.has("breakdown"):
                k["bd"] = bool(c.get("breakdown"))
            if on_selected:
                _selected_keys[curve.node].add(curve.time(k))
            count += 1
        merged = {}
        for k in curve.keys:
            merged[round(k["t"], 9)] = k
        curve.keys = list(merged.values())
        curve.write()
    return count


def evaluate(curve, frame):
    """A curve's value at a frame, whatever it drives."""
    now = lila("currentTime")
    plug = curve.node + ".output"
    _lila.maya.set_time(frame / curve.rate)
    try:
        return lila("getAttr", plug)
    finally:
        _lila.maya.set_time(now)


@command("selectKey", *flags("""
    attribute:at:s*:c time:t:r*:c index:index:r*:c add:add::c remove:rm::c replace:r::c toggle:tgl::c clear:cl::c
    keyframe:k::c inTangent:it::c outTangent:ot::c addTo:add::c includeUpperBound:iub::c hierarchy:hi:s:c
    """))
def _select_key(c):
    if c.get("addTo"):
        c.flags["add"] = c.flags.pop("addTo")
    if c.get("clear"):
        _selected_keys.clear()
        return 0
    if not (c.get("add") or c.get("remove") or c.get("toggle")):
        _selected_keys.clear()
    count = 0
    for curve, _ in curves_of(c):
        have = _selected_keys.setdefault(curve.node, set())
        for k in _between(c, curve):
            t = curve.time(k)
            if c.get("remove") or (c.get("toggle") and t in have):
                have.discard(t)
            else:
                have.add(t)
            count += 1
    return count


_clipboard = []


def _cut(c, keep):
    count = 0
    _clipboard.clear()
    for curve, plug in curves_of(c):
        keys = _between(c, curve)
        _clipboard.append((plug, [dict(k) for k in keys]))
        count += len(keys)
        if keep:
            continue
        ids = {id(k) for k in keys}
        curve.keys = [k for k in curve.keys if id(k) not in ids]
        if curve.keys:
            curve.write()
        else:
            # A curve without keys goes, leaving the value the plug had.
            value = cmds.getAttr(plug) if plug else None
            cmds.delete(curve.node)
            if plug and value is not None and not cmds.getAttr(plug, lock=True):
                cmds.setAttr(plug, value)
    return count


_KEY_PICK = """
    attribute:at:s*:c time:t:r*:c index:index:r*:c float:f:r*:c option:o:s:c hierarchy:hi:s:c controlPoints:cp::c
    shape:s::c includeUpperBound:iub::c selectKey:sl::c animation:an:s:c animLayer:al:s:c
"""


@command("cutKey", *flags(_KEY_PICK + "clear:cl::c forceIndividual:fi::c"), undo=True)
def _cut_key(c):
    c.unsupported("selectKey", "animLayer")
    return _cut(c, False)


@command("copyKey", *flags(_KEY_PICK + "forIndividualKeys:fi::c"))
def _copy_key(c):
    c.unsupported("selectKey", "animLayer")
    return _cut(c, True)


@command("pasteKey", *flags(_KEY_PICK + "timeOffset:to:a:c valueOffset:vo:f:c copies:cp:i:c connect:c::c clipboard:cb:s:c"), undo=True)
def _paste_key(c):
    c.unsupported("selectKey", "animLayer", "connect")
    option = c.get("option", "insert")
    if option not in ("insert", "replaceCompletely", "replace", "merge"):
        raise maya.unsupported(f"cmds.pasteKey: option '{option}'")
    targets = plugs_of([t for t in c.targets()], c.get("attribute") or [])
    offset = frames(c.get("timeOffset", 0))
    count = 0
    source = [(p, keys) for p, keys in _clipboard if keys]
    for i, plug in enumerate(targets):
        match = next((k for p, k in source if p and p.split(".")[-1] == plug.split(".")[-1]), None)
        if match is None and len(source) == 1:
            match = source[0][1]
        if not match:
            continue
        rate = fps()
        start = offset
        if c.get("time"):
            start += _range(c.get("time")[0])[0] - match[0]["t"] * rate
        node = curve_for(plug)
        if node and option == "replaceCompletely":
            cmds.delete(node)
            node = None
        for k in match:
            _set_key(plug, k["t"] * rate + start, k["v"] + c.get("valueOffset", 0.0), k.get("i", "auto"), k.get("o", "auto"))
            count += 1
        curve = Curve(curve_for(plug))
        for k in match:
            at = curve.at(k["t"] * rate + start)
            for part in ("ia", "oa", "iw", "ow"):
                if at is not None and part in k:
                    at[part] = k[part]
        curve.write()
    return count


@command("scaleKey", *flags(_KEY_PICK + "timeScale:ts:f:c timePivot:tp:a:c valueScale:vs:f:c valuePivot:vp:f:c newStartTime:nst:a:c newEndTime:net:a:c"), undo=True)
def _scale_key(c):
    count = 0
    for curve, _ in curves_of(c):
        keys = _between(c, curve)
        if not keys:
            continue
        ts, tp = c.get("timeScale", 1.0), frames(c.get("timePivot", 0)) / curve.rate
        if c.has("newStartTime") and c.has("newEndTime"):
            a, b = keys[0]["t"], keys[-1]["t"]
            na, nb = frames(c.get("newStartTime")) / curve.rate, frames(c.get("newEndTime")) / curve.rate
            for k in keys:
                k["t"] = na + (k["t"] - a) * ((nb - na) / (b - a) if b != a else 0.0)
        else:
            for k in keys:
                k["t"] = tp + (k["t"] - tp) * ts
        vs, vp = c.get("valueScale", 1.0), c.get("valuePivot", 0.0)
        for k in keys:
            k["v"] = vp + (k["v"] - vp) * vs
        count += len(keys)
        curve.write()
    return count


@command("keyTangent", *flags("""
    attribute:at:s*:ceq! time:t:r*:ceq! index:index:r*:ceq! inTangentType:itt:s:ceq outTangentType:ott:s:ceq inAngle:ia:a:ceq
    outAngle:oa:a:ceq inWeight:iw:a:ceq outWeight:ow:a:ceq weightedTangents:wt::ceq lock:l::ceq weightLock:wl::ceq
    ix:ix:a:ceq iy:iy:a:ceq ox:ox:a:ceq oy:oy:a:ceq absolute:a::ce relative:r::ce edit_:e_::c global:g::ceq
    animation:an:s:ce includeUpperBound:iub::ce stepAttributes:sa::ce float:f:r*:ceq!
    """), undo=True)
def _key_tangent(c):
    if c.get("global"):
        if c.query:
            return [_defaults["in"]] if c.get("inTangentType") else [_defaults["out"]]
        if c.has("inTangentType"):
            _defaults["in"] = _tangent(c, c.get("inTangentType"))
        if c.has("outTangentType"):
            _defaults["out"] = _tangent(c, c.get("outTangentType"))
        return None
    found = curves_of(c)
    if c.query:
        out = []
        for curve, _ in found:
            for k in _between(c, curve):
                i = curve.keys.index(k)
                if c.get("inTangentType"):
                    out.append(k.get("i", "auto"))
                if c.get("outTangentType"):
                    out.append(k.get("o", "auto"))
                if c.get("inAngle"):
                    out.append(curve.angle(i, "in"))
                if c.get("outAngle"):
                    out.append(curve.angle(i, "out"))
                if c.get("inWeight"):
                    out.append(k.get("iw", 1.0))
                if c.get("outWeight"):
                    out.append(k.get("ow", 1.0))
                if c.get("lock"):
                    out.append(not k.get("br", False))
                if c.get("weightLock"):
                    out.append(True)
                for flag, side, part in (("ix", "in", 0), ("iy", "in", 1), ("ox", "out", 0), ("oy", "out", 1)):
                    if c.get(flag):
                        angle = math.radians(curve.angle(i, side))
                        out.append(math.cos(angle) if part == 0 else math.sin(angle))
            if c.get("weightedTangents"):
                out.append(curve.weighted)
        return out or None
    for curve, _ in found:
        if c.has("weightedTangents"):
            lila("setAttr", curve.node + ".weightedTangents", bool(c.get("weightedTangents")))
        for k in _between(c, curve):
            i = curve.keys.index(k)
            for flag, side in (("inTangentType", "in"), ("outTangentType", "out")):
                if c.has(flag):
                    kind = _tangent(c, c.get(flag))
                    if kind == "fixed":
                        curve.set_angle(i, side, curve.angle(i, side))
                    else:
                        _mark(k, side, kind)
            for flag, side in (("inAngle", "in"), ("outAngle", "out")):
                if c.has(flag):
                    angle = float(c.get(flag)) + (curve.angle(i, side) if c.get("relative") else 0.0)
                    curve.set_angle(i, side, angle)
                    other = "out" if side == "in" else "in"
                    if not k.get("br") and not (c.has("inAngle") and c.has("outAngle")):
                        curve.set_angle(i, other, angle)
            for a, b, side in (("ix", "iy", "in"), ("ox", "oy", "out")):
                if c.has(a) and c.has(b):
                    curve.set_angle(i, side, math.degrees(math.atan2(float(c.get(b)), float(c.get(a)))))
            if c.has("inWeight"):
                k["iw"] = float(c.get("inWeight"))
            if c.has("outWeight"):
                k["ow"] = float(c.get("outWeight"))
            if c.has("lock"):
                k["br"] = not c.get("lock")
        curve.write()
    return None


@command("findKeyframe", *flags("which:w:s:c time:t:a*:c attribute:at:s*:c curve:c::c hierarchy:hi:s:c timeSlider:ts::c animation:an:s:c"))
def _find_keyframe(c):
    c.unsupported("curve")
    which = c.get("which", "next")
    now = frames((c.get("time") or [_current_frame()])[0])
    times = sorted({curve.time(k) for curve, _ in curves_of(c) for k in curve.keys})
    if not times:
        return now
    if which == "first":
        return times[0]
    if which == "last":
        return times[-1]
    if which == "previous":
        before = [t for t in times if t < now - 1e-4]
        return before[-1] if before else times[-1]
    after = [t for t in times if t > now + 1e-4]
    return after[0] if after else times[0]


@command("setInfinity", *flags("attribute:at:s*:ceq! preInfinite:pri:s:ceq postInfinite:poi:s:ceq hierarchy:hi:s:c"), undo=True)
def _set_infinity(c):
    kinds = {"constant": 0, "linear": 1, "cycle": 2, "cycleRelative": 3, "oscillate": 4}
    out = []
    for curve, _ in curves_of(c):
        for flag, attr in (("preInfinite", "preInfinity"), ("postInfinite", "postInfinity")):
            if c.query and c.get(flag):
                out.append(next(k for k, v in kinds.items() if v == lila("getAttr", f"{curve.node}.{attr}")))
            elif not c.query and c.has(flag):
                if c.get(flag) not in kinds:
                    raise RuntimeError(f"setInfinity: Invalid argument for -{flag}: {c.get(flag)}")
                lila("setAttr", f"{curve.node}.{attr}", kinds[c.get(flag)])
    return out or None


@command("keyframeRegionCurrentTimeCtx", *flags(""))
def _region(c):
    c.unsupported("keyframeRegionCurrentTimeCtx")


@command("autoKeyframe", *flags("state:st::ceq characterOption:co:s:ceq addAttr:aa:s:c"))
def _auto_key(c):
    if c.query:
        r = lila("autoKeyframe")
        return bool(r.get("state") if isinstance(r, dict) else r)
    if c.has("state"):
        lila("autoKeyframe", state=bool(c.get("state")))
    return None


@command("bakeResults", *flags("""
    simulation:sm::c time:t:r:c sampleBy:sb:f:c attribute:at:s*:c hierarchy:hi:s:c shape:s::c preserveOutsideKeys:pok::c
    disableImplicitControl:dic::c sparseAnimCurveBake:sac::c removeBakedAttributeFromLayer:ral::c
    removeBakedAnimFromLayer:rba::c bakeOnOverrideLayer:bol::c minimizeRotation:mr::c controlPoints:cp::c
    oversamplingRate:osr:i:c resolveWithoutLayer:rwl:s*:c destinationLayer:dl:s:c smart:sr::c
    """), undo=True)
def _bake_results(c):
    c.unsupported("controlPoints", "bakeOnOverrideLayer", "resolveWithoutLayer", "destinationLayer", "smart")
    names = c.targets()
    if c.get("hierarchy") in ("below", "both"):
        names = list(dict.fromkeys(names + (cmds.listRelatives(names, allDescendents=True, type="transform", fullPath=True) or [])))
    if c.get("time") is not None:
        lo, hi = _range(c.get("time"))
    else:
        lo, hi = cmds.playbackOptions(query=True, minTime=True), cmds.playbackOptions(query=True, maxTime=True)
    step = c.get("sampleBy", 1.0)
    plugs = [p for p in plugs_of(names, c.get("attribute") or []) if not cmds.getAttr(p, lock=True)]
    samples = []
    t = lo
    now = lila("currentTime")
    try:
        while t <= hi + 1e-6:
            _lila.maya.set_time(t / fps())
            row = []
            for p in plugs:
                v = cmds.getAttr(p)
                row.append(_number(v) if isinstance(v, (int, float, bool)) else None)
            samples.append((t, row))
            t += step
    finally:
        _lila.maya.set_time(now)
    if c.get("minimizeRotation"):
        _unwind(plugs, samples)
    for i, p in enumerate(plugs):
        if any(row[i] is None for _, row in samples):
            continue
        kept = []
        node = curve_for(p)
        source = cmds.listConnections(p, source=True, destination=False, plugs=True)
        if node and c.get("preserveOutsideKeys"):
            old = Curve(node)
            kept = [k for k in old.keys if not lo - 1e-4 <= k["t"] * old.rate <= hi + 1e-4]
        if source and not node:
            cmds.disconnectAttr(source[0], p)
        elif node:
            cmds.delete(node)
        _set_key(p, samples[0][0], samples[0][1][i], "auto", "auto")
        curve = Curve(curve_for(p))
        curve.keys = kept + [{"t": t / curve.rate, "v": row[i]} for t, row in samples]
        curve.write()
    return len(plugs)


def _unwind(plugs, samples):
    for i, p in enumerate(plugs):
        if p.split(".")[-1] not in ("rotateX", "rotateY", "rotateZ", "rx", "ry", "rz"):
            continue
        for a, b in zip(samples, samples[1:]):
            while b[1][i] - a[1][i] > 180.0:
                b[1][i] -= 360.0
            while b[1][i] - a[1][i] < -180.0:
                b[1][i] += 360.0


@command("filterCurve", *flags("filter:f:s:c startTime:s:a:c endTime:e:a:c tolerance:tol:f:c period:per:f:c kernel:ker:s:c"), undo=True)
def _filter_curve(c):
    if c.get("filter", "euler") != "euler":
        c.unsupported("filter")
    for node in {p.split(".")[0] for n in c.targets() for p in (cmds.listConnections(n, source=False, destination=True, plugs=True) or [])}:
        curves = [curve_for(f"{node}.{a}") for a in ("rotateX", "rotateY", "rotateZ")]
        if all(curves):
            lila("eulerFilter", _lila_node(node))
    return len(c.targets())


@command("copyAttr", *flags("values:v::c inConnections:ic::c outConnections:oc::c attribute:at:s*:c keepSourceConnections:ksc::c containerParent:cp::c"), undo=True)
def _copy_attr(c):
    c.unsupported("outConnections", "containerParent")
    source, *targets = c.names()
    for attr in c.get("attribute") or cmds.listAttr(source, keyable=True) or []:
        for t in targets:
            if c.get("values"):
                v = cmds.getAttr(f"{source}.{attr}")
                cmds.setAttr(f"{t}.{attr}", *(v[0] if isinstance(v, list) else [v]))
            if c.get("inConnections"):
                for s in cmds.listConnections(f"{source}.{attr}", source=True, destination=False, plugs=True) or []:
                    cmds.connectAttr(s, f"{t}.{attr}", force=True)
    return 1


@command("mute", *flags("disable:d::ceq force:f::ce"), undo=True)
def _mute(c):
    out = []
    for p in plugs_of(c.targets(), []):
        node = curve_for(p)
        if c.query:
            out.append(bool(node and lila("getAttr", node + ".mute")))
        elif node:
            lila("setAttr", node + ".mute", not c.get("disable"))
    return out if c.query else None


@command("animLayer", *flags("""
    exists:ex::q root:r::q children:c::q parent:p:s:cqe selected:sel::qe preferred:prf::qe attribute:at:s*:qe weight:w:f:cqe
    mute:m::cqe solo:s::cqe lock:l::cqe override:o::cqe animCurves:anc::q layeredPlug:lp:s:q! bestLayer:bl::q
    bestAnimLayer:blr::q affectedLayers:afl::q addSelectedObjects:aso::ce maxLayers:ml::q passthrough:pth::cqe
    """), undo=True)
def _anim_layer(c):
    layers = {l.get("name"): l for l in (lila("listAnimLayers") or []) if isinstance(l, dict)}
    names = c.names()
    if c.query:
        if c.has("exists"):
            return names[0] in layers
        if c.get("root"):
            return None if not layers else "BaseAnimation"
        if c.get("affectedLayers") or c.get("bestLayer") or c.get("bestAnimLayer"):
            return None
        if names and names[0] == "BaseAnimation":
            return list(layers) or None if c.get("children") else 1.0 if c.get("weight") else False
        if names and names[0] in layers:
            for f in ("weight", "mute", "solo", "lock"):
                if c.get(f):
                    return layers[names[0]].get(f)
            if c.get("override"):
                return layers[names[0]].get("mode") == "override"
            if c.get("children"):
                return None
        c.unsupported(*c.flags)
        return None
    if c.edit:
        call = {f: c.get(f) for f in ("weight", "mute", "solo", "lock") if c.has(f)}
        c.unsupported(*[f for f in c.flags if f not in call and f != "attribute"])
        if call:
            lila("editAnimLayer", names[0], **call)
        if c.has("attribute"):
            lila("addAnimLayerMembers", *[_lila_plug(p) for p in c.get("attribute")], layer=names[0])
        return None
    if c.get("parent") not in (None, "BaseAnimation"):
        c.unsupported("parent")
    members = [_lila_node(n) for n in cmds.ls(selection=True, long=True)] if c.get("addSelectedObjects") else []
    call = {"name": names[0] if names else "AnimLayer1", "mode": "override" if c.get("override") else "additive"}
    if not members:
        call["empty"] = True
    r = lila("createAnimLayer", *members, **call)
    name = r if isinstance(r, str) else r.get("name")
    # A layer straight under the base has no parent layer to pass through to, so passthrough changes nothing.
    state = {f: c.get(f) for f in ("weight", "mute", "solo", "lock") if c.has(f)}
    if state:
        lila("editAnimLayer", name, **state)
    return name
