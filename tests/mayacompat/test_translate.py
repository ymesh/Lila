"""maya.translate: what it writes, and that a piece of a tool leaves the same scene, results and undo before and after."""

import os
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import translate_kit as kit  # noqa: E402
from maya import cmds, translate  # noqa: E402
from maya._translate import facts  # noqa: E402

# Objects the pieces below work on, made by the piece itself so the translator can follow them.
MADE = """n = cmds.createNode("transform", name="n")
j = cmds.createNode("joint", name="j", parent=n)
m = cmds.createNode("multiplyDivide", name="m", ss=True)
l = cmds.spaceLocator(name="loc")[0]
"""

SCENES = {
    "empty": "",
    "busy": """
g = cmds.createNode("transform", name="grp")
a = cmds.polyCube(name="a")[0]
cmds.createNode("joint", name="jj", parent=g)
cmds.circle(name="ring")
cmds.createNode("multiplyDivide", name="md", ss=True)
cmds.setAttr("grp.r", 10, 20, 30)
cmds.setAttr("grp.t", 1, 2, 3)
for t, v in ((1, 0), (10, 5)):
    cmds.setKeyframe("a", attribute="tx", time=t, value=v)
cmds.playbackOptions(min=1, max=20, ast=0, aet=30)
cmds.currentTime(4)
cmds.select("a")
""",
}

# Objects of a referenced file, which keep their names and can't be deleted.
REFERENCED = """
import os, tempfile
from lila import ops
path = os.path.join(tempfile.gettempdir(), "lila_translate_kit.lila").replace("\\\\", "/")
cmds.createNode("multiplyDivide", name="md", ss=True)
cmds.createNode("joint", name="jnt", parent=cmds.createNode("transform", name="grp"))
ops.saveScene(path)
ops.newScene()
ops.createReference(path, namespace="kit")
cmds.createNode("transform", name="mine")
"""

# Pieces that convert whole.
CONVERTS = {
    "getAttr": ['result = cmds.getAttr(n + ".tx")', 'result = cmds.getAttr(f"{n}.matrix")', 'result = cmds.getAttr("%s.t" % n)[0], cmds.getAttr("{}.r".format(j))',
                'result = [cmds.getAttr(n + "." + a) for a in ("tx", "rotateY", "v")]',
                'cmds.setAttr(n + ".t", 1, 2, 3)\nresult = cmds.getAttr(n + ".worldMatrix[0]"), cmds.getAttr(f"{j}.wm[0]"), cmds.getAttr("%s.worldMatrix[0]" % l)',
                'cmds.setAttr(n + ".tx", lock=True)\nresult = cmds.getAttr(n + ".tx", lock=True), cmds.getAttr(n + ".t", l=True), cmds.getAttr(n + ".ty", lock=True)'],
    "setAttr": ['cmds.setAttr(n + ".t", 1, 2, 3)', 'cmds.setAttr(n + ".t", 1, 2, 3, type="double3")', 'cmds.setAttr(n + ".tx", 4, lock=True)', 'cmds.setAttr(n + ".v", False)',
                'for a in "xyz":\n    cmds.setAttr("%s.r%s" % (n, a), 10)\n    cmds.setAttr(n + ".s" + a, lock=True)', 'cmds.setAttr(m + ".operation", 2)',
                'cmds.setAttr(j + ".t", *cmds.getAttr(n + ".s")[0])'],
    "connectAttr": ['cmds.connectAttr(n + ".t", j + ".t")\ncmds.setAttr(j + ".rx", 4)', 'cmds.connectAttr(n + ".t", m + ".input1")\ncmds.connectAttr(m + ".output", j + ".r", f=True)',
                    'cmds.connectAttr(n + ".tx", m + ".input1X")\ncmds.setAttr(m + ".input1Y", 3)\ncmds.setAttr(n + ".tx", 3)\nresult = cmds.getAttr(m + ".outputX")',
                    'cmds.connectAttr(n + ".v", j + ".tx")',
                    'x = cmds.createNode("multMatrix", name="x", ss=True)\nd = cmds.createNode("decomposeMatrix", name="d", ss=True)\n'
                    'cmds.connectAttr(n + ".worldMatrix[0]", x + ".matrixIn[0]")\ncmds.connectAttr(j + ".matrix", "%s.matrixIn[%d]" % (x, 1))\n'
                    'cmds.connectAttr(x + ".matrixSum", d + ".inputMatrix")\ncmds.connectAttr(d + ".outputTranslate", l + ".t")\ncmds.setAttr(n + ".ty", 3)\nresult = cmds.getAttr(l + ".t")',
                    'p = cmds.createNode("plusMinusAverage", name="p", ss=True)\ncmds.setAttr(p + ".input1D[1]", 3)\ncmds.connectAttr(n + ".tx", p + ".input1D[0]")\n'
                    'cmds.setAttr(p + ".input3D[0]", 1, 2, 3)\ncmds.connectAttr(p + ".output1D", j + ".tx")', 'cmds.connectAttr(l + ".t", j + ".s")'],
    "objectType": ['result = cmds.objectType(j, isType="joint"), cmds.objectType(n)'],
    "objExists": ['result = cmds.objExists(l)', 'x = cmds.createNode("joint", name="twin")\ny = cmds.createNode("transform", name="twin", parent=x)\n'
                  'result = cmds.objExists(x), cmds.objExists(y)'],
    "delete": ["cmds.setAttr(n + '.t', 1, 2, 3)\ncmds.delete(j)\ncmds.delete(l)", "cmds.delete(m)"],
    "group": ['result = cmds.group(em=True, n="grp")', 'result = cmds.group(em=True, n="grp", p=j)', 'result = cmds.group(em=True, w=True, n="a")', 'cmds.group(em=True, n="Group")'],
    "ls": ['result = cmds.ls(type="joint"), cmds.ls(typ="joint", sn=True), cmds.ls(sl=True, type="joint")',
           'result = cmds.ls(type="joint", l=True), cmds.ls(sl=True, type="joint", long=True), cmds.ls(type="joint", long=False)'],
    "parent": ["cmds.parent(l, j)\ncmds.parent([l], n)\ncmds.parent(l, w=True)", "cmds.parent(l, j, r=True)\ncmds.parent(l, n, a=True)", "cmds.parent(j, n, r=True)", "cmds.parent(n, j)",
               "cmds.parent([l, j], n, r=True)"],
    "xform": ["cmds.xform(j, t=(1, 2, 3))\ncmds.xform(j, ro=[10, 20, 30], os=True)\ncmds.xform(j, s=(1, 2, 1))\nresult = cmds.xform(j, q=True, t=True), cmds.xform(j, q=True, m=True, ws=True)",
              "cmds.xform(j, ws=True, m=[1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 4, 5, 6, 1])\nresult = cmds.xform(j, q=True, ro=True, os=True)"],
    "select": ['cmds.select(cl=True)\nresult = cmds.ls(sl=True, type="joint")'],
    "addAttr": ['cmds.addAttr(n, ln="foo", at="double", k=True, min=0, max=5, dv=2)\ncmds.addAttr(j, ln="mode", at="enum", en="a:b", k=True)\ncmds.addAttr(j, ln="note", dt="string")',
                'cmds.addAttr(n, ln="foo", at="long")\ncmds.addAttr(n, ln="foo", at="long")'],
    "createNode": ['result = cmds.createNode("transform", n="%s")' % n for n in ("transform", "Transform", "a", "n")]
                  + ['out = []\nfor i in range(3):\n    x = cmds.createNode("transform", n="x")\n    cmds.setAttr(x + ".tx", i)\n    out.append(x)\nresult = out'],
    "spaceLocator": ['result = cmds.spaceLocator(n="a")', 'result = cmds.spaceLocator(n="Locator")[0]'],
    "warning": ['cmds.warning("careful %s" % 3)'],
    "error": ['cmds.error("no")', 'try:\n    cmds.error("no")\nexcept RuntimeError as e:\n    result = str(e)'],
    "undoInfo": ['cmds.undoInfo(openChunk=True, chunkName="x")\ntry:\n    cmds.createNode("transform", name="q")\nfinally:\n    cmds.undoInfo(closeChunk=True)',
                 'cmds.undoInfo(swf=False)\ncmds.createNode("transform", name="q")\nresult = cmds.undoInfo(q=True, swf=True)\ncmds.undoInfo(swf=True)',
                 "result = cmds.undoInfo(q=True, state=True)", "cmds.undoInfo(state=True, infinity=True)", "cmds.undoInfo(length=50)"],
    "flushUndo": ["cmds.flushUndo()"],
    "currentUnit": ['cmds.currentUnit(time="%s")' % u for u in ("film", "ntsc", "palf")],
    "autoKeyframe": ["cmds.autoKeyframe(state=True)\nresult = cmds.autoKeyframe(q=True, state=True)", "cmds.autoKeyframe(e=True, st=False)"],
    "flushUndo": ['cmds.createNode("transform", name="q")\ncmds.flushUndo()', "result = cmds.flushUndo()"],
    "currentTime": ["result = cmds.currentTime(q=True) + 1"],
    "playbackOptions": ["result = cmds.playbackOptions(q=True, min=True), cmds.playbackOptions(q=True, maxTime=True), cmds.playbackOptions(q=True, ast=True)",
                        "cmds.playbackOptions(min=3, maxTime=5 + 4)", "cmds.playbackOptions(ast=-3, aet=100)", "result = cmds.playbackOptions(q=True, fps=True)"],
    "duplicate": ['result = cmds.duplicate(n, rr=True)', 'result = cmds.duplicate(j, name="new", rr=True)', 'result = cmds.duplicate(l)[0]', 'cmds.duplicate(n, n="n")'],
    "move": ["cmds.move(1, 2, 3, n, r=True)", "cmds.setAttr(n + '.r', 10, 20, 30)\ncmds.move(1, 2.5, 3, j, relative=True)"],
    "rotate": ["cmds.rotate(10, 20, 30, n)\ncmds.rotate(1, 2, 3, j, a=True)"],
    "scale": ["cmds.scale(1, 2, 3, n)\ncmds.scale(2, 2, 2, n, r=True)\ncmds.scale(1, 2, 3, j, absolute=True)"],
    "hide": ["cmds.hide(n)\ncmds.showHidden(n)\ncmds.hide(l)"],
    "keyframe": ['result = cmds.keyframe(n, q=True, kc=True), cmds.keyframe(n, at="tx", q=True, keyframeCount=True)'],
    "sets": ['result = cmds.sets(em=True, n="S"), cmds.sets(empty=True, name="a")'],
    "file": ["cmds.file(new=True, force=True)\nresult = cmds.file(q=True, modified=True)", 'cmds.file(f=1, new=1)\ncmds.createNode("joint", name="x")'],
}

# Names that reach a call by way of functions, attributes, lists and loops.
FOLLOWED = [
    '''
def make(name):
    top = cmds.createNode("transform", name="main")
    cmds.setAttr(top + ".tx", 3)
    return top

class Tool:
    def __init__(self):
        self.ctl = None

    def go(self):
        self.ctl = make("x")
        return cmds.getAttr(self.ctl + ".tx")

t = make("y")
result = Tool().go(), cmds.getAttr(t + ".tx")
''',
    '''
def _tint(node, axis="x"):
    return cmds.getAttr("%s.t%s" % (node, axis))

made = [cmds.createNode("transform", name=n) for n in ("a", "b")]
for i, n in enumerate(made):
    result = _tint(n), _tint(n, "y")
first, second = made[0], made[-1]
result = result, cmds.objectType(first), [cmds.getAttr(x + ".rx") for x in sorted(made)]
''',
    '''
jnts = cmds.ls(type="joint") or []
jnts.append(cmds.createNode("joint", name="extra"))
result = {}
for j in jnts[1:]:
    for a in ("jointOrientX", "radius"):
        result[a] = cmds.getAttr(f"{j}.{a}")
''',
]

# What the tool's own checks say an object is. The lists stay, and what is done with their objects converts.
CHECKED = '''
result = []
for x in cmds.ls(long=True):
    if cmds.nodeType(x) == "joint":
        result.append(cmds.getAttr(x + ".radius"))
for x in cmds.listRelatives(cmds.createNode("transform", name="none"), children=True) or []:
    if not cmds.objectType(x, isType="joint"):
        continue
    result.append(cmds.getAttr(x + ".jointOrientX"))
for x in cmds.ls(sl=True):
    if cmds.objectType(x) in ("joint", "multiplyDivide"):
        result.append(cmds.objExists(x))
'''

# Pieces where something has to stay, because Lila's command would do something else there.
STAYS = {
    "a locked attribute": 'cmds.setAttr(n + ".tx", lock=True)\ncmds.setAttr(n + ".tx", 4)',
    "a part of it is locked": 'cmds.setAttr(n + ".tx", lock=True)\ncmds.setAttr(n + ".t", 1, 2, 3)',
    "a driven attribute": 'cmds.connectAttr(n + ".t", j + ".t")\ncmds.setAttr(j + ".tx", 4)',
    "a constrained one": 'cmds.parentConstraint(n, j)\ncmds.setAttr(j + ".tx", 4)',
    "an input in use": 'cmds.connectAttr(n + ".tx", j + ".ty")\ncmds.connectAttr(n + ".tz", j + ".ty")',
    "a loop through the hierarchy": 'cmds.connectAttr(j + ".tx", n + ".ty")',
    "a matrix on a locked object": 'cmds.setAttr(n + ".tx", lock=True)\ncmds.xform(n, m=[1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 4, 5, 6, 1])',
    "a loop": 'cmds.connectAttr(m + ".output", j + ".r")\ncmds.connectAttr(j + ".r", m + ".input1")',
    "an object to itself": 'cmds.connectAttr(n + ".tx", n + ".ty")',
    "another function may touch it": 'str.lower("x")\ncmds.setAttr(n + ".tx", 4)',
    "an object of an earlier turn": 'made = []\nfor i in range(2):\n    x = cmds.createNode("transform", n="x")\n    made.append(x)\n    for q in made:\n        cmds.setAttr(q + ".tx", 1, lock=True)',
    "a mix of objects": 'x = n if cmds.getAttr(n + ".v") else cmds.ls()[0]\nresult = cmds.getAttr(x + ".tx")',
    "a shape": 's = cmds.polyCube(name="box")[0]\nresult = cmds.objExists(cmds.listRelatives(s, shapes=True)[0])',
    "a group with a child": "cmds.delete(n)",
    "keys cut": 'cmds.setKeyframe(n, at="tx", t=1, v=2)\ncmds.cutKey(n, at="tx", cl=True)\nresult = cmds.getAttr(n + ".tx")',
    "a name written out": 'result = cmds.objExists("persp")',
    "something that drives another": 'x = cmds.createNode("transform", name="x1")\ny = cmds.createNode("transform", name="y1")\n'
                                     'cmds.connectAttr(x + ".ty", y + ".rz")\ncmds.delete(x)',
    "the type of a name two objects share": 'x = cmds.createNode("joint", name="twin")\ncmds.createNode("transform", name="twin", parent=x)\n'
                                           'result = cmds.nodeType(x)',
    "something a try may have deleted": "try:\n    cmds.delete(l)\nexcept RuntimeError:\n    pass\nresult = cmds.objExists(l)",
    "something deleted with others": "cmds.delete([l, j])\nresult = cmds.objExists(l)",
    "something deleted": "cmds.delete(l)\nresult = cmds.objExists(l)",
    "the world matrix of something deleted, whose name a default camera has": 'x = cmds.createNode("joint", name="top", parent=n)\ncmds.delete(x)\n'
                                                                             'result = cmds.getAttr(x + ".worldMatrix")',
    "a set of something deleted": 'cmds.delete(l)\nresult = cmds.sets(l, name="S")',
    "utility nodes of a type": 'result = cmds.ls(type="multiplyDivide")',
    "a utility node by an object's name": 'result = cmds.createNode("reverse", name="jj", ss=True), cmds.rename(m, "jj")',
    "a camera's name": 'result = cmds.createNode("transform", name="top")',
    "a shape's name": 'result = cmds.createNode("transform", name="aShape")',
    "a name Lila refuses": 'result = cmds.createNode("transform", name="a b")',
    "no name": 'result = cmds.createNode("transform")',
    "a name of Lila's own": 'cmds.addAttr(n, ln="space", at="double")\nresult = cmds.listAttr(n, ud=True)',
    "what is selected": 'result = cmds.ls(sl=True)',
    "pivots in world space": "cmds.xform(n, rp=(1, 2, 3))\nresult = cmds.xform(n, q=True, ws=True, t=True)",
    "a list a function inside adds to": 'made = [n]\ndef add():\n    made.append(cmds.ls()[0])\nadd()\nresult = [cmds.getAttr(x + ".tx") for x in made if cmds.objectType(x) == "transform"]',
    "a generator that locks between turns": 'def gen(x):\n    yield 1\n    cmds.setAttr(x + ".tx", lock=True)\n    yield 2\ng = gen(n)\nk = cmds.createNode("transform", name="k")\n'
                                            'def lock():\n    yield 1\n    cmds.setAttr(k + ".tx", lock=True)\n    yield 2\nfor i in (lambda: lock())():\n    cmds.setAttr(k + ".tx", i)',
    "a property that drives it": 'class P:\n    @property\n    def go(self):\n        cmds.setAttr(k + ".tx", lock=True)\np = P()\nk = cmds.createNode("transform", name="k")\np.go\ncmds.setAttr(k + ".tx", 1)',
    "a context that drives it": 'class P:\n    def __enter__(self):\n        cmds.setAttr(k + ".tx", lock=True)\n    def __exit__(self, *a):\n        pass\np = P()\n'
                                'k = cmds.createNode("transform", name="k")\nwith p:\n    cmds.setAttr(k + ".tx", 1)',
    "a key function that drives it": 'def key(x):\n    cmds.setAttr(k + ".tx", lock=True)\n    return x\nk = cmds.createNode("transform", name="k")\nsorted([1, 2], key=key)\ncmds.setAttr(k + ".tx", 1)',
    "code run from text": 'x = n\nexec("x = cmds.listRelatives(l, shapes=True)[0]")\nresult = cmds.getAttr(x + ".v"), cmds.ls(x)',
    "a time given as text": 'cmds.currentTime("10f")\nresult = cmds.currentTime(q=True)',
    "parenting a joint, which keeps its place in its orient in Maya": 'cmds.select(clear=True)\na = cmds.joint()\ncmds.select(clear=True)\nb = cmds.joint(position=(1, 2, 0))\ncmds.setAttr(a + ".rz", 30)\ncmds.parent(b, a)\nresult = cmds.getAttr(b + ".jointOrient"), cmds.getAttr(b + ".r")',
    "setting the time, an undo step in Maya": "cmds.currentTime(9, e=True)\nx = 3\ncmds.currentTime(x + 2, edit=False)",
}


class Behaviour(unittest.TestCase):
    def check(self, code, setup, whole):
        text, report, differs = kit.compare(code, setup)
        self.assertEqual(differs, [], text)
        if whole:
            self.assertEqual([x for x in report["left"] if x[2] != "createNode"], [], text)
            self.assertFalse([x for x in report["left"] if "hierarchy" not in x[3]], text)
        else:
            self.assertTrue(report["left"], text)
            self.assertIn("# TODO(lila): maya.cmds.", text)

    def test_converts(self):
        for name, pieces in CONVERTS.items():
            for piece in pieces:
                for scene, setup in SCENES.items():
                    with self.subTest(name=name, piece=piece, scene=scene):
                        self.check(MADE + piece, setup, True)

    def test_every_rule_is_tried(self):
        from maya import _registry

        rules = {n for n, e in _registry.EQUIVALENTS.items() if e.rule}
        self.assertEqual(rules - {n.strip() for n in CONVERTS} - {"refresh", "showHidden"}, set())

    def test_every_node_type(self):
        from maya._equivalents import scene

        for kind in sorted(scene.NODES - scene.DAG):
            piece = (f'x = cmds.createNode("{kind}", name="x", ss=True)\ny = cmds.createNode("{kind}", name="y", ss=True)\ncmds.delete(x)\nresult = cmds.objectType(y)')
            with self.subTest(kind):
                self.check(piece, "", True)

    def test_checked_types(self):
        text, report, differs = kit.compare(CHECKED, SCENES["busy"])
        self.assertEqual(differs, [], text)
        self.assertEqual({x[2] for x in report["left"]}, {"ls", "listRelatives", "nodeType", "objectType"}, text)

    def test_referenced_objects(self):
        for piece in ('cmds.parent(cmds.ls(type="joint")[0], w=True, r=True)',
                      'cmds.parent(cmds.createNode("joint", name="x"), cmds.ls(type="joint")[0], r=True)', 'result = cmds.ls(type="joint", l=True), cmds.getAttr(cmds.ls(type="joint")[0] + ".t")'):
            with self.subTest(piece):
                self.check(piece, REFERENCED, True)

    def test_what_the_analysis_follows(self):
        for piece in FOLLOWED:
            with self.subTest(piece):
                self.check(piece, SCENES["busy"], True)

    def test_stays(self):
        for name, piece in STAYS.items():
            with self.subTest(name=name):
                self.check(MADE + piece, SCENES["busy"], False)


class Mel(unittest.TestCase):
    """MEL inside a Python tool, and beside it."""

    def test_spelled_out(self):
        for piece in ("mel.eval('select -cl  ;')", "def f():\n    if True:\n        mel.eval('file -f -new; undoInfo -state 0; playbackOptions -min 7')\nf()",
                      "mel.eval('warning \"careful\"')", "mel.eval('playbackOptions -min 3 -max 9;')"):
            with self.subTest(piece):
                text, report, differs = kit.compare("from maya import mel\n" + piece, SCENES["busy"])
                self.assertEqual((report["left"], differs), ([], []), text)
                self.assertNotIn("mel.eval", text)

    def test_stays(self):
        for piece, why in (("mel.eval('select -r a')", "its select: "), ("x = mel.eval('ls')", "what the MEL gives back is used"), ("mel.eval('$x = 3')", "the MEL sets variables"),
                           ("mel.eval(cmd)", "the MEL is made as it runs"), ("mel.eval('myOwnProc 1')", "the MEL has no exact Python")):
            with self.subTest(piece):
                text, report = translate.source("from maya import mel\n" + piece + "\n")
                self.assertIn(piece + "  # TODO(lila): maya.mel.eval", text)
                self.assertTrue(report["left"][0][3].startswith(why), report["left"])

    def test_file(self):
        import tempfile

        script = "// the top\nglobal proc string top() {\n    undoInfo -openChunk;\n    string $n = `createNode \"transform\" -n \"main\"`;\n    undoInfo -closeChunk;\n    return $n;\n}\n"
        with tempfile.TemporaryDirectory() as d:
            source, out = os.path.join(d, "in"), os.path.join(d, "out")
            os.makedirs(source)
            for name, text in (("a.mel", script), ("b.mel", script), ("b.py", "x = 1\n"), ("bad.mel", "proc {")):
                with open(os.path.join(source, name), "w", newline="\n") as f:
                    f.write(text)
            reports = translate.folder(source, out)
            self.assertEqual(sorted(os.listdir(out)), ["a.mel", "a.py", "b.mel", "b.py", "b_mel.py", "bad.mel"])
            with open(os.path.join(out, "a.mel"), newline="") as f:
                self.assertEqual(f.read(), script)
            with open(os.path.join(out, "a.py")) as f:
                made = f.read()
        self.assertIn("# the top", made)
        self.assertIn("    undoInfo(openChunk=True)\n", made)
        space = {}
        cmds.file(new=True, force=True)
        exec(compile(made, "a.py", "exec"), space)
        self.assertEqual(space["top"](), "main")
        self.assertEqual(reports["a.mel"]["apis"], {"procs": [1, 0], "cmds from MEL": [3, 0]})
        self.assertTrue(reports["bad.mel"]["error"])


class Golden(unittest.TestCase):
    def one(self, line, before=MADE):
        text, report = translate.source(kit.HEAD + before + line + "\n")
        # The utility node of MADE stays on maya.cmds.
        report["left"] = [x for x in report["left"] if x[2] != "createNode"]
        return text.splitlines()[-1], report

    def test_text(self):
        for before, after in (
            ('cmds.setAttr("{}.t".format(n), 1, 2, 3, type="double3")', 'setAttr("{}.t".format(n), 1, 2, 3)'),
            ('x = cmds.getAttr(n + ".t")[0]', 'x = tuple(getAttr(n + ".t"))'),
            ('x = cmds.getAttr(n + ".t")', 'x = [tuple(getAttr(n + ".t"))]'),
            ('cmds.createNode("transform", n="x", ss=True)', 'createNode("transform", name="x", skipSelect=True)'),
            ("cmds.parent(j, l, r=True, a=False)", "parent(j, l, relative=True)"),
            ("cmds.parent(j, w=1, r=1)  # why", "parent(j, world=1, relative=1)  # why"),
            ("cmds.xform(j, os=True, q=True, t=True)", "xform(j, query=True, translation=True)"),
            ('cmds.xform(j, t=(1, 2, 3), os=True)', 'xform(j, translation=(1, 2, 3))'),
            ('x = cmds.spaceLocator(n="a")[0]', 'x = spaceLocator(name="a")'),
            ("cmds.undoInfo(ock=True, cn='x')", "undoInfo(openChunk=True, chunkName='x')"),
            ('cmds.error("no %s" % n)', 'raise RuntimeError("no %s" % n)'),
            ("cmds.file(new=True, f=True)", "newScene()"),
            ("x = cmds.currentTime(q=True)", 'x = currentTime() * playbackOptions(query=True)["fps"]'),
            ("x = cmds.currentTime(q=True) ** 2", 'x = (currentTime() * playbackOptions(query=True)["fps"]) ** 2'),
        ):
            with self.subTest(before):
                line, report = self.one(before)
                self.assertEqual(line, after)
                self.assertEqual(report["left"], [])

    def test_layout_is_kept(self):
        text, _ = translate.source(kit.HEAD + 'x = cmds.createNode(  # the top\n    "transform",\n    n="main",  # its name\n)\n')
        self.assertEqual(text, 'from lila.ops import createNode\nx = createNode(  # the top\n    "transform",\n    name="main",  # its name\n)\n')

    def test_marks(self):
        text, report = translate.source(kit.HEAD + 'x = (cmds.ls(\n    sl=True) +\n     cmds.ls())  # both\ny = """\n%s""" % cmds.ls()\nz = cmds.pointConstraint\n')
        self.assertIn("x = (cmds.ls(  # TODO(lila): maya.cmds.ls\n", text)
        self.assertIn("cmds.ls())  # both\n", text)
        self.assertEqual(report["kept"], 3)
        self.assertEqual(report["values"], [(7, "maya.cmds", "pointConstraint")])
        compile(text, "t", "exec")

    def test_names_of_its_own(self):
        text, _ = translate.source(kit.HEAD + 'def build(parent, undoInfo=None):\n    cmds.undoInfo(openChunk=True)\n    cmds.file(new=True, force=True)\n')
        self.assertIn("from lila.ops import newScene, undoInfo as lila_undoInfo\n", text)
        self.assertIn("    lila_undoInfo(openChunk=True)\n", text)

    def test_a_parameter_called_cmds(self):
        text, report = translate.source("def build(cmds):\n    cmds.flushUndo()\n")
        self.assertEqual((text, report["converted"], report["kept"]), ("def build(cmds):\n    cmds.flushUndo()\n", 0, 0))

    def test_header(self):
        text, _ = translate.source('#!/usr/bin/env python\n# -*- coding: utf-8 -*-\n"""Doc."""\nfrom __future__ import print_function\n\nfrom maya import cmds\n\n# why\ncmds.flushUndo()  # this\n')
        self.assertEqual(text, '#!/usr/bin/env python\n# -*- coding: utf-8 -*-\n"""Doc."""\nfrom __future__ import print_function\n\nfrom lila.ops import flushUndo\n\n# why\nflushUndo()  # this\n')
        text, _ = translate.source("import maya.cmds as mc\r\nmc.flushUndo()\r\n")
        self.assertEqual(text, "from lila.ops import flushUndo\r\nflushUndo()\r\n")

    def test_qt(self):
        text, _ = translate.source("from PySide2 import QtWidgets\nb = QtWidgets.QPushButton()\n")
        self.assertEqual(text, "from PySide6 import QtWidgets\nb = QtWidgets.QPushButton()\n")
        for left in ("from PySide2 import QtWidgets\na = QtWidgets.QAction()\n", "from PySide2.QtWidgets import *\n", "from PySide2 import QtGui\nQtGui.QFont().setWeight(75)\n", "from PySide2 import QtWidgets\nQtWidgets.QLabel().setPixmap('a.png')\n",
                     "try:\n    from PySide6 import QtCore\nexcept ImportError:\n    from PySide2 import QtCore\n"):
            with self.subTest(left):
                text, report = translate.source(left)
                self.assertEqual(text, left)
                self.assertTrue(report["left"])

    def test_main_window(self):
        text, _ = translate.source("import maya.OpenMayaUI as omui\nfrom shiboken2 import wrapInstance\nfrom PySide2 import QtWidgets\n"
                                   "w = wrapInstance(int(omui.MQtUtil.mainWindow()), QtWidgets.QWidget)\n")
        self.assertIn("from lila.ui import main_window\n", text)
        self.assertIn("w = main_window()\n", text)

    def test_main_window_in_a_variable(self):
        head = "import maya.OpenMayaUI as omui\nfrom shiboken6 import wrapInstance\nfrom PySide6 import QtWidgets\ndef top():\n    ptr = omui.MQtUtil.mainWindow()\n"
        text, report = translate.source(head + "    if ptr is not None:\n        return wrapInstance(int(ptr), QtWidgets.QWidget)\n")
        self.assertIn("    ptr = main_window()\n    if ptr is not None:\n        return ptr\n", text)
        self.assertEqual(report["left"], [])
        text, report = translate.source(head + "    print(int(ptr))\n    return wrapInstance(int(ptr), QtWidgets.QWidget)\n")
        self.assertEqual(text.count("mainWindow()"), 1)
        self.assertEqual(len(report["left"]), 1)

    def test_messages(self):
        text, report = translate.source("from maya import OpenMaya as om\nom.MGlobal.displayWarning('a %s' % x)\nom.MGlobal.displayInfo('b')\n")
        self.assertEqual(text, "from lila import info, warning\nwarning('a %s' % x)\ninfo('b')\n")

    def test_pymel(self):
        text, report = translate.source("import pymel.core as pm\npm.undoInfo(ock=True)\npm.select(cl=True)\npm.error('no')\n")
        self.assertEqual(text, "from lila.ops import select, undoInfo\nundoInfo(openChunk=True)\nselect(clear=True)\nraise RuntimeError('no')\n")
        self.assertEqual(report["apis"], {"pymel": [3, 0]})

    def test_fields_set_elsewhere(self):
        tool = kit.HEAD + "class A:\n    def a(self):\n        self.n = cmds.createNode('joint', name='j')\n    def b(self):\n        return cmds.objectType(self.n)\n"
        self.assertEqual(translate.source(tool)[1]["kept"], 0)
        self.assertEqual(translate.source(tool, facts.Foreign(fields={"n"}))[1]["kept"], 1)
        self.assertEqual(translate.source(tool + "A().n = 'x'\n")[1]["kept"], 1)

    def test_other_apis_are_counted(self):
        _, report = translate.source("import pymel.core as pm\nimport maya.api.OpenMaya as om\npm.ls()\npm.select(x)\nom.MVector(1, 2, 3)\n")
        self.assertEqual({k: v[1] for k, v in report["apis"].items()}, {"pymel": 2, "OpenMaya": 1})

    def test_deep(self):
        for text in ("x = " + " + ".join(["a"] * 2500) + "\ncmds.flushUndo()\n", "if a == 0:\n    pass\n" + "".join(f"elif a == {i}:\n    pass\n" for i in range(1, 1500)) + "cmds.flushUndo()\n"):
            made, report = translate.source(kit.HEAD + text)
            self.assertEqual((report["error"], report["converted"]), (None, 1))

    def test_separators_that_end_no_line(self):
        tool = kit.HEAD + "x = 'a\u2028b\x0cc\x85'\n\x0ccmds.flushUndo()\ny = 'é'; cmds.flushUndo()\n"
        text, _ = translate.source(tool)
        self.assertEqual(text, tool.replace(kit.HEAD, "from lila.ops import flushUndo\n").replace("cmds.", ""))

    def test_suggestions_change_nothing(self):
        tool = kit.HEAD + "def f(node):\n    cmds.setAttr(node + '.tx', 1)\n    cmds.select(node)\n    cmds.button(label='x')\n"
        text, report = translate.source(tool)
        self.assertEqual(report["converted"], 0)
        self.assertIn("cmds.setAttr(node + '.tx', 1)  # TODO(lila): maya.cmds.setAttr. Maybe setAttr(node + '.tx', 1); check that it names a Lila object", text)
        self.assertIn("cmds.select(node)  # TODO(lila): maya.cmds.select. Maybe select(node); check: Lila keeps selected vertices", text)
        self.assertIn("cmds.button(label='x')  # TODO(lila): maya.cmds.button\n", text)
        self.assertEqual([(line, what) for line, what, _ in report["suggested"]], [(3, "setAttr(node + '.tx', 1)"), (4, "select(node)")])
        self.assertNotIn("lila", text.split("\n")[0])

    def test_a_command_the_file_replaces(self):
        text, report = translate.source(kit.HEAD + "cmds.flushUndo = print\ncmds.flushUndo()\ncmds.warning('x')\n")
        self.assertEqual(report["left"], [(3, "cmds", "flushUndo", "the file replaces it with its own")])
        self.assertIn("\nwarning('x')\n", text)

    def test_files_that_take_from_each_other(self):
        tool = kit.HEAD + "cmds.flushUndo()\n"
        self.assertNotIn("import cmds", translate.source(tool, module="util")[0])
        self.assertIn("import cmds", translate.source(tool, facts.Foreign(names={"cmds"}), "util")[0])
        text, _ = translate.source(tool, facts.Foreign(names={"*"}, stars={"util"}), "util")
        self.assertIn("from lila.ops import flushUndo as _lila_flushUndo\nfrom maya import cmds\n_lila_flushUndo()\n", text)

    def test_not_python_3(self):
        text, report = translate.source("print 'x'\n")
        self.assertEqual(text, "print 'x'\n")
        self.assertIn("not Python 3", report["error"])


class Editor(unittest.TestCase):
    def test_result(self):
        made = translate.for_editor(kit.HEAD + "cmds.flushUndo()\ncmds.ls()\n", "<Untitled-1>")
        self.assertTrue(made["changed"])
        self.assertIn("flushUndo()\n", made["text"])
        self.assertEqual(made["report"], "Translated 1 Maya call, 1 left on Maya's modules\n  File \"<Untitled-1>\", line 3: maya.cmds.ls: shapes and components may be in it")

    def test_nothing_to_do(self):
        self.assertEqual(translate.for_editor("print(1)", "t"), {"text": "print(1)", "changed": False, "report": "No Maya calls to translate"})
        made = translate.for_editor("print 'x'", "t")
        self.assertFalse(made["changed"])
        self.assertIn("Not translated: not Python 3", made["report"])


class Recordings(unittest.TestCase):
    def test_dynamic_calls_are_explained(self):
        import tempfile

        from maya._translate import trace

        tool = "from maya import cmds\ndef go(**kw):\n    cmds.createNode('joint', **kw)\n    return getattr(cmds, 'l' + 's')()\n"
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "in", "tool.py")
            os.makedirs(os.path.dirname(path))
            with open(path, "w") as f:
                f.write(tool)
            space = {}
            exec(compile(tool, path, "exec"), space)
            before = cmds.createNode
            with trace.recording() as seen:
                space["go"](name="a")
            self.assertIs(cmds.createNode, before)
            trace.save(seen, os.path.join(d, "seen.json"))
            report = translate.folder(os.path.dirname(path), os.path.join(d, "out"), trace=os.path.join(d, "seen.json"))["tool.py"]
        self.assertEqual([why for _, _, _, why in report["left"]],
                         ["flags come from a dict. When run it was cmds.createNode(name)", "the command's name is made as it runs. When run it was cmds.ls()"])
        self.assertEqual(report["converted"], 0)


class Files(unittest.TestCase):
    def test_folder(self):
        import tempfile

        with tempfile.TemporaryDirectory() as d:
            source, out = os.path.join(d, "in"), os.path.join(d, "out")
            os.makedirs(os.path.join(source, "sub"))
            files = {"a.py": b"\xef\xbb\xbffrom maya import cmds\r\ncmds.flushUndo()\r\n", "sub/b.py": "# -*- coding: latin-1 -*-\nx = '\u00e9'\n".encode("latin-1"), "c.txt": b"kept", "bad.py": b"x = '\xff'\n"}
            for name, data in files.items():
                with open(os.path.join(source, name), "wb") as f:
                    f.write(data)
            reports = translate.folder(source, out)
            read = {name: open(os.path.join(out, name), "rb").read() for name in files}
            self.assertEqual(read, {**files, "a.py": b"\xef\xbb\xbffrom lila.ops import flushUndo\r\nflushUndo()\r\n"})
            self.assertEqual({name: open(os.path.join(source, name), "rb").read() for name in files}, files)
            self.assertIn("encoding", reports["bad.py"]["error"])
            self.assertIn("a.py: maya.cmds 1 converted 0 left", translate.summary(reports))
            for inside in (source, os.path.join(source, "out"), d):
                with self.assertRaises(ValueError):
                    translate.folder(source, inside)

    def test_mel_calls_between_files(self):
        import importlib
        import tempfile

        files = {
            "names.mel": 'global proc string RMPrefix(string $s) { return ("pre_" + $s); }\nglobal proc stays() { hilite; }\n',
            "use.mel": "global proc string useIt(string $s) { return RMPrefix($s) + RMPrefix(\"b\"); }\nglobal proc useStays() { stays(); }\n",
            "loud.mel": 'global proc string withStatements() { return "x"; }\nprint "loaded\\n";\n',
            "useLoud.mel": "global proc string useLoud() { return withStatements(); }\n",
            "dup1.mel": 'global proc string dup() { return "1"; }\n',
            "dup2.mel": 'global proc string dup() { return "2"; }\n',
            "useDup.mel": "global proc string useDup() { return dup(); }\n",
        }
        with tempfile.TemporaryDirectory() as d:
            source, out = os.path.join(d, "in"), os.path.join(d, "out")
            os.makedirs(source)
            for name, text in files.items():
                with open(os.path.join(source, name), "w", encoding="utf-8") as f:
                    f.write(text)
            reports = translate.folder(source, out)
            made = open(os.path.join(out, "use.py"), encoding="utf-8").read()
            self.assertIn("from names import RMPrefix", made)
            self.assertNotIn("stays", made.split("def useIt")[0])
            left = {(f, proc): why for f, r in reports.items() for _, api, proc, why in r["left"] if api == "procs"}
            self.assertIn(("use.mel", "useStays"), left)
            self.assertIn("isn't in the file", left["useLoud.mel", "useLoud"])
            self.assertIn("isn't in the file", left["useDup.mel", "useDup"])
            sys.path.insert(0, out)
            try:
                for name in ("names", "use"):
                    sys.modules.pop(name, None)
                use = importlib.import_module("use")
                self.assertEqual(use.useIt("a"), "pre_apre_b")
            finally:
                sys.path.remove(out)
                for name in ("names", "use"):
                    sys.modules.pop(name, None)
            from maya import mel

            mel.eval('source "{0}/names.mel"; source "{0}/use.mel";'.format(source.replace("\\", "/")))
            self.assertEqual(mel.eval('useIt("a")'), "pre_apre_b")

    def test_attribute_table_is_current(self):
        script = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), "scripts", "maya_attribute_table.py")
        done = subprocess.run([sys.executable, "-q", "-b", script, "--check"], capture_output=True, text=True, timeout=280)
        self.assertEqual(done.returncode, 0, done.stdout[-600:] + done.stderr[-600:])


result = unittest.TextTestRunner(stream=sys.stdout).run(unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__]))
if not result.wasSuccessful():
    raise SystemExit(1)
