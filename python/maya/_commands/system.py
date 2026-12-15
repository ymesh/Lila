"""Undo, script jobs, preferences, plug-ins, the workspace and what Maya says about itself."""

import os
import re
import sys
import tempfile
import traceback

import _lila

import maya
from maya import cmds
from maya._commands.scene import lila, scene_path
from maya._registry import command, flags

VERSION = 2024
API_VERSION = 20240200

# ---------------------------------------------------------------------------------------------- messages


@command("warning", *flags("noContext:n::c showLineNumber:sl::c uuid:uid:s:c"))
def _warning(c):
    _lila.maya.print_warning(" ".join(c.names()))


@command("error", *flags("noContext:n::c showLineNumber:sl::c uuid:uid:s:c"))
def _error(c):
    raise RuntimeError(" ".join(c.names()))


# ---------------------------------------------------------------------------------------------- undo


@command("undoInfo", *flags("""
    openChunk:ock::c closeChunk:cck::c chunkName:cn:s:cq state:st::cq stateWithoutFlush:swf::cq infinity:infinity::cq
    length:l:i:cq undoName:un::q redoName:rn::q undoQueueEmpty:uqe::q redoQueueEmpty:rqe::q printQueue:pq::q
    """))
def _undo_info(c):
    if c.query:
        if c.get("state") or c.get("stateWithoutFlush"):
            return bool((lila("undoInfo") or {}).get("state", True))
        info = lila("undoInfo", history=True) or {}
        if c.get("undoName"):
            return info.get("undoLabel") or info.get("undo") or ""
        if c.get("redoName"):
            return info.get("redoLabel") or info.get("redo") or ""
        if c.get("chunkName"):
            return ""
        if c.get("infinity"):
            return not info.get("limit")
        if c.get("length"):
            return int(info.get("limit") or 0)
        if c.get("undoQueueEmpty"):
            return not (info.get("undoLabel") or info.get("undo"))
        if c.get("redoQueueEmpty"):
            return not (info.get("redoLabel") or info.get("redo"))
        c.unsupported(*c.flags)
        return None
    if c.get("openChunk"):
        lila("undoInfo", openChunk=True, **({"chunkName": c.get("chunkName")} if c.has("chunkName") else {}))
    elif c.get("closeChunk"):
        lila("undoInfo", closeChunk=True)
    for f in ("state", "stateWithoutFlush"):
        if c.has(f):
            on = bool(c.get(f))
            # Turning undo off with state empties the queue as well; stateWithoutFlush keeps it.
            if f == "state" and not on:
                lila("flushUndo")
            if not on and _recording["off_at"] is None:
                _recording["off_at"] = _lila.maya.om_structure()
            elif on and _recording["off_at"] is not None:
                _keep_history_whole()
                _recording["off_at"] = None
            lila("undoInfo", state=on)
    if c.get("infinity"):
        lila("undoInfo", limit=0)
    elif c.has("length"):
        lila("undoInfo", limit=c.get("length"))
    return None


_recording = {"off_at": None}


def _keep_history_whole():
    """Clears Lila's undo history when nodes were made or deleted while a script had undo off: its steps can't replay over them."""
    if _recording["off_at"] is None:
        return
    now = _lila.maya.om_structure()
    if now != _recording["off_at"]:
        lila("flushUndo")
        cmds.warning("Undo history was cleared: nodes were made or deleted while undo was off.")
    _recording["off_at"] = now


@command("undo")
def _undo(c):
    """Inside an open chunk, reverts what the chunk has gathered so far and keeps it open, so a script can undo its own edits."""
    _keep_history_whole()
    is_open, edits, _ = _lila.maya.om_undo_mark()
    if is_open:
        if edits:
            _lila.maya.om_undo_rollback(0)
        return _replayed()
    try:
        lila("undo")
    except RuntimeError:
        cmds.warning("There are no more commands to undo.")
    return _replayed()


@command("redo")
def _redo(c):
    _keep_history_whole()
    try:
        lila("redo")
    except RuntimeError:
        cmds.warning("There are no more commands to redo.")
    return _replayed()


def _replayed():
    """What undo and redo change themselves isn't a change made with undo off."""
    if _recording["off_at"] is not None:
        _recording["off_at"] = _lila.maya.om_structure()
    return None


@command("flushUndo")
def _flush(c):
    lila("flushUndo")


# ---------------------------------------------------------------------------------------------- script jobs

EVENTS = {"SelectionChanged": "selectionChanged", "timeChanged": "timeChanged", "SceneOpened": "sceneOpened", "NewSceneOpened": "sceneNew",
          "SceneSaved": "sceneSaved", "PostSceneRead": "sceneOpened", "Undo": "undo", "Redo": "redo", "playbackRangeChanged": None,
          "NameChanged": "renamed", "DagObjectCreated": "nodeAdded", "idle": "idle", "quitApplication": "quit", "ToolChanged": "viewportToolChanged",
          "linearUnitChanged": None, "timeUnitChanged": None, "workspaceChanged": None, "modelEditorChanged": None,
          "SelectModeChanged": "modeChanged", "deleteAll": "sceneNew", "NewSceneOpenedCheck": None, "SelectTypeChanged": None,
          "readOnlyStateChanged": None, "ColorIndexChanged": None, "RecentCommandChanged": None, "ChannelBoxLabelSelected": None,
          "SceneImported": "sceneImported", "displayLayerChange": None, "displayLayerManagerChange": None, "renderLayerChange": None,
          "renderLayerManagerChange": None, "cameraChange": None, "glFrameTrigger": None, "animLayerRebuild": None, "animLayerRefresh": None}
CONDITIONS = {"SomethingSelected": lambda: bool(cmds.ls(selection=True)), "playingBack": lambda: False, "busy": lambda: False,
              "UndoAvailable": lambda: not cmds.undoInfo(query=True, undoQueueEmpty=True),
              "RedoAvailable": lambda: not cmds.undoInfo(query=True, redoQueueEmpty=True),
              "AutoKeyframeState": lambda: cmds.autoKeyframe(query=True, state=True)}
_jobs = {}


def hide_job(ident):
    """A job an OpenMaya callback runs on: Maya keeps those apart from script jobs, so listJobs and killAll leave it out."""
    if ident in _jobs:
        _jobs[ident]["hidden"] = True
_next_job = [1]


def run_script(script, *args):
    """A callback given as Python source or a callable; errors are printed, never raised into Lila."""
    try:
        if callable(script):
            return script(*args)
        from maya import mel

        if isinstance(script, str):
            import __main__

            if _lila.maya.mel_callable(script.strip()):
                return mel.eval(script)
            try:
                return exec(compile(script, "<scriptJob>", "exec"), __main__.__dict__)
            except SyntaxError:
                return mel.eval(script)
    except Exception:
        traceback.print_exc()
    return None


def _hook(kind, fn):
    """Connects a Maya event; returns a function undoing it."""
    if kind in ("renamed", "nodeAdded"):
        token = _lila.maya.om_callback_add(kind, lambda *a: fn())
        return lambda: _lila.maya.om_callback_remove(token)
    if kind == "idle":
        return lambda: None
    if kind == "quit":
        # While the windows are still there. Lila's own shutdown event comes after they are gone.
        from PySide6 import QtCore

        app = QtCore.QCoreApplication.instance()
        if app is None:
            return lambda: None
        app.aboutToQuit.connect(fn)
        return lambda: app.aboutToQuit.disconnect(fn)
    token = _lila.maya.om_callback_add("event:" + kind, lambda *a: fn())
    return lambda: _lila.maya.om_callback_remove(token)


def _mel_script(text):
    """A job's script given in MEL, which stays MEL when it runs."""

    def run():
        from maya import mel

        return mel.eval(text)

    return run


@command("scriptJob", *flags("""
    event:e:a2:c event:e:a2:c conditionTrue:ct:a2:c conditionFalse:cf:a2:c conditionChange:cc:a2:c attributeChange:ac:a2:c
    attributeAdded:aa:a2:c attributeDeleted:ad:a2:c connectionChange:con:a2:c nodeDeleted:nd:a2:c nodeNameChanged:nnc:a2:c
    allChildren:alc::c uiDeleted:uid:a2:c timeChange:tc:a:c idleEvent:ie:a:c runOnce:ro::c kill:k:i:c killAll:ka::c
    killWithScene:kws::c protected:pro::c compressUndo:cu::c replacePrevious:rp::c parent:p:s:c force:f::c
    exists:ex:i:c listJobs:lj::c listEvents:le::c listConditions:lc::c disregardIndex:dri::c permanent:per::c
    undoConnection:uc::c
    """))
def _script_job(c):
    if c.has("kill"):
        _kill(c.get("kill"), bool(c.get("force")))
        return None
    if c.get("killAll"):
        for j in [j for j, job in _jobs.items() if not job.get("hidden")]:
            _kill(j, bool(c.get("force")))
        return None
    if c.has("exists"):
        return c.get("exists") in _jobs
    if c.get("listJobs"):
        return [f"{i}: {j['text']}" for i, j in sorted(_jobs.items()) if not j.get("hidden")]
    if c.get("listEvents"):
        return sorted(k for k, v in EVENTS.items() if v)
    if c.get("listConditions"):
        return sorted(CONDITIONS)
    ident = _next_job[0]
    _next_job[0] += 1
    job = {"text": "", "undo": [], "protected": bool(c.get("protected")), "scene": bool(c.get("killWithScene"))}
    once = bool(c.get("runOnce"))
    busy = [False]

    def fire(script):
        def run(*_):
            if busy[0] or ident not in _jobs:
                return
            busy[0] = True
            try:
                if once:
                    _kill(ident, True)
                run_script(script)
            finally:
                busy[0] = False

        return run

    found = False
    for kind in ("event", "conditionTrue", "conditionFalse", "conditionChange", "attributeChange", "attributeAdded", "attributeDeleted",
                 "connectionChange", "nodeDeleted", "nodeNameChanged", "uiDeleted", "timeChange", "idleEvent"):
        if not c.has(kind):
            continue
        found = True
        value = c.get(kind)
        name, script = value if isinstance(value, (list, tuple)) else (None, value)
        job["text"] = f"-{kind} {name!r} {script!r}"
        if isinstance(script, str) and _lila.maya.mel_running():
            script = _mel_script(script)
        if kind == "event":
            if not EVENTS.get(name):
                raise maya.unsupported(f"cmds.scriptJob: event '{name}'")
            job["undo"].append(_hook(EVENTS[name], fire(script)))
            job["event"] = name
            job["fire"] = fire(script)
        elif kind == "timeChange":
            job["undo"].append(_hook("timeChanged", fire(script)))
        elif kind == "idleEvent":
            job["event"], job["fire"] = "idle", fire(script)
            _pump_idle()
        elif kind.startswith("condition"):
            if name not in CONDITIONS:
                raise maya.unsupported(f"cmds.scriptJob: condition '{name}'")
            test = CONDITIONS[name]

            def check(*_, kind=kind, script=script, test=test):
                now = test()
                if kind == "conditionChange" or now == (kind == "conditionTrue"):
                    fire(script)()

            job["undo"].append(_hook("selectionChanged", check))
        elif kind == "uiDeleted":
            job["undo"].append(_on_ui_deleted(name, fire(script)))
        elif kind in ("attributeChange", "connectionChange"):
            plug = name
            node, _, attr = plug.partition(".")
            ident_node, shape = _lila.maya.om_id(cmds.ls(node, long=True)[0])
            long = cmds.attributeQuery(attr.split(".")[-1].split("[")[0], node=node, longName=True)
            wants = {long} | set(cmds.attributeQuery(long, node=node, listChildren=True) or [])
            wants |= set(cmds.attributeQuery(long, node=node, listParent=True) or [])

            def changed(msg, at, other, kind=kind, wants=wants, script=script):
                if (kind == "attributeChange") != bool(msg & 8) and kind == "connectionChange":
                    if msg & 8:
                        return
                tail = at.rsplit(".", 1)[-1].split("[")[0]
                if tail in wants:
                    fire(script)()

            token = _lila.maya.om_callback_add("attrChanged", changed, ident_node, shape)
            job["undo"].append(lambda token=token: _lila.maya.om_callback_remove(token))
        else:
            events = {"nodeDeleted": "preRemoval", "nodeNameChanged": "renamed", "attributeAdded": "attrAddedRemoved", "attributeDeleted": "attrAddedRemoved"}
            ident_node, shape = _lila.maya.om_id(cmds.ls(name.split(".")[0], long=True)[0])
            token = _lila.maya.om_callback_add(events[kind], fire(script), ident_node, shape)
            job["undo"].append(lambda token=token: _lila.maya.om_callback_remove(token))
    if not found:
        raise maya.unsupported(f"cmds.scriptJob({', '.join(sorted(c.flags))})")
    _jobs[ident] = job
    if c.has("parent"):
        try:
            job["undo"].append(_on_ui_deleted(c.get("parent"), lambda *_: _kill(ident, True)))
        except Exception:
            traceback.print_exc()
    return ident


def _on_ui_deleted(name, fn):
    from maya import _ui

    if _ui.find_widget(name) is None:
        raise RuntimeError(f"scriptJob: no window or control named '{name}'")
    _ui.on_deleted(name, lambda *_: fn())
    return lambda: None


def _kill(ident, force=False):
    job = _jobs.get(ident)
    if job is None or (job["protected"] and not force):
        return
    del _jobs[ident]
    for undo in job["undo"]:
        try:
            undo()
        except Exception:
            traceback.print_exc()


def fire_event(name):
    """Runs the jobs on an event the event bus doesn't carry."""
    for job in list(_jobs.values()):
        if job.get("event") == name and "fire" in job:
            job["fire"]()


_idle = [None]


def _pump_idle():
    try:
        from PySide6 import QtCore
    except ImportError:
        return
    if _idle[0] is None and QtCore.QCoreApplication.instance():
        _idle[0] = QtCore.QTimer()
        _idle[0].setInterval(50)

        def tick():
            fire_event("idle")
            if not any(j.get("event") == "idle" for j in _jobs.values()):
                _idle[0].stop()
                _idle[0] = None

        _idle[0].timeout.connect(tick)
        _idle[0].start()


@command("condition", *flags("delete:delete::c state:st::ceq initialize:i::c script:s:s:c dependency:d:s*:c"))
def _condition(c):
    name = c.names()[0]
    if c.query:
        return bool(CONDITIONS[name]()) if name in CONDITIONS else False
    if c.get("initialize"):
        # A condition of the tool's own, worked out by its script each time it is asked.
        script = c.get("script")
        CONDITIONS[name] = (lambda: bool(run_script(script))) if script else (lambda: _set_conditions.get(name, False))
        return None
    if c.get("delete"):
        CONDITIONS.pop(name, None)
        return None
    if c.has("state"):
        _set_conditions[name] = bool(c.get("state"))
        CONDITIONS.setdefault(name, lambda: _set_conditions.get(name, False))
        return None
    c.unsupported(*c.flags)


_set_conditions = {}


@command("isTrue")
def _is_true(c):
    name = c.names()[0]
    if name not in CONDITIONS:
        raise RuntimeError(f"isTrue: Condition '{name}' not found.")
    return bool(CONDITIONS[name]())


@command("evalDeferred", *flags("lowestPriority:lp::c lowPriority:low::c list:ls::c evaluateNext:en::c"))
def _eval_deferred(c):
    c.unsupported("list")
    script, *args = c.objects
    from maya import utils

    utils.executeDeferred(lambda: run_script(script, *args))


# ---------------------------------------------------------------------------------------------- preferences

_PREF = "mayaCompat"


def _options():
    import json

    text = _lila.pref(_PREF, "/optionVars", "{}")
    try:
        return json.loads(text) if isinstance(text, str) else dict(text)
    except ValueError:
        return {}


def _store(options):
    import json

    _lila.set_pref(_PREF, "/optionVars", json.dumps(options))


@command("optionVar", *flags("""
    exists:ex:s:cq! query:q::c intValue:iv:t2*:c floatValue:fv:t2*:c stringValue:sv:t2*:c remove:rm:s*:c
    intValueAppend:iva:t2*:c floatValueAppend:fva:t2*:c stringValueAppend:sva:t2*:c arraySize:as:s:c clearArray:ca:s*:c
    list:l::c removeFromArray:rfa:t2*:c version:v:i:c
    """))
def _option_var(c):
    options = _options()
    if c.has("exists"):
        return c.get("exists") in options
    if c.get("list"):
        return sorted(options)
    if c.get("query") is not None and c.has("query"):
        name = c.names()[0] if c.names() else c.get("query")
        return options.get(name, 0)
    if c.has("arraySize"):
        v = options.get(c.get("arraySize"))
        return len(v) if isinstance(v, list) else (0 if v is None else 1)
    for flag, cast in (("intValue", int), ("floatValue", float), ("stringValue", str)):
        for name, v in c.get(flag) or []:
            options[name] = [cast(x) for x in v] if isinstance(v, (list, tuple)) else cast(v)
        for name, v in c.get(flag + "Append") or []:
            have = options.get(name)
            options[name] = (have if isinstance(have, list) else [] if have is None else [have]) + [cast(v)]
    for name in c.get("remove") or []:
        options.pop(name, None)
    for name in c.get("clearArray") or []:
        options[name] = []
    for name, i in c.get("removeFromArray") or []:
        if isinstance(options.get(name), list) and 0 <= int(i) < len(options[name]):
            options[name].pop(int(i))
    _store(options)
    return None


# cmds.optionVar(q="name") carries the name in the flag, which the mode machinery would eat.
_registered_option_var = cmds.optionVar


def _option_var_call(*args, **kw):
    for key in ("q", "query"):
        if isinstance(kw.get(key), str):
            return _options().get(kw[key], 0)
    if kw.pop("q", False) or kw.pop("query", False):
        if any(k in kw for k in ("exists", "ex", "list", "l")):
            return _registered_option_var(*args, **kw)
        return _options().get(args[0], 0) if args else 0
    return _registered_option_var(*args, **kw)


_option_var_call.__name__ = "optionVar"
cmds.optionVar = _option_var_call
cmds._python["optionVar"] = _option_var_call


# ---------------------------------------------------------------------------------------------- what Maya is


@command("about", *flags("""
    version:v::cq batch:b::cq apiVersion:api::cq majorVersion:mjv::cq minorVersion:mnv::cq patchVersion:pv::cq
    installedVersion:iv::cq operatingSystem:os::cq ntOS:nt::cq windows:win::cq macOS:mac::cq linux:li::cq linux64:l64::cq
    win64:w64::cq is64:x64::cq product:p::cq file:f::cq cutIdentifier:c::cq qtVersion:qt::cq currentDate:cd::cq
    currentTime:ct::cq application:a::cq uiLanguage:uil::cq preferences:pd::cq environmentFile:env::cq tablet:tab::cq
    buildDirectory:bd::cq operatingSystemVersion:osv::cq evalVersion:ev::cq ioVersion:io::cq buildVariant:bv::cq
    localizedResourceLocation:lrl::cq codeset:cs::cq uiLanguageForStartup:uis::cq cutId:ci_::cq macOSx86:x86::cq macOSarm:mos::cq
    """))
def _about(c):
    import time

    windows, mac = sys.platform == "win32", sys.platform == "darwin"
    batch = not _has_ui()
    answers = {
        "version": str(VERSION), "majorVersion": str(VERSION), "minorVersion": "2", "patchVersion": "0", "installedVersion": f"Maya {VERSION}.2",
        "apiVersion": API_VERSION, "batch": batch, "operatingSystem": "win64" if windows else "mac" if mac else "linux64",
        "ntOS": windows, "windows": windows, "win64": windows, "macOS": mac, "linux": sys.platform.startswith("linux"),
        "linux64": sys.platform.startswith("linux"), "is64": True, "product": f"Maya {VERSION}", "file": f"Maya {VERSION}",
        "cutIdentifier": "lila", "currentDate": time.strftime("%Y/%m/%d"), "currentTime": time.strftime("%H:%M:%S"), "application": "maya",
        "uiLanguage": "en_US", "uiLanguageForStartup": "en_US", "preferences": pref_dir(), "tablet": False, "codeset": "cp1252" if windows else "UTF-8",
        "macOSx86": False, "macOSarm": mac, "evalVersion": False,
    }
    if c.get("qtVersion"):
        try:
            from PySide6 import QtCore

            return QtCore.qVersion()
        except ImportError:
            return "6.0.0"
    for f in c.flags:
        if f in answers:
            return answers[f]
    c.unsupported(*c.flags)


def _has_ui():
    try:
        from PySide6 import QtWidgets

        app = QtWidgets.QApplication.instance()
        return app is not None and any(isinstance(w, QtWidgets.QMainWindow) for w in app.topLevelWidgets())
    except ImportError:
        return False


def pref_dir():
    base = os.environ.get("LILA_CONFIG_DIR") or (os.path.join(os.environ.get("APPDATA", ""), "Lila") if sys.platform == "win32" else os.path.expanduser("~/.config/Lila"))
    return os.path.join(base, "maya").replace("\\", "/")


@command("internalVar", *flags("""
    userAppDir:uad::c userScriptDir:usd::c userPrefDir:upd::c userPresetsDir:ups::c userShelfDir:ush::c userMarkingMenuDir:umm::c
    userBitmapsDir:ubd::c userTmpDir:utd::c userWorkspaceDir:uwd::c mayaInstallDir:mid::c userHotkeyDir:uhk::c
    userPanelDir:upn::c
    """))
def _internal_var(c):
    base = pref_dir()
    paths = {"userAppDir": base, "userScriptDir": f"{base}/{VERSION}/scripts", "userPrefDir": f"{base}/{VERSION}/prefs",
             "userPresetsDir": f"{base}/{VERSION}/presets", "userShelfDir": f"{base}/{VERSION}/prefs/shelves",
             "userMarkingMenuDir": f"{base}/{VERSION}/prefs/markingMenus", "userBitmapsDir": f"{base}/{VERSION}/prefs/icons",
             "userTmpDir": tempfile.gettempdir().replace("\\", "/"), "userWorkspaceDir": f"{base}/projects",
             "mayaInstallDir": os.path.dirname(sys.executable).replace("\\", "/"), "userHotkeyDir": f"{base}/{VERSION}/prefs/hotkeys",
             "userPanelDir": f"{base}/{VERSION}/prefs/panels"}
    for f in c.flags:
        path = paths[f]
        if f not in ("mayaInstallDir",):
            os.makedirs(path, exist_ok=True)
        return path + "/"
    return None


@command("upAxis", *flags("axis:ax:s:ceq rotateView:rv::c"))
def _up_axis(c):
    up = _lila.pref("general", "/scene/upAxis", "y")
    if c.query:
        return up
    c.unsupported("rotateView")
    axis = c.get("axis", up)
    if axis not in ("y", "z"):
        raise RuntimeError(f"upAxis: '{axis}' isn't y or z")
    # A preference in both: it sets which way is up for what is made and shown next, and moves nothing.
    if axis != up:
        _lila.set_pref("general", "/scene/upAxis", axis, False)
        _lila.math.set_up_axis(axis)
    return None


@command("loadPlugin", *flags("quiet:qt::c name:n:s:c allPlugins:a::c addCallback:ac:a:c removeCallback:rc:a:c pluginExtension:pe::c qObsolete:q::c"))
def _load_plugin(c):
    """Lila's own stand-ins load as nothing to do. A Python plug-in file runs, and its commands join cmds."""
    from maya._om import plugins

    out = []
    for n in c.names():
        short = os.path.splitext(os.path.basename(n))[0]
        if short in PLUGINS:
            out.append(short)
            continue
        path = plugins.find(n) if not n.endswith((".mll", ".so", ".bundle")) else None
        if path is None:
            raise maya.unsupported(f"plug-in '{short}'")
        out.append(plugins.load(path))
    return out or None


# Plug-ins whose commands Lila has itself: loading them is nothing to do.
PLUGINS = {"fbxmaya": "2020.3.4", "objExport": "14.0", "matrixNodes": "1.0", "quatNodes": "1.0", "lookdevKit": "1.0", "AbcExport": "1.0",
           "AbcImport": "1.0", "mayaUsdPlugin": "0.25.0"}


@command("unloadPlugin", *flags("force:f::c addCallback:ac:a:c removeCallback:rc:a:c"))
def _unload_plugin(c):
    from maya._om import plugins

    for n in c.names():
        plugins.unload(os.path.splitext(os.path.basename(n))[0])
    return [n for n in c.names()]


@command("pluginInfo", *flags("""
    loaded:l::q version:v::q path:p::q name:n::q vendor:vd::q autoload:a::qe listPlugins:ls::q listPluginsPath:lsp::q
    command:c::q dependNode:dn::q tool:t::q registered:r::q remove:rm::e pluginsInUse:pu::q unloadOk:uo::q settings:set::q
    apiVersion:av::q savePluginPrefs:spp::e
    modelEditorCommand:mec::q controlCommand:ctc::q constraintCommand:cnc::q device:dv::q translator:tr::q iksolver:ik::q
    data:d::q dependNodeId:dni:s:q dependNodeByType:dnt:s:q dragAndDropBehavior:ddb::q cacheFormat:cf::q contextCommand:ctx::q
    serviceDescriptions:sd::q userNamed:u::q animCurveInterp:aci::q writeRequires:wr::qe renderer:rdr::q
    """))
def _plugin_info(c):
    from maya._om import plugins

    names = c.names()
    if c.query:
        if c.get("listPlugins"):
            return sorted({*PLUGINS, *plugins.LOADED})
        if c.get("listPluginsPath"):
            return sorted(PLUGINS) + sorted(p.path.replace("\\", "/") for p in plugins.LOADED.values())
        if c.get("pluginsInUse"):
            return None
        short = os.path.splitext(os.path.basename(names[0]))[0] if names else ""
        if c.get("loaded") or c.get("registered"):
            return short in PLUGINS or short in plugins.LOADED
        loaded = plugins.LOADED.get(short)
        if loaded is not None:
            if c.get("version"):
                return loaded.version
            if c.get("vendor"):
                return loaded.vendor
            if c.get("path"):
                return loaded.path.replace("\\", "/")
            if c.get("name"):
                return short
            if c.get("command"):
                return sorted(loaded.commands) or None
            if c.get("dependNode"):
                return None
            return None
        if short not in PLUGINS:
            raise RuntimeError(f"Plug-in, \"{short}\", is not registered.")
        if c.get("version"):
            return PLUGINS[short]
        if c.get("name"):
            return short
        if c.get("path"):
            return short
        if c.get("vendor"):
            return "Lila"
        if c.get("autoload"):
            return True
        return None
    return None


# ---------------------------------------------------------------------------------------------- workspace

_rules = {"scene": "scenes", "images": "images", "sourceImages": "sourceimages", "mayaAscii": "scenes", "mayaBinary": "scenes", "scripts": "scripts",
          "clips": "clips", "movie": "movies", "sound": "sound", "fileCache": "cache/nCache", "templates": "assets", "autoSave": "autosave"}
_project = {"root": None}


def _root():
    root = _project["root"] or _lila.workspace() or pref_dir() + "/projects/default"
    return root.replace("\\", "/").rstrip("/") + "/"


@command("workspace", *flags("""
    rootDirectory:rd::cq directory:dir:s:cq fullName:fn::cq shortName:sn::cq active:act::cq listWorkspaces:lw::cq
    openWorkspace:o::c newWorkspace:n::c saveWorkspace:s::c create:cr:s:c expandName:en:s:cq! fileRule:fr:a:cq!
    fileRuleEntry:fre:s:cq! fileRuleList:frl::q removeFileRuleEntry:rfr:s:c projectPath:pp:s:cq! list:l::cq baseWorkspace:bw:s:c
    update:u::c variable:v:a:cq variableEntry:ve:s:cq! renderType:rt:a:cq renderTypeEntry:rte:s:cq! objectType:ot:a:cq
    objectTypeEntry:ote:s:cq!
    """))
def _workspace(c):
    names = c.names()
    if c.has("fileRuleEntry"):
        return _rules.get(c.get("fileRuleEntry"), "")
    if c.has("fileRule"):
        value = c.get("fileRule")
        if c.query:
            if isinstance(value, str):
                return _rules.get(value, "")
            return [x for kv in sorted(_rules.items()) for x in kv]
        _rules[value[0]] = value[1]
        return None
    if c.has("expandName"):
        path = c.get("expandName")
        return path if os.path.isabs(path) else _root() + path
    if c.has("projectPath"):
        path = c.get("projectPath").replace("\\", "/")
        return path[len(_root()):] if path.startswith(_root()) else path
    if c.query:
        if c.get("rootDirectory"):
            return _root()
        if c.get("directory"):
            return _root()
        if c.get("fullName") or c.get("active"):
            return _root().rstrip("/")
        if c.get("shortName"):
            return os.path.basename(_root().rstrip("/"))
        if c.get("listWorkspaces"):
            return [os.path.basename(_root().rstrip("/"))]
        if c.get("list"):
            return []
        if c.get("fileRuleList"):
            return sorted(_rules)
        if c.has("variableEntry") or c.has("renderTypeEntry") or c.has("objectTypeEntry"):
            return ""
        return None
    if c.get("fullName"):
        return _root().rstrip("/")
    if c.get("openWorkspace"):
        _project["root"] = names[0]
        return None
    if c.has("create"):
        path = c.get("create")
        os.makedirs(path if os.path.isabs(path) else _root() + path, exist_ok=True)
        return None
    if c.has("directory"):
        _project["root"] = c.get("directory")
        return None
    if c.get("saveWorkspace") or c.get("update") or c.has("baseWorkspace"):
        return None
    if c.has("removeFileRuleEntry"):
        _rules.pop(c.get("removeFileRuleEntry"), None)
        return None
    c.unsupported(*c.flags)


# ---------------------------------------------------------------------------------------------- view and evaluation


@command("refresh", *flags("currentView:cv::c force:f::c suspend:su::c filename:fn:s:c fileExtension:fe:s:c"))
def _refresh(c):
    c.unsupported("filename", "fileExtension")
    if c.has("suspend"):
        return None
    if _has_ui():
        from PySide6 import QtWidgets

        QtWidgets.QApplication.processEvents()


@command("dgdirty", *flags("allPlugs:a::c clean:c::c showTiming:st::c propagation:p::c list:l:s:c verbose:v::c implicit:i::c"))
def _dg_dirty(c):
    return 0


@command("dgeval", *flags("verbose:v::c"))
def _dg_eval(c):
    for n in c.names():
        cmds.getAttr(n) if "." in n else None


@command("evaluationManager", *flags("mode:m:s:cq enabled:e::q invalidate:inv::c disable:dsb::c"))
def _evaluation_manager(c):
    if c.query:
        return ["off"] if c.get("mode") else False
    if c.get("mode", "off") not in ("off", "serial", "parallel"):
        c.unsupported("mode")


@command("ogs", *flags("pause:p::cq reset:r::c"))
def _ogs(c):
    if c.query:
        return False


@command("cycleCheck", *flags("evaluation:e::cq all:all::c list:l::c plugs:p::c"))
def _cycle_check(c):
    # Lila refuses connections that would make a cycle, so nothing is ever in one.
    if c.query or not c.names():
        return False if c.query else None
    return [] if c.get("list") else False


@command("isolateSelect", *flags("state:s::cq addSelected:add::c removeSelected:rs::c addDagObject:ado:s:c viewObjects:vo::q loadSelected:ls::c update:u::c"))
def _isolate(c):
    if c.query:
        return False if c.get("state") else None
    c.unsupported(*c.flags)


@command("waitCursor", *flags("state:st::cq"))
def _wait_cursor(c):
    return False if c.query else None


@command("commandEcho", *flags("state:st::cq lineNumbers:ln::cq filter:f:s*:cq"))
def _echo(c):
    return False if c.query else None


@command("scriptEditorInfo", *flags("""
    suppressWarnings:sw::cq suppressErrors:se::cq suppressInfo:si::cq suppressResults:sr::cq suppressStackTrace:st::cq
    writeHistory:wh::cq historyFilename:hfn:s:cq clearHistory:ch::c clearHistoryFile:chf::c
    """))
def _editor_info(c):
    if c.query:
        return False
    if any(c.get(f) for f in ("suppressWarnings", "suppressErrors", "suppressInfo", "suppressResults")):
        c.unsupported("suppressWarnings", "suppressErrors", "suppressInfo", "suppressResults")


@command("colorManagementPrefs", *flags("cmEnabled:cme::qe renderingSpaceName:rsn:s:qe inputSpaceNames:iss::q viewTransformName:vtn:s:qe"))
def _color_prefs(c):
    if c.query and c.get("cmEnabled"):
        return True
    c.unsupported(*c.flags)


@command("selectMode", *flags("object:o::cq component:co::cq hierarchical:h::cq root:r::cq leaf:l::cq template:t::cq preset:p::cq"))
def _select_mode(c):
    if c.query:
        return (lila("selectMode") or "object") == ("object" if c.get("object") else "vertex")
    lila("selectMode", "object" if c.get("object") else "vertex")


@command("selectPref", *flags("trackSelectionOrder:tso::cq useDepth:ud::cq clickDrag:cld::cq"))
def _select_pref(c):
    return bool(c.query)


@command("currentCtx", *flags(""))
def _current_ctx(c):
    return "selectSuperContext"


@command("setToolTo", *flags(""))
def _set_tool(c):
    name = c.names()[0]
    if name not in ("selectSuperContext", "selectContext"):
        raise maya.unsupported(f"cmds.setToolTo: tool '{name}'")


@command("getModifiers", *flags(""))
def _modifiers(c):
    try:
        from PySide6 import QtCore, QtWidgets

        if not QtWidgets.QApplication.instance():
            return 0
        m = QtWidgets.QApplication.keyboardModifiers()
        return ((1 if m & QtCore.Qt.ShiftModifier else 0) | (4 if m & QtCore.Qt.ControlModifier else 0)
                | (8 if m & QtCore.Qt.AltModifier else 0) | (16 if m & QtCore.Qt.MetaModifier else 0))
    except ImportError:
        return 0


@command("memory", *flags("freeMemory:fr::c"))
def _memory(c):
    c.unsupported(*c.flags)


@command("timerX", *flags("startTime:st:f:c"))
def _timer(c):
    import time

    return time.perf_counter() - c.get("startTime") if c.has("startTime") else time.perf_counter()


@command("date", *flags("date:d::c time:t::c format:f:s:c shortDate:sd::c shortTime:st::c"))
def _date(c):
    import time

    fmt = c.get("format")
    if fmt:
        for a, b in (("YYYY", "%Y"), ("YY", "%y"), ("MM", "%m"), ("DD", "%d"), ("hh", "%H"), ("mm", "%M"), ("ss", "%S")):
            fmt = fmt.replace(a, b)
        return time.strftime(fmt)
    if c.get("date") or c.get("shortDate"):
        date = "%m/%d" if c.get("shortDate") else "%Y/%m/%d"
        return time.strftime(date + (" %H:%M" if c.get("shortTime") else " %H:%M:%S" if c.get("time") else ""))
    if c.get("time") or c.get("shortTime"):
        return time.strftime("%H:%M" if c.get("shortTime") else "%H:%M:%S")
    return time.strftime("%Y/%m/%d %H:%M:%S")


@command("sysFile", *flags("delete:delete::c makeDir:md::c rename:ren:s:c copy:cp:s:c move:mov:s:c removeEmptyDir:red::c"))
def _sys_file(c):
    import shutil

    path = c.names()[0]
    try:
        if c.get("delete"):
            os.remove(path)
        elif c.get("makeDir"):
            os.makedirs(path, exist_ok=True)
        elif c.has("rename") or c.has("move"):
            shutil.move(path, c.get("rename") or c.get("move"))
        elif c.has("copy"):
            shutil.copyfile(path, c.get("copy"))
        elif c.get("removeEmptyDir"):
            os.rmdir(path)
        return 1
    except OSError:
        return 0


@command("getFileList", *flags("folder:fld:s:c filespec:fs:s:c"))
def _file_list(c):
    import fnmatch

    folder = c.get("folder", _root())
    names = os.listdir(folder) if os.path.isdir(folder) else []
    return [n for n in names if fnmatch.fnmatch(n, c.get("filespec", "*"))]


@command("attributeName", *flags("long:l::c short:s::c nice:n::c leaf:lf::c"))
def _attribute_name(c):
    node, _, attr = c.names()[0].partition(".")
    leaf = re.sub(r"\[\d+\]", "", attr.split(".")[-1])
    kind = "longName" if c.get("long") else "shortName" if c.get("short") else "niceName"
    return cmds.attributeQuery(leaf, node=node, **{kind: True})


@command("controller", *flags("""
    group:g::c parent:p::eq children:cld::q pickWalkUp:pwu::q pickWalkDown:pwd::q pickWalkLeft:pwl::q pickWalkRight:pwr::q
    unparent:unp::e index:idx:i:eq isController:ic:s:q! allControllers:ac::q
    """), undo=True)
def _controller(c):
    names = c.picked()

    def tag(n):
        if cmds.objectType(n) == "controller":
            return n
        for p in cmds.listConnections(n + ".message", source=False, destination=True, plugs=True) or []:
            if p.endswith(".controllerObject"):
                return p.split(".")[0]
        return None

    if c.query:
        if c.has("isController"):
            name = c.get("isController")
            return tag(names[0] if name is True else name) is not None
        if c.get("allControllers"):
            return cmds.ls(type="controller")
        if (c.get("parent") or c.get("children")) and tag(names[0]) is None:
            raise RuntimeError(f"controller: {names[0]} is not a controller")
        if c.get("parent"):
            up = cmds.listConnections(tag(names[0]) + ".parent", source=True, destination=False)
            return cmds.listConnections(up[0] + ".controllerObject", source=True, destination=False)[0] if up else None
        if c.get("children"):
            kids = cmds.listConnections(tag(names[0]) + ".children", source=True, destination=False) or []
            return [cmds.listConnections(k + ".controllerObject", source=True, destination=False)[0] for k in kids]
        c.unsupported(*c.flags)
        return None
    if c.edit:
        if c.get("parent"):
            child, parent = tag(names[0]), tag(names[1])
            if child is None or parent is None:
                raise RuntimeError(f"controller: {names[0] if child is None else names[1]} is not a controller")
            cmds.connectAttr(parent + ".message", child + ".parent", force=True)
            cmds.connectAttr(child + ".message", parent + ".children", nextAvailable=True)
        return None
    out = []
    for n in names:
        if tag(n):
            continue
        node = cmds.createNode("controller", name=n.split("|")[-1] + "_tag", skipSelect=True)
        cmds.connectAttr(n + ".message", node + ".controllerObject")
        out.append(node)
    return out


@command("displayRGBColor", *flags("create:c::c alpha:a::c hueSaturationValue:hsv::c list:l::c resetToFactory:rf::c"))
def _display_rgb(c):
    c.unsupported("list", "resetToFactory")
    return [0.0, 0.0, 0.0]


@command("colorIndex", *flags("hueSaturationValue:hsv::q resetToFactory:rf::c"))
def _color_index(c):
    """The default 32-colour palette, by index."""
    index = int(c.names()[0])
    if not c.query:
        c.unsupported("resetToFactory")
        raise maya.unsupported("cmds.colorIndex: changing a colour")
    return list(PALETTE[index]) if index < len(PALETTE) else [0.0, 0.0, 0.0]


# Approximate display colours by override index: Lila's own values for the names Maya users know them by.
PALETTE = [(0.47, 0.47, 0.47), (0, 0, 0), (0.25, 0.25, 0.25), (0.6, 0.6, 0.6), (0.61, 0, 0.16), (0, 0.02, 0.38), (0, 0, 1), (0, 0.28, 0.1),
           (0.15, 0, 0.26), (0.78, 0, 0.78), (0.54, 0.28, 0.2), (0.25, 0.14, 0.12), (0.6, 0.15, 0), (1, 0, 0), (0, 1, 0), (0, 0.25, 0.6),
           (1, 1, 1), (1, 1, 0), (0.39, 0.86, 1), (0.26, 1, 0.64), (1, 0.69, 0.69), (0.89, 0.67, 0.47), (1, 1, 0.39), (0, 0.6, 0.33),
           (0.63, 0.41, 0.19), (0.62, 0.63, 0.19), (0.41, 0.63, 0.19), (0.19, 0.63, 0.36), (0.19, 0.63, 0.63), (0.19, 0.4, 0.63),
           (0.44, 0.19, 0.63), (0.63, 0.19, 0.42)]


@command("dirmap", *flags("enable:en::cq mapDirectory:m:a2:c unmapDirectory:um:s:c convertDirectory:cd:s:c! getMappedDirectory:gmd:s:c! getAllMappings:gam::c"))
def _dirmap(c):
    if c.query:
        return bool(_maps) if c.get("enable") else None
    if c.has("mapDirectory"):
        _maps[c.get("mapDirectory")[0]] = c.get("mapDirectory")[1]
    elif c.has("unmapDirectory"):
        _maps.pop(c.get("unmapDirectory"), None)
    elif c.has("getMappedDirectory"):
        return _maps.get(c.get("getMappedDirectory"))
    elif c.get("getAllMappings"):
        return [x for kv in _maps.items() for x in kv]
    elif c.has("convertDirectory"):
        path = c.get("convertDirectory")
        return next((b + path[len(a):] for a, b in _maps.items() if path.startswith(a)), path)
    return None


_maps = {}



@command("help", *flags("popupMode:pm::cq language:lng:s:c documentation:doc::c list:l::c syntaxOnly:so::c"))
def _help(c):
    """Popup help, which Lila always shows as tooltips. Help on a command isn't Maya's text."""
    if c.has("popupMode") and not c.query:
        if not c.get("popupMode"):
            cmds.warning("help: Lila always shows tooltips, so popup help stays on.")
        return None
    if c.query and c.get("popupMode"):
        return True
    raise maya.unsupported("cmds.help: help on a command")


@command("helpLine", *flags("height:h:i:ceq width:w:i:ceq parent:p:s:c backgroundColor:bgc:v:ceq enable:en::ceq visible:vis::ceq manage:m::ceq annotation:ann:s:ceq"))
def _help_line(c):
    """A line of text at the bottom of a window."""
    mode = {"query": {"query": True}, "edit": {"edit": True}}.get(c.mode, {})
    return cmds.text(*c.objects, **c.flags, **mode)
