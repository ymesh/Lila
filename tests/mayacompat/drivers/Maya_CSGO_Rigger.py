import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def prepare(root):
    import subprocess
    import tempfile

    kit.add_path(root, "CSGO Maya Plugin")
    # Installed as its README says, into Maya's plug-ins folder, which it reads its files from.
    location = tempfile.mkdtemp()
    os.makedirs(os.path.join(location, "bin", "plug-ins"))
    link = os.path.join(location, "bin", "plug-ins", "MP_Tools")
    subprocess.run(["cmd", "/c", "mklink", "/J", link, os.path.join(root, "CSGO Maya Plugin", "MP_Tools")], check=True, capture_output=True)
    os.environ["MAYA_LOCATION"] = location


def imports(root):
    kit.import_all(["MP_Tools", "MP_Tools.CSGOTool_v002"])


def window(root):
    from MP_Tools.CSGOTool_v002 import csgo_tool_byMP_release as rigger

    main = rigger.MainWindow()
    main.show()
    assert main.isVisible() and main.windowTitle() == "CSGO RIG TOOL BY MP"
    main.close()


# Its rigging needs CSGO models exported to FBX by its own Blender exporter, which the corpus doesn't have. The window is what runs.
WINDOW = ["window"]
STEPS = [imports, window]
