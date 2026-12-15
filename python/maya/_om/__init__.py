"""The implementation behind maya.OpenMaya and maya.api.OpenMaya: Maya's API classes on Lila's scene, through maya.cmds.

Two families of classes share it. The 2.0 ones are written in the modules here; one.py derives the 1.0 ones from them.
"""

import maya

from . import one, stubs
from . import plugins  # noqa: E402,F401  after stubs, whose placeholders it replaces
from . import image  # noqa: E402,F401
from .core import ns1, ns2

_ANIM = set(stubs.ANIM) | {"MFnAnimCurve", "MAnimControl", "MAnimCurveChange", "MAnimUtil", "MFnGeometryFilter", "MFnSkinCluster"}
_UI_ONLY = set(stubs.UI) - set(stubs.PLUGIN)
_RENDER = set(stubs.RENDER)
_MPX = set(stubs.PLUGIN) | {"MFnPlugin"}
# 1.0 only.
_OLD = {"MFileIO", "MScriptUtil", "MFnAnimCurve1"}


class _Flat(property):
    """A 1.0 member that is a value on an instance and, as SWIG's are, a function on the class."""

    def __get__(self, obj, cls=None):
        if obj is not None:
            return super().__get__(obj, cls)
        name = self.name

        def call(instance, *args):
            value = getattr(instance, name)
            return value(*args) if callable(value) else value

        return call


def _flatten(cls):
    for name in dir(cls):
        if name.startswith("_"):
            continue
        found = next((b.__dict__[name] for b in cls.__mro__ if name in b.__dict__), None)
        if isinstance(found, property) and not isinstance(found, _Flat):
            flat = _Flat(found.fget, found.fset, found.fdel, found.__doc__)
            flat.name = name
            setattr(cls, name, flat)


for _cls in {v for v in vars(ns1).values() if isinstance(v, type) and v not in set(vars(ns2).values())}:
    if _cls.__name__.startswith("M"):
        _flatten(_cls)


def publish(module, family, part):
    """Fills a module with one part ("core", "anim", "render", "mpx" or "ui") of a family (1 or 2)."""
    ns = ns1 if family == 1 else ns2
    if part == "ui":
        for name in stubs.UI:
            module.setdefault(name, getattr(ns, name))
        return
    out = {}
    for name, value in vars(ns).items():
        where = "anim" if name in _ANIM else "mpx" if name in _MPX else "render" if name in _RENDER else "core"
        if where == "mpx" and family == 2 and part == "core":
            where = "core"
        if where == part and name not in _UI_ONLY and not (family == 2 and name in _OLD):
            out[name] = value
    if part == "core":
        out["MFn"] = one.consts.MFn
    if family == 1:
        for name, value in one.STATICS.items():
            if name.partition("_")[0] in out:
                out[name] = value
        # SWIG's flat names for class constants, MVector_kTol.
        for name, cls in list(out.items()):
            for member, value in list(vars(cls).items()) if isinstance(cls, type) else ():
                if member[:1] == "k" and isinstance(value, (int, float)):
                    out.setdefault(f"{name}_{member}", value)
            for base in cls.__mro__[1:] if isinstance(cls, type) else ():
                for member, value in vars(base).items():
                    if member[:1] == "k" and isinstance(value, (int, float)):
                        out.setdefault(f"{name}_{member}", value)
    module.update(out)
    module.setdefault("__all__", sorted(out))


def missing(module):
    """The __getattr__ of an API module: what it lacks raises unsupported by name."""

    def get(name):
        return _raise(module, name)

    return get


def _raise(module, name):
    raise maya.unsupported_member(module, name)
