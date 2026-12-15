import importlib

import maya


def __getattr__(name):
    if name == "mayaMixin":
        return importlib.import_module("maya.app.general.mayaMixin")
    raise maya.unsupported_member("app.general", name)
