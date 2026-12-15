"""Windows and layouts."""

import maya
from PySide6 import QtCore, QtGui, QtWidgets
from shiboken6 import isValid

from . import core, form
from .core import A, C, CE, CQ, E, Q, QE, Control, Item, Prop, ui

ATTACH = ("left", "right", "both", "none")


def attach_name(value, command="columnLayout"):
    if value not in ATTACH:
        raise RuntimeError(f"Invalid attachment '{value}'.")
    return None if value == "none" else value


class Layout(Control):
    """Base of the layouts: a holder widget whose Qt layout places the children."""

    kind = "layout"
    qt_layout = form.Fill
    props = [
        Prop("childArray", "ca", modes=Q),
        Prop("numberOfChildren", "nch", modes=Q),
    ]

    def build(self, call):
        self.widget = form.Holder()
        self.layout = self.qt_layout(self.widget)

    def adopt(self, child):
        if child.type == "popupMenu" or child.widget is None:
            return
        if child.kind in ("menu", "menuItem", "collection"):
            return super().adopt(child)
        form.add(self.layout, child.widget)
        align = getattr(self, "align_child", None)
        if align:
            align(child, len(self.managed()))

    def release(self, child):
        if child.widget is not None and isinstance(child.widget, QtWidgets.QWidget):
            form.remove(self.layout, child.widget)

    def managed(self):
        """The children that are widgets in the layout."""
        return [c for c in self.children if c.kind in ("control", "layout")]

    def get_childArray(self):
        return [c.name for c in self.managed()] or None

    def get_numberOfChildren(self):
        return len(self.managed())

    def enter(self):
        core.set_current(self)

    def changed(self):
        self.layout.invalidate()
        core.relayout(self.widget)


class TextAlign:
    """Column alignment flags place the text inside a control, not the control."""

    def align_child(self, child, index):
        where = self.alignment(index)
        if where and "align" not in child.values:
            if isinstance(child.widget, QtWidgets.QLabel):
                child.widget.setAlignment(form.ALIGN[where] | QtCore.Qt.AlignVCenter)

    def alignment(self, index):
        return None

    def realign(self):
        for n, child in enumerate(self.managed(), 1):
            self.align_child(child, n)


def check_align(value):
    if value not in form.ALIGN:
        raise RuntimeError(f"Invalid alignment '{value}'.")
    return value


@ui("columnLayout")
class ColumnLayout(TextAlign, Layout):
    qt_layout = form.Column
    props = [
        Prop("adjustableColumn", "adj"),
        Prop("columnAttach", "cat", "tuple", count=2),
        Prop("columnAlign", "cal", "string"),
        Prop("columnOffset", "co", "tuple", count=2),
        Prop("columnWidth", "cw", "int"),
        Prop("rowSpacing", "rs", "int"),
        Prop("margins", "mar", "int"),
    ]

    def set_adjustableColumn(self, v):
        self.layout.adjustable = v
        self.changed()

    def get_adjustableColumn(self):
        return self.layout.adjustable

    def set_columnAttach(self, v):
        self.layout.attach, self.layout.offset = attach_name(v[0]), int(v[1])
        self.changed()

    def get_columnAttach(self):
        return [self.layout.attach or "none", self.layout.offset]

    def set_columnAlign(self, v):
        self.values["columnAlign"] = check_align(v)
        self.realign()

    def get_columnAlign(self):
        return self.values.get("columnAlign", "left")

    def alignment(self, index):
        return self.values.get("columnAlign")

    def set_columnOffset(self, v):
        self.layout.offset = int(v[1])
        if v[0] != "none" and self.layout.attach is None:
            self.layout.attach = attach_name(v[0])
        self.changed()

    def get_columnOffset(self):
        return [self.layout.attach or "none", self.layout.offset]

    def set_columnWidth(self, v):
        self.layout.column_width = v
        self.changed()

    def get_columnWidth(self):
        return self.layout.column_width or self.layout.measure()[0]

    def set_rowSpacing(self, v):
        self.layout.row_spacing = v
        self.changed()

    def get_rowSpacing(self):
        return self.layout.row_spacing

    def set_margins(self, v):
        self.layout.margin_w = self.layout.margin_h = v
        self.changed()

    def get_margins(self):
        return self.layout.margin_w


def per_column(prefix, short, kind, counts):
    """The numbered spellings of a column flag: columnWidth1 .. columnWidth6."""
    return [Prop(f"{prefix}{n}", f"{short}{n}", kind if n == 1 else "tuple", CE, count=n) for n in counts]


def row_props(with_count=True):
    props = [
        Prop("columnWidth", "cw", "tuple", CE, multi=True, count=2),
        Prop("columnAttach", "cat", "tuple", CE, multi=True, count=3),
        Prop("columnAlign", "cal", "tuple", CE, multi=True, count=2),
        Prop("columnOffset", "co", "tuple", CE, multi=True, count=3),
        Prop("rowAttach", "rat", "tuple", CE, multi=True, count=3),
        Prop("adjustableColumn", "adj", "int", CE),
    ]
    props += per_column("columnWidth", "cw", "int", range(1, 7))
    props += per_column("columnAttach", "ct", "string", range(1, 7))
    props += per_column("columnAlign", "cl", "string", range(1, 7))
    props += per_column("columnOffset", "co", "int", range(1, 7))
    props += [Prop(f"adjustableColumn{n}", f"ad{n}", "int", CE) for n in range(1, 7)]
    return props


class RowFlags:
    """rowLayout's column flags, which every Grp control shares. self.row is the form.Row."""

    def _changed(self):
        self.row.invalidate()
        core.relayout(self.widget)

    def set_columnWidth(self, values):
        for column, width in values:
            self.row.widths[int(column)] = int(width)
        self._changed()

    def set_columnAttach(self, values):
        for column, how, offset in values:
            self.row.attaches[int(column)] = attach_name(how)
            self.row.offsets[int(column)] = int(offset)
        self._changed()

    def set_columnOffset(self, values):
        for column, how, offset in values:
            if not self.row.attaches.get(int(column)):
                self.row.attaches[int(column)] = attach_name(how)
            self.row.offsets[int(column)] = int(offset)
        self._changed()

    def set_columnAlign(self, values):
        for column, how in values:
            self.aligns()[int(column)] = check_align(how)
        self.realign()

    def set_rowAttach(self, values):
        for column, how, offset in values:
            self.row.row_attach[int(column)] = (how, int(offset))
        self._changed()

    def set_adjustableColumn(self, v):
        self.row.adjustable = v
        self._changed()

    def aligns(self):
        return self.values.setdefault("columnAlign", {})

    def alignment(self, index):
        return self.aligns().get(index)


def _numbered(cls):
    def widths(n):
        def put(self, v):
            for column, width in enumerate([v] if n == 1 else v, 1):
                self.row.widths[column] = int(width)
            self._changed()

        return put

    def attaches(n):
        def put(self, v):
            for column, how in enumerate([v] if n == 1 else v, 1):
                self.row.attaches[column] = attach_name(how)
            self._changed()

        return put

    def aligns(n):
        def put(self, v):
            for column, how in enumerate([v] if n == 1 else v, 1):
                self.aligns()[column] = check_align(how)
            self.realign()

        return put

    def offsets(n):
        def put(self, v):
            for column, offset in enumerate([v] if n == 1 else v, 1):
                self.row.offsets[column] = int(offset)
            self._changed()

        return put

    for n in range(1, 7):
        setattr(cls, f"set_columnWidth{n}", widths(n))
        setattr(cls, f"set_columnAttach{n}", attaches(n))
        setattr(cls, f"set_columnAlign{n}", aligns(n))
        setattr(cls, f"set_columnOffset{n}", offsets(n))
        setattr(cls, f"set_adjustableColumn{n}", lambda self, v: self.set_adjustableColumn(v))


_numbered(RowFlags)


@ui("rowLayout")
class RowLayout(RowFlags, TextAlign, Layout):
    qt_layout = form.Row
    props = [Prop("numberOfColumns", "nc", "int", CQ)] + row_props()

    def build(self, call):
        super().build(call)
        self.row = self.layout

    def adopt(self, child):
        if child.kind in ("control", "layout") and len(self.managed()) > self.row.columns:
            raise RuntimeError(f"Too many children in layout: {self.name}")
        super().adopt(child)

    def set_numberOfColumns(self, v):
        self.row.columns = v

    def get_numberOfColumns(self):
        return self.row.columns


@ui("rowColumnLayout")
class RowColumnLayout(TextAlign, Layout):
    qt_layout = form.RowColumn
    props = [
        Prop("numberOfColumns", "nc", "int", CQ),
        Prop("numberOfRows", "nr", "int", CQ),
        Prop("columnWidth", "cw", "tuple", CE, multi=True, count=2),
        Prop("columnAttach", "cat", "tuple", CE, multi=True, count=3),
        Prop("columnAlign", "cal", "tuple", CE, multi=True, count=2),
        Prop("columnOffset", "co", "tuple", CE, multi=True, count=3),
        Prop("columnSpacing", "cs", "tuple", CE, multi=True, count=2),
        Prop("rowHeight", "rh", "tuple", CE, multi=True, count=2),
        Prop("rowAttach", "rat", "tuple", CE, multi=True, count=3),
        Prop("rowOffset", "ro", "tuple", CE, multi=True, count=3),
        Prop("rowSpacing", "rs", "tuple", CE, multi=True, count=2),
        Prop("adjustableColumn", "adj", "int", CE),
    ] + [Prop(f"adjustableColumn{n}", f"ad{n}", "int", CE) for n in range(1, 7)]

    def finish(self):
        super().finish()
        if not self.layout.columns and not self.layout.rows:
            self.layout.rows = 1

    def set_numberOfColumns(self, v):
        self.layout.columns = v

    def get_numberOfColumns(self):
        return self.layout.columns or max([c for _, c, _ in self.layout.cells()], default=-1) + 1

    def set_numberOfRows(self, v):
        self.layout.rows = v

    def get_numberOfRows(self):
        return self.layout.rows or max([r for _, _, r in self.layout.cells()], default=-1) + 1

    def set_columnWidth(self, values):
        self.layout.widths.update({int(c): int(w) for c, w in values})
        self.changed()

    def set_columnAttach(self, values):
        self.layout.attaches.update({int(c): (attach_name(how), int(o)) for c, how, o in values})
        self.changed()

    def set_columnOffset(self, values):
        self.layout.attaches.update({int(c): (attach_name(how), int(o)) for c, how, o in values})
        self.changed()

    def set_columnAlign(self, values):
        self.values.setdefault("columnAlign", {}).update({int(c): check_align(how) for c, how in values})
        self.realign()

    def alignment(self, index):
        if self.layout.columns:
            column = (index - 1) % self.layout.columns + 1
        else:
            column = (index - 1) // (self.layout.rows or 1) + 1
        return self.values.get("columnAlign", {}).get(column)

    def set_columnSpacing(self, values):
        self.layout.column_spacing.update({int(c): int(s) for c, s in values})
        self.changed()

    def set_rowHeight(self, values):
        self.layout.heights.update({int(r): int(h) for r, h in values})
        self.changed()

    def set_rowAttach(self, values):
        self.layout.row_attach.update({int(r): (how, int(o)) for r, how, o in values})
        self.changed()

    def set_rowOffset(self, values):
        self.set_rowAttach(values)

    def set_rowSpacing(self, values):
        self.layout.row_spacing.update({int(r): int(s) for r, s in values})
        self.changed()

    def set_adjustableColumn(self, v):
        self.layout.adjustable = v
        self.changed()

    for _n in range(1, 7):
        locals()[f"set_adjustableColumn{_n}"] = set_adjustableColumn


@ui("formLayout")
class FormLayout(Layout):
    qt_layout = form.Form
    props = [
        Prop("numberOfDivisions", "nd", "int"),
        Prop("attachForm", "af", "tuple", QE | C, multi=True, count=3),
        Prop("attachControl", "ac", "tuple", CE, multi=True, count=4),
        Prop("attachPosition", "ap", "tuple", CE, multi=True, count=4),
        Prop("attachOppositeForm", "aof", "tuple", CE, multi=True, count=3),
        Prop("attachOppositeControl", "aoc", "tuple", CE, multi=True, count=4),
        Prop("attachNone", "an", "tuple", CE, multi=True, count=2),
        Prop("marginHeight", "mh", "int"),
        Prop("marginWidth", "mw", "int"),
    ]

    def child(self, name):
        """The direct child a control name means: the control itself, or the layout under this form that holds it."""
        item = core.resolve(name, where=self)
        while item is not None and item.parent is not self:
            item = item.parent
        if item is None:
            raise RuntimeError(f"Control '{name}' is not a child of formLayout '{self.name}'.")
        return item.widget

    def _attach(self, name, side, kind, offset=0, other=None):
        if side not in form.SIDES:
            raise RuntimeError(f"Invalid edge '{side}'.")
        self.layout.attach(self.child(name), side, kind, int(float(offset)), other)
        core.relayout(self.widget)

    def set_attachForm(self, values):
        for name, side, offset in values:
            self._attach(name, side, "form", offset)

    def get_attachForm(self):
        out = []
        for item in self.managed():
            for side, (kind, offset, _) in self.layout.attachments.get(item.widget, {}).items():
                if kind == "form":
                    out += [item.name, side, str(offset)]
        return out or None

    def set_attachControl(self, values):
        for name, side, offset, other in values:
            self._attach(name, side, "control", offset, self.child(other))

    def set_attachOppositeControl(self, values):
        for name, side, offset, other in values:
            self._attach(name, side, "oppositeControl", offset, self.child(other))

    def set_attachOppositeForm(self, values):
        for name, side, offset in values:
            self._attach(name, side, "oppositeForm", offset)

    def set_attachPosition(self, values):
        for name, side, offset, position in values:
            self._attach(name, side, "position", offset, float(position))

    def set_attachNone(self, values):
        for name, side in values:
            self._attach(name, side, "none")

    def set_numberOfDivisions(self, v):
        self.layout.divisions = max(v, 1)
        self.changed()

    def get_numberOfDivisions(self):
        return self.layout.divisions

    def set_marginHeight(self, v):
        self.layout.margin_h = v
        self.changed()

    def get_marginHeight(self):
        return self.layout.margin_h

    def set_marginWidth(self, v):
        self.layout.margin_w = v
        self.changed()

    def get_marginWidth(self):
        return self.layout.margin_w


@ui("flowLayout")
class FlowLayout(Layout):
    qt_layout = form.Flow
    props = [Prop("columnSpacing", "cs", "int"), Prop("wrap", "wr"), Prop("vertical", "v", modes=CQ)]

    def set_columnSpacing(self, v):
        self.layout.spacing_x = v
        self.changed()

    def get_columnSpacing(self):
        return self.layout.spacing_x

    def set_wrap(self, v):
        self.layout.wrap = v
        self.changed()

    def get_wrap(self):
        return self.layout.wrap

    def set_vertical(self, v):
        self.layout.vertical = v

    def get_vertical(self):
        return self.layout.vertical


@ui("gridLayout")
class GridLayout(Layout):
    qt_layout = form.Grid
    props = [
        Prop("numberOfColumns", "nc", "int"),
        Prop("numberOfRows", "nr", "int"),
        Prop("numberOfRowsColumns", "nrc", "tuple", count=2),
        Prop("cellWidth", "cw", "int"),
        Prop("cellHeight", "ch", "int"),
        Prop("cellWidthHeight", "cwh", "tuple", count=2),
        Prop("autoGrow", "ag"),
        Prop("columnsResizable", "cr"),
        Prop("gridOrder", "go", "tuple", E, multi=True, count=2),
        Prop("position", "pos", "tuple", E, multi=True, count=2),
    ]

    def set_numberOfColumns(self, v):
        self.layout.columns = v
        self.changed()

    def get_numberOfColumns(self):
        return self.layout.shape(len(self.managed()))[0]

    def set_numberOfRows(self, v):
        self.layout.rows = v
        self.changed()

    def get_numberOfRows(self):
        return self.layout.shape(len(self.managed()))[1]

    def set_numberOfRowsColumns(self, v):
        self.layout.rows, self.layout.columns = int(v[0]), int(v[1])
        self.changed()

    def get_numberOfRowsColumns(self):
        return [self.get_numberOfRows(), self.get_numberOfColumns()]

    def set_cellWidth(self, v):
        self.layout.cell_w = v
        self.changed()

    def get_cellWidth(self):
        return self.layout.cell_w

    def set_cellHeight(self, v):
        self.layout.cell_h = v
        self.changed()

    def get_cellHeight(self):
        return self.layout.cell_h

    def set_cellWidthHeight(self, v):
        self.layout.cell_w, self.layout.cell_h = int(v[0]), int(v[1])
        self.changed()

    def get_cellWidthHeight(self):
        return [self.layout.cell_w, self.layout.cell_h]

    def set_autoGrow(self, v):
        self.layout.auto_grow = v

    def get_autoGrow(self):
        return self.layout.auto_grow

    def set_columnsResizable(self, v):
        self.layout.resizable = v
        self.changed()

    def get_columnsResizable(self):
        return self.layout.resizable

    def set_position(self, values):
        for name, index in values:
            self.layout.put_widget_at(core.resolve(name, where=self).widget, int(index) - 1)
        self.changed()

    set_gridOrder = set_position


class FrameHeader(QtWidgets.QToolButton):
    def __init__(self):
        super().__init__()
        self.setAutoRaise(True)
        self.setToolButtonStyle(QtCore.Qt.ToolButtonTextBesideIcon)
        self.setSizePolicy(QtWidgets.QSizePolicy.Expanding, QtWidgets.QSizePolicy.Fixed)


@ui("frameLayout")
class FrameLayout(Layout):
    props = [
        Prop("label", "l", "string"),
        Prop("labelVisible", "lv"),
        Prop("labelAlign", "la", "string"),
        Prop("labelIndent", "li", "int"),
        Prop("font", "fn", "string"),
        Prop("collapsable", "cll"),
        Prop("collapseCommand", "cc", "script"),
        Prop("expandCommand", "ec", "script"),
        Prop("preCollapseCommand", "pcc", "script"),
        Prop("preExpandCommand", "pec", "script"),
        Prop("collapse", "cl"),
        Prop("marginWidth", "mw", "int"),
        Prop("marginHeight", "mh", "int"),
        Prop("borderVisible", "bv"),
        # Maya itself no longer draws border styles: it takes them and shows one look.
        Prop("borderStyle", "bs", "string", keep=True, default="in"),
        Prop("highlightColor", "hlc", "vec3"),
    ]

    def build(self, call):
        self.widget = form.Holder()
        box = QtWidgets.QVBoxLayout(self.widget)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(0)
        self.header = FrameHeader()
        self.body = form.Holder()
        self.frame = QtWidgets.QFrame()
        frame_box = QtWidgets.QVBoxLayout(self.frame)
        frame_box.setContentsMargins(0, 0, 0, 0)
        frame_box.addWidget(self.body)
        self.layout = form.Fill(self.body)
        self.head = QtWidgets.QHBoxLayout()
        self.head.addWidget(self.header)
        box.addLayout(self.head)
        box.addWidget(self.frame, 1)
        self.header.clicked.connect(self._clicked)
        self.collapsed = False
        self.put("collapsable", False)
        self.header.setText(self.name)

    def _clicked(self, *_):
        if self.values.get("collapsable"):
            self._fold(not self.collapsed, True)

    def _fold(self, on, user=False):
        if on == self.collapsed:
            return
        if user:
            self.fire("preCollapseCommand" if on else "preExpandCommand")
        self.collapsed = on
        self.frame.setVisible(not on)
        self._arrow()
        core.relayout(self.frame)
        if user:
            self.fire("collapseCommand" if on else "expandCommand")

    def _arrow(self):
        if self.values.get("collapsable"):
            self.header.setArrowType(QtCore.Qt.RightArrow if self.collapsed else QtCore.Qt.DownArrow)
        else:
            self.header.setArrowType(QtCore.Qt.NoArrow)

    def set_label(self, v):
        self.header.setText(v)

    def get_label(self):
        return self.header.text()

    def set_labelVisible(self, v):
        self.header.setVisible(v)
        core.relayout(self.header)

    def get_labelVisible(self):
        return not self.header.isHidden()

    def set_labelAlign(self, v):
        if v not in ("left", "right", "center", "top", "bottom"):
            raise RuntimeError(f"Invalid alignment '{v}'.")
        self.values["labelAlign"] = v
        side = {"left": QtCore.Qt.AlignLeft, "right": QtCore.Qt.AlignRight, "center": QtCore.Qt.AlignHCenter}.get(v)
        if side is not None:
            self.header.setSizePolicy(QtWidgets.QSizePolicy.Maximum, QtWidgets.QSizePolicy.Fixed)
            self.head.setAlignment(self.header, side)

    def get_labelAlign(self):
        return self.values.get("labelAlign", "left")

    def set_labelIndent(self, v):
        self.values["labelIndent"] = v
        self.head.setContentsMargins(v, 0, 0, 0)

    def get_labelIndent(self):
        return self.values.get("labelIndent", 0)

    def set_font(self, v):
        core.set_font(self.header, v)
        self.values["font"] = v

    def get_font(self):
        return self.values.get("font", "boldLabelFont")

    def set_collapsable(self, v):
        self.values["collapsable"] = v
        self._arrow()

    def get_collapsable(self):
        return self.values["collapsable"]

    def set_collapse(self, v):
        self._fold(v)

    def get_collapse(self):
        return self.collapsed

    def set_marginWidth(self, v):
        self.layout.margin_w = v
        self.changed()

    def get_marginWidth(self):
        return self.layout.margin_w

    def set_marginHeight(self, v):
        self.layout.margin_h = v
        self.changed()

    def get_marginHeight(self):
        return self.layout.margin_h

    def set_borderVisible(self, v):
        self.frame.setFrameShape(QtWidgets.QFrame.StyledPanel if v else QtWidgets.QFrame.NoFrame)

    def get_borderVisible(self):
        return self.frame.frameShape() != QtWidgets.QFrame.NoFrame

    def set_highlightColor(self, v):
        self.values["highlightColor"] = list(v)
        self.header.setStyleSheet(f"color: {core.css(v)};")

    def changed(self):
        self.layout.invalidate()
        core.relayout(self.body)


@ui("scrollLayout")
class ScrollLayout(Layout):
    qt_layout = form.Column
    props = [
        Prop("childResizable", "cr"),
        Prop("minChildWidth", "mcw", "int"),
        Prop("horizontalScrollBarThickness", "hst", "int"),
        Prop("verticalScrollBarThickness", "vst", "int"),
        Prop("verticalScrollBarAlwaysVisible", "vsb"),
        Prop("scrollAreaWidth", "saw", modes=Q),
        Prop("scrollAreaHeight", "sah", modes=Q),
        Prop("scrollAreaValue", "sav", modes=Q),
        Prop("scrollByPixel", "sbp", "tuple", E, count=2),
        Prop("scrollPage", "sp", "string", E),
        Prop("resizeCommand", "rc", "script"),
        Prop("borderVisible", "bv"),
        Prop("panEnabled", "pe", keep=True, default=False),
    ]

    def build(self, call):
        self.widget = QtWidgets.QScrollArea()
        self.widget.setWidgetResizable(True)
        self.widget.setFrameShape(QtWidgets.QFrame.NoFrame)
        self.body = ScrollBody(self)
        self.layout = form.Column(self.body)
        self.widget.setWidget(self.body)
        self.body.resized.connect(lambda: self.fire("resizeCommand"))

    def set_childResizable(self, v):
        self.layout.adjustable = v
        self.layout.fill_last = v
        self.changed()

    def get_childResizable(self):
        return self.layout.adjustable

    def set_minChildWidth(self, v):
        self.values["minChildWidth"] = v
        self.body.setMinimumWidth(v)

    def get_minChildWidth(self):
        return self.values.get("minChildWidth", 0)

    def _bar(self, bar, thickness):
        if thickness <= 0:
            return QtCore.Qt.ScrollBarAlwaysOff
        bar.setFixedWidth(thickness) if bar.orientation() == QtCore.Qt.Vertical else bar.setFixedHeight(thickness)
        return QtCore.Qt.ScrollBarAsNeeded

    def set_horizontalScrollBarThickness(self, v):
        self.values["hst"] = v
        self.widget.setHorizontalScrollBarPolicy(self._bar(self.widget.horizontalScrollBar(), v))

    def get_horizontalScrollBarThickness(self):
        return self.values.get("hst", self.widget.horizontalScrollBar().sizeHint().height())

    def set_verticalScrollBarThickness(self, v):
        self.values["vst"] = v
        self.widget.setVerticalScrollBarPolicy(self._bar(self.widget.verticalScrollBar(), v))

    def get_verticalScrollBarThickness(self):
        return self.values.get("vst", self.widget.verticalScrollBar().sizeHint().width())

    def set_verticalScrollBarAlwaysVisible(self, v):
        self.widget.setVerticalScrollBarPolicy(QtCore.Qt.ScrollBarAlwaysOn if v else QtCore.Qt.ScrollBarAsNeeded)

    def get_verticalScrollBarAlwaysVisible(self):
        return self.widget.verticalScrollBarPolicy() == QtCore.Qt.ScrollBarAlwaysOn

    def get_scrollAreaWidth(self):
        return self.widget.viewport().width()

    def get_scrollAreaHeight(self):
        return self.widget.viewport().height()

    def get_scrollAreaValue(self):
        return [self.widget.verticalScrollBar().value(), self.widget.horizontalScrollBar().value()]

    def set_scrollByPixel(self, v):
        bar = self.widget.verticalScrollBar() if v[0] in ("up", "down") else self.widget.horizontalScrollBar()
        step = int(v[1])
        bar.setValue(bar.value() + (step if v[0] in ("down", "right") else -step))

    def set_scrollPage(self, v):
        bar = self.widget.verticalScrollBar() if v in ("up", "down") else self.widget.horizontalScrollBar()
        bar.setValue(bar.value() + (bar.pageStep() if v in ("down", "right") else -bar.pageStep()))

    def set_borderVisible(self, v):
        self.widget.setFrameShape(QtWidgets.QFrame.StyledPanel if v else QtWidgets.QFrame.NoFrame)

    def get_borderVisible(self):
        return self.widget.frameShape() != QtWidgets.QFrame.NoFrame

    def changed(self):
        self.layout.invalidate()
        core.relayout(self.body)


class ScrollBody(form.Holder):
    """Reports its children's size as its minimum, so the area scrolls instead of squeezing them."""

    def __init__(self, item):
        super().__init__()
        self._owner = item

    def minimumSizeHint(self):
        w, h = self._owner.layout.measure()
        return QtCore.QSize(0 if self._owner.layout.adjustable else int(w), int(h))


@ui("tabLayout")
class TabLayout(Layout):
    props = [
        Prop("childResizable", "cr"),
        Prop("innerMarginWidth", "imw", "int"),
        Prop("innerMarginHeight", "imh", "int"),
        Prop("tabLabel", "tl", "tuple", multi=True, count=2),
        Prop("tabLabelIndex", "tli", "tuple", CE, multi=True, count=2),
        Prop("tabTooltip", "tt", "tuple", CE, multi=True, count=2),
        Prop("selectTab", "st", "string", QE),
        Prop("selectTabIndex", "sti", "int", QE),
        Prop("moveTab", "mt", "tuple", E, count=2),
        Prop("tabsVisible", "tv"),
        Prop("borderVisible", "bv"),
        Prop("scrollable", "scr"),
        Prop("horizontalScrollBarThickness", "hst", "int", keep=True, default=0),
        Prop("verticalScrollBarThickness", "vst", "int", keep=True, default=0),
        Prop("selectCommand", "sc", "script"),
        Prop("preSelectCommand", "psc", "script"),
        Prop("changeCommand", "cc", "script"),
        Prop("doubleClickCommand", "dcc", "script"),
    ]

    def build(self, call):
        self.widget = QtWidgets.QTabWidget()
        self.pages = {}
        self.quiet = 0
        self.widget.currentChanged.connect(self._changed_tab)
        self.widget.tabBarDoubleClicked.connect(lambda _: self.fire("doubleClickCommand"))
        self.widget.tabBarClicked.connect(lambda _: self.fire("preSelectCommand"))

    def _changed_tab(self, _):
        if not self.quiet:
            self.fire("selectCommand")
            self.fire("changeCommand")

    def adopt(self, child):
        if child.type == "popupMenu":
            return
        if child.kind not in ("layout", "control"):
            return super().adopt(child)
        page = form.Holder()
        layout = form.Fill(page)
        layout.margin_w, layout.margin_h = self.values.get("innerMarginWidth", 0), self.values.get("innerMarginHeight", 0)
        form.add(layout, child.widget)
        self.pages[child.name] = page
        self.quiet += 1
        self.widget.addTab(page, child.name)
        self.quiet -= 1

    def release(self, child):
        page = self.pages.pop(child.name, None)
        if page is not None and isValid(self.widget):
            self.quiet += 1
            self.widget.removeTab(self.widget.indexOf(page))
            self.quiet -= 1
            child.widget.setParent(None)
            page.deleteLater()

    def _index(self, name):
        item = core.resolve(name, where=self)
        while item is not None and item.parent is not self:
            item = item.parent
        if item is None:
            raise RuntimeError(f"'{name}' is not a child of tabLayout '{self.name}'.")
        return self.widget.indexOf(self.pages[item.name])

    def _child(self, index):
        page = self.widget.widget(index)
        return next((n for n, p in self.pages.items() if p is page), None)

    def get_childArray(self):
        return [self._child(i) for i in range(self.widget.count())] or None

    def set_childResizable(self, v):
        self.values["childResizable"] = v

    def get_childResizable(self):
        return self.values.get("childResizable", True)

    def _margins(self):
        for page in self.pages.values():
            page.layout().margin_w = self.values.get("innerMarginWidth", 0)
            page.layout().margin_h = self.values.get("innerMarginHeight", 0)
            page.layout().invalidate()

    def set_innerMarginWidth(self, v):
        self.values["innerMarginWidth"] = v
        self._margins()

    def set_innerMarginHeight(self, v):
        self.values["innerMarginHeight"] = v
        self._margins()

    def set_tabLabel(self, values):
        for name, label in values:
            self.widget.setTabText(self._index(name), str(label))

    def get_tabLabel(self):
        return [self.widget.tabText(i) for i in range(self.widget.count())] or None

    def set_tabLabelIndex(self, values):
        for index, label in values:
            self.widget.setTabText(int(index) - 1, str(label))

    def set_tabTooltip(self, values):
        for name, text in values:
            self.widget.setTabToolTip(self._index(name), str(text))

    def set_selectTab(self, v):
        self.quiet += 1
        self.widget.setCurrentIndex(self._index(v))
        self.quiet -= 1

    def get_selectTab(self):
        return self._child(self.widget.currentIndex())

    def set_selectTabIndex(self, v):
        self.quiet += 1
        self.widget.setCurrentIndex(v - 1)
        self.quiet -= 1

    def get_selectTabIndex(self):
        return self.widget.currentIndex() + 1

    def set_moveTab(self, v):
        self.quiet += 1
        self.widget.tabBar().moveTab(int(v[0]) - 1, int(v[1]) - 1)
        self.quiet -= 1

    def set_tabsVisible(self, v):
        self.widget.tabBar().setVisible(v)

    def get_tabsVisible(self):
        return not self.widget.tabBar().isHidden()

    def set_borderVisible(self, v):
        self.widget.setDocumentMode(not v)

    def get_borderVisible(self):
        return not self.widget.documentMode()

    def set_scrollable(self, v):
        if v:
            raise core.unsupported_flag(self.type, "scrollable")

    def get_scrollable(self):
        return False

    def changed(self):
        core.relayout(self.widget)


HORIZONTAL, VERTICAL = QtCore.Qt.Horizontal, QtCore.Qt.Vertical

# Each configuration as nested splitters of pane numbers; a splitter's panes sit along its orientation.
PANES = {
    "single": (VERTICAL, [0]),
    "vertical2": (HORIZONTAL, [0, 1]),
    "vertical3": (HORIZONTAL, [0, 1, 2]),
    "vertical4": (HORIZONTAL, [0, 1, 2, 3]),
    "horizontal2": (VERTICAL, [0, 1]),
    "horizontal3": (VERTICAL, [0, 1, 2]),
    "horizontal4": (VERTICAL, [0, 1, 2, 3]),
    "top3": (VERTICAL, [(HORIZONTAL, [0, 1]), 2]),
    "bottom3": (VERTICAL, [0, (HORIZONTAL, [1, 2])]),
    "left3": (HORIZONTAL, [(VERTICAL, [0, 1]), 2]),
    "right3": (HORIZONTAL, [0, (VERTICAL, [1, 2])]),
    "quad": (VERTICAL, [(HORIZONTAL, [0, 1]), (HORIZONTAL, [2, 3])]),
}


@ui("paneLayout")
class PaneLayout(Layout):
    props = [
        Prop("configuration", "cn", "string"),
        Prop("separatorThickness", "st", "int"),
        Prop("paneSize", "ps", "tuple", multi=True, count=3),
        Prop("setPane", "sp", "tuple", CE, multi=True, count=2),
        Prop("numberOfVisiblePanes", "nvp", modes=Q),
        Prop("pane1", "p1", modes=Q),
        Prop("pane2", "p2", modes=Q),
        Prop("pane3", "p3", modes=Q),
        Prop("pane4", "p4", modes=Q),
        Prop("activePaneIndex", "api", "int", QE),
        Prop("separatorMovedCommand", "smc", "script"),
    ]

    def build(self, call):
        self.widget = form.Holder()
        self.box = QtWidgets.QVBoxLayout(self.widget)
        self.box.setContentsMargins(0, 0, 0, 0)
        self.panes = []
        self.slots = {}
        self.splitters = []
        self._arrange("vertical2")

    def _arrange(self, name):
        if name not in PANES:
            raise maya.unsupported(f"cmds.paneLayout: configuration '{name}'")
        for item in self.slots.values():
            item.widget.setParent(self.widget)
        while self.box.count():
            old = self.box.takeAt(0).widget()
            old.setParent(None)
            old.deleteLater()
        self.name_of_configuration = name
        self.panes, self.splitters = [], []
        self.box.addWidget(self._make(PANES[name]))
        for index, item in sorted(self.slots.items()):
            self._fill(index, item)

    def _make(self, spec):
        orientation, parts = spec
        splitter = QtWidgets.QSplitter(orientation)
        splitter.setChildrenCollapsible(False)
        splitter.setHandleWidth(self.values.get("separatorThickness", 4))
        splitter.splitterMoved.connect(lambda *_: self.fire("separatorMovedCommand"))
        for part in parts:
            if isinstance(part, tuple):
                splitter.addWidget(self._make(part))
            else:
                pane = form.Holder()
                form.Fill(pane)
                splitter.addWidget(pane)
                self.panes.append((part, pane))
        self.panes.sort(key=lambda p: p[0])
        self.splitters.append(splitter)
        return splitter

    def _fill(self, index, item):
        if index < len(self.panes):
            form.add(self.panes[index][1].layout(), item.widget)
            item.widget.setVisible(True)
        else:
            item.widget.setParent(self.widget)
            item.widget.hide()

    def adopt(self, child):
        if child.kind not in ("layout", "control"):
            return super().adopt(child) if child.type != "popupMenu" else None
        index = next(i for i in range(len(self.slots) + 1) if i not in self.slots)
        self.slots[index] = child
        self._fill(index, child)

    def release(self, child):
        for index, item in list(self.slots.items()):
            if item is child:
                del self.slots[index]
                child.widget.setParent(None)

    def set_configuration(self, v):
        self._arrange(v)

    def get_configuration(self):
        return self.name_of_configuration

    def set_separatorThickness(self, v):
        self.values["separatorThickness"] = v
        for s in self.splitters:
            s.setHandleWidth(v)

    def set_paneSize(self, values):
        for index, width, height in values:
            if not 1 <= int(index) <= len(self.panes):
                continue
            pane = self.panes[int(index) - 1][1]
            splitter = pane.parentWidget()
            while isinstance(splitter, QtWidgets.QSplitter):
                percent = float(width if splitter.orientation() == HORIZONTAL else height)
                at = splitter.indexOf(pane)
                rest = (100.0 - percent) / max(splitter.count() - 1, 1)
                for n in range(splitter.count()):
                    splitter.setStretchFactor(n, int(percent if n == at else rest))
                splitter.setSizes([int(10 * (percent if n == at else rest)) for n in range(splitter.count())])
                pane, splitter = splitter, splitter.parentWidget()

    def get_paneSize(self):
        total = self.widget.size()
        return [v for _, p in self.panes for v in (100 * p.width() // max(total.width(), 1), 100 * p.height() // max(total.height(), 1))]

    def set_setPane(self, values):
        for name, index in values:
            item, index = core.resolve(name, where=self), int(index) - 1
            old = next(i for i, c in self.slots.items() if c is item)
            other = self.slots.get(index)
            self.slots[index] = item
            if other is not None and other is not item:
                self.slots[old] = other
            elif old != index:
                del self.slots[old]
            for i in {old, index}:
                if i in self.slots:
                    self._fill(i, self.slots[i])

    def get_numberOfVisiblePanes(self):
        return len(self.panes)

    def _pane(self, index):
        return self.slots[index].name if index in self.slots else ""

    def get_pane1(self):
        return self._pane(0)

    def get_pane2(self):
        return self._pane(1)

    def get_pane3(self):
        return self._pane(2)

    def get_pane4(self):
        return self._pane(3)

    def set_activePaneIndex(self, v):
        if v - 1 in self.slots:
            self.slots[v - 1].widget.setFocus()

    def get_activePaneIndex(self):
        focus = QtWidgets.QApplication.focusWidget()
        for index, pane in self.panes:
            if focus is not None and pane.isAncestorOf(focus):
                return index + 1
        return 1

    def changed(self):
        core.relayout(self.widget)


@ui("menuBarLayout")
class MenuBarLayout(Layout):
    props = [
        Prop("menuArray", "ma", modes=Q),
        Prop("numberOfMenus", "nm", modes=Q),
        Prop("menuIndex", "mi", "tuple", CE, multi=True, count=2),
        Prop("menuBarVisible", "mbv"),
    ]

    def build(self, call):
        self.widget = form.Holder()
        box = QtWidgets.QVBoxLayout(self.widget)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(0)
        self.bar = QtWidgets.QMenuBar()
        self.body = form.Holder()
        self.layout = form.Fill(self.body)
        box.addWidget(self.bar)
        box.addWidget(self.body, 1)

    def menu_bar(self):
        return self.bar

    def adopt(self, child):
        if child.type == "menu":
            self.bar.addMenu(child.widget)
        else:
            super().adopt(child)

    def get_menuArray(self):
        return [c.name for c in self.children if c.type == "menu"] or None

    def get_numberOfMenus(self):
        return len([c for c in self.children if c.type == "menu"])

    def set_menuIndex(self, values):
        for name, index in values:
            place_menu(self.bar, core.resolve(name, where=self).widget, int(index))

    def set_menuBarVisible(self, v):
        self.bar.setVisible(v)

    def get_menuBarVisible(self):
        return not self.bar.isHidden()

    def changed(self):
        self.layout.invalidate()
        core.relayout(self.body)


def place_menu(bar, menu, index):
    """Moves a menu to a 1-based place in its bar."""
    bar.removeAction(menu.menuAction())
    actions = bar.actions()
    if index - 1 < len(actions):
        bar.insertMenu(actions[index - 1], menu)
    else:
        bar.addMenu(menu)


# ------------------------------------------------------------------ windows


class WindowWidget(QtWidgets.QWidget):
    def __init__(self, item, parent):
        super().__init__(parent, QtCore.Qt.Window)
        self._owner = item

    def closeEvent(self, event):
        event.accept()
        self._owner.closed()

    def event(self, event):
        if event.type() == QtCore.QEvent.LayoutRequest:
            QtCore.QTimer.singleShot(0, self, self._owner.children_resized)
        return super().event(event)


class ContainerBase(core.Window, Layout):
    """A top level: one body that fills, and a menu bar when a menu goes in."""

    kind = "window"

    def _body(self, widget):
        box = QtWidgets.QVBoxLayout(widget)
        box.setContentsMargins(0, 0, 0, 0)
        box.setSpacing(0)
        self.bar = None
        self.layout = form.Fill()
        box.addLayout(self.layout, 1)

    def menu_bar(self):
        if self.bar is None:
            self.bar = QtWidgets.QMenuBar(self.widget)
            self.widget.layout().setMenuBar(self.bar)
        return self.bar

    def adopt(self, child):
        if child.type == "menu":
            self.menu_bar().addMenu(child.widget)
        else:
            super().adopt(child)

    def release(self, child):
        if child.kind in ("control", "layout"):
            form.remove(self.layout, child.widget)

    def changed(self):
        self.layout.invalidate()
        core.relayout(self.widget)


prefs = {}


def no_parent(cls, call, given):
    return None


@ui("window")
class UiWindow(ContainerBase):
    default_name = "window"
    find_parent = classmethod(no_parent)
    props = [
        Prop("title", "t", "string"),
        Prop("iconName", "in", "string"),
        Prop("sizeable", "s"),
        Prop("minimizeButton", "mnb"),
        Prop("maximizeButton", "mxb"),
        Prop("titleBar", "tb"),
        Prop("titleBarMenu", "tbm", keep=True, default=True),
        Prop("toolbox", "tlb"),
        Prop("resizeToFitChildren", "rtf"),
        Prop("widthHeight", "wh", "tuple", count=2),
        Prop("width", "w", "int"),
        Prop("height", "h", "int"),
        Prop("topLeftCorner", "tlc", "tuple", count=2),
        Prop("topEdge", "te", "int"),
        Prop("leftEdge", "le", "int"),
        Prop("menuBar", "mb"),
        Prop("menuBarVisible", "mbv"),
        Prop("menuArray", "ma", modes=Q),
        Prop("numberOfMenus", "nm", modes=Q),
        Prop("menuIndex", "mi", "tuple", CE, multi=True, count=2),
        Prop("mainWindow", "mw", modes=Q),
        Prop("iconify", "i"),
        Prop("retain", "ret", modes=C),
        Prop("restoreCommand", "rc", "script"),
        Prop("minimizeCommand", "mnc", "script"),
        Prop("closeCommand", "cc", "script"),
        Prop("frontWindow", "fw", modes=Q),
        Prop("parent", "p", "string", C),
    ]

    def build(self, call):
        parent = core.main_window()
        if "parent" in call.flags:
            parent = core.find_widget(call.flags["parent"])
            if parent is None:
                raise RuntimeError(f"Object '{call.flags['parent']}' not found.")
        self.widget = WindowWidget(self, parent)
        self._body(self.widget)
        self.widget.setWindowTitle(self.name)
        self.sized = False
        self.want = {}
        pref = prefs.get(self.name)
        if pref:
            self.widget.setGeometry(pref)
            self.sized = True

    def attach(self):
        pass

    def finish(self):
        pass

    def set_parent(self, v):
        pass

    def result(self):
        return self.name

    def enter(self):
        core.set_current(self)
        core.set_menu(None)

    def closed(self):
        """The person closed it: run closeCommand, then delete it unless it is retained."""
        prefs[self.name] = self.widget.geometry()
        self.fire("closeCommand")
        if not self.values.get("retain") and not self.dead:
            QtCore.QTimer.singleShot(0, self.delete)

    def destroy(self):
        if self.widget is not None and isValid(self.widget):
            prefs[self.name] = self.widget.geometry()
        super().destroy()

    def show(self):
        if self.values.get("resizeToFitChildren"):
            self._resize(self.fitted())
        elif not self.sized:
            natural = self.natural()
            self._resize(QtCore.QSize(self.want.get("width", max(natural.width(), 20)), self.want.get("height", max(natural.height(), 10))))
        self.widget.show()
        self.widget.raise_()

    def natural(self):
        hint = self.layout.sizeHint()
        if self.bar is not None and not self.bar.isHidden():
            hint = QtCore.QSize(max(hint.width(), self.bar.sizeHint().width()), hint.height() + self.bar.sizeHint().height())
        return hint

    def fitted(self):
        """The children's size, or the size flags where those are larger."""
        given = QtCore.QSize(self.want.get("width", 0), self.want.get("height", 0))
        return self.natural().expandedTo(given)

    def children_resized(self):
        if self.values.get("resizeToFitChildren") and not self.dead and self.widget.isVisible():
            self._resize(self.fitted())

    def set_title(self, v):
        self.widget.setWindowTitle(v)

    def get_title(self):
        return self.widget.windowTitle()

    def set_iconName(self, v):
        self.widget.setWindowIconText(v)
        self.values["iconName"] = v

    def get_iconName(self):
        return self.values.get("iconName", "")

    def _flag(self, flag, on):
        shown = self.widget.isVisible()
        self.widget.setWindowFlag(QtCore.Qt.CustomizeWindowHint, True)
        for keep in (QtCore.Qt.WindowTitleHint, QtCore.Qt.WindowCloseButtonHint, QtCore.Qt.WindowSystemMenuHint):
            self.widget.setWindowFlag(keep, self.values.get("titleBar", True))
        for key, hint in (("minimizeButton", QtCore.Qt.WindowMinimizeButtonHint), ("maximizeButton", QtCore.Qt.WindowMaximizeButtonHint)):
            self.widget.setWindowFlag(hint, self.values.get(key, True))
        self.widget.setWindowFlag(flag, on)
        if shown:
            self.widget.show()

    def set_sizeable(self, v):
        self.values["sizeable"] = v
        box = self.widget.layout()
        box.setSizeConstraint(QtWidgets.QLayout.SetDefaultConstraint if v else QtWidgets.QLayout.SetNoConstraint)
        self.widget.setMaximumSize(QtCore.QSize(16777215, 16777215))
        self.widget.setMinimumSize(QtCore.QSize(0, 0))
        if not v and self.sized:
            self.widget.setFixedSize(self.widget.size())

    def get_sizeable(self):
        return self.values.get("sizeable", True)

    def set_minimizeButton(self, v):
        self.values["minimizeButton"] = v
        self._flag(QtCore.Qt.WindowMinimizeButtonHint, v)

    def get_minimizeButton(self):
        return self.values.get("minimizeButton", True)

    def set_maximizeButton(self, v):
        self.values["maximizeButton"] = v
        self._flag(QtCore.Qt.WindowMaximizeButtonHint, v)

    def get_maximizeButton(self):
        return self.values.get("maximizeButton", True)

    def set_titleBar(self, v):
        self.values["titleBar"] = v
        self._flag(QtCore.Qt.FramelessWindowHint, not v)

    def get_titleBar(self):
        return self.values.get("titleBar", True)

    def set_toolbox(self, v):
        self.values["toolbox"] = v
        self.widget.setWindowFlags(QtCore.Qt.Tool if v else QtCore.Qt.Window)

    def get_toolbox(self):
        return self.values.get("toolbox", False)

    def set_resizeToFitChildren(self, v):
        self.values["resizeToFitChildren"] = v
        if v and self.widget.isVisible():
            self._resize(self.natural())

    def get_resizeToFitChildren(self):
        return self.values.get("resizeToFitChildren", False)

    def _resize(self, s):
        self.sized = True
        fixed = not self.values.get("sizeable", True)
        if fixed:
            self.widget.setFixedSize(s)
        self.widget.resize(s)

    def set_widthHeight(self, v):
        self.want = {"width": int(v[0]), "height": int(v[1])}
        self._resize(QtCore.QSize(int(v[0]), int(v[1])))

    def get_widthHeight(self):
        s = self.widget.size() if self.sized else self.fitted()
        return [s.width(), s.height()]

    def set_width(self, v):
        self.want["width"] = v
        if self.sized:
            self._resize(QtCore.QSize(v, self.widget.height()))

    def set_height(self, v):
        self.want["height"] = v
        if self.sized:
            self._resize(QtCore.QSize(self.widget.width(), v))

    def get_width(self):
        return self.get_widthHeight()[0]

    def get_height(self):
        return self.get_widthHeight()[1]

    def set_topLeftCorner(self, v):
        self.widget.move(int(v[1]), int(v[0]))

    def get_topLeftCorner(self):
        return [self.widget.y(), self.widget.x()]

    def set_topEdge(self, v):
        self.widget.move(self.widget.x(), v)

    def get_topEdge(self):
        return self.widget.y()

    def set_leftEdge(self, v):
        self.widget.move(v, self.widget.y())

    def get_leftEdge(self):
        return self.widget.x()

    def set_menuBar(self, v):
        if v:
            self.menu_bar()

    def get_menuBar(self):
        return self.bar is not None

    def set_menuBarVisible(self, v):
        self.menu_bar().setVisible(v)

    def get_menuBarVisible(self):
        return self.bar is not None and not self.bar.isHidden()

    def get_menuArray(self):
        return [c.name for c in self.children if c.type == "menu"] or None

    def get_numberOfMenus(self):
        return len([c for c in self.children if c.type == "menu"])

    def set_menuIndex(self, values):
        for name, index in values:
            place_menu(self.menu_bar(), core.resolve(name, where=self).widget, int(index))

    def get_mainWindow(self):
        return False

    def set_iconify(self, v):
        self.widget.showMinimized() if v else self.widget.showNormal()

    def get_iconify(self):
        return self.widget.isMinimized()

    def set_retain(self, v):
        self.values["retain"] = v

    def get_frontWindow(self):
        active = QtWidgets.QApplication.activeWindow()
        item = core.item_for(active) if active is not None else None
        return item.name if item else "unknown"

    def set_visible(self, v):
        self.show() if v else self.widget.hide()

    def get_visible(self):
        return self.widget.isVisible()

    def _show(self):
        self.set_visible(self.values.get("manage", True))

    @classmethod
    def exists_foreign(cls, name):
        w = core.foreign(name)
        return w is not None and w.isWindow()


class MainWindow(ContainerBase):
    """Lila's main window under Maya's name: menus can be added to its bar; it is never edited or deleted."""

    type = "window"

    def build_for(self, widget):
        self.widget = widget
        self.keepers = []
        return self

    def menu_bar(self):
        return self.widget.menuBar()

    def adopt(self, child):
        if child.type != "menu":
            raise RuntimeError("Lila's main window takes menus and docked controls only")
        bar = self.menu_bar()
        bar.addMenu(child.widget)
        # Lila rebuilds its menu bar when the menu set changes, which drops every menu.
        self.keepers.append(MenuKeeper(bar, child))

    def release(self, child):
        self.keepers = [k for k in self.keepers if k.child is not child]

    def delete(self):
        if self.widget is None or not isValid(self.widget):
            self.dead = True
            core.windows.pop(self.name, None)
            return
        raise RuntimeError("Lila's main window cannot be deleted")

    def get_title(self):
        return self.widget.windowTitle()

    def get_menuArray(self):
        return [c.name for c in self.children if c.type == "menu"] or None

    def get_mainWindow(self):
        return True


class MenuKeeper(QtCore.QObject):
    def __init__(self, bar, child):
        super().__init__(bar)
        self.bar, self.child = bar, child
        bar.installEventFilter(self)

    def eventFilter(self, watched, event):
        if event.type() == QtCore.QEvent.ActionRemoved and not self.child.dead:
            QtCore.QTimer.singleShot(0, self.restore)
        return False

    def restore(self):
        if not self.child.dead and isValid(self.bar) and isValid(self.child.widget):
            if self.child.widget.menuAction() not in self.bar.actions():
                self.bar.addMenu(self.child.widget)


MainWindow._order = UiWindow._order
MainWindow._table = UiWindow._table
MainWindow.holds = classmethod(lambda cls, item: False)
UiWindow.holds = classmethod(lambda cls, item: isinstance(item, (UiWindow, MainWindow)))


def _main():
    w = core.main_window()
    return MainWindow(core.MAIN_WINDOW, None).build_for(w) if w is not None else None


core.builtin(core.MAIN_WINDOW, _main)


# ------------------------------------------------------------------ commands on windows and layouts


@core.function("showWindow")
def show_window(call):
    """Shows a window: the one named, or the one being built."""
    core.need_app("showWindow")
    if call.objects:
        item = core.lookup(call.objects[0])
        if item is None:
            w = core.foreign(call.objects[0])
            if w is None:
                raise RuntimeError(f"Object '{call.objects[0]}' not found.")
            w.show()
            return None
    else:
        item = core.current_parent()
        if item is None:
            raise RuntimeError("showWindow: no window to show")
    item = item.window()
    if isinstance(item, UiWindow):
        item.show()
    elif item.widget is not None:
        item.widget.show()
    return None


DELETE_KINDS = {
    "window": ("wnd", ("window",)),
    "layout": ("lay", ("layout",)),
    "control": ("ctl", ("control", "layout", "window")),
    "menu": ("m", ("menu",)),
    "menuItem": ("mi", ("menuItem",)),
    "collection": ("cl", ("collection",)),
    "radioMenuItemCollection": ("ric", ("collection",)),
    "panel": ("pnl", ("panel",)),
}


@core.function("deleteUI", *[core.Flag(n, s, modes=C) for n, (s, _) in DELETE_KINDS.items()])
def delete_ui(call):
    """Deletes windows, layouts, controls, menus, menu items and collections."""
    names = []
    for o in call.objects:
        names += list(o) if isinstance(o, (list, tuple)) else [o]
    kinds = [k for flag, (_, ks) in DELETE_KINDS.items() if call.get(flag) for k in ks]
    for name in names:
        item = core.lookup(name, kinds or None)
        if item is not None:
            item.delete()
            continue
        widget = core.foreign(name) if core.lookup(name) is None else None
        if widget is None or widget is core.main_window():
            raise RuntimeError(f"Object '{name}' not found.")
        widget.close()
        if isValid(widget):
            core.discard(widget)
    return None


@core.function(
    "setParent",
    core.Flag("upLevel", "u", modes=C),
    core.Flag("topLevel", "top", modes=C),
    core.Flag("menu", "m", modes=CQ),
    core.Flag("defineTemplate", "dt", "string", C),
)
def set_parent(call):
    """The layout (or, with menu, the menu) new controls go into: by name, ".." for one up, or queried."""
    if "defineTemplate" in call.flags:
        raise core.unsupported_flag("setParent", "defineTemplate")
    menu = call.get("menu")
    if call.query:
        item = core.current_menu() if menu else core.current_parent()
        return item.path if item is not None else ""
    name = str(call.objects[0]) if call.objects and call.objects[0] is not None else ""
    item = core.current_menu() if menu else core.current_parent()
    if name in ("..", "") and not call.get("topLevel") and (name or call.get("upLevel")):
        if item is None:
            return ""
        up = item.parent
        if menu:
            core.set_menu(up if up is not None and up.kind in ("menu", "menuItem") else None)
        elif up is not None:
            core.set_current(up)
        elif isinstance(item, MainWindow) or item.parent is None:
            core.set_current(item)
    elif call.get("topLevel"):
        if item is not None:
            core.set_current(item.window())
    elif name in ("", "|"):
        core.set_menu(None) if menu else core.set_current(None)
    else:
        target = core.resolve(name)
        if menu:
            if target.kind not in ("menu", "menuItem"):
                raise RuntimeError(f"setParent: '{name}' is not a menu")
            core.set_menu(target)
        else:
            while target is not None and target.kind not in ("layout", "window"):
                target = target.parent
            if target is None:
                raise RuntimeError(f"setParent: '{name}' is not a layout")
            core.set_current(target)
    item = core.current_menu() if menu else core.current_parent()
    return item.path if item is not None else ""


@core.function(
    "windowPref",
    core.Flag("exists", "ex", modes=CQ),
    core.Flag("remove", "r", modes=C),
    core.Flag("removeAll", "ra", modes=C),
    core.Flag("enableAll", "ea", modes=CQ),
    core.Flag("width", "w", "int"),
    core.Flag("height", "h", "int"),
    core.Flag("widthHeight", "wh", "tuple", count=2),
    core.Flag("topEdge", "te", "int"),
    core.Flag("leftEdge", "le", "int"),
    core.Flag("topLeftCorner", "tlc", "tuple", count=2),
)
def window_pref(call):
    """The size and place a window had when it last closed, used when it is made again."""
    name = core.short(call.objects[0]) if call.objects else ""
    if call.get("removeAll"):
        prefs.clear()
        return None
    if "enableAll" in call.flags:
        if call.query:
            return True
        raise core.unsupported_flag("windowPref", "enableAll")
    if call.get("exists"):
        return name in prefs
    if call.get("remove"):
        if name not in prefs:
            raise RuntimeError(f"windowPref: '{name}' has no preferences")
        del prefs[name]
        return None
    if not name:
        return sorted(prefs) or None
    rect = QtCore.QRect(prefs.get(name, QtCore.QRect(100, 100, 400, 300)))
    if call.query:
        read = {
            "width": rect.width(),
            "height": rect.height(),
            "widthHeight": [rect.width(), rect.height()],
            "topEdge": rect.y(),
            "leftEdge": rect.x(),
            "topLeftCorner": [rect.y(), rect.x()],
        }
        if name not in prefs:
            raise RuntimeError(f"windowPref: '{name}' has no preferences")
        return next((read[k] for k in call.flags), None)
    f = call.flags
    w, h = f.get("widthHeight", (f.get("width", rect.width()), f.get("height", rect.height())))
    y, x = f.get("topLeftCorner", (f.get("topEdge", rect.y()), f.get("leftEdge", rect.x())))
    prefs[name] = QtCore.QRect(int(x), int(y), int(w), int(h))
    return name


# ------------------------------------------------------------------ control, layout, lsUI and friends


class Any_(Control):
    """What `control` and `layout` read and edit: the flags every control has, on any type."""

    @classmethod
    def find_parent(cls, call, given):
        raise RuntimeError(f"{call.name} only queries and edits")


@ui("control")
class AnyControl(Any_):
    holds = classmethod(lambda cls, item: item.kind in ("control", "layout", "window") and item.type != "window")

    @classmethod
    def exists_foreign(cls, name):
        return core.foreign(name) is not None


@ui("layout")
class AnyLayout(Any_):
    holds = classmethod(lambda cls, item: item.kind == "layout")
    props = [Prop("childArray", "ca", modes=Q), Prop("numberOfChildren", "nch", modes=Q)]

    def get_childArray(self):
        return None

    def get_numberOfChildren(self):
        return 0


_LIST = {
    "windows": ("wnd", lambda i: i.kind == "window"),
    "controlLayouts": ("cl", lambda i: i.kind == "layout"),
    "controls": ("ctl", lambda i: i.kind == "control"),
    "menus": ("m", lambda i: i.kind == "menu"),
    "menuItems": ("mi", lambda i: i.kind == "menuItem"),
    "collection": ("col", lambda i: i.type in ("radioCollection", "iconTextRadioCollection")),
    "radioMenuItemCollections": ("rmc", lambda i: i.type == "radioMenuItemCollection"),
    "panels": ("p", lambda i: i.kind == "panel"),
    "editors": ("ed", lambda i: i.type in ("modelEditor", "outlinerEditor")),
}


@core.function(
    "lsUI",
    core.Flag("long", "l", modes=C),
    core.Flag("head", "hd", "int", C),
    core.Flag("tail", "tl", "int", C),
    core.Flag("type", "typ", "string", C, multi=True),
    core.Flag("numWidgets", "nw", modes=C),
    *[core.Flag(n, s, modes=C) for n, (s, _) in _LIST.items()],
)
def ls_ui(call):
    """Names of the UI objects of the kinds asked for."""
    tests = [test for n, (_, test) in _LIST.items() if call.get(n)]
    types = call.get("type") or []
    for name in core.builtin_names():
        core.lookup(name)
    items = [i for i in core.all_items() if core.alive(i)]
    if call.get("numWidgets"):
        return len(items)
    if tests or types:
        items = [i for i in items if any(t(i) for t in tests) or i.type in types]
    names = [i.path if call.get("long") else i.name for i in items]
    if call.get("head"):
        names = names[: call.get("head")]
    if call.get("tail"):
        names = names[-call.get("tail"):]
    return names or None


@core.function(
    "objectTypeUI",
    core.Flag("isType", "i", "string", C),
    core.Flag("superClasses", "sc", modes=C),
    core.Flag("listAll", "la", modes=C),
)
def object_type_ui(call):
    """The command that makes a UI object's type."""
    if call.get("listAll"):
        raise core.unsupported_flag("objectTypeUI", "listAll")
    if not call.objects:
        raise RuntimeError("objectTypeUI: an object name is needed")
    item = core.lookup(call.objects[0])
    if item is None:
        widget = core.foreign(call.objects[0])
        if widget is None:
            raise RuntimeError(f"objectTypeUI: Object '{call.objects[0]}' not found.")
        kind = "window" if widget.isWindow() else "staticText" if isinstance(widget, QtWidgets.QLabel) else "unknown"
    else:
        kind = item.type
    if "isType" in call.flags:
        return kind == call.get("isType")
    if call.get("superClasses"):
        raise core.unsupported_flag("objectTypeUI", "superClasses")
    return kind


@core.function("setFocus")
def set_focus(call):
    """Gives a control the keyboard focus; with no name, Lila's main window."""
    core.need_app("setFocus")
    if not call.objects or not call.objects[0] or call.objects[0] == core.MAIN_WINDOW:
        w = core.main_window()
    else:
        w = core.find_widget(call.objects[0])
        if w is None:
            raise RuntimeError(f"Object '{call.objects[0]}' not found.")
    if w is not None:
        w.activateWindow()
        w.setFocus()
    return None


@core.function("renameUI")
def rename_ui(call):
    """Renames a UI object, with a number added when the name is taken."""
    item = core.resolve(call.objects[0])
    name = core.clean_name(core.short(call.objects[1]))
    siblings = item.parent.children if item.parent else core.windows.values()
    if any(i.name == name and i is not item for i in siblings):
        name = core.free_name(name)
    if core.windows.get(item.name) is item:
        core.windows[name] = core.windows.pop(item.name)
    if item.parent is not None and hasattr(item.parent, "pages") and item.name in item.parent.pages:
        item.parent.pages[name] = item.parent.pages.pop(item.name)
    item.name = name
    if item.widget is not None:
        item.widget.setObjectName(name)
    return item.result()
