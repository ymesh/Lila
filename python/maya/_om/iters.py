"""Iterators over the scene: MItDependencyNodes, MItDependencyGraph, MItDag and MItSelectionList."""

from .consts import MFn, MIteratorType
from .core import Api, cmds, strings
from .nodes import WORLD, MDagPath, MObject, NodeRef, dag_path, id_of, make_object, node_ref, ref_of
from .plugs import MPlug, plug_named


def _wanted(filter):
    if isinstance(filter, MIteratorType):
        return [f for f in filter._filter if f != MFn.kInvalid]
    return [filter] if filter != MFn.kInvalid else []


def _passes(ref, wanted):
    if not wanted:
        return True
    fns, own = ref.fns(), getattr(MFn, ref.fn())
    return any(f == own or f in fns for f in wanted)


class MItDependencyNodes(Api):
    def __init__(self, filter=MFn.kInvalid):
        self._filter = filter
        self.reset()

    def reset(self, filter=None):
        if filter is not None:
            self._filter = filter
        wanted = _wanted(self._filter)
        self._items = []
        for n in strings(cmds.ls(long=True)):
            found = id_of(n)
            if found:
                ref = NodeRef(*found)
                if _passes(ref, wanted):
                    self._items.append(ref)
        self._at = 0
        self._skip()
        return self

    def _skip(self):
        # Nodes deleted while iterating are stepped over.
        while self._at < len(self._items) and not self._items[self._at].alive():
            self._at += 1

    def isDone(self):
        return self._at >= len(self._items)

    def next(self):
        self._at += 1
        self._skip()
        return self

    def thisNode(self):
        if self.isDone():
            raise RuntimeError("(kFailure): The iterator is done")
        return make_object(self._ns, self._items[self._at])


class MItDependencyGraph(Api):
    kDownstream, kUpstream = 0, 1
    kDepthFirst, kBreadthFirst = 0, 1
    kNodeLevel, kPlugLevel = 0, 1

    def __init__(self, *args):
        self.pruningOnFilter = False
        self.resetTo(*args)

    def resetTo(self, root, *rest):
        rest = list(rest)
        self._filter = rest.pop(0) if rest and not isinstance(rest[0], bool) else MFn.kInvalid
        defaults = [self.kDownstream, self.kDepthFirst, self.kNodeLevel]
        self._direction, self._order, self._level = rest + defaults[len(rest) :]
        self._root_plug = root if isinstance(root, MPlug) else None
        self._root = self._root_plug._need() if self._root_plug is not None else node_ref(root)
        return self.reset()

    def reset(self):
        self._queue = [(self._root, self._root_plug, None, (self._root,))]
        self._seen = set()
        self._now, self._pruned = None, False
        self._wants = _wanted(self._filter)
        return self._step()

    @property
    def currentDirection(self):
        return self._direction

    @property
    def currentLevel(self):
        return self._level

    @property
    def currentTraversal(self):
        return self._order

    @property
    def currentFilter(self):
        return self._filter

    def _edges(self, ref, plug):
        """(next node, plug there, plug here) along the direction, a plug root only through that plug."""
        up = self._direction == self.kUpstream
        at = plug._path() if plug is not None and ref is self._root else ref.name(True)
        pairs = strings(cmds.listConnections(at, plugs=True, connections=True, source=up, destination=not up, skipConversionNodes=False))
        for mine, other in zip(pairs[::2], pairs[1::2]):
            yield plug_named(self._ns, other), plug_named(self._ns, mine)

    def _expand(self, item):
        ref, plug, prev, path = item
        out = []
        if not ref.alive():
            return out
        for there, here in self._edges(ref, plug):
            out.append((there._r, there, here, path + (there._r,)))
        return out

    def _key(self, item):
        ref, plug, _, _ = item
        return plug._key() if self._level == self.kPlugLevel and plug is not None else ref.key()

    def _step(self):
        while True:
            if self._now is not None and not self._pruned:
                more = self._expand(self._now)
                if self._order == self.kDepthFirst:
                    self._queue = more + self._queue
                else:
                    self._queue += more
            self._pruned = False
            self._now = None
            while self._queue:
                item = self._queue.pop(0)
                k = self._key(item)
                if k not in self._seen:
                    self._seen.add(k)
                    self._now = item
                    break
            if self._now is None:
                return self
            if _passes(self._now[0], self._wants):
                return self
            if self.pruningOnFilter and self._now[0] is not self._root:
                self._pruned = True

    def next(self):
        return self._step()

    def isDone(self):
        return self._now is None

    def prune(self):
        self._pruned = True
        return self

    def _need(self):
        if self._now is None:
            raise RuntimeError("(kFailure): The iterator is done")
        return self._now

    def currentNode(self):
        return make_object(self._ns, self._need()[0])

    def currentPlug(self):
        p = self._need()[1]
        return p._copy() if p is not None else self._ns.MPlug()

    def previousPlug(self):
        p = self._need()[2]
        return p._copy() if p is not None else self._ns.MPlug()

    def rootNode(self):
        return make_object(self._ns, self._root)

    def rootPlug(self):
        return self._root_plug._copy() if self._root_plug is not None else self._ns.MPlug()

    def currentRootNode(self):
        return self.rootNode()

    def getNodePath(self):
        out = self._ns.MObjectArray()
        for r in self._need()[3]:
            out.append(make_object(self._ns, r))
        return out


class MItDag(Api):
    kInvalidType, kDepthFirst, kBreadthFirst = -1, 0, 1

    def __init__(self, *args):
        self._filter, self._order = MFn.kInvalid, self.kDepthFirst
        self.traverseUnderWorld = False
        self._set(args)
        self._from("")

    def _set(self, args):
        """Traversal and filter, in either of the orders Maya's forms take them."""
        args = [a for a in args if a is not None]
        if args and isinstance(args[0], MIteratorType):
            self._filter = args[0]
            args = args[1:]
            if args:
                self._order = args[0]
            return
        if args:
            self._order = args[0]
        if len(args) > 1:
            self._filter = args[1]

    def reset(self, *args):
        if not args:
            return self._from(self._root)
        args = list(args)
        if isinstance(args[0], MIteratorType):
            kind, root, rest = args[0], args[1], args[2:]
            self._filter = kind
            if rest:
                self._order = rest[0]
        else:
            root, rest = args[0], args[1:]
            if rest:
                self._order = rest[0]
                self._filter = rest[1] if len(rest) > 1 else MFn.kInvalid
        if root is None or isinstance(root, MObject) and root.isNull():
            return self._from("")
        path = root._full() if isinstance(root, MDagPath) else node_ref(root).name(True)
        return self._from(path)

    def _from(self, root):
        self._root = root
        self._queue = [(root, 0)]
        self._now, self._pruned = None, False
        self._wants = _wanted(self._filter)
        return self._step()

    def _step(self):
        while True:
            if self._now is not None and not self._pruned:
                path, depth, ref = self._now
                kids = [(k, depth + 1) for k in self._kids(path, ref)]
                self._queue = kids + self._queue if self._order == self.kDepthFirst else self._queue + kids
            self._pruned, self._now = False, None
            while self._queue:
                path, depth = self._queue.pop(0)
                if not path:
                    self._now = (path, depth, WORLD)
                else:
                    found = id_of(path)
                    if not found:
                        continue
                    self._now = (path, depth, NodeRef(*found))
                break
            if self._now is None or _passes(self._now[2], self._wants):
                return self

    @staticmethod
    def _kids(path, ref):
        if ref is WORLD:
            return strings(cmds.ls(assemblies=True, long=True))
        if not ref.alive() or MFn.kShape in ref.fns():
            return []
        # Renamed or moved while iterating: carry on from where it is now.
        if id_of(path) != (ref.id, ref.shape):
            path = ref.name(True)
        return strings(cmds.listRelatives(path, children=True, fullPath=True))

    def next(self):
        return self._step()

    def isDone(self):
        return self._now is None

    def prune(self):
        self._pruned = True
        return self

    def _need(self):
        if self._now is None:
            raise RuntimeError("(kFailure): The iterator is done")
        return self._now

    def currentItem(self):
        return make_object(self._ns, self._need()[2])

    item = currentItem

    def getPath(self):
        return dag_path(self._ns, self._need()[0])

    def getAllPaths(self):
        return self._ns.MDagPath.getAllPathsTo(self.currentItem())

    def fullPathName(self):
        return self._need()[0]

    def partialPathName(self):
        path, _, ref = self._need()
        return "" if ref is WORLD else strings(cmds.ls(path))[0]

    def depth(self):
        return self._need()[1]

    def root(self):
        return make_object(self._ns, WORLD if not self._root else ref_of(self._root))

    def isInstanced(self, indirect=False):
        return self.instanceCount(indirect) > 1

    def instanceCount(self, total=True):
        path, _, ref = self._need()
        return 1 if ref is WORLD else len(strings(cmds.ls(ref.name(True), allPaths=True, long=True)))

    @property
    def traversalType(self):
        return self._order


class MItSelectionList(Api):
    kUnknownItem, kDagSelectionItem, kAnimSelectionItem, kDNselectionItem, kPlugSelectionItem = -1, 0, 1, 2, 3

    def __init__(self, selection, filter=MFn.kInvalid):
        self._list = selection
        self._filter = filter
        self.reset()

    def reset(self):
        w = _wanted(self._filter)
        self._rows = [i for i, item in enumerate(self._list._items) if self._fits(item, w)]
        self._at = 0
        return self

    @staticmethod
    def _fits(item, wanted):
        if not wanted:
            return True
        if item.comp is not None:
            if any(f == item.comp._fn or f in item.comp.fns() for f in wanted):
                return True
            return MFn.kComponent not in wanted and _passes(item.ref, wanted)
        return item.plug is None and _passes(item.ref, wanted)

    def setFilter(self, filter):
        self._filter = filter
        return self.reset()

    def isDone(self):
        return self._at >= len(self._rows)

    def next(self):
        self._at += 1
        return self

    @property
    def _i(self):
        if self.isDone():
            raise RuntimeError("(kFailure): The iterator is done")
        return self._rows[self._at]

    def getDependNode(self):
        return self._list.getDependNode(self._i)

    def getDagPath(self):
        return self._list.getDagPath(self._i)

    def getComponent(self):
        return self._list.getComponent(self._i)

    def getPlug(self):
        return self._list.getPlug(self._i)

    def getStrings(self):
        return list(self._list.getSelectionStrings(self._i))

    def hasComponents(self):
        return self._list._items[self._i].comp is not None

    def itemType(self):
        item = self._list._items[self._i]
        if item.plug is not None:
            return self.kPlugSelectionItem
        return self.kDagSelectionItem if MFn.kDagNode in item.ref.fns() else self.kDNselectionItem
