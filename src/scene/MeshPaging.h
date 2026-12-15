#pragma once

#include "core/Export.h"
#include "scene/Plug.h"

#include <glm/glm.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace lila::scene
{
class Graph;
class Node;

/**
 * Mesh paging: a stored mesh that stays on disk until something reads it. A scene opened from a binary .lila leaves its
 * heavier meshes there (see io::readSceneFile): each node's mesh attr holds a PagedMesh instead of the decoded mesh, and
 * Node::value decodes it the first time it is read. The viewport reads them in the background as they come into view,
 * drawing their bounding box meanwhile, and meshes nothing has used for a while are dropped back to disk while the paged
 * total is over /scene/meshMemoryMB (else a quarter of the machine's memory). An edit replaces the paged value with the
 * edited mesh, which then stays in memory like any other.
 */
namespace paging
{
/** Where a paged mesh comes from, for writers that can copy it out as it is stored (io's binary origin). */
struct Origin
{
    virtual ~Origin() = default;
};

/** One mesh value on disk. Thread-safe. */
class LILA_SCENE_API PagedMesh
{
public:
    /** load reads and decodes the mesh, null when it can't; it runs on any thread. */
    explicit PagedMesh(std::function<MeshPtr()> load, std::shared_ptr<const Origin> origin = nullptr);

    /** The mesh, decoded now unless something still holds it from the last read; decoded says which. */
    MeshPtr get(bool* decoded = nullptr) const;
    /** True while a decoded copy is alive somewhere. */
    bool alive() const;

    /**
     * Object-space bounds stored with the mesh, else found by the bounds reader (set by io for files from before
     * bounds were stored: it reads the points alone), else the first time the mesh was read; none before any of those.
     */
    std::optional<std::pair<glm::dvec3, glm::dvec3>> bounds() const;
    void setBounds(const glm::dvec3& lo, const glm::dvec3& hi);
    void setBoundsReader(std::function<std::optional<std::pair<glm::dvec3, glm::dvec3>>()> reader);
    /** Faces, vertices, edges and triangles, as stored; 0 when the file did not say. */
    size_t faces = 0, vertices = 0, edges = 0, triangles = 0;
    /** UVs per UV set, as the HUD counts them; empty when the file did not say. */
    std::map<std::string, size_t> uvCounts;
    /** Roughly what the decoded mesh takes in memory. */
    size_t bytes = 0;
    /** A simplified stand-in stored with it (geo::makeProxy), for drawing it far away without reading it; null when none. */
    std::shared_ptr<PagedMesh> proxy;
    const std::shared_ptr<const Origin>& origin() const { return mOrigin; }

private:
    std::function<MeshPtr()> mLoad;
    std::shared_ptr<const Origin> mOrigin;
    mutable std::mutex mMutex;
    mutable std::weak_ptr<const geo::Mesh> mCache;
    std::optional<std::pair<glm::dvec3, glm::dvec3>> mBounds;
    std::function<std::optional<std::pair<glm::dvec3, glm::dvec3>>()> mBoundsReader;
};
using PagedPtr = std::shared_ptr<PagedMesh>;

/** A change made to a paged mesh as it is read (a reference's namespaced material slots, fit spacing removed). */
using Transform = std::function<MeshPtr(MeshPtr)>;

/** Makes n's attr paged: its value stays null until read. Replaces whatever the attr held. Main thread. */
LILA_SCENE_API void setPaged(Graph& g, Node& n, int attr, PagedPtr record, std::vector<Transform> transforms = {});
/** The record behind n's attr, null when it isn't paged (any more). */
LILA_SCENE_API PagedPtr record(const Node& n, int attr);
/** True while n's attr is paged and not read in yet: its value is still null. */
LILA_SCENE_API bool pagedOut(const Node& n, int attr);
/** For a compute(): `to` pages from the same record as `from`, with transform applied, while `from` is paged out. */
LILA_SCENE_API bool forward(Node& n, int from, int to, Transform transform = nullptr);

/**
 * Reads n's attr on a worker thread; once decoded, the main thread puts it in place (if the attr is still paged out),
 * bumps version() and calls the listeners. Higher priority reads go first. Main thread.
 */
LILA_SCENE_API void requestAsync(Graph& g, const Node& n, int attr, double priority = 0.0, const void* requester = nullptr);
/**
 * A view starting a new look at the scene: what it asks for next (requester set) replaces what it asked for before.
 * Reads every asker has left out are dropped unread. endRequester when the view goes.
 */
/** requestAsync for the record's stand-in (PagedMesh::proxy), kept with the attr once read; proxyMesh gives it. */
LILA_SCENE_API void requestProxyAsync(Graph& g, const Node& n, int attr, double priority = 0.0, const void* requester = nullptr);
LILA_SCENE_API MeshPtr proxyMesh(const Node& n, int attr);
LILA_SCENE_API uint64_t beginRequestRound(const void* requester);
LILA_SCENE_API void endRequester(const void* requester);
/**
 * prepare runs on the reader thread with each mesh it decodes (the UI builds its render copy there); land gets that on
 * the main thread as the mesh is put in place. Either may be null.
 */
LILA_SCENE_API void setReadHooks(std::function<std::shared_ptr<void>(const MeshPtr&)> prepare,
                                 std::function<void(const MeshPtr&, const std::shared_ptr<void>&)> land);
/** Reads in flight. */
LILA_SCENE_API size_t pendingReads();
/** Blocks until every requested read has landed, running the main queue. False on timeout. Main thread. */
LILA_SCENE_API bool waitForReads(double timeoutSeconds);
/** Counts every read landing in place, so caches keyed on a node's evaluation can tell a paged mesh arrived. */
LILA_SCENE_API uint64_t version();
/** Called on the main thread after reads land. */
LILA_SCENE_API int addListener(std::function<void()> fn);
LILA_SCENE_API void removeListener(int id);

/**
 * How many pixels across n's paged mesh shows in a view (the sphere round its stored bounds, at n's world matrix): 0
 * off screen, a huge value when it has no bounds to judge by. view and proj as FrameState has them.
 */
LILA_SCENE_API double pixelsAcross(const Node& n, int attr, const glm::dmat4& view, const glm::dmat4& proj, int heightPx);

/** Notes that n's paged attrs were drawn or used now, which keeps them from being dropped for a while. */
LILA_SCENE_API void touch(const Node& n);

struct Stats
{
    size_t paged = 0;      // attrs holding a record
    size_t resident = 0;   // of those, read in
    size_t residentBytes = 0;
    size_t syncReads = 0;  // decodes that blocked whoever asked
    size_t asyncReads = 0; // decodes in the background
    size_t dropped = 0;    // read in, then dropped back to disk
    size_t held = 0;       // read in and held by something besides its node, so trim can't drop it
    size_t pagedOut = 0;   // meshes that lived only in memory, written to the page file
};
LILA_SCENE_API Stats stats();

/**
 * Drops read-in meshes nobody else holds, least recently used first, while the meshes in memory are over budget (bytes;
 * 0 uses /scene/meshMemoryMB or a quarter of physical memory), then writes the largest meshes that live only in memory
 * to the page file. Main thread, never while the graph evaluates.
 */
LILA_SCENE_API size_t trim(Graph& g, size_t budget = 0);
/**
 * How trim writes a mesh that lives only in memory (imported, edited, from a text scene) to the session's page file:
 * a record that reads it back. Set by io. Runs off the main thread.
 */
/**
 * A mesh an undo step holds: the mesh itself, or once trim has written it to the page file, the record that reads it
 * back. Undo puts a paged one back paged. Main thread.
 */
struct UndoMesh
{
    MeshPtr mesh;
    PagedPtr record;
};
LILA_SCENE_API std::shared_ptr<UndoMesh> holdForUndo(MeshPtr mesh);

/** True for a mesh node trim can free: paged from a file, or a large stored mesh it can write to the page file. */
LILA_SCENE_API bool mayPage(Graph& g, const Node& n);
LILA_SCENE_API void setPageWriter(std::function<PagedPtr(const MeshPtr&)> writer);
/** True when the last trim() found more read in than the budget, even after dropping what it could. */
LILA_SCENE_API bool overBudget();
/** Drops every read-in mesh nobody else holds. */
LILA_SCENE_API size_t dropAll(Graph& g);

/** Whether scenes open with their heavier meshes paged (/scene/pageMeshes, on by default), and the size from which a mesh is. */
LILA_SCENE_API bool enabled();
LILA_SCENE_API size_t minBytes();

/** Stashed records for a document being loaded, by the id io wrote into it ({"$paged": id}). */
LILA_SCENE_API uint64_t stash(PagedPtr record);
LILA_SCENE_API PagedPtr take(uint64_t id);
LILA_SCENE_API void clearStash();
} // namespace paging
} // namespace lila::scene
