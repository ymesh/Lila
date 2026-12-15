"""What the Pythons Maya 2022 to 2026 ship (3.7 to 3.11) had and Lila's newer one dropped: the imp module, the collections
aliases of collections.abc, unittest's makeSuite and the parts of distutils tools import. Installed when maya is imported, for tools written against them."""

import collections
import collections.abc
import importlib
import importlib.util
import os
import sys
import types


def _imp():
    imp = types.ModuleType("imp", "reload, find_module and load_source, as Python 3.11's imp had them.")
    imp.reload = importlib.reload

    def load_source(name, path, file=None):
        spec = importlib.util.spec_from_file_location(name, path)
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
        return module

    def find_module(name, path=None):
        spec = importlib.util.find_spec(name)
        if spec is None:
            raise ImportError(f"No module named {name!r}")
        return None, spec.origin, ("", "", 0)

    imp.load_source, imp.find_module = load_source, find_module
    return imp


def _distutils():
    """distutils.version, util.strtobool, spawn.find_executable and dir_util.copy_tree, for Pythons without setuptools."""
    import functools
    import re
    import shutil

    @functools.total_ordering
    class LooseVersion:
        def __init__(self, vstring=None):
            if vstring is not None:
                self.parse(vstring)

        def parse(self, vstring):
            self.vstring = vstring
            parts = [p for p in re.split(r"(\d+|[a-z]+|\.)", vstring, flags=re.I) if p and p != "."]
            self.version = [int(p) if p.isdigit() else p for p in parts]
            return self

        def __str__(self):
            return self.vstring

        def __repr__(self):
            return f"LooseVersion ('{self}')"

        def _other(self, other):
            return other.version if isinstance(other, LooseVersion) else LooseVersion(str(other)).version

        def __eq__(self, other):
            return self.version == self._other(other)

        def __lt__(self, other):
            return self.version < self._other(other)

    @functools.total_ordering
    class StrictVersion:
        pattern = re.compile(r"^(\d+)\.(\d+)(\.(\d+))?([ab](\d+))?$", re.ASCII)

        def __init__(self, vstring=None):
            if vstring is not None:
                self.parse(vstring)

        def parse(self, vstring):
            m = self.pattern.match(vstring)
            if not m:
                raise ValueError(f"invalid version number '{vstring}'")
            major, minor, patch, kind, number = m.group(1, 2, 4, 5, 6)
            self.version = (int(major), int(minor), int(patch or 0))
            self.prerelease = (kind[0], int(number)) if kind else None
            self.vstring = vstring
            return self

        def __str__(self):
            return self.vstring

        def _key(self):
            # A release sorts after its own prereleases.
            return self.version, (0, self.prerelease) if self.prerelease else (1, ())

        def _other(self, other):
            return (other if isinstance(other, StrictVersion) else StrictVersion(str(other)))._key()

        def __eq__(self, other):
            return self._key() == self._other(other)

        def __lt__(self, other):
            return self._key() < self._other(other)

    def strtobool(val):
        val = val.lower()
        if val in ("y", "yes", "t", "true", "on", "1"):
            return 1
        if val in ("n", "no", "f", "false", "off", "0"):
            return 0
        raise ValueError(f"invalid truth value {val!r}")

    def copy_tree(src, dst, *args, **kw):
        shutil.copytree(src, dst, dirs_exist_ok=True)
        return [os.path.join(base, f) for base, _, files in os.walk(dst) for f in files]

    root = types.ModuleType("distutils", "The parts of distutils tools import, for Pythons without setuptools.")
    parts = {"version": {"LooseVersion": LooseVersion, "StrictVersion": StrictVersion}, "util": {"strtobool": strtobool},
             "spawn": {"find_executable": lambda executable, path=None: shutil.which(executable, path=path)},
             "dir_util": {"copy_tree": copy_tree}}
    modules = {"distutils": root}
    for name, members in parts.items():
        module = types.ModuleType(f"distutils.{name}")
        module.__dict__.update(members)
        setattr(root, name, module)
        modules[f"distutils.{name}"] = module
    return modules


class _DistutilsFallback:
    """
    Last on sys.meta_path: serves the distutils parts only when nothing else has distutils. Looking for it up front
    would import setuptools, a sixth of a second on every start.
    """

    _modules = None

    def find_spec(self, name, path=None, target=None):
        if name != "distutils" and not name.startswith("distutils."):
            return None
        if _DistutilsFallback._modules is None:
            _DistutilsFallback._modules = _distutils()
        if name not in _DistutilsFallback._modules:
            return None
        return importlib.util.spec_from_loader(name, self, is_package=name == "distutils")

    def create_module(self, spec):
        return _DistutilsFallback._modules[spec.name]

    def exec_module(self, module):
        pass


def install():
    if "imp" not in sys.modules:
        sys.modules["imp"] = _imp()
    if "distutils" not in sys.modules and not any(isinstance(f, _DistutilsFallback) for f in sys.meta_path):
        sys.meta_path.append(_DistutilsFallback())
    for name in ("Mapping", "MutableMapping", "Sequence", "MutableSequence", "Iterable", "Iterator", "Callable", "Set", "MutableSet", "Hashable"):
        if not hasattr(collections, name):
            setattr(collections, name, getattr(collections.abc, name))
    # Python 3.13 folded logging's private lock functions away; libraries of the time called them.
    import logging

    if not hasattr(logging, "_acquireLock"):
        logging._acquireLock = logging._lock.acquire
        logging._releaseLock = logging._lock.release
    # Python 3.13 dropped unittest's module-level loader helpers; tools' own test files still call them.
    import unittest

    if not hasattr(unittest, "makeSuite"):

        def _loader(prefix, sortUsing, suiteClass=None):
            loader = unittest.TestLoader()
            loader.testMethodPrefix = prefix
            if sortUsing is not None:
                loader.sortTestMethodsUsing = sortUsing
            if suiteClass is not None:
                loader.suiteClass = suiteClass
            return loader

        unittest.makeSuite = lambda testCaseClass, prefix="test", sortUsing=None, suiteClass=unittest.TestSuite: _loader(
            prefix, sortUsing, suiteClass).loadTestsFromTestCase(testCaseClass)
        unittest.getTestCaseNames = lambda testCaseClass, prefix, sortUsing=None: _loader(prefix, sortUsing).getTestCaseNames(testCaseClass)
        unittest.findTestCases = lambda module, prefix="test", sortUsing=None, suiteClass=unittest.TestSuite: _loader(
            prefix, sortUsing, suiteClass).loadTestsFromModule(module)
