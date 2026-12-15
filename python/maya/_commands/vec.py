"""Vectors and row-major 4x4 matrices (Maya's order) as plain lists."""

import math

IDENTITY = [1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0]


def sub(a, b):
    return [x - y for x, y in zip(a, b)]


def scale(a, s):
    return [x * s for x in a]


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def length(a):
    return math.sqrt(dot(a, a))


def normal(a):
    n = length(a)
    return [x / n for x in a] if n > 1e-12 else [0.0] * len(a)


def mul(a, b):
    return [sum(a[r * 4 + k] * b[k * 4 + c] for k in range(4)) for r in range(4) for c in range(4)]


def rotation_only(m):
    """The matrix's rotation, scale and translation taken out."""
    x, y = normal(m[0:3]), m[4:7]
    y = normal(sub(y, scale(x, dot(x, y))))
    z = cross(x, y)
    if dot(z, m[8:11]) < 0:
        z = scale(z, -1.0)
    return [*x, 0.0, *y, 0.0, *z, 0.0, 0.0, 0.0, 0.0, 1.0]


def transpose3(m):
    return [m[0], m[4], m[8], 0.0, m[1], m[5], m[9], 0.0, m[2], m[6], m[10], 0.0, 0.0, 0.0, 0.0, 1.0]


def euler_xyz(m):
    """Degrees, X applied first."""
    sy = max(-1.0, min(1.0, -m[2]))
    y = math.asin(sy)
    if abs(sy) < 0.9999999:
        x, z = math.atan2(m[6], m[10]), math.atan2(m[1], m[0])
    else:
        x, z = math.atan2(-m[9], m[5]), 0.0
    return [math.degrees(v) for v in (x, y, z)]
