"""Maya Compatibility's Qt side: MQtUtil, mayaMixin, the PySide2 alias and Qt.py. Run by ui_harness.py."""

import importlib
import sys

import maya
from maya import OpenMayaUI, cmds
from maya._ui import core
from PySide6 import QtCore, QtWidgets
from shiboken6 import isValid, wrapInstance

from ui_harness import pump


def raises(kind, fn, *words):
    try:
        fn()
    except kind as e:
        for w in words:
            assert w in str(e), f"{w!r} not in {e}"
        return e
    raise AssertionError(f"{kind.__name__} not raised")


def main():
    w = QtWidgets.QMainWindow()
    w.setObjectName("MainWindow")
    core.set_main_window(w)
    return w


def test_mqtutil():
    window = main()
    Util = OpenMayaUI.MQtUtil
    assert wrapInstance(int(Util.mainWindow()), QtWidgets.QWidget) is window
    cmds.window("w")
    cmds.columnLayout("col")
    b = cmds.button("b")
    cmds.menu("m", label="M", parent="w")
    cmds.menuItem("i", label="I")
    assert wrapInstance(Util.findControl("b"), QtWidgets.QPushButton).objectName() == "b"
    assert wrapInstance(Util.findLayout("col"), QtWidgets.QWidget) is core.find_widget("col")
    assert Util.findWindow("w") and not Util.findWindow("b") and Util.findControl("none") is None
    from PySide6 import QtGui

    assert wrapInstance(Util.findMenuItem("w|m|i"), QtGui.QAction).text() == "I"
    assert Util.fullName(Util.findControl("b")) == b == "w|col|b"
    cmds.setParent("col")
    assert Util.getCurrentParent() == Util.findLayout("col")
    extra = QtWidgets.QLabel("extra")
    extra.setObjectName("extra")
    from shiboken6 import getCppPointer

    Util.addWidgetToMayaLayout(int(getCppPointer(extra)[0]), Util.findLayout("col"))
    assert extra.parent() is core.find_widget("col")
    assert Util.fullName(int(getCppPointer(extra)[0])) == "w|col|extra"
    assert OpenMayaUI.MQtUtil_mainWindow() == Util.mainWindow()
    raises(AttributeError, lambda: OpenMayaUI.MExternalDropCallback, "MExternalDropCallback")
    raises(maya.LilaUnsupportedError, lambda: OpenMayaUI.MFnPlugin)


def test_tool_adds_its_own_widget_to_a_maya_layout():
    cmds.window("w", widthHeight=(200, 100))
    cmds.formLayout("f")
    layout = wrapInstance(OpenMayaUI.MQtUtil.findLayout("f"), QtWidgets.QWidget)
    b = QtWidgets.QPushButton("mine")
    layout.layout().addWidget(b)
    cmds.showWindow("w")
    pump()
    assert b.isVisible() and b.width() > 0


def test_base_mixin():
    from maya.app.general.mayaMixin import MayaQWidgetBaseMixin

    window = main()

    class Tool(MayaQWidgetBaseMixin, QtWidgets.QMainWindow):
        def __init__(self, parent=None):
            super().__init__(parent=parent)
            self.setWindowTitle("T")

    t = Tool()
    t.show()
    assert t.parent() is window and t.isWindow() and t.objectName().startswith("Tool_")
    assert OpenMayaUI.MQtUtil.findControl(t.objectName())
    t.close()


def test_dockable_mixin():
    from maya.app.general.mayaMixin import MayaQWidgetDockableMixin

    window = main()
    calls = []

    class Tool(MayaQWidgetDockableMixin, QtWidgets.QDialog):
        def __init__(self, parent=None):
            super().__init__(parent)
            self.setObjectName("myTool")
            self.setWindowTitle("My Tool")

        def dockCloseEventTriggered(self):
            calls.append("closed")

        def floatingChanged(self, floating):
            calls.append(("floating", floating))

    t = Tool()
    t.show(dockable=True, width=300, height=200, retain=False)
    pump()
    assert t.isDockable() and t.isFloating() and t.isVisible()
    assert cmds.workspaceControl("myToolWorkspaceControl", q=True, exists=True)
    assert t.parent() is core.find_widget("myToolWorkspaceControl")
    assert cmds.workspaceControl("myToolWorkspaceControl", q=True, label=True) == "My Tool"
    t.setWindowTitle("Renamed")
    assert core.lookup("myToolWorkspaceControl").dock.windowTitle() == "Renamed"
    cmds.workspaceControl("myToolWorkspaceControl", e=True, floating=False)
    assert ("floating", False) in calls and t.dockArea() == "right"
    other = Tool()
    raises(RuntimeError, lambda: other.show(dockable=True), "not unique")
    cmds.workspaceControl("myToolWorkspaceControl", e=True, close=True)
    pump()
    assert calls[-1] == "closed" or not window.isVisible()
    assert not cmds.workspaceControl("myToolWorkspaceControl", exists=True)
    assert not isValid(t) or not t.isVisible()
    plain = Tool()
    plain.show()
    assert plain.isVisible() and not plain.isDockable() and plain.isWindow()
    plain.close()


def test_dockable_mixin_without_main_window():
    from maya.app.general.mayaMixin import MayaQWidgetDockableMixin

    class Solo(MayaQWidgetDockableMixin, QtWidgets.QWidget):
        pass

    s = Solo()
    s.show(dockable=True)
    pump()
    assert s.isVisible() and cmds.workspaceControl(s.workspaceControlName(), exists=True)


def test_dock_widget():
    from maya.app.general.mayaMixin import MayaQDockWidget

    window = main()
    d = MayaQDockWidget()
    assert d.parent() is window
    d.setArea(QtCore.Qt.LeftDockWidgetArea)
    assert window.dockWidgetArea(d) == QtCore.Qt.LeftDockWidgetArea


def test_unknown_app_modules():
    def load():
        importlib.import_module("maya.app.renderSetup.model.renderSetup")

    # Modules Lila lacks import, and say so by name when something in them is used.
    load()
    module = sys.modules["maya.app.renderSetup.model.renderSetup"]
    raises(maya.LilaUnsupportedError, lambda: module.instance, "maya.app.renderSetup", "Request Feature")
    importlib.import_module("maya.app.general")
    raises(AttributeError, lambda: maya.app.general.fileTexturePathResolver)


def test_pyside2_alias():
    import PySide2
    import shiboken2
    from PySide2 import QtCore as C
    from PySide2 import QtGui as G
    from PySide2 import QtUiTools, QtWidgets as W, shiboken2 as inner  # noqa: F401
    from PySide2.QtWidgets import QAction, QShortcut, QUndoStack  # noqa: F401

    assert W.QWidget is QtWidgets.QWidget and C.Qt.MidButton == QtCore.Qt.MiddleButton
    assert PySide2.__version__.startswith("5.15") and C.qVersion().startswith("5.15")
    assert PySide2.QtGui is G and inner.wrapInstance is not None
    b = W.QPushButton("x")
    assert shiboken2.wrapInstance(shiboken2.getCppPointer(b)[0], W.QPushButton) is b
    ns = {}
    exec("from PySide2.QtWidgets import *\nfrom PySide2.QtCore import *", ns)
    assert ns["QLabel"] is QtWidgets.QLabel and "QAction" in ns and "Signal" in ns
    assert isinstance(W.QAction("a"), __import__("PySide6.QtGui", fromlist=["QAction"]).QAction)
    r = C.QRegExp("a(b+)", C.Qt.CaseInsensitive)
    assert r.indexIn("xABBy") == 1 and r.cap(1) == "BB" and not r.exactMatch("xab")
    w = C.QRegExp("*.ma", C.Qt.CaseInsensitive, C.QRegExp.Wildcard)
    assert w.exactMatch("scene.MA") and not w.exactMatch("scene.mb")
    v = G.QRegExpValidator(C.QRegExp("[0-9]+"))
    assert v.validate("12", 0)[0] == G.QValidator.Acceptable
    assert W.QApplication.desktop().screenGeometry().width() > 0 and W.QDesktopWidget().screenCount() >= 1
    assert G.QFontMetrics(b.font()).width("abc") > 0
    W.QVBoxLayout().setMargin(3)
    proxy = C.QSortFilterProxyModel()
    proxy.setFilterRegExp(C.QRegExp("x.*"))
    assert hasattr(W.QDialog, "exec_")
    assert hasattr(W.QMenu, "exec_") and hasattr(W.QApplication, "exec_")
    assert W.qApp is not None
    import os
    import tempfile

    image = os.path.join(tempfile.mkdtemp(), "dot.png")
    G.QPixmap(4, 4).save(image)
    label = W.QLabel()
    label.setPixmap(image)
    assert label.pixmap().width() == 4
    assert os.environ["MAYA_APP_DIR"] + "/" == cmds.internalVar(userAppDir=True)
    assert os.environ["MAYA_LOCATION"] + "/" == cmds.internalVar(mayaInstallDir=True)

    def web():
        from PySide2 import QtWebEngineWidgets  # noqa: F401

    raises(ImportError, web)
    raises(AttributeError, lambda: W.QNoSuchThing, "QNoSuchThing")


def test_qt_py():
    import Qt
    from Qt import QtCompat, QtWidgets as W

    assert Qt.__binding__ in ("PySide6", "PySide2")
    main()

    class Tool(W.QDialog):
        def __init__(self, parent):
            super().__init__(parent)
            self.setObjectName("qtPyTool")
            W.QVBoxLayout(self).addWidget(W.QPushButton("Go", objectName="qtPyButton"))

    parent = QtCompat.wrapInstance(int(OpenMayaUI.MQtUtil.mainWindow()), W.QWidget)
    t = Tool(parent)
    t.show()
    assert QtCompat.wrapInstance(OpenMayaUI.MQtUtil.findControl("qtPyTool"), W.QWidget) is t
    assert OpenMayaUI.MQtUtil.findControl("qtPyButton")
    assert OpenMayaUI.MQtUtil.fullName(OpenMayaUI.MQtUtil.findControl("qtPyButton")) == "MayaWindow|qtPyTool|qtPyButton"
    cmds.deleteUI("qtPyTool")


def test_standalone():
    from maya import standalone

    standalone.initialize(name="python")
    standalone.uninitialize()
