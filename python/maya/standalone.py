"""maya.standalone: a Lila script is already inside a running Lila, so there is nothing to start or stop."""


def initialize(name="python"):
    """Loads the commands; lilabatch and Lila are initialized before any script runs."""
    from maya import cmds  # noqa: F401


def uninitialize():
    pass


def __getattr__(name):
    import maya

    raise maya.unsupported_member("standalone", name)
