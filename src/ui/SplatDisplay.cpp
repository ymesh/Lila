#include "ui/SplatDisplay.h"

#include "core/MainQueue.h"
#include "core/Profile.h"
#include "scene/Graph.h"
#include "scene/SceneIndex.h"
#include "scene/Transform.h"
#include "splat/SplatNode.h"
#include "ui/DrawOverrides.h"
#include "ui/ViewportTool.h"

#include <glm/gtc/packing.hpp>

#include <tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace lila::ui::splatDisplay
{
namespace
{
using splat::GaussianSplat;

/** SH kept on the GPU: large captures draw with less view-dependent colour to stay in memory. */
int displayShDegree(const splat::SplatSet& s)
{
    const int cap = s.size() > 4'000'000 ? 0 : s.size() > 2'000'000 ? 1 : 3;
    return std::min(s.shDegree, cap);
}

std::shared_ptr<const render::SplatBuffer> pack(const splat::SplatSet& s)
{
    LILA_ZONE();
    auto b = std::make_shared<render::SplatBuffer>();
    b->shDegree = displayShDegree(s);
    const int coeffs = splat::shRestCount(b->shDegree), fileCoeffs = splat::shRestCount(s.shDegree);
    b->stride = 8u + uint32_t((coeffs * 3 + 1) / 2);
    b->count = uint32_t(s.size());
    b->words.assign(size_t(b->stride) * s.size(), 0u);
    tbb::parallel_for(size_t(0), s.size(), [&](size_t i) {
        uint32_t* w = b->words.data() + i * b->stride;
        w[0] = std::bit_cast<uint32_t>(s.position[i].x);
        w[1] = std::bit_cast<uint32_t>(s.position[i].y);
        w[2] = std::bit_cast<uint32_t>(s.position[i].z);
        const glm::uvec3 c(glm::round(glm::clamp(s.color[i], 0.0f, 1.0f) * 255.0f));
        const uint32_t a = uint32_t(std::lround(std::clamp(s.opacity[i], 0.0f, 1.0f) * 255.0f));
        w[3] = c.x | (c.y << 8) | (c.z << 16) | (a << 24);
        float cov[6];
        s.covariance(i, cov);
        w[4] = glm::packHalf2x16({cov[0], cov[1]});
        w[5] = glm::packHalf2x16({cov[2], cov[3]});
        w[6] = glm::packHalf2x16({cov[4], cov[5]});
        const float* sh = s.sh.data() + i * size_t(fileCoeffs) * 3;
        for (int h = 0; h < coeffs * 3; h += 2)
        {
            const float lo = sh[h], hi = h + 1 < coeffs * 3 ? sh[h + 1] : 0.0f;
            w[8 + h / 2] = glm::packHalf2x16({lo, hi});
        }
    });
    return b;
}

/** A float as a key that sorts like the float. */
uint32_t sortable(float f)
{
    const uint32_t u = std::bit_cast<uint32_t>(f);
    return (u & 0x80000000u) ? ~u : (u | 0x80000000u);
}

/** Back to front for a camera at eyeLocal looking along forwardLocal (both node space), clipped splats left out. */
std::shared_ptr<const render::SplatOrder> sortSplats(const splat::SplatSet& s, const glm::dvec3& eyeLocal, const glm::dvec3& forwardLocal,
                                                     const std::vector<char>* keep)
{
    LILA_ZONE();
    const size_t n = s.size();
    const glm::vec3 eye(eyeLocal), fwd(forwardLocal);
    std::vector<uint32_t> keys(n), index;
    index.reserve(n);
    tbb::parallel_for(size_t(0), n, [&](size_t i) {
        // Farthest first: the key of minus depth sorts ascending.
        keys[i] = sortable(-glm::dot(s.position[i] - eye, fwd));
    });
    for (uint32_t i = 0; i < uint32_t(n); ++i)
        if (!keep || (*keep)[i])
            index.push_back(i);
    std::vector<uint32_t> tmp(index.size());
    for (int shift = 0; shift < 32; shift += 11)
    {
        uint32_t count[2049] = {};
        for (uint32_t i : index)
            ++count[((keys[i] >> shift) & 0x7ffu) + 1];
        for (int k = 1; k < 2049; ++k)
            count[k] += count[k - 1];
        for (uint32_t i : index)
            tmp[count[(keys[i] >> shift) & 0x7ffu]++] = i;
        index.swap(tmp);
    }
    auto o = std::make_shared<render::SplatOrder>();
    o->index = std::move(index);
    return o;
}

struct Order
{
    std::shared_ptr<const render::SplatOrder> order;
    glm::dvec3 eye{0.0}, forward{0.0, 0.0, -1.0};
    uint64_t clipKey = 0;
};

struct Entry
{
    std::shared_ptr<const splat::Prepared> prepared;
    std::shared_ptr<const render::SplatBuffer> buffer;
    bool packing = false;
    std::vector<Order> orders; // most recent last, up to four (one per viewport)
    bool sorting = false;
    uint64_t lastUsed = 0;
};

struct Job
{
    uint64_t key = 0;
    std::shared_ptr<const splat::Prepared> prepared;
    bool pack = false;
    glm::dvec3 eye{0.0}, forward{0.0};
    uint64_t clipKey = 0;
    std::shared_ptr<const std::vector<char>> keep;
};

/** Packs and sorts on one worker; the main thread draws what is ready and asks again next frame. */
class Worker
{
public:
    static Worker& get()
    {
        static auto* w = new Worker();
        return *w;
    }

    std::mutex mutex;
    std::map<uint64_t, Entry> entries; // by Prepared key

    void push(Job job)
    {
        {
            std::scoped_lock lock(mMutex);
            // A newer sort for the same splats replaces one still waiting.
            for (Job& j : mQueue)
                if (j.key == job.key && !j.pack && !job.pack)
                {
                    j = std::move(job);
                    return;
                }
            mQueue.push_back(std::move(job));
            if (!mStarted)
            {
                mStarted = true;
                std::thread([this] { work(); }).detach();
            }
        }
        mWake.notify_one();
    }

    static void redraw()
    {
        static std::atomic<bool> queued{false};
        if (!queued.exchange(true))
            mainq::post([] {
                queued = false;
                viewportTools::requestRedraw();
            });
    }

    Job run(Job job)
    {
        if (job.pack)
        {
            std::shared_ptr<const render::SplatBuffer> b = pack(*job.prepared->set);
            std::scoped_lock lock(mutex);
            Entry& e = entries[job.key];
            e.buffer = b;
            e.packing = false;
        }
        else
        {
            std::shared_ptr<const render::SplatOrder> o = sortSplats(*job.prepared->set, job.eye, job.forward, job.keep.get());
            std::scoped_lock lock(mutex);
            Entry& e = entries[job.key];
            e.orders.push_back({o, job.eye, job.forward, job.clipKey});
            if (e.orders.size() > 4)
                e.orders.erase(e.orders.begin());
            e.sorting = false;
        }
        return job;
    }

private:
    void work()
    {
        for (;;)
        {
            Job job;
            {
                std::unique_lock lock(mMutex);
                mWake.wait(lock, [this] { return !mQueue.empty(); });
                job = std::move(mQueue.front());
                mQueue.pop_front();
            }
            run(std::move(job));
            redraw();
        }
    }

    std::mutex mMutex;
    std::condition_variable mWake;
    std::deque<Job> mQueue;
    bool mStarted = false;
};

uint64_t frameCount()
{
    static uint64_t n = 0;
    return ++n;
}

uint64_t hashMatrices(const std::vector<glm::dmat4>& ms, int64_t mode)
{
    uint64_t h = 1469598103934665603ull ^ uint64_t(mode);
    for (const glm::dmat4& m : ms)
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                h = (h ^ std::bit_cast<uint64_t>(m[c][r])) * 1099511628211ull;
    return h;
}

/** Whether an order made from (eye, forward) still draws right from this camera: within a small move and turn. */
double mismatch(const Order& o, const glm::dvec3& eye, const glm::dvec3& forward, double distance)
{
    const double move = glm::length(o.eye - eye) / std::max(distance * 0.01, 2.0);
    const double turn = std::acos(std::clamp(glm::dot(o.forward, forward), -1.0, 1.0)) / glm::radians(1.5);
    return std::max(move, turn);
}

std::optional<double> pickSplat(const drawOverrides::PickContext& c)
{
    std::shared_ptr<const splat::Prepared> p = splat::splatsIfReady(c.node);
    if (!p || !p->set || p->set->size() == 0)
        return std::nullopt;
    const splat::SplatSet& s = *p->set;
    if (!c.click)
    {
        const glm::dvec3 centre = (glm::dvec3(p->boundsMin) + glm::dvec3(p->boundsMax)) * 0.5;
        const auto at = c.view.project(glm::dvec3(c.world * glm::dvec4(centre, 1.0)));
        return at && QRectF(c.a, c.b).normalized().contains(*at) ? std::optional<double>(0.0) : std::nullopt;
    }
    // Nearest splat centre on screen, over a sample of at most about 200,000.
    const size_t step = std::max<size_t>(1, s.size() / 200'000);
    std::optional<double> best;
    for (size_t i = 0; i < s.size(); i += step)
    {
        if (s.opacity[i] < 0.3f)
            continue;
        const auto at = c.view.project(glm::dvec3(c.world * glm::dvec4(glm::dvec3(s.position[i]), 1.0)));
        if (!at)
            continue;
        const double d = std::hypot(at->x() - c.a.x(), at->y() - c.a.y());
        if (d <= drawOverrides::kClickPixels && (!best || d < *best))
            best = d;
    }
    return best;
}
} // namespace

void draw(render::FrameState& s, const ViewInfo& view, scene::Graph& g, const std::function<bool(scene::NodeId)>& shown,
          const std::function<glm::vec3(scene::NodeId)>& tint, bool complete)
{
    LILA_ZONE();
    const std::vector<scene::Node*>& nodes =
        scene::sceneIndex::matching(g, "gaussianSplat", [](const scene::Node& node) { return node.type().isA("gaussianSplat"); });
    if (nodes.empty())
        return;
    const uint64_t frame = frameCount();
    Worker& w = Worker::get();
    const glm::dmat4 camToWorld = glm::inverse(view.view);
    const glm::dvec3 forwardWorld = glm::normalize(-glm::dvec3(camToWorld[2]));
    for (scene::Node* n : nodes)
    {
        if (!shown(n->id()))
            continue;
        std::shared_ptr<const splat::Prepared> p = complete ? splat::splatsOf(*n) : splat::splatsIfReady(*n);
        if (!p || !p->set || p->set->size() == 0)
            continue;
        const glm::dmat4 world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        const glm::dmat4 toLocal = glm::inverse(world);
        const glm::dvec3 eyeLocal(toLocal * glm::dvec4(view.eye, 1.0));
        // Depth along the view's forward, in node space: forward pulled back through the transform.
        const glm::dvec3 forwardLocal = glm::normalize(glm::transpose(glm::dmat3(world)) * forwardWorld);
        const std::vector<glm::dmat4> boxes = splat::clipBoxes(g, *n);
        const int64_t mode = n->as<int64_t>(GaussianSplat::kClipMode);
        const bool clipping = !boxes.empty() && mode != GaussianSplat::ClipOff;
        const uint64_t clipKey = clipping ? hashMatrices(boxes, mode) ^ hashMatrices({world}, 0) : 0;
        auto keepMask = [&] {
            if (!clipping)
                return std::shared_ptr<const std::vector<char>>();
            auto keep = std::make_shared<std::vector<char>>(p->set->size());
            tbb::parallel_for(size_t(0), p->set->size(), [&](size_t i) {
                (*keep)[i] = splat::keptByClips(boxes, mode, glm::dvec3(world * glm::dvec4(glm::dvec3(p->set->position[i]), 1.0)));
            });
            return std::shared_ptr<const std::vector<char>>(keep);
        };
        const glm::dvec3 centre = world * glm::dvec4((glm::dvec3(p->boundsMin) + glm::dvec3(p->boundsMax)) * 0.5, 1.0);
        const double distance = glm::length(centre - view.eye);

        render::SplatDraw d;
        d.world = world;
        d.splatScale = float(std::clamp(n->as<double>(GaussianSplat::kSplatScale), 0.01, 4.0));
        d.tint = tint(n->id());
        Job sortJob{p->key, p, false, eyeLocal, forwardLocal, clipKey, nullptr};
        if (complete)
        {
            std::shared_ptr<const render::SplatBuffer> buffer;
            {
                std::scoped_lock lock(w.mutex);
                Entry& e = w.entries[p->key];
                e.prepared = p;
                e.lastUsed = frame;
                buffer = e.buffer;
            }
            if (!buffer)
            {
                w.run({p->key, p, true});
                std::scoped_lock lock(w.mutex);
                buffer = w.entries[p->key].buffer;
            }
            d.splats = buffer;
            d.order = sortSplats(*p->set, eyeLocal, forwardLocal, keepMask().get());
            s.splats.push_back(std::move(d));
            continue;
        }
        std::scoped_lock lock(w.mutex);
        Entry& e = w.entries[p->key];
        e.prepared = p;
        e.lastUsed = frame;
        if (!e.buffer)
        {
            if (!e.packing)
            {
                e.packing = true;
                w.push({p->key, p, true});
            }
            continue;
        }
        const Order* best = nullptr;
        double bestMismatch = 1e300;
        for (const Order& o : e.orders)
            if (o.clipKey == clipKey)
            {
                const double m = mismatch(o, eyeLocal, forwardLocal, distance);
                if (m < bestMismatch)
                    bestMismatch = m, best = &o;
            }
        if ((!best || bestMismatch > 1.0) && !e.sorting)
        {
            e.sorting = true;
            sortJob.keep = keepMask();
            w.push(std::move(sortJob));
        }
        // Until the order for this clip arrives, the last one made still draws.
        if (!best && !e.orders.empty())
            best = &e.orders.back();
        if (!best)
            continue;
        d.splats = e.buffer;
        d.order = best->order;
        s.splats.push_back(std::move(d));
    }
    // Splats no view drew for a few hundred frames give back their memory.
    if (frame % 120 == 0)
    {
        std::scoped_lock lock(w.mutex);
        for (auto it = w.entries.begin(); it != w.entries.end();)
            if (it->second.lastUsed + 600 < frame && !it->second.packing && !it->second.sorting)
                it = w.entries.erase(it);
            else
                ++it;
    }
}

void registerUi()
{
    splat::setLoadedCallback([] { Worker::redraw(); });
    if (!drawOverrides::registry().find("lila.gaussianSplat"))
        drawOverrides::add({.id = "lila.gaussianSplat",
                            .nodeType = "gaussianSplat",
                            .draw = [](drawOverrides::DrawContext&) {},
                            .pick = pickSplat,
                            .bounds = [](const scene::Node& n) -> std::optional<std::pair<glm::dvec3, glm::dvec3>> {
                                std::shared_ptr<const splat::Prepared> p = splat::splatsOf(n);
                                if (!p || !p->set || p->set->size() == 0)
                                    return std::nullopt;
                                return std::pair(glm::dvec3(p->boundsMin), glm::dvec3(p->boundsMax));
                            }});
}
} // namespace lila::ui::splatDisplay
