#include "splat/SplatNode.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Profile.h"
#include "core/Progress.h"
#include "ops/Command.h"
#include "scene/Georef.h"
#include "scene/Graph.h"
#include "scene/Relocate.h"
#include "scene/Repeat.h"
#include "splat/SplatCollision.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/component_wise.hpp>
#include <glm/gtx/quaternion.hpp>

#include <tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace lila::splat
{
namespace fs = std::filesystem;
using scene::AttrDef;
using scene::Graph;
using scene::Node;
using scene::NodeId;
using scene::PlugType;
using scene::Transform;

namespace
{
const std::vector<std::string> kClipModes = {"off", "inside", "outside"};

std::vector<AttrDef> splatAttrs()
{
    using namespace scene;
    std::vector<AttrDef> a(size_t(int(GaussianSplat::kCount) - int(Transform::kCount)));
    auto at = [&](int attr) -> AttrDef& { return a[size_t(attr - Transform::kCount)]; };
    at(GaussianSplat::kFile) = {.name = "file", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable | AttrFile,
                                .doc = "The splat file: .ply, .sog, .spz or .splat."};
    at(GaussianSplat::kUnitScale) = {.name = "unitScale", .type = PlugType::Float, .defaultValue = 100.0, .flags = AttrInput | AttrStorable,
                                     .doc = "cm per file unit. Capture apps write metres (100).", .minValue = 1e-6};
    at(GaussianSplat::kMinOpacity) = {.name = "minOpacity", .type = PlugType::Float, .defaultValue = 0.05, .flags = AttrInput | AttrStorable | AttrChannelBox,
                                      .doc = "Splats fainter than this are dropped.", .minValue = 0.0, .maxValue = 1.0};
    at(GaussianSplat::kMaxSize) = {.name = "maxSize", .type = PlugType::Float, .defaultValue = 0.0, .flags = AttrInput | AttrStorable | AttrChannelBox,
                                   .doc = "Splats larger than this many cm (their longest axis) are dropped: sky and blur. 0 keeps every size.",
                                   .minValue = 0.0};
    at(GaussianSplat::kFloaters) = {.name = "floaters", .type = PlugType::Float, .defaultValue = 0.2, .flags = AttrInput | AttrStorable | AttrChannelBox,
                                    .doc = "Clusters of splats detached from the rest and holding less than this percent of them are dropped. 0 "
                                           "keeps them.",
                                    .minValue = 0.0, .maxValue = 50.0};
    at(GaussianSplat::kShDegree) = {.name = "shDegree", .type = PlugType::Int, .defaultValue = int64_t(3), .flags = AttrInput | AttrStorable,
                                    .doc = "View-dependent colour detail kept from the file, 0 to 3. Lower saves memory on large captures.",
                                    .minValue = 0.0, .maxValue = 3.0};
    at(GaussianSplat::kSplatScale) = {.name = "splatScale", .type = PlugType::Float, .defaultValue = 1.0, .flags = AttrInput | AttrStorable | AttrChannelBox,
                                      .doc = "Scales every splat's size in the view.", .minValue = 0.01, .maxValue = 4.0};
    at(GaussianSplat::kClipBoxes) = {.name = "clipBoxes", .type = PlugType::String, .defaultValue = std::string(), .flags = AttrInput | AttrStorable,
                                     .doc = "Clip boxes (pointCloudClip nodes), by name, separated by spaces."};
    at(GaussianSplat::kClipMode) = {.name = "clipMode", .type = PlugType::Enum, .defaultValue = int64_t(1), .flags = AttrInput | AttrStorable,
                                    .enumNames = kClipModes,
                                    .enumDocs = {"Boxes are ignored.", "Only splats inside a box are kept.", "Splats inside the boxes are cut away."},
                                    .doc = "How the clip boxes cut the splats, in the view, collision and every export."};
    return a;
}

struct Settings
{
    fs::path file;
    double unitScale = 100.0;
    double minOpacity = 0.05;
    double maxSize = 0.0;
    double floaters = 0.2;
    int shDegree = 3;

    std::string key() const
    {
        std::error_code ec;
        const auto stamp = fs::last_write_time(file, ec).time_since_epoch().count();
        std::ostringstream o;
        o << paths::toUtf8(file) << '|' << stamp << '|' << unitScale << '|' << minOpacity << '|' << maxSize << '|' << floaters << '|' << shDegree;
        return o.str();
    }
};

Settings settingsOf(const Node& n)
{
    Settings s;
    const std::string stored = n.as<std::string>(GaussianSplat::kFile);
    s.file = stored.empty() ? fs::path() : paths::resolvePath(stored);
    s.unitScale = std::max(n.as<double>(GaussianSplat::kUnitScale), 1e-6);
    s.minOpacity = std::clamp(n.as<double>(GaussianSplat::kMinOpacity), 0.0, 1.0);
    s.maxSize = std::max(n.as<double>(GaussianSplat::kMaxSize), 0.0);
    s.floaters = std::clamp(n.as<double>(GaussianSplat::kFloaters), 0.0, 50.0);
    s.shDegree = int(std::clamp<int64_t>(n.as<int64_t>(GaussianSplat::kShDegree), 0, 3));
    return s;
}

/** Splat indices in detached clusters (25 cm cells, touching across faces, edges and corners) smaller than percent of all. */
std::vector<char> floaterMask(const SplatSet& s, const std::vector<char>& keep, double percent, size_t& removed)
{
    LILA_ZONE();
    std::vector<char> out(s.size(), 0);
    removed = 0;
    if (percent <= 0.0)
        return out;
    constexpr double cell = 25.0;
    auto keyOf = [](const glm::ivec3& c) {
        return (uint64_t(uint32_t(c.x) & 0x1fffff) << 42) | (uint64_t(uint32_t(c.y) & 0x1fffff) << 21) | uint64_t(uint32_t(c.z) & 0x1fffff);
    };
    std::unordered_map<uint64_t, uint32_t> cells;
    std::vector<uint32_t> cellOf(s.size(), UINT32_MAX);
    std::vector<glm::ivec3> coords;
    std::vector<uint32_t> counts;
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (!keep[i])
            continue;
        const glm::ivec3 c(glm::floor(glm::dvec3(s.position[i]) / cell));
        auto [it, made] = cells.try_emplace(keyOf(c), uint32_t(coords.size()));
        if (made)
        {
            coords.push_back(c);
            counts.push_back(0);
        }
        ++counts[it->second];
        cellOf[i] = it->second;
    }
    std::vector<uint32_t> parent(coords.size());
    std::iota(parent.begin(), parent.end(), 0u);
    auto find = [&](uint32_t x) {
        while (parent[x] != x)
            x = parent[x] = parent[parent[x]];
        return x;
    };
    for (uint32_t i = 0; i < coords.size(); ++i)
        for (int dz = -1; dz <= 1; ++dz)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if (auto it = cells.find(keyOf(coords[i] + glm::ivec3(dx, dy, dz))); it != cells.end())
                    {
                        const uint32_t a = find(i), b = find(it->second);
                        if (a != b)
                            parent[std::max(a, b)] = std::min(a, b);
                    }
    std::vector<size_t> size(coords.size(), 0);
    size_t total = 0;
    for (uint32_t i = 0; i < coords.size(); ++i)
    {
        size[find(i)] += counts[i];
        total += counts[i];
    }
    const double limit = double(total) * percent / 100.0;
    for (size_t i = 0; i < s.size(); ++i)
        if (cellOf[i] != UINT32_MAX && double(size[find(cellOf[i])]) < limit)
        {
            out[i] = 1;
            ++removed;
        }
    return out;
}

std::shared_ptr<const Prepared> prepare(const Settings& st)
{
    LILA_ZONE();
    auto p = std::make_shared<Prepared>();
    static std::atomic<uint64_t> next{1};
    p->key = next++;
    SplatSet s;
    try
    {
        s = readSplats(st.file, st.shDegree);
    }
    catch (const std::exception& e)
    {
        p->error = e.what();
        return p;
    }
    p->read = s.size();
    const float unit = float(st.unitScale);
    for (size_t i = 0; i < s.size(); ++i)
    {
        s.position[i] *= unit;
        s.scale[i] *= unit;
    }
    std::vector<char> keep(s.size(), 1);
    for (size_t i = 0; i < s.size(); ++i)
    {
        if (s.opacity[i] < st.minOpacity)
        {
            keep[i] = 0;
            ++p->faint;
        }
        else if (st.maxSize > 0.0 && glm::compMax(s.scale[i]) > st.maxSize)
        {
            keep[i] = 0;
            ++p->oversized;
        }
    }
    const std::vector<char> floaters = floaterMask(s, keep, st.floaters, p->floaters);
    for (size_t i = 0; i < s.size(); ++i)
        keep[i] = keep[i] && !floaters[i];
    s.filter(keep);
    if (s.size())
    {
        p->boundsMin = p->boundsMax = s.position[0];
        for (const glm::vec3& v : s.position)
        {
            p->boundsMin = glm::min(p->boundsMin, v);
            p->boundsMax = glm::max(p->boundsMax, v);
        }
    }
    p->set = std::make_shared<const SplatSet>(std::move(s));
    return p;
}

struct Slot
{
    std::shared_ptr<const Prepared> ready;
    bool loading = false;
    std::chrono::steady_clock::time_point used;
};

std::mutex gMutex;
std::map<std::string, Slot>& slots()
{
    static auto* m = new std::map<std::string, Slot>();
    return *m;
}
std::function<void()>& loadedCallback()
{
    static auto* f = new std::function<void()>();
    return *f;
}

/** Drops loaded sets no node has asked for in a minute; the caller holds gMutex. */
void evictStale(const std::string& keep)
{
    const auto now = std::chrono::steady_clock::now();
    for (auto it = slots().begin(); it != slots().end();)
    {
        if (it->first != keep && !it->second.loading && now - it->second.used > std::chrono::seconds(60))
            it = slots().erase(it);
        else
            ++it;
    }
}

Node& splatNamed(Graph& g, const std::string& name, const char* cmd)
{
    Node* n = g.find(name);
    if (!n || !n->type().isA("gaussianSplat"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a Gaussian splat");
    return *n;
}

/** The first gaussianSplat named, selected, or holding a selected child. */
Node& splatArg(const Args& a, const char* cmd)
{
    Graph& g = Graph::current();
    for (const std::string& name : a.objects())
        for (Node* n = g.find(name); n;)
        {
            if (n->type().isA("gaussianSplat"))
                return *n;
            const NodeId up = g.parent(n->id());
            n = up == scene::kNoNode ? nullptr : g.node(up);
        }
    throw CommandError(std::string(cmd) + ": name a Gaussian splat or select one");
}

std::shared_ptr<const Prepared> loaded(const Node& n, const char* cmd)
{
    std::shared_ptr<const Prepared> p = splatsOf(n);
    if (!p || !p->set)
        throw CommandError(std::string(cmd) + ": " + (p ? p->error : "the splat file can't be read: " + n.as<std::string>(GaussianSplat::kFile)));
    return p;
}

std::string nodeName(std::string wanted)
{
    for (char& c : wanted)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
            c = '_';
    if (wanted.empty() || std::isdigit(static_cast<unsigned char>(wanted[0])))
        wanted = "Splat_" + wanted;
    return wanted;
}

glm::dvec3 upAxis()
{
    return scene::georef::sceneZUp() ? glm::dvec3(0, 0, 1) : glm::dvec3(0, 1, 0);
}

/** The rotation taking unit vector a onto b. */
glm::dmat4 rotationBetween(const glm::dvec3& a, const glm::dvec3& b)
{
    const glm::dvec3 axis = glm::cross(a, b);
    const double s = glm::length(axis), c = glm::dot(a, b);
    if (s < 1e-9)
    {
        if (c > 0.0)
            return glm::dmat4(1.0);
        const glm::dvec3 other = std::abs(a.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0);
        return glm::rotate(glm::dmat4(1.0), glm::pi<double>(), glm::normalize(glm::cross(a, other)));
    }
    return glm::rotate(glm::dmat4(1.0), std::atan2(s, c), axis / s);
}

struct LevelResult
{
    glm::dmat4 correction{1.0};
    double tilt = 0.0;  // degrees the up axis moved
    double turn = 0.0;  // degrees turned about up to square the walls
    double floor = 0.0; // cm the floor moved
    size_t support = 0;
};

/**
 * Levels a capture: the dominant direction of its flat splats' normals near the current up becomes up (floors, ceilings
 * and roads), walls turn square to the axes, the lowest well-supported floor goes to 0 and the middle to the origin.
 */
LevelResult levelOf(const WorldSplats& w, bool square, bool floor, bool center)
{
    LILA_ZONE();
    const glm::dvec3 up = upAxis();
    LevelResult r;
    std::vector<size_t> flat;
    for (size_t i = 0; i < w.position.size(); ++i)
        if (w.flatness[i] < 0.35f && w.opacity[i] > 0.4f)
            flat.push_back(i);
    if (flat.size() < 100)
        throw CommandError("splatLevel: too few flat splats to find the floor (" + std::to_string(flat.size()) + ")");
    glm::dvec3 u = up;
    for (double angle : {35.0, 25.0, 15.0, 10.0, 8.0, 8.0})
    {
        const double cosA = std::cos(glm::radians(angle));
        glm::dvec3 sum(0.0);
        size_t support = 0;
        for (size_t i : flat)
        {
            const glm::dvec3 n(w.normal[i]);
            const double d = glm::dot(n, u);
            if (std::abs(d) < cosA)
                continue;
            sum += (d < 0.0 ? -1.0 : 1.0) * n * double(w.opacity[i]);
            ++support;
        }
        if (support < 50 || glm::length(sum) < 1e-9)
            throw CommandError("splatLevel: no floor or ceiling within 35 degrees of up. Turn the splat roughly upright first");
        u = glm::normalize(sum);
        r.support = support;
    }
    if (glm::dot(u, up) < 0.0)
        u = -u;
    r.tilt = glm::degrees(std::acos(std::clamp(glm::dot(u, up), -1.0, 1.0)));
    glm::dmat4 m = rotationBetween(u, up);
    if (square)
    {
        // Wall normals' angle about up, four-fold, so walls at right angles agree.
        const glm::dvec3 ax = scene::georef::sceneZUp() ? glm::dvec3(1, 0, 0) : glm::dvec3(1, 0, 0);
        const glm::dvec3 ay = glm::cross(up, ax);
        double c = 0.0, s = 0.0;
        for (size_t i : flat)
        {
            const glm::dvec3 n = glm::dmat3(m) * glm::dvec3(w.normal[i]);
            if (std::abs(glm::dot(n, up)) > 0.2)
                continue;
            const double a = std::atan2(glm::dot(n, ay), glm::dot(n, ax));
            c += std::cos(4.0 * a) * w.opacity[i];
            s += std::sin(4.0 * a) * w.opacity[i];
        }
        if (std::hypot(c, s) > 1e-6)
        {
            const double turn = -std::atan2(s, c) / 4.0;
            r.turn = glm::degrees(turn);
            m = glm::rotate(glm::dmat4(1.0), turn, up) * m;
        }
    }
    glm::dvec3 shift(0.0);
    if (floor || center)
    {
        // Heights of upward-facing flat splats, in 2 cm bins.
        std::map<int64_t, double> bins, heightSums;
        std::vector<double> xs, zs;
        for (size_t i : flat)
        {
            const glm::dvec3 n = glm::dmat3(m) * glm::dvec3(w.normal[i]);
            const glm::dvec3 p = glm::dvec3(m * glm::dvec4(w.position[i], 1.0));
            if (std::abs(glm::dot(n, up)) > 0.9)
            {
                const double h = glm::dot(p, up);
                const int64_t bin = int64_t(std::floor(h / 2.0));
                bins[bin] += w.opacity[i];
                heightSums[bin] += h * w.opacity[i];
            }
            xs.push_back(p.x);
            zs.push_back(scene::georef::sceneZUp() ? p.y : p.z);
        }
        if (floor && !bins.empty())
        {
            // Smoothed over 10 cm; the lowest peak with at least 30% of the strongest's weight.
            std::vector<std::pair<int64_t, double>> h(bins.begin(), bins.end());
            std::vector<double> smooth(h.size(), 0.0);
            for (size_t i = 0; i < h.size(); ++i)
                for (size_t j = i >= 2 ? i - 2 : 0; j < h.size() && h[j].first <= h[i].first + 2; ++j)
                    if (h[j].first >= h[i].first - 2)
                        smooth[i] += h[j].second;
            const double best = *std::max_element(smooth.begin(), smooth.end());
            for (size_t i = 0; i < h.size(); ++i)
            {
                const bool peak = (i == 0 || smooth[i] >= smooth[i - 1]) && (i + 1 == h.size() || smooth[i] >= smooth[i + 1]);
                if (peak && smooth[i] >= 0.3 * best)
                {
                    // The weighted mean height of the splats within 6 cm of the peak: the smoothing only found it.
                    double weight = 0.0, sum = 0.0;
                    for (int64_t k = h[i].first - 3; k <= h[i].first + 3; ++k)
                        if (auto it = bins.find(k); it != bins.end())
                        {
                            weight += it->second;
                            sum += heightSums[k];
                        }
                    r.floor = -(weight > 0.0 ? sum / weight : (double(h[i].first) + 0.5) * 2.0);
                    shift += up * r.floor;
                    break;
                }
            }
        }
        if (center && !xs.empty())
        {
            auto median = [](std::vector<double>& v) {
                std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
                return v[v.size() / 2];
            };
            const double mx = median(xs), mz = median(zs);
            shift += scene::georef::sceneZUp() ? glm::dvec3(-mx, -mz, 0.0) : glm::dvec3(-mx, 0.0, -mz);
        }
    }
    r.correction = glm::translate(glm::dmat4(1.0), shift) * m;
    return r;
}

json importSplat(const Args& a)
{
    LILA_ZONE();
    if (a.positional.empty() || !a.positional[0].is_string())
        throw CommandError("importGaussianSplat: path required");
    const fs::path path = paths::fromUtf8(a.positional[0].get<std::string>());
    if (!fs::exists(path))
        throw CommandError("importGaussianSplat: no file " + path.string());
    if (!readable(path))
        throw CommandError("importGaussianSplat: " + path.filename().string() + " is not a Gaussian splat file (.ply with splat properties, .sog, .spz, .splat)");

    Graph& g = Graph::current();
    Node* n = nullptr;
    {
        Graph::Batch batch(g);
        std::string stem = path.stem().string();
        // SuperSplat's compressed .ply is <name>.compressed.ply.
        if (stem.ends_with(".compressed"))
            stem.resize(stem.size() - 11);
        const std::string wanted = nodeName(a.has("name") ? a.get<std::string>("name") : stem);
        n = g.createNode(*scene::types::find("gaussianSplat"), Graph::validName(wanted) ? wanted : "Splat", scene::kNoNode, true);
        g.setValue({n->id(), GaussianSplat::kFile, -1}, paths::storedPath(path));
        g.setValue({n->id(), GaussianSplat::kUnitScale, -1}, a.get<double>("unitScale", 100.0));
        g.setValue({n->id(), GaussianSplat::kShDegree, -1}, a.get<int64_t>("shDegree", 3));
    }
    std::shared_ptr<const Prepared> p;
    {
        progress::Scope scope("Reading " + path.filename().string(), 1.0);
        progress::runOnWorker([&] { p = splatsOf(*n); });
    }
    if (!p || !p->set)
    {
        const std::string err = p ? p->error : "unreadable";
        g.deleteNode(n->id());
        throw CommandError("importGaussianSplat: " + err);
    }
    // The file's axes into the scene's.
    std::string frame = a.get<std::string>("frame", "auto");
    Frame f = p->set->frame;
    if (frame == "yDown")
        f = Frame::YDown;
    else if (frame == "yUp")
        f = Frame::YUp;
    else if (frame == "zUp")
        f = Frame::ZUp;
    {
        Graph::Batch batch(g);
        scene::repeat::setWorldMatrix(g, n->id(), frameToScene(f, scene::georef::sceneZUp()));
        g.select({n->id()});
    }
    json out = {{"node", n->path()},
                {"format", p->set->format},
                {"splats", p->set->size()},
                {"read", p->read},
                {"dropped", {{"faint", p->faint}, {"oversized", p->oversized}, {"floaters", p->floaters}}},
                {"shDegree", p->set->shDegree}};
    if (a.get<bool>("level", true))
    {
        try
        {
            out["level"] = ops::execute("splatLevel", {{"args", {n->path()}}});
        }
        catch (const CommandError& e)
        {
            log::warn("importGaussianSplat: not levelled: {}", e.what());
            out["level"] = e.what();
        }
    }
    return out;
}
} // namespace

std::shared_ptr<const Prepared> splatsOf(const Node& n)
{
    const Settings st = settingsOf(n);
    if (st.file.empty())
        return nullptr;
    const std::string key = st.key();
    {
        std::scoped_lock lock(gMutex);
        Slot& s = slots()[key];
        s.used = std::chrono::steady_clock::now();
        if (s.ready)
            return s.ready;
    }
    std::shared_ptr<const Prepared> p = prepare(st);
    if (!p->set)
        log::warn("Gaussian splat {}: {}", n.path(), p->error);
    std::scoped_lock lock(gMutex);
    Slot& s = slots()[key];
    s.ready = p;
    s.loading = false;
    evictStale(key);
    return p;
}

std::shared_ptr<const Prepared> splatsIfReady(const Node& n)
{
    const Settings st = settingsOf(n);
    if (st.file.empty())
        return nullptr;
    const std::string key = st.key();
    std::scoped_lock lock(gMutex);
    Slot& s = slots()[key];
    s.used = std::chrono::steady_clock::now();
    if (s.ready)
        return s.ready->set ? s.ready : nullptr;
    if (!s.loading)
    {
        s.loading = true;
        const std::string path = n.path();
        std::thread([st, key, path] {
            std::shared_ptr<const Prepared> p = prepare(st);
            if (!p->set)
                log::warn("Gaussian splat {}: {}", path, p->error);
            std::function<void()> done;
            {
                std::scoped_lock lock(gMutex);
                Slot& s = slots()[key];
                s.ready = p;
                s.loading = false;
                evictStale(key);
                done = loadedCallback();
            }
            if (done)
                done();
        }).detach();
    }
    return nullptr;
}

void setLoadedCallback(std::function<void()> onLoaded)
{
    std::scoped_lock lock(gMutex);
    loadedCallback() = std::move(onLoaded);
}

std::string loadError(const Node& n)
{
    const Settings st = settingsOf(n);
    std::scoped_lock lock(gMutex);
    auto it = slots().find(st.key());
    return it != slots().end() && it->second.ready ? it->second.ready->error : std::string();
}

std::vector<glm::dmat4> clipBoxes(Graph& g, const Node& n)
{
    std::vector<glm::dmat4> out;
    std::istringstream in(n.as<std::string>(GaussianSplat::kClipBoxes));
    for (std::string name; in >> name;)
        if (const Node* b = g.find(name); b && b->type().isA("pointCloudClip") && b->as<bool>(Transform::kCount))
            out.push_back(glm::inverse(b->as<glm::dmat4>(Transform::kWorldMatrix)));
    return out;
}

bool keptByClips(const std::vector<glm::dmat4>& boxes, int64_t mode, const glm::dvec3& world)
{
    if (boxes.empty() || mode == GaussianSplat::ClipOff)
        return true;
    bool inside = false;
    for (const glm::dmat4& b : boxes)
    {
        const glm::dvec3 q(b * glm::dvec4(world, 1.0));
        inside = inside || (std::abs(q.x) <= 0.5 && std::abs(q.y) <= 0.5 && std::abs(q.z) <= 0.5);
    }
    return inside == (mode == GaussianSplat::ClipInside);
}

glm::dmat4 frameToScene(Frame frame, bool sceneZUp)
{
    // Into Y up first: Y down turns half a turn about X.
    glm::dmat4 toYUp(1.0);
    if (frame == Frame::YDown)
        toYUp = glm::rotate(glm::dmat4(1.0), glm::pi<double>(), glm::dvec3(1, 0, 0));
    else if (frame == Frame::ZUp)
        toYUp = glm::rotate(glm::dmat4(1.0), -glm::half_pi<double>(), glm::dvec3(1, 0, 0));
    if (!sceneZUp)
        return toYUp;
    return glm::rotate(glm::dmat4(1.0), glm::half_pi<double>(), glm::dvec3(1, 0, 0)) * toYUp;
}

WorldSplats worldSplats(Graph& g, const Node& n, bool clip)
{
    LILA_ZONE();
    std::shared_ptr<const Prepared> p = loaded(n, "splat");
    g.evaluate();
    const SplatSet& s = *p->set;
    const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
    const glm::mat3 a(world);
    const glm::mat3 normalMat = glm::transpose(glm::inverse(a));
    const std::vector<glm::dmat4> boxes = clip ? clipBoxes(g, n) : std::vector<glm::dmat4>();
    const int64_t mode = n.as<int64_t>(GaussianSplat::kClipMode);
    std::vector<char> keep(s.size(), 1);
    std::vector<glm::dvec3> pos(s.size());
    tbb::parallel_for(size_t(0), s.size(), [&](size_t i) {
        pos[i] = glm::dvec3(world * glm::dvec4(glm::dvec3(s.position[i]), 1.0));
        keep[i] = keptByClips(boxes, mode, pos[i]);
    });
    WorldSplats w;
    const size_t count = size_t(std::count(keep.begin(), keep.end(), char(1)));
    w.position.reserve(count);
    w.covariance.resize(count);
    w.color.resize(count);
    w.opacity.resize(count);
    w.normal.resize(count);
    w.flatness.resize(count);
    w.size.resize(count);
    std::vector<size_t> index;
    index.reserve(count);
    for (size_t i = 0; i < s.size(); ++i)
        if (keep[i])
        {
            index.push_back(i);
            w.position.push_back(pos[i]);
        }
    tbb::parallel_for(size_t(0), count, [&](size_t k) {
        const size_t i = index[k];
        const glm::mat3 r = glm::mat3_cast(s.rotation[i]);
        const glm::vec3 sc = s.scale[i];
        const glm::mat3 m = a * glm::mat3(r[0] * sc.x, r[1] * sc.y, r[2] * sc.z);
        const glm::mat3 c = m * glm::transpose(m);
        w.covariance[k] = {c[0][0], c[0][1], c[0][2], c[1][1], c[1][2], c[2][2]};
        w.color[k] = s.color[i];
        w.opacity[k] = s.opacity[i];
        w.normal[k] = glm::normalize(normalMat * s.normal(i));
        glm::vec3 sorted = sc;
        std::sort(&sorted.x, &sorted.x + 3);
        // World sizes follow the transform's scale; flatness is a ratio and doesn't.
        const float worldScale = std::cbrt(std::abs(glm::determinant(a)));
        w.flatness[k] = sorted.y > 0.0f ? sorted.x / sorted.y : 1.0f;
        w.size[k] = sorted.z * worldScale;
    });
    return w;
}

void registerTypes()
{
    if (scene::types::find("gaussianSplat"))
        return;
    scene::NodeType t;
    t.name = "gaussianSplat";
    t.icon = "grain";
    t.base = scene::types::find("transform");
    t.dag = true;
    t.doc = "A Gaussian splat capture (.ply, .sog, .spz, .splat). The view draws its splats and Send to Unreal takes them with their collision.";
    t.ownAttrs = splatAttrs();
    t.create = [] { return std::make_unique<GaussianSplat>(); };
    scene::types::registerType(std::move(t));
    scene::relocate::registerNeutral("gaussianSplat");
}

void registerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "importGaussianSplat",
        .doc = "Import a Gaussian splat capture: a .ply from a trainer or capture app (3DGS or SuperSplat's compressed .ply), a .sog "
               "(SuperSplat), a .spz or a .splat. It is turned from the file's axes into the scene's and, unless level is off, levelled: the floor flat at 0, "
               "walls square to the axes and the middle at the origin. Faint splats and detached floaters are dropped (the node's "
               "minOpacity and floaters). Returns the node, its counts and the levelling.",
        .positionalDoc = "path",
        .flags = {{"name", "n", T::String, nullptr, "Node name. The file's by default."},
                  {"unitScale", "", T::Float, 100.0, "cm per file unit. Capture apps write metres.", {}, "", 1e-6},
                  {"frame", "", T::String, "auto", "The file's axes: auto (by format), yDown (COLMAP, most .ply), yUp (.spz) or zUp.",
                   {"auto", "yDown", "yUp", "zUp"}},
                  {"shDegree", "", T::Int, 3, "View-dependent colour detail to keep, 0 to 3.", {}, "", 0.0, 3.0},
                  {"level", "", T::Bool, true, "Level the capture (splatLevel) after import."}},
        .run = importSplat,
        .examples = {"importGaussianSplat(\"D:/captures/house.ply\")"},
    });
    ops::registerCommand({
        .name = "splatInfo",
        .doc = "A Gaussian splat's counts and bounds: {format, splats, read, faint, oversized, floaters, shDegree, boundsMin, boundsMax} "
               "(bounds in the node's space, cm).",
        .positionalDoc = "gaussianSplat",
        .undoable = false,
        .run = [](const Args& a) -> json {
            const Node& n = splatArg(a, "splatInfo");
            std::shared_ptr<const Prepared> p = loaded(n, "splatInfo");
            return {{"format", p->set->format},
                    {"splats", p->set->size()},
                    {"read", p->read},
                    {"faint", p->faint},
                    {"oversized", p->oversized},
                    {"floaters", p->floaters},
                    {"shDegree", p->set->shDegree},
                    {"boundsMin", {p->boundsMin.x, p->boundsMin.y, p->boundsMin.z}},
                    {"boundsMax", {p->boundsMax.x, p->boundsMax.y, p->boundsMax.z}}};
        },
    });
    ops::registerCommand({
        .name = "splatLevel",
        .doc = "Level a Gaussian splat capture from its own surfaces: the floors, ceilings and road it holds become level, its walls "
               "turn square to the axes, the lowest floor goes to height 0 and its middle to the origin. Works when the capture is "
               "already within about 35 degrees of upright (importGaussianSplat turns the file's axes first). Returns the "
               "correction: {tilt, turn, floor} in degrees and cm.",
        .positionalDoc = "gaussianSplat",
        .flags = {{"square", "", T::Bool, true, "Turn the walls square to the axes."},
                  {"floor", "", T::Bool, true, "Put the lowest floor at height 0."},
                  {"center", "", T::Bool, true, "Move the capture's middle to the origin."}},
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = splatArg(a, "splatLevel");
            const WorldSplats w = worldSplats(g, n, false);
            const LevelResult r = levelOf(w, a.get<bool>("square", true), a.get<bool>("floor", true), a.get<bool>("center", true));
            const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
            Graph::Batch batch(g);
            scene::repeat::setWorldMatrix(g, n.id(), r.correction * world);
            return {{"tilt", r.tilt}, {"turn", r.turn}, {"floor", r.floor}, {"support", r.support}};
        },
    });
    ops::registerCommand({
        .name = "splatClipBox",
        .doc = "Add a clip box to a Gaussian splat, around all of it, parented under it and selected. Shrink and move it to keep only "
               "what you want, or set the splat's clipMode to outside to cut the inside away. The view, collision and every export "
               "use it. Returns the box's name.",
        .positionalDoc = "gaussianSplat",
        .run = [](const Args& a) -> json {
            Graph& g = Graph::current();
            Node& n = splatArg(a, "splatClipBox");
            std::shared_ptr<const Prepared> p = loaded(n, "splatClipBox");
            const glm::dvec3 lo(p->boundsMin), hi(p->boundsMax);
            Graph::Batch batch(g);
            Node* box = g.createNode(*scene::types::find("pointCloudClip"), n.name() + "_clip", n.id(), true);
            g.setValue({box->id(), Transform::kTranslate, -1}, (lo + hi) * 0.5);
            g.setValue({box->id(), Transform::kScale, -1}, glm::max(hi - lo, glm::dvec3(1.0)));
            std::string list = n.as<std::string>(GaussianSplat::kClipBoxes);
            list += (list.empty() ? "" : " ") + box->path();
            g.setValue({n.id(), GaussianSplat::kClipBoxes, -1}, list);
            if (n.as<int64_t>(GaussianSplat::kClipMode) == GaussianSplat::ClipOff)
                g.setValue({n.id(), GaussianSplat::kClipMode, -1}, int64_t(GaussianSplat::ClipInside));
            g.select({box->id()});
            return box->path();
        },
    });
    ops::registerCommand({
        .name = "exportGaussianSplat",
        .doc = "Write a Gaussian splat as a standard 3DGS .ply, cleaned by its filters and cut by its clip boxes, in its file's units "
               "and axes so other splat tools read it as they read the original. Returns {path, splats}.",
        .positionalDoc = "path gaussianSplat",
        .undoable = false,
        .run = [](const Args& a) -> json {
            if (a.positional.empty() || !a.positional[0].is_string())
                throw CommandError("exportGaussianSplat: path required");
            const fs::path path = paths::fromUtf8(a.positional[0].get<std::string>());
            Graph& g = Graph::current();
            Args rest = a;
            rest.positional.erase(rest.positional.begin());
            Node& n = splatArg(rest, "exportGaussianSplat");
            std::shared_ptr<const Prepared> p = loaded(n, "exportGaussianSplat");
            g.evaluate();
            SplatSet s = *p->set;
            const std::vector<glm::dmat4> boxes = clipBoxes(g, n);
            const int64_t mode = n.as<int64_t>(GaussianSplat::kClipMode);
            const glm::dmat4 world = n.as<glm::dmat4>(Transform::kWorldMatrix);
            std::vector<char> keep(s.size(), 1);
            for (size_t i = 0; i < s.size(); ++i)
                keep[i] = keptByClips(boxes, mode, glm::dvec3(world * glm::dvec4(glm::dvec3(s.position[i]), 1.0)));
            s.filter(keep);
            const float unit = 1.0f / float(std::max(n.as<double>(GaussianSplat::kUnitScale), 1e-6));
            for (size_t i = 0; i < s.size(); ++i)
            {
                s.position[i] *= unit;
                s.scale[i] *= unit;
            }
            try
            {
                writePly(path, s);
            }
            catch (const std::exception& e)
            {
                throw CommandError(std::string("exportGaussianSplat: ") + e.what());
            }
            return {{"path", paths::toUtf8(path)}, {"splats", s.size()}};
        },
    });
    registerCollisionCommand();
}
} // namespace lila::splat
