"""The Grp controls: a label and its fields, checks, radios, slider or menu in one row."""

from PySide6 import QtCore, QtWidgets

from . import controls, core, form, layouts
from .core import A, C, CE, CQ, E, Q, QE, Control, Prop, ui
from .layouts import RowFlags, row_props

LABEL_WIDTH = 140

# A Grp is a row layout to the commands that ask: layout, findLayout, lsUI.
layouts.AnyLayout.holds = classmethod(lambda cls, item: item.kind == "layout" or isinstance(item, Grp))


class Grp(RowFlags, Control):
    """A row whose first column is the label, when there is one. Column flags count it."""

    props = [Prop("label", "l", "string")] + row_props() + [Prop("childArray", "ca", modes=Q), Prop("numberOfChildren", "nch", modes=Q)]

    def build(self, call):
        self.widget = form.Holder()
        self.row = form.Row(self.widget)
        self.row.spacing = 2
        self.row.default_attach = "both"
        self.tag = None
        self.cells = []
        if "label" in call.flags:
            self.tag = QtWidgets.QLabel()
            self.tag.setAlignment(QtCore.Qt.AlignRight | QtCore.Qt.AlignVCenter)
            self.row.addWidget(self.tag)
            self.row.widths[1] = LABEL_WIDTH
        self.fill(call)

    def fill(self, call):
        pass

    def add(self, widget):
        self.row.addWidget(widget)
        self.cells.append(widget)
        return widget

    def set_label(self, v):
        if self.tag is None:
            raise core.unsupported_flag(self.type, "label' on a control made without one, '" + self.name)
        self.tag.setText(v)

    def get_label(self):
        return self.tag.text() if self.tag is not None else ""

    def get_childArray(self):
        out = []
        for n in range(self.row.count()):
            cell = self.row.itemAt(n).widget()
            if not cell.objectName():
                cell.setObjectName(f"{self.name}_cell{n + 1}")
            out.append(cell.objectName())
        return out

    def get_numberOfChildren(self):
        return self.row.count()

    def realign(self):
        for n in range(self.row.count()):
            where = self.alignment(n + 1)
            w = self.row.itemAt(n).widget()
            if where and hasattr(w, "setAlignment"):
                w.setAlignment(form.ALIGN[where] | QtCore.Qt.AlignVCenter)

    @property
    def shift(self):
        return 1 if self.tag is not None else 0

    def finish(self):
        super().finish()
        fields = self.row.count() - self.shift
        # The last column of a lone field takes what width the control has.
        if not self.row.adjustable and fields == 1 and "width" in self.values and self.row.count() not in self.row.widths:
            self.row.adjustable = self.row.count()


def indexed(cls, name, short, kind, count, put, get, modes=A):
    """Adds name1..nameN to a class: put(self, index, value) and get(self, index)."""
    props = list(cls.__dict__.get("props", []))
    for n in range(1, count + 1):
        props.append(Prop(f"{name}{n}", f"{short}{n}", kind, modes))
        setattr(cls, f"set_{name}{n}", lambda self, v, i=n - 1: put(self, i, v))
        if get is not None:
            setattr(cls, f"get_{name}{n}", lambda self, i=n - 1: get(self, i))
    cls.props = props


def enable_cell(self, i, v):
    self.cells[self._at(i)].setEnabled(v)


def enabled_cell(self, i):
    return self.cells[self._at(i)].isEnabled()


class Multi(Grp):
    """A Grp of several same cells."""

    def _at(self, i):
        if not 0 <= i < len(self.cells):
            raise RuntimeError(f"{self.type}: '{self.name}' has no cell {i + 1}.")
        return i


# ------------------------------------------------------------------ text


class LineCell(controls.TextField):
    """A field inside a Grp: its callbacks are the Grp's."""

    def __init__(self, owner):
        super().__init__(owner.name, None)
        self.owner = owner

    def fire(self, name, *args, undo=True):
        self.owner.cell_fired(name, *args)


class TextFlags:
    """textField's flags, carried by the groups around one."""

    props = [
        Prop("editable", "ed"),
        Prop("font", "fn", "string"),
        Prop("maxLength", "mxl", "int", CE),
        Prop("placeholderText", "pht", "string"),
        Prop("insertionPosition", "ip", "int"),
        Prop("insertText", "it", "string", CE),
        Prop("text", "tx", "string"),
        Prop("fileName", "fi", "string", CE),
        Prop("changeCommand", "cc", "script"),
        Prop("enterCommand", "ec", "script"),
        Prop("receiveFocusCommand", "rfc", "script"),
        Prop("textChangedCommand", "tcc", "script"),
        Prop("forceChangeCommand", "fcc", keep=True, default=False),
    ]

    def make_text(self):
        self.field = LineCell(self)
        self.field.build(None)
        return self.add(self.field.widget)

    def cell_fired(self, name, *args):
        self.fire(name, *args)


def _forward(cls, target, *names):
    for name in names:
        source = getattr(controls.TextField if target == "field" else controls.NumberField, "set_" + name, None)
        if source is not None:
            setattr(cls, "set_" + name, lambda self, v, n=name: getattr(getattr(self, target), "set_" + n)(v))
            if hasattr(controls.TextField if target == "field" else controls.NumberField, "get_" + name):
                setattr(cls, "get_" + name, lambda self, n=name: getattr(getattr(self, target), "get_" + n)())


_forward(TextFlags, "field", "editable", "font", "maxLength", "placeholderText", "insertText", "insertionPosition", "text", "fileName")


@ui("textFieldGrp")
class TextFieldGrp(TextFlags, Grp):
    def fill(self, call):
        self.make_text()
        self.field.widget.setMinimumWidth(40)


class ButtonFlags:
    props = [
        Prop("buttonLabel", "bl", "string"),
        Prop("buttonCommand", "bc", "script"),
        Prop("enableButton", "eb"),
    ]

    def make_button(self):
        self.push = QtWidgets.QPushButton()
        self.push.setAutoDefault(False)
        self.push.clicked.connect(lambda *_: self.fire("buttonCommand"))
        return self.add(self.push)

    def set_buttonLabel(self, v):
        self.push.setText(v)

    def get_buttonLabel(self):
        return self.push.text()

    def set_enableButton(self, v):
        self.push.setEnabled(v)

    def get_enableButton(self):
        return self.push.isEnabled()


@ui("textFieldButtonGrp")
class TextFieldButtonGrp(ButtonFlags, TextFieldGrp):
    def fill(self, call):
        super().fill(call)
        self.make_button()


# ------------------------------------------------------------------ numbers


class NumberCell(controls.NumberField):
    def __init__(self, owner, index, integer):
        super().__init__(owner.name, None)
        self.owner, self.index, self.integer = owner, index, integer

    def digits(self):
        return self.owner.values.get("precision", 3)

    def fire(self, name, *args, undo=True):
        self.owner.number_fired(name, self.index)


class NumberGrp(Multi):
    integer = False
    props = [
        Prop("extraLabel", "el", "string"),
        Prop("changeCommand", "cc", "script"),
        Prop("dragCommand", "dc", "script"),
        Prop("enterCommand", "ec", "script"),
    ]

    def fill(self, call):
        self.numbers = []
        for n in range(call.flags.get("numberOfFields", 1)):
            cell = NumberCell(self, n, self.integer)
            cell.build(None)
            cell.widget.setMinimumWidth(40)
            self.numbers.append(cell)
            self.add(cell.widget)
            self.row.widths[n + 1 + self.shift] = 70
        self.extra = QtWidgets.QLabel()
        self.row.addWidget(self.extra)

    def number_fired(self, name, index):
        self.fire(name, *[c.number for c in self.numbers])

    def set_numberOfFields(self, v):
        pass

    def get_numberOfFields(self):
        return len(self.numbers)

    def set_extraLabel(self, v):
        self.extra.setText(v)

    def get_extraLabel(self):
        return self.extra.text()

    def set_value(self, v):
        for cell, number in zip(self.numbers, v):
            cell.set_value(number)

    def get_value(self):
        # Always four numbers, whatever the fields.
        return ([c.number for c in self.numbers] + [0, 0, 0, 0])[:4]

    def put_value(self, i, v):
        self.numbers[self._at(i)].set_value(v)

    def ask_value(self, i):
        return self.numbers[self._at(i)].number


def number_grp(cls, kind):
    cls.props = list(cls.__dict__.get("props", [])) + [Prop("numberOfFields", "nf", "int", CQ), Prop("value", "v", "any")]
    indexed(cls, "value", "v", kind, 4, NumberGrp.put_value, NumberGrp.ask_value)
    indexed(cls, "enable", "en", "bool", 4, enable_cell, enabled_cell)
    return cls


@ui("intFieldGrp")
@lambda cls: number_grp(cls, "int")
class IntFieldGrp(NumberGrp):
    integer = True


@ui("floatFieldGrp")
@lambda cls: number_grp(cls, "float")
class FloatFieldGrp(NumberGrp):
    props = [Prop("precision", "pre", "int"), Prop("showTrailingZeros", "tze"), Prop("step", "s", "float")]

    def set_precision(self, v):
        self.values["precision"] = v
        for c in self.numbers:
            c._shown()

    def get_precision(self):
        return self.values.get("precision", 3)

    def set_showTrailingZeros(self, v):
        for c in self.numbers:
            c.set_showTrailingZeros(v)

    def set_step(self, v):
        for c in self.numbers:
            c.set_step(v)


# ------------------------------------------------------------------ sliders


class SliderCell(controls.Slider):
    def __init__(self, owner, integer):
        super().__init__(owner.name, None)
        self.owner, self.integer = owner, integer

    def fire(self, name, *args, undo=True):
        self.owner.slider_moved(name)


class SliderGrp(Grp):
    """A label, an optional field and a slider that follow each other. The field may reach past the slider's range."""

    integer = False
    props = [
        Prop("field", "f", modes=CQ),
        Prop("extraLabel", "el", "string"),
        Prop("changeCommand", "cc", "script"),
        Prop("dragCommand", "dc", "script"),
        Prop("enableKeyboardFocus", "ekf"),
    ]

    def fill(self, call):
        self.number = None
        self.slider = SliderCell(self, self.integer)
        self.value = 0 if self.integer else 0.0
        self.has_field = bool(call.flags.get("field"))
        self.number = NumberCell(self, 0, self.integer)
        self.number.build(None)
        if self.has_field:
            self.number.widget.setMinimumWidth(40)
            self.add(self.number.widget)
            self.row.widths[1 + self.shift] = 60
        self.slider.build(None)
        self.add(self.slider.slider)
        self.slider.slider.setMinimumWidth(80)
        self.row.adjustable = self.row.count()
        self.extra = QtWidgets.QLabel()
        self.field_low = self.field_high = None
        self.after_slider(call)

    def after_slider(self, call):
        if "extraLabel" in call.flags:
            self.row.addWidget(self.extra)

    def slider_moved(self, name):
        self.value = self.slider.number
        self.number.number = self.value
        self.number._shown()
        self.fire(name, self.value, undo=name != "dragCommand")

    def number_fired(self, name, index):
        self.value = self.number.number
        self.slider.set_value(self.value)
        self.fire(name, self.value)

    def _limits(self):
        low = self.field_low if self.field_low is not None else self.slider.low
        high = self.field_high if self.field_high is not None else self.slider.high
        self.number.low, self.number.high = min(low, self.slider.low), max(high, self.slider.high)
        if self.field_low is None and self.field_high is None:
            self.number.low, self.number.high = self.slider.low, self.slider.high
        self.set_value(self.value)

    def set_field(self, v):
        pass

    def get_field(self):
        return self.has_field

    def set_minValue(self, v):
        self.slider.set_minValue(v)
        self._limits()

    def get_minValue(self):
        return self.slider.low

    def set_maxValue(self, v):
        self.slider.set_maxValue(v)
        self._limits()

    def get_maxValue(self):
        return self.slider.high

    def set_fieldMinValue(self, v):
        self.field_low = v
        self._limits()

    def get_fieldMinValue(self):
        return self.number.low if self.number.low is not None else self.slider.low

    def set_fieldMaxValue(self, v):
        self.field_high = v
        self._limits()

    def get_fieldMaxValue(self):
        return self.number.high if self.number.high is not None else self.slider.high

    def set_step(self, v):
        self.number.set_step(v)
        self.slider.set_step(v)

    def set_sliderStep(self, v):
        self.slider.set_step(v)

    def set_fieldStep(self, v):
        self.number.set_step(v)

    def set_value(self, v):
        low, high = self.get_fieldMinValue(), self.get_fieldMaxValue()
        v = min(max(v, low), high)
        self.value = int(v) if self.integer else float(v)
        self.number.number = self.value
        self.number._shown()
        self.slider.set_value(self.value)

    def get_value(self):
        return self.value

    def set_extraLabel(self, v):
        self.extra.setText(v)

    def get_extraLabel(self):
        return self.extra.text()

    def set_enableKeyboardFocus(self, v):
        self.number.set_enableKeyboardFocus(v)
        self.slider.slider.setFocusPolicy(QtCore.Qt.StrongFocus if v else QtCore.Qt.ClickFocus)


def slider_grp(cls, kind):
    cls.props = [
        Prop("minValue", "min", kind),
        Prop("maxValue", "max", kind),
        Prop("fieldMinValue", "fmn", kind),
        Prop("fieldMaxValue", "fmx", kind),
        Prop("step", "s", kind, CE),
        Prop("sliderStep", "ss", kind, CE),
        Prop("fieldStep", "fs", kind, CE),
        Prop("value", "v", kind),
    ] + list(cls.__dict__.get("props", []))
    return cls


@ui("intSliderGrp")
@lambda cls: slider_grp(cls, "int")
class IntSliderGrp(SliderGrp):
    integer = True


@ui("floatSliderGrp")
@lambda cls: slider_grp(cls, "float")
class FloatSliderGrp(SliderGrp):
    props = [Prop("precision", "pre", "int")]

    def set_precision(self, v):
        self.values["precision"] = v
        self.number._shown()

    def get_precision(self):
        return self.values.get("precision", 3)


class SymbolFlags:
    props = [
        Prop("image", "i", "string"),
        Prop("symbolButtonCommand", "sbc", "script"),
        Prop("symbolButtonDisplay", "sbd"),
    ]

    def make_symbol(self):
        self.symbol = QtWidgets.QToolButton()
        self.symbol.setAutoRaise(True)
        self.symbol.hide()
        self.symbol.clicked.connect(lambda *_: self.fire("symbolButtonCommand"))
        return self.add(self.symbol)

    def set_image(self, v):
        self.values["image"] = v
        picture = core.icon(v)
        if picture:
            self.symbol.setIcon(picture)
        else:
            self.symbol.setText(core.short(v))
        self.symbol.show()

    def get_image(self):
        return self.values.get("image", "")

    def set_symbolButtonDisplay(self, v):
        self.symbol.setVisible(v)

    def get_symbolButtonDisplay(self):
        return not self.symbol.isHidden()


class SliderButtons(SymbolFlags, ButtonFlags):
    def after_slider(self, call):
        self.make_button()
        self.make_symbol()


@ui("intSliderButtonGrp")
class IntSliderButtonGrp(SliderButtons, IntSliderGrp):
    props = []


@ui("floatSliderButtonGrp")
class FloatSliderButtonGrp(SliderButtons, FloatSliderGrp):
    props = []


# ------------------------------------------------------------------ checks and radios


def label_arrays():
    return [Prop("labelArray2", "la2", "tuple", CE, count=2), Prop("labelArray3", "la3", "tuple", CE, count=3),
            Prop("labelArray4", "la4", "tuple", CE, count=4)]


class ButtonsGrp(Multi):
    """Up to four checks or radios."""

    def make(self):
        raise NotImplementedError

    def fill_buttons(self, count):
        for n in range(count):
            b = self.make()
            b.toggled.connect(lambda on, i=n: self.toggled(i, on))
            self.add(b)
            if count > 1:
                self.row.widths[n + 1 + self.shift] = LABEL_WIDTH
        self.quiet = 0

    def toggled(self, i, on):
        if not self.quiet:
            self.report(i, on)

    def report(self, i, on):
        self.fire("changeCommand", on)
        self.fire(f"changeCommand{i + 1}", on)
        self.fire("onCommand" if on else "offCommand", on)
        self.fire(f"{'on' if on else 'off'}Command{i + 1}", on)

    def _labels(self, v):
        for b, text in zip(self.cells, v):
            b.setText(str(text))

    set_labelArray2 = set_labelArray3 = set_labelArray4 = _labels

    def put_label(self, i, v):
        self.cells[self._at(i)].setText(v)

    def ask_label(self, i):
        return self.cells[self._at(i)].text()

    def put_annotation(self, i, v):
        self.cells[self._at(i)].setToolTip(v)

    def ask_annotation(self, i):
        return self.cells[self._at(i)].toolTip()

    def set_vertical(self, v):
        if v:
            raise core.unsupported_flag(self.type, "vertical")

    def get_vertical(self):
        return False


def buttons_grp(cls):
    cls.props = list(cls.__dict__.get("props", [])) + label_arrays() + [Prop("vertical", "vr", modes=CQ)]
    indexed(cls, "label", "l", "string", 4, ButtonsGrp.put_label, ButtonsGrp.ask_label)
    indexed(cls, "annotation", "an", "string", 4, ButtonsGrp.put_annotation, ButtonsGrp.ask_annotation)
    indexed(cls, "enable", "en", "bool", 4, enable_cell, enabled_cell)
    cls.props += [Prop("changeCommand", "cc", "script"), Prop("onCommand", "onc", "script"), Prop("offCommand", "ofc", "script")]
    for n in range(1, 5):
        cls.props += [Prop(f"changeCommand{n}", f"cc{n}", "script"), Prop(f"onCommand{n}", f"on{n}", "script"),
                      Prop(f"offCommand{n}", f"of{n}", "script")]
    return cls


def put_check(self, i, v):
    self.quiet += 1
    self.cells[self._at(i)].setChecked(v)
    self.quiet -= 1


def ask_check(self, i):
    return self.cells[self._at(i)].isChecked()


@buttons_grp
class CheckBoxGrp(ButtonsGrp):
    props = [Prop("numberOfCheckBoxes", "ncb", "int", CQ), Prop("editable", "ed")]

    def fill(self, call):
        self.fill_buttons(call.flags.get("numberOfCheckBoxes", 1))

    def make(self):
        return QtWidgets.QCheckBox()

    def set_numberOfCheckBoxes(self, v):
        pass

    def get_numberOfCheckBoxes(self):
        return len(self.cells)

    def set_editable(self, v):
        for b in self.cells:
            b.setAttribute(QtCore.Qt.WA_TransparentForMouseEvents, not v)

    def get_editable(self):
        return not self.cells[0].testAttribute(QtCore.Qt.WA_TransparentForMouseEvents)

    def _values(self, v):
        for i, on in enumerate(v):
            put_check(self, i, bool(on))

    set_valueArray2 = set_valueArray3 = set_valueArray4 = _values

    def _ask_values(self):
        return [b.isChecked() for b in self.cells]

    get_valueArray2 = get_valueArray3 = get_valueArray4 = _ask_values


indexed(CheckBoxGrp, "value", "v", "bool", 4, put_check, ask_check)
CheckBoxGrp.props += [Prop(f"valueArray{n}", f"va{n}", "tuple", count=n) for n in (2, 3, 4)]
ui("checkBoxGrp")(CheckBoxGrp)


@buttons_grp
class RadioButtonGrp(ButtonsGrp):
    props = [
        Prop("numberOfRadioButtons", "nrb", "int", CQ),
        Prop("shareCollection", "scl", "string", C),
        Prop("select", "sl", "int"),
        Prop("editable", "ed"),
    ]

    def fill(self, call):
        self.group = QtWidgets.QButtonGroup()
        self.members = [self]
        share = call.flags.get("shareCollection")
        if share:
            other = core.resolve(share)
            if not hasattr(other, "members"):
                raise RuntimeError(f"{self.type}: '{share}' is not a radio button group")
            self.group, self.members = other.group, other.members
            self.members.append(self)
        self.fill_buttons(call.flags.get("numberOfRadioButtons", 1))

    def make(self):
        b = QtWidgets.QRadioButton()
        self.group.addButton(b)
        return b

    def set_numberOfRadioButtons(self, v):
        pass

    def get_numberOfRadioButtons(self):
        return len(self.cells)

    def set_shareCollection(self, v):
        pass

    set_editable = CheckBoxGrp.set_editable
    get_editable = CheckBoxGrp.get_editable

    def set_select(self, v):
        mates = [m for m in self.members if not m.dead]
        for m in mates:
            m.quiet += 1
        if v > 0:
            self.cells[self._at(v - 1)].setChecked(True)
        else:
            self.group.setExclusive(False)
            for b in self.cells:
                b.setChecked(False)
            self.group.setExclusive(True)
        for m in mates:
            m.quiet -= 1

    def get_select(self):
        return next((n for n, b in enumerate(self.cells, 1) if b.isChecked()), 0)

    def put_data(self, i, v):
        self.values.setdefault("data", {})[i] = v

    def ask_data(self, i):
        return self.values.get("data", {}).get(i, 0)


indexed(RadioButtonGrp, "data", "da", "int", 4, RadioButtonGrp.put_data, RadioButtonGrp.ask_data)
ui("radioButtonGrp")(RadioButtonGrp)


# ------------------------------------------------------------------ option menu and colour


class OptionMenuPart(controls.OptionMenuBase):
    """The menu inside an optionMenuGrp, which tools name as <grp>|OptionMenu to add items."""

    type = "optionMenu"
    kind = "menu"

    def __init__(self, owner):
        super().__init__("OptionMenu", owner)
        self.owner = owner

    def fire(self, name, *args, undo=True):
        self.owner.fire(name, *args, undo=undo)

    def adopt(self, child):
        pass


class OptionMenuGrp(Grp):
    props = [p for p in controls.OptionMenuBase.props if p.name != "label"]

    def fill(self, call):
        self.part = OptionMenuPart(self)
        self.part.widget = self.part.make_combo()
        self.part.widget.setObjectName("OptionMenu")
        self.children.append(self.part)
        self.add(self.part.widget)

    def enter(self):
        core.set_menu(self.part)

    def adopt(self, child):
        if child.kind not in ("menuItem", "menu"):
            super().adopt(child)


for _p in OptionMenuGrp.props:
    for _how in ("set_", "get_"):
        if hasattr(controls.OptionMenuBase, _how + _p.name):
            if _how == "set_":
                setattr(OptionMenuGrp, "set_" + _p.name, lambda self, v, n=_p.name: getattr(self.part, "set_" + n)(v))
            else:
                setattr(OptionMenuGrp, "get_" + _p.name, lambda self, n=_p.name: getattr(self.part, "get_" + n)())
ui("optionMenuGrp")(OptionMenuGrp)
controls.OptionMenu.holds = classmethod(lambda cls, item: isinstance(item, (controls.OptionMenu, OptionMenuPart)))
OptionMenuPart._order, OptionMenuPart._table = controls.OptionMenu._order, controls.OptionMenu._table


def pick_colour(rgb, parent):
    """The colour dialog: the colour picked, or None."""
    if not core.interactive():
        return None
    color = QtWidgets.QColorDialog.getColor(core.colour(rgb), parent)
    return (color.redF(), color.greenF(), color.blueF()) if color.isValid() else None


@ui("colorSliderGrp")
class ColorSliderGrp(Grp):
    """A colour and a slider for its value."""

    props = [
        Prop("hsvValue", "hsv", "vec3"),
        Prop("rgbValue", "rgb", "vec3"),
        Prop("validColor", "vc", keep=True, default=True),
        Prop("forceDragRefresh", "fdr", keep=True),
        Prop("changeCommand", "cc", "script"),
        Prop("dragCommand", "dc", "script"),
    ]
    integer = False

    def fill(self, call):
        self.swatch = controls.Swatch(self._pick)
        self.add(self.swatch)
        self.row.widths[1 + self.shift] = 60
        self.slider = SliderCell(self, False)
        self.slider.build(None)
        self.slider.low, self.slider.high = 0.0, 1.0
        self.slider._range()
        self.slider.slider.setMinimumWidth(80)
        self.add(self.slider.slider)
        self.row.adjustable = self.row.count()

    def _pick(self):
        rgb = pick_colour(self.swatch.rgb, self.widget)
        if rgb:
            self.set_rgbValue(rgb)
            self.fire("changeCommand")

    def slider_moved(self, name):
        h, s, _ = controls.rgb_to_hsv(self.swatch.rgb)
        self.swatch.set_rgb(controls.hsv_to_rgb((h, s, self.slider.number)))
        self.fire(name, undo=name != "dragCommand")

    def set_rgbValue(self, v):
        self.swatch.set_rgb(v)
        self.slider.set_value(max(self.swatch.rgb))

    def get_rgbValue(self):
        return list(self.swatch.rgb)

    def set_hsvValue(self, v):
        self.set_rgbValue(controls.hsv_to_rgb(v))

    def get_hsvValue(self):
        return controls.rgb_to_hsv(self.swatch.rgb)


@ui("colorSliderButtonGrp")
class ColorSliderButtonGrp(SymbolFlags, ButtonFlags, ColorSliderGrp):
    props = []

    def fill(self, call):
        super().fill(call)
        self.make_button()
        self.make_symbol()
