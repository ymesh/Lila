"""MDGModifier and MDagModifier: queued edits run in one undo chunk, with undoIt and redoIt."""

import maya

from .attrs import info_of
from .consts import MFn
from .core import Api, cmds, has_prim, prim, strings, unsupported
from .nodes import MObject, NodeRef, WorldRef, make_object, node_ref, ref_of
from .plugs import MPlug


class UnsupportedType(maya.LilaUnsupportedError, TypeError):
    """A node type Lila lacks. Also the TypeError Maya gives for a type it does not know."""


def _mark():
    return tuple(prim("undo_mark")()) if has_prim("undo_mark") else None


class Chunk:
    """Runs edits as one undo step and can take them back while nothing else has been done since."""

    def __init__(self, label):
        self.label = label
        self.before = self.after = None

    def __enter__(self):
        self.before = _mark()
        cmds.undoInfo(openChunk=True, chunkName=self.label)
        return self

    def __exit__(self, *exc):
        cmds.undoInfo(closeChunk=True)
        self.after = _mark()

    def take_back(self):
        """Reverts through the undo stack; False when other edits followed."""
        now = _mark()
        if now is None or now != self.after:
            return False
        if now == self.before:
            return True
        if now[0]:
            prim("undo_rollback")(self.before[1])
        else:
            cmds.undo()
        return True


class _Op:
    # False when only the undo stack can revert it.
    invertible = True
    # Done when queued, so handles exist before doIt.
    eager = False

    def __init__(self, do, undo=None):
        self.do, self._undo = do, undo
        self.invertible = undo is not None

    def undo(self):
        self._undo()


class _Create:
    invertible, eager = True, True

    def __init__(self, make, name=None):
        self.make, self.name = make, name
        self.ref = make()
        self.fresh = True

    def do(self):
        if self.fresh:
            self.fresh = False
            return
        new = self.make()
        self.ref.id, self.ref.shape, self.ref._scene = new.id, new.shape, new._scene

    def undo(self):
        self.fresh = False
        if self.ref.alive():
            cmds.delete(self.ref.name(True))


class MDGModifier(Api):
    def __init__(self):
        self._pending, self._done, self._undone = [], [], False

    def _queue(self, op):
        self._pending.append(op)
        return self

    # Nodes

    def createNode(self, kind):
        return self._create(lambda: self._ns.MFnDependencyNode(), kind)

    def _create(self, fn, kind, *rest):
        if not isinstance(kind, str):
            from .fn import _type_named

            kind = _type_named(kind)

        def make():
            try:
                f = fn()
                f.create(kind, *rest) if not rest else f.create(kind, None, *rest)
                return f._r
            except maya.LilaUnsupportedError as e:
                raise UnsupportedType(str(e)) from None
            except RuntimeError as e:
                raise TypeError(f"the given node type '{kind}' cannot be created: {e}") from None

        op = _Create(make)
        self._queue(op)
        return make_object(self._ns, op.ref)

    def deleteNode(self, obj, includeParents=True):
        ref = node_ref(obj)
        return self._queue(_Op(lambda: cmds.delete(ref.name(True))))

    def renameNode(self, obj, name):
        ref, old = node_ref(obj), []

        def do():
            old.append(ref.name(True).rsplit("|", 1)[-1])
            cmds.rename(ref.name(True), name)

        return self._queue(_Op(do, lambda: cmds.rename(ref.name(True), old.pop())))

    def setNodeLockState(self, obj, on):
        ref = node_ref(obj)

        def put(v):
            cmds.lockNode(ref.name(True), lock=v)

        return self._queue(_Op(lambda: put(bool(on)), lambda: put(not on)))

    # Attributes

    def addAttribute(self, obj, attr):
        ref, d = node_ref(obj), attr._p

        def undo():
            cmds.deleteAttr(d.plug_name())
            for x in _tree(d):
                x.owner = None

        if info_of(ref, d.long) is not None:
            raise RuntimeError("(kInvalidParameter): The node already has an attribute of that name")
        return self._queue(_Op(lambda: d.add_to(ref), undo))

    def removeAttribute(self, obj, attr):
        ref, d = node_ref(obj), attr._p
        return self._queue(_Op(lambda: cmds.deleteAttr(f"{ref.name(True)}.{d.long}")))

    def addExtensionAttribute(self, *args):
        raise unsupported("MDGModifier.addExtensionAttribute")

    def _ends(self, args):
        if len(args) == 4:
            ns = self._ns
            return ns.MPlug(args[0], args[1]), ns.MPlug(args[2], args[3])
        a, b = args
        if not isinstance(a, MPlug) or not isinstance(b, MPlug):
            raise TypeError("expected two plugs")
        return a._copy(), b._copy()

    def connect(self, *args):
        a, b = self._ends(args)
        return self._queue(_Op(lambda: cmds.connectAttr(a._path(), b._path()), lambda: cmds.disconnectAttr(a._path(), b._path())))

    def disconnect(self, *args):
        a, b = self._ends(args)
        return self._queue(_Op(lambda: cmds.disconnectAttr(a._path(), b._path()), lambda: cmds.connectAttr(a._path(), b._path())))

    # Values

    def _value(self, plug, put):
        plug, old = plug._copy(), []

        def do():
            old.append(_held(plug))
            put(plug)

        def undo():
            _restore(plug, old.pop())

        return self._queue(_Op(do, undo))

    def newPlugValueDouble(self, plug, v):
        return self._value(plug, lambda p: p.setDouble(v))

    def newPlugValueFloat(self, plug, v):
        return self._value(plug, lambda p: p.setFloat(v))

    def newPlugValueInt(self, plug, v):
        return self._value(plug, lambda p: p.setInt(v))

    def newPlugValueInt64(self, plug, v):
        return self._value(plug, lambda p: p.setInt64(v))

    def newPlugValueShort(self, plug, v):
        return self._value(plug, lambda p: p.setShort(v))

    def newPlugValueChar(self, plug, v):
        return self._value(plug, lambda p: p.setChar(v))

    def newPlugValueBool(self, plug, v):
        return self._value(plug, lambda p: p.setBool(v))

    def newPlugValueString(self, plug, v):
        return self._value(plug, lambda p: p.setString(v))

    def newPlugValueMAngle(self, plug, v):
        return self._value(plug, lambda p: p.setMAngle(v))

    def newPlugValueMDistance(self, plug, v):
        return self._value(plug, lambda p: p.setMDistance(v))

    def newPlugValueMTime(self, plug, v):
        return self._value(plug, lambda p: p.setMTime(v))

    def newPlugValue(self, plug, obj):
        p = plug._copy()
        if obj._p is not None and obj._p.fn() in ("kMeshData", "kNurbsCurveData", "kComponentListData"):
            return self._queue(_Op(lambda: p.setMObject(obj)))
        return self._value(plug, lambda q: q.setMObject(obj))

    def removeMultiInstance(self, plug, breakConnections):
        p = plug._copy()
        return self._queue(_Op(lambda: cmds.removeMultiInstance(p._path(), b=bool(breakConnections))))

    def commandToExecute(self, command):
        def do():
            from maya import mel

            mel.eval(command)

        return self._queue(_Op(do))

    def pythonCommandToExecute(self, command):
        def do():
            if callable(command):
                command()
            else:
                import __main__

                exec(command, __main__.__dict__)

        return self._queue(_Op(do))

    # Running

    def _run(self, ops):
        chunk, ran = Chunk("modifier"), []
        self._done.append((chunk, ran))
        with chunk:
            for op in ops:
                op.do()
                ran.append(op)

    def doIt(self):
        if self._undone:
            self.redoIt()
        ops, self._pending = self._pending, []
        if ops:
            self._run(ops)
        return self

    def undoIt(self):
        # A failed doIt leaves what it queued but did not reach; made nodes among those go too.
        for op in reversed(self._pending):
            if op.eager:
                op.undo()
        if self._undone:
            return self
        for chunk, ops in reversed(self._done):
            self._revert(chunk, ops)
        self._undone = True
        return self

    @staticmethod
    def _revert(chunk, ops):
        if all(op.invertible for op in ops):
            with Chunk("undo modifier"):
                for op in reversed(ops):
                    op.undo()
            return
        if not chunk.take_back():
            raise unsupported("MDGModifier.undoIt of a deletion or a command once other edits have followed it")
        for op in reversed(ops):
            if op.eager:
                op.undo()

    def redoIt(self):
        if not self._undone:
            return self.doIt() if self._pending else self
        self._undone = False
        batches, self._done = self._done, []
        for _, ops in batches:
            self._run(ops)
        return self


def _tree(d):
    yield d
    for c in d.children:
        yield from _tree(c)


def _held(plug):
    """A plug's value in a form _restore can put back."""
    i = plug._info()
    if i.children:
        return ("kids", [(c, _held(c)) for c in plug._kids()])
    if (i.data or i.type) in ("matrix", "fltMatrix"):
        v = cmds.getAttr(plug._path())
        return ("matrix", v)
    if (i.data or i.type) == "string":
        return ("string", cmds.getAttr(plug._path()) or "")
    if i.type == "typed":
        return ("object", plug.asMObject())
    return ("value", cmds.getAttr(plug._path()))


def _restore(plug, held):
    kind, v = held
    if kind == "kids":
        for c, h in v:
            _restore(c, h)
    elif kind in ("matrix", "string"):
        cmds.setAttr(plug._path(), v, type=kind)
    elif kind == "object":
        plug.setMObject(v)
    else:
        cmds.setAttr(plug._path(), v)


class MDagModifier(MDGModifier):
    def createNode(self, kind, parent=None):
        return self._create(lambda: self._ns.MFnDagNode(), kind, parent if parent is not None else MObject())

    def reparentNode(self, obj, newParent=None):
        ref, old = node_ref(obj), []
        over = None if newParent is None or newParent.isNull() else node_ref(newParent)

        def put(parent):
            flags = {"relative": True}
            if MFn.kShape in ref.fns():
                flags["shape"] = True
            if isinstance(parent, NodeRef):
                cmds.parent(ref.name(True), parent.name(True), **flags)
            else:
                cmds.parent(ref.name(True), world=True, **flags)

        def do():
            up = strings(cmds.listRelatives(ref.name(True), parent=True, fullPath=True))
            old.append(ref_of(up[0]) if up else WorldRef())
            same = old[-1].key() == (over or WorldRef()).key()
            if not same:
                put(over)

        def undo():
            up = strings(cmds.listRelatives(ref.name(True), parent=True, fullPath=True))
            now = ref_of(up[0]) if up else WorldRef()
            before = old.pop()
            if now.key() != before.key():
                put(before)

        return self._queue(_Op(do, undo))
