import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def windows(root):
    import importlib

    for folder in ("lookdev", "modeling", "utility"):
        kit.add_path(root, folder)
    # The repath tool works from where the scene is in a show's folders.
    cmds.file(rename="X:/show/seq/shot/asset/shade/work/maya/scenes/a.ma")
    failed = []
    for n in ("lx_deepCleanScene", "lx_shaderAssignTool", "lx_creaseUtility", "lx_modelCompare", "lx_selectionUtility", "lx_uvClean",
              "lx_duplicateShader", "lx_manualTextureRepathTool", "lx_get_object_size", "lx_rigTransferToolkit"):
        try:
            m = importlib.import_module(n)
            if hasattr(m, "createUI"):
                m.createUI("test")
            elif n != "lx_get_object_size":
                m.run()
        except Exception as e:
            failed.append(f"{n}: {type(e).__name__} {e}")
    kit.close_windows()
    assert not failed, " | ".join(failed)


def clean_scene(root):
    import lx_deepCleanScene

    cmds.polyCube(name="cube")
    cmds.setAttr("cube.t", 1, 2, 3)
    cmds.select("cube")
    lx_deepCleanScene.freeze_all_transforms()
    kit.near(cmds.getAttr("cube.t"), (0, 0, 0))


STEPS = [windows, clean_scene]
