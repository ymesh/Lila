"""Maya Compatibility's cmds UI: names, parents, geometry, flags and callbacks. Run by ui_harness.py."""

import os
import tempfile

import __main__
import maya
from maya import cmds, mel, utils  # noqa: F401
from maya._ui import core, dialogs
from PySide6 import QtCore, QtGui, QtWidgets

from ui_harness import pump


def raises(kind, fn, *words):
    try:
        fn()
    except kind as e:
        for w in words:
            assert w in str(e), f"{w!r} not in {e}"
        return e
    raise AssertionError(f"{kind.__name__} not raised")


def widget(name):
    return core.find_widget(name)


def rect(name):
    g = widget(name).geometry()
    return g.x(), g.y(), g.width(), g.height()


def same(got, want, slack=1):
    assert all(abs(a - b) <= slack for a, b in zip(got, want)), f"{got} is not {want}"


def click(name):
    widget(name).click()


# ------------------------------------------------------------------ names and parents


def test_path_names():
    w = cmds.window("toolWin", title="Tool")
    assert w == "toolWin"
    col = cmds.columnLayout()
    assert col == "toolWin|columnLayout1", col
    b = cmds.button("go", label="Go")
    assert b == "toolWin|columnLayout1|go"
    assert widget("go").objectName() == "go"
    assert cmds.button("go", q=True, label=True) == "Go"
    assert cmds.button(b, q=True, label=True) == "Go"
    assert cmds.button("toolWin|go", q=True, label=True) == "Go"
    assert cmds.columnLayout(col, q=True, childArray=True) == ["go"]
    assert cmds.control("go", exists=True) and cmds.control("go", q=True, ex=True)
    assert not cmds.control("nothing", exists=True)
    assert not cmds.textField("go", exists=True)
    assert cmds.layout(col, exists=True) and not cmds.layout("go", exists=True)
    assert cmds.objectTypeUI("go") == "button"
    assert cmds.objectTypeUI("go", isType="button")


def test_numbering_and_uniqueness():
    cmds.window()
    cmds.columnLayout()
    a, b = cmds.button(), cmds.button()
    assert a != b and core.short(a) == "button1" and core.short(b) == "button2"
    cmds.button("same")
    raises(RuntimeError, lambda: cmds.button("same"), "not unique")
    cmds.rowLayout(numberOfColumns=2)
    cmds.button("same")
    assert core.short(cmds.text("label#")) == "label1"
    raises(RuntimeError, lambda: cmds.window("window1"), "not unique")
    assert cmds.window("my tool") == "my_tool"


def test_ambiguous_short_name():
    cmds.window("one")
    cmds.columnLayout()
    cmds.button("b", label="first")
    cmds.window("two")
    cmds.columnLayout()
    cmds.button("b", label="second")
    assert cmds.button("b", q=True, label=True) == "second"
    assert cmds.button("one|b", q=True, label=True) == "first"
    cmds.window("three")
    raises(RuntimeError, lambda: cmds.button("b", q=True, label=True), "not unique")


def test_parent_stack():
    cmds.window("w")
    col = cmds.columnLayout("col")
    row = cmds.rowLayout("row", numberOfColumns=3)
    assert cmds.setParent(q=True) == row
    assert cmds.setParent("..") == col
    cmds.button("inCol")
    assert core.lookup("inCol").parent.name == "col"
    cmds.button("inRow", parent="row")
    assert cmds.setParent(q=True) == col, "a control's parent flag leaves the current parent"
    cmds.frameLayout("f", parent=row)
    assert cmds.setParent(q=True) == "w|col|row|f"
    cmds.setParent(topLevel=True)
    assert cmds.setParent(q=True) == "w"
    cmds.setParent(row)
    cmds.setParent("..")
    cmds.setParent(upLevel=True)
    assert cmds.setParent(q=True) == "w"
    raises(RuntimeError, lambda: cmds.setParent("missing"), "not found")


def test_no_parent():
    raises(RuntimeError, lambda: cmds.button(), "parent")


def test_row_layout_limit():
    cmds.window()
    cmds.rowLayout(numberOfColumns=1)
    cmds.button()
    raises(RuntimeError, lambda: cmds.button("second"), "Too many children")
    assert not cmds.control("second", exists=True), "a refused control leaves nothing behind"


def test_delete_ui():
    cmds.window("w")
    cmds.columnLayout("col")
    cmds.button("a")
    cmds.button("b")
    gone = []
    maya._ui.on_deleted("a", lambda: gone.append("a"))
    w = widget("a")
    cmds.deleteUI("a")
    assert gone == ["a"] and not cmds.control("a", exists=True)
    pump()
    from shiboken6 import isValid

    assert not isValid(w)
    assert cmds.columnLayout("col", q=True, childArray=True) == ["b"]
    cmds.deleteUI("w", window=True)
    assert not cmds.window("w", exists=True) and not cmds.control("b", exists=True)
    assert cmds.setParent(q=True) == ""
    raises(RuntimeError, lambda: cmds.deleteUI("w"), "not found")
    cmds.window("w")
    cmds.columnLayout("col")
    raises(RuntimeError, lambda: cmds.deleteUI("col", window=True), "not found")


def test_rename_and_ls():
    cmds.window("w")
    cmds.columnLayout("col")
    cmds.button("a")
    assert cmds.renameUI("a", "z") == "w|col|z"
    assert cmds.control("z", exists=True) and widget("z").objectName() == "z"
    assert "w" in cmds.lsUI(windows=True) and "z" in cmds.lsUI(controls=True)
    assert "w|col|z" in cmds.lsUI(controls=True, long=True)
    assert cmds.lsUI(type="button") == ["z"]


def test_foreign_widgets():
    w = QtWidgets.QDialog()
    w.setObjectName("qtTool")
    inner = QtWidgets.QPushButton(w)
    inner.setObjectName("qtButton")
    assert cmds.window("qtTool", exists=True) and cmds.control("qtButton", exists=True)
    cmds.deleteUI("qtTool")
    pump()
    assert not cmds.window("qtTool", exists=True)


# ------------------------------------------------------------------ windows


def test_window_flags():
    closed = []
    w = cmds.window("w", title="A", widthHeight=(320, 240), sizeable=False, minimizeButton=False, closeCommand=lambda: closed.append(1))
    cmds.columnLayout()
    cmds.showWindow(w)
    assert widget(w).isVisible()
    assert cmds.window(w, q=True, title=True) == "A"
    cmds.window(w, e=True, title="B")
    assert widget(w).windowTitle() == "B"
    assert cmds.window(w, q=True, widthHeight=True) == [320, 240]
    cmds.window(w, e=True, w=400)
    assert cmds.window(w, q=True, width=True) == 400
    assert cmds.window(w, q=True, minimizeButton=True) is False
    widget(w).close()
    pump()
    assert closed == [1] and not cmds.window(w, exists=True)


def test_window_retain_and_prefs():
    cmds.window("w", retain=True, widthHeight=(300, 200))
    cmds.showWindow()
    widget("w").close()
    pump()
    assert cmds.window("w", exists=True)
    cmds.deleteUI("w")
    assert cmds.windowPref("w", exists=True)
    assert cmds.windowPref("w", q=True, widthHeight=True) == [300, 200]
    cmds.window("w")
    assert cmds.window("w", q=True, widthHeight=True) == [300, 200]
    cmds.deleteUI("w")
    cmds.windowPref("w", remove=True)
    assert not cmds.windowPref("w", exists=True)


def test_window_fits_children():
    cmds.window("w", resizeToFitChildren=True)
    cmds.columnLayout()
    cmds.button(width=250, height=40)
    cmds.button(width=100, height=30)
    cmds.showWindow("w")
    assert cmds.window("w", q=True, widthHeight=True) == [250, 70]


def test_window_fits_children_as_they_change():
    cmds.window("w", resizeToFitChildren=True, sizeable=False, width=1, height=1)
    cmds.columnLayout("col")
    cmds.button("a", width=200, height=40)
    cmds.showWindow("w")
    assert cmds.window("w", q=True, widthHeight=True) == [200, 40]
    cmds.button("b", parent="col", width=100, height=30)
    pump()
    pump()
    assert cmds.window("w", q=True, widthHeight=True) == [200, 70]
    cmds.deleteUI("b")
    pump()
    pump()
    assert cmds.window("w", q=True, widthHeight=True) == [200, 40]


def test_window_parent_is_main():
    main = QtWidgets.QMainWindow()
    core.set_main_window(main)
    cmds.window("w", title="x")
    assert widget("w").parent() is main and widget("w").isWindow()
    assert cmds.window("MayaWindow", exists=True)
    m = cmds.menu("toolsMenu", label="Tools", parent="MayaWindow", tearOff=True)
    assert m == "MayaWindow|toolsMenu"
    cmds.menuItem(label="Do")
    assert [a.text() for a in main.menuBar().actions()] == ["Tools"]
    main.menuBar().clear()
    pump()
    assert [a.text() for a in main.menuBar().actions()] == ["Tools"], "a menu survives Lila rebuilding its bar"
    cmds.deleteUI("toolsMenu", menu=True)
    assert not main.menuBar().actions()
    raises(RuntimeError, lambda: cmds.deleteUI("MayaWindow"))
    raises(RuntimeError, lambda: cmds.columnLayout(parent="MayaWindow"))


# ------------------------------------------------------------------ layouts


def show(name="w"):
    cmds.showWindow(name)
    pump()


def test_form_layout_edges():
    cmds.window("w", widthHeight=(400, 300))
    f = cmds.formLayout("form", numberOfDivisions=100)
    for n in "abcd":
        cmds.button(n, w=80, h=20)
    cmds.formLayout(
        f,
        edit=True,
        attachForm=[("a", "top", 5), ("a", "left", 10), ("b", "bottom", 5), ("b", "right", 10), ("c", "left", 0)],
        attachControl=[("c", "top", 7, "a"), ("d", "left", 3, "a")],
        attachPosition=[("b", "left", 2, 50), ("a", "right", 2, 50)],
        attachOppositeControl=[("d", "top", 4, "a")],
    )
    show()
    same(rect("a"), (10, 5, 188, 20))
    same(rect("b"), (202, 275, 188, 20))
    same(rect("c"), (0, 32, 80, 20))
    same(rect("d"), (201, 9, 80, 20))
    widget("w").resize(600, 200)
    pump()
    same(rect("a"), (10, 5, 288, 20))
    same(rect("b"), (302, 175, 288, 20))
    cmds.formLayout(f, e=True, attachNone=("a", "right"))
    pump()
    same(rect("a"), (10, 5, 80, 20))


def test_form_layout_stretch_between():
    cmds.window("w", widthHeight=(300, 200))
    f = cmds.formLayout()
    top, mid, low = cmds.button("top", h=20), cmds.scrollLayout("mid"), None
    cmds.setParent(f)
    low = cmds.button("low", h=30)
    cmds.formLayout(
        f,
        e=True,
        af=((top, "top", 0), (top, "left", 0), (top, "right", 0), (mid, "left", 0), (mid, "right", 0), (low, "left", 0), (low, "right", 0), (low, "bottom", 0)),
        ac=((mid, "top", 2, top), (mid, "bottom", 4, low)),
    )
    show()
    same(rect("top"), (0, 0, 300, 20))
    same(rect("low"), (0, 170, 300, 30))
    same(rect("mid"), (0, 22, 300, 144))


def test_form_layout_opposite_form_and_margins():
    cmds.window("w", widthHeight=(200, 100))
    f = cmds.formLayout(marginWidth=10, marginHeight=5)
    cmds.button("a", w=50, h=20)
    cmds.formLayout(f, e=True, attachOppositeForm=("a", "left", -60), attachForm=("a", "top", 0))
    show()
    same(rect("a"), (130, 5, 50, 20))


def test_form_layout_size_and_cycle():
    cmds.window("w", rtf=True)
    f = cmds.formLayout()
    cmds.button("a", w=100, h=20)
    cmds.button("b", w=100, h=20)
    cmds.formLayout(f, e=True, af=[("a", "left", 5), ("b", "right", 5), ("a", "top", 0), ("b", "top", 0)], ac=("b", "left", 10, "a"))
    show()
    assert cmds.window("w", q=True, w=True) == 220
    cmds.formLayout(f, e=True, ac=[("a", "right", 0, "b"), ("b", "left", 0, "a")])
    pump()
    raises(RuntimeError, lambda: cmds.formLayout(f, e=True, af=("a", "middle", 0)), "edge")
    raises(RuntimeError, lambda: cmds.formLayout(f, e=True, af=("nope", "top", 0)), "not found")


def test_form_nested_child_name():
    cmds.window("w", widthHeight=(100, 100))
    f = cmds.formLayout()
    cmds.columnLayout("col")
    cmds.button("deep", w=40, h=10)
    cmds.formLayout(f, e=True, af=("col", "left", 12))
    show()
    assert rect("col")[0] == 12


def test_column_layout():
    cmds.window("w", widthHeight=(300, 200))
    cmds.columnLayout("col", adjustableColumn=True, rowSpacing=4)
    cmds.button("a", h=20)
    cmds.button("b", h=30, w=50)
    show()
    same(rect("a"), (0, 0, 300, 20))
    same(rect("b"), (0, 24, 300, 30))
    cmds.columnLayout("col", e=True, adjustableColumn=False, columnAttach=("both", 5), columnWidth=120)
    pump()
    same(rect("a"), (5, 0, 110, 20))
    cmds.columnLayout("col", e=True, columnAttach=("right", 5))
    pump()
    same(rect("b"), (65, 24, 50, 30))
    assert cmds.columnLayout("col", q=True, numberOfChildren=True) == 2


def test_row_layout():
    cmds.window("w", widthHeight=(300, 40))
    cmds.rowLayout("row", numberOfColumns=3, columnWidth3=(50, 60, 70), adjustableColumn=2, columnAttach=[(1, "both", 2), (3, "right", 4)])
    for n in "abc":
        cmds.button(n, w=30, h=20)
    show()
    same(rect("a"), (2, 10, 46, 20))
    same(rect("b"), (50, 10, 180, 20))
    same(rect("c"), (266, 10, 30, 20))


def test_row_column_layout():
    cmds.window("w", widthHeight=(300, 200))
    cmds.rowColumnLayout("rc", numberOfColumns=2, columnWidth=[(1, 60), (2, 80)], columnSpacing=(2, 10), rowSpacing=(2, 3))
    for n in "abc":
        cmds.button(n, h=20)
    show()
    same(rect("a"), (0, 0, 60, 20))
    same(rect("b"), (70, 0, 80, 20))
    same(rect("c"), (0, 23, 60, 20))


def test_grid_and_flow():
    cmds.window("w", widthHeight=(300, 200))
    cmds.gridLayout("g", numberOfColumns=2, cellWidthHeight=(50, 25))
    for n in "abc":
        cmds.button(n)
    show()
    same(rect("c"), (0, 25, 50, 25))
    assert cmds.gridLayout("g", q=True, cellWidth=True) == 50
    cmds.window("w2", widthHeight=(100, 100))
    cmds.flowLayout(wrap=True, columnSpacing=2)
    for n in "xyz":
        cmds.button(n, w=40, h=20)
    show("w2")
    same(rect("z"), (0, 20, 40, 20))


def test_manage_and_visible():
    cmds.window("w", widthHeight=(200, 200))
    cmds.columnLayout()
    cmds.button("a", h=20)
    cmds.button("b", h=20)
    show()
    cmds.button("a", e=True, visible=False)
    pump()
    assert rect("b")[1] == 20, "an invisible control keeps its space"
    assert cmds.button("a", q=True, visible=True) is False
    cmds.button("a", e=True, visible=True, manage=False)
    pump()
    assert rect("b")[1] == 0
    cmds.control("a", e=True, manage=True, enable=False)
    pump()
    assert rect("b")[1] == 20 and not cmds.control("a", q=True, enable=True)


def test_frame_layout():
    cmds.window("w", widthHeight=(200, 200))
    cmds.columnLayout(adjustableColumn=True)
    calls = []
    f = cmds.frameLayout("f", label="Options", collapsable=True, marginWidth=5, marginHeight=3, collapseCommand=lambda: calls.append("c"), expandCommand=lambda: calls.append("e"))
    cmds.columnLayout()
    cmds.button("in", h=50)
    cmds.setParent("..")
    cmds.setParent("..")
    cmds.button("below", h=20)
    show()
    open_y = rect("below")[1]
    assert cmds.frameLayout(f, q=True, collapse=True) is False
    core.lookup("f").header.click()
    pump()
    assert calls == ["c"] and cmds.frameLayout(f, q=True, collapse=True) is True
    assert rect("below")[1] == open_y - 56, rect("below")
    cmds.frameLayout(f, e=True, collapse=False)
    pump()
    assert calls == ["c"], "a scripted collapse runs no callback"
    assert rect("below")[1] == open_y
    assert cmds.frameLayout(f, q=True, label=True) == "Options"


def test_tab_layout():
    cmds.window("w")
    changes = []
    t = cmds.tabLayout("t", innerMarginWidth=4, changeCommand=lambda: changes.append(1))
    a = cmds.columnLayout("a")
    cmds.setParent("..")
    b = cmds.columnLayout("b")
    cmds.tabLayout(t, e=True, tabLabel=((a, "First"), (b, "Second")))
    show()
    assert cmds.tabLayout(t, q=True, tabLabel=True) == ["First", "Second"]
    assert cmds.tabLayout(t, q=True, selectTab=True) == "a"
    cmds.tabLayout(t, e=True, selectTab=b)
    assert cmds.tabLayout(t, q=True, selectTabIndex=True) == 2 and not changes
    widget(t).setCurrentIndex(0)
    assert changes == [1]
    assert cmds.tabLayout(t, q=True, childArray=True) == ["a", "b"]
    cmds.deleteUI("a")
    assert cmds.tabLayout(t, q=True, childArray=True) == ["b"]


def test_scroll_layout():
    cmds.window("w", widthHeight=(120, 100))
    cmds.scrollLayout("s", childResizable=True)
    cmds.columnLayout("col", adjustableColumn=True)
    for n in range(10):
        cmds.button(h=30)
    show()
    area = widget("s")
    assert area.verticalScrollBar().maximum() > 100
    assert widget("col").width() <= 120
    cmds.scrollLayout("s", e=True, scrollByPixel=("down", 50))
    assert cmds.scrollLayout("s", q=True, scrollAreaValue=True)[0] == 50


def test_pane_layout():
    cmds.window("w", widthHeight=(400, 200))
    cmds.paneLayout("p", configuration="vertical2", separatorThickness=4, paneSize=(1, 25, 100))
    cmds.button("a")
    cmds.button("b")
    show()
    same((widget("a").width(), widget("b").width()), (100, 300), 8)
    assert cmds.paneLayout("p", q=True, pane1=True) == "a"
    cmds.paneLayout("p", e=True, setPane=("b", 1))
    assert cmds.paneLayout("p", q=True, pane1=True) == "b" and cmds.paneLayout("p", q=True, pane2=True) == "a"
    cmds.paneLayout("p", e=True, configuration="horizontal2")
    raises(RuntimeError, lambda: cmds.paneLayout("p", e=True, configuration="odd"), "odd")


def test_menu_bar_layout():
    cmds.window("w")
    cmds.menuBarLayout("bar")
    m = cmds.menu(label="File")
    cmds.menuItem(label="Open")
    cmds.columnLayout()
    cmds.button("a")
    assert m == "w|bar|menu1"
    assert cmds.menuBarLayout("bar", q=True, menuArray=True) == ["menu1"]


# ------------------------------------------------------------------ flags


def test_unsupported_is_named():
    cmds.window()
    cmds.columnLayout()
    e = raises(maya.LilaUnsupportedError, lambda: cmds.button(dragCallback=print), "cmds.button", "dragCallback", "Request Feature")
    assert isinstance(e, RuntimeError)
    raises(maya.LilaUnsupportedError, lambda: cmds.button(notAFlag=1), "notAFlag")
    raises(AttributeError, lambda: cmds.hyperGraphPanelThing)
    raises(TypeError, lambda: cmds.button(width="wide"), "width")
    raises(TypeError, lambda: cmds.button(backgroundColor=(1, 2)), "backgroundColor")


def test_common_flags():
    cmds.window()
    cmds.columnLayout()
    b = cmds.button("b", w=77, h=33, annotation="Tip", enable=False, backgroundColor=(0.5, 0.25, 0), docTag="x", useTemplate="t", statusBarMessage="hi")
    assert cmds.button(b, q=True, w=True) == 77 and cmds.button(b, q=True, height=True) == 33
    assert cmds.button(b, q=True, ann=True) == "Tip" and cmds.button(b, q=True, en=True) is False
    assert cmds.button(b, q=True, bgc=True) == [0.5, 0.25, 0.0]
    assert "#804000" in widget(b).styleSheet() or "#7f4000" in widget(b).styleSheet()
    assert cmds.button(b, q=True, docTag=True) == "x"
    assert cmds.button(b, q=True, numberOfPopupMenus=True) == 0
    cmds.popupMenu(parent=b)
    assert cmds.button(b, q=True, popupMenuArray=True) == ["popupMenu1"]
    assert cmds.button(b, q=True, fullPathName=True) == b
    assert cmds.control(b, q=True, width=True) == 77
    cmds.columnLayout("second", parent="window1")
    cmds.control("b", e=True, parent="second")
    assert core.lookup("b").path == "window1|second|b"


# ------------------------------------------------------------------ controls and callbacks


def test_button_callbacks():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.button("a", command=lambda *args: calls.append(args))
    cmds.button("b", command=lambda: calls.append("none"))
    __main__.ui_log = calls
    cmds.button("c", command="ui_log.append('string')")
    cmds.button("d", c="for i in range(2):\n    ui_log.append(i)")
    for n in "abcd":
        click(n)
    assert calls == [(False,), "none", "string", 0, 1], calls
    fn = lambda *a: None  # noqa: E731
    cmds.button("a", e=True, command=fn)
    assert cmds.button("a", q=True, command=True) is fn


def test_callback_errors_are_reported():
    cmds.window()
    cmds.columnLayout()
    cmds.button("bad", command=lambda *_: 1 / 0)
    click("bad")
    assert isinstance(core.errors[-1], ZeroDivisionError)


test_callback_errors_are_reported.errors_expected = True


def test_mel_callbacks():
    import _lila

    ran = []
    real = getattr(mel, "eval", None)
    mel.eval = ran.append
    try:
        execute = _lila.maya.execute
        execute("window", ("melWin",), {})
        execute("columnLayout", (), {})
        execute("button", ("b",), {"command": "doIt(1)"})
        execute("floatField", ("f",), {"changeCommand": "changed #1"})
        click("b")
        widget("f").setText("2.5")
        widget("f").returnPressed.emit()
        assert ran == ["doIt(1)", "changed 2.5"], ran
        cmds.button("p", command="pass")
        click("p")
        assert len(ran) == 2, "a command made from Python is Python"
    finally:
        mel.eval = real


def test_text_and_fields():
    calls = []
    cmds.window()
    cmds.columnLayout()
    t = cmds.text("t", label="Hi", align="right", font="boldLabelFont")
    assert cmds.text(t, q=True, label=True) == "Hi" and cmds.text(t, q=True, align=True) == "right"
    assert widget(t).font().bold()
    f = cmds.textField("f", text="abc", changeCommand=lambda v: calls.append(("c", v)), enterCommand=lambda v: calls.append(("e", v)))
    assert cmds.textField(f, q=True, text=True) == "abc"
    cmds.textField(f, e=True, text="def")
    assert not calls, "a scripted edit fires nothing"
    widget(f).setText("xyz")
    widget(f).returnPressed.emit()
    widget(f).editingFinished.emit()
    assert calls == [("c", "xyz"), ("e", "xyz")], calls
    cmds.textField(f, e=True, editable=False, insertionPosition=2, insertText="--")
    assert cmds.textField(f, q=True, text=True) == "x--yz" and not cmds.textField(f, q=True, editable=True)
    assert cmds.textField(f, q=True, tx=True) == cmds.textField(f, q=1, text=1)


def test_number_fields():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.intField("i", minValue=0, maxValue=10, value=5, changeCommand=calls.append)
    assert cmds.intField("i", q=True, value=True) == 5
    cmds.intField("i", e=True, v=50)
    assert cmds.intField("i", q=True, v=True) == 10
    for text, want in (("7", 7), ("99", 10), ("junk", 10)):
        widget("i").setText(text)
        widget("i").editingFinished.emit()
        assert cmds.intField("i", q=True, v=True) == want
    assert calls == [7, 10], calls
    cmds.floatField("f", value=1.23456, precision=2)
    assert widget("f").text() == "1.23" and abs(cmds.floatField("f", q=True, v=True) - 1.23456) < 1e-9
    assert widget("f").alignment() & QtCore.Qt.AlignRight


def test_scroll_field():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.scrollField("s", text="one\ntwo", wordWrap=True, editable=True, changeCommand=calls.append)
    assert cmds.scrollField("s", q=True, text=True) == "one\ntwo"
    cmds.scrollField("s", e=True, clear=True)
    assert cmds.scrollField("s", q=True, text=True) == ""
    widget("s").setPlainText("typed")
    core.lookup("s").out()
    assert calls == ["typed"]
    cmds.scrollField("s", e=True, insertionPosition=0, insertText="!")
    assert cmds.scrollField("s", q=True, text=True) == "typed!"


def test_sliders():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.intSlider("i", min=0, max=20, value=5, changeCommand=lambda v: calls.append(("c", v)), dragCommand=lambda v: calls.append(("d", v)))
    cmds.intSlider("i", e=True, value=7)
    assert not calls
    s = widget("i")
    s.setSliderDown(True)
    s.setValue(9)
    s.setSliderDown(False)
    assert calls == [("d", 9), ("c", 9)], calls
    cmds.floatSlider("f", minValue=-1, maxValue=1, value=0.25)
    assert abs(cmds.floatSlider("f", q=True, value=True) - 0.25) < 1e-9
    cmds.floatSlider("f", e=True, value=5)
    assert cmds.floatSlider("f", q=True, value=True) == 1.0


def test_check_boxes():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.checkBox("c", label="On", value=True, changeCommand=lambda v: calls.append(v), onCommand=lambda v: calls.append("on"), offCommand=lambda v: calls.append("off"))
    assert cmds.checkBox("c", q=True, value=True) is True
    cmds.checkBox("c", e=True, v=False)
    assert not calls
    click("c")
    click("c")
    assert calls == [True, "on", False, "off"], calls


def test_radio_collection():
    calls = []
    cmds.window()
    cmds.columnLayout()
    rc = cmds.radioCollection("rc")
    for n in "abc":
        cmds.radioButton(n, label=n, onCommand=lambda v, n=n: calls.append(n))
    cmds.radioCollection(rc, e=True, select="b")
    assert cmds.radioCollection(rc, q=True, select=True) == "b" and not calls
    click("c")
    assert cmds.radioButton("c", q=True, select=True) and not cmds.radioButton("b", q=True, select=True)
    assert calls == ["c"]
    assert cmds.radioCollection("rc", q=True, collectionItemArray=True) == ["a", "b", "c"]
    assert cmds.columnLayout("columnLayout1", q=True, childArray=True) == ["a", "b", "c"]


def test_option_menu():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.optionMenu("o", label="Mode", changeCommand=calls.append)
    items = [cmds.menuItem(label=t) for t in ("One", "Two", "Three")]
    assert items[0].endswith("|o|menuItem1")
    assert cmds.optionMenu("o", q=True, numberOfItems=True) == 3
    assert cmds.optionMenu("o", q=True, value=True) == "One"
    cmds.optionMenu("o", e=True, select=2)
    assert cmds.optionMenu("o", q=True, value=True) == "Two" and cmds.optionMenu("o", q=True, select=True) == 2
    cmds.optionMenu("o", e=True, value="Three")
    raises(RuntimeError, lambda: cmds.optionMenu("o", e=True, value="Four"), "Four")
    assert not calls
    combo = core.lookup("o").combo
    combo.setCurrentIndex(0)
    combo.activated.emit(0)
    assert calls == ["One"]
    for item in cmds.optionMenu("o", q=True, itemListLong=True):
        cmds.deleteUI(item)
    assert cmds.optionMenu("o", q=True, itemListLong=True) is None
    cmds.menuItem(label="New", parent="o")
    assert cmds.optionMenu("o", q=True, value=True) == "New"


def test_icon_text_scroll_list_appends_labels():
    cmds.window()
    cmds.columnLayout()
    cmds.iconTextScrollList("il", append=["a", "b"])
    cmds.iconTextScrollList("il", e=True, append="c")
    assert cmds.iconTextScrollList("il", q=True, allItems=True) == ["a", "b", "c"]


def test_mayas_icons_draw_as_lilas():
    from maya._ui import core

    cmds.window()
    cmds.columnLayout()
    b = cmds.iconTextButton(image=":/delete.png", style="iconOnly", label="Delete")
    assert not widget(b).icon().isNull()
    assert open(core.icon_path("kinJoint.png"), encoding="utf-8").read().count("currentColor") == 0
    assert core.icon_path("notMayas.png") is None


def test_text_scroll_list():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.textScrollList("l", append=["a", "b", "c"], allowMultiSelection=True, numberOfRows=8, selectCommand=lambda: calls.append(1))
    cmds.textScrollList("l", e=True, append="d")
    assert cmds.textScrollList("l", q=True, allItems=True) == ["a", "b", "c", "d"]
    assert cmds.textScrollList("l", q=True, selectItem=True) is None
    cmds.textScrollList("l", e=True, selectItem=["a", "c"])
    assert cmds.textScrollList("l", q=True, selectItem=True) == ["a", "c"]
    assert cmds.textScrollList("l", q=True, selectIndexedItem=True) == [1, 3]
    assert not calls
    cmds.textScrollList("l", e=True, deselectAll=True, selectIndexedItem=2)
    assert cmds.textScrollList("l", q=True, si=True) == ["b"]
    cmds.textScrollList("l", e=True, removeItem="b", appendPosition=(1, "first"))
    assert cmds.textScrollList("l", q=True, ai=True) == ["first", "a", "c", "d"]
    widget("l").setCurrentRow(1)
    assert calls == [1]
    cmds.textScrollList("l", e=True, removeAll=True)
    assert cmds.textScrollList("l", q=True, numberOfItems=True) == 0


def test_icon_controls():
    path = os.path.join(tempfile.gettempdir(), "maya_ui_test_icon.png")
    QtGui.QImage(24, 24, QtGui.QImage.Format_ARGB32).save(path)
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.iconTextButton("a", style="iconAndTextHorizontal", image1=path, label="Go", command=lambda: calls.append("a"))
    cmds.symbolButton("b", image=path, command=lambda *a: calls.append(a))
    cmds.iconTextCheckBox("c", label="Tick", style="textOnly", value=True, changeCommand=calls.append)
    cmds.symbolCheckBox("d", onImage=path, offImage=path, value=False)
    cmds.image("e", image=path)
    cmds.iconTextStaticLabel("f", style="textOnly", label="x")
    assert widget("a").text() == "Go" and not widget("a").icon().isNull()
    for n in "abc":
        click(n)
    assert calls == ["a", (False,), False], calls
    cmds.symbolButton("missing", image="noSuchIcon.png")
    assert widget("missing").text() == "noSuchIcon"
    import _lila

    assert "icon 'noSuchIcon.png'" in _lila.maya.unsupported_log()
    cmds.symbolCheckBox("d", e=True, value=True)
    assert cmds.symbolCheckBox("d", q=True, value=True)
    cmds.iconTextRadioCollection("rc")
    cmds.iconTextRadioButton("r1", style="textOnly", label="1", select=True)
    cmds.iconTextRadioButton("r2", style="textOnly", label="2")
    click("r2")
    assert cmds.iconTextRadioCollection("rc", q=True, select=True) == "r2"


def test_misc_controls():
    cmds.window()
    cmds.columnLayout()
    cmds.separator("s", style="none", height=12)
    assert cmds.separator("s", q=True, style=True) == "none"
    raises(RuntimeError, lambda: cmds.separator("s", e=True, style="wavy"))
    cmds.canvas("c", rgbValue=(1, 0, 0), width=30, height=20)
    assert cmds.canvas("c", q=True, hsvValue=True)[1:] == [1.0, 1.0]
    cmds.progressBar("p", maxValue=10, width=100)
    cmds.progressBar("p", e=True, step=3)
    cmds.progressBar("p", e=True, step=2)
    assert cmds.progressBar("p", q=True, progress=True) == 5
    assert cmds.progressBar("p", q=True, isCancelled=True) is False


def test_tree_view():
    calls = []
    cmds.window()
    cmds.columnLayout()
    cmds.treeView("t", numberOfButtons=1, selectCommand=lambda item, on: calls.append((item, on)) or True)
    cmds.treeView("t", e=True, addItem=[("a", ""), ("b", "a"), ("c", "a")])
    cmds.treeView("t", e=True, pressCommand=(1, lambda item, v: calls.append(item)))
    assert cmds.treeView("t", q=True, children="a") == ["a", "b", "c"]
    assert cmds.treeView("t", q=True, itemExists="b") and cmds.treeView("t", q=True, itemParent="b") == "a"
    cmds.treeView("t", e=True, selectItem=("b", True))
    assert cmds.treeView("t", q=True, selectItem=True) == ["b"] and not calls
    core.lookup("t").rows["c"].setSelected(True)
    assert ("c", 1) in calls
    widget("t").itemWidget(core.lookup("t").rows["a"], 1).click()
    assert calls[-1] == "a"
    cmds.treeView("t", e=True, removeItem="a")
    assert not cmds.treeView("t", q=True, itemExists="c")


# ------------------------------------------------------------------ groups


def test_field_groups():
    calls = []
    cmds.window()
    cmds.columnLayout()
    g = cmds.floatFieldGrp("g", label="Move", numberOfFields=3, value1=1, value2=2, value3=3, changeCommand=lambda *v: calls.append(v), precision=2, cw4=(60, 40, 40, 40))
    assert cmds.floatFieldGrp(g, q=True, value=True) == [1, 2, 3, 0]
    assert cmds.floatFieldGrp(g, q=True, v2=True) == 2
    cmds.floatFieldGrp(g, e=True, value=(4, 5, 6, 0))
    assert cmds.floatFieldGrp(g, q=True, value3=True) == 6 and not calls
    cell = core.lookup("g").numbers[0].line
    cell.setText("9")
    cell.editingFinished.emit()
    assert calls == [(9.0, 5.0, 6.0)]
    cmds.floatFieldGrp(g, e=True, enable2=False)
    assert cmds.floatFieldGrp(g, q=True, enable2=True) is False
    t = cmds.textFieldGrp("t", label="Name", text="x", columnWidth2=(50, 100), adjustableColumn=2)
    assert cmds.textFieldGrp(t, q=True, text=True) == "x" and cmds.textFieldGrp(t, q=True, label=True) == "Name"
    b = cmds.textFieldButtonGrp("b", label="File", buttonLabel="...", buttonCommand=lambda: calls.append("press"), cw3=[20, 40, 30])
    core.lookup("b").push.click()
    assert calls[-1] == "press" and cmds.textFieldButtonGrp(b, q=True, buttonLabel=True) == "..."
    cmds.intFieldGrp("i", numberOfFields=2, value1=3, value2=4)
    assert cmds.intFieldGrp("i", q=True, value=True) == [3, 4, 0, 0]
    raises(RuntimeError, lambda: cmds.intFieldGrp("i", e=True, value3=1))


def test_group_is_a_layout():
    cmds.window()
    cmds.columnLayout()
    g = cmds.colorSliderGrp("g", label="Colour")
    assert cmds.layout(g, exists=True) and len(cmds.layout(g, q=True, childArray=True)) == 3


def test_group_geometry():
    cmds.window("w", widthHeight=(400, 100))
    cmds.columnLayout(adjustableColumn=True)
    cmds.textFieldGrp("t", label="Name", columnWidth=(1, 80), adjustableColumn=2, h=24)
    show()
    row = core.lookup("t").row
    same((row.itemAt(0).geometry().width(), row.itemAt(1).geometry().width()), (80, 318), 2)


def test_slider_group():
    calls = []
    cmds.window()
    cmds.columnLayout()
    s = cmds.floatSliderGrp("s", label="Amount", field=True, minValue=0, maxValue=1, fieldMinValue=-10, fieldMaxValue=10, value=0.5, precision=3, changeCommand=calls.append, dragCommand=lambda v: calls.append(("d", v)))
    assert cmds.floatSliderGrp(s, q=True, value=True) == 0.5
    cmds.floatSliderGrp(s, e=True, value=5)
    assert cmds.floatSliderGrp(s, q=True, value=True) == 5 and not calls
    item = core.lookup("s")
    item.slider.slider.setSliderDown(True)
    item.slider.slider.setValue(2500)
    item.slider.slider.setSliderDown(False)
    assert calls == [("d", 0.25), 0.25], calls
    item.number.line.setText("-3")
    item.number.line.editingFinished.emit()
    assert calls[-1] == -3.0 and item.slider.slider.value() == 0
    cmds.intSliderGrp("i", field=True, min=1, max=5, value=2)
    cmds.intSliderGrp("i", e=True, v=9)
    assert cmds.intSliderGrp("i", q=True, v=True) == 5
    cmds.floatSliderButtonGrp("b", label="x", field=True, buttonLabel="Go", buttonCommand=lambda: calls.append("go"), minValue=0, maxValue=2, value=1)
    core.lookup("b").push.click()
    assert calls[-1] == "go"
    c = cmds.colorSliderGrp("c", label="Colour", rgb=(0, 1, 0))
    assert cmds.colorSliderGrp(c, q=True, rgbValue=True) == [0, 1, 0]
    assert cmds.colorSliderGrp(c, q=True, hsv=True) == [120, 1, 1]


def test_check_and_radio_groups():
    calls = []
    cmds.window()
    cmds.columnLayout()
    c = cmds.checkBoxGrp("c", label="Axes", numberOfCheckBoxes=3, labelArray3=("X", "Y", "Z"), v1=True, cc=lambda v: calls.append(v), cc2=lambda v: calls.append("second"))
    assert cmds.checkBoxGrp(c, q=True, value1=True) is True and cmds.checkBoxGrp(c, q=True, label2=True) == "Y"
    assert cmds.checkBoxGrp(c, q=True, valueArray3=True) == [True, False, False]
    core.lookup("c").cells[1].click()
    assert calls == [True, "second"]
    r = cmds.radioButtonGrp("r", label="Space", labelArray2=["World", "Local"], numberOfRadioButtons=2, select=2, onCommand=lambda v: calls.append("on"))
    assert cmds.radioButtonGrp(r, q=True, select=True) == 2
    cmds.radioButtonGrp(r, e=True, select=1)
    assert cmds.radioButtonGrp(r, q=True, sl=True) == 1 and "on" not in calls
    core.lookup("r").cells[1].click()
    assert calls[-1] == "on"
    cmds.radioButtonGrp("r2", numberOfRadioButtons=1, label1="Custom", shareCollection="r")
    cmds.radioButtonGrp("r2", e=True, select=1)
    assert cmds.radioButtonGrp("r", q=True, select=True) == 0


def test_option_menu_group():
    calls = []
    cmds.window()
    cmds.columnLayout()
    g = cmds.optionMenuGrp("g", label="Axis", changeCommand=calls.append)
    cmds.menuItem(label="X")
    cmds.menuItem(label="Y")
    cmds.menuItem(label="Z", parent=g + "|OptionMenu")
    assert cmds.optionMenuGrp(g, q=True, numberOfItems=True) == 3
    cmds.optionMenuGrp(g, e=True, select=3)
    assert cmds.optionMenuGrp(g, q=True, value=True) == "Z"
    combo = core.lookup("g").part.combo
    combo.setCurrentIndex(1)
    combo.activated.emit(1)
    assert calls == ["Y"]
    assert len(cmds.optionMenuGrp(g, q=True, ill=True)) == 3


# ------------------------------------------------------------------ menus


def test_menus():
    calls = []
    cmds.window("w", menuBar=True)
    m = cmds.menu("file", label="File", tearOff=True, postMenuCommand=lambda *a: calls.append(a))
    assert m == "w|file" and cmds.setParent(q=True, menu=True) == m
    i = cmds.menuItem("open", label="Open", command=lambda *a: calls.append(a))
    assert i == "w|file|open"
    cmds.menuItem(divider=True)
    s = cmds.menuItem("sub", label="Recent", subMenu=True)
    cmds.menuItem("deep", label="One")
    assert core.lookup("deep").path == "w|file|sub|deep"
    cmds.setParent("..", menu=True)
    assert cmds.setParent(q=True, menu=True) == m
    cmds.menuItem("chk", label="Check", checkBox=True, command=lambda on: calls.append(on))
    cmds.radioMenuItemCollection()
    cmds.menuItem("r1", label="A", radioButton=True)
    cmds.menuItem("r2", label="B", radioButton=False)
    cmds.menuItem("box", optionBox=True, command=lambda *a: calls.append("box"))
    assert cmds.menu(m, q=True, numberOfItems=True) == 7, cmds.menu(m, q=True, itemArray=True)
    widget("open").trigger()
    widget("chk").trigger()
    assert calls == [(False,), False]
    assert cmds.menuItem("chk", q=True, checkBox=True) is False
    widget("r2").trigger()
    assert cmds.menuItem("r2", q=True, radioButton=True) and not cmds.menuItem("r1", q=True, rb=True)
    assert widget("box").text() == "B Options..." and cmds.menuItem("box", q=True, isOptionBox=True)
    core.lookup("file").menu.aboutToShow.emit()
    assert calls[-1] == ("w|file", "w")
    cmds.menuItem("first", label="First", insertAfter="", parent=m)
    cmds.menuItem("after", label="After", insertAfter="open", parent=m)
    assert [a.text() for a in core.lookup("file").menu.actions()][:3] == ["First", "Open", "After"]
    assert cmds.window("w", q=True, menuArray=True) == ["file"]
    assert cmds.menuItem("open", exists=True) and cmds.menu("file", exists=True)
    cmds.menu(m, e=True, deleteAllItems=True)
    assert cmds.menu(m, q=True, itemArray=True) is None
    cmds.deleteUI(m, menu=True)
    assert not cmds.menu("file", exists=True)


def test_popup_menu():
    calls = []
    cmds.window("w", widthHeight=(100, 100))
    cmds.columnLayout()
    b = cmds.button("b")
    p = cmds.popupMenu()
    assert p == b + "|popupMenu1"
    cmds.menuItem(label="Do", command=lambda *_: calls.append(1))
    show()
    item = core.lookup(p)
    item.open_at = lambda at: calls.append("open")
    at = QtCore.QPointF(5, 5)
    press = QtGui.QMouseEvent(QtCore.QEvent.MouseButtonPress, at, at, QtCore.Qt.RightButton, QtCore.Qt.RightButton, QtCore.Qt.NoModifier)
    QtWidgets.QApplication.sendEvent(widget("b"), press)
    assert calls == ["open"]
    left = QtGui.QMouseEvent(QtCore.QEvent.MouseButtonPress, at, at, QtCore.Qt.LeftButton, QtCore.Qt.LeftButton, QtCore.Qt.NoModifier)
    QtWidgets.QApplication.sendEvent(widget("b"), left)
    assert calls == ["open"]
    item.menu.actions()[0].trigger()
    assert calls[-1] == 1
    raises(RuntimeError, lambda: (cmds.setParent("|", menu=True), cmds.menuItem()), "menu")


# ------------------------------------------------------------------ dialogs


def test_dialogs_do_not_block():
    assert cmds.confirmDialog(title="T", message="M", button=["Yes", "No"], cancelButton="No", dismissString="No") == "No"
    assert cmds.confirmDialog(message="M") == "dismiss"
    assert cmds.promptDialog(button=["OK", "Cancel"], dismissString="Cancel") == "Cancel"
    assert cmds.fileDialog2(fileMode=1) is None
    assert cmds.fileDialog() == ""
    assert cmds.layoutDialog(ui=lambda: None) == "dismiss"


def test_dialog_answers():
    dialogs.answer = lambda kind, box: {"confirmDialog": "Yes", "promptDialog": ("OK", "typed"), "fileDialog2": "C:\\x\\scene"}[kind]
    assert cmds.confirmDialog(button=["Yes", "No"]) == "Yes"
    assert cmds.promptDialog(text="start") == "OK" and cmds.promptDialog(q=True, text=True) == "typed"
    assert cmds.fileDialog2(fileMode=0, fileFilter="Scene (*.ma)") == ["C:/x/scene.ma"]
    assert cmds.fileDialog2(fileMode=1, fileFilter="Scene (*.ma)", returnFilter=True) == ["C:/x/scene", "Scene (*.ma)"]


def test_layout_dialog():
    seen = []

    def build():
        form = cmds.setParent(q=True)
        seen.append(cmds.objectTypeUI(form))
        cmds.button("ok", label="OK", parent=form, command=lambda *_: cmds.layoutDialog(dismiss="OK"))

    def answer(kind, dialog):
        click("ok")

    dialogs.answer = answer
    assert cmds.layoutDialog(ui=build, title="Ask") == "OK"
    assert seen == ["formLayout"] and not cmds.control("ok", exists=True)


def test_messages_and_cursor():
    cmds.inViewMessage(amg="In <hl>view</hl>", pos="midCenter", fade=True, fadeStayTime=200)
    cmds.headsUpMessage("hello", time=1.0)
    cmds.waitCursor(state=True)
    assert cmds.waitCursor(q=True, state=True) is True
    cmds.waitCursor(st=False)
    assert QtWidgets.QApplication.overrideCursor() is None
    raises(RuntimeError, lambda: cmds.waitCursor(state=False))
    assert dialogs.plain("a <hl>b</hl><br>c &amp; d") == "a b\nc & d"


def test_progress_window():
    cmds.progressWindow(title="T", progress=0, maxValue=10, status="s", isInterruptable=True)
    cmds.progressWindow(e=True, step=3, status="more")
    assert cmds.progressWindow(q=True, progress=True) == 3
    assert cmds.progressWindow(q=True, isCancelled=True) is False
    raises(RuntimeError, lambda: cmds.progressWindow())
    cmds.progressWindow(endProgress=True)


def test_main_progress_bar():
    bar = "mainProgressBar"
    assert cmds.progressBar(bar, exists=True)
    cmds.progressBar(bar, edit=True, beginProgress=True, isInterruptable=True, status="Working", maxValue=5)
    cmds.progressBar(bar, edit=True, step=2)
    assert cmds.progressBar(bar, q=True, progress=True) == 2 and not cmds.progressBar(bar, q=True, isCancelled=True)
    cmds.progressBar(bar, edit=True, endProgress=True)


def test_deferred():
    order = []
    cmds.evalDeferred(lambda: order.append("low"), lowestPriority=True)
    cmds.evalDeferred(lambda: order.append("a"))
    __main__.ui_log = order
    cmds.evalDeferred("ui_log.append('b')")
    utils.executeDeferred(lambda *a, **k: order.append((a, k)), 1, x=2)
    utils.executeDeferred("ui_log.append('d')")
    assert not order
    pump()
    assert order == ["a", "b", ((1,), {"x": 2}), "d", "low"], order
    assert utils.executeInMainThreadWithResult(lambda a: a + 1, 2) == 3
    utils.processIdleEvents()
    try:
        raise ValueError("boom")
    except ValueError as e:
        assert utils.formatGuiException(type(e), e, e.__traceback__, 0) == "ValueError: boom"
        assert "test_deferred" in utils.formatGuiException(type(e), e, e.__traceback__)


# ------------------------------------------------------------------ docks, shelves and panels


def main():
    w = QtWidgets.QMainWindow()
    w.resize(800, 600)
    core.set_main_window(w)
    return w


def test_workspace_control():
    window = main()
    calls = []
    __main__.ui_log = calls
    n = cmds.workspaceControl("ctl", label="Control", retain=False, floating=True, initialWidth=200, minimumWidth=100, uiScript="import maya.cmds as c; c.columnLayout('inside'); c.button('press'); ui_log.append('built')", closeCommand=lambda: calls.append("closed"))
    assert n == "ctl" and calls == ["built"]
    assert core.lookup("press").path == "ctl|inside|press"
    assert cmds.workspaceControl("ctl", exists=True) and cmds.workspaceControl("ctl", q=True, floating=True)
    dock = core.lookup("ctl").dock
    assert dock.parent() is window and dock.windowTitle() == "Control"
    assert cmds.control("ctl", exists=True)
    cmds.workspaceControl("ctl", e=True, label="New", floating=False)
    assert dock.windowTitle() == "New" and not cmds.workspaceControl("ctl", q=True, floating=True)
    cmds.workspaceControl("ctl", e=True, close=True)
    pump()
    assert calls[-1] == "closed" or not window.isVisible()
    assert not cmds.workspaceControl("ctl", exists=True)
    assert not window.findChildren(QtWidgets.QDockWidget)
    cmds.workspaceControl("kept", retain=True, dockToMainWindow=("right", 1))
    cmds.workspaceControl("tabbed", tabToControl=("kept", -1))
    cmds.workspaceControl("kept", e=True, close=True)
    assert cmds.workspaceControl("kept", exists=True) and not cmds.workspaceControl("kept", q=True, visible=True)
    cmds.workspaceControl("kept", e=True, restore=True)
    assert cmds.workspaceControl("kept", q=True, visible=True)
    cmds.deleteUI("kept", control=True)
    assert not cmds.workspaceControl("kept", exists=True)
    raises(RuntimeError, lambda: cmds.workspaceControl("x", dockToMainWindow=("middle", 1)))


def test_workspace_control_without_main_window():
    cmds.workspaceControl("ctl", label="Control")
    cmds.columnLayout()
    cmds.button("b")
    assert core.lookup("b").path == "ctl|columnLayout1|b"
    assert widget("ctl").window().isVisible()


def test_lila_panels_under_maya_names():
    window = main()
    dock = QtWidgets.QDockWidget("Attributes", window)
    dock.setObjectName("attributeEditor")
    window.addDockWidget(QtCore.Qt.RightDockWidgetArea, dock)
    assert cmds.workspaceControl("AttributeEditor", exists=True)
    assert cmds.workspaceControl("AttributeEditor", q=True, label=True) == "Attributes"
    cmds.workspaceControl("ctl", tabToControl=("AttributeEditor", -1))
    assert core.lookup("ctl").dock in window.tabifiedDockWidgets(dock)
    raises(RuntimeError, lambda: cmds.deleteUI("AttributeEditor"))
    assert not cmds.workspaceControl("Outliner", exists=True)


def test_dock_control():
    window = main()
    w = cmds.window("inner")
    cmds.columnLayout()
    cmds.button("b")
    d = cmds.dockControl("dock", area="left", content=w, label="Dock", allowedArea=["left", "right"])
    item = core.lookup(d)
    assert window.dockWidgetArea(item.dock) == QtCore.Qt.LeftDockWidgetArea
    assert not widget("inner").isWindow() and cmds.dockControl("dock", q=True, exists=True)
    cmds.dockControl("dock", e=True, floating=True)
    cmds.deleteUI("dock")
    pump()
    assert not cmds.window("inner", exists=True) and not cmds.dockControl("dock", exists=True)


def test_shelf_in_window():
    calls = []
    cmds.window("w", widthHeight=(200, 100))
    cmds.shelfTabLayout("tabs")
    s = cmds.shelfLayout("shelf", cellWidthHeight=(40, 40))
    b = cmds.shelfButton("b", label="Go", annotation="Runs", imageOverlayLabel="GO", image1="x.png", command=lambda: calls.append(1), overlayLabelColor=(1, 0, 0), overlayLabelBackColor=(0, 0, 0, 0.5))
    assert b == "w|tabs|shelf|b" and cmds.shelfLayout(s, q=True, childArray=True) == ["b"]
    show()
    same(rect("b"), (0, 0, 40, 40))
    click("b")
    assert calls == [1] and cmds.shelfButton(b, q=True, imageOverlayLabel=True) == "GO"
    assert cmds.shelfTabLayout("tabs", q=True, selectTab=True) == "shelf"


def test_lila_shelves():
    import _lila

    window = main()
    panel = QtWidgets.QWidget(window)
    tabs = QtWidgets.QTabBar(panel)
    tabs.setObjectName("shelfTabs")
    tabs.addTab("General")
    tabs.addTab("Custom")
    old = {k: _lila.pref(*k) for k in (("general", "/shelves/order"), ("shelves/Custom", "/items"), ("shelves/New", "/items"))}
    _lila.set_pref("general", "/shelves/order", ["General", "Custom"])
    _lila.set_pref("shelves/Custom", "/items", [{"label": "Old", "target": {"python": "pass"}, "tooltip": "t"}])
    try:
        assert cmds.shelfTabLayout("ShelfLayout", q=True, childArray=True) == ["General", "Custom"]
        tabs.setCurrentIndex(1)
        current = cmds.shelfTabLayout("ShelfLayout", q=True, selectTab=True)
        assert current == "Custom" and cmds.shelfLayout("Custom", exists=True)
        children = cmds.shelfLayout(current, q=True, childArray=True)
        assert len(children) == 1 and cmds.shelfButton(children[0], q=True, label=True) == "Old"
        cmds.shelfButton(parent="ShelfLayout|Custom", label="Tool", annotation="Runs it", command="print(1)", imageOverlayLabel="TL", image="pythonFamily.png", sourceType="python")
        items = _lila.pref("shelves/Custom", "/items")
        assert len(items) == 2 and items[0]["label"] == "Old"
        assert items[1]["target"] == {"python": "print(1)"} and items[1]["label"] == "TL" and items[1]["tooltip"] == "Runs it"
        names = cmds.shelfLayout("Custom", q=True, childArray=True)
        assert cmds.shelfButton(names[1], q=True, label=True) == "Tool" and cmds.objectTypeUI(names[1]) == "shelfButton"
        cmds.shelfButton(parent="Custom", label="Mel", command="sphere;", sourceType="mel")
        assert "maya.mel.eval('sphere;')" in _lila.pref("shelves/Custom", "/items")[2]["target"]["python"]
        cmds.deleteUI(names[1])
        assert [i["label"] for i in _lila.pref("shelves/Custom", "/items")] == ["Old", "Mel"]
        cmds.shelfLayout("New", parent="ShelfLayout")
        assert "New" in _lila.pref("general", "/shelves/order")
        cmds.deleteUI("New")
        assert "New" not in _lila.pref("general", "/shelves/order")
        raises(maya.LilaUnsupportedError, lambda: cmds.shelfButton(parent="Custom", command=lambda: None), "callable")
        assert len(_lila.pref("shelves/Custom", "/items")) == 2
    finally:
        for k, v in old.items():
            if v is not None:
                _lila.set_pref(*k, v)


def test_panels_without_lila():
    assert cmds.getPanel(type="modelPanel") is None and cmds.getPanel(withFocus=True) == ""
    assert not cmds.modelPanel("modelPanel4", exists=True) and not cmds.modelEditor("modelPanel4", q=True, exists=True)
    assert not cmds.channelBox("mainChannelBox", exists=True)
    raises(maya.LilaUnsupportedError, lambda: cmds.modelPanel(), "creating")
    raises(maya.LilaUnsupportedError, lambda: cmds.modelEditor("modelPanel4", e=True, grid=False), "grid")


def test_panels_with_stand_ins():
    window = main()
    view = type("lila::ui::ViewportWidget", (QtWidgets.QWidget,), {})(window)
    window.setCentralWidget(view)
    box = type("lila::ui::ChannelBox", (QtWidgets.QWidget,), {})(window)
    table = QtWidgets.QTableWidget(3, 2, box)
    table.setSelectionMode(QtWidgets.QAbstractItemView.ExtendedSelection)
    for n, name in enumerate(("Translate X", "SHAPES", "radius")):
        table.setItem(n, 0, QtWidgets.QTableWidgetItem(name))
    table.item(0, 0).setData(QtCore.Qt.UserRole + 1, "translateX\nMoves it")
    table.setSpan(1, 0, 1, 2)
    table.item(0, 0).setSelected(True)
    table.item(2, 0).setSelected(True)
    assert cmds.getPanel(type="modelPanel") == ["modelPanel1"]
    assert cmds.getPanel(typeOf="modelPanel1") == "modelPanel"
    assert cmds.getPanel(withFocus=True) == "modelPanel1"
    assert cmds.modelEditor("modelPanel1", exists=True) and cmds.modelPanel("modelPanel1", q=True, modelEditor=True) == "modelPanel1"
    assert cmds.channelBox("mainChannelBox", q=True, selectedMainAttributes=True) == ["tx"]
    assert cmds.channelBox("mainChannelBox", q=True, ssa=True) == ["radius"]
    assert cmds.channelBox("mainChannelBox", q=True, sha=True) is None
    from maya import OpenMayaUI

    v = OpenMayaUI.M3dView.active3dView()
    assert v.portWidth() == view.width()
    raises(maya.LilaUnsupportedError, lambda: v.beginGL, "beginGL")


def test_undo_chunk():
    import _lila

    if _lila.maya.has("undoInfo"):
        return
    calls = []
    cmds._register("undoInfo", [], lambda *a, **k: calls.append(k))
    try:
        cmds.window()
        cmds.columnLayout()
        cmds.button("b", command=lambda *_: calls.append("run"))
        click("b")
        assert calls == [{"openChunk": True}, "run", {"closeChunk": True}]
    finally:
        cmds._python.pop("undoInfo")
        _lila.maya.has = lambda name, has=_lila.maya.has: name != "undoInfo" and has(name)
