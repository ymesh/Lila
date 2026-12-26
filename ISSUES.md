# Issues

Findings to discuss before fixing. Nothing here has been changed in the code yet.

## 1. Edge ids change when a mesh is saved and loaded

**Status:** cause found, reproduced, not fixed.
**Seen in:** 0.35.1 (Linux, Clang Release build). The code involved is identical in `upstream/main` (`1ae51e7c`), so it isn't specific to the Linux port.

### Symptom

After an edited mesh is saved and reopened, its edges have different ids. Anything that stores raw edge ids then points at other edges, with no warning. Found with a quick select set: a closed loop of 1,376 edges on a 1,003,686-face mesh came back as edges scattered over the whole mesh. Only 218,259 of the mesh's 1,996,750 edges kept their id.

### Cause

`scene::meshFromJson` (`src/scene/MeshData.cpp:462`):

- `meshToJson` and `meshToJsonPacked` write `edges` in id order, so the file is correct.
- `meshFromJson` builds the mesh with `geo::Mesh::fromPolygons`, which numbers edges in the order the faces first use them.
- The comment at line 511, "A mesh saved by Lila rebuilds with the same edge ids", holds only while the mesh's edges are still in that order. Edits change it.
- When the order differs, the loader computes the saved-to-new mapping (`edgeOrder`), uses it to place edge attribute layers, and then drops it. The edges themselves stay in the rebuilt order.

### Reproduce

Run with `lilabatch -b repro.py`:

```python
import os
import tempfile

import numpy as np

import lila
from lila import ops


def edges(mesh):
    return np.sort(lila.node(mesh).edge_arrays().astype(int), axis=1)


mesh = ops.polyCube(subdivisionsX=6, subdivisionsY=6, subdivisionsZ=6, generator=False)[0]
ops.select(mesh)
ops.selectMode("edge")
ops.selectComponents(mesh, edges=[0])
ops.polyInsertLoop(fraction=0.5)
before = edges(mesh)

path = os.path.join(tempfile.mkdtemp(), "edges.lila")
ops.saveScene(path)
ops.openScene(path)
after = edges(mesh)
print("changed ids:", int((before != after).any(axis=1).sum()), "of", len(before))
```

Expected 0. Results for a 6x6x6 cube, the same for `.lila` and `.lilaa`:

| Mesh | Changed ids |
|---|---|
| Unedited | 0 of 432 |
| After `polyInsertLoop` | 133 of 480 |
| After deleting 4 faces | 380 of 430 |
| After `polyExtract` of 50 faces | 347 of 347 |

### Affected

- **Confirmed:** object sets with edge members, including quick select sets (`SetMembers` in `src/scene/ObjectSets.cpp` stores raw ids).
- **Likely, from reading the code, not reproduced:** an open session, without reopening the file. Over the mesh memory budget, `paging::pageOut` (`src/scene/MeshPaging.cpp:875`) writes idle in-memory meshes to the page file, and they are read back through `meshFromJson`.
- **Not checked:** other callers of `meshFromJson` (`src/io/UndoRecord.cpp`, `src/gn/GeometryIO.cpp`) and other features that store edge ids.
- **Not affected:** edge attributes (remapped on load), and Auto Bevel's hand-picked edges (stored as `geo::EdgeRef`, not raw ids).

### Existing files

The saved edge order is correct, so files written before a reload should come back right once the loader is fixed. A file that was reopened and saved again has the new order written into it, and its edge sets can't be recovered that way.

### Proposed fix

In `meshFromJson`, when `sameEdges` is false, renumber the rebuilt edges into the saved order, then load the edge layers as they are. Meshes already in order keep the current fast path, and the file format doesn't change. Add round-trip tests to `tests/test_meshes.cpp` that compare edge ids on edited meshes, with loose edges included, for both `meshToJson` and `meshToJsonPacked`.

### Questions for Jared

- Are edge ids meant to survive save and load? The comment at line 511 suggests so.
- Fix it in the loader as above, or store set members in a form that doesn't depend on ids, as Auto Bevel does?

## 2. Minor: deleting a duplicated primitive leaves its generator node

**Status:** observed in 0.35.1, cause not investigated. May be intended.

`duplicate` on a cube with a live generator adds `Cube1` and `PolyCube1`. `delete("Cube1")` then removes only the mesh, and `PolyCube1` stays in the scene.
