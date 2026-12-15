import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def gears(root):
    kit.add_path(root)
    from gearCreator.gears2 import Gear

    gear = Gear()
    gear.create(teeth=10, length=0.3) if "create" in dir(gear) else gear.createGear(teeth=10, length=0.3)
    assert cmds.ls(type="polyPipe") or cmds.ls(type="mesh")


def renamer(root):
    from objectRenamer import renamer2

    cmds.polyCube(name="box")
    cmds.createNode("joint", name="bone")
    renamer2.rename()
    assert cmds.objExists("box_geo") and cmds.objExists("bone_jnt"), cmds.ls(dagObjects=True)


def tweener(root):
    from tweener import tweener

    cmds.polyCube(name="box")
    cmds.setKeyframe("box", attribute="tx", time=0, value=0)
    cmds.setKeyframe("box", attribute="tx", time=10, value=10)
    cmds.currentTime(5)
    cmds.select("box")
    tweener.tween(50)
    kit.near(cmds.getAttr("box.tx"), 5)


def tweener_window(root):
    from tweener import tweener

    tweener.TweenerWindow().show()
    kit.close_windows()


STEPS = [gears, renamer, tweener, tweener_window]
