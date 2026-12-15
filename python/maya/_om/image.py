"""MImage: an 8-bit RGBA image in memory, read from and written to files."""

import os

import maya

from .core import Api, ns1, ns2

_FORMATS = {"jpg": "JPG", "jpeg": "JPG", "png": "PNG", "bmp": "BMP", "tif": "TIFF", "tiff": "TIFF", "tga": "TGA", "gif": "GIF", "xpm": "XPM"}


class MImage(Api):
    kUnknown, kByte, kFloat = 0, 1, 2
    kNoFormat, kDepthFloat = 0, 1

    def __init__(self):
        from PySide6 import QtGui

        self._q = QtGui.QImage()

    def _set(self, image):
        from PySide6 import QtGui

        self._q = image.convertToFormat(QtGui.QImage.Format_RGBA8888)
        return self

    def create(self, width, height, channels=4, type=1):
        from PySide6 import QtGui

        if channels != 4 or type != MImage.kByte:
            raise maya.unsupported("OpenMaya.MImage.create other than 4 channels of bytes")
        image = QtGui.QImage(int(width), int(height), QtGui.QImage.Format_RGBA8888)
        image.fill(0)
        self._q = image

    def readFromFile(self, path, type=1):
        from PySide6 import QtGui

        image = QtGui.QImage(os.fspath(path))
        if image.isNull():
            raise RuntimeError(f"(kFailure): Unable to read the image '{path}'")
        if type != MImage.kByte:
            raise maya.unsupported("OpenMaya.MImage.readFromFile as floats")
        self._set(image)

    def writeToFile(self, path, outputFormat="iff"):
        kind = _FORMATS.get(str(outputFormat).lower().lstrip("."))
        if kind is None:
            raise maya.unsupported(f"OpenMaya.MImage.writeToFile as '{outputFormat}'")
        if self._q.isNull() or not self._q.save(os.fspath(path), kind):
            raise RuntimeError(f"(kFailure): Unable to write the image '{path}'")

    def resize(self, width, height, preserveAspectRatio=True):
        from PySide6 import QtCore

        mode = QtCore.Qt.KeepAspectRatio if preserveAspectRatio else QtCore.Qt.IgnoreAspectRatio
        self._set(self._q.scaled(int(width), int(height), mode, QtCore.Qt.SmoothTransformation))

    def getSize(self, *out):
        size = [self._q.width(), self._q.height()]
        if out:
            for ptr, v in zip(out, size):
                ptr.set(v)
            return None
        return size

    def verticalFlip(self):
        self._set(self._q.mirrored(False, True))

    def isRGBA(self):
        return True

    def depth(self):
        return 4

    def pixelType(self):
        return MImage.kByte

    def release(self):
        self.__init__()

    def haveDepth(self):
        return False


class _MImage1(MImage):
    _ns = ns1


_MImage1.__name__ = _MImage1.__qualname__ = "MImage"
ns2.MImage = MImage
ns1.MImage = _MImage1
