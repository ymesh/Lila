"""What every OpenMaya class here shares: the two class families (2.0 and 1.0), unsupported errors, and the _lila.maya primitives."""

import functools
import types

import _lila

import maya

# The 2.0 classes by name, and the 1.0 classes over them. A class makes its results through self._ns, so each family returns its own.
ns2 = types.SimpleNamespace()
ns1 = types.SimpleNamespace()


def unsupported(what):
    return maya.unsupported(f"OpenMaya.{what}")


def unsupported_name(what):
    return maya.unsupported(f"OpenMaya.{what}", maya.UnsupportedName)


class Meta(type):
    def __getattr__(cls, name):
        if name.startswith("_"):
            raise AttributeError(f"type object {cls.__name__!r} has no attribute {name!r}")
        raise unsupported_name(f"{cls.__name__}.{name}")


class Api:
    """Base of every class here. A member Maya has and this lacks raises unsupported by name."""

    _ns = ns2

    def __init_subclass__(cls, **kw):
        super().__init_subclass__(**kw)
        if cls.__module__.startswith("maya._om") and not cls.__name__.startswith("_"):
            setattr(cls._ns, cls.__name__, cls)

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(f"{type(self).__name__!r} object has no attribute {name!r}")
        raise unsupported_name(f"{type(self).__name__}.{name}")

    def _assign(self, other):
        """Becomes a copy of `other`: how 1.0's out-parameters are filled."""
        if other is not self:
            values = dict(other.__dict__)
            self.__dict__.clear()
            self.__dict__.update(values)
        return self


def _refuse(cls, *args, **kw):
    for c in cls.__mro__:
        if c.__module__.startswith("maya._om"):
            raise unsupported(c.__name__)
    raise unsupported(cls.__name__)


class NoUse(Api, metaclass=type("NoUseMeta", (Meta,), {"__getattr__": lambda cls, name: 0 if name[:1] == "k" and name[1:2].isupper() else Meta.__getattr__(cls, name)})):
    """A class tools may name, subclass and read constants of, but not use: making one raises unsupported."""

    __new__ = _refuse


class PluginClass:
    """NoUse for the classes plugins subclass. Its metaclass is plain, as Maya's is, so tools can give theirs."""

    __new__ = _refuse


def prim(name):
    """A C++ primitive, _lila.maya.om_<name>."""
    fn = getattr(_lila.maya, "om_" + name, None)
    if fn is None:
        raise unsupported(f"_lila.maya.om_{name}")
    return fn


@functools.cache
def has_prim(name):
    return hasattr(_lila.maya, "om_" + name)


class _Cmds:
    """maya.cmds, imported on first use: it imports this package."""

    module = None

    def __getattr__(self, name):
        if _Cmds.module is None:
            from maya import cmds

            _Cmds.module = cmds
        return getattr(_Cmds.module, name)


cmds = _Cmds()


def close(a, b, tol):
    return all(abs(x - y) <= tol for x, y in zip(a, b))


def clamp(x, lo, hi):
    return lo if x < lo else hi if x > hi else x


def is_number(x):
    return isinstance(x, (int, float)) or (hasattr(x, "__float__") and not hasattr(x, "__len__"))


def strings(value):
    """A command's result as a list: None and a lone string included."""
    if value is None:
        return []
    if isinstance(value, str):
        return [value]
    return list(value)
