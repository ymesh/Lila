import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds, mel  # noqa: E402


def texture_material(root):
    with open(root + "/quick_texture_material.py", encoding="utf-8") as f:
        compile(f.read(), "quick_texture_material.py", "exec")
    mel.eval('source "%s/randomizer.mel"' % root)


def even_selection(root):
    cmds.polyCube(name="Object001")
    cmds.select("Object001.vtx[0:3]")
    with open(root + "/even_selection.py", encoding="utf-8") as f:
        exec(compile(f.read(), "even_selection.py", "exec"), {"__name__": "tool", "cmds": cmds})
    assert len(cmds.ls(selection=True, flatten=True)) == 2, cmds.ls(selection=True, flatten=True)


def chain_maker(root):
    mel.eval('source "%s/chain_maker.mel"' % root)


STEPS = [texture_material, even_selection, chain_maker]
