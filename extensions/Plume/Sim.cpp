// The simulation driver: per domain, a frame cache, a live solver state that keeps stepping forward, a worker thread
// that catches up to the current time, and validation that drops frames whose inputs changed.

#include "Plume.h"
#include "Program.h"

#include <lila/Anim.h>
#include <lila/Events.h>
#include <lila/Graph.h>
#include <lila/Log.h>
#include <lila/Paths.h>
#include <lila/Prefs.h>
#include <lila/Profile.h>
#include <lila/Simulation.h>
#include <lila/Tasks.h>
#include <lila/ViewportTool.h>

#include <glm/gtc/packing.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <list>
#include <map>
#include <thread>

using namespace lila;
using namespace lila::scene;

namespace plume
{
// Frames -----------------------------------------------------------------------------------------------------------

std::vector<float> Frame::decode(const std::vector<uint16_t>& h) const
{
    std::vector<float> out(h.size());
    for (size_t i = 0; i < h.size(); ++i)
        out[i] = glm::unpackHalf1x16(h[i]);
    return out;
}

std::vector<glm::vec3> Frame::decodeVelocity() const
{
    std::vector<glm::vec3> out(velocity.size() / 3);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = {glm::unpackHalf1x16(velocity[i * 3]), glm::unpackHalf1x16(velocity[i * 3 + 1]), glm::unpackHalf1x16(velocity[i * 3 + 2])};
    return out;
}

glm::dmat4 Frame::lattice() const
{
    if (indexToDomain)
        return *indexToDomain;
    glm::dmat4 m(voxel);
    m[3] = glm::dvec4(origin + 0.5 * voxel, 1.0);
    return m;
}

glm::dmat4 Frame::cropToDomain() const
{
    glm::dmat4 m = lattice();
    m[3] = m * glm::dvec4(glm::dvec3(lo), 1.0);
    return m;
}

std::shared_ptr<const Frame> packFrame(int64_t frame, uint64_t hash, const Params& p, const std::vector<float>& density,
                                       const std::vector<float>& temperature, const std::vector<float>& flame, const std::vector<glm::vec3>* velocity)
{
    auto f = std::make_shared<Frame>();
    f->frame = frame;
    f->hash = hash;
    f->dims = p.dims;
    f->voxel = p.voxel;
    f->origin = p.origin;
    // The crop: every voxel where anything shows, plus one.
    glm::ivec3 lo(INT32_MAX), hi(INT32_MIN);
    const glm::ivec3 d = p.dims;
    constexpr float kEps = 1e-4f;
    for (int k = 0; k < d.z; ++k)
        for (int j = 0; j < d.y; ++j)
            for (int i = 0; i < d.x; ++i)
            {
                const size_t c = size_t(i) + size_t(d.x) * (size_t(j) + size_t(d.y) * k);
                if (density[c] > kEps || temperature[c] > kEps || flame[c] > kEps)
                {
                    lo = glm::min(lo, glm::ivec3(i, j, k));
                    hi = glm::max(hi, glm::ivec3(i, j, k));
                }
            }
    if (lo.x > hi.x)
    {
        f->lo = glm::ivec3(0);
        f->size = glm::ivec3(0);
        return f;
    }
    lo = glm::max(lo - 1, glm::ivec3(0));
    hi = glm::min(hi + 1, d - 1);
    f->lo = lo;
    f->size = hi - lo + 1;
    const size_t n = f->voxels();
    f->density.resize(n);
    f->temperature.resize(n);
    f->flame.resize(n);
    if (velocity)
        f->velocity.resize(n * 3);
    for (int k = 0; k < f->size.z; ++k)
        for (int j = 0; j < f->size.y; ++j)
            for (int i = 0; i < f->size.x; ++i)
            {
                const size_t src = size_t(lo.x + i) + size_t(d.x) * (size_t(lo.y + j) + size_t(d.y) * (lo.z + k));
                const size_t dst = f->at(i, j, k);
                f->density[dst] = glm::packHalf1x16(density[src]);
                f->temperature[dst] = glm::packHalf1x16(temperature[src]);
                f->flame[dst] = glm::packHalf1x16(flame[src]);
                f->peakDensity = std::max(f->peakDensity, density[src]);
                f->peakTemperature = std::max(f->peakTemperature, temperature[src]);
                f->peakFlame = std::max(f->peakFlame, flame[src]);
                if (velocity)
                    for (int a = 0; a < 3; ++a)
                        f->velocity[dst * 3 + a] = glm::packHalf1x16((*velocity)[src][a]);
            }
    return f;
}

// CPU backend ------------------------------------------------------------------------------------------------------

namespace
{
class CpuBackend final : public Backend
{
public:
    const char* name() const override { return "CPU"; }
    void reset(const Params& p) override { mState.reset(p.dims); }
    void step(const Params& p, const Inputs& in, double dt) override
    {
        if (!in.program || !in.values)
        {
            plume::step(p, in, mState, dt);
            return;
        }
        Inputs with = in;
        with.graph = [&](Stage stage, State& s) { runStageCpu(*in.program, *in.values, stage, p, s, dt); };
        plume::step(p, with, mState, dt);
    }
    void read(std::vector<float>& density, std::vector<float>& temperature, std::vector<float>& flame, std::vector<glm::vec3>& velocity) override
    {
        density = mState.density;
        temperature = mState.temperature;
        flame = mState.flame;
        velocity = mState.cellVelocity();
    }
    double seconds() const override { return mState.seconds; }

private:
    State mState;
};
} // namespace

std::unique_ptr<Backend> makeCpuBackend() { return std::make_unique<CpuBackend>(); }

double fps() { return std::max(anim::playback().fps, 1.0); }
int64_t frameOf(double seconds) { return int64_t(std::floor(seconds * fps() + 0.5)); }

// Driver -----------------------------------------------------------------------------------------------------------

namespace
{
constexpr int kBatchFrames = 6;

uint64_t chain(uint64_t prev, uint64_t inputs)
{
    const uint64_t both[2] = {prev, inputs};
    return sim::hashBytes(both, sizeof both);
}
constexpr uint64_t kChainSeed = 0x6a09e667f3bcc909ull;

/** One frame's work for the solver: its inputs and the previous frame's, for substeps and velocity inheritance. */
struct Job
{
    uint64_t generation = 0;
    bool reset = false;
    Device device = Device::Auto;
    int64_t first = 0;
    uint64_t chainBefore = kChainSeed;
    FrameInputs before; // the frame before first (first's own inputs on a reset)
    std::vector<FrameInputs> frames;
};

struct Domain
{
    std::mutex mutex; // frames, status, liveFrame, liveChain
    std::map<int64_t, std::shared_ptr<const Frame>> frames;
    Status status;
    int64_t liveFrame = INT64_MIN; // the frame whose end the backend holds
    uint64_t liveChain = 0;
    FrameInputs liveInputs;
    std::unique_ptr<Backend> backend; // worker-owned while busy
    Device backendDevice = Device::Auto;
    std::atomic<uint64_t> generation{1};
    std::atomic<bool> busy{false};
    std::atomic<bool> dirty{false};
    std::thread worker;
    bool pumpQueued = false;

    ~Domain()
    {
        ++generation;
        if (worker.joinable())
            worker.join();
    }
};

struct Files
{
    std::mutex mutex;
    std::list<std::pair<std::string, std::shared_ptr<const Frame>>> recent;
    std::map<std::string, std::string> failed; // file to the error, reported once
};

std::mutex gDomainsMutex;
std::map<NodeId, std::shared_ptr<Domain>> gDomains;
Files gFiles;
bool gSampling = false;
int gListener = -1;

std::shared_ptr<Domain> domainFor(NodeId id)
{
    std::lock_guard lock(gDomainsMutex);
    std::shared_ptr<Domain>& d = gDomains[id];
    if (!d)
        d = std::make_shared<Domain>();
    return d;
}

void dropAll()
{
    std::map<NodeId, std::shared_ptr<Domain>> old;
    {
        std::lock_guard lock(gDomainsMutex);
        old.swap(gDomains);
    }
    old.clear(); // joins workers
}

bool playing() { return anim::playDirection() != 0; }

size_t budgetBytes()
{
    const double mb = PrefStore::get().value<double>("general", kCacheMbPref, 4096.0);
    return size_t(std::max(mb, 64.0) * 1024.0 * 1024.0);
}

/** Samples frames on the main thread, putting the time back afterwards. */
std::vector<FrameInputs> sampleFrames(Graph& g, NodeId domain, int64_t from, int64_t to)
{
    std::vector<FrameInputs> out;
    if (to < from)
        return out;
    const double saved = g.time();
    gSampling = true;
    struct Restore
    {
        Graph& g;
        double t;
        ~Restore()
        {
            g.setTime(t, false);
            g.evaluate();
            gSampling = false;
        }
    } restore{g, saved};
    const std::vector<NodeId> reads = inputNodes(g, domain);
    for (int64_t f = from; f <= to; ++f)
    {
        g.setTime(double(f) / fps(), false);
        g.evaluateUpstream(reads);
        out.push_back(sampleInputs(g, domain, f));
    }
    return out;
}

/** Emitter velocity from its motion between frames, in domain space, added for the step. */
Inputs withInheritance(const Inputs& in, const FrameInputs& before, const FrameInputs& now, const glm::dmat3& worldToDomain)
{
    Inputs out = in;
    if (before.emitterWorld.size() != now.emitterWorld.size())
        return out;
    for (size_t i = 0; i < out.emitters.size() && i < now.emitterWorld.size(); ++i)
    {
        const glm::dvec3 moved = (now.emitterWorld[i] - before.emitterWorld[i]) * fps();
        out.emitters[i].velocity += worldToDomain * moved * now.inherit[i];
    }
    return out;
}

void requestRedraw()
{
    mainq::post("Plume redraw", [] { ui::viewportTools::requestRedraw(); });
}

/** Runs a job on this thread. False when it was cancelled. Throws on solver failure. */
bool runJob(Domain& dom, NodeId id, Job& job, const glm::dmat3& worldToDomain)
{
    LILA_ZONE_N("Plume job");
    if (job.reset || !dom.backend || dom.backendDevice != job.device)
    {
        std::unique_ptr<Backend> b;
        std::string why;
        if (job.device != Device::Cpu)
            b = makeGpuBackend(why);
        std::string note;
        if (!b)
        {
            b = makeCpuBackend();
            if (job.device == Device::Gpu || (job.device == Device::Auto && !why.empty()))
                note = why;
        }
        b->reset(job.frames.front().params);
        if (!note.empty())
            log::info("Plume: simulating on the CPU ({})", note);
        std::lock_guard lock(dom.mutex);
        dom.backend = std::move(b);
        dom.backendDevice = job.device;
        dom.status.device = dom.backend->name();
        dom.status.deviceNote = note;
        dom.liveFrame = job.first - 1;
        dom.liveChain = kChainSeed;
    }
    Backend& b = *dom.backend;
    FrameInputs before = job.before;
    uint64_t chained = job.chainBefore;
    std::vector<float> density, temperature, flame;
    std::vector<glm::vec3> velocity;
    for (size_t fi = 0; fi < job.frames.size(); ++fi)
    {
        const FrameInputs& now = job.frames[fi];
        const auto t0 = std::chrono::steady_clock::now();
        for (int s = 0; s < now.substeps; ++s)
        {
            if (dom.generation.load() != job.generation)
                return false;
            const double t = double(s + 1) / double(now.substeps);
            const Inputs in = withInheritance(lerpInputs(before.inputs, now.inputs, t), before, now, worldToDomain);
            b.step(now.params, in, now.dt);
        }
        b.read(density, temperature, flame, velocity);
        for (const glm::vec3& v : velocity)
            if (!std::isfinite(v.x + v.y + v.z))
                throw std::runtime_error("frame " + std::to_string(job.first + int64_t(fi)) +
                                         " became unstable: raise Substeps, or lower the emitter's speed or Expansion");
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / now.substeps;
        const int64_t frame = job.first + int64_t(fi);
        chained = chain(chained, now.hash);
        std::shared_ptr<const Frame> packed = packFrame(frame, chained, now.params, density, temperature, flame, &velocity);
        {
            std::lock_guard lock(dom.mutex);
            if (dom.generation.load() != job.generation)
                return false;
            dom.frames[frame] = packed;
            dom.liveFrame = frame;
            dom.liveChain = chained;
            dom.liveInputs = now;
            dom.status.msPerStep = ms;
            dom.status.dims = now.params.dims;
            // Over budget: drop the frames furthest behind the live one (the start is resimulated if wanted again).
            size_t bytes = 0;
            for (const auto& [k, f] : dom.frames)
                bytes += f->bytes();
            while (bytes > budgetBytes() && dom.frames.size() > 2)
            {
                auto it = dom.frames.begin();
                bytes -= it->second->bytes();
                dom.frames.erase(it);
            }
            dom.status.cacheBytes = bytes;
        }
        before = now;
        requestRedraw();
    }
    (void)id;
    return true;
}

/** Drops cached frames whose inputs changed since they were simulated, from the first changed one on. */
void validate(Graph& g, NodeId id, Domain& dom)
{
    int64_t from = 0, to = -1;
    std::map<int64_t, uint64_t> hashes;
    {
        std::lock_guard lock(dom.mutex);
        if (dom.frames.empty())
            return;
        from = dom.frames.begin()->first;
        to = dom.frames.rbegin()->first;
        for (const auto& [f, fr] : dom.frames)
            hashes[f] = fr->hash;
    }
    const Node* n = g.node(id);
    const int64_t start = n ? whole(*n, "startFrame") : from;
    // The chain needs every frame from the start, cached or not.
    std::vector<FrameInputs> inputs;
    try
    {
        inputs = sampleFrames(g, id, start, to);
    }
    catch (const std::exception&)
    {
        std::lock_guard lock(dom.mutex);
        dom.frames.clear();
        dom.liveFrame = INT64_MIN;
        return;
    }
    uint64_t chained = kChainSeed;
    int64_t firstBad = INT64_MAX;
    for (size_t i = 0; i < inputs.size(); ++i)
    {
        const int64_t f = start + int64_t(i);
        chained = chain(chained, inputs[i].hash);
        if (auto it = hashes.find(f); it != hashes.end() && it->second != chained)
        {
            firstBad = f;
            break;
        }
    }
    if (firstBad == INT64_MAX)
        return;
    ++dom.generation;
    std::lock_guard lock(dom.mutex);
    dom.frames.erase(dom.frames.lower_bound(firstBad), dom.frames.end());
    if (dom.liveFrame >= firstBad)
        dom.liveFrame = INT64_MIN;
}

/** The next job toward target, sampled now on the main thread; nullopt when there is nothing to do. */
std::optional<Job> nextJob(Graph& g, NodeId id, Domain& dom, int64_t target, int batch)
{
    const Node* n = g.node(id);
    if (!n || !flag(*n, "enabled") || Source(whole(*n, "source")) != Source::Simulate)
        return std::nullopt;
    const int64_t start = whole(*n, "startFrame");
    if (target < start)
        return std::nullopt;
    Job job;
    job.device = Device(whole(*n, "device"));
    {
        std::lock_guard lock(dom.mutex);
        if (dom.frames.count(target))
            return std::nullopt;
        const bool liveOk = dom.backend && dom.liveFrame >= start - 1 && dom.liveFrame < target && dom.backendDevice == job.device &&
                            (dom.liveFrame == start - 1 || (dom.frames.count(dom.liveFrame) && dom.frames[dom.liveFrame]->hash == dom.liveChain));
        job.reset = !liveOk;
        job.first = liveOk ? dom.liveFrame + 1 : start;
        job.chainBefore = liveOk ? dom.liveChain : kChainSeed;
        if (liveOk && dom.liveFrame >= start)
            job.before = dom.liveInputs;
        job.generation = dom.generation.load();
    }
    job.frames = sampleFrames(g, id, job.first, std::min(target, job.first + batch - 1));
    if (job.frames.empty())
        return std::nullopt;
    if (job.reset || job.first == start)
        job.before = job.frames.front();
    return job;
}

glm::dmat3 worldToDomainOf(Graph& g, NodeId id)
{
    const Node* n = g.node(id);
    return n ? glm::inverse(glm::dmat3(n->as<glm::dmat4>(Transform::kWorldMatrix))) : glm::dmat3(1.0);
}

void pump(NodeId id);

void startWorker(NodeId id, const std::shared_ptr<Domain>& dom, Job job, glm::dmat3 toDomain)
{
    if (dom->worker.joinable())
        dom->worker.join();
    dom->busy = true;
    {
        std::lock_guard lock(dom->mutex);
        dom->status.simulating = true;
        dom->status.error.clear();
    }
    // Not a shared reference: holding the last one, the worker would destroy its domain and join itself. The domain joins first.
    dom->worker = std::thread([d = dom.get(), id, job = std::move(job), toDomain]() mutable {
        std::string error;
        try
        {
            runJob(*d, id, job, toDomain);
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        {
            std::lock_guard lock(d->mutex);
            d->status.simulating = false;
            if (!error.empty())
                d->status.error = error;
        }
        d->busy = false;
        if (!error.empty())
            log::error("Plume: {}", error);
        else
            mainq::post("Plume", [id] { pump(id); });
        requestRedraw();
    });
}

void pump(NodeId id)
{
    Graph& g = Graph::current();
    if (!g.node(id) || !isDomain(*g.node(id)))
        return;
    std::shared_ptr<Domain> dom = domainFor(id);
    dom->pumpQueued = false;
    if (dom->busy)
        return;
    if (!dom->status.error.empty())
        return; // until an edit clears it
    if (!playing() && dom->dirty.exchange(false))
        validate(g, id, *dom);
    const int64_t target = frameOf(g.time());
    {
        std::lock_guard lock(dom->mutex);
        dom->status.target = target;
    }
    std::optional<Job> job;
    try
    {
        // One frame at a time while playing keeps up with the play head; more per batch otherwise.
        job = nextJob(g, id, *dom, target, playing() ? 1 : kBatchFrames);
    }
    catch (const std::exception& e)
    {
        std::lock_guard lock(dom->mutex);
        dom->status.error = e.what();
        return;
    }
    if (job)
        startWorker(id, dom, std::move(*job), worldToDomainOf(g, id));
}

void queuePump(NodeId id)
{
    std::shared_ptr<Domain> dom = domainFor(id);
    if (dom->pumpQueued)
        return;
    dom->pumpQueued = true;
    mainq::post("Plume", [id] { pump(id); });
}

VdbGrids gridNames(const Node& n)
{
    return {str(n, "densityGrid"), str(n, "temperatureGrid"), str(n, "flameGrid"), str(n, "velocityGrid")};
}

std::shared_ptr<const Frame> fileFrame(const Node& n, int64_t sceneFrame)
{
    const std::string pattern = str(n, "cacheFiles");
    if (pattern.empty())
        return nullptr;
    const int64_t frame = sceneFrame + whole(n, "frameOffset");
    const std::filesystem::path file = paths::resolvePath(framePath(pattern, frame).string());
    const VdbGrids names = gridNames(n);
    const double scale = num(n, "fileScale");
    std::string key = paths::toUtf8(file) + "|" + names.density + "|" + names.temperature + "|" + names.flame + "|" + std::to_string(scale);
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(file, ec);
    if (ec)
        return nullptr;
    key += "|" + std::to_string(paths::timeKey(stamp));
    {
        std::lock_guard lock(gFiles.mutex);
        for (auto& [k, f] : gFiles.recent)
            if (k == key)
                return f;
        if (gFiles.failed.count(key))
            return nullptr;
    }
    try
    {
        std::shared_ptr<const Frame> f = readVdb(file, names, scale);
        std::lock_guard lock(gFiles.mutex);
        gFiles.recent.emplace_front(key, f);
        if (gFiles.recent.size() > 12)
            gFiles.recent.pop_back();
        return f;
    }
    catch (const std::exception& e)
    {
        log::warn("Plume: {}: {}", paths::toUtf8(file), e.what());
        std::lock_guard lock(gFiles.mutex);
        gFiles.failed[key] = e.what();
        return nullptr;
    }
}
} // namespace

std::shared_ptr<const Frame> frameToDraw(Graph& g, NodeId id)
{
    const Node* n = g.node(id);
    if (!n || !flag(*n, "enabled"))
        return nullptr;
    if (Source(whole(*n, "source")) == Source::Files)
        return fileFrame(*n, frameOf(g.time()));
    const int64_t target = frameOf(g.time());
    if (target < whole(*n, "startFrame"))
        return nullptr;
    std::shared_ptr<Domain> dom = domainFor(id);
    std::shared_ptr<const Frame> found;
    {
        std::lock_guard lock(dom->mutex);
        if (auto it = dom->frames.find(target); it != dom->frames.end())
            return it->second;
        // While it catches up, the newest frame before the target.
        auto it = dom->frames.lower_bound(target);
        if (it != dom->frames.begin())
            found = std::prev(it)->second;
    }
    if (!gSampling)
        queuePump(id);
    return found;
}

void simulateTo(Graph& g, NodeId id, int64_t frame)
{
    std::shared_ptr<Domain> dom = domainFor(id);
    ++dom->generation;
    if (dom->worker.joinable())
        dom->worker.join();
    dom->busy = false;
    {
        std::lock_guard lock(dom->mutex);
        dom->status.error.clear();
    }
    if (dom->dirty.exchange(false))
        validate(g, id, *dom);
    const Node* n = g.node(id);
    if (!n)
        throw std::invalid_argument("plume: no domain");
    const int64_t start = whole(*n, "startFrame");
    progress::Scope scope("Simulating " + n->name(), double(std::max<int64_t>(frame - start + 1, 1)));
    const glm::dmat3 toDomain = worldToDomainOf(g, id);
    while (true)
    {
        std::optional<Job> job = nextJob(g, id, *dom, frame, kBatchFrames);
        if (!job)
            break;
        progress::checkCancel();
        {
            std::lock_guard lock(dom->mutex);
            dom->status.simulating = true;
        }
        try
        {
            runJob(*dom, id, *job, toDomain);
        }
        catch (...)
        {
            std::lock_guard lock(dom->mutex);
            dom->status.simulating = false;
            throw;
        }
        {
            std::lock_guard lock(dom->mutex);
            dom->status.simulating = false;
        }
        scope.step(double(job->frames.size()));
    }
}

std::shared_ptr<const Frame> frameAt(Graph& g, NodeId id, int64_t frame)
{
    const Node* n = g.node(id);
    if (!n)
        return nullptr;
    if (Source(whole(*n, "source")) == Source::Files)
        return fileFrame(*n, frame);
    std::shared_ptr<Domain> dom = domainFor(id);
    // An edit since the frame was simulated may have changed it.
    if (dom->dirty.exchange(false))
        validate(g, id, *dom);
    {
        std::lock_guard lock(dom->mutex);
        if (auto it = dom->frames.find(frame); it != dom->frames.end())
            return it->second;
    }
    simulateTo(g, id, frame);
    std::lock_guard lock(dom->mutex);
    auto it = dom->frames.find(frame);
    return it != dom->frames.end() ? it->second : nullptr;
}

std::shared_ptr<const Frame> storedFrame(Graph& g, NodeId id, int64_t frame)
{
    const Node* n = g.node(id);
    if (!n)
        return nullptr;
    if (Source(whole(*n, "source")) == Source::Files)
        return fileFrame(*n, frame);
    std::shared_ptr<Domain> dom = domainFor(id);
    std::lock_guard lock(dom->mutex);
    auto it = dom->frames.find(frame);
    return it != dom->frames.end() ? it->second : nullptr;
}

void clearCache(Graph& g, NodeId id)
{
    (void)g;
    if (id == kNoNode)
    {
        dropAll();
        std::lock_guard lock(gFiles.mutex);
        gFiles.recent.clear();
        gFiles.failed.clear();
        return;
    }
    std::shared_ptr<Domain> dom = domainFor(id);
    ++dom->generation;
    if (dom->worker.joinable())
        dom->worker.join();
    dom->busy = false;
    std::lock_guard lock(dom->mutex);
    dom->frames.clear();
    dom->liveFrame = INT64_MIN;
    dom->backend.reset();
    dom->status = Status{};
}

Status status(Graph& g, NodeId id)
{
    (void)g;
    std::shared_ptr<Domain> dom = domainFor(id);
    std::lock_guard lock(dom->mutex);
    Status s = dom->status;
    if (!dom->frames.empty())
    {
        s.cachedFrom = dom->frames.begin()->first;
        s.cachedTo = dom->frames.rbegin()->first;
    }
    s.liveFrame = dom->liveFrame;
    return s;
}

void registerDriver(ext::Context& ctx)
{
    Graph& g = Graph::current();
    gListener = g.addListener([](Change c, NodeId) {
        if (gSampling || c == Change::Selection)
            return;
        // Every domain checks its cache when it next pumps; an edit may also have fixed what failed.
        std::lock_guard lock(gDomainsMutex);
        for (auto& [id, d] : gDomains)
        {
            d->dirty = true;
            std::lock_guard dl(d->mutex);
            d->status.error.clear();
        }
    });
    ctx.track("plume:driver", [] {
        Graph::current().removeListener(gListener);
        dropAll();
    });
    for (events::Event e : {events::Event::SceneNew, events::Event::SceneOpened, events::Event::Shutdown})
        ctx.subscribe(e, [](const events::EventData&) {
            dropAll();
            std::lock_guard lock(gFiles.mutex);
            gFiles.recent.clear();
            gFiles.failed.clear();
        });
}
} // namespace plume
