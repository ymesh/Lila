#include "scene/MeshPaging.h"

#include "core/Log.h"
#include "core/MainQueue.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "core/SystemMemory.h"
#include "geo/Mesh.h"
#include "scene/Graph.h"
#include "scene/HudStats.h"
#include "scene/Node.h"
#include "scene/SceneIndex.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace lila::scene
{
namespace
{
using Clock = std::chrono::steady_clock;

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
} // namespace

/** A node's paged attrs. Shared by the node alone; registered while it lives so trim() can find it. */
struct NodePaging
{
    struct Entry
    {
        int attr = -1;
        paging::PagedPtr record;
        std::vector<paging::Transform> transforms;
        std::atomic<bool> resident{false};
        std::atomic<int64_t> lastUse{0};
        bool reading = false; // an async read is out
        MeshPtr proxy;        // the record's stand-in, once read (main thread)
        bool proxyReading = false;
    };

    explicit NodePaging(Node* n);
    ~NodePaging();

    Entry* find(int attr) const
    {
        for (const auto& e : entries)
            if (e->attr == attr)
                return e.get();
        return nullptr;
    }

    Node* owner;
    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Entry>> entries;
};

namespace
{
struct Registry
{
    std::mutex mutex;
    std::unordered_set<NodePaging*> all;
    std::atomic<size_t> syncReads{0}, asyncReads{0}, dropped{0}, pagedOut{0};
    std::atomic<uint64_t> version{0};
    std::map<int, std::function<void()>> listeners;
    int nextListener = 1;
    std::mutex stashMutex;
    std::unordered_map<uint64_t, paging::PagedPtr> stash;
    uint64_t nextStash = 1;
};

// Leaked on purpose: nodes freed during shutdown still deregister.
Registry& reg()
{
    static Registry* r = new Registry;
    return *r;
}

/** The mesh a record holds, through an entry's transforms; its bounds noted on the record when the file had none. */
MeshPtr readEntry(const paging::PagedMesh& record, const std::vector<paging::Transform>& transforms, bool* decoded = nullptr)
{
    MeshPtr m = record.get(decoded);
    if (m && decoded && *decoded)
        const_cast<paging::PagedMesh&>(record).bytes = m->memoryBytes();
    if (m && !record.bounds())
    {
        // A file from before bounds and counts were stored: learnt now, and written with the mesh when saved.
        auto& r = const_cast<paging::PagedMesh&>(record);
        const geo::Bounds b = m->bounds();
        if (b.valid())
            r.setBounds(b.min, b.max);
        if (!r.faces)
        {
            r.faces = size_t(m->numFaces());
            r.vertices = size_t(m->numPoints());
            r.edges = size_t(m->numEdges());
            size_t tris = 0;
            for (geo::Index f = 0; f < m->faceCapacity(); ++f)
                if (m->faceValid(f))
                    tris += size_t(std::max<geo::Index>(m->faceSize(f), 2) - 2);
            r.triangles = tris;
            for (size_t i = 0; i < m->cornerAttrs().layerCount(); ++i)
                if (const geo::Attribute& a = m->cornerAttrs().layer(i); a.type() == geo::AttrType::Float2)
                    r.uvCounts[a.name()] = hud::countUvs(*m, a.name());
        }
    }
    for (const paging::Transform& t : transforms)
        if (t)
            m = t(std::move(m));
    return m;
}

/** A background read: what to read, how much the views want it, and when they last asked. */
struct ReadJob
{
    Graph* graph = nullptr;
    NodeId id = kNoNode;
    int attr = -1;
    bool proxy = false; // reads the record's stand-in, not the mesh
    double priority = 0.0;
    /** The views that want it, each with the request round it was last asked in. */
    std::vector<std::pair<const void*, uint64_t>> askedBy;
    paging::PagedPtr rec;
    std::vector<paging::Transform> transforms;
};

/** What the UI does with a decoded mesh on the reader thread, and with that on the main thread when it lands. */
std::function<std::shared_ptr<void>(const MeshPtr&)> gPrepare;
std::function<void(const MeshPtr&, const std::shared_ptr<void>&)> gLand;

/**
 * Background reads for requestAsync: a few threads taking the read the views want most. A view asks again each time it
 * looks again (a new round); a read every view that asked for it has since left out is dropped unread.
 */
class Readers
{
public:
    static Readers& get()
    {
        static Readers* r = new Readers;
        return *r;
    }

    void push(ReadJob job)
    {
        {
            std::scoped_lock lock(mMutex);
            mJobs.push_back(std::move(job));
            ++mPending;
        }
        mWake.notify_one();
    }

    /** A queued read asked for again by requester in its current round, at this priority. */
    void bump(Graph* graph, NodeId id, int attr, bool proxy, double priority, const void* requester)
    {
        std::scoped_lock lock(mMutex);
        for (ReadJob& q : mJobs)
            if (q.graph == graph && q.id == id && q.attr == attr && q.proxy == proxy)
            {
                q.priority = std::max(q.priority, priority);
                note(q, requester);
                return;
            }
    }

    uint64_t beginRound(const void* requester)
    {
        std::scoped_lock lock(mMutex);
        return ++mRounds[requester];
    }

    void endRequester(const void* requester)
    {
        {
            std::scoped_lock lock(mMutex);
            mRounds.erase(requester);
        }
        mWake.notify_all();
    }

    /** Records that requester wants q in its current round. Under mMutex. */
    void note(ReadJob& q, const void* requester)
    {
        const uint64_t round = mRounds[requester];
        for (auto& [who, r] : q.askedBy)
            if (who == requester)
            {
                r = round;
                return;
            }
        q.askedBy.emplace_back(requester, round);
    }

    void noteLocked(ReadJob& q, const void* requester)
    {
        std::scoped_lock lock(mMutex);
        note(q, requester);
    }

    size_t pending() const { return mPending.load(); }
    void done() { --mPending; }

private:
    Readers()
    {
        const unsigned n = std::clamp(std::thread::hardware_concurrency() / 4, 2u, 6u);
        for (unsigned i = 0; i < n; ++i)
            std::thread([this] { run(); }).detach();
    }

    void run()
    {
        for (;;)
        {
            ReadJob job;
            std::vector<ReadJob> stale;
            {
                std::unique_lock lock(mMutex);
                mWake.wait(lock, [&] { return !mJobs.empty(); });
                // Reads no view still wants are dropped; the rest go highest priority first.
                const auto stillWanted = [&](const ReadJob& q) {
                    for (const auto& [who, r] : q.askedBy)
                        if (auto it = mRounds.find(who); it != mRounds.end() && r >= it->second)
                            return true;
                    return q.askedBy.empty();
                };
                for (auto it = mJobs.begin(); it != mJobs.end();)
                    if (!stillWanted(*it))
                    {
                        stale.push_back(std::move(*it));
                        it = mJobs.erase(it);
                    }
                    else
                        ++it;
                if (!mJobs.empty())
                {
                    auto best = std::max_element(mJobs.begin(), mJobs.end(), [](const ReadJob& a, const ReadJob& b) { return a.priority < b.priority; });
                    job = std::move(*best);
                    mJobs.erase(best);
                }
            }
            for (ReadJob& s : stale)
                cancel(std::move(s));
            if (job.rec)
                read(std::move(job));
        }
    }

    static void cancel(ReadJob job);
    static void read(ReadJob job);

    std::mutex mMutex;
    std::condition_variable mWake;
    std::vector<ReadJob> mJobs;
    std::unordered_map<const void*, uint64_t> mRounds;
    std::atomic<size_t> mPending{0};
};
} // namespace

NodePaging::NodePaging(Node* n) : owner(n)
{
    std::scoped_lock lock(reg().mutex);
    reg().all.insert(this);
}

NodePaging::~NodePaging()
{
    std::scoped_lock lock(reg().mutex);
    reg().all.erase(this);
}

/** Node's private parts, for the paging functions. */
struct PagingAccess
{
    static std::shared_ptr<NodePaging>& paging(Node& n) { return n.mPaged; }
    static const std::shared_ptr<NodePaging>& paging(const Node& n) { return n.mPaged; }
    static PlugValue& slot(const Node& n, int attr) { return const_cast<Node&>(n).mValues[size_t(attr)]; }
};

/** On the main thread: the entry is free to be asked for again. */
void Readers::cancel(ReadJob job)
{
    mainq::post("paging::cancel", [job = std::move(job)] {
        Readers::get().done();
        if (job.graph != &Graph::current())
            return;
        if (Node* node = job.graph->node(job.id); node && PagingAccess::paging(*node))
        {
            NodePaging& np = *PagingAccess::paging(*node);
            std::scoped_lock lock(np.mutex);
            if (NodePaging::Entry* e = np.find(job.attr); e && e->record == job.rec)
                (job.proxy ? e->proxyReading : e->reading) = false;
        }
    });
}

void Readers::read(ReadJob job)
{
    MeshPtr m;
    std::shared_ptr<void> prepared;
    {
        LILA_ZONE_N("paging::readAsync");
        m = job.proxy ? readEntry(*job.rec->proxy, job.transforms) : readEntry(*job.rec, job.transforms);
        if (m && gPrepare)
            prepared = gPrepare(m);
    }
    mainq::post("paging::land", [job = std::move(job), m = std::move(m), prepared = std::move(prepared)]() mutable {
        Readers::get().done();
        // The scene may have been replaced, or the node deleted or edited, while it read.
        if (job.graph != &Graph::current())
            return;
        Node* node = job.graph->node(job.id);
        if (!node || !PagingAccess::paging(*node))
            return;
        NodePaging& np = *PagingAccess::paging(*node);
        {
            std::scoped_lock lock(np.mutex);
            NodePaging::Entry* e = np.find(job.attr);
            if (!e || e->record != job.rec)
                return;
            if (m && prepared && gLand)
                gLand(m, prepared);
            if (job.proxy)
            {
                e->proxyReading = false;
                e->proxy = std::move(m);
            }
            else
            {
                e->reading = false;
                if (e->resident)
                    return;
                if (!m)
                    log::error("paging: {} lost its mesh: the scene file's data for it can't be read", node->name());
                PagingAccess::slot(*node, job.attr) = std::move(m);
                e->resident = true;
                e->lastUse = nowMs();
                ++reg().asyncReads;
            }
        }
        ++reg().version;
        auto listeners = reg().listeners;
        for (auto& [lid, fn] : listeners)
            fn();
    });
}

void Node::pageIn(int attr) const
{
    NodePaging& p = *mPaged;
    std::scoped_lock lock(p.mutex);
    NodePaging::Entry* e = p.find(attr);
    // Reads of a mesh already in don't count as use: the HUD reads every mesh each frame. Drawing does (touch).
    if (!e || e->resident)
        return;
    e->lastUse = nowMs();
    LILA_ZONE_N("paging::pageIn");
    bool decoded = false;
    MeshPtr m = readEntry(*e->record, e->transforms, &decoded);
    if (!m)
        log::error("paging: {} lost its mesh: the scene file's data for it can't be read", mName);
    const_cast<Node*>(this)->mValues[size_t(attr)] = std::move(m);
    e->resident = true;
    if (decoded)
    {
        ++reg().syncReads;
        // Finds what reads meshes it doesn't need: each blocking read logs who asked.
        static const bool trace = std::getenv("LILA_PAGING_TRACE") != nullptr;
        if (trace)
            log::info("paging: {} read by {}", mName, callStack(1, 6));
    }
}

void Node::unpage(int attr)
{
    NodePaging& p = *mPaged;
    std::scoped_lock lock(p.mutex);
    std::erase_if(p.entries, [&](const auto& e) { return e->attr == attr; });
}

namespace paging
{
PagedMesh::PagedMesh(std::function<MeshPtr()> load, std::shared_ptr<const Origin> origin) : mLoad(std::move(load)), mOrigin(std::move(origin)) {}

MeshPtr PagedMesh::get(bool* decoded) const
{
    std::scoped_lock lock(mMutex);
    if (decoded)
        *decoded = false;
    if (MeshPtr m = mCache.lock())
        return m;
    if (decoded)
        *decoded = true;
    MeshPtr m = mLoad ? mLoad() : nullptr;
    mCache = m;
    return m;
}

bool PagedMesh::alive() const
{
    std::scoped_lock lock(mMutex);
    return !mCache.expired();
}

std::optional<std::pair<glm::dvec3, glm::dvec3>> PagedMesh::bounds() const
{
    std::scoped_lock lock(mMutex);
    if (!mBounds && mBoundsReader)
    {
        auto& self = const_cast<PagedMesh&>(*this);
        self.mBounds = mBoundsReader();
        self.mBoundsReader = nullptr;
    }
    return mBounds;
}

void PagedMesh::setBoundsReader(std::function<std::optional<std::pair<glm::dvec3, glm::dvec3>>()> reader)
{
    std::scoped_lock lock(mMutex);
    mBoundsReader = std::move(reader);
}

void PagedMesh::setBounds(const glm::dvec3& lo, const glm::dvec3& hi)
{
    std::scoped_lock lock(mMutex);
    mBounds = std::pair{lo, hi};
}

void setPaged(Graph& g, Node& n, int attr, PagedPtr record, std::vector<Transform> transforms)
{
    auto& p = PagingAccess::paging(n);
    if (!p)
        p = std::make_shared<NodePaging>(&n);
    {
        std::scoped_lock lock(p->mutex);
        std::erase_if(p->entries, [&](const auto& e) { return e->attr == attr; });
        auto e = std::make_unique<NodePaging::Entry>();
        e->attr = attr;
        e->record = std::move(record);
        e->transforms = std::move(transforms);
        e->lastUse = nowMs();
        p->entries.push_back(std::move(e));
        PagingAccess::slot(n, attr) = MeshPtr();
    }
    g.touch(n.id());
}

PagedPtr record(const Node& n, int attr)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return nullptr;
    std::scoped_lock lock(p->mutex);
    const NodePaging::Entry* e = p->find(attr);
    return e ? e->record : nullptr;
}

bool pagedOut(const Node& n, int attr)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return false;
    std::scoped_lock lock(p->mutex);
    const NodePaging::Entry* e = p->find(attr);
    return e && !e->resident;
}

bool forward(Node& n, int from, int to, Transform transform)
{
    auto& p = PagingAccess::paging(n);
    if (!p)
        return false;
    std::scoped_lock lock(p->mutex);
    NodePaging::Entry* src = p->find(from);
    if (!src || src->resident)
        return false;
    // Already forwarded from the same record: keep what it holds, read in or not.
    if (NodePaging::Entry* dst = p->find(to); dst && dst->record == src->record)
        return true;
    std::erase_if(p->entries, [&](const auto& e) { return e->attr == to; });
    auto e = std::make_unique<NodePaging::Entry>();
    e->attr = to;
    e->record = src->record;
    e->transforms = src->transforms;
    if (transform)
        e->transforms.push_back(std::move(transform));
    e->lastUse = src->lastUse.load();
    p->entries.push_back(std::move(e));
    PagingAccess::slot(n, to) = MeshPtr();
    return true;
}

uint64_t beginRequestRound(const void* requester)
{
    return Readers::get().beginRound(requester);
}

void endRequester(const void* requester)
{
    Readers::get().endRequester(requester);
}

void requestAsync(Graph& g, const Node& n, int attr, double priority, const void* requester)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return;
    ReadJob job;
    {
        std::scoped_lock lock(p->mutex);
        NodePaging::Entry* e = p->find(attr);
        if (!e || e->resident)
            return;
        e->lastUse = nowMs();
        if (e->reading)
        {
            Readers::get().bump(&g, n.id(), attr, false, priority, requester);
            return;
        }
        e->reading = true;
        job.rec = e->record;
        job.transforms = e->transforms;
    }
    job.graph = &g;
    job.id = n.id();
    job.attr = attr;
    job.priority = priority;
    if (requester)
        Readers::get().noteLocked(job, requester);
    Readers::get().push(std::move(job));
}

void requestProxyAsync(Graph& g, const Node& n, int attr, double priority, const void* requester)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return;
    ReadJob job;
    {
        std::scoped_lock lock(p->mutex);
        NodePaging::Entry* e = p->find(attr);
        if (!e || !e->record->proxy || e->proxy)
            return;
        if (e->proxyReading)
        {
            Readers::get().bump(&g, n.id(), attr, true, priority, requester);
            return;
        }
        e->proxyReading = true;
        job.rec = e->record;
        job.transforms = e->transforms;
    }
    job.graph = &g;
    job.id = n.id();
    job.attr = attr;
    job.proxy = true;
    job.priority = priority;
    if (requester)
        Readers::get().noteLocked(job, requester);
    Readers::get().push(std::move(job));
}

MeshPtr proxyMesh(const Node& n, int attr)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return nullptr;
    std::scoped_lock lock(p->mutex);
    const NodePaging::Entry* e = p->find(attr);
    return e ? e->proxy : nullptr;
}

void setReadHooks(std::function<std::shared_ptr<void>(const MeshPtr&)> prepare, std::function<void(const MeshPtr&, const std::shared_ptr<void>&)> land)
{
    gPrepare = std::move(prepare);
    gLand = std::move(land);
}

size_t pendingReads()
{
    return Readers::get().pending();
}

bool waitForReads(double timeoutSeconds)
{
    const auto end = Clock::now() + std::chrono::duration<double>(timeoutSeconds);
    while (pendingReads() > 0)
    {
        if (Clock::now() > end)
            return false;
        mainq::drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    mainq::drain();
    return true;
}

uint64_t version()
{
    return reg().version.load();
}

int addListener(std::function<void()> fn)
{
    const int id = reg().nextListener++;
    reg().listeners[id] = std::move(fn);
    return id;
}

void removeListener(int id)
{
    reg().listeners.erase(id);
}

double pixelsAcross(const Node& n, int attr, const glm::dmat4& view, const glm::dmat4& proj, int heightPx)
{
    const PagedPtr rec = record(n, attr);
    const auto bounds = rec ? rec->bounds() : std::nullopt;
    if (!bounds)
        return 1e12;
    const glm::dmat4 world = n.as<glm::dmat4>(scene::Transform::kWorldMatrix);
    const glm::dvec3 lo = bounds->first, hi = bounds->second;
    const glm::dvec3 c = glm::dvec3(world * glm::dvec4((lo + hi) * 0.5, 1.0));
    const double scale = std::sqrt(std::max({glm::dot(glm::dvec3(world[0]), glm::dvec3(world[0])), glm::dot(glm::dvec3(world[1]), glm::dvec3(world[1])),
                                             glm::dot(glm::dvec3(world[2]), glm::dvec3(world[2]))}));
    const double r = glm::length(hi - lo) * 0.5 * scale;
    const glm::dmat4 m = proj * view;
    auto row = [&](int i) { return glm::dvec4(m[0][i], m[1][i], m[2][i], m[3][i]); };
    // Reversed-Z with an infinite far plane: the far plane never culls.
    for (glm::dvec4 p : {row(3) + row(0), row(3) - row(0), row(3) + row(1), row(3) - row(1), row(3) - row(2)})
    {
        const double len = glm::length(glm::dvec3(p));
        if (len > 0.0 && (glm::dot(glm::dvec3(p), c) + p.w) / len < -r)
            return 0.0;
    }
    const bool ortho = proj[3][3] == 1.0;
    // Vulkan's projection flips Y, so [1][1] is negative.
    const double focal = std::abs(proj[1][1]) * 0.5 * double(std::max(heightPx, 1));
    const double dist = ortho ? 1.0 : glm::length(c - glm::dvec3(glm::inverse(view)[3])) - r;
    return dist <= 1e-6 ? 1e12 : 2.0 * r * focal / dist;
}

void touch(const Node& n)
{
    const auto& p = PagingAccess::paging(n);
    if (!p)
        return;
    const int64_t now = nowMs();
    std::scoped_lock lock(p->mutex);
    for (const auto& e : p->entries)
        e->lastUse = now;
}

Stats stats()
{
    Stats s;
    s.syncReads = reg().syncReads;
    s.asyncReads = reg().asyncReads;
    s.dropped = reg().dropped;
    s.pagedOut = reg().pagedOut;
    std::scoped_lock lock(reg().mutex);
    for (NodePaging* p : reg().all)
    {
        std::scoped_lock nodeLock(p->mutex);
        std::unordered_set<const PagedMesh*> counted;
        std::unordered_map<const geo::Mesh*, long> inNode;
        for (const auto& e : p->entries)
            if (const MeshPtr* m = e->resident ? std::get_if<MeshPtr>(&PagingAccess::slot(*p->owner, e->attr)) : nullptr; m && *m)
                ++inNode[m->get()];
        for (const auto& e : p->entries)
        {
            ++s.paged;
            if (e->resident)
            {
                ++s.resident;
                if (counted.insert(e->record.get()).second)
                    s.residentBytes += e->record->bytes;
                if (const MeshPtr* m = std::get_if<MeshPtr>(&PagingAccess::slot(*p->owner, e->attr)); m && *m && m->use_count() > inNode[m->get()])
                    ++s.held;
            }
        }
    }
    return s;
}

namespace
{
size_t defaultBudget()
{
    const double mb = PrefStore::get().value<double>("general", "/scene/meshMemoryMB", 0.0);
    if (mb > 0.0)
        return size_t(mb * 1024.0 * 1024.0);
    const size_t physical = physicalMemoryBytes();
    return physical ? physical / 4 : size_t(4) << 30;
}

/**
 * Drops n's read-in entries whose mesh only n holds (in those entries), when they were last used before `before`.
 * The bytes freed.
 */
size_t dropNode(NodePaging& p, int64_t before)
{
    std::scoped_lock lock(p.mutex);
    size_t freed = 0;
    std::unordered_map<const geo::Mesh*, long> held;
    for (const auto& e : p.entries)
        if (e->resident)
            if (const MeshPtr* m = std::get_if<MeshPtr>(&PagingAccess::slot(*p.owner, e->attr)); m && *m)
                ++held[m->get()];
    for (const auto& e : p.entries)
    {
        if (!e->resident || e->reading || e->lastUse.load() >= before)
            continue;
        PlugValue& slot = PagingAccess::slot(*p.owner, e->attr);
        const MeshPtr* m = std::get_if<MeshPtr>(&slot);
        if (m && *m && m->use_count() > held[m->get()])
            continue;
        if (m && *m && --held[m->get()] == 0)
            freed += e->record->bytes;
        slot = MeshPtr();
        e->resident = false;
        ++reg().dropped;
    }
    return freed;
}

std::vector<std::pair<int64_t, NodePaging*>> residentNodes(Graph& g)
{
    std::vector<std::pair<int64_t, NodePaging*>> out;
    std::scoped_lock lock(reg().mutex);
    for (NodePaging* p : reg().all)
    {
        if (p->owner->graph() != &g)
            continue;
        std::scoped_lock nodeLock(p->mutex);
        int64_t last = -1;
        for (const auto& e : p->entries)
            if (e->resident)
                last = std::max(last, e->lastUse.load());
        if (last >= 0)
            out.emplace_back(last, p);
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}
} // namespace

namespace
{
std::atomic<bool> gOverBudget{false};
} // namespace

bool overBudget()
{
    return gOverBudget.load();
}

namespace
{
/** Undo's holds on meshes, by mesh, so writing one to the page file can let go of them too. */
std::unordered_map<const geo::Mesh*, std::vector<std::weak_ptr<UndoMesh>>>& undoHolds()
{
    static auto* m = new std::unordered_map<const geo::Mesh*, std::vector<std::weak_ptr<UndoMesh>>>();
    return *m;
}

/** Live undo holds on m. Prunes dead ones. */
long undoHoldCount(const geo::Mesh* m)
{
    auto it = undoHolds().find(m);
    if (it == undoHolds().end())
        return 0;
    std::erase_if(it->second, [](const std::weak_ptr<UndoMesh>& w) { return w.expired(); });
    if (it->second.empty())
    {
        undoHolds().erase(it);
        return 0;
    }
    return long(it->second.size());
}

std::function<PagedPtr(const MeshPtr&)> gPageWriter;
/** Nodes whose mesh is being written to the page file, by graph and id. */
std::set<std::pair<const Graph*, NodeId>> gWriting;

/** Writes meshes to the page file one at a time, off the main thread. */
class Writer
{
public:
    static Writer& get()
    {
        static Writer* w = new Writer;
        return *w;
    }

    void push(std::function<void()> job)
    {
        {
            std::scoped_lock lock(mMutex);
            mJobs.push_back(std::move(job));
        }
        mWake.notify_one();
    }

private:
    Writer()
    {
        std::thread([this] {
            for (;;)
            {
                std::function<void()> job;
                {
                    std::unique_lock lock(mMutex);
                    mWake.wait(lock, [&] { return !mJobs.empty(); });
                    job = std::move(mJobs.front());
                    mJobs.pop_front();
                }
                job();
            }
        }).detach();
    }

    std::mutex mMutex;
    std::condition_variable mWake;
    std::deque<std::function<void()>> mJobs;
};

/** A mesh node's stored mesh that only the node holds (as inMesh and outMesh), with its size; none for any other. */
std::optional<std::pair<MeshPtr, size_t>> pageable(Graph& g, Node& n)
{
    if (!n.type().isA("mesh") || record(n, MeshNode::kInMesh) || record(n, MeshNode::kOutMesh) || g.source({n.id(), MeshNode::kInMesh, -1}))
        return std::nullopt;
    const MeshPtr* in = std::get_if<MeshPtr>(&PagingAccess::slot(n, MeshNode::kInMesh));
    if (!in || !*in)
        return std::nullopt;
    const MeshPtr* out = std::get_if<MeshPtr>(&PagingAccess::slot(n, MeshNode::kOutMesh));
    // The node's slots and undo's holds, which writing it out lets go of too.
    const long held = 1 + (out && out->get() == in->get() ? 1 : 0) + undoHoldCount(in->get());
    if (in->use_count() > held)
        return std::nullopt;
    return std::pair{*in, (*in)->memoryBytes()};
}

/** What meshes that live only in memory take: stored meshes not paged from a file. */
size_t inMemoryBytes(Graph& g)
{
    size_t total = 0;
    std::unordered_set<const geo::Mesh*> counted;
    for (Node* n : sceneIndex::ofType(g, "mesh"))
        if (!record(*n, MeshNode::kInMesh))
            if (const MeshPtr* in = std::get_if<MeshPtr>(&PagingAccess::slot(*n, MeshNode::kInMesh)); in && *in && counted.insert(in->get()).second)
                total += (*in)->memoryBytes();
    return total;
}

/**
 * Writes the largest meshes only their nodes hold to the page file until `excess` bytes are on their way, and pages each
 * node from it once written (if its mesh is still the one written).
 */
void pageOut(Graph& g, size_t excess)
{
    if (!gPageWriter)
        return;
    std::vector<std::tuple<size_t, NodeId, MeshPtr>> candidates;
    const size_t minimum = std::max<size_t>(minBytes(), 64 * 1024);
    for (Node* n : sceneIndex::ofType(g, "mesh"))
        if (!gWriting.contains({&g, n->id()}))
            if (auto m = pageable(g, *n); m && m->second >= minimum)
                candidates.emplace_back(m->second, n->id(), m->first);
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return std::get<0>(a) > std::get<0>(b); });
    size_t queued = 0;
    for (auto& [bytes, id, mesh] : candidates)
    {
        if (queued >= excess)
            break;
        queued += bytes;
        gWriting.insert({&g, id});
        Graph* graph = &g;
        Writer::get().push([graph, id, mesh = std::move(mesh)]() mutable {
            PagedPtr rec;
            try
            {
                rec = gPageWriter(mesh);
            }
            catch (const std::exception& e)
            {
                log::warn("paging: can't write a mesh to the page file: {}", e.what());
            }
            mainq::post("paging::pagedOut", [graph, id, mesh = std::move(mesh), rec = std::move(rec)]() mutable {
                gWriting.erase({graph, id});
                if (!rec || graph != &Graph::current())
                    return;
                Node* n = graph->node(id);
                const MeshPtr* in = n ? std::get_if<MeshPtr>(&PagingAccess::slot(*n, MeshNode::kInMesh)) : nullptr;
                // Edited, deleted or connected meanwhile: the written copy is stale.
                if (!in || in->get() != mesh.get() || record(*n, MeshNode::kInMesh) || graph->source({id, MeshNode::kInMesh, -1}))
                    return;
                rec->bytes = mesh->memoryBytes();
                if (auto it = undoHolds().find(mesh.get()); it != undoHolds().end())
                {
                    for (const std::weak_ptr<UndoMesh>& w : it->second)
                        if (auto h = w.lock())
                        {
                            h->record = rec;
                            h->mesh.reset();
                        }
                    undoHolds().erase(it);
                }
                mesh.reset();
                setPaged(*graph, *n, MeshNode::kInMesh, std::move(rec));
                // outMesh shares the mesh: it pages from the same record now rather than at the next evaluation.
                forward(*n, MeshNode::kInMesh, MeshNode::kOutMesh);
                ++reg().pagedOut;
            });
        });
    }
}
} // namespace

std::shared_ptr<UndoMesh> holdForUndo(MeshPtr mesh)
{
    auto h = std::make_shared<UndoMesh>();
    if (mesh)
    {
        undoHolds()[mesh.get()].push_back(h);
        h->mesh = std::move(mesh);
    }
    return h;
}

bool mayPage(Graph& g, const Node& n)
{
    if (record(n, MeshNode::kOutMesh))
        return true;
    if (!n.type().isA("mesh") || g.source({n.id(), MeshNode::kInMesh, -1}))
        return false;
    const MeshPtr* in = std::get_if<MeshPtr>(&PagingAccess::slot(n, MeshNode::kInMesh));
    return in && *in && (*in)->memoryBytes() >= std::max<size_t>(minBytes(), 64 * 1024);
}

void setPageWriter(std::function<PagedPtr(const MeshPtr&)> writer)
{
    gPageWriter = std::move(writer);
}

size_t trim(Graph& g, size_t budget)
{
    if (budget == 0)
        budget = defaultBudget();
    const size_t plain = inMemoryBytes(g);
    size_t resident = stats().residentBytes + plain;
    gOverBudget = resident > budget;
    if (resident <= budget)
        return 0;
    LILA_ZONE_N("paging::trim");
    // What was used in the last few seconds is on screen or being worked on: dropping it would only read it again.
    const int64_t recent = nowMs() - 5000;
    size_t freed = 0;
    for (const auto& [last, p] : residentNodes(g))
    {
        if (resident <= budget || last >= recent)
            break;
        const size_t f = dropNode(*p, recent);
        freed += f;
        resident -= std::min(resident, f);
    }
    // Meshes in memory only (imported, edited, from text scenes) go to the page file next.
    if (resident > budget)
        pageOut(g, resident - budget);
    gOverBudget = resident > budget;
    return freed;
}

size_t dropAll(Graph& g)
{
    size_t freed = 0;
    for (const auto& [last, p] : residentNodes(g))
        freed += dropNode(*p, std::numeric_limits<int64_t>::max());
    return freed;
}

bool enabled()
{
    return PrefStore::get().value<bool>("general", "/scene/pageMeshes", true);
}

size_t minBytes()
{
    return size_t(std::max(0.0, PrefStore::get().value<double>("general", "/scene/pageMeshKB", 256.0)) * 1024.0);
}

uint64_t stash(PagedPtr record)
{
    std::scoped_lock lock(reg().stashMutex);
    const uint64_t id = reg().nextStash++;
    reg().stash.emplace(id, std::move(record));
    return id;
}

PagedPtr take(uint64_t id)
{
    std::scoped_lock lock(reg().stashMutex);
    auto it = reg().stash.find(id);
    if (it == reg().stash.end())
        return nullptr;
    PagedPtr r = std::move(it->second);
    reg().stash.erase(it);
    return r;
}

void clearStash()
{
    std::scoped_lock lock(reg().stashMutex);
    reg().stash.clear();
}
} // namespace paging
} // namespace lila::scene
