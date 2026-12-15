"""Files, references, namespaces, sets, shading groups and layers."""

import fnmatch
import os
import time

import _lila

import maya
from maya import cmds
from maya._registry import command, flags

FILE_TYPES = {".ma": "mayaAscii", ".mb": "mayaBinary", ".fbx": "FBX", ".obj": "OBJ", ".abc": "Alembic", ".usd": "USD Export", ".lila": "lila"}
_state = {"name": "", "namespace": ":", "renamed": ""}


def _set_current(ns):
    _state["namespace"] = ns
    _lila.maya.set_current_namespace(ns.strip(":"))


def lila(name, /, *args, **kwargs):
    call = dict(kwargs)
    if args:
        call["args"] = list(args)
    return _lila.execute(name, call)


# ---------------------------------------------------------------------------------------------- files


def _outside(kind):
    """Lila opened, saved or cleared the scene itself: its menu, or a script of its own. cmds.file keeps track of what it does."""

    def told():
        if any(_lila.maya.om_busy(what) for what in ("newing", "opening", "saving")):
            return
        _state.update(name="", renamed="")
        if kind != "Save":
            _set_current(":")
            _declared.clear()
            _current_container.clear()
        _lila.maya.om_fire(f"scene:After{kind}")

    return told


for _event, _kind in (("sceneNew", "New"), ("sceneOpened", "Open"), ("sceneSaved", "Save")):
    _lila.maya.om_callback_add(f"event:{_event}", _outside(_kind))


def scene_path():
    return _state["renamed"] or _state["name"] or (lila("sceneInfo") or {}).get("path", "") or ""


def _norm(path):
    path = os.path.expandvars(os.path.expanduser(str(path)))
    if not os.path.isabs(path):
        path = os.path.join(cmds.workspace(query=True, rootDirectory=True), path)
    return path.replace("\\", "/")


def _find(path):
    full = _norm(path)
    if os.path.isfile(full):
        return full
    for ext in (".ma", ".mb", ".lila", ".fbx", ".obj"):
        if os.path.isfile(full + ext):
            return full + ext
    raise RuntimeError(f"File not found: {path}")


def _ext(path):
    return os.path.splitext(path)[1].lower()


def _open(path):
    if _ext(path) in (".ma", ".mb"):
        _name_shapes(lila("mayaOpen", path, force=True))
    elif _ext(path) == ".lila":
        lila("openScene", path, force=True)
    else:
        lila("newScene")
        lila("importFile", path)
    _state.update(name=path, renamed="")
    _set_current(":")
    _declared.clear()
    _current_container.clear()


def _name_shapes(report):
    """Gives shapes Lila folded into their transform the names they had in the Maya file."""
    names = (report or {}).get("mayaNames", {}) if isinstance(report, dict) else {}
    for path, lila_name in names.items():
        parent = path.rsplit("|", 1)[0]
        if not parent or names.get(parent) != lila_name:
            continue
        ns = lila_name.rsplit("|", 1)[-1].rpartition(":")[0]
        shape = path.rsplit("|", 1)[-1].rpartition(":")[2]
        shape = f"{ns}:{shape}" if ns else shape
        try:
            transform = cmds.ls(lila_name, long=True)
            shapes = cmds.listRelatives(transform[0], shapes=True) if transform else None
            if shapes and shapes[0] != shape:
                _lila.maya.set_meta(transform[0], "shape", shape)
        except (RuntimeError, ValueError):
            pass


def _import(path, namespace):
    before = set(cmds.ls(long=True))
    parent_ns = _state["namespace"].strip(":")
    full = ":".join(n for n in (parent_ns, namespace) if n and n != ":")
    if _ext(path) in (".ma", ".mb"):
        _name_shapes(lila("mayaImport", path, report=True, **({"namespace": full} if full else {})))
    elif full:
        raise maya.unsupported(f"cmds.file: importing {_ext(path)} into a namespace")
    else:
        lila("importFile", path)
    return [n for n in cmds.ls(long=True) if n not in before]


_references = {}


def _reference_nodes():
    """{reference node: entry}, refreshed from Lila's references."""
    out = {}
    for entry in lila("references") or []:
        ns = entry.get("namespace") or entry.get("name")
        out[_references.get(ns, f"{ns}RN")] = entry
    return out


def _reference_of(name):
    """A reference node by its name, its file, or a node it holds."""
    nodes = _reference_nodes()
    if name in nodes:
        return name
    wanted = os.path.normcase(os.path.normpath(_strip_copy(name)))
    for node, entry in nodes.items():
        if os.path.normcase(os.path.normpath(entry.get("path", ""))) == wanted or _source(entry) == wanted:
            return node
    short = str(name).split("|")[-1].split(".")[0]
    if ":" in short:
        for node, entry in nodes.items():
            if short.startswith(f"{entry.get('namespace')}:"):
                return node
    return None


def _strip_copy(path):
    return path[: path.rindex("{")] if path.endswith("}") and "{" in path else path


def _source(entry):
    return os.path.normcase(os.path.normpath(entry.get("source") or entry.get("path", "")))


def _save(path):
    if _ext(path) != ".lila":
        raise maya.unsupported(f"cmds.file: saving {FILE_TYPES.get(_ext(path), _ext(path))} scenes (Lila saves .lila)")
    lila("saveScene", path)
    _state.update(name=path, renamed="")
    return path


_EXPORT_TYPES = {"FBX export": ".fbx", "OBJexport": ".obj", "mayaAscii": ".ma", "mayaBinary": ".mb", "lila": ".lila", "Alembic": ".abc"}


def _export(path, kind, names):
    ext = _EXPORT_TYPES.get(kind, _ext(path)) if kind else _ext(path)
    if ext in (".ma", ".mb"):
        raise maya.unsupported("cmds.file: exporting mayaAscii or mayaBinary")
    if _ext(path) != ext:
        path += ext
    selected = cmds.ls(selection=True, long=True)
    try:
        if names is not None:
            cmds.select(names, replace=True)
        else:
            cmds.select(all=True)
        lila("exportFile", path)
    finally:
        cmds.select(selected, replace=True) if selected else cmds.select(clear=True)
    return path


@command("file", *flags("""
    new:new::c newFile:newFile::c open:o::c save:s::c rename:rn:s:c import:i::c i:i_::c exportSelected:es::c exportAll:ea::c reference:r::cq
    removeReference:rr::c importReference:ir::c loadReference:lr:s:c unloadReference:ur:s:c replaceReference:rpr_:s:c
    force:f::c type:typ:s*:cq namespace:ns:s:cqe options:op:s:c preserveReferences:pr::c returnNewNodes:rnn::c
    mergeNamespacesOnClash:mnc::c ignoreVersion:iv::c prompt:pmt::cq groupReference:gr::c groupName:gn:s:c
    loadReferenceDepth:lrd:s:c referenceNode:rfn:s:cq sharedReferenceFile:srf::c sharedNodes:shd:s*:c
    sceneName:sn::q shortName:shn::q expandName:exn::q exists:ex::q list:l::q modified:mf::cqe location:loc::q
    renamingPrefix:rpr:s:c constructionHistory:ch::c channels:chn::c constraints:con::c expressions:exp::c shader:sh::c
    executeScriptNodes:esn::c defaultNamespace:dns::c anyModified:amf::q withoutCopyNumber:wcn::q
    preserveName:pn::c renameAll:ra::c saveReference:sr::c deferReference:dr::c preserveUndo:pu::c
    importTimeRange:itr:s:c renameToSave:rts::cq lockReference:lck::cq unresolvedName:un::q namespaceOption:nso_:s:c
    groupLocator:gl::c uiConfiguration:uc::c
    """))
def _file(c):
    """cmds.file, telling the scene callbacks before and after."""
    if c.has("newFile"):
        c.flags["new"] = c.flags.pop("newFile")
    kind = next((k for f, k in (("new", "New"), ("open", "Open"), ("save", "Save"), ("import", "Import"), ("i", "Import"), ("exportSelected", "Export"),
                                ("exportAll", "Export"), ("reference", "CreateReference"), ("removeReference", "RemoveReference"),
                                ("loadReference", "LoadReference")) if c.get(f)), None) if c.mode == "create" else None
    if kind is None:
        return _file_run(c)
    if not _lila.maya.om_fire(f"check:Before{kind}Check"):
        raise RuntimeError("File operation cancelled by user supplied callback.")
    doing = {"New": "newing", "Open": "opening", "Save": "saving", "Import": "importing", "Export": "exporting"}.get(kind, "referencing")
    _lila.maya.om_set_busy(doing, True)
    try:
        _lila.maya.om_fire(f"scene:Before{kind}")
        result = _file_run(c)
    finally:
        _lila.maya.om_set_busy(doing, False)
    _lila.maya.om_fire(f"scene:After{kind}")
    return result


def _file_run(c):
    names = c.names()
    if c.query:
        return _file_query(c, names)
    if c.edit:
        if c.has("modified"):
            return None
        if c.has("namespace"):
            c.unsupported("namespace")
        return None
    path = names[0] if names else ""
    if c.get("new"):
        lila("newScene")
        _state.update(name="", renamed="")
        _set_current(":")
        _declared.clear()
        _current_container.clear()
        return "untitled"
    if c.get("rename") is not None:
        _state["renamed"] = _norm(c.get("rename"))
        return _state["renamed"]
    if c.get("open"):
        found = _find(path)
        _open(found)
        return cmds.ls(long=True) if c.get("returnNewNodes") else found
    if c.get("save"):
        target = scene_path()
        if not target:
            raise RuntimeError("file: Cannot save a scene without a name. Use file -rename first.")
        kind = (c.get("type") or [""])[0]
        if kind in ("mayaAscii", "mayaBinary"):
            raise maya.unsupported(f"cmds.file: type '{kind}' when saving")
        return _save(target)
    if c.get("exportSelected"):
        selected = cmds.ls(selection=True, long=True)
        if not selected:
            raise RuntimeError("file: Nothing is selected to export.")
        return _export(_norm(path), (c.get("type") or [""])[0], selected)
    if c.get("exportAll"):
        return _export(_norm(path), (c.get("type") or [""])[0], None)
    if c.get("removeReference"):
        node = c.get("referenceNode") or _reference_of(path)
        entry = _reference_nodes().get(node)
        if not entry:
            raise RuntimeError(f"file: no reference {node or path}")
        lila("removeReference", entry["namespace"])
        _references.pop(entry["namespace"], None)
        return None
    if c.get("importReference"):
        node = c.get("referenceNode") or _reference_of(path)
        lila("importReference", _reference_nodes()[node]["namespace"])
        return None
    if c.get("loadReference"):
        node = c.get("loadReference")
        entry = _reference_nodes().get(node)
        if not entry:
            raise RuntimeError(f"file: no reference {node}")
        ns = entry["namespace"]
        if path and os.path.normcase(os.path.normpath(_norm(path))) != _source(entry):
            lila("removeReference", ns)
            _reference(_find(path), ns)
            _references[ns] = node
        else:
            lila("loadReference", ns)
        return path or entry.get("path")
    if c.get("unloadReference"):
        c.unsupported("unloadReference")
    if c.get("reference"):
        found = _find(path)
        ns = c.get("namespace")
        if ns is None or ns == ":":
            if ns == ":":
                raise maya.unsupported("cmds.file: referencing into the root namespace")
            ns = c.get("renamingPrefix") or os.path.splitext(os.path.basename(found))[0]
        before = set(cmds.ls(long=True))
        ns = _reference(found, ns)
        new = [n for n in cmds.ls(long=True) if n not in before]
        if c.get("groupReference"):
            tops = [n for n in new if n.count("|") == 1 and cmds.objectType(n, isAType="transform")]
            group = cmds.group(empty=True, name=c.get("groupName") or f"{ns}RNgroup")
            if tops:
                cmds.parent(tops, group)
            new = [group] + [n for n in cmds.ls(long=True) if n not in before and n != group]
        return [f"{ns}RN"] + new if c.get("returnNewNodes") else found
    if c.get("import") or c.get("i"):
        found = _find(path)
        ns = c.get("namespace")
        if ns is None and not c.get("mergeNamespacesOnClash") and not c.has("renamingPrefix"):
            ns = None
        new = _import(found, ns)
        if c.get("groupLocator") and any(n.count("|") == 1 for n in new):
            raise maya.unsupported("cmds.file: groupLocator on an import with objects in it")
        if c.get("groupReference"):
            tops = [n for n in new if n.count("|") == 1 and cmds.objectType(n, isAType="transform")]
            group = cmds.group(empty=True, name=c.get("groupName") or "group1")
            if tops:
                cmds.parent(tops, group)
        return new if c.get("returnNewNodes") else found
    if c.has("modified") or c.has("prompt") or c.has("renameToSave"):
        return None
    raise maya.unsupported(f"cmds.file({', '.join(sorted(c.flags))})")


def _reference(path, ns):
    taken = {e.get("namespace") for e in lila("references") or []}
    base, n = ns, 1
    while ns in taken:
        ns = f"{base}{n}"
        n += 1
    lila("mayaReference" if _ext(path) in (".ma", ".mb") else "createReference", path, namespace=ns)
    return ns


def _file_query(c, names):
    if c.get("sceneName"):
        path = scene_path()
        return os.path.basename(path) if c.get("shortName") else path
    if c.get("location"):
        return scene_path() or "unknown"
    if c.get("expandName"):
        return _norm(names[0]) if names else scene_path() or cmds.workspace(query=True, rootDirectory=True) + "untitled"
    if c.get("exists"):
        return os.path.exists(_norm(names[0])) if names else False
    if c.get("modified") or c.get("anyModified"):
        return bool((lila("sceneInfo") or {}).get("modified", False))
    if c.get("reference"):
        return [e.get("source") or e.get("path") for e in _reference_nodes().values()]
    if c.get("referenceNode"):
        return _reference_of(names[0])
    if c.get("namespace"):
        node = _reference_of(names[0])
        return _reference_nodes()[node]["namespace"].split(":")[-1] if node else ""
    if c.get("list"):
        return [p for p in [scene_path()] + [e.get("path") for e in _reference_nodes().values()] if p]
    if c.get("type"):
        path = names[0] if names else scene_path()
        return [FILE_TYPES.get(_ext(path), "mayaAscii")]
    if c.get("prompt"):
        return False
    if c.get("renameToSave"):
        return False
    if c.get("shortName"):
        return os.path.basename(names[0] if names else scene_path())
    raise maya.unsupported(f"cmds.file({', '.join(sorted(c.flags))}) in query mode")


@command("referenceQuery", *flags("""
    isNodeReferenced:inr::c referenceNode:rfn::c filename:f::c nodes:n::c namespace:ns::c isLoaded:il::c dagPath:dp::c
    parentNamespace:pns::c topReference:tr::c parent:p::c child:ch::c withoutCopyNumber:wcn::c unresolvedName:un::c
    shortName:shn::c referenceNode:rfn::c showDagPath:sdp::c showNamespace:sns::c
    editStrings:es::c editNodes:en::c editAttrs:ea::c failedEdits:fld::c successfulEdits:scs::c onReferenceNode:orn:s:c
    """))
def _reference_query(c):
    name = c.names()[0]
    if c.get("isNodeReferenced"):
        return bool(cmds.ls(name, referencedNodes=True))
    c.unsupported("editStrings", "editNodes", "editAttrs", "child", "parent")
    node = _reference_of(name)
    if not node:
        raise RuntimeError(f"Referenced file '{name}' was not found.")
    entry = _reference_nodes()[node]
    if c.get("referenceNode"):
        return node
    if c.get("filename"):
        path = (entry.get("source") or entry.get("path")).replace("\\", "/")
        return os.path.basename(path) if c.get("shortName") else path
    if c.get("namespace"):
        return ":" + entry["namespace"] if not c.get("shortName") else entry["namespace"].split(":")[-1]
    if c.get("parentNamespace"):
        return [":".join(entry["namespace"].split(":")[:-1])]
    if c.get("isLoaded"):
        return bool(entry.get("loaded", True))
    if c.get("nodes"):
        prefix = entry["namespace"] + ":"
        return [n for n in cmds.ls(long=bool(c.get("dagPath"))) if n.split("|")[-1].startswith(prefix)] or None
    raise maya.unsupported(f"cmds.referenceQuery({', '.join(sorted(c.flags))})")


# ---------------------------------------------------------------------------------------------- namespaces

_declared = set()


def namespaces():
    """Every namespace, from the nodes in them and the ones declared empty."""
    out = set(_declared)
    for n in cmds.ls():
        parts = n.split("|")[-1].split(":")[:-1]
        for i in range(1, len(parts) + 1):
            out.add(":".join(parts[:i]))
    return out


def _absolute(ns):
    ns = ns.strip(":") if ns.startswith(":") else ":".join(p for p in (_state["namespace"].strip(":"), ns) if p)
    return ns.strip(":")


def _in_namespace(ns, deep=True):
    prefix = ns + ":" if ns else ""
    out = []
    for n in cmds.ls(long=True):
        short = n.split("|")[-1]
        rest = short[len(prefix):]
        if short.startswith(prefix) and (deep or ":" not in rest):
            out.append(n)
    return out


def _move_nodes(ns, target):
    for n in sorted(_in_namespace(ns), key=lambda p: -p.count("|")):
        if not cmds.objExists(n):
            continue
        rest = n.split("|")[-1][len(ns) + 1:]
        if cmds.objectType(n, isAType="shape") and cmds.listRelatives(n, parent=True):
            continue
        cmds.rename(n, f"{target}:{rest}" if target else rest)


@command("namespace", *flags("""
    add:add:s:c addNamespace:addNamespace:s:c set:set:s:c setNamespace:set:s:c exists:ex:s:c! removeNamespace:rm:s:c deleteNamespaceContent:dnc::c
    mergeNamespaceWithRoot:mnr::c mergeNamespaceWithParent:mnp::c mergeNamespaceWithOther:mno:s:c moveNamespace:mv:s2:c
    parent:p:s:c rename:ren:s2:c force:f::c relativeNames:rel::cq recurse:r::q isRootNamespace:ir:s:c! absoluteName:an::q
    collapseAncestors:ch:s:c validateName:vn:s:c!
    """), undo=True)
def _namespace(c):
    if c.has("addNamespace"):
        c.flags["add"] = c.flags.pop("addNamespace")
    if c.query:
        return False
    if c.has("exists"):
        ns = c.get("exists")
        return ns in (":", "") or _absolute(ns) in namespaces() or ns.strip(":") in namespaces()
    if c.has("isRootNamespace"):
        return c.get("isRootNamespace") in (":", "")
    if c.has("validateName"):
        return "".join(ch if ch.isalnum() or ch == "_" else "_" for ch in c.get("validateName"))
    if c.has("set") or c.has("setNamespace"):
        ns = c.get("set", c.get("setNamespace"))
        full = _absolute(ns) if ns != ":" else ""
        if full and full not in namespaces():
            raise RuntimeError(f"The namespace '{ns}' does not exist.")
        _set_current(":" + full)
        return _state["namespace"]
    if c.has("add"):
        ns = c.get("add")
        if c.has("parent"):
            full = ":".join(p for p in (c.get("parent").strip(":"), ns.strip(":")) if p)
        else:
            full = _absolute(ns)
        if full in namespaces():
            raise RuntimeError(f"The namespace '{ns}' already exists.")
        for i in range(1, len(full.split(":")) + 1):
            _declared.add(":".join(full.split(":")[:i]))
        return full
    if c.has("removeNamespace"):
        ns = _absolute(c.get("removeNamespace"))
        if ns not in namespaces():
            raise RuntimeError(f"The namespace '{c.get('removeNamespace')}' does not exist.")
        if c.get("mergeNamespaceWithRoot"):
            _move_nodes(ns, "")
        elif c.get("mergeNamespaceWithParent"):
            _move_nodes(ns, ":".join(ns.split(":")[:-1]))
        elif c.get("mergeNamespaceWithOther") is not None:
            _move_nodes(ns, c.get("mergeNamespaceWithOther").strip(":"))
        elif c.get("deleteNamespaceContent"):
            for n in _in_namespace(ns):
                if cmds.objExists(n):
                    cmds.delete(n)
        elif _in_namespace(ns):
            raise RuntimeError(f"The namespace '{ns}' is not empty.")
        for d in [d for d in _declared if d == ns or d.startswith(ns + ":")]:
            _declared.discard(d)
        if _state["namespace"].strip(":").startswith(ns):
            _set_current(":")
        return None
    if c.has("rename"):
        old, new = c.get("rename")
        parent = c.get("parent") or ":".join(old.strip(":").split(":")[:-1])
        target = ":".join(p for p in (parent.strip(":"), new) if p)
        _move_nodes(old.strip(":"), target)
        _declared.discard(old.strip(":"))
        _declared.add(target)
        return target
    if c.has("moveNamespace"):
        source, target = c.get("moveNamespace")
        _move_nodes(source.strip(":"), target.strip(":"))
        return None
    if c.has("relativeNames"):
        if c.get("relativeNames"):
            c.unsupported("relativeNames")
        return None
    raise maya.unsupported(f"cmds.namespace({', '.join(sorted(c.flags))})")


@command("namespaceInfo", *flags("""
    currentNamespace:cur::c listNamespace:ls::c listOnlyNamespaces:lon::c listOnlyDependencyNodes:lod::c recurse:r::c
    absoluteName:an::c parent:p::c fullName:fn::c shortName:sn::c baseName:bn::c isRootNamespace:ir::c internal:int::c
    dagPath:dp::c
    """))
def _namespace_info(c):
    names = c.names()
    given = names[0] if names else _state["namespace"]
    ns = given.strip(":")
    absolute = ":" if c.get("absoluteName") else ""
    if c.get("currentNamespace"):
        current = _state["namespace"].strip(":")
        return (":" + current) if c.get("absoluteName") or not current else current
    if c.get("parent"):
        up = ":".join(ns.split(":")[:-1])
        return up and absolute + up or ":"
    if c.get("isRootNamespace"):
        return not ns
    if c.get("shortName") or c.get("baseName"):
        return ns.split(":")[-1]
    if c.get("fullName"):
        return absolute + ns
    prefix = ns + ":" if ns else ""
    if not ns and not names:
        prefix = ""
    out = []
    if c.get("listOnlyNamespaces") or c.get("listNamespace"):
        found = sorted(n for n in namespaces() | ({"UI", "shared"} if not ns else set()) if n.startswith(prefix) and n != ns)
        if not c.get("recurse"):
            found = [n for n in found if ":" not in n[len(prefix):]]
        out += [absolute + n for n in found]
    if c.get("listOnlyDependencyNodes") or c.get("listNamespace"):
        nodes = _in_namespace(ns, bool(c.get("recurse")))
        out += [n if c.get("dagPath") else absolute + n.split("|")[-1] for n in nodes]
    return out or None


# ---------------------------------------------------------------------------------------------- sets and shading


def is_set(name):
    return cmds.objExists(name) and cmds.objectType(name, isAType="objectSet")


def is_shading_group(name):
    return cmds.objExists(name) and cmds.nodeType(name) == "shadingEngine"


def shader_of(sg):
    if sg == "initialShadingGroup":
        return None
    found = cmds.listConnections(sg + ".surfaceShader", source=True, destination=False)
    return found[0] if found else None


def _info(node):
    for info in lila("listSets", info=True) or []:
        if info.get("name") == node:
            return info
    return {"members": []}


def _set_members(name):
    if is_shading_group(name):
        return _shaded_by(name)
    kids = cmds.listConnections(name + ".childSets", source=True, destination=False) if cmds.attributeQuery("childSets", node=name, exists=True) else None
    return list(_info(name)["members"]) + list(kids or [])


def _shaded_by(sg):
    material = shader_of(sg)
    out = []
    for mesh in cmds.ls(type="mesh", long=True, noIntermediate=True):
        slots, names = _lila.mesh_material_array(_lila_name(mesh))
        used = {names[i] if i < len(names) else "" for i in set(slots.tolist())}
        mine = {n for n in used if n == material or (material is None and (n == "initialShading_lambert" or not (n and cmds.objExists(n))))}
        if used and mine == used:
            out.append(cmds.ls(mesh)[0])
        elif mine:
            node = cmds.ls(cmds.listRelatives(mesh, parent=True, fullPath=True)[0])[0]
            ids = [f for f, i in enumerate(slots.tolist()) if (names[i] if i < len(names) else "") in mine]
            out += cmds.ls([f"{node}.f[{i}]" for i in ids])
    return out


def _lila_name(name):
    """The Lila path behind a Maya name (a combined shape's is its transform's)."""
    found = cmds.ls(name, long=True)
    if not found:
        raise RuntimeError(f"No object matches name: {name}")
    return _lila.maya.om_name(_lila.maya.om_id(found[0])[0], False, True)


def _assign(sg, names):
    material = shader_of(sg)
    faces, objs = {}, []
    for n in names:
        node, _, part = n.partition(".")
        if part.startswith("f["):
            for f in cmds.ls(n, flatten=True):
                faces.setdefault(node, []).append(int(f[f.rindex("[") + 1 : -1]))
        elif cmds.objectType(node, isAType="shape"):
            objs.append(_lila_name(node))
        else:
            objs += [_lila_name(s) for s in cmds.listRelatives(node, allDescendents=True, fullPath=True, type="mesh") or []]
    if material is None:
        if sg != "initialShadingGroup":
            raise RuntimeError(f"{sg} has no surface shader to assign")
        material = _default_material()
    if objs:
        lila("assignMaterial", material, *dict.fromkeys(objs))
    for node, ids in faces.items():
        lila("assignMaterial", material, _lila_name(node), faces=ids)


def _default_material():
    if not cmds.ls("initialShading_lambert"):
        cmds.createNode("lambert", name="initialShading_lambert", skipSelect=True)
    return "initialShading_lambert"


@command("sets", *flags("""
    name:n:s:c empty:em::c renderable:r::c noSurfaceShader:nss::c text:t:s:cqe addElement:add:s:e addElement:add:s:ce
    forceElement:fe:s:e include:in:s:e remove:rm:s:e clear:cl:s:e isMember:im:s:c! nodesOnly:no::cq size:s::q
    union:un:s:c! intersection:int:s:c! subtract:sub:s:c! flatten:fl:s:e facets:fc::c edges:eg::c vertices:v::c
    editPoints:ep::c split:sp:s:c! warning:w::e
    """), undo=True)
def _sets(c):
    names = c.names()
    if c.query:
        if c.get("size"):
            return len(_set_members(names[0]))
        if c.has("nodesOnly"):
            nodes = [m.split(".")[0] for m in _set_members(names[0])]
            return list(dict.fromkeys(nodes)) or None
        if c.has("text"):
            return ""
        found = []
        for n in names:
            found += _set_members(n)
        return found or None
    for op in ("addElement", "include", "forceElement"):
        if c.has(op):
            target = c.get(op)
            items = names or cmds.ls(selection=True)
            if is_shading_group(target):
                _assign(target, items)
            else:
                _add(target, items)
            return None if op == "forceElement" else target
    if c.has("remove"):
        target = c.get("remove")
        items = names or cmds.ls(selection=True)
        if is_shading_group(target):
            # Lila always shades a mesh, so faces can't be left in no shading group.
            raise maya.unsupported("cmds.sets: removing from a shading group")
        kids = [i for i in items if is_set(i)]
        for k in kids:
            for plug in cmds.listConnections(k, source=False, destination=True, plugs=True) or []:
                if plug.startswith(target + ".childSets"):
                    cmds.disconnectAttr(k + ".message", plug)
        rest = [_member(i) for i in items if i not in kids]
        if rest:
            lila("removeFromSet", target, *rest)
        return target
    if c.has("clear"):
        target = c.get("clear")
        members = _info(target)["members"]
        if members:
            lila("removeFromSet", target, *members)
        return target
    if c.has("isMember"):
        have = set(cmds.ls(_set_members(c.get("isMember")), flatten=True, long=True))
        want = cmds.ls(names, flatten=True, long=True)
        return bool(want) and all(w in have for w in want)
    for op in ("union", "intersection", "subtract"):
        if c.has(op):
            lists = [set(cmds.ls(_set_members(n) if is_set(n) else n, flatten=True)) for n in [c.get(op)] + names]
            out = lists[0]
            for other in lists[1:]:
                out = out | other if op == "union" else out & other if op == "intersection" else out - other
            return sorted(out)
    c.unsupported("flatten", "split", "facets", "edges", "vertices", "editPoints")
    if c.edit:
        return None
    items = [] if c.get("empty") else (names or cmds.ls(selection=True))
    name = c.get("name") or ("set#" if not c.get("renderable") else "shadingEngine#")
    if c.get("renderable") or c.get("noSurfaceShader"):
        node = cmds.createNode("shadingEngine", name=name, skipSelect=True)
        if items:
            _assign(node, items)
        return node
    node = cmds.createNode("objectSet", name=name, skipSelect=True)
    if items:
        _add(node, items)
    return node


def _member(item):
    node, dot, part = item.partition(".")
    return _lila_name(node) + dot + part


def _add(target, items):
    plain = []
    for i in items:
        if is_set(i):
            if not cmds.attributeQuery("childSets", node=target, exists=True):
                cmds.addAttr(target, longName="childSets", attributeType="message", multi=True, hidden=True)
            taken = cmds.listConnections(target + ".childSets", source=True, destination=False) or []
            if i not in taken:
                cmds.connectAttr(i + ".message", target + ".childSets", nextAvailable=True)
        else:
            plain.append(_member(i))
    if plain:
        lila("addToSet", target, *plain)


@command("listSets", *flags("type:t:i:c object:o:s:c extendToShape:ets::c allSets:allSets::c"))
def _list_sets(c):
    everything = cmds.ls(type="objectSet")
    if c.get("type") == 1:
        everything = [s for s in everything if is_shading_group(s)]
    elif c.get("type") == 2:
        everything = [s for s in everything if not is_shading_group(s)]
    if not c.get("object"):
        return everything
    wanted = set(cmds.ls(c.get("object"), long=True))
    if c.get("extendToShape"):
        wanted |= set(cmds.listRelatives(c.get("object"), shapes=True, fullPath=True) or [])
    out = [s for s in everything if wanted & set(cmds.ls([m.split(".")[0] for m in _set_members(s)], long=True))]
    return out or None


@command("hyperShade", *flags("assign:a:s:c objects:o:s:c listUpstreamNodes:lun:s:c shaderNetworksSelectMaterialNodes:smn::c"), undo=True)
def _hypershade(c):
    if c.has("assign"):
        shader = c.get("assign")
        sg = shader if is_shading_group(shader) else shading_group_for(shader)
        _assign(sg, c.picked())
        return None
    if c.has("objects"):
        members = []
        for sg in cmds.ls(type="shadingEngine") + ["initialShadingGroup"]:
            if shader_of(sg) == c.get("objects") or (sg == "initialShadingGroup" and c.get("objects") == "lambert1"):
                members += _shaded_by(sg)
        cmds.select(members, replace=True) if members else cmds.select(clear=True)
        return None
    if c.get("shaderNetworksSelectMaterialNodes"):
        found = set()
        for shape in cmds.ls(selection=True, dagObjects=True, type="mesh", long=True):
            for sg in cmds.ls(type="shadingEngine"):
                if cmds.ls(shape)[0] in _shaded_by(sg) and shader_of(sg):
                    found.add(shader_of(sg))
        cmds.select(sorted(found), replace=True) if found else cmds.select(clear=True)
        return None
    raise maya.unsupported(f"cmds.hyperShade({', '.join(sorted(c.flags))})")


def shading_group_for(shader):
    for plug in cmds.listConnections(shader, source=False, destination=True, plugs=True) or []:
        if plug.endswith(".surfaceShader"):
            return plug.split(".")[0]
    sg = cmds.createNode("shadingEngine", name=shader + "SG", skipSelect=True)
    cmds.connectAttr(shader + ".outColor", sg + ".surfaceShader")
    return sg


# ---------------------------------------------------------------------------------------------- display layers


@command("createDisplayLayer", *flags("name:n:s:c empty:e::c noRecurse:nr::c number:num:i:c makeCurrent:mc::c"), undo=True)
def _create_layer(c):
    names = [] if c.get("empty") else c.targets()
    call = {"name": c.get("name") or "layer#"}
    if not names:
        call["empty"] = True
    r = lila("createDisplayLayer", *[_lila_name(n) for n in names], **call)
    return r if isinstance(r, str) else (r or {}).get("name", call["name"])


@command("editDisplayLayerMembers", *flags("noRecurse:nr::c fullNames:fn::q"), undo=True)
def _layer_members(c):
    names = c.names()
    if c.query:
        for layer in lila("listDisplayLayers") or []:
            if layer.get("name") == names[0]:
                return [cmds.ls(m, long=bool(c.get("fullNames")))[0] for m in layer.get("members", [])] or None
        return None
    layer, objs = names[0], names[1:]
    if layer == "defaultLayer":
        lila("removeFromDisplayLayer", *[_lila_name(o) for o in objs])
    elif objs:
        lila("editDisplayLayerMembers", layer, *[_lila_name(o) for o in objs])
    return None


# ---------------------------------------------------------------------------------------------- history


@command("listHistory", *flags("""
    future:f::c pruneDagObjects:pdo::c allConnections:ac::c breadthFirst:bf::c groupLevels:gl::c interestLevel:il:i:c
    allFuture:af::c allGraphs:ag::c leaf:lf::c levels:lv:i:c futureLocalAttr:fl::c futureWorldAttr:fw::c
    historyAttr:ha::c fullNodeName:fnn::c
    """))
def _list_history(c):
    c.unsupported("futureLocalAttr", "futureWorldAttr", "historyAttr")
    start = []
    for n in c.targets():
        node = n.split(".")[0]
        shapes = cmds.listRelatives(node, shapes=True, fullPath=True) if cmds.objectType(node) == "transform" else None
        start += shapes or [node]
    out, seen = [], set()
    queue = [(cmds.ls(n)[0], 0) for n in start]
    limit = c.get("levels") or 0
    while queue:
        node, depth = queue.pop(0 if c.get("breadthFirst") else -1)
        if node in seen:
            continue
        seen.add(node)
        if not (c.get("pruneDagObjects") and cmds.objectType(node, isAType="dagNode")):
            out.append(node)
        if limit and depth >= limit:
            continue
        near = cmds.listConnections(node, source=not c.get("future"), destination=bool(c.get("future")), shapes=True) or []
        for n in reversed(list(dict.fromkeys(near))):
            if not c.get("allConnections") and cmds.objectType(n) in ("shadingEngine", "displayLayer", "objectSet"):
                continue
            queue.append((n, depth + 1))
    return out or None


@command("fileInfo", *flags("remove:rm:s:c"))
def _file_info(c):
    data = dict(_lila.scene_data("mayaFileInfo") or {})
    names = c.names()
    if c.has("remove"):
        data.pop(c.get("remove"), None)
    elif c.query:
        if not names:
            return [x for kv in data.items() for x in kv]
        return [data[names[0]]] if names[0] in data else []
    else:
        data.update(zip(names[::2], names[1::2]))
    _lila.set_scene_data("mayaFileInfo", data)
    return None


# ---------------------------------------------------------------------------------------------- containers

_current_container = {}


def _members(container):
    """The container's nodes, by uuid, still in the scene."""
    uuids = _lila.maya.get_meta(container, "members") or []
    return [n for n in (cmds.ls(u) for u in uuids) if n for n in n]


def _keep_members(container, names):
    uuids = list(_lila.maya.get_meta(container, "members") or [])
    for n in names:
        for u in cmds.ls(n, uuid=True) or []:
            if u not in uuids:
                uuids.append(u)
    _lila.maya.set_meta(container, "members", uuids)


def _gather_current():
    """Nodes made while a container is current go into it."""
    name, before = _current_container.get("name"), _current_container.get("before")
    if name and cmds.objExists(name):
        _keep_members(name, [n for n in cmds.ls(long=True) if n not in before and n != cmds.ls(name, long=True)[0]])
        _current_container["before"] = set(cmds.ls(long=True))


@command("container", *flags("""
    name:n:s:c current:c::cqe addNode:an:s*:ce nodeList:nl::q connectionList:cl::q publishAndBind:pb:s2:e
    publishName:pn:s:eq bindAttr:ba:s2:eq unbindAttr:ua:s:eq includeNetwork:inc::ce includeHierarchyBelow:ihb::ce preview:p::c
    type:typ:s:cq force:f::ce
    """), undo=True)
def _container(c):
    c.unsupported("includeNetwork", "includeHierarchyBelow", "preview", "publishName", "bindAttr", "unbindAttr")
    if c.has("type") and c.get("type") != "container":
        raise maya.unsupported(f"cmds.container: type '{c.get('type')}'")
    names = c.names()
    if c.query:
        target = names[0] if names else _current_container.get("name")
        if c.get("current"):
            return _current_container.get("name") or ""
        if target is None:
            raise RuntimeError("container: No container specified")
        _gather_current()
        members = _members(target)
        if c.get("nodeList"):
            return members or None
        if c.get("connectionList"):
            inside = set(cmds.ls(members, long=True))
            out = []
            for m in members:
                for plug in cmds.listConnections(m, plugs=True) or []:
                    if cmds.ls(plug.split(".")[0], long=True)[0] not in inside and plug not in out:
                        out.append(plug)
            return out or None
        c.unsupported(*c.flags)
        return None
    if c.edit:
        node = names[0]
        if c.has("current"):
            _gather_current()
            if c.get("current"):
                _current_container.update(name=node, before=set(cmds.ls(long=True)))
            elif _current_container.get("name") == node:
                _current_container.clear()
        if c.has("addNode"):
            _keep_members(node, c.get("addNode"))
        if c.has("publishAndBind"):
            plug, published = c.get("publishAndBind")
            if cmds.ls(plug.split(".")[0], long=True) != cmds.ls(node, long=True):
                raise maya.unsupported("cmds.container: binding a plug that isn't on the container")
            cmds.aliasAttr(published, plug)
        return None
    node = cmds.createNode("container", name=c.get("name") or "container#", skipSelect=True)
    if c.has("addNode"):
        _keep_members(node, c.get("addNode"))
    if c.get("current"):
        _gather_current()
        _current_container.update(name=node, before=set(cmds.ls(long=True)))
    return node
