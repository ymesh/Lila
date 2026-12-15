"""The MMessage family, over cmds.scriptJob and the om_callback primitives. A callback's last argument is its client data."""

import itertools
import re
import time
import traceback

import _lila

from .core import Api, cmds, prim, strings, unsupported
from .nodes import NodeRef, make_object, node_ref
from .plugs import plug_named
from .units import MTime

_live = {}
_ids = itertools.count(1)
_current = [0]


def _call(token, fn, *args):
    """Runs a callback as Maya does: an exception is printed, never passed to whoever triggered it."""
    before, _current[0] = _current[0], token
    try:
        return fn(*args)
    except Exception:
        _lila.write(3, traceback.format_exc())
        return None
    finally:
        _current[0] = before


def _keep(remove, node=None):
    token = next(_ids)
    _live[token] = (remove, node)
    return token


def _prim_callback(kind, make, ref=None):
    """Registers make(token) for a primitive's kind of event."""
    add, drop = prim("callback_add"), prim("callback_remove")
    token = next(_ids)
    handle = add(kind, make(token), *((ref.id, ref.shape) if ref is not None else ()))
    _live[token] = (lambda: drop(handle), ref)
    return token


def _job(make, **flags):
    token = next(_ids)
    key, value = next(iter(flags.items()))
    job = cmds.scriptJob(**{key: [value, make(token)]})
    from maya._commands import system

    system.hide_job(job)

    def remove():
        if cmds.scriptJob(exists=job):
            cmds.scriptJob(kill=job, force=True)

    _live[token] = (remove, None)
    return token


class MMessage(Api):
    kDefaultAction, kDoNotDoAction, kDoAction = range(3)

    @classmethod
    def removeCallback(cls, token):
        MCommandMessage._forget(int(token))
        held = _live.pop(int(token), None)
        if held is None:
            raise RuntimeError("(kInvalidParameter): No such callback")
        held[0]()

    @classmethod
    def removeCallbacks(cls, tokens):
        for t in list(tokens):
            cls.removeCallback(t)

    @classmethod
    def currentCallbackId(cls):
        return _current[0]

    @classmethod
    def nodeCallbacks(cls, obj):
        key = node_ref(obj).key()
        out = cls._ns.MCallbackIdArray()
        for t, (_, ref) in _live.items():
            if ref is not None and ref.key() == key:
                out.append(t)
        return out

    @classmethod
    def registeringCallableScript(cls):
        return False

    @classmethod
    def setRegisteringCallableScript(cls):
        return None


class MEventMessage(MMessage):
    @classmethod
    def addEventCallback(cls, event, fn, clientData=None):
        return _job(lambda t: lambda *a: _call(t, fn, clientData), event=event)

    @classmethod
    def getEventNames(cls):
        return strings(cmds.scriptJob(listEvents=True))


class MConditionMessage(MMessage):
    @classmethod
    def addConditionCallback(cls, name, fn, clientData=None):
        return _job(
            lambda t: lambda *a: _call(t, fn, bool(cmds.condition(name, query=True, state=True)), clientData), conditionChange=name
        )

    @classmethod
    def getConditionNames(cls):
        return strings(cmds.scriptJob(listConditions=True))

    @classmethod
    def getConditionState(cls, name):
        return bool(cmds.condition(name, query=True, state=True))


class MModelMessage(MMessage):
    kActiveListModified = 0

    @classmethod
    def addCallback(cls, message, fn, clientData=None):
        if message != cls.kActiveListModified:
            raise unsupported(f"MModelMessage.addCallback message {message}")
        return _job(lambda t: lambda *a: _call(t, fn, clientData), event="SelectionChanged")

    @classmethod
    def addPreSelectionChanged(cls, *args):
        raise unsupported("MModelMessage.addPreSelectionChanged")


class MSceneMessage(MMessage):
    _names = (
        "SceneUpdate BeforeNew AfterNew BeforeImport AfterImport BeforeOpen AfterOpen BeforeExport AfterExport BeforeSave AfterSave "
        "BeforeCreateReference AfterCreateReference BeforeRemoveReference AfterRemoveReference BeforeImportReference AfterImportReference "
        "BeforeExportReference AfterExportReference BeforeUnloadReference AfterUnloadReference BeforeLoadReference AfterLoadReference "
        "BeforeReference AfterReference BeforeSoftwareRender AfterSoftwareRender BeforeSoftwareFrameRender AfterSoftwareFrameRender "
        "SoftwareRenderInterrupted MayaInitialized MayaExiting BeforeNewCheck BeforeOpenCheck BeforeSaveCheck BeforeImportCheck "
        "BeforeExportCheck BeforeReferenceCheck BeforeCreateReferenceCheck BeforeLoadReferenceCheck BeforePluginLoad AfterPluginLoad "
        "BeforePluginUnload AfterPluginUnload AfterSceneReadAndRecordEdits BeforeCreateReferenceAndRecordEdits "
        "AfterCreateReferenceAndRecordEdits BeforeLoadReferenceAndRecordEdits AfterLoadReferenceAndRecordEdits ExportStarted"
    ).split()

    @classmethod
    def addCallback(cls, message, fn, clientData=None):
        return _prim_callback("scene:" + cls._names[message], lambda t: lambda *a: _call(t, fn, clientData))

    @classmethod
    def addCheckCallback(cls, message, fn, clientData=None):
        # A check that fails or returns nothing lets the operation go ahead.
        return _prim_callback("check:" + cls._names[message], lambda t: lambda *a: cls._checked(t, fn, clientData))

    @classmethod
    def _checked(cls, token, fn, data):
        r = _call(token, fn, data)
        return True if r is None else bool(r)

    addReferenceCallback = classmethod(lambda cls, *a: _no("MSceneMessage.addReferenceCallback"))
    addCheckFileCallback = classmethod(lambda cls, *a: _no("MSceneMessage.addCheckFileCallback"))
    @classmethod
    def addStringArrayCallback(cls, message, fn, clientData=None):
        """Plug-in loading, which never happens here: registered like any other, and never called."""
        return cls.addCallback(message, fn, clientData)

    addConnectionFailedCallback = classmethod(lambda cls, *a: _no("MSceneMessage.addConnectionFailedCallback"))
    addNamespaceRenamedCallback = classmethod(lambda cls, *a: _no("MSceneMessage.addNamespaceRenamedCallback"))


for _i, _n in enumerate(MSceneMessage._names):
    setattr(MSceneMessage, "k" + _n, _i)


def _no(what):
    raise unsupported(what)


class MDGMessage(MMessage):
    @classmethod
    def _now(cls):
        return cls._ns.MTime(cmds.currentTime(query=True), MTime.uiUnit())

    @classmethod
    def addTimeChangeCallback(cls, fn, clientData=None):
        return _prim_callback("time", lambda t: lambda *a: _call(t, fn, cls._now(), clientData))

    @classmethod
    def addForceUpdateCallback(cls, fn, clientData=None):
        return cls.addTimeChangeCallback(fn, clientData)

    @classmethod
    def addDelayedTimeChangeCallback(cls, fn, clientData=None):
        return cls.addTimeChangeCallback(fn, clientData)

    @classmethod
    def addDelayedTimeChangeRunupCallback(cls, fn, clientData=None):
        raise unsupported("MDGMessage.addDelayedTimeChangeRunupCallback")

    @classmethod
    def _node_event(cls, kind, fn, node_type, clientData):
        def make(token):
            def run(id, shape):
                ref = NodeRef(id, shape)
                if node_type == "dependNode" or ref.alive() and node_type in [ref.type()] + list(ref.chain()):
                    _call(token, fn, make_object(cls._ns, ref), clientData)

            return run

        return _prim_callback(kind, make)

    @classmethod
    def addNodeAddedCallback(cls, fn, nodeType="dependNode", clientData=None):
        return cls._node_event("nodeAdded", fn, nodeType, clientData)

    @classmethod
    def addNodeRemovedCallback(cls, fn, nodeType="dependNode", clientData=None):
        return cls._node_event("nodeRemoved", fn, nodeType, clientData)

    @classmethod
    def addConnectionCallback(cls, fn, clientData=None):
        def make(token):
            return lambda src, dst, made: _call(token, fn, plug_named(cls._ns, src), plug_named(cls._ns, dst), bool(made), clientData)

        return _prim_callback("connection", make)

    @classmethod
    def addPreConnectionCallback(cls, fn, clientData=None):
        raise unsupported("MDGMessage.addPreConnectionCallback")

    @classmethod
    def addNodeChangeUuidCheckCallback(cls, fn, clientData=None):
        raise unsupported("MDGMessage.addNodeChangeUuidCheckCallback")


class MNodeMessage(MMessage):
    kConnectionMade, kConnectionBroken, kAttributeEval, kAttributeSet, kAttributeLocked, kAttributeUnlocked = 1, 2, 4, 8, 16, 32
    kAttributeAdded, kAttributeRemoved, kAttributeRenamed, kAttributeKeyable, kAttributeUnkeyable = 64, 128, 256, 512, 1024
    kIncomingDirection, kAttributeArrayAdded, kAttributeArrayRemoved, kOtherPlugSet, kLast = 2048, 4096, 8192, 16384, 32768
    kKeyChangeInvalid, kMakeKeyable, kMakeUnkeyable = range(3)

    @classmethod
    def _plug(cls, name):
        return plug_named(cls._ns, name) if name else cls._ns.MPlug()

    @classmethod
    def addAttributeChangedCallback(cls, node, fn, clientData=None):
        def make(token):
            return lambda msg, plug, other: _call(token, fn, msg, cls._plug(plug), cls._plug(other), clientData)

        return _prim_callback("attrChanged", make, node_ref(node))

    @classmethod
    def addAttributeAddedOrRemovedCallback(cls, node, fn, clientData=None):
        return _prim_callback(
            "attrAddedRemoved", lambda t: lambda msg, plug: _call(t, fn, msg, cls._plug(plug), clientData), node_ref(node)
        )

    @classmethod
    def addNameChangedCallback(cls, node, fn, clientData=None):
        def make(token):
            return lambda id, shape, old: _call(token, fn, make_object(cls._ns, NodeRef(id, shape)), old, clientData)

        return _prim_callback("renamed", make, None if node is None or node.isNull() else node_ref(node))

    @classmethod
    def addNodePreRemovalCallback(cls, node, fn, clientData=None):
        ref = node_ref(node)
        return _prim_callback("preRemoval", lambda t: lambda *a: _call(t, fn, make_object(cls._ns, ref), clientData), ref)

    @classmethod
    def addNodeAboutToDeleteCallback(cls, node, fn, clientData=None):
        ref = node_ref(node)
        return _prim_callback(
            "preRemoval", lambda t: lambda *a: _call(t, fn, make_object(cls._ns, ref), cls._ns.MDGModifier(), clientData), ref
        )

    @classmethod
    def addNodeDestroyedCallback(cls, node, fn, clientData=None):
        return _prim_callback("destroyed", lambda t: lambda *a: _call(t, fn, clientData), node_ref(node))

    addNodeDirtyCallback = classmethod(lambda cls, *a: _no("MNodeMessage.addNodeDirtyCallback"))
    addNodeDirtyPlugCallback = classmethod(lambda cls, *a: _no("MNodeMessage.addNodeDirtyPlugCallback"))
    addKeyableChangeOverride = classmethod(lambda cls, *a: _no("MNodeMessage.addKeyableChangeOverride"))
    addUuidChangedCallback = classmethod(lambda cls, *a: _no("MNodeMessage.addUuidChangedCallback"))


class MTimerMessage(MMessage):
    kMinPeriod = 0.0

    @classmethod
    def addTimerCallback(cls, period, fn, clientData=None):
        try:
            from PySide6.QtCore import QTimer
        except ImportError:
            raise unsupported("MTimerMessage.addTimerCallback without Qt") from None
        timer = QTimer()
        timer.setInterval(max(1, int(period * 1000)))
        token, last = next(_ids), [time.perf_counter()]

        def tick():
            now = time.perf_counter()
            elapsed, last[0] = now - last[0], now
            _call(token, fn, elapsed, now, clientData)

        timer.timeout.connect(tick)
        timer.start()
        _live[token] = (timer.stop, None)
        return token

    @classmethod
    def sleepCallback(cls, *args):
        raise unsupported("MTimerMessage.sleepCallback")


_events = {}


class MUserEventMessage(MMessage):
    @classmethod
    def registerUserEvent(cls, name):
        if name in _events:
            raise RuntimeError("(kFailure): The event is already registered")
        _events[name] = {}

    @classmethod
    def deregisterUserEvent(cls, name):
        if _events.pop(name, None) is None:
            raise RuntimeError("(kInvalidParameter): No such event")

    @classmethod
    def isUserEvent(cls, name):
        return name in _events

    @classmethod
    def addUserEventCallback(cls, name, fn, clientData=None):
        if name not in _events:
            raise RuntimeError("(kInvalidParameter): No such event")
        held = _events[name]
        token = _keep(lambda: held.pop(token, None))
        held[token] = lambda: _call(token, fn, clientData)
        return token

    @classmethod
    def postUserEvent(cls, name, clientData=None):
        if name not in _events:
            raise RuntimeError("(kInvalidParameter): No such event")
        for run in list(_events[name].values()):
            run()


class MCommandMessage(MMessage):
    kMELProc, kMELCommand = 0, 1
    kHistory, kDisplay, kInfo, kWarning, kError, kResult, kStackTrace = range(7)

    addCommandCallback = classmethod(lambda cls, *a: _no("MCommandMessage.addCommandCallback"))
    _listeners = {}

    _log = None

    @classmethod
    def addCommandOutputCallback(cls, fn, clientData=None):
        """fn(text, kind, data) for what scripts print and warn, and the errors MEL raises."""
        token = _prim_callback("scene:CommandOutput", lambda t: lambda *a: None)
        cls._listeners[token] = (fn, clientData)
        if cls._log is None:
            cls._log = prim("log_listen")(cls._heard)
        return token

    @classmethod
    def _forget(cls, token):
        cls._listeners.pop(token, None)
        if not cls._listeners and cls._log is not None:
            prim("log_unlisten")(cls._log)
            cls._log = None

    @classmethod
    def _heard(cls, level, text):
        kind = {_lila.LOG_INFO: cls.kInfo, _lila.LOG_OUTPUT: cls.kInfo, _lila.LOG_WARNING: cls.kWarning}.get(level)
        if kind is None:
            return
        # The layer's warnings read "# Warning: text #"; the callback hears the text.
        text = text.rstrip("\n")
        if not text:
            return
        m = re.fullmatch(r"# Warning: (.*) #", text, re.S)
        for token, (fn, data) in list(cls._listeners.items()):
            _call(token, fn, m.group(1) if m else text, kind, data)

    @classmethod
    def _error(cls, text):
        for token, (fn, data) in list(cls._listeners.items()):
            _call(token, fn, text, cls.kError, data)

    addCommandOutputFilterCallback = classmethod(lambda cls, *a: _no("MCommandMessage.addCommandOutputFilterCallback"))
    addProcCallback = classmethod(lambda cls, *a: _no("MCommandMessage.addProcCallback"))


def _later(name, *members):
    """A message class whose callbacks are all unsupported."""
    body = {m: classmethod(lambda cls, *a, _m=m, **k: _no(f"{name}.{_m}")) for m in members}
    body["__module__"] = __name__
    return type(MMessage)(name, (MMessage,), body)


MDagMessage = _later(
    "MDagMessage", "addParentAddedCallback", "addParentRemovedCallback", "addChildAddedCallback", "addChildRemovedCallback",
    "addChildReorderedCallback", "addInstanceAddedCallback", "addInstanceRemovedCallback", "addAllDagChangesCallback", "addDagCallback",
    "addMatrixModifiedCallback", "addWorldMatrixModifiedCallback",
)  # fmt: skip
MPolyMessage = _later("MPolyMessage", "addPolyComponentIdChangedCallback", "addPolyTopologyChangedCallback", "addUVSetChangedCallback",
                      "addColorSetChangedCallback")  # fmt: skip
MLockMessage = _later("MLockMessage", "setNodeLockQueryCallback", "setNodeLockDAGQueryCallback", "setPlugLockQueryCallback")
MContainerMessage = _later("MContainerMessage", "addPublishAttrCallback", "addBoundAttrCallback")
MObjectSetMessage = _later("MObjectSetMessage", "addSetMembersModifiedCallback")
MCameraSetMessage = _later("MCameraSetMessage", "addCameraLayerCallback", "addCameraChangedCallback")
MAttributeSpecMessage = _later("MAttributeSpecMessage", "addNameCallback")
MNurbsCurveMessage = _later("MNurbsCurveMessage", "addNurbsCurveNumCVsChangedCallback")
MPaintMessage = _later("MPaintMessage", "addVertexColorCallback")
