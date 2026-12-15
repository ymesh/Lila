"""The Qt layouts under Maya's layout commands. Each places its items by Maya's rules; tools may also addWidget to them."""

from PySide6 import QtCore, QtWidgets
from shiboken6 import isValid

from .core import preferred

ALIGN = {"left": QtCore.Qt.AlignLeft, "right": QtCore.Qt.AlignRight, "center": QtCore.Qt.AlignHCenter}


class Base(QtWidgets.QLayout):
    """Holds the items and leaves place(rect) and measure(width) to the kinds."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self._items = []
        self._moved = {}
        self.margin_w = self.margin_h = 0
        self.setContentsMargins(0, 0, 0, 0)

    def addItem(self, item):
        self._items.append(item)

    def count(self):
        return len(self._items)

    def itemAt(self, index):
        return self._items[index] if 0 <= index < len(self._items) else None

    def takeAt(self, index):
        return self._items.pop(index) if 0 <= index < len(self._items) else None

    def expandingDirections(self):
        return QtCore.Qt.Orientations(0)

    def hasHeightForWidth(self):
        return False

    def minimumSize(self):
        return QtCore.QSize(0, 0)

    def sizeHint(self):
        w, h = self.measure()
        return QtCore.QSize(int(w + 2 * self.margin_w + 0.5), int(h + 2 * self.margin_h + 0.5))

    def setGeometry(self, rect):
        super().setGeometry(rect)
        self.place(rect.adjusted(self.margin_w, self.margin_h, -self.margin_w, -self.margin_h))

    def shown(self):
        """(item, widget) of everything that takes space."""
        return [(i, i.widget()) for i in self._items if not i.isEmpty()]

    def hint(self, item):
        w = item.widget()
        return preferred(w) if w is not None else item.sizeHint()

    def put(self, item, x, y, w, h):
        rect = QtCore.QRect(int(x), int(y), max(int(w), 0), max(int(h), 0))
        # A QWidgetItem would hold the widget to its size policy and alignment; Maya's attachments decide alone.
        widget = item.widget()
        widget.setGeometry(rect) if widget is not None else item.setGeometry(rect)

    def put_widget_at(self, widget, index):
        for n, item in enumerate(self._items):
            if item.widget() is widget:
                self._items.insert(index, self._items.pop(n))
                break
        self.invalidate()

    def measure(self):
        return 0, 0

    def place(self, rect):
        pass


def spread(attach, offset, width, hint):
    """(x, width) in a column: attached to its left, right or both sides, else left at its own size."""
    if attach == "both":
        return offset, width - 2 * offset
    if attach == "right":
        return width - offset - min(hint, width), min(hint, width)
    if attach == "left":
        return offset, min(hint, width - offset) if width else hint
    return 0, min(hint, width) if width else hint


class Column(Base):
    """columnLayout: children under each other, at their own heights."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.adjustable = False
        self.attach, self.offset = None, 0
        self.column_width, self.row_spacing = 0, 0
        self.fill_last = False

    def measure(self):
        hints = [self.hint(i) for i, _ in self.shown()]
        width = self.column_width or max((s.width() for s in hints), default=0) + (2 * self.offset if self.attach == "both" else self.offset)
        return width, sum(s.height() for s in hints) + self.row_spacing * max(len(hints) - 1, 0)

    def place(self, rect):
        items = self.shown()
        width = rect.width() if self.adjustable else (self.column_width or self.measure()[0])
        y = rect.y()
        for n, (item, _) in enumerate(items):
            hint = self.hint(item)
            attach = self.attach or ("both" if self.adjustable else None)
            x, w = spread(attach, self.offset, width, hint.width())
            h = hint.height()
            if self.fill_last and n == len(items) - 1:
                h = max(h, rect.bottom() + 1 - y)
            self.put(item, rect.x() + x, y, w, h)
            y += h + self.row_spacing


class Fill(Base):
    """One child over the whole area (windows, frames with one layout): several share it from the top, the last the rest."""

    def measure(self):
        hints = [self.hint(i) for i, _ in self.shown()]
        return max((s.width() for s in hints), default=0), sum(s.height() for s in hints)

    def place(self, rect):
        items = self.shown()
        y = rect.y()
        for n, (item, _) in enumerate(items):
            h = rect.bottom() + 1 - y if n == len(items) - 1 else self.hint(item).height()
            self.put(item, rect.x(), y, rect.width(), h)
            y += h


class Row(Base):
    """rowLayout, and the inside of every Grp: one row of columns."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.columns = 1
        self.widths, self.attaches, self.offsets = {}, {}, {}
        self.adjustable = 0
        self.row_attach = {}
        self.default_attach = None
        self.spacing = 0

    def column_widths(self, total=None):
        items = self._items
        out = []
        for n, item in enumerate(items, 1):
            hint = 0 if item.isEmpty() else self.hint(item).width()
            attach, offset = self.attaches.get(n), self.offsets.get(n, 0)
            natural = hint + (2 * offset if attach == "both" else offset if attach else 0)
            out.append(self.widths.get(n, natural) if not item.isEmpty() else 0)
        if total is not None and 0 < self.adjustable <= len(out):
            out[self.adjustable - 1] = max(total - self.spacing * max(len(out) - 1, 0) - (sum(out) - out[self.adjustable - 1]), 0)
        return out

    def measure(self):
        heights = [self.hint(i).height() for i, _ in self.shown()]
        widths = self.column_widths()
        return sum(widths) + self.spacing * max(len(widths) - 1, 0), max(heights, default=0)

    def place(self, rect):
        x = rect.x()
        for n, (item, width) in enumerate(zip(self._items, self.column_widths(rect.width())), 1):
            if item.isEmpty():
                x += width
                continue
            hint = self.hint(item)
            attach = self.attaches.get(n) or ("both" if n == self.adjustable else self.default_attach)
            dx, w = spread(attach, self.offsets.get(n, 0), width, hint.width())
            how, off = self.row_attach.get(n, ("", 0))
            h = min(hint.height(), rect.height())
            y = rect.y() + (rect.height() - h) // 2
            if how == "both":
                y, h = rect.y() + off, rect.height() - 2 * off
            elif how == "top":
                y = rect.y() + off
            elif how == "bottom":
                y = rect.bottom() + 1 - off - h
            self.put(item, x + dx, y, w, h)
            x += width + self.spacing


class RowColumn(Base):
    """rowColumnLayout: a fixed number of columns filled row by row, or of rows filled column by column."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.columns, self.rows = 0, 0
        self.widths, self.attaches, self.offsets = {}, {}, {}
        self.heights, self.row_attach = {}, {}
        self.column_spacing, self.row_spacing, self.row_offsets = {}, {}, {}
        self.adjustable = 0

    def cells(self):
        out = []
        for n, (item, _) in enumerate(self.shown()):
            if self.columns:
                out.append((item, n % self.columns, n // self.columns))
            else:
                rows = self.rows or 1
                out.append((item, n // rows, n % rows))
        return out

    def extents(self, total=None):
        cells = self.cells()
        columns = max([c for _, c, _ in cells], default=-1) + 1
        rows = max([r for _, _, r in cells], default=-1) + 1
        widths, heights = [0] * columns, [0] * rows
        for item, c, r in cells:
            hint = self.hint(item)
            attach, offset = self.attaches.get(c + 1, (None, 0))
            widths[c] = max(widths[c], hint.width() + (2 * offset if attach == "both" else offset if attach else 0))
            how, off = self.row_attach.get(r + 1, (None, 0))
            heights[r] = max(heights[r], hint.height() + (2 * off if how == "both" else off if how else 0))
        widths = [self.widths.get(c + 1, w) for c, w in enumerate(widths)]
        heights = [self.heights.get(r + 1, h) for r, h in enumerate(heights)]
        gaps = [self.column_spacing.get(c + 1, 0) for c in range(columns)]
        row_gaps = [self.row_spacing.get(r + 1, 0) for r in range(rows)]
        if total is not None and 0 < self.adjustable <= columns:
            widths[self.adjustable - 1] = max(total - sum(gaps) - (sum(widths) - widths[self.adjustable - 1]), 0)
        return cells, widths, heights, gaps, row_gaps

    def measure(self):
        _, widths, heights, gaps, row_gaps = self.extents()
        return sum(widths) + sum(gaps), sum(heights) + sum(row_gaps)

    def place(self, rect):
        cells, widths, heights, gaps, row_gaps = self.extents(rect.width())
        for item, c, r in cells:
            hint = self.hint(item)
            x = rect.x() + sum(widths[:c]) + sum(gaps[: c + 1])
            y = rect.y() + sum(heights[:r]) + sum(row_gaps[: r + 1])
            attach, offset = self.attaches.get(c + 1, ("both", 0))
            dx, w = spread(attach, offset, widths[c], hint.width())
            how, off = self.row_attach.get(r + 1, ("both" if r + 1 in self.heights else "", 0))
            h, dy = hint.height(), 0
            if how == "both":
                h, dy = heights[r] - 2 * off, off
            elif how == "bottom":
                dy = heights[r] - off - h
            elif how == "top":
                dy = off
            self.put(item, x + dx, y + dy, w, h)


class Grid(Base):
    """gridLayout: equal cells, left to right."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.columns, self.rows = 0, 1
        self.cell_w, self.cell_h = 35, 35
        self.auto_grow, self.resizable = True, False

    def shape(self, count):
        columns = self.columns or max(count, 1)
        rows = max((count + columns - 1) // columns, self.rows if self.columns == 0 or not self.auto_grow else 1)
        return columns, rows

    def measure(self):
        columns, rows = self.shape(len(self.shown()))
        return columns * self.cell_w, rows * self.cell_h

    def place(self, rect):
        items = self.shown()
        columns = self.shape(len(items))[0]
        if self.resizable and self.cell_w:
            columns = max(rect.width() // self.cell_w, 1)
        for n, (item, _) in enumerate(items):
            self.put(item, rect.x() + (n % columns) * self.cell_w, rect.y() + (n // columns) * self.cell_h, self.cell_w, self.cell_h)


class Flow(Base):
    """flowLayout and shelfLayout: one after the other, wrapping when asked."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.spacing_x, self.wrap, self.vertical = 0, False, False
        self.cell = None

    def hint(self, item):
        return QtCore.QSize(*self.cell) if self.cell else super().hint(item)

    def measure(self):
        hints = [self.hint(i) for i, _ in self.shown()]
        gaps = self.spacing_x * max(len(hints) - 1, 0)
        if self.vertical:
            return max((s.width() for s in hints), default=0), sum(s.height() for s in hints) + gaps
        return sum(s.width() for s in hints) + gaps, max((s.height() for s in hints), default=0)

    def place(self, rect):
        along = cross = line = 0
        room = rect.height() if self.vertical else rect.width()
        for item, _ in self.shown():
            hint = self.hint(item)
            w, h = hint.width(), hint.height()
            step, thick = (h, w) if self.vertical else (w, h)
            if self.wrap and along and along + step > room:
                along, cross, line = 0, cross + line, 0
            x, y = (cross, along) if self.vertical else (along, cross)
            self.put(item, rect.x() + x, rect.y() + y, w, h)
            along += step + self.spacing_x
            line = max(line, thick)


SIDES = ("left", "right", "top", "bottom")
OPPOSITE = {"left": "right", "right": "left", "top": "bottom", "bottom": "top"}


class Form(Base):
    """formLayout. Every edge is a line a * extent + b in the form's width or height, so the same attachments give both
    the geometry and the smallest form that fits them."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.divisions = 100
        self.attachments = {}  # widget: {side: (kind, offset, other widget or position)}

    def attach(self, widget, side, kind, offset=0, other=None):
        edges = self.attachments.setdefault(widget, {})
        if kind == "none":
            edges.pop(side, None)
        else:
            edges[side] = (kind, offset, other)
        self.invalidate()

    def forget(self, widget):
        self.attachments.pop(widget, None)
        for edges in self.attachments.values():
            for side in [s for s, (_, _, other) in edges.items() if other is widget]:
                del edges[side]

    def _solve(self, low, high):
        hints = {}
        for item, widget in self.shown():
            hints[widget] = (self.hint(item).width() if low == "left" else self.hint(item).height())
        done, busy = {}, set()

        def attached(widget, side):
            kind, offset, other = self.attachments.get(widget, {}).get(side, ("none", 0, None))
            start = side == low
            sign = 1 if start else -1
            if kind == "form":
                return (0.0, offset) if start else (1.0, -offset)
            if kind == "oppositeForm":
                return (1.0, offset) if start else (0.0, -offset)
            if kind == "position":
                return other / self.divisions, sign * offset
            if kind in ("control", "oppositeControl"):
                if other not in hints:
                    return None
                facing = (OPPOSITE[side] if kind == "control" else side)
                a, b = edge(other, facing)
                return a, b + sign * offset
            return None

        def edge(widget, side):
            key = (widget, side)
            if key in done:
                return done[key]
            if key in busy:
                return 0.0, 0.0
            busy.add(key)
            value = attached(widget, side)
            if value is None:
                far = attached(widget, OPPOSITE[side])
                step = float(hints[widget]) if side == high else -float(hints[widget])
                if far is None:
                    far, step = (0.0, 0.0), max(step, 0.0)
                value = far[0], far[1] + step
            busy.discard(key)
            done[key] = value
            return value

        return {w: (edge(w, low), edge(w, high)) for w in hints}, hints

    def _needed(self, low, high):
        edges, hints = self._solve(low, high)
        need = 0.0
        for widget, ((a0, b0), (a1, b1)) in edges.items():
            if a1 - a0 > 1e-9:
                need = max(need, (hints[widget] - (b1 - b0)) / (a1 - a0))
            if a1 < 1 - 1e-9:
                need = max(need, b1 / (1 - a1))
            if a0 > 1e-9:
                need = max(need, -b0 / a0)
        return need

    def measure(self):
        return self._needed("left", "right"), self._needed("top", "bottom")

    def place(self, rect):
        xs = self._solve("left", "right")[0]
        ys = self._solve("top", "bottom")[0]
        for item, widget in self.shown():
            x0, x1 = (a * rect.width() + b for a, b in xs[widget])
            y0, y1 = (a * rect.height() + b for a, b in ys[widget])
            self.put(item, rect.x() + round(x0), rect.y() + round(y0), round(x1) - round(x0), round(y1) - round(y0))


class Holder(QtWidgets.QWidget):
    """The widget a layout fills. Its hint is the layout's, with the sizes the width and height flags set."""

    resized = QtCore.Signal()

    def resizeEvent(self, event):
        super().resizeEvent(event)
        self.resized.emit()


def add(layout, widget):
    layout.addWidget(widget)


def remove(layout, widget):
    if layout is not None and isValid(layout):
        layout.removeWidget(widget)
        if isinstance(layout, Form):
            layout.forget(widget)
