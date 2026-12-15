"""Time, angles and distances, with the unit the user works in."""

import math

from .core import Api, cmds, is_number, unsupported


class _Unit(Api):
    _perbase = {}

    def __init__(self, value=0.0, unit=None):
        if isinstance(value, _Unit):
            unit, value = value.unit if unit is None else unit, value.value
        self.unit = self.uiUnit() if unit is None else int(unit)
        self.value = float(value)

    @classmethod
    def _factor(cls, unit):
        f = cls._perbase.get(unit)
        if f is None:
            raise unsupported(f"{cls.__name__} unit {unit}")
        return f

    def asUnits(self, unit):
        return self.value if unit == self.unit else self.value * self._factor(self.unit) / self._factor(unit)

    def _copy(self, value):
        r = type(self).__new__(type(self))
        r.value, r.unit = value, self.unit
        return r

    def __copy__(self):
        return self._copy(self.value)

    def __deepcopy__(self, memo):
        return self._copy(self.value)

    def __float__(self):
        return self.value

    def __repr__(self):
        return f"maya.api.OpenMaya.{type(self).__name__}({self.value!r}, {self.unit})"

    def __str__(self):
        return str(self.value)

    def _other(self, o):
        if isinstance(o, type(self)._family):
            return o.asUnits(self.unit)
        return float(o) if is_number(o) else None

    def _compare(self, o, test):
        v = self._other(o)
        return NotImplemented if v is None else test(self.value, v)

    def __eq__(self, o):
        return self._compare(o, lambda a, b: a == b)

    def __ne__(self, o):
        return self._compare(o, lambda a, b: a != b)

    def __lt__(self, o):
        return self._compare(o, lambda a, b: a < b)

    def __le__(self, o):
        return self._compare(o, lambda a, b: a <= b)

    def __gt__(self, o):
        return self._compare(o, lambda a, b: a > b)

    def __ge__(self, o):
        return self._compare(o, lambda a, b: a >= b)

    __hash__ = object.__hash__


_ANGLE = {"radian": 1, "rad": 1, "degree": 2, "deg": 2, "minute": 3, "min": 3, "second": 4, "sec": 4}


class MAngle(_Unit):
    kInvalid, kRadians, kDegrees, kAngMinutes, kAngSeconds, kLast = range(6)
    _perbase = {1: 1.0, 2: math.pi / 180, 3: math.pi / 10800, 4: math.pi / 648000}

    def __init__(self, value=0.0, unit=1):
        super().__init__(value, value.unit if isinstance(value, _Unit) else unit)

    def asRadians(self):
        return self.asUnits(1)

    def asDegrees(self):
        return self.asUnits(2)

    def asAngMinutes(self):
        return self.asUnits(3)

    def asAngSeconds(self):
        return self.asUnits(4)

    @classmethod
    def internalUnit(cls):
        return 1

    @classmethod
    def uiUnit(cls):
        return _ANGLE[cmds.currentUnit(query=True, angle=True)]

    @classmethod
    def setUIUnit(cls, unit):
        cmds.currentUnit(angle={1: "radian", 2: "degree", 3: "minute", 4: "second"}[unit])

    @classmethod
    def internalToUI(cls, v):
        return v / cls._factor(cls.uiUnit())

    @classmethod
    def uiToInternal(cls, v):
        return v * cls._factor(cls.uiUnit())


_DISTANCE = {
    "inch": 1, "in": 1, "foot": 2, "ft": 2, "yard": 3, "yd": 3, "mile": 4, "mi": 4,
    "millimeter": 5, "mm": 5, "centimeter": 6, "cm": 6, "kilometer": 7, "km": 7, "meter": 8, "m": 8,
}  # fmt: skip


class MDistance(_Unit):
    kInvalid, kInches, kFeet, kYards, kMiles, kMillimeters, kCentimeters, kKilometers, kMeters, kLast = range(10)
    _perbase = {1: 2.54, 2: 30.48, 3: 91.44, 4: 160934.4, 5: 0.1, 6: 1.0, 7: 100000.0, 8: 100.0}

    def __init__(self, value=0.0, unit=6):
        super().__init__(value, value.unit if isinstance(value, _Unit) else unit)

    def asInches(self):
        return self.asUnits(1)

    def asFeet(self):
        return self.asUnits(2)

    def asYards(self):
        return self.asUnits(3)

    def asMiles(self):
        return self.asUnits(4)

    def asMillimeters(self):
        return self.asUnits(5)

    def asCentimeters(self):
        return self.asUnits(6)

    def asKilometers(self):
        return self.asUnits(7)

    def asMeters(self):
        return self.asUnits(8)

    @classmethod
    def internalUnit(cls):
        return 6

    @classmethod
    def uiUnit(cls):
        return _DISTANCE[cmds.currentUnit(query=True, linear=True)]

    @classmethod
    def setUIUnit(cls, unit):
        cmds.currentUnit(linear={1: "in", 2: "ft", 3: "yd", 4: "mi", 5: "mm", 6: "cm", 7: "km", 8: "m"}[unit])

    @classmethod
    def internalToUI(cls, v):
        return v / cls._factor(cls.uiUnit())

    @classmethod
    def uiToInternal(cls, v):
        return v * cls._factor(cls.uiUnit())


# Unit number, currentUnit name and frames per second, in the API's order from kGames on.
_RATES = [
    (5, "game", 15.0), (6, "film", 24.0), (7, "pal", 25.0), (8, "ntsc", 30.0), (9, "show", 48.0), (10, "palf", 50.0),
    (11, "ntscf", 60.0), (12, "2fps", 2.0), (13, "3fps", 3.0), (14, "4fps", 4.0), (15, "5fps", 5.0), (16, "6fps", 6.0),
    (17, "8fps", 8.0), (18, "10fps", 10.0), (19, "12fps", 12.0), (20, "16fps", 16.0), (21, "20fps", 20.0), (22, "40fps", 40.0),
    (23, "75fps", 75.0), (24, "80fps", 80.0), (25, "100fps", 100.0), (26, "120fps", 120.0), (27, "125fps", 125.0),
    (28, "150fps", 150.0), (29, "200fps", 200.0), (30, "240fps", 240.0), (31, "250fps", 250.0), (32, "300fps", 300.0),
    (33, "375fps", 375.0), (34, "400fps", 400.0), (35, "500fps", 500.0), (36, "600fps", 600.0), (37, "750fps", 750.0),
    (38, "1200fps", 1200.0), (39, "1500fps", 1500.0), (40, "2000fps", 2000.0), (41, "3000fps", 3000.0), (42, "6000fps", 6000.0),
    (43, "23.976fps", 24000 / 1001), (44, "29.97fps", 30000 / 1001), (45, "29.97df", 30000 / 1001),
    (46, "47.952fps", 48000 / 1001), (47, "59.94fps", 60000 / 1001), (48, "44100fps", 44100.0), (49, "48000fps", 48000.0),
    (50, "90fps", 90.0),
]  # fmt: skip
_TIME_NAMES = {"hour": 1, "min": 2, "sec": 3, "millisec": 4, **{n: i for i, n, _ in _RATES}}
_TIME_ALIASES = {
    "15fps": 5, "24fps": 6, "25fps": 7, "30fps": 8, "48fps": 9, "50fps": 10, "60fps": 11,
    "games": 5, "gamesFrame": 5, "filmFrame": 6, "palFrame": 7, "ntscFrame": 8, "showScan": 9, "palField": 10, "ntscField": 11,
    "minutes": 2, "seconds": 3, "milliseconds": 4, "hours": 1, "29.97dfps": 45,
}  # fmt: skip


def time_unit(name):
    u = _TIME_NAMES.get(name, _TIME_ALIASES.get(name))
    if u is None:
        raise unsupported(f"MTime unit '{name}'")
    return u


class MTime(_Unit):
    _TICKS = 141120000
    _perbase = {1: 3600.0, 2: 60.0, 3: 1.0, 4: 0.001, **{i: 1.0 / f for i, _, f in _RATES}}
    kInvalid, kHours, kMinutes, kSeconds, kMilliseconds = range(5)
    kGames, kFilm, kPALFrame, kNTSCFrame, kShowScan, kPALField, kNTSCField = range(5, 12)
    kUserDef, kLast = 51, 52

    @classmethod
    def uiUnit(cls):
        return time_unit(cmds.currentUnit(query=True, time=True))

    @classmethod
    def setUIUnit(cls, unit):
        names = {v: k for k, v in _TIME_NAMES.items()}
        cmds.currentUnit(time=names[unit])

    @classmethod
    def ticksPerSecond(cls):
        return cls._TICKS

    def convert(self, unit):
        return self.asUnits(unit)

    def asUnits(self, unit):
        if unit == self.unit:
            return self.value
        v = self.value * self._factor(self.unit) / self._factor(unit)
        # Maya counts whole ticks, so a frame converts back to the same frame.
        r = round(v)
        return float(r) if abs(v - r) < 1e-9 * max(1.0, abs(v)) else v

    def __add__(self, o):
        v = self._other(o)
        return NotImplemented if v is None else self._copy(self.value + v)

    __radd__ = __add__

    def __sub__(self, o):
        v = self._other(o)
        return NotImplemented if v is None else self._copy(self.value - v)

    def __mul__(self, k):
        return self._copy(self.value * k) if is_number(k) else NotImplemented

    __rmul__ = __mul__

    def __truediv__(self, k):
        return self._copy(self.value / k) if is_number(k) else NotImplemented

    def __iadd__(self, o):
        self.value += self._other(o)
        return self

    def __isub__(self, o):
        self.value -= self._other(o)
        return self

    def __imul__(self, k):
        self.value *= k
        return self

    def __itruediv__(self, k):
        self.value /= k
        return self

    def __neg__(self):
        return self._copy(-self.value)


for _i, _n, _f in _RATES[7:38]:
    setattr(MTime, "k" + _n.upper(), _i)
MTime.k23_976FPS, MTime.k29_97FPS, MTime.k29_97DF, MTime.k47_952FPS, MTime.k59_94FPS = range(43, 48)
MTime.k44100FPS, MTime.k48000FPS, MTime.k90FPS = 48, 49, 50

for _c in (MAngle, MDistance, MTime):
    _c._family = _c


def seconds(t):
    """A time in seconds; a bare number is in the user's unit."""
    return t.asUnits(3) if isinstance(t, MTime) else MTime(t).asUnits(3)


def ui_time(t):
    """A time in the user's unit, as commands take it."""
    return t.asUnits(MTime.uiUnit()) if isinstance(t, MTime) else float(t)


def angle_ui():
    """Radians per user unit."""
    return MAngle._factor(MAngle.uiUnit())


def distance_ui():
    """Centimetres per user unit."""
    return MDistance._factor(MDistance.uiUnit())
