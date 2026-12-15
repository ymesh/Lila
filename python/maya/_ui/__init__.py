"""Maya's UI commands on Qt. maya._cmdsui loads the command modules; this holds what other parts of the package look up."""

# First: the command modules import this package's parts, and need cmds under way.
from maya import cmds  # noqa: F401

from .core import find_widget, full_name, main_window, on_deleted, set_main_window  # noqa: F401

# MEL's global variables that name parts of the UI.
GLOBALS = {
    "$gMainWindow": "MayaWindow",
    "$gShelfTopLevel": "ShelfLayout",
    "$gMainProgressBar": "mainProgressBar",
    "$gChannelBoxName": "mainChannelBox",
    "$gMainPane": "viewPanes",
    "$gPlayBackSlider": "timeSlider",
    "$gSelectedAnimLayers": [],
}
