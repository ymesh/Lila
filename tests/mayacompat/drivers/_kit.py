"""What the drivers share: importing a tool, small test scenes, running a tool's own unit tests."""

import ast
import importlib
import os
import sys
import unittest

from maya import cmds

# Drivers are named after their tools, so their folder must not be where imports look.
sys.path[:] = [p for p in sys.path if os.path.abspath(p or ".") != os.path.dirname(os.path.abspath(__file__))]


def add_path(*parts):
    path = "/".join(parts)
    if path not in sys.path:
        sys.path.insert(0, path)
    return path


def import_all(names):
    """Imports modules, then raises listing every one that failed and why."""
    failed = []
    for n in names:
        try:
            importlib.import_module(n)
        except BaseException as e:
            failed.append(f"{n}: {type(e).__name__} {str(e)[:140]}")
    if failed:
        raise AssertionError(f"{len(failed)} of {len(names)} modules: " + " | ".join(failed[:6]))


def modules_in(root, package=""):
    """Importable modules under a folder, Python 2 sources left out."""
    out = []
    for folder, dirs, files in os.walk(root):
        dirs[:] = sorted(d for d in dirs if d not in ("__pycache__", "tests", "vendor", ".git"))
        for f in sorted(files):
            if not f.endswith(".py") or f in ("setup.py", "__main__.py", "userSetup.py"):
                continue
            path = os.path.join(folder, f)
            try:
                with open(path, encoding="utf-8", errors="replace") as source:
                    ast.parse(source.read().lstrip("﻿"))
            except SyntaxError:
                continue
            rel = os.path.relpath(path, root).replace("\\", "/")[:-3].split("/")
            if rel[-1] == "__init__":
                rel.pop()
            name = ".".join(([package] if package else []) + rel)
            if name and all(p.isidentifier() for p in name.split(".")):
                out.append(name)
    return out


def joint_chain(names, step=5.0, bend=0.0):
    cmds.select(clear=True)
    return [cmds.joint(name=n, position=(i * step, 0, bend if i == len(names) // 2 else 0)) for i, n in enumerate(names)]


def skinned_cylinder():
    joints = []
    cmds.select(clear=True)
    for i in range(3):
        joints.append(cmds.joint(name=f"j{i}", position=(0, i * 4 - 4, 0)))
    mesh = cmds.polyCylinder(name="body", height=8, radius=1, subdivisionsY=8)[0]
    skin = cmds.skinCluster(joints, mesh, toSelectedBones=True, name="bodySkin")[0]
    return joints, mesh, skin


def near(a, b, eps=1e-4):
    a = list(a[0]) if isinstance(a, list) and a and isinstance(a[0], tuple) else a
    values = zip(list(a), list(b)) if hasattr(a, "__iter__") else [(a, b)]
    assert all(abs(x - y) <= eps for x, y in values), f"{a} is not near {b}"


def unit_tests(module):
    """Runs a tool's unittest module; a failure lists the cases that failed."""
    suite = unittest.defaultTestLoader.loadTestsFromModule(module)
    result = unittest.TestResult()
    suite.run(result)
    bad = result.failures + result.errors
    if bad:
        for case, text in bad:
            print(case, text)
        lines = [f"{case.id().split('.')[-1]}: {text.strip().splitlines()[-1][:160]}" for case, text in bad]
        raise AssertionError(f"{len(bad)} of {result.testsRun}: " + " | ".join(lines[:8]))


def functions(module, names=None, fresh=None):
    """Runs a module's test_* functions, each in a new scene that fresh(), when given, sets up; raises listing the ones that failed."""
    import traceback

    failed, ran = [], 0
    for name in names or [n for n in dir(module) if n.startswith("test_")]:
        cmds.file(new=True, force=True)
        if fresh:
            fresh()
        ran += 1
        try:
            getattr(module, name)()
        except BaseException as e:
            traceback.print_exc()
            failed.append(f"{name}: {type(e).__name__} {str(e)[:120]}")
    if failed:
        raise AssertionError(f"{len(failed)} of {ran}: " + " | ".join(failed[:10]))


def close_windows():
    from PySide6 import QtWidgets

    app = QtWidgets.QApplication.instance()
    app.processEvents()
    for w in app.topLevelWidgets():
        if w.isVisible():
            w.close()
    app.processEvents()
