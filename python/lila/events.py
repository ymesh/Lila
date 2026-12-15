"""Lila's event bus: call a function when the scene is saved, the selection or time changes, a mode switches, ...

    from lila import events

    def saved(e):
        print("saved", e["path"])

    sub = events.subscribe("sceneSaved", saved)
    events.unsubscribe(sub)

The handler gets a dict {"event", "path", "paths", "name", "node", "time", "key"}; which fields mean something depends on the event.
"workspaceChanged" gives the new folder in "path" (empty when closed) and the old one in "paths"; "prefChanged" gives the
pref file in "name" and the key in "key" (empty when the whole file may have changed).
Subscriptions made while an extension loads belong to it and go when it unloads. "startupComplete" is sent once, when
the window is shown, its layout restored and the extensions loaded. A subscriber arriving after that is called at once.
"""

from . import ui as _ui

__all__ = ["subscribe", "unsubscribe", "names", "when_ready"]


def subscribe(event, fn, owner=None):
    """Call fn(data) on each `event` (see names()). Returns an id for unsubscribe."""
    return _ui._call("event.subscribe", [fn], event=event, owner=_ui._owner(owner))


def unsubscribe(id):
    """False when id is not subscribed."""
    return _ui._call("event.unsubscribe", id=id)


def names():
    """Every event name."""
    return _ui._call("event.names")


def when_ready(fn, owner=None):
    """Call fn() once the window, its layout and the extensions are ready, or at the next idle moment when they already are.
    The place for UI work from userSetup.py or an extension's initialize_extension(). Returns an id for unsubscribe."""
    return subscribe("startupComplete", lambda _event: fn(), owner=owner)
