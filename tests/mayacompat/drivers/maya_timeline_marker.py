import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def prepare(root):
    kit.add_path(root, "scripts")


def imports(root):
    kit.import_all(kit.modules_in(os.path.join(root, "scripts", "timeline_marker"), "timeline_marker"))


def markers(root):
    import tempfile

    from timeline_marker import install
    from timeline_marker.ui import TimelineMarker

    install.execute()
    TimelineMarker.add(5, [255, 0, 0], "hit")
    TimelineMarker.add(12, [0, 255, 0], "land")
    TimelineMarker.remove(12)
    TimelineMarker.get_instance().write_to_scene()
    path = tempfile.mkdtemp() + "/marked.lila"
    cmds.file(rename=path)
    cmds.file(save=True, force=True)
    cmds.file(new=True, force=True)
    assert not TimelineMarker.get_instance().data
    cmds.file(path, open=True, force=True)
    marks = TimelineMarker.get_instance().data
    assert list(marks) == [5] and marks[5].comment == "hit" and list(marks[5].colour) == [255, 0, 0], marks


# It draws on the time slider, which only Lila's window has.
WINDOW = ["markers"]
STEPS = [imports, markers]
