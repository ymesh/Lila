"""PySide2 and shiboken2 for tools of the Qt 5 years: the bundled PySide6 under the old names.

Classes Qt 6 moved to another module are found where Qt 5 had them, and small stand-ins cover what it renamed. What Qt 6
removed for good is an unsupported error.
"""

import importlib
import importlib.machinery
import sys
import types

import maya

VERSION = "5.15.2"
MODULES = ("QtCore", "QtGui", "QtWidgets", "QtNetwork", "QtOpenGL", "QtPrintSupport", "QtSql", "QtSvg", "QtUiTools", "QtXml", "QtConcurrent")

# Qt 5 module: names that live in another module in Qt 6.
MOVED = {
    "QtWidgets": {n: "QtGui" for n in ("QAction", "QActionGroup", "QShortcut", "QUndoStack", "QUndoCommand", "QUndoGroup")},
}


# Names that mean something else, or nothing, under PySide6: what _methods and _extras add, and the version.
QT5_MEMBERS = {"desktop", "delta", "globalPos", "setMargin", "setTabStopWidth", "tabStopWidth", "setWeight", "setFilterRegExp", "grabWidget", "MidButton",
               "MatchRegExp", "TextColorRole", "BackgroundColorRole", "Background", "Foreground", "HighQualityAntialiasing", "qVersion", "__version__",
               "__version_info__", "qApp"}


class UnsupportedModule(maya.LilaUnsupportedError, ImportError):
    """A PySide2 module with no counterpart here. Also an ImportError, so tools with a fallback use it."""


def _regexp(QtCore):
    Regex = QtCore.QRegularExpression

    class QRegExp:
        """Qt 5's regular expression, on QRegularExpression."""

        RegExp, Wildcard, FixedString, RegExp2, WildcardUnix = range(5)

        def __init__(self, pattern="", cs=QtCore.Qt.CaseSensitive, syntax=0):
            if isinstance(pattern, QRegExp):
                pattern, cs, syntax = pattern._pattern, pattern._cs, pattern._syntax
            self._pattern, self._cs, self._syntax = pattern, cs, syntax
            self._minimal = False
            self._match = None

        def expression(self):
            """The QRegularExpression this stands for."""
            text = self._pattern
            if self._syntax in (QRegExp.Wildcard, QRegExp.WildcardUnix):
                text = Regex.wildcardToRegularExpression(text, Regex.UnanchoredWildcardConversion)
            elif self._syntax == QRegExp.FixedString:
                text = Regex.escape(text)
            options = Regex.NoPatternOption
            if self._cs == QtCore.Qt.CaseInsensitive:
                options |= Regex.CaseInsensitiveOption
            if self._minimal:
                options |= Regex.InvertedGreedinessOption
            return Regex(text, options)

        def _found(self):
            return self._match is not None and self._match.hasMatch()

        def pattern(self):
            return self._pattern

        def setPattern(self, pattern):
            self._pattern = pattern

        def caseSensitivity(self):
            return self._cs

        def setCaseSensitivity(self, cs):
            self._cs = cs

        def patternSyntax(self):
            return self._syntax

        def setPatternSyntax(self, syntax):
            self._syntax = syntax

        def setMinimal(self, on):
            self._minimal = on

        def isMinimal(self):
            return self._minimal

        def isValid(self):
            return self.expression().isValid()

        def isEmpty(self):
            return not self._pattern

        def indexIn(self, text, offset=0):
            self._match = self.expression().match(text, offset)
            return self.pos()

        def lastIndexIn(self, text, offset=-1):
            start = len(text) + offset + 1 if offset < 0 else offset
            for at in range(min(start, len(text)), -1, -1):
                found = self.expression().match(text, at, Regex.NormalMatch, Regex.AnchorAtOffsetMatchOption)
                if found.hasMatch():
                    self._match = found
                    return at
            self._match = None
            return -1

        def exactMatch(self, text):
            expr = self.expression()
            self._match = Regex(Regex.anchoredPattern(expr.pattern()), expr.patternOptions()).match(text)
            return self._match.hasMatch()

        def matchedLength(self):
            return self._match.capturedLength(0) if self._found() else -1

        def cap(self, n=0):
            return self._match.captured(n) if self._found() else ""

        def capturedTexts(self):
            return self._match.capturedTexts() if self._found() else []

        def captureCount(self):
            return self.expression().captureCount()

        def pos(self, n=0):
            return self._match.capturedStart(n) if self._found() else -1

        def __eq__(self, other):
            return isinstance(other, QRegExp) and (self._pattern, self._cs, self._syntax) == (other._pattern, other._cs, other._syntax)

        def __hash__(self):
            return hash(self._pattern)

        @staticmethod
        def escape(text):
            return Regex.escape(text)

    return QRegExp


def _desktop(QtCore, QtGui):
    screens = QtGui.QGuiApplication.screens
    primary = QtGui.QGuiApplication.primaryScreen

    class QDesktopWidget:
        """The screen queries Qt 5's desktop widget answered, on QScreen."""

        def _screen(self, which=-1):
            if isinstance(which, QtCore.QPoint):
                return QtGui.QGuiApplication.screenAt(which) or primary()
            if hasattr(which, "screen"):
                return which.screen()
            if isinstance(which, int) and 0 <= which < len(screens()):
                return screens()[which]
            return primary()

        def screenGeometry(self, which=-1):
            return self._screen(which).geometry()

        def availableGeometry(self, which=-1):
            return self._screen(which).availableGeometry()

        def screenCount(self):
            return len(screens())

        numScreens = screenCount

        def primaryScreen(self):
            return screens().index(primary())

        def screenNumber(self, which=-1):
            return screens().index(self._screen(which))

        def geometry(self):
            return primary().virtualGeometry()

        rect = geometry

        def screen(self, which=-1):
            return self

        def width(self):
            return self.geometry().width()

        def height(self):
            return self.geometry().height()

        def logicalDpiX(self):
            return round(primary().logicalDotsPerInchX())

        def logicalDpiY(self):
            return round(primary().logicalDotsPerInchY())

        def devicePixelRatio(self):
            return primary().devicePixelRatio()

    return QDesktopWidget


def _validator(QtCore, QtGui, regexp):
    class QRegExpValidator(QtGui.QRegularExpressionValidator):
        def __init__(self, pattern=None, parent=None):
            if isinstance(pattern, QtCore.QObject):
                pattern, parent = None, pattern
            super().__init__(parent)
            self.setRegExp(pattern or regexp())

        def setRegExp(self, pattern):
            self._exp = pattern
            self.setRegularExpression(pattern.expression())

        def regExp(self):
            return self._exp

    return QRegExpValidator


def _absent(cls, name, value):
    if not hasattr(cls, name):
        setattr(cls, name, value)


_patched = False


def _methods():
    """Members Qt 6 dropped, added where PySide6 has none, QFont.setWeight taking Qt 5's numbers as well, and QLabel.setPixmap a path."""
    global _patched
    if _patched:
        return
    _patched = True
    from PySide6 import QtCore, QtGui, QtWidgets

    Qt, QPalette = QtCore.Qt, QtGui.QPalette
    desktop = _desktop(QtCore, QtGui)
    _absent(QtWidgets.QApplication, "desktop", staticmethod(lambda: desktop()))
    _absent(QtGui.QFontMetrics, "width", lambda self, text, length=-1: self.horizontalAdvance(text, length))
    _absent(QtGui.QFontMetricsF, "width", lambda self, text: self.horizontalAdvance(text))
    _absent(QtGui.QWheelEvent, "delta", lambda self: self.angleDelta().y() or self.angleDelta().x())
    _absent(QtGui.QWheelEvent, "pos", lambda self: self.position().toPoint())
    _absent(QtGui.QWheelEvent, "globalPos", lambda self: self.globalPosition().toPoint())
    _absent(QtWidgets.QLayout, "setMargin", lambda self, m: self.setContentsMargins(m, m, m, m))
    for edit in (QtWidgets.QTextEdit, QtWidgets.QPlainTextEdit):
        _absent(edit, "setTabStopWidth", lambda self, w: self.setTabStopDistance(w))
        _absent(edit, "tabStopWidth", lambda self: int(self.tabStopDistance()))

    set_weight = QtGui.QFont.setWeight

    def weight(self, value):
        # Qt 5's scale runs 0 to 99 with 50 as normal and 75 as bold.
        if isinstance(value, int) and not isinstance(value, QtGui.QFont.Weight):
            value = min(QtGui.QFont.Weight, key=lambda w, steps=(0, 12, 25, 50, 57, 63, 75, 81, 87): abs(steps[int(w.value) // 100 - 1] - value))
        set_weight(self, value)

    QtGui.QFont.setWeight = weight

    def set_filter(self, pattern):
        if isinstance(pattern, str):
            self.setFilterRegularExpression(pattern)
        else:
            self.setFilterRegularExpression(pattern.expression())

    _absent(QtCore.QSortFilterProxyModel, "setFilterRegExp", set_filter)
    _absent(Qt, "MidButton", Qt.MiddleButton)
    _absent(Qt, "MatchRegExp", Qt.MatchRegularExpression)
    _absent(Qt, "TextColorRole", Qt.ForegroundRole)
    _absent(Qt, "BackgroundColorRole", Qt.BackgroundRole)
    _absent(QPalette, "Background", QPalette.Window)
    _absent(QPalette, "Foreground", QPalette.WindowText)
    _absent(QtGui.QPainter, "HighQualityAntialiasing", QtGui.QPainter.Antialiasing)
    _absent(QtGui.QPixmap, "grabWidget", staticmethod(lambda w, *area: w.grab(*area)))

    set_pixmap = QtWidgets.QLabel.setPixmap

    def pixmap(self, value):
        # PySide2 made a pixmap from a file's path given in its place.
        set_pixmap(self, QtGui.QPixmap(value) if isinstance(value, str) else value)

    QtWidgets.QLabel.setPixmap = pixmap


_made = {}


def _extras(module):
    """The stand-ins a Qt 5 module has beyond its PySide6 one."""
    if module in _made:
        return _made[module]
    from PySide6 import QtCore, QtGui

    made = {}
    if module == "QtCore":
        made = {"QRegExp": _regexp(QtCore), "qVersion": lambda: VERSION, "__version__": VERSION, "__version_info__": (5, 15, 2)}
    elif module == "QtGui":
        made = {"QMatrix": QtGui.QTransform, "QRegExpValidator": _validator(QtCore, QtGui, _extras("QtCore")["QRegExp"])}
    elif module == "QtWidgets":
        made = {"QDesktopWidget": _desktop(QtCore, QtGui)}
    _made[module] = made
    return made


class _Module(types.ModuleType):
    """A PySide2 module: members come from its PySide6 one, the modules classes moved to, and the stand-ins."""

    def __getattr__(self, name):
        if name.startswith("__") and name not in ("__all__", "__version__", "__version_info__"):
            raise AttributeError(name)
        short = self.__name__.rpartition(".")[2]
        target = importlib.import_module("PySide6." + short)
        extras, moved = _extras(short), MOVED.get(short, {})
        if name == "__all__":
            names = {n for n in dir(target) if not n.startswith("_")} | set(extras) | set(moved)
            return sorted(n for n in names if not n.startswith("__"))
        if short == "QtWidgets" and name == "qApp":
            return target.QApplication.instance()
        if name in extras:
            return extras[name]
        if name in moved:
            target = importlib.import_module("PySide6." + moved[name])
        try:
            value = getattr(target, name)
        except AttributeError:
            raise maya.unsupported(f"PySide2.{short}.{name}", maya.UnsupportedName) from None
        setattr(self, name, value)
        return value

    def __dir__(self):
        return self.__getattr__("__all__")


class _Package(types.ModuleType):
    __version__ = VERSION
    __version_info__ = (5, 15, 2, "final", 0)

    def __getattr__(self, name):
        if name == "__all__":
            return list(MODULES)
        if name in MODULES or name == "shiboken2":
            return importlib.import_module("PySide2." + name)
        raise AttributeError(f"module 'PySide2' has no attribute {name!r}")


def _wrap_instance(address, base):
    """shiboken6's wrapInstance, for tools that pass the address as a string or a number-like object."""
    import shiboken6

    return shiboken6.wrapInstance(int(address), base)


class _Loader:
    def create_module(self, spec):
        if spec.name == "PySide2":
            return _Package(spec.name)
        return types.ModuleType(spec.name) if spec.name.endswith("shiboken2") else _Module(spec.name)

    def exec_module(self, module):
        if module.__name__ == "PySide2":
            _methods()
        elif module.__name__.endswith("shiboken2"):
            import shiboken6

            module.__dict__.update({n: getattr(shiboken6, n) for n in dir(shiboken6) if not n.startswith("__")})
            module.__version__ = VERSION
            module.wrapInstance = _wrap_instance


class Finder:
    """On sys.meta_path: PySide2 and shiboken2 imports."""

    @staticmethod
    def find_spec(fullname, path=None, target=None):
        root, _, rest = fullname.partition(".")
        if root not in ("PySide2", "shiboken2"):
            return None
        if (root == "shiboken2" and rest) or (rest and rest != "shiboken2" and rest not in MODULES):
            raise maya.unsupported(f"module {fullname}", UnsupportedModule)
        return importlib.machinery.ModuleSpec(fullname, _Loader(), is_package=fullname == "PySide2")


def install():
    """Makes PySide2 and shiboken2 importable."""
    if Finder not in sys.meta_path:
        sys.meta_path.insert(0, Finder)
