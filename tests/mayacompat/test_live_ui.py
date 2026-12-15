"""Maya UI calls in a running Lila: windows, docks, menus, the Channel Box and clicks. Runs inside lila.exe, started offscreen by
ctest with -c, and ends the process with the suite's result as its exit code."""

import ctypes
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from maya import cmds, mel  # noqa: E402


def widget(name, kind):
    import maya.OpenMayaUI as omui
    from PySide6 import QtWidgets
    from shiboken6 import wrapInstance

    return wrapInstance(int(omui.MQtUtil.findControl(name)), getattr(QtWidgets, kind))


class LiveUi(unittest.TestCase):
    def setUp(self):
        cmds.file(new=True, force=True)
        cmds.polyCube(name="box")
        cmds.select("box")

    def tearDown(self):
        for name in ("w", "wc", "wc2", "MyDockWorkspaceControl"):
            for kind in (cmds.window, cmds.workspaceControl):
                if kind(name, exists=True):
                    cmds.deleteUI(name)

    def test_window_and_button(self):
        cmds.window("w", title="T")
        cmds.columnLayout()
        cmds.button("b", label="Go", command="cmds.move(1, 0, 0, 'box')")
        cmds.floatSliderGrp("s", label="v", field=True, value=0.5)
        cmds.showWindow("w")
        self.assertTrue(cmds.window("w", query=True, exists=True))
        widget("b", "QPushButton").click()
        self.assertEqual(cmds.getAttr("box.tx"), 1.0)
        cmds.deleteUI("w")
        self.assertFalse(cmds.window("w", exists=True))

    def test_dock(self):
        cmds.workspaceControl("wc", label="Dock", retain=False, uiScript="from maya import cmds; cmds.columnLayout(); cmds.button('inDock', label='x')")
        self.assertTrue(cmds.workspaceControl("wc", query=True, exists=True))
        self.assertTrue(cmds.button("inDock", exists=True))
        cmds.deleteUI("wc")
        self.assertFalse(cmds.workspaceControl("wc", query=True, exists=True))

    def test_docked_button_undoes(self):
        cmds.workspaceControl("wc2", label="Two", dockToMainWindow=("right", 1),
                              uiScript="from maya import cmds; cmds.columnLayout(); cmds.button('in2', label='x', command='cmds.setAttr(\"box.ty\", 5)')")
        widget("in2", "QPushButton").click()
        self.assertEqual(cmds.getAttr("box.ty"), 5.0)
        self.assertEqual(cmds.undoInfo(query=True, undoName=True), 'cmds.setAttr("box.ty", 5)')
        cmds.undo()
        self.assertEqual(cmds.getAttr("box.ty"), 0.0)

    def test_docks_made_again(self):
        for _ in range(3):
            if cmds.workspaceControl("wc2", exists=True):
                cmds.deleteUI("wc2")
            cmds.workspaceControl("wc2", label="T")
        self.assertTrue(cmds.workspaceControl("wc2", exists=True))

    def test_main_window_menu_and_shelf(self):
        main = mel.eval("$tmp = $gMainWindow")
        self.assertTrue(main)
        cmds.menu("mm", label="Tools", parent=main)
        cmds.menuItem("mi", label="A", command="print(1)")
        self.assertEqual(cmds.menu("mm", query=True, itemArray=True), ["mi"])
        cmds.deleteUI("mm")
        self.assertTrue(mel.eval("$tmp = $gShelfTopLevel"))

    def test_channel_box_and_panels(self):
        self.assertTrue(cmds.channelBox("mainChannelBox", query=True, exists=True))
        self.assertEqual(cmds.channelBox("mainChannelBox", query=True, mainObjectList=True), ["box"])
        self.assertTrue(cmds.getPanel(all=True))
        self.assertTrue(cmds.getPanel(type="modelPanel"))

    def test_view_colour_buffer(self):
        import os
        import tempfile

        from maya import OpenMaya as om1
        from maya import OpenMayaUI as omui1

        view = omui1.M3dView.active3dView()
        image = om1.MImage()
        view.readColorBuffer(image, True)
        w, h = om1.MScriptUtil(), om1.MScriptUtil()
        wp, hp = w.asUintPtr(), h.asUintPtr()
        image.getSize(wp, hp)
        self.assertEqual((om1.MScriptUtil.getUint(wp), om1.MScriptUtil.getUint(hp)), (view.portWidth(), view.portHeight()))
        image.resize(64, 64, True)
        with tempfile.TemporaryDirectory() as folder:
            image.writeToFile(os.path.join(folder, "thumb.jpg"), "jpg")
            self.assertTrue(os.path.getsize(os.path.join(folder, "thumb.jpg")) > 0)

    def test_main_window_from_qt(self):
        import maya.OpenMayaUI as omui
        from PySide6 import QtWidgets
        from shiboken6 import wrapInstance

        window = wrapInstance(int(omui.MQtUtil.mainWindow()), QtWidgets.QMainWindow)
        self.assertTrue(window.isVisible())

    def test_dockable_mixin(self):
        from maya.app.general.mayaMixin import MayaQWidgetDockableMixin
        from PySide6 import QtWidgets

        class Panel(MayaQWidgetDockableMixin, QtWidgets.QWidget):
            pass

        panel = Panel()
        panel.setObjectName("MyDock")
        panel.show(dockable=True)
        self.assertTrue(panel.isVisible())
        self.assertTrue(cmds.workspaceControl("MyDockWorkspaceControl", query=True, exists=True))

    def test_selection_job(self):
        heard = []
        job = cmds.scriptJob(event=["SelectionChanged", lambda: heard.append(1)])
        cmds.select(clear=True)
        cmds.scriptJob(kill=job)
        self.assertTrue(heard)


if __name__ == "__main__":
    result = unittest.TextTestRunner(verbosity=1).run(unittest.defaultTestLoader.loadTestsFromTestCase(LiveUi))
    sys.stdout.flush()
    sys.stderr.flush()
    # Ending at once: PySide's exit-time cleanup crashes in a Lila whose window is still up.
    kernel = ctypes.windll.kernel32
    kernel.TerminateProcess(ctypes.c_void_p(kernel.GetCurrentProcess()), 0 if result.wasSuccessful() else 1)
