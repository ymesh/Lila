"""Dialogs, messages, the wait cursor and deferred calls. Without a person to answer, a dialog returns its dismiss answer."""

import collections
import html
import os
import re
import traceback

import _lila
import maya
from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

from . import core, form, layouts
from .core import A, C, CE, CQ, E, Q, QE, Flag, Script, function

# Replaced by tests and the harness to answer dialogs: answer(kind, dialog) returns the button label or paths.
answer = None


def _parent(name):
    if name:
        found = core.find_widget(name)
        if found is None:
            raise RuntimeError(f"Object '{name}' not found.")
        return found.window()
    return QtWidgets.QApplication.activeWindow() or core.main_window()


ICONS = {
    "information": QtWidgets.QMessageBox.Information,
    "warning": QtWidgets.QMessageBox.Warning,
    "critical": QtWidgets.QMessageBox.Critical,
    "question": QtWidgets.QMessageBox.Question,
}


class Box:
    """What a message dialog was asked, for an answer hook."""

    def __init__(self, title, message, buttons):
        self.title, self.message, self.buttons = title, message, buttons


@function(
    "confirmDialog",
    Flag("title", "t", "string", C),
    Flag("message", "m", "string", C),
    Flag("messageAlign", "ma", "string", C),
    Flag("button", "b", "string", C, multi=True),
    Flag("annotation", "ann", "string", C, multi=True),
    Flag("defaultButton", "db", "string", C),
    Flag("cancelButton", "cb", "string", C),
    Flag("dismissString", "ds", "string", C),
    Flag("icon", "icn", "string", C),
    Flag("parent", "p", "string", C),
    Flag("backgroundColor", "bgc", "vec3", C),
)
def confirm_dialog(call):
    """A message and buttons; returns the label of the one pressed, or dismissString."""
    f = call.flags
    buttons = [str(b) for b in f.get("button", ["Confirm"])]
    cancel = f.get("cancelButton", "")
    dismiss = f.get("dismissString", "dismiss")
    box = Box(f.get("title", "Confirm"), f.get("message", ""), buttons)
    if answer is not None:
        return answer("confirmDialog", box)
    if not core.interactive():
        print(f"{box.title}: {box.message}")
        return dismiss
    dialog = QtWidgets.QMessageBox(_parent(f.get("parent")))
    dialog.setWindowTitle(box.title)
    dialog.setText(box.message)
    icon = f.get("icon", "")
    if icon and icon not in ICONS:
        raise RuntimeError(f"confirmDialog: invalid icon '{icon}'")
    if icon:
        dialog.setIcon(ICONS[icon])
    if f.get("messageAlign") in form.ALIGN:
        label = dialog.findChild(QtWidgets.QLabel, "qt_msgbox_label")
        if label is not None:
            label.setAlignment(form.ALIGN[f["messageAlign"]] | QtCore.Qt.AlignVCenter)
    if "backgroundColor" in f:
        dialog.setStyleSheet(f"QMessageBox {{ background-color: {core.css(f['backgroundColor'])}; }}")
    notes = list(f.get("annotation", []))
    made = {}
    for n, text in enumerate(buttons):
        # Maya shows buttons in the order given.
        b = dialog.addButton(text, QtWidgets.QMessageBox.ActionRole)
        made[b] = text
        if n < len(notes):
            b.setToolTip(str(notes[n]))
        if text == f.get("defaultButton"):
            dialog.setDefaultButton(b)
        if text == cancel:
            dialog.setEscapeButton(b)
    closer = None
    if cancel not in buttons:
        closer = dialog.addButton(QtWidgets.QMessageBox.Close)
        closer.hide()
        dialog.setEscapeButton(closer)
    dialog.exec()
    clicked = dialog.clickedButton()
    return made.get(clicked, dismiss)


_prompt_text = ""


@function(
    "promptDialog",
    Flag("title", "t", "string", C),
    Flag("message", "m", "string", C),
    Flag("messageAlign", "ma", "string", C),
    Flag("text", "tx", "string", CQ),
    Flag("button", "b", "string", C, multi=True),
    Flag("defaultButton", "db", "string", C),
    Flag("cancelButton", "cb", "string", C),
    Flag("dismissString", "ds", "string", C),
    Flag("style", "st", "string", C),
    Flag("scrollableField", "sf", modes=C),
    Flag("parent", "p", "string", C),
)
def prompt_dialog(call):
    """Asks for a line of text; returns the button pressed, and text in query mode returns what was typed."""
    global _prompt_text
    f = call.flags
    if call.query:
        return _prompt_text
    buttons = [str(b) for b in f.get("button", ["Confirm"])]
    cancel = f.get("cancelButton", "")
    dismiss = f.get("dismissString", "dismiss")
    style = f.get("style", "text")
    if style not in ("text", "integer", "float"):
        raise RuntimeError(f"promptDialog: invalid style '{style}'")
    _prompt_text = f.get("text", "")
    if answer is not None:
        given = answer("promptDialog", Box(f.get("title", ""), f.get("message", ""), buttons))
        if isinstance(given, (list, tuple)):
            given, _prompt_text = given
        return given
    if not core.interactive():
        return dismiss
    dialog = QtWidgets.QDialog(_parent(f.get("parent")))
    dialog.setWindowTitle(f.get("title", "Prompt"))
    column = QtWidgets.QVBoxLayout(dialog)
    label = QtWidgets.QLabel(f.get("message", "Enter a value:"))
    label.setAlignment(form.ALIGN.get(f.get("messageAlign"), QtCore.Qt.AlignLeft))
    column.addWidget(label)
    if f.get("scrollableField"):
        field = QtWidgets.QPlainTextEdit(_prompt_text)
        read = field.toPlainText
    else:
        field = QtWidgets.QLineEdit(_prompt_text)
        field.selectAll()
        read = field.text
        if style == "integer":
            field.setValidator(QtGui.QIntValidator(field))
        elif style == "float":
            field.setValidator(QtGui.QDoubleValidator(field))
    column.addWidget(field)
    row = QtWidgets.QHBoxLayout()
    column.addLayout(row)
    picked = []

    def press(text):
        picked.append(text)
        dialog.accept()

    for text in buttons:
        b = QtWidgets.QPushButton(text)
        b.setAutoDefault(text == f.get("defaultButton"))
        b.setDefault(text == f.get("defaultButton"))
        b.clicked.connect(lambda *_, t=text: press(t))
        row.addWidget(b)
    field.setFocus()
    dialog.exec()
    _prompt_text = read()
    return picked[0] if picked else dismiss


class LayoutDialog(layouts.ContainerBase):
    """A layoutDialog while it is open: the parent of what its ui script builds."""

    type = "window"


LayoutDialog._order, LayoutDialog._table = layouts.UiWindow._order, layouts.UiWindow._table
_dialogs = []


@function(
    "layoutDialog",
    Flag("title", "t", "string", C),
    Flag("uiScript", "ui", "script", C),
    Flag("dismiss", "dis", "string", C),
    Flag("parent", "p", "string", C),
    Flag("backgroundColor", "bgc", "vec3", C),
)
def layout_dialog(call):
    """A modal dialog whose contents a script builds in a formLayout; dismiss, called from inside, closes it with an answer."""
    f = call.flags
    if "dismiss" in f:
        if not _dialogs:
            raise RuntimeError("layoutDialog: there is no dialog to dismiss")
        _dialogs[-1][1].append(f["dismiss"])
        _dialogs[-1][0].accept()
        return None
    core.need_app("layoutDialog")
    if not core.interactive() and answer is None:
        return "dismiss"
    dialog = QtWidgets.QDialog(_parent(f.get("parent")))
    dialog.setWindowTitle(f.get("title", "Layout Dialog"))
    name = core.free_name("layoutDialog")
    item = LayoutDialog(name, None)
    item.widget = dialog
    item._body(dialog)
    if "backgroundColor" in f:
        dialog.setStyleSheet(f"QDialog {{ background-color: {core.css(f['backgroundColor'])}; }}")
    core.windows[name] = item
    before = core.current_parent()
    answers = []
    _dialogs.append((dialog, answers))
    try:
        core.set_current(item)
        maya.cmds.formLayout(parent=name)
        if f.get("uiScript"):
            core.evaluate(Script(f["uiScript"]))
        dialog.resize(item.layout.sizeHint())
        if answer is not None:
            answer("layoutDialog", dialog)
        else:
            dialog.exec()
    finally:
        _dialogs.pop()
        item.delete()
        core.set_current(before if before is not None and not before.dead else None)
    return answers[-1] if answers else "dismiss"


# ------------------------------------------------------------------ files


def _filters(text):
    return [t for t in text.split(";;") if t] if text else ["All Files (*.*)"]


def _add_extension(path, chosen):
    """A name typed without an extension gets the chosen filter's, when that is a single one."""
    found = re.findall(r"\*(\.[A-Za-z0-9_.]+)", chosen)
    return path + found[0] if not os.path.splitext(path)[1] and found else path


@function(
    "fileDialog2",
    Flag("caption", "cap", "string", C),
    Flag("startingDirectory", "dir", "string", C),
    Flag("fileFilter", "ff", "string", C),
    Flag("selectFileFilter", "sff", "string", C),
    Flag("fileMode", "fm", "int", C),
    Flag("dialogStyle", "ds", "int", C),
    Flag("okCaption", "okc", "string", C),
    Flag("cancelCaption", "cc", "string", C),
    Flag("returnFilter", "rf", modes=C),
    Flag("hideNameEdit", "hne", modes=C),
    Flag("setProjectBtnEnabled", "spe", modes=C),
)
def file_dialog2(call):
    """Asks for files or a folder; returns their paths, or None when cancelled."""
    f = call.flags
    mode = int(f.get("fileMode", 0))
    if not 0 <= mode <= 4:
        raise RuntimeError(f"fileDialog2: invalid fileMode {mode}")
    for flag in ("hideNameEdit", "setProjectBtnEnabled"):
        if f.get(flag):
            raise core.unsupported_flag("fileDialog2", flag)
    filters = _filters(f.get("fileFilter"))
    chosen = f.get("selectFileFilter", filters[0])
    if answer is not None:
        given = answer("fileDialog2", Box(f.get("caption", ""), "", filters))
        paths = [given] if isinstance(given, str) else list(given or [])
    elif not core.interactive():
        return None
    else:
        dialog = QtWidgets.QFileDialog(_parent(None), f.get("caption", ""))
        # Style 1 is the system's own dialog, 2 Qt's.
        dialog.setOption(QtWidgets.QFileDialog.DontUseNativeDialog, int(f.get("dialogStyle", 1)) == 2)
        if mode == 0:
            dialog.setAcceptMode(QtWidgets.QFileDialog.AcceptSave)
            dialog.setFileMode(QtWidgets.QFileDialog.AnyFile)
        elif mode == 1:
            dialog.setFileMode(QtWidgets.QFileDialog.ExistingFile)
        elif mode == 4:
            dialog.setFileMode(QtWidgets.QFileDialog.ExistingFiles)
        else:
            dialog.setFileMode(QtWidgets.QFileDialog.Directory)
            dialog.setOption(QtWidgets.QFileDialog.ShowDirsOnly, mode == 3)
        dialog.setNameFilters(filters)
        match = next((t for t in filters if t == chosen or t.startswith(chosen + " (")), None)
        if match:
            dialog.selectNameFilter(match)
        start = f.get("startingDirectory") or os.environ.get("LILA_WORKSPACE", "") or os.getcwd()
        if os.path.isdir(start):
            dialog.setDirectory(start)
        else:
            dialog.setDirectory(os.path.dirname(start))
            dialog.selectFile(os.path.basename(start))
        if f.get("okCaption"):
            dialog.setLabelText(QtWidgets.QFileDialog.Accept, f["okCaption"])
        if f.get("cancelCaption"):
            dialog.setLabelText(QtWidgets.QFileDialog.Reject, f["cancelCaption"])
        paths = dialog.selectedFiles() if dialog.exec() else []
        chosen = dialog.selectedNameFilter() or chosen
    if not paths:
        return None
    paths = [p.replace("\\", "/") for p in paths]
    if mode == 0:
        paths = [_add_extension(p, chosen) for p in paths]
    return paths + [chosen] if f.get("returnFilter") else paths


@function(
    "fileDialog",
    Flag("title", "t", "string", C),
    Flag("mode", "m", "int", C),
    Flag("directoryMask", "dm", "string", C),
    Flag("defaultFileName", "dfn", "string", C),
)
def file_dialog(call):
    """The older file dialog: returns one path, "" when cancelled."""
    f = call.flags
    mask = f.get("directoryMask", "*")
    folder, pattern = os.path.split(mask)
    start = os.path.join(folder, f.get("defaultFileName", "")) if f.get("defaultFileName") else folder
    given = {"fileMode": 0 if int(f.get("mode", 0)) else 1, "caption": f.get("title", ""), "fileFilter": f"Files ({pattern or '*'})"}
    if start:
        given["startingDirectory"] = start
    found = maya.cmds.fileDialog2(**given)
    return found[0] if found else ""


@function("colorEditor", Flag("rgbValue", "rgb", "vec3"), Flag("hsvValue", "hsv", "vec3"), Flag("alpha", "a", "float", CQ),
          Flag("result", "r", modes=CQ), Flag("parent", "p", "string", C), Flag("mini", "m", modes=C))
def color_editor(call):
    """Asks for a colour. Create mode returns "r g b accepted" as Maya does; query reads the last answer."""
    from . import controls, groups

    f, last = call.flags, _colour
    if call.query:
        if f.get("rgbValue"):
            return list(last["rgb"])
        if f.get("hsvValue"):
            return controls.rgb_to_hsv(last["rgb"])
        if f.get("result"):
            return last["accepted"]
        return 1.0 if "alpha" in f else None
    if f.get("mini") or "alpha" in f:
        raise core.unsupported_flag("colorEditor", "mini" if f.get("mini") else "alpha")
    start = f.get("rgbValue") or (controls.hsv_to_rgb(f["hsvValue"]) if "hsvValue" in f else last["rgb"])
    picked = answer("colorEditor", Box("", "", [])) if answer else groups.pick_colour(start, _parent(f.get("parent")))
    last["accepted"] = picked is not None
    last["rgb"] = [float(c) for c in (picked or start)]
    return " ".join(f"{c:g}" for c in last["rgb"]) + f" {int(last['accepted'])}"


_colour = {"rgb": [1.0, 1.0, 1.0], "accepted": False}


# ------------------------------------------------------------------ messages


def plain(text):
    """A message without its markup, which Lila's toast does not draw."""
    return html.unescape(re.sub(r"<[^>]+>", "", re.sub(r"<br\s*/?>", "\n", text)))


def toast(text, seconds):
    """Lila's viewport toast; the log when there is no viewport."""
    if core.main_window() is not None:
        try:
            import lila

            lila.ops.viewportToast(text, duration=seconds)
            return
        except (ImportError, AttributeError, RuntimeError):
            pass
    print(text)


@function(
    "inViewMessage",
    Flag("message", "msg", "string", C),
    Flag("assistMessage", "amg", "string", C),
    Flag("statusMessage", "smg", "string", C),
    # Placement and looks are the toast's own: Lila shows every message the same way.
    Flag("position", "pos", "string", C),
    Flag("alpha", "a", "float", C),
    Flag("textAlpha", "ta", "float", C),
    Flag("backColor", "bkc", "int", C),
    Flag("fontSize", "fts", "int", C),
    Flag("fade", "f", modes=C),
    Flag("fadeInTime", "fit", "int", C),
    Flag("fadeStayTime", "fst", "int", C),
    Flag("fadeOutTime", "fot", "int", C),
    Flag("dragKill", "dk", modes=C),
    Flag("clickKill", "ck", modes=C),
    Flag("hide", "hd", modes=C),
    Flag("clear", "cl", "string", C),
)
def in_view_message(call):
    """A short message in the viewport, as Lila's toast."""
    f = call.flags
    for name in ("position", "alpha", "textAlpha", "backColor", "fontSize", "fade", "dragKill", "clickKill"):
        if name in f and not (name == "position" and f[name] in ("midCenter", "topCenter")) and not (name in ("fade", "clickKill") and not f[name]):
            core.unapplied("inViewMessage", name)
    text = f.get("assistMessage") or f.get("statusMessage") or f.get("message")
    if f.get("hide") or "clear" in f or not text:
        return None
    stay = float(f.get("fadeStayTime", 1500)) / 1000.0
    ends = float(f.get("fadeInTime", 250)) / 1000.0 + float(f.get("fadeOutTime", 500)) / 1000.0
    toast(plain(text), stay + ends)
    return None


@function(
    "headsUpMessage",
    Flag("time", "t", "float", C),
    Flag("selection", "s", modes=C),
    Flag("object", "o", "string", C),
    Flag("horizontalOffset", "ho", "int", C),
    Flag("verticalOffset", "vo", "int", C),
    Flag("uvCoord", "uv", "tuple", C, count=2),
)
def heads_up_message(call):
    """A short message in the viewport."""
    for flag in ("object", "selection", "horizontalOffset", "verticalOffset", "uvCoord"):
        if call.get(flag):
            raise core.unsupported_flag("headsUpMessage", flag)
    toast(str(call.objects[0]) if call.objects else "", float(call.get("time", 1.0)))
    return None


_waits = 0


@function("waitCursor", Flag("state", "st", modes=CQ))
def wait_cursor(call):
    """Shows or removes the wait cursor; calls nest."""
    global _waits
    if call.query:
        return _waits > 0
    running = core.app()
    if running is None or "state" not in call.flags:
        return None
    if core.convert(call, _STATE, call.get("state")):
        _waits += 1
        running.setOverrideCursor(QtGui.QCursor(QtCore.Qt.WaitCursor))
    elif _waits:
        _waits -= 1
        running.restoreOverrideCursor()
    else:
        raise RuntimeError("waitCursor: the wait cursor is not showing")
    return None


_STATE = core.Prop("state", "st")


@function("showHelp", Flag("absolute", "a", modes=C), Flag("docs", "d"), Flag("version", "v", modes=Q), Flag("helpTable", "ht", modes=Q))
def show_help(call):
    """Opens a web page. Only addresses: Maya's own help topics do not exist here."""
    if call.query:
        return ""
    target = str(call.objects[0]) if call.objects else ""
    if not call.get("absolute") or call.get("docs") or not target:
        raise maya.unsupported(f"cmds.showHelp: help topic '{target}'")
    if answer is not None:
        answer("showHelp", Box(target, "", []))
    elif core.interactive():
        QtGui.QDesktopServices.openUrl(QtCore.QUrl.fromUserInput(target))
    return None


# ------------------------------------------------------------------ deferred calls

_queues = collections.defaultdict(collections.deque)


def _drain_one():
    for priority in (0, 1, 2):
        if _queues[priority]:
            fn = _queues[priority].popleft()
            try:
                fn()
            except Exception as e:
                del core.errors[:-20]
                core.errors.append(e)
                traceback.print_exc()
            return


def defer(fn, priority=0):
    """Runs fn when the main thread is next idle; higher numbers after lower ones. Safe from any thread."""
    _queues[priority].append(fn)
    post = getattr(_lila, "post_to_main", None)
    if post is not None:
        post(_drain_one)
    else:
        QtCore.QTimer.singleShot(0, _drain_one)


@function(
    "evalDeferred",
    Flag("lowestPriority", "lp", modes=C),
    Flag("lowPriority", "low", modes=C),
    Flag("evaluateNext", "en", modes=C),
    Flag("list", "ls", modes=C),
)
def eval_deferred(call):
    """Runs a callable, or source in the caller's language, when Lila is next idle."""
    if call.get("list"):
        raise core.unsupported_flag("evalDeferred", "list")
    if not call.objects:
        raise RuntimeError("evalDeferred: nothing to run")
    script = Script(call.objects[0])
    defer(lambda: core.evaluate(script), 2 if call.get("lowestPriority") else 1 if call.get("lowPriority") else 0)
    return None
