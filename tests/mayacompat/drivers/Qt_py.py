import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _kit as kit  # noqa: E402
from maya import cmds  # noqa: E402


def imports(root):
    from Qt import QtCore, QtWidgets  # the one Lila bundles

    assert QtWidgets.QPushButton and QtCore.Qt.AlignCenter


def main_window(root):
    import maya.OpenMayaUI as omui
    from Qt import QtCompat, QtWidgets

    pointer = omui.MQtUtil.mainWindow()
    window = QtCompat.wrapInstance(int(pointer), QtWidgets.QWidget)
    dialog = QtWidgets.QDialog(window)
    dialog.show()
    kit.close_windows()


STEPS = [imports, main_window]
