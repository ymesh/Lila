"""MGlobal, contexts, namespaces, files and selection helpers."""

import os

import _lila

from .core import Api, cmds, prim, strings, unsupported
from .nodes import node_object, node_ref
from .plugs import current_context
from .units import MTime, ui_time


class MDGContext(Api):
    """The time plugs are read at; a context with no time reads them as they are."""

    def __init__(self, time=None):
        if isinstance(time, MDGContext):
            self._time = time._time
        else:
            self._time = None if time is None else time.__copy__()

    def isNormal(self):
        return self._time is None

    isCurrent = isNormal

    def getTime(self):
        if self._time is None:
            return self._ns.MTime(cmds.currentTime(query=True), MTime.uiUnit())
        return self._time.__copy__()

    def copy(self, other):
        self._time = other._time
        return self

    def makeCurrent(self):
        before = current_context[0]
        current_context[0] = None if self._time is None else self
        return before if before is not None else self._ns.MDGContext()

    @classmethod
    def current(cls):
        return current_context[0] if current_context[0] is not None else cls._ns.MDGContext()


class MDGContextGuard(Api):
    def __init__(self, context):
        self._context = context
        self._before = context.makeCurrent()

    def __enter__(self):
        return self._context

    def __exit__(self, *exc):
        self._before.makeCurrent()


class MSelectionMask(Api):
    _names = (
        "kSelectHandles kSelectLocalAxis kSelectIkHandles kSelectIkEffectors kSelectJoints kSelectLights kSelectCameras kSelectLattices "
        "kSelectClusters kSelectSculpts kSelectNonlinears kSelectNurbsCurves kSelectCurvesOnSurfaces kSelectNurbsSurfaces kSelectMeshes "
        "kSelectSubdiv kSelectSketchPlanes kSelectParticleShapes kSelectEmitters kSelectFields kSelectSprings kSelectRigidBodies "
        "kSelectRigidConstraints kSelectCollisionModels kSelectXYZLocators kSelectOrientationLocators kSelectUVLocators kSelectDimensions "
        "kSelectTextures kSelectCVs kSelectHulls kSelectEditPoints kSelectPRootPoints kSelectPTailPoints kSelectMeshVerts kSelectMeshEdges "
        "kSelectMeshFreeEdges kSelectMeshFaces kSelectMeshLines kSelectVertices kSelectEdges kSelectFacets kSelectMeshUVs "
        "kSelectSubdivMeshPoints kSelectSubdivMeshEdges kSelectSubdivMeshFaces kSelectCurveParmPoints kSelectCurveKnots "
        "kSelectSurfaceParmPoints kSelectSurfaceKnots kSelectSurfaceRange kSelectTrimEdge kSelectSurfaceFace kSelectIsoparms "
        "kSelectParticles kSelectLatticePoints kSelectPivots kSelectRotatePivots kSelectScalePivots kSelectSelectHandles "
        "kSelectNParticles kSelectFluids kSelectHairSystems kSelectFollicles kSelectNucleus kSelectNCloths kSelectNRigids "
        "kSelectDynamicConstraints kSelectGuideLines kSelectPointsForGravity kSelectPointsOnCurvesForGravity "
        "kSelectPointsOnSurfacesForGravity kSelectMotionTrails kSelectLocators kSelectJointPivots kSelectPluginLocators"
    ).split()
    _groups = {
        "kSelectObjectsMask": "kSelectHandles kSelectIkHandles kSelectIkEffectors kSelectJoints kSelectLights kSelectCameras "
        "kSelectLattices kSelectClusters kSelectNurbsCurves kSelectNurbsSurfaces kSelectMeshes kSelectSubdiv kSelectXYZLocators",
        "kSelectComponentsMask": "kSelectCVs kSelectHulls kSelectEditPoints kSelectMeshVerts kSelectMeshEdges kSelectMeshFaces "
        "kSelectVertices kSelectEdges kSelectFacets kSelectMeshUVs kSelectLatticePoints kSelectPivots kSelectIsoparms",
    }

    def __init__(self, *masks):
        self._m = frozenset()
        for m in masks:
            self._m |= m._m if isinstance(m, MSelectionMask) else self._set(m)

    @classmethod
    def _set(cls, value):
        if value >= 1000:
            return frozenset(cls._names.index(n) for n in list(cls._groups.values())[value - 1000].split())
        return frozenset((value,))

    def addMask(self, m):
        self._m |= m._m if isinstance(m, MSelectionMask) else self._set(m)
        return self

    def setMask(self, m):
        self._m = frozenset()
        return self.addMask(m)

    def intersects(self, m):
        return bool(self._m & (m._m if isinstance(m, MSelectionMask) else self._set(m)))

    def copy(self, other):
        self._m = other._m
        return self

    def __or__(self, o):
        r = self._ns.MSelectionMask(self)
        return r.addMask(o)

    def __eq__(self, o):
        return isinstance(o, MSelectionMask) and self._m == o._m

    __hash__ = object.__hash__


for _i, _n in enumerate(MSelectionMask._names):
    setattr(MSelectionMask, _n, _i)
for _i, _n in enumerate(MSelectionMask._groups):
    setattr(MSelectionMask, _n, 1000 + _i)


class MRichSelection(Api):
    """The selection with soft-select weights; with soft select off it is the selection alone."""

    def __init__(self):
        self._sel = None

    def getSelection(self, *args):
        if self._sel is None:
            self._sel = self._ns.MSelectionList()
        return self._sel

    def getSymmetry(self, *args):
        return self._ns.MSelectionList()

    def getSymmetryPlane(self, *args):
        raise unsupported("MRichSelection.getSymmetryPlane")

    def setSelection(self, sel):
        self._sel = self._ns.MSelectionList(sel)
        return self

    def clear(self):
        self._sel = self._ns.MSelectionList()
        return self


def _rich(ns):
    r = ns.MRichSelection()
    r._sel = ns.MGlobal.getActiveSelectionList()
    if cmds.softSelect(query=True, softSelectEnabled=True):
        raise unsupported("MGlobal.getRichSelection with soft select on")
    return r


class MGlobal(Api):
    kReplaceList, kXORWithList, kAddToList, kRemoveFromList, kAddToHeadOfList = range(5)
    kSelectObjectMode, kSelectComponentMode, kSelectRootMode, kSelectLeafMode, kSelectTemplateMode = range(5)
    kSurfaceSelectMethod, kWireframeSelectMethod = range(2)
    kInteractive, kBatch, kLibraryApp, kBaseUIMode = range(4)

    @classmethod
    def displayInfo(cls, text):
        _lila.write(1, f"# {text} #\n")

    @classmethod
    def displayWarning(cls, text):
        _lila.write(2, f"# Warning: {text} #\n")

    @classmethod
    def displayError(cls, text):
        _lila.write(3, f"# Error: {text} #\n")

    @classmethod
    def displayString(cls, text):
        _lila.write(1, f"{text}\n")

    @classmethod
    def mayaVersion(cls):
        return str(cmds.about(version=True))

    @classmethod
    def apiVersion(cls):
        return int(cmds.about(apiVersion=True))

    @classmethod
    def mayaState(cls):
        return cls.kBatch if cmds.about(batch=True) else cls.kInteractive

    @classmethod
    def mayaName(cls):
        return "maya"

    @classmethod
    def disableStow(cls):
        return None

    @classmethod
    def isUndoing(cls):
        return prim("busy")("undoing")

    @classmethod
    def isRedoing(cls):
        return prim("busy")("redoing")

    # Selection

    @classmethod
    def getActiveSelectionList(cls, orderedSelectionIfAvailable=False):
        out = cls._ns.MSelectionList()
        flag = {"orderedSelection": True} if orderedSelectionIfAvailable else {"selection": True}
        for n in strings(cmds.ls(long=True, **flag)):
            for item in out._one(n):
                same = next((x for x in out._items if x.key() == item.key() and x.comp and item.comp and x.comp._fn == item.comp._fn), None)
                if same is not None and not orderedSelectionIfAvailable:
                    same.comp.add(item.comp.items())
                else:
                    out._items.append(item)
        return out

    @classmethod
    def setActiveSelectionList(cls, items, listAdjustment=0):
        items._select(_ADJUST[listAdjustment])

    @classmethod
    def setHiliteList(cls, items):
        cmds.hilite([t for i in items._items for t in i.texts()], replace=True)

    @classmethod
    def getHiliteList(cls):
        out = cls._ns.MSelectionList()
        for n in strings(cmds.ls(hilite=True, long=True)):
            out.add(n)
        return out

    @classmethod
    def clearSelectionList(cls):
        cmds.select(clear=True)

    @classmethod
    def getSelectionListByName(cls, name):
        out = cls._ns.MSelectionList()
        names = strings(cmds.ls(name, long=True))
        if not names:
            raise RuntimeError("(kInvalidParameter): Object does not exist")
        for n in names:
            out.add(n)
        return out

    @classmethod
    def selectByName(cls, name, listAdjustment=2):
        cmds.select(name, **{_ADJUST[listAdjustment]: True})

    @classmethod
    def select(cls, obj, component=None, listAdjustment=2):
        if isinstance(component, int):
            component, listAdjustment = None, component
        sel = cls._ns.MSelectionList()
        sel.add(obj if component is None or component.isNull() else (obj, component))
        sel._select(_ADJUST[listAdjustment])

    @classmethod
    def unselect(cls, obj, component=None):
        cls.select(obj, component, cls.kRemoveFromList)

    @classmethod
    def unselectByName(cls, name):
        cmds.select(name, deselect=True)

    @classmethod
    def selectFromScreen(cls, *args):
        raise unsupported("MGlobal.selectFromScreen")

    @classmethod
    def getRichSelection(cls, *args):
        return _rich(cls._ns)

    @classmethod
    def setRichSelection(cls, rich):
        items = rich.getSelection() if isinstance(rich, MRichSelection) else rich
        for i in items._items:
            if i.comp is not None and any(w != 1.0 for w in i.comp.weights.values()):
                raise unsupported("MGlobal.setRichSelection with weights")
        items._select("replace")

    @classmethod
    def selectionMode(cls):
        for mode, flag in ((0, "object"), (1, "component"), (2, "root"), (3, "leaf"), (4, "template")):
            if cmds.selectMode(query=True, **{flag: True}):
                return mode
        return 0

    @classmethod
    def setSelectionMode(cls, mode):
        cmds.selectMode(**{("object", "component", "root", "leaf", "template")[mode]: True})

    @classmethod
    def setComponentSelectionMask(cls, mask):
        flags = {}
        for i in mask._m:
            flag = _MASK_FLAGS.get(MSelectionMask._names[i])
            if flag is None:
                raise unsupported(f"MGlobal.setComponentSelectionMask with {MSelectionMask._names[i]}")
            flags[flag] = True
        cmds.selectType(allComponents=False)
        cmds.selectType(**flags)

    @classmethod
    def componentSelectionMask(cls):
        out = cls._ns.MSelectionMask()
        for name, flag in _MASK_FLAGS.items():
            if cmds.selectType(query=True, **{flag: True}):
                out.addMask(getattr(MSelectionMask, name))
        return out

    @classmethod
    def objectSelectionMask(cls):
        raise unsupported("MGlobal.objectSelectionMask")

    @classmethod
    def setObjectSelectionMask(cls, mask):
        raise unsupported("MGlobal.setObjectSelectionMask")

    # Commands

    @classmethod
    def executeCommand(cls, command, display=False, undo=False):
        from maya import mel

        return mel.eval(command)

    @classmethod
    def executeCommandStringResult(cls, command, display=False, undo=False):
        return str(cls.executeCommand(command, display, undo))

    @classmethod
    def executeCommandOnIdle(cls, command, display=False):
        from maya import mel, utils

        utils.executeDeferred(lambda: mel.eval(command))

    @classmethod
    def executePythonCommand(cls, command, display=False, undo=False):
        import __main__

        try:
            return eval(command, __main__.__dict__)
        except SyntaxError:
            exec(command, __main__.__dict__)
            return None

    @classmethod
    def executePythonCommandStringResult(cls, command, display=False, undo=False):
        return str(cls.executePythonCommand(command, display, undo))

    @classmethod
    def executePythonCommandOnIdle(cls, command, display=False):
        from maya import utils

        utils.executeDeferred(lambda: cls.executePythonCommand(command))

    @classmethod
    def sourceFile(cls, path):
        from maya import mel

        mel.eval(f'source "{path}"')

    @classmethod
    def deleteNode(cls, obj):
        cmds.delete(node_ref(obj).name(True))

    @classmethod
    def viewFrame(cls, time):
        cmds.currentTime(ui_time(time))

    @classmethod
    def getAssociatedSets(cls, items):
        out = cls._ns.MSelectionList()
        for t in items.getSelectionStrings():
            for s in strings(cmds.listSets(object=t)):
                out.add(s, True)
        return out

    @classmethod
    def getAbsolutePathToResources(cls):
        raise unsupported("MGlobal.getAbsolutePathToResources")

    @classmethod
    def getFunctionSetList(cls, obj):
        from .consts import fn_name

        return tuple(fn_name(f) for f in sorted(obj._p.fns())) if obj._p else ()

    @classmethod
    def getAllPathsTo(cls, *args):
        raise unsupported("MGlobal.getAllPathsTo")

    # Up axis

    @classmethod
    def upAxis(cls):
        return cls._ns.MVector(0, 0, 1) if cls.isZAxisUp() else cls._ns.MVector(0, 1, 0)

    @classmethod
    def isYAxisUp(cls):
        return cmds.upAxis(query=True, axis=True) == "y"

    @classmethod
    def isZAxisUp(cls):
        return cmds.upAxis(query=True, axis=True) == "z"

    @classmethod
    def setYAxisUp(cls, rotateView=False):
        cmds.upAxis(axis="y", rotateView=bool(rotateView))

    @classmethod
    def setZAxisUp(cls, rotateView=False):
        cmds.upAxis(axis="z", rotateView=bool(rotateView))

    # Option variables

    @classmethod
    def optionVarExists(cls, name):
        return bool(cmds.optionVar(exists=name))

    @classmethod
    def _option(cls, name, kind):
        if not cls.optionVarExists(name):
            return kind(), False
        return kind(cmds.optionVar(query=name)), True

    @classmethod
    def optionVarIntValue(cls, name):
        return cls._option(name, int)[0]

    @classmethod
    def optionVarDoubleValue(cls, name):
        return cls._option(name, float)[0]

    @classmethod
    def optionVarStringValue(cls, name):
        return cls._option(name, str)[0]

    @classmethod
    def setOptionVarValue(cls, name, value):
        flag = "stringValue" if isinstance(value, str) else "floatValue" if isinstance(value, float) else "intValue"
        cmds.optionVar(**{flag: (name, value)})
        return True

    @classmethod
    def initOptionVar(cls, name, value, category=""):
        if not cls.optionVarExists(name):
            cls.setOptionVarValue(name, value)
        return True

    @classmethod
    def removeOptionVar(cls, name):
        cmds.optionVar(remove=name)
        return True

    @classmethod
    def addToModel(cls, obj):
        raise unsupported("MGlobal.addToModel")

    @classmethod
    def removeFromModel(cls, obj):
        raise unsupported("MGlobal.removeFromModel")

    @classmethod
    def startErrorLogging(cls, *args):
        raise unsupported("MGlobal.startErrorLogging")


_ADJUST = {0: "replace", 1: "toggle", 2: "add", 3: "deselect", 4: "addFirst"}
_MASK_FLAGS = {
    "kSelectCVs": "controlVertex", "kSelectMeshVerts": "polymeshVertex", "kSelectVertices": "vertex", "kSelectMeshEdges": "polymeshEdge",
    "kSelectEdges": "edge", "kSelectMeshFaces": "polymeshFace", "kSelectFacets": "facet", "kSelectMeshUVs": "polymeshUV",
    "kSelectEditPoints": "editPoint", "kSelectHulls": "hull", "kSelectIsoparms": "isoparm", "kSelectLatticePoints": "latticePoint",
}  # fmt: skip


class MNamespace(Api):
    @classmethod
    def addNamespace(cls, name, parent=None):
        cmds.namespace(addNamespace=name, **({"parent": parent} if parent else {}))

    @classmethod
    def currentNamespace(cls):
        n = cmds.namespaceInfo(currentNamespace=True, absoluteName=True)
        return n if n.startswith(":") else ":" + n

    @classmethod
    def setCurrentNamespace(cls, name):
        cmds.namespace(setNamespace=name)

    @classmethod
    def rootNamespace(cls):
        return ":"

    @classmethod
    def namespaceExists(cls, name):
        return bool(cmds.namespace(exists=name))

    @classmethod
    def parentNamespace(cls, name=None):
        name = (name or cls.currentNamespace()).lstrip(":")
        return ":" + name.rsplit(":", 1)[0] if ":" in name else ":"

    @classmethod
    def getNamespaces(cls, parentNamespace=":", recurse=False):
        got = strings(cmds.namespaceInfo(parentNamespace, listOnlyNamespaces=True, recurse=bool(recurse), absoluteName=True))
        return got

    @classmethod
    def getNamespaceObjects(cls, name=":", recurse=False):
        out = cls._ns.MObjectArray()
        for n in strings(cmds.namespaceInfo(name, listOnlyDependencyNodes=True, recurse=bool(recurse), dagPath=True)):
            out.append(node_object(cls._ns, n))
        return out

    @classmethod
    def removeNamespace(cls, name, removeContents=False):
        cmds.namespace(removeNamespace=name, **({"deleteNamespaceContent": True} if removeContents else {}))

    @classmethod
    def renameNamespace(cls, old, new, parent=None):
        cmds.namespace(rename=(old, new), **({"parent": parent} if parent else {}))

    @classmethod
    def moveNamespace(cls, src, dst, force=False):
        cmds.namespace(moveNamespace=(src, dst), force=bool(force))

    @classmethod
    def getNamespaceFromName(cls, name):
        last = name.rsplit("|", 1)[-1]
        return last.rsplit(":", 1)[0] if ":" in last else ""

    @classmethod
    def stripNamespaceFromName(cls, name):
        return "|".join(p.rsplit(":", 1)[-1] for p in name.split("|"))

    @classmethod
    def makeNamepathAbsolute(cls, name):
        if name.startswith(":"):
            return name
        here = cls.currentNamespace()
        return (here if here.endswith(":") else here + ":") + name

    @classmethod
    def relativeNames(cls):
        return bool(cmds.namespace(query=True, relativeNames=True))

    @classmethod
    def setRelativeNames(cls, on):
        cmds.namespace(relativeNames=bool(on))

    @classmethod
    def validateName(cls, name):
        import re

        return re.sub(r"[^\w:]", "_", re.sub(r"^\d", "_", name))


class MFileObject(Api):
    kNone, kExact, kDirMap, kReferenceMappings, kRelative, kBaseName, kInputFile, kInputReference, kStrict = 0, 1, 2, 4, 8, 16, 32, 64, 128

    def __init__(self, other=None):
        self._path, self._method = ("", 1) if other is None else (other._path, other._method)

    def setRawFullName(self, path):
        self._path = path.replace("\\", "/")
        return self

    setFullName = setRawFullName

    def setRawName(self, name):
        d = self.rawPath()
        self._path = f"{d}/{name}" if d else name
        return self

    setName = setRawName

    def setRawPath(self, path):
        path = path.replace("\\", "/").rstrip("/")
        n = self.rawName()
        self._path = f"{path}/{n}"
        return self

    setPath = setRawPath

    def overrideResolvedFullName(self, path, *args):
        self._path = path.replace("\\", "/")
        return self

    def setResolveMethod(self, method):
        self._method = method
        return self

    def rawFullName(self):
        return self._path

    def rawName(self):
        return self._path.rsplit("/", 1)[-1]

    def rawPath(self):
        return self._path.rsplit("/", 1)[0] if "/" in self._path else ""

    def expandedFullName(self):
        return os.path.expandvars(os.path.expanduser(self._path)).replace("\\", "/")

    def expandedPath(self):
        p = self.expandedFullName()
        return p.rsplit("/", 1)[0] if "/" in p else ""

    def _resolved(self):
        p = self.expandedFullName()
        if os.path.isabs(p) or not p:
            return p
        try:
            base = cmds.workspace(query=True, rootDirectory=True)
        except RuntimeError:
            base = os.getcwd()
        return os.path.join(base, p).replace("\\", "/")

    def resolvedFullName(self):
        return self._resolved()

    fullName = resolvedFullName

    def resolvedName(self):
        return self._resolved().rsplit("/", 1)[-1]

    name = resolvedName

    def resolvedPath(self):
        p = self._resolved()
        return p.rsplit("/", 1)[0] + "/" if "/" in p else ""

    path = resolvedPath

    def rawURI(self):
        raise unsupported("MFileObject.rawURI")

    def exists(self):
        return os.path.exists(self._resolved())

    def isSet(self):
        return bool(self._path)

    def copy(self, other):
        self._path, self._method = other._path, other._method
        return self


class MFileIO(Api):
    kLoadDefault, kLoadNoReferences, kLoadAllReferences, kForceLoadAllReferences = range(4)

    @classmethod
    def currentFile(cls):
        return cmds.file(query=True, sceneName=True) or cmds.file(query=True, expandName=True)

    @classmethod
    def fileType(cls):
        return (strings(cmds.file(query=True, type=True)) or [""])[0]

    isNewingFile = classmethod(lambda cls: prim("busy")("newing"))
    isOpeningFile = classmethod(lambda cls: prim("busy")("opening"))
    isReadingFile = classmethod(lambda cls: prim("busy")("opening") or prim("busy")("importing"))
    isWritingFile = classmethod(lambda cls: prim("busy")("saving"))
    isReferencingFile = classmethod(lambda cls: prim("busy")("referencing"))
    isImportingFile = classmethod(lambda cls: prim("busy")("importing"))

    @classmethod
    def newFile(cls, force=False):
        cmds.file(new=True, force=bool(force))

    @classmethod
    def open(cls, path, type=None, force=False, *args):
        cmds.file(path, open=True, force=bool(force), **({"type": type} if type else {}))

    @classmethod
    def importFile(cls, path, type=None, preserve=False, nameSpace=None, *args):
        flags = {"i": True, "preserveReferences": bool(preserve)}
        if type:
            flags["type"] = type
        if nameSpace:
            flags["namespace"] = nameSpace
        cmds.file(path, **flags)

    @classmethod
    def save(cls, force=False):
        cmds.file(save=True, force=bool(force))

    @classmethod
    def saveAs(cls, path, type=None, force=False):
        cmds.file(rename=path)
        cmds.file(save=True, force=bool(force), **({"type": type} if type else {}))

    @classmethod
    def exportSelected(cls, path, type=None, preserve=False):
        cmds.file(path, exportSelected=True, preserveReferences=bool(preserve), **({"type": type} if type else {}))

    @classmethod
    def exportAll(cls, path, type=None, preserve=False):
        cmds.file(path, exportAll=True, preserveReferences=bool(preserve), **({"type": type} if type else {}))

    @classmethod
    def getReferences(cls, *args):
        return strings(cmds.file(query=True, reference=True))

    @classmethod
    def reference(cls, path, *args):
        cmds.file(path, reference=True)

    @classmethod
    def removeReference(cls, path, *args):
        cmds.file(path, removeReference=True)

    @classmethod
    def setCurrentFile(cls, path):
        cmds.file(rename=path)

    @classmethod
    def mustRenameToSave(cls):
        return not cmds.file(query=True, sceneName=True)
