import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds, mel  # noqa: E402


def imports(root):
    kit.add_path(root, "..")
    import RMPY.nameConvention  # noqa: F401
    import RMPY.rig.rigBase  # noqa: F401


# Scripts that act on the author's own scene or the selection as they are sourced, and ones that source NameConvention.mel
# (directly or through RMRigFK.mel), which the checkout lacks. Maya fails on them the same way.
SKIP = {"RMSpine.mel", "RMCreateCharacterBypedBones.mel", "RMRiggOrder.mel", "RMINTRenameTool.mel", "INTRenameTool6.mel", "RMRiggControllers.mel",
        "RMINTAutoRigg.mel", "AttributeCopy.mel", "AutoRigger58.mel", "BlendShapes.mel", "Rivet.mel", "Selectlist.mel", "SelectRigBones.mel",
        "SkinInfluences.mel", "Test.mel"}


def mel_scripts(root):
    os.environ["MAYA_SCRIPT_PATH"] += ";" + ";".join(f for f, _, files in os.walk(root) if any(x.endswith(".mel") for x in files))
    failed = []
    for folder, _, files in os.walk(root):
        for f in files:
            if f.endswith(".mel") and "NameConvention.mel\"" not in open(os.path.join(folder, f), errors="replace").read() and f not in SKIP:
                try:
                    mel.eval('source "%s"' % os.path.join(folder, f).replace("\\", "/"))
                except Exception as e:
                    failed.append(f"{f}: {str(e).split(chr(10))[-1][:100]}")
    assert not failed, f"{len(failed)}: " + " | ".join(failed[:6])


STEPS = [imports, mel_scripts]
