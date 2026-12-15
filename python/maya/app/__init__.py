"""maya.app: the parts of Maya's Python application modules that tools build on."""

import importlib
import importlib.machinery
import sys
import types

import maya


class MissingModules:
    """Last on sys.meta_path: Maya's own modules Lila lacks import, and raise by name when something in them is used."""

    roots = ("maya.app.", "maya.internal", "maya.plugin", "maya.bifrost", "maya.analytics")

    @classmethod
    def find_spec(cls, fullname, path=None, target=None):
        if fullname.startswith(cls.roots):
            return importlib.machinery.ModuleSpec(fullname, cls, is_package=True)
        return None

    @staticmethod
    def create_module(spec):
        return _Missing(spec.name)

    @staticmethod
    def exec_module(module):
        pass


class _Missing(types.ModuleType):
    def __getattr__(self, name):
        raise maya.unsupported_member(self.__name__, name)


if not any(getattr(f, "__name__", "") == "MissingModules" for f in sys.meta_path):
    sys.meta_path.append(MissingModules)


def __getattr__(name):
    if name == "general":
        return importlib.import_module("maya.app.general")
    raise maya.unsupported_member("app", name)
