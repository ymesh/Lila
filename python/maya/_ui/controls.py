"""Single controls: buttons, text, fields, sliders, checks, radios, lists, trees, pictures and progress bars."""

import sys

import _lila
from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

from . import core, form
from .core import A, C, CE, CQ, E, Q, QE, Control, Item, Prop, Script, ui


class Labelled(Control):
    """A control whose label is its widget's text."""

    props = [Prop("label", "l", "string"), Prop("font", "fn", "string")]

    def set_label(self, v):
        self.widget.setText(v)
        core.relayout(self.widget)

    def get_label(self):
        return self.widget.text()

    def set_font(self, v):
        core.set_font(self.widget, v)
        self.values["font"] = v
        core.relayout(self.widget)

    def get_font(self):
        return self.values.get("font", "plainLabelFont")


@ui("button")
class Button(Labelled):
    props = [
        Prop("align", "al", "string"),
        Prop("command", "c", "script"),
        Prop("actOnPress", "aop"),
        Prop("recomputeSize", "rs"),
        Prop("actionIsSubstitute", "ais", keep=True),
        Prop("commandRepeatable", "cr", keep=True),
        Prop("enableKeyboardFocus", "ekf"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QPushButton(self.name)
        self.widget.setAutoDefault(False)
        self.widget.pressed.connect(lambda: self._run(True))
        self.widget.clicked.connect(lambda *_: self._run(False))

    def _run(self, pressed):
        if pressed == bool(self.values.get("actOnPress")):
            self.fire("command", False)

    def set_align(self, v):
        if v not in form.ALIGN:
            raise RuntimeError(f"Invalid alignment '{v}'.")
        self.values["align"] = v
        self._paint_background("backgroundColor" in self.values and self.get_enableBackground())

    def get_align(self):
        return self.values.get("align", "center")

    def _paint_background(self, on):
        super()._paint_background(on)
        align = self.values.get("align")
        if align in ("left", "right"):
            name = self.widget.objectName()
            self.widget.setStyleSheet(self.widget.styleSheet() + f' *[objectName="{name}"] {{ text-align: {align}; }}')

    def set_actOnPress(self, v):
        self.values["actOnPress"] = v

    def set_recomputeSize(self, v):
        self.values["recomputeSize"] = v
        if not v and "width" not in self.values:
            core.size(self.widget, width=core.preferred(self.widget).width())

    def set_enableKeyboardFocus(self, v):
        self.widget.setFocusPolicy(QtCore.Qt.StrongFocus if v else QtCore.Qt.NoFocus)


@ui("text")
class Text(Labelled):
    props = [
        Prop("align", "al", "string"),
        Prop("wordWrap", "ww", modes=CQ),
        Prop("hyperlink", "hl", modes=CQ),
        Prop("recomputeSize", "rs"),
        Prop("highlightColor", "hlc", "vec3", CE),
    ]

    def build(self, call):
        self.widget = QtWidgets.QLabel(self.name)
        # Maya reads a label as plain text unless it is HTML, which is also Qt's rule.
        self.widget.setTextFormat(QtCore.Qt.AutoText)

    def set_align(self, v):
        if v not in form.ALIGN:
            raise RuntimeError(f"Invalid alignment '{v}'.")
        self.values["align"] = v
        self.widget.setAlignment(form.ALIGN[v] | QtCore.Qt.AlignVCenter)

    def get_align(self):
        a = self.widget.alignment()
        return "center" if a & QtCore.Qt.AlignHCenter else "right" if a & QtCore.Qt.AlignRight else "left"

    def set_wordWrap(self, v):
        self.widget.setWordWrap(v)

    def get_wordWrap(self):
        return self.widget.wordWrap()

    def set_hyperlink(self, v):
        self.widget.setOpenExternalLinks(v)

    def get_hyperlink(self):
        return self.widget.openExternalLinks()

    def set_recomputeSize(self, v):
        self.values["recomputeSize"] = v
        if not v and "width" not in self.values:
            core.size(self.widget, width=core.preferred(self.widget).width())

    def set_highlightColor(self, v):
        self.widget.setStyleSheet(f"color: {core.css(v)};")


@ui("separator")
class Separator(Control):
    STYLES = ("none", "single", "double", "singleDash", "doubleDash", "in", "out", "shelf")
    props = [Prop("horizontal", "hr"), Prop("style", "st", "string")]

    def build(self, call):
        self.widget = QtWidgets.QFrame()
        self.put("horizontal", True)

    def _shape(self):
        if self.values.get("style") == "none":
            self.widget.setFrameShape(QtWidgets.QFrame.NoFrame)
        else:
            self.widget.setFrameShape(QtWidgets.QFrame.HLine if self.values["horizontal"] else QtWidgets.QFrame.VLine)
        self.widget.setFrameShadow(QtWidgets.QFrame.Raised if self.values.get("style") == "out" else QtWidgets.QFrame.Sunken)

    def set_horizontal(self, v):
        self.values["horizontal"] = v
        self._shape()

    def set_style(self, v):
        if v not in self.STYLES:
            raise RuntimeError(f"Invalid separator style '{v}'.")
        self.values["style"] = v
        self._shape()

    def get_style(self):
        return self.values.get("style", "in")


class LineControl(Control):
    """A one-line field. Programmatic edits never fire callbacks, as in Maya."""

    props = [
        Prop("font", "fn", "string"),
        Prop("editable", "ed"),
        Prop("changeCommand", "cc", "script"),
        Prop("enterCommand", "ec", "script"),
        Prop("receiveFocusCommand", "rfc", "script"),
        Prop("alwaysInvokeEnterCommandOnReturn", "aie", keep=True, default=False),
        Prop("enableKeyboardFocus", "ekf"),
    ]

    def make(self):
        line = QtWidgets.QLineEdit()
        line.setMinimumWidth(10)
        line.returnPressed.connect(lambda: self._return())
        line.editingFinished.connect(lambda: self._finished())
        line.installEventFilter(_FocusWatch(line, lambda: self.fire("receiveFocusCommand", self.current())))
        self.line = line
        self.last = ""
        return line

    def build(self, call):
        self.widget = self.make()

    def _return(self):
        self._settle()
        self.fire("enterCommand", self.current())

    def _finished(self):
        self._settle()

    def _settle(self):
        text = self.line.text()
        if text != self.last:
            self.last = text
            self.fire("changeCommand", self.current())

    def current(self):
        return self.line.text()

    def show_text(self, text):
        self.line.setText(text)
        self.line.setCursorPosition(0)
        self.last = self.line.text()

    def set_editable(self, v):
        self.line.setReadOnly(not v)

    def get_editable(self):
        return not self.line.isReadOnly()

    def set_font(self, v):
        core.set_font(self.line, v)
        self.values["font"] = v

    def get_font(self):
        return self.values.get("font", "plainLabelFont")

    def set_enableKeyboardFocus(self, v):
        self.line.setFocusPolicy(QtCore.Qt.StrongFocus if v else QtCore.Qt.ClickFocus)


class _FocusWatch(QtCore.QObject):
    def __init__(self, parent, fn):
        super().__init__(parent)
        self._fn = fn

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.FocusIn:
            self._fn()
        return False


@ui("textField")
class TextField(LineControl):
    props = [
        Prop("maxLength", "mxl", "int", CE),
        Prop("text", "tx", "string"),
        Prop("fileName", "fi", "string", CE),
        Prop("placeholderText", "pht", "string"),
        Prop("searchField", "sf", modes=CQ),
        Prop("insertionPosition", "ip", "int"),
        Prop("insertText", "it", "string", CE),
        Prop("selectedText", "sl", modes=Q),
        Prop("textChangedCommand", "tcc", "script"),
    ]

    def build(self, call):
        super().build(call)
        self.line.textEdited.connect(lambda text: self.fire("textChangedCommand", text))

    def set_text(self, v):
        self.show_text(v)

    def get_text(self):
        return self.line.text()

    def set_fileName(self, v):
        self.show_text(v)

    def set_maxLength(self, v):
        self.line.setMaxLength(v if v > 0 else 32767)

    def set_placeholderText(self, v):
        self.line.setPlaceholderText(v)

    def get_placeholderText(self):
        return self.line.placeholderText()

    def set_searchField(self, v):
        self.line.setClearButtonEnabled(v)

    def get_searchField(self):
        return self.line.isClearButtonEnabled()

    def set_insertText(self, v):
        self.line.insert(v)
        self.last = self.line.text()

    def set_insertionPosition(self, v):
        self.line.setCursorPosition(v - 1 if v > 0 else len(self.line.text()))

    def get_insertionPosition(self):
        return self.line.cursorPosition() + 1

    def get_selectedText(self):
        return self.line.selectedText()


def number_props(kind):
    return [
        Prop("minValue", "min", kind),
        Prop("maxValue", "max", kind),
        Prop("step", "s", kind),
        Prop("value", "v", kind),
    ]


class NumberField(LineControl):
    """A field that only holds numbers in its range; text that is not one goes back to the last value."""

    integer = False
    low, high = None, None

    def make(self):
        line = super().make()
        line.setAlignment(QtCore.Qt.AlignRight | QtCore.Qt.AlignVCenter)
        self.number = 0
        self._shown()
        return line

    def digits(self):
        return self.values.get("precision", 3)

    def text_of(self, v):
        if self.integer:
            return str(int(v))
        text = f"{v:.{self.digits()}f}"
        if self.values.get("showTrailingZeros") is False and "." in text:
            text = text.rstrip("0").rstrip(".")
        return text

    def clamp(self, v):
        if self.low is not None:
            v = max(v, self.low)
        if self.high is not None:
            v = min(v, self.high)
        return int(v) if self.integer else float(v)

    def _shown(self):
        self.show_text(self.text_of(self.number))

    def _settle(self):
        text = self.line.text()
        if text == self.last:
            return
        try:
            value = self.clamp(int(float(text)) if self.integer else float(text))
        except ValueError:
            self._shown()
            return
        before, self.number = self.number, value
        self._shown()
        if value != before:
            self.fire("changeCommand", self.number)

    def current(self):
        return self.number

    def set_value(self, v):
        self.number = self.clamp(v)
        self._shown()

    def get_value(self):
        return self.number

    def set_minValue(self, v):
        self.low = v
        self.set_value(self.number)

    def get_minValue(self):
        return self.low if self.low is not None else (-2147483648 if self.integer else -sys.float_info.max)

    def set_maxValue(self, v):
        self.high = v
        self.set_value(self.number)

    def get_maxValue(self):
        return self.high if self.high is not None else (2147483647 if self.integer else sys.float_info.max)

    def set_step(self, v):
        self.values["step"] = v

    def set_precision(self, v):
        self.values["precision"] = v
        self._shown()

    def get_precision(self):
        return self.digits()

    def set_showTrailingZeros(self, v):
        self.values["showTrailingZeros"] = v
        self._shown()


@ui("intField")
class IntField(NumberField):
    integer = True
    props = number_props("int") + [Prop("dragCommand", "dc", "script")]


@ui("floatField")
class FloatField(NumberField):
    props = [Prop("precision", "pre", "int"), Prop("showTrailingZeros", "tze")] + number_props("float") + [Prop("dragCommand", "dc", "script")]


@ui("scrollField")
class ScrollField(Control):
    props = [
        Prop("wordWrap", "ww"),
        Prop("font", "fn", "string"),
        Prop("editable", "ed"),
        Prop("numberOfLines", "nl", "int", C),
        Prop("text", "tx", "string"),
        Prop("clear", "cl", modes=CE),
        Prop("insertionPosition", "ip", "int"),
        Prop("insertText", "it", "string", CE),
        Prop("selection", "sl", modes=Q),
        Prop("changeCommand", "cc", "script"),
        Prop("enterCommand", "ec", "script"),
        Prop("keyPressCommand", "kpc", "script"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QPlainTextEdit()
        self.widget.setLineWrapMode(QtWidgets.QPlainTextEdit.NoWrap)
        self.last = ""
        self.widget.installEventFilter(_ScrollKeys(self))

    def out(self):
        text = self.widget.toPlainText()
        if text != self.last:
            self.last = text
            self.fire("changeCommand", text)

    def set_wordWrap(self, v):
        wrap = QtWidgets.QPlainTextEdit.WidgetWidth if v else QtWidgets.QPlainTextEdit.NoWrap
        self.widget.setLineWrapMode(wrap)

    def get_wordWrap(self):
        return self.widget.lineWrapMode() != QtWidgets.QPlainTextEdit.NoWrap

    def set_font(self, v):
        core.set_font(self.widget, v)
        self.values["font"] = v

    def get_font(self):
        return self.values.get("font", "plainLabelFont")

    def set_editable(self, v):
        self.widget.setReadOnly(not v)

    def get_editable(self):
        return not self.widget.isReadOnly()

    def set_numberOfLines(self, v):
        core.size(self.widget, height=v * self.widget.fontMetrics().lineSpacing() + 10)

    def set_text(self, v):
        self.widget.setPlainText(v)
        self.last = v

    def get_text(self):
        return self.widget.toPlainText()

    def set_clear(self, v):
        if v:
            self.set_text("")

    def set_insertText(self, v):
        self.widget.insertPlainText(v)
        self.last = self.widget.toPlainText()

    def set_insertionPosition(self, v):
        cursor = self.widget.textCursor()
        cursor.setPosition(min(v - 1, len(self.get_text())) if v > 0 else len(self.get_text()))
        self.widget.setTextCursor(cursor)

    def get_insertionPosition(self):
        return self.widget.textCursor().position() + 1

    def get_selection(self):
        return self.widget.textCursor().selectedText().replace(" ", "\n")


class _ScrollKeys(QtCore.QObject):
    def __init__(self, item):
        super().__init__(item.widget)
        self._item = item

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.FocusOut:
            self._item.out()
        elif event.type() == QtCore.QEvent.KeyPress:
            # Only the keypad's Enter ends the edit: Return is a line break.
            if event.key() == QtCore.Qt.Key_Enter:
                self._item.fire("enterCommand", self._item.get_text())
                return True
            self._item.fire("keyPressCommand", self._item.get_text(), undo=False)
        return False


# ------------------------------------------------------------------ sliders


class Slider(Control):
    """A QSlider over a number range."""

    integer = False
    props = [
        Prop("horizontal", "hr", modes=CQ),
        Prop("changeCommand", "cc", "script"),
        Prop("dragCommand", "dc", "script"),
    ]

    def build(self, call):
        self.widget = self.make_slider()

    def make_slider(self):
        self.slider = QtWidgets.QSlider(QtCore.Qt.Horizontal)
        self.slider.setMinimumWidth(20)
        self.low, self.high = (0, 100) if self.integer else (0.0, 100.0)
        self.number = self.low
        self.quiet = False
        self.slider.valueChanged.connect(self._moved)
        self.slider.sliderReleased.connect(self._released)
        self._range()
        return self.slider

    def ticks(self):
        return max(int(self.high - self.low), 1) if self.integer else 10000

    def _range(self):
        self.quiet = True
        self.slider.setRange(0, self.ticks())
        self._place()
        self.quiet = False

    def _place(self):
        was, self.quiet = self.quiet, True
        span = self.high - self.low
        self.slider.setValue(int(round((self.number - self.low) / span * self.ticks())) if span else 0)
        self.quiet = was

    def _moved(self, tick):
        if self.quiet:
            return
        span = self.high - self.low
        value = self.low + span * tick / self.ticks()
        step = self.values.get("step")
        if not self.integer and step:
            value = min(self.low + round((value - self.low) / step) * step, self.high)
        self.number = int(round(value)) if self.integer else value
        self.user_moved()

    def user_moved(self):
        if self.slider.isSliderDown():
            self.fire("dragCommand", self.current(), undo=False)
        else:
            self.fire("changeCommand", self.current())

    def _released(self):
        self.fire("changeCommand", self.current())

    def current(self):
        return self.number

    def set_horizontal(self, v):
        self.slider.setOrientation(QtCore.Qt.Horizontal if v else QtCore.Qt.Vertical)

    def get_horizontal(self):
        return self.slider.orientation() == QtCore.Qt.Horizontal

    def set_minValue(self, v):
        self.low = v
        self.number = max(self.number, v)
        self._range()

    def get_minValue(self):
        return self.low

    def set_maxValue(self, v):
        self.high = v
        self.number = min(self.number, v)
        self._range()

    def get_maxValue(self):
        return self.high

    def set_step(self, v):
        self.values["step"] = v
        span = self.high - self.low
        self.slider.setSingleStep(max(int(v if self.integer else v / span * self.ticks() if span else 1), 1))

    set_sliderStep = set_step

    def get_step(self):
        return self.values.get("step", 1)

    get_sliderStep = get_step

    def set_value(self, v):
        v = min(max(v, self.low), self.high)
        self.number = int(v) if self.integer else float(v)
        self._place()

    def get_value(self):
        return self.number


@ui("intSlider")
class IntSlider(Slider):
    integer = True
    props = number_props("int")


@ui("floatSlider")
class FloatSlider(Slider):
    props = number_props("float")


# ------------------------------------------------------------------ checks and radios


@ui("checkBox")
class CheckBox(Labelled):
    props = [
        Prop("align", "al", "string"),
        Prop("recomputeSize", "rs"),
        Prop("editable", "ed"),
        Prop("value", "v"),
        Prop("changeCommand", "cc", "script"),
        Prop("onCommand", "onc", "script"),
        Prop("offCommand", "ofc", "script"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QCheckBox(self.name)
        self.widget.clicked.connect(self._clicked)

    def _clicked(self, on):
        self.fire("changeCommand", on)
        self.fire("onCommand" if on else "offCommand", on)

    def set_align(self, v):
        # The text is always right of the box; the alignment moves both.
        if v not in form.ALIGN:
            raise RuntimeError(f"Invalid alignment '{v}'.")
        self.values["align"] = v

    def get_align(self):
        return self.values.get("align", "left")

    def set_recomputeSize(self, v):
        self.values["recomputeSize"] = v

    def set_editable(self, v):
        self.widget.setAttribute(QtCore.Qt.WA_TransparentForMouseEvents, not v)
        self.widget.setFocusPolicy(QtCore.Qt.StrongFocus if v else QtCore.Qt.NoFocus)

    def get_editable(self):
        return not self.widget.testAttribute(QtCore.Qt.WA_TransparentForMouseEvents)

    def set_value(self, v):
        self.widget.setChecked(v)

    def get_value(self):
        return self.widget.isChecked()


class Collection(Item):
    """A radio collection: not a widget, but a name under its layout that the radios after it join."""

    kind = "collection"
    current = None
    props = [
        Prop("global", "gl", modes=C),
        Prop("collectionItemArray", "cia", modes=Q),
        Prop("numberOfCollectionItems", "nci", modes=Q),
        Prop("select", "sl", "string", QE),
    ]

    def build(self, call):
        self.members = []
        self.group = QtWidgets.QButtonGroup()

    def attach(self):
        pass

    def enter(self):
        type(self).current = self

    def set_global(self, v):
        self.values["global"] = v

    def join(self, item, button):
        self.members.append(item)
        self.group.addButton(button)

    def live(self):
        return [m for m in self.members if not m.dead]

    def get_collectionItemArray(self):
        return [m.name for m in self.live()] or None

    def get_numberOfCollectionItems(self):
        return len(self.live())

    def set_select(self, v):
        name = core.short(v)
        for m in self.live():
            if m.name == name:
                m.put("select", True)
                return
        raise RuntimeError(f"'{v}' is not in radioCollection '{self.name}'.")

    def get_select(self):
        return next((m.name for m in self.live() if m.ask("select")), "NONE")

    @classmethod
    def for_parent(cls, parent):
        """The collection a radio made now joins: the last one made in its window, else its own."""
        c = cls.current
        return c if c is not None and not c.dead and c.window() is parent.window() else None

    @classmethod
    def accept_parent(cls, call, parent):
        return parent


@ui("radioCollection")
class RadioCollection(Collection):
    pass


@ui("iconTextRadioCollection")
class IconTextRadioCollection(Collection):
    pass


class RadioBase(Labelled):
    collections = RadioCollection
    props = [
        Prop("collection", "cl", "string", CE),
        Prop("select", "sl"),
        Prop("onCommand", "onc", "script"),
        Prop("offCommand", "ofc", "script"),
        Prop("changeCommand", "cc", "script"),
    ]

    def join(self, call):
        collection = None
        if "collection" in call.flags:
            collection = core.resolve(call.flags["collection"])
        elif self.parent is not None:
            collection = self.collections.for_parent(self.parent)
        if collection is not None:
            if not hasattr(collection, "join"):
                raise RuntimeError(f"{self.type}: '{call.flags.get('collection')}' is not a collection")
            collection.join(self, self.widget)
        self.collection = collection
        self.widget.toggled.connect(self._toggled)
        self.quiet = False

    def _toggled(self, on):
        if not self.quiet:
            self.fire("changeCommand", on)
            self.fire("onCommand" if on else "offCommand", on)

    def set_collection(self, v):
        target = core.resolve(v)
        if target is not self.collection:
            if self.collection is not None:
                self.collection.members.remove(self)
                self.collection.group.removeButton(self.widget)
            target.join(self, self.widget)
            self.collection = target

    def set_select(self, v):
        # Selecting one deselects another, and neither fires when a script does it.
        mates = self.collection.live() if self.collection else [self]
        for m in mates:
            m.quiet = True
        self.widget.setChecked(v)
        for m in mates:
            m.quiet = False

    def get_select(self):
        return self.widget.isChecked()


@ui("radioButton")
class RadioButton(RadioBase):
    props = [
        Prop("align", "al", "string", keep=True, default="left"),
        Prop("data", "da", "int", keep=True, default=0),
        Prop("recomputeSize", "rs"),
        Prop("editable", "ed"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QRadioButton(self.name)
        self.widget.setAutoExclusive(True)
        self.join(call)

    set_recomputeSize = CheckBox.set_recomputeSize
    set_editable = CheckBox.set_editable
    get_editable = CheckBox.get_editable


# ------------------------------------------------------------------ option menus


class OptionMenuBase(Control):
    """A combo box whose rows are menuItems made after it."""

    menu_like = True
    props = [
        Prop("label", "l", "string"),
        Prop("maxVisibleItems", "mvi", "int"),
        Prop("itemListLong", "ill", modes=Q),
        Prop("itemListShort", "ils", modes=Q),
        Prop("numberOfItems", "ni", modes=Q),
        Prop("deleteAllItems", "dai", modes=E),
        Prop("select", "sl", "int", QE),
        Prop("value", "v", "string"),
        Prop("changeCommand", "cc", "script"),
        Prop("beforeShowPopup", "bsp", "script"),
        Prop("postMenuCommand", "pmc", "script"),
    ]

    def make_combo(self):
        self.combo = Combo(self)
        self.combo.setSizeAdjustPolicy(QtWidgets.QComboBox.AdjustToContents)
        self.combo.activated.connect(lambda index: self._picked(index))
        self.rows = []
        return self.combo

    def about_to_show(self):
        self.fire("beforeShowPopup", self.path)
        self.fire("postMenuCommand", self.path)

    def _picked(self, index):
        self.fire("changeCommand", self.combo.itemText(index))
        row = self.rows[index] if 0 <= index < len(self.rows) else None
        if row is not None:
            row.fire("command", False)

    def add_row(self, row, label):
        self.rows.append(row)
        self.combo.addItem(label)
        core.relayout(self.combo)

    def remove_row(self, row):
        if row in self.rows and isValid(self.combo):
            index = self.rows.index(row)
            del self.rows[index]
            self.combo.removeItem(index)

    def set_label(self, v):
        self.tag.setText(v)
        self.tag.setVisible(bool(v))

    def get_label(self):
        return self.tag.text()

    def set_maxVisibleItems(self, v):
        self.combo.setMaxVisibleItems(v)

    def get_maxVisibleItems(self):
        return self.combo.maxVisibleItems()

    def get_itemListLong(self):
        return [r.path for r in self.rows] or None

    def get_itemListShort(self):
        return [r.name for r in self.rows] or None

    def get_numberOfItems(self):
        return len(self.rows)

    def set_deleteAllItems(self, v):
        if v:
            for row in list(self.rows):
                row.delete()

    def set_select(self, v):
        if not 1 <= v <= self.combo.count():
            raise RuntimeError(f"{self.type}: item {v} is out of range for '{self.name}'.")
        self.combo.setCurrentIndex(v - 1)

    def get_select(self):
        return self.combo.currentIndex() + 1

    def set_value(self, v):
        index = self.combo.findText(v, QtCore.Qt.MatchExactly | QtCore.Qt.MatchCaseSensitive)
        if index < 0:
            raise RuntimeError(f"Item not found: {v}")
        self.combo.setCurrentIndex(index)

    def get_value(self):
        return self.combo.currentText() if self.combo.count() else None


class Combo(QtWidgets.QComboBox):
    def __init__(self, item):
        super().__init__()
        self._owner = item

    def showPopup(self):
        self._owner.about_to_show()
        super().showPopup()


@ui("optionMenu")
class OptionMenu(OptionMenuBase):
    def build(self, call):
        self.widget = form.Holder()
        row = QtWidgets.QHBoxLayout(self.widget)
        row.setContentsMargins(0, 0, 0, 0)
        self.tag = QtWidgets.QLabel()
        self.tag.hide()
        row.addWidget(self.tag)
        row.addWidget(self.make_combo(), 1)

    def adopt(self, child):
        if child.kind not in ("menuItem", "menu"):
            super().adopt(child)

    def enter(self):
        core.set_menu(self)


# ------------------------------------------------------------------ lists


@ui("textScrollList")
class TextScrollList(Control):
    props = [
        Prop("allowMultiSelection", "ams"),
        Prop("allowAutomaticSelection", "aas", keep=True),
        Prop("numberOfRows", "nr", "int"),
        Prop("font", "fn", "string"),
        Prop("removeAll", "ra", modes=E),
        Prop("removeItem", "ri", "string", E, multi=True),
        Prop("removeIndexedItem", "rii", "int", E, multi=True),
        Prop("append", "a", "string", CE, multi=True),
        Prop("appendPosition", "ap", "tuple", CE, multi=True, count=2),
        Prop("uniqueTag", "utg", "string", CE, multi=True),
        Prop("deselectAll", "da", modes=E),
        Prop("deselectItem", "di", "string", E, multi=True),
        Prop("deselectIndexedItem", "dii", "int", E, multi=True),
        Prop("selectItem", "si", "string", A, multi=True),
        Prop("selectIndexedItem", "sii", "int", A, multi=True),
        Prop("selectUniqueTagItem", "sut", "string", A, multi=True),
        Prop("showIndexedItem", "shi", "int", CE),
        Prop("allItems", "ai", modes=Q),
        Prop("numberOfItems", "ni", modes=Q),
        Prop("numberOfSelectedItems", "nsi", modes=Q),
        Prop("selectCommand", "sc", "script"),
        Prop("doubleClickCommand", "dcc", "script"),
        Prop("deleteKeyCommand", "dkc", "script"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QListWidget()
        self.widget.setUniformItemSizes(True)
        self.quiet = 0
        self.widget.itemSelectionChanged.connect(self._selected)
        self.widget.itemDoubleClicked.connect(lambda _: self.fire("doubleClickCommand"))
        self.widget.installEventFilter(_DeleteKey(self))

    def _selected(self):
        if not self.quiet:
            self.fire("selectCommand")

    def _rows(self, text):
        return [i for i in range(self.widget.count()) if self.widget.item(i).text() == text]

    def put(self, name, value):
        self.quiet += 1
        try:
            super().put(name, value)
        finally:
            self.quiet -= 1

    def set_allowMultiSelection(self, v):
        mode = QtWidgets.QAbstractItemView.ExtendedSelection if v else QtWidgets.QAbstractItemView.SingleSelection
        self.widget.setSelectionMode(mode)

    def get_allowMultiSelection(self):
        return self.widget.selectionMode() == QtWidgets.QAbstractItemView.ExtendedSelection

    def set_numberOfRows(self, v):
        self.values["numberOfRows"] = v
        if "height" not in self.values:
            core.size(self.widget, height=v * (self.widget.fontMetrics().lineSpacing() + 2) + 4)

    def get_numberOfRows(self):
        return self.values.get("numberOfRows", 0)

    def set_font(self, v):
        core.set_font(self.widget, v)
        self.values["font"] = v

    def get_font(self):
        return self.values.get("font", "plainLabelFont")

    def set_append(self, values):
        self.widget.addItems(values)

    def set_appendPosition(self, values):
        for position, text in values:
            count = self.widget.count()
            at = int(position)
            self.widget.insertItem(count if at < 1 or at > count else at - 1, str(text))

    def set_uniqueTag(self, values):
        first = self.widget.count() - len(values)
        if first < 0:
            raise RuntimeError("textScrollList: -uniqueTag needs as many items appended as tags")
        for n, tag in enumerate(values):
            self.widget.item(first + n).setData(QtCore.Qt.UserRole, tag)

    def set_removeAll(self, v):
        if v:
            self.widget.clear()

    def set_removeItem(self, values):
        for text in values:
            for row in self._rows(text)[:1]:
                self.widget.takeItem(row)

    def set_removeIndexedItem(self, values):
        for index in sorted(set(values), reverse=True):
            self.widget.takeItem(index - 1)

    def set_deselectAll(self, v):
        if v:
            self.widget.clearSelection()

    def _select(self, rows, on=True):
        if on and not self.get_allowMultiSelection():
            rows = rows[-1:]
        for row in rows:
            item = self.widget.item(row)
            if item is None:
                raise RuntimeError(f"textScrollList: no item {row + 1} in '{self.name}'.")
            item.setSelected(on)
            if on:
                self.widget.setCurrentItem(item, QtCore.QItemSelectionModel.NoUpdate)

    def set_selectItem(self, values):
        self._select([r for text in values for r in self._rows(text)[:1]])

    def get_selectItem(self):
        return [self.widget.item(r).text() for r in self._picked()] or None

    def set_deselectItem(self, values):
        self._select([r for text in values for r in self._rows(text)], False)

    def set_selectIndexedItem(self, values):
        self._select([i - 1 for i in values])

    def get_selectIndexedItem(self):
        return [r + 1 for r in self._picked()] or None

    def set_deselectIndexedItem(self, values):
        self._select([i - 1 for i in values], False)

    def set_selectUniqueTagItem(self, values):
        rows = range(self.widget.count())
        self._select([r for tag in values for r in rows if self.widget.item(r).data(QtCore.Qt.UserRole) == tag])

    def get_selectUniqueTagItem(self):
        return [self.widget.item(r).data(QtCore.Qt.UserRole) or "" for r in self._picked()] or None

    def _picked(self):
        return [r for r in range(self.widget.count()) if self.widget.item(r).isSelected()]

    def set_showIndexedItem(self, v):
        item = self.widget.item(v - 1)
        if item is not None:
            self.widget.scrollToItem(item)

    def get_allItems(self):
        return [self.widget.item(i).text() for i in range(self.widget.count())] or None

    def get_numberOfItems(self):
        return self.widget.count()

    def get_numberOfSelectedItems(self):
        return len(self._picked())


class _DeleteKey(QtCore.QObject):
    def __init__(self, item):
        super().__init__(item.widget)
        self._item = item

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.KeyPress and event.key() in (QtCore.Qt.Key_Delete, QtCore.Qt.Key_Backspace):
            if self._item.script("deleteKeyCommand"):
                self._item.fire("deleteKeyCommand")
                return True
        return False


@ui("iconTextScrollList")
class IconTextScrollList(TextScrollList):
    """A text list whose rows may have an icon."""

    props = [
        Prop("append", "a", "string", CE, multi=True),
        Prop("changeCommand", "cc", "script"),
    ]
    holds = classmethod(lambda cls, item: isinstance(item, IconTextScrollList))

    def set_append(self, values):
        for label in values:
            self.widget.addItem(QtWidgets.QListWidgetItem(str(label)))

    def _selected(self):
        super()._selected()
        if not self.quiet:
            self.fire("changeCommand")


@ui("treeView")
class TreeView(Control):
    props = [
        Prop("numberOfButtons", "nb", "int", CQ),
        Prop("allowMultiSelection", "ams"),
        Prop("removeAll", "ra", modes=E),
        Prop("removeItem", "ri", "string", E, multi=True),
        Prop("addItem", "ai", "tuple", CE, multi=True, count=2),
        Prop("displayLabel", "dl", "tuple", QE, multi=True, count=2),
        Prop("expandItem", "ei", "tuple", E, multi=True, count=2),
        Prop("clearSelection", "cs", modes=E),
        Prop("selectItem", "si", "tuple", QE, multi=True, count=2),
        Prop("itemAnnotation", "ia", "tuple", E, multi=True, count=2),
        Prop("textColor", "tc", "tuple", E, multi=True, count=4),
        Prop("image", "i", "tuple", E, multi=True, count=3),
        Prop("font", "fn", "tuple", E, multi=True, count=2),
        Prop("itemExists", "iex", "string", Q, query_value=True),
        Prop("itemParent", "ip", "string", Q, query_value=True),
        Prop("isItemExpanded", "iie", "string", Q, query_value=True),
        Prop("itemSelected", "isl", "string", Q, query_value=True),
        Prop("children", "ch", "any", Q, query_value=True),
        Prop("showItem", "shi", "string", E),
        Prop("selectCommand", "sc", "script"),
        Prop("selectionChangedCommand", "scc", "script"),
        Prop("itemDblClickCommand", "idc", "script"),
        Prop("itemDblClickCommand2", "dc2", "script"),
        Prop("expandCollapseCommand", "ecc", "script"),
        Prop("editLabelCommand", "elc", "script"),
        Prop("contextMenuCommand", "cmc", "script"),
        Prop("pressCommand", "pc", "tuple", E, multi=True, count=2),
        Prop("rightPressCommand", "rpc", "tuple", E, multi=True, count=2),
    ]

    def build(self, call):
        self.widget = QtWidgets.QTreeWidget()
        self.widget.setHeaderHidden(True)
        self.rows = {}
        self.presses, self.right_presses = {}, {}
        self.quiet = 0
        self.widget.itemSelectionChanged.connect(self._selection)
        self.widget.itemDoubleClicked.connect(self._double)
        self.widget.itemExpanded.connect(lambda i: self._fold(i, 1))
        self.widget.itemCollapsed.connect(lambda i: self._fold(i, 0))
        self.widget.itemChanged.connect(self._renamed)
        self.widget.setContextMenuPolicy(QtCore.Qt.CustomContextMenu)
        self.widget.customContextMenuRequested.connect(self._context)

    def put(self, name, value):
        self.quiet += 1
        try:
            super().put(name, value)
        finally:
            self.quiet -= 1

    def _id(self, row):
        return row.data(0, QtCore.Qt.UserRole)

    def _row(self, name):
        if name not in self.rows:
            raise RuntimeError(f"treeView: no item '{name}' in '{self.name}'.")
        return self.rows[name]

    def _selection(self):
        if self.quiet:
            return
        for row in self.widget.selectedItems():
            # A selectCommand that returns false refuses the selection.
            if self.script("selectCommand") and self.fire("selectCommand", self._id(row), 1) in (False, 0):
                self.quiet += 1
                row.setSelected(False)
                self.quiet -= 1
        self.fire("selectionChangedCommand")

    def _double(self, row, _):
        self.fire("itemDblClickCommand", self._id(row))
        self.fire("itemDblClickCommand2", self._id(row))
        if self.script("editLabelCommand"):
            self.widget.editItem(row, 0)

    def _fold(self, row, open_):
        if not self.quiet:
            self.fire("expandCollapseCommand", self._id(row), open_)

    def _renamed(self, row, column):
        if column or self.quiet or not self.script("editLabelCommand"):
            return
        self.quiet += 1
        old = row.data(0, QtCore.Qt.UserRole + 1)
        new = self.fire("editLabelCommand", self._id(row), row.text(0))
        row.setText(0, new if isinstance(new, str) and new else old)
        row.setData(0, QtCore.Qt.UserRole + 1, row.text(0))
        self.quiet -= 1

    def _context(self, at):
        row = self.widget.itemAt(at)
        self.fire("contextMenuCommand", self._id(row) if row is not None else "")

    def set_numberOfButtons(self, v):
        self.values["numberOfButtons"] = v
        self.widget.setColumnCount(1 + v)
        self.widget.header().setStretchLastSection(False)
        self.widget.header().setSectionResizeMode(0, QtWidgets.QHeaderView.Stretch)

    def set_allowMultiSelection(self, v):
        mode = QtWidgets.QAbstractItemView.ExtendedSelection if v else QtWidgets.QAbstractItemView.SingleSelection
        self.widget.setSelectionMode(mode)

    def set_addItem(self, values):
        for name, parent in values:
            row = QtWidgets.QTreeWidgetItem([str(name)])
            row.setData(0, QtCore.Qt.UserRole, str(name))
            row.setData(0, QtCore.Qt.UserRole + 1, str(name))
            row.setFlags(row.flags() | QtCore.Qt.ItemIsEditable)
            if parent:
                self._row(parent).addChild(row)
                self._row(parent).setExpanded(True)
            else:
                self.widget.addTopLevelItem(row)
            self.rows[str(name)] = row
            for n in range(1, self.values.get("numberOfButtons", 0) + 1):
                self._add_button(row, str(name), n)

    def _add_button(self, row, name, n):
        button = QtWidgets.QToolButton()
        button.setAutoRaise(True)
        button.clicked.connect(lambda *_: core.fire(self.presses.get(n), name, 1))
        button.setContextMenuPolicy(QtCore.Qt.CustomContextMenu)
        button.customContextMenuRequested.connect(lambda _: core.fire(self.right_presses.get(n), name, 1))
        self.widget.setItemWidget(row, n, button)

    def _commands(self, values, into):
        for n, command in values:
            into[int(n)] = Script(command)

    def set_pressCommand(self, values):
        self._commands(values, self.presses)

    def set_rightPressCommand(self, values):
        self._commands(values, self.right_presses)

    def set_removeAll(self, v):
        if v:
            self.widget.clear()
            self.rows.clear()

    def _drop(self, row):
        for n in range(row.childCount()):
            self._drop(row.child(n))
        self.rows.pop(self._id(row), None)

    def set_removeItem(self, values):
        for name in values:
            row = self._row(name)
            self._drop(row)
            parent = row.parent() or self.widget.invisibleRootItem()
            parent.removeChild(row)

    def set_displayLabel(self, values):
        for name, label in values:
            self._row(name).setText(0, str(label))
            self._row(name).setData(0, QtCore.Qt.UserRole + 1, str(label))

    def get_displayLabel(self):
        return [r.text(0) for r in self.rows.values()] or None

    def set_expandItem(self, values):
        for name, on in values:
            self._row(name).setExpanded(bool(on))

    def set_clearSelection(self, v):
        if v:
            self.widget.clearSelection()

    def set_selectItem(self, values):
        for name, on in values:
            self._row(name).setSelected(bool(on))

    def get_selectItem(self):
        return [n for n, r in self.rows.items() if r.isSelected()] or None

    def set_itemAnnotation(self, values):
        for name, text in values:
            self._row(name).setToolTip(0, str(text))

    def set_textColor(self, values):
        for name, r, g, b in values:
            self._row(name).setForeground(0, QtGui.QBrush(core.colour((r, g, b))))

    def set_image(self, values):
        for name, n, image in values:
            button = self.widget.itemWidget(self._row(name), int(n))
            picture = core.icon(str(image))
            if button is not None and picture:
                button.setIcon(picture)

    def set_font(self, values):
        for name, font in values:
            probe = QtWidgets.QLabel()
            core.set_font(probe, font)
            self._row(name).setFont(0, probe.font())

    def get_itemExists(self, name):
        return name in self.rows

    def get_itemParent(self, name):
        parent = self._row(name).parent()
        return self._id(parent) if parent is not None else ""

    def get_isItemExpanded(self, name):
        return self._row(name).isExpanded()

    def get_itemSelected(self, name):
        return self._row(name).isSelected()

    def get_children(self, name):
        top = self._row(name) if isinstance(name, str) and name else self.widget.invisibleRootItem()
        out = [name] if isinstance(name, str) and name else []

        def down(row):
            for n in range(row.childCount()):
                out.append(self._id(row.child(n)))
                down(row.child(n))

        down(top)
        return out or None

    def set_showItem(self, v):
        self.widget.scrollToItem(self._row(v))


# ------------------------------------------------------------------ icon controls

STYLES = {
    "iconOnly": QtCore.Qt.ToolButtonIconOnly,
    "textOnly": QtCore.Qt.ToolButtonTextOnly,
    "iconAndTextHorizontal": QtCore.Qt.ToolButtonTextBesideIcon,
    "iconAndTextVertical": QtCore.Qt.ToolButtonTextUnderIcon,
    "iconAndTextCentered": QtCore.Qt.ToolButtonTextUnderIcon,
}


class IconControl(Control):
    """A tool button with an image. An image that is not found shows the label, or the image's name, instead."""

    checkable = False
    props = [
        Prop("label", "l", "string"),
        Prop("font", "fn", "string"),
        Prop("image", "i", "string"),
        Prop("image1", "i1", "string"),
        Prop("selectionImage", "si", "string"),
        Prop("highlightImage", "hi", "string"),
        Prop("disabledImage", "di", "string"),
        Prop("style", "st", "string"),
        Prop("flat", "fla"),
        Prop("marginWidth", "mw", "int"),
        Prop("marginHeight", "mh", "int"),
        Prop("scaleIcon", "sic"),
        Prop("imageOverlayLabel", "iol", "string"),
        Prop("overlayLabelColor", "olc", "vec3"),
        Prop("overlayLabelBackColor", "olb", "tuple", count=4),
        Prop("ltVersion", "lt", "string", keep=True),
    ]

    def build(self, call):
        self.widget = OverlayButton()
        self.widget.setAutoRaise(True)
        self.widget.setCheckable(self.checkable)
        self.widget.setToolButtonStyle(STYLES["iconOnly"])
        self.widget.clicked.connect(lambda *_: self.clicked())

    def clicked(self):
        pass

    def set_label(self, v):
        self.values["label"] = v
        self._face()

    def get_label(self):
        return self.values.get("label", "")

    def set_font(self, v):
        core.set_font(self.widget, v)
        self.values["font"] = v

    def get_font(self):
        return self.values.get("font", "plainLabelFont")

    def _face(self):
        image = self.values.get("image")
        picture = QtGui.QIcon()
        for name, mode, state in (
            (image, QtGui.QIcon.Normal, QtGui.QIcon.Off),
            (self.values.get("selectionImage"), QtGui.QIcon.Normal, QtGui.QIcon.On),
            (self.values.get("highlightImage"), QtGui.QIcon.Active, QtGui.QIcon.Off),
            (self.values.get("disabledImage"), QtGui.QIcon.Disabled, QtGui.QIcon.Off),
        ):
            path = core.icon_path(name) if name else None
            if path:
                picture.addFile(path, QtCore.QSize(), mode, state)
        style = STYLES[self.values.get("style", "iconOnly")]
        text = self.values.get("label", "")
        if picture.isNull() and style == QtCore.Qt.ToolButtonIconOnly:
            style = QtCore.Qt.ToolButtonTextOnly
            text = text or core.short(image or "").rsplit("/", 1)[-1].rsplit(".", 1)[0] or self.name
        self.widget.setIcon(picture)
        if not picture.isNull():
            sizes = picture.availableSizes()
            if sizes:
                self.widget.setIconSize(self._icon_size(sizes[0]))
        self.widget.setToolButtonStyle(style)
        self.widget.setText(text)
        core.relayout(self.widget)

    def _icon_size(self, size):
        if self.values.get("scaleIcon"):
            w, h = self.values.get("width"), self.values.get("height")
            if w or h:
                return size.scaled(w or size.width(), h or size.height(), QtCore.Qt.KeepAspectRatio)
        return size

    def finish(self):
        self._face()
        super().finish()

    def set_image(self, v):
        self.values["image"] = v
        self._face()

    def get_image(self):
        return self.values.get("image", "")

    set_image1 = set_image
    get_image1 = get_image

    def set_selectionImage(self, v):
        self.values["selectionImage"] = v
        self._face()

    def set_highlightImage(self, v):
        self.values["highlightImage"] = v
        self._face()

    def set_disabledImage(self, v):
        self.values["disabledImage"] = v
        self._face()

    def set_style(self, v):
        if v not in STYLES:
            raise RuntimeError(f"Invalid style '{v}'.")
        self.values["style"] = v
        self._face()

    def get_style(self):
        return self.values.get("style", "iconOnly")

    def set_flat(self, v):
        self.widget.setAutoRaise(v)

    def get_flat(self):
        return self.widget.autoRaise()

    def _margins(self):
        self.widget.margin = QtCore.QSize(2 * self.values.get("marginWidth", 0), 2 * self.values.get("marginHeight", 0))
        core.relayout(self.widget)

    def set_marginWidth(self, v):
        self.values["marginWidth"] = v
        self._margins()

    def set_marginHeight(self, v):
        self.values["marginHeight"] = v
        self._margins()

    def set_scaleIcon(self, v):
        self.values["scaleIcon"] = v
        self._face()

    def set_imageOverlayLabel(self, v):
        self.widget.overlay = v
        self.widget.update()

    def get_imageOverlayLabel(self):
        return self.widget.overlay

    def set_overlayLabelColor(self, v):
        self.values["overlayLabelColor"] = list(v)
        self.widget.overlay_text = core.colour(v)

    def set_overlayLabelBackColor(self, v):
        self.values["overlayLabelBackColor"] = list(v)
        back = core.colour(v[:3])
        back.setAlphaF(float(v[3]))
        self.widget.overlay_back = back


class OverlayButton(QtWidgets.QToolButton):
    """A tool button that can print a short label over the bottom of its icon."""

    def __init__(self):
        super().__init__()
        self.overlay = ""
        self.overlay_text = QtGui.QColor(230, 230, 230)
        self.overlay_back = QtGui.QColor(0, 0, 0, 128)
        self.margin = QtCore.QSize()

    def sizeHint(self):
        return super().sizeHint() + self.margin

    def paintEvent(self, event):
        super().paintEvent(event)
        if not self.overlay:
            return
        painter = QtGui.QPainter(self)
        font = painter.font()
        font.setPixelSize(9)
        painter.setFont(font)
        box = QtCore.QRect(0, self.height() - 12, self.width(), 11)
        wide = min(painter.fontMetrics().horizontalAdvance(self.overlay) + 4, self.width())
        painter.fillRect(QtCore.QRect((self.width() - wide) // 2, box.y(), wide, box.height()), self.overlay_back)
        painter.setPen(self.overlay_text)
        painter.drawText(box, QtCore.Qt.AlignCenter, self.overlay)
        painter.end()


@ui("iconTextButton")
class IconTextButton(IconControl):
    props = [
        Prop("command", "c", "script"),
        Prop("doubleClickCommand", "dcc", "script"),
        Prop("commandRepeatable", "rpt", keep=True, default=False),
        Prop("enableKeyboardFocus", "ekf"),
        Prop("sourceType", "stp", "string"),
        Prop("align", "al", "string", keep=True, default="center"),
    ]

    def build(self, call):
        super().build(call)
        self.widget.installEventFilter(_DoubleClick(self))

    set_enableKeyboardFocus = Button.set_enableKeyboardFocus

    def set_sourceType(self, v):
        self.values["sourceType"] = v

    def get_sourceType(self):
        command = self.values.get("command")
        return self.values.get("sourceType") or (command.language if command else "mel")

    def _script(self, name):
        script = self.values.get(name)
        if script and not callable(script.source) and self.values.get("sourceType") in ("mel", "python"):
            return Script(script.source, self.values["sourceType"])
        return script

    def clicked(self):
        core.fire(self._script("command"))


class _DoubleClick(QtCore.QObject):
    def __init__(self, item):
        super().__init__(item.widget)
        self._item = item

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.MouseButtonDblClick and self._item.script("doubleClickCommand"):
            core.fire(self._item._script("doubleClickCommand"))
            return True
        return False


@ui("symbolButton")
class SymbolButton(IconControl):
    props = [Prop("command", "c", "script"), Prop("commandRepeatable", "cr", keep=True, default=False)]

    def clicked(self):
        self.fire("command", False)


class CheckIcon(IconControl):
    checkable = True
    props = [
        Prop("value", "v"),
        Prop("changeCommand", "cc", "script"),
        Prop("onCommand", "onc", "script"),
        Prop("offCommand", "ofc", "script"),
    ]

    def clicked(self):
        on = self.widget.isChecked()
        self.fire("changeCommand", on)
        self.fire("onCommand" if on else "offCommand", on)

    def set_value(self, v):
        self.widget.setChecked(v)

    def get_value(self):
        return self.widget.isChecked()


@ui("iconTextCheckBox")
class IconTextCheckBox(CheckIcon):
    pass


@ui("symbolCheckBox")
class SymbolCheckBox(CheckIcon):
    props = [
        Prop("onImage", "oni", "string"),
        Prop("offImage", "ofi", "string"),
    ]

    def set_onImage(self, v):
        self.put("selectionImage", v)
        if not self.values.get("image"):
            self.put("image", v)

    def get_onImage(self):
        return self.values.get("selectionImage", "")

    def set_offImage(self, v):
        self.put("image", v)

    def get_offImage(self):
        return self.values.get("image", "")


@ui("iconTextRadioButton")
class IconTextRadioButton(IconControl):
    checkable = True
    props = [
        Prop("collection", "cl", "string", CE),
        Prop("select", "sl"),
        Prop("onCommand", "onc", "script"),
        Prop("offCommand", "ofc", "script"),
        Prop("changeCommand", "cc", "script"),
    ]
    collections = IconTextRadioCollection
    join = RadioBase.join
    _toggled = RadioBase._toggled
    set_collection = RadioBase.set_collection
    set_select = RadioBase.set_select
    get_select = RadioBase.get_select

    def build(self, call):
        super().build(call)
        self.join(call)


@ui("iconTextStaticLabel")
class IconTextStaticLabel(IconControl):
    def build(self, call):
        super().build(call)
        self.widget.setAttribute(QtCore.Qt.WA_TransparentForMouseEvents, True)


@ui("image")
class Image(Control):
    props = [Prop("image", "i", "string"), Prop("scaleIcon", "sic")]

    def build(self, call):
        self.widget = QtWidgets.QLabel()

    def set_image(self, v):
        self.values["image"] = v
        path = core.icon_path(v)
        if path:
            self.widget.setPixmap(QtGui.QPixmap(path))
        else:
            self.widget.setText(core.short(v).rsplit("/", 1)[-1])
        core.relayout(self.widget)

    def get_image(self):
        return self.values.get("image", "")

    def set_scaleIcon(self, v):
        self.widget.setScaledContents(v)


@ui("picture")
class Picture(Image):
    pass


@ui("canvas")
class Canvas(Control):
    props = [
        Prop("rgbValue", "rgb", "vec3"),
        Prop("hsvValue", "hsv", "vec3"),
        Prop("pressCommand", "pc", "script"),
    ]

    def build(self, call):
        self.widget = Swatch(lambda: self.fire("pressCommand"))
        core.size(self.widget, 35, 20)

    def set_rgbValue(self, v):
        self.widget.set_rgb(v)

    def get_rgbValue(self):
        return list(self.widget.rgb)

    def set_hsvValue(self, v):
        self.widget.set_rgb(hsv_to_rgb(v))

    def get_hsvValue(self):
        return rgb_to_hsv(self.widget.rgb)


def hsv_to_rgb(v):
    import colorsys

    return colorsys.hsv_to_rgb((float(v[0]) % 360.0) / 360.0, float(v[1]), float(v[2]))


def rgb_to_hsv(rgb):
    import colorsys

    h, s, v = colorsys.rgb_to_hsv(*rgb)
    return [h * 360.0, s, v]


class Swatch(QtWidgets.QFrame):
    def __init__(self, pressed):
        super().__init__()
        self._pressed = pressed
        self.rgb = (0.0, 0.0, 0.0)
        self.setFrameShape(QtWidgets.QFrame.StyledPanel)

    def set_rgb(self, rgb):
        self.rgb = tuple(float(c) for c in rgb)
        self.update()

    def sizeHint(self):
        return QtCore.QSize(35, 18)

    def paintEvent(self, event):
        painter = QtGui.QPainter(self)
        painter.fillRect(self.rect(), core.colour(self.rgb))
        painter.end()

    def mousePressEvent(self, event):
        if event.button() == QtCore.Qt.LeftButton:
            self._pressed()
        else:
            super().mousePressEvent(event)


# ------------------------------------------------------------------ progress


@ui("progressBar")
class ProgressBar(Control):
    props = [
        Prop("minValue", "min", "int"),
        Prop("maxValue", "max", "int"),
        Prop("beginProgress", "bp", modes=CE),
        Prop("isInterruptable", "ii"),
        Prop("status", "st", "string"),
        Prop("progress", "pr", "int"),
        Prop("step", "s", "int", CE),
        Prop("endProgress", "ep", modes=CE),
        Prop("isCancelled", "ic", modes=Q),
        Prop("isMainProgressBar", "imp", modes=CQ),
    ]

    def build(self, call):
        self.widget = QtWidgets.QProgressBar()
        self.widget.setRange(0, 100)
        self.widget.setValue(0)
        self.widget.setTextVisible(False)
        self.scope = None

    def set_minValue(self, v):
        self.widget.setMinimum(v)

    def get_minValue(self):
        return self.widget.minimum()

    def set_maxValue(self, v):
        self.widget.setMaximum(v)

    def get_maxValue(self):
        return self.widget.maximum()

    def set_isInterruptable(self, v):
        self.values["isInterruptable"] = v

    def set_beginProgress(self, v):
        if v:
            self.widget.setValue(self.widget.minimum())

    def set_endProgress(self, v):
        if v:
            self.widget.reset()

    def set_status(self, v):
        self.values["status"] = v
        self.widget.setTextVisible(bool(v))
        self.widget.setFormat(v)

    def set_progress(self, v):
        self.widget.setValue(v)
        self.widget.repaint()

    def get_progress(self):
        return max(self.widget.value(), self.widget.minimum())

    def set_step(self, v):
        self.set_progress(min(self.get_progress() + v, self.widget.maximum()))

    def get_isCancelled(self):
        return False

    def set_isMainProgressBar(self, v):
        if v:
            raise core.unsupported_flag("progressBar", "isMainProgressBar")

    def get_isMainProgressBar(self):
        return False


class MainProgressBar(ProgressBar):
    """Maya's main progress bar, shown as Lila's own progress while it runs."""

    type = "progressBar"

    def __init__(self, name, parent):
        super().__init__(name, parent)
        self.state = {"min": 0, "max": 100, "value": 0, "status": "", "cancel": False}
        self.scope = None
        self.was_cancelled = False

    def set_minValue(self, v):
        self.state["min"] = v

    def get_minValue(self):
        return self.state["min"]

    def set_maxValue(self, v):
        self.state["max"] = v

    def get_maxValue(self):
        return self.state["max"]

    def set_isInterruptable(self, v):
        self.state["cancel"] = v

    def get_isInterruptable(self):
        return self.state["cancel"]

    def put(self, name, value):
        # Lila's progress is opened with its total and cancel state, so begin waits for the flags given with it.
        if name == "beginProgress":
            self.begin = value
            return
        super().put(name, value)

    begin = False

    def settle(self):
        if self.begin:
            self.begin = False
            self.close()
            self.state["value"] = self.state["min"]
            self.was_cancelled = False
            kind = getattr(_lila, "Progress", None)
            if kind is not None:
                title = self.state["status"] or "Progress"
                self.scope = kind(title, total=float(max(self.state["max"] - self.state["min"], 1)), cancellable=self.state["cancel"])
                self.scope.__enter__()

    def close(self):
        if self.scope is not None:
            self.was_cancelled = self.scope.cancelled
            self.scope.__exit__(None, None, None)
            self.scope = None

    def set_endProgress(self, v):
        if v:
            self.close()

    def set_status(self, v):
        self.state["status"] = v
        if self.scope is not None:
            self.scope.set_status(v)

    def get_status(self):
        return self.state["status"]

    def set_progress(self, v):
        step = v - self.state["value"]
        self.state["value"] = v
        if self.scope is not None and step:
            self.scope.step(step)

    def get_progress(self):
        return self.state["value"]

    def set_step(self, v):
        self.set_progress(min(self.state["value"] + v, self.state["max"]))

    def get_isCancelled(self):
        return bool(self.scope.cancelled if self.scope is not None else self.was_cancelled)

    def get_isMainProgressBar(self):
        return True

    def delete(self):
        raise RuntimeError("the main progress bar cannot be deleted")


core.builtin("mainProgressBar", lambda: MainProgressBar("mainProgressBar", None))
_progress_window = MainProgressBar("progressWindow", None)
_open = False


@core.function(
    "progressWindow",
    core.Flag("title", "t", "string"),
    core.Flag("minValue", "min", "int"),
    core.Flag("maxValue", "max", "int"),
    core.Flag("isInterruptable", "ii"),
    core.Flag("status", "st", "string"),
    core.Flag("progress", "pr", "int"),
    core.Flag("step", "s", "int", CE),
    core.Flag("endProgress", "ep", modes=CE),
    core.Flag("isCancelled", "ic", modes=Q),
)
def progress_window(call):
    """One progress window at a time: created, stepped with edit, and closed with endProgress."""
    global _open
    item = _progress_window
    f = call.flags
    if call.query:
        for key in f:
            return item.values.get("title", "") if key == "title" else item.ask(key)
        return None
    if f.get("endProgress"):
        item.close()
        _open = False
        return None
    if call.mode == "create":
        if _open:
            raise RuntimeError("progressWindow: there is already a progress window")
        _open = True
        item.state.update({"min": 0, "max": 100, "value": 0, "status": f.get("title", ""), "cancel": False})
        item.begin = True
    for key in ("title", "minValue", "maxValue", "isInterruptable", "status"):
        if key in f:
            if key == "title":
                item.values["title"] = str(f[key])
            else:
                item.put(key, core.convert(call, ProgressBar._table[key], f[key]))
    item.settle()
    for key in ("progress", "step"):
        if key in f:
            item.put(key, int(f[key]))
    return None
