#include "scene/Skin.h"

#include "ops/CommandOptions.h"
#include "ops/Undo.h"
#include "core/Log.h"
#include "core/PrefStore.h"
#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/Mesh.h"
#include "geo/Symmetry.h"
#include "scene/Components.h"
#include "scene/Diagnostics.h"
#include "scene/DeformerUtil.h"
#include "scene/Duplicate.h"
#include "scene/Instancing.h"
#include "scene/MeshNodes.h"
#include "scene/Rig.h"
#include "scene/RigUtil.h"
#include "scene/SkinMethods.h"
#include "scene/SkinPaint.h"
#include "scene/SkinWeightsIo.h"
#include "scene/WeightProxy.h"

#include <glm/gtc/quaternion.hpp>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <unordered_map>

namespace lila::scene
{
using namespace rigutil;
using namespace deformutil;

// ------------------------------------------------------------------------------------------------ weights data

json SkinWeights::toJson() const
{
    // Flat numeric arrays, so the binary format stores them as raw blobs.
    json j = {{"kind", kind()}, {"offsets", offsets}, {"influences", influences}, {"weights", weights}};
    if (!automatic.empty())
        j["automatic"] = automatic;
    return j;
}

DataPtr SkinWeights::fromJson(const json& j)
{
    auto w = std::make_shared<SkinWeights>();
    auto read = [&](const char* key, auto& out) {
        using V = typename std::decay_t<decltype(out)>::value_type;
        out.clear();
        if (!j.contains(key) || !j[key].is_array())
            return;
        out.reserve(j[key].size());
        for (const json& x : j[key])
            out.push_back(V(x.get<double>()));
    };
    read("offsets", w->offsets);
    read("influences", w->influences);
    read("weights", w->weights);
    read("automatic", w->automatic);
    if (w->automatic.size() != w->weights.size())
        w->automatic.clear();
    if (w->offsets.empty())
        w->offsets = {0};
    // A damaged file must not index past the entry arrays.
    size_t entries = std::min(w->influences.size(), w->weights.size());
    for (uint32_t& o : w->offsets)
        o = uint32_t(std::min<size_t>(o, entries));
    for (size_t i = 1; i < w->offsets.size(); ++i)
        w->offsets[i] = std::max(w->offsets[i], w->offsets[i - 1]);
    return w;
}

WeightTable WeightTable::from(const SkinWeights* w, size_t pointCount)
{
    LILA_ZONE();

    WeightTable t;
    t.points.resize(pointCount);
    if (!w)
        return t;
    const bool flags = w->automatic.size() == w->weights.size() && !w->automatic.empty();
    if (flags)
        t.automatic.resize(pointCount);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, std::min<size_t>(pointCount, w->pointCount()), 1024), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t p = r.begin(); p != r.end(); ++p)
        {
            t.points[p].reserve(w->offsets[p + 1] - w->offsets[p]);
            for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
            {
                t.points[p].push_back({w->influences[k], w->weights[k]});
                if (flags && w->automatic[k] && !t.isAutomatic(p, w->influences[k]))
                    t.automatic[p].push_back(w->influences[k]);
            }
        }
    });
    return t;
}

std::shared_ptr<const SkinWeights> WeightTable::pack() const
{
    auto w = std::make_shared<SkinWeights>();
    w->offsets.reserve(points.size() + 1);
    bool anyAutomatic = false;
    std::vector<uint8_t> flags;
    for (size_t p = 0; p < points.size(); ++p)
    {
        for (const Entry& e : points[p])
            if (e.second > 0.0f)
            {
                w->influences.push_back(e.first);
                w->weights.push_back(e.second);
                const bool a = isAutomatic(p, e.first);
                flags.push_back(uint8_t(a));
                anyAutomatic |= a;
            }
        w->offsets.push_back(uint32_t(w->influences.size()));
    }
    if (anyAutomatic)
        w->automatic = std::move(flags);
    return w;
}

std::shared_ptr<const SkinWeights> WeightTable::repack(const SkinWeights& prev, std::vector<uint32_t> dirty) const
{
    LILA_ZONE();

    if (prev.pointCount() != points.size() || prev.influences.size() != prev.weights.size() ||
        (!prev.automatic.empty() && prev.automatic.size() != prev.weights.size()))
        return pack();
    std::sort(dirty.begin(), dirty.end());
    dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
    while (!dirty.empty() && dirty.back() >= points.size())
        dirty.pop_back();

    auto w = std::make_shared<SkinWeights>();
    const size_t extra = dirty.size() * 8;
    w->offsets.resize(points.size() + 1);
    w->influences.reserve(prev.influences.size() + extra);
    w->weights.reserve(prev.weights.size() + extra);
    std::vector<uint8_t> flags;
    flags.reserve(prev.weights.size() + extra);
    w->offsets[0] = 0;
    auto copyRun = [&](uint32_t from, uint32_t to) {
        if (from >= to)
            return;
        const uint32_t a = prev.offsets[from], b = prev.offsets[to];
        const int64_t shift = int64_t(w->influences.size()) - int64_t(a);
        w->influences.insert(w->influences.end(), prev.influences.begin() + a, prev.influences.begin() + b);
        w->weights.insert(w->weights.end(), prev.weights.begin() + a, prev.weights.begin() + b);
        if (prev.automatic.empty())
            flags.resize(flags.size() + (b - a), 0);
        else
            flags.insert(flags.end(), prev.automatic.begin() + a, prev.automatic.begin() + b);
        for (uint32_t p = from; p < to; ++p)
            w->offsets[p + 1] = uint32_t(int64_t(prev.offsets[p + 1]) + shift);
    };
    uint32_t next = 0;
    for (uint32_t d : dirty)
    {
        copyRun(next, d);
        for (const Entry& e : points[d])
            if (e.second > 0.0f)
            {
                w->influences.push_back(e.first);
                w->weights.push_back(e.second);
                flags.push_back(uint8_t(isAutomatic(d, e.first)));
            }
        w->offsets[d + 1] = uint32_t(w->influences.size());
        next = d + 1;
    }
    copyRun(next, uint32_t(points.size()));
    if (std::find(flags.begin(), flags.end(), uint8_t(1)) != flags.end())
        w->automatic = std::move(flags);
    return w;
}

float WeightTable::get(size_t p, uint32_t influence) const
{
    for (const Entry& e : points[p])
        if (e.first == influence)
            return e.second;
    return 0.0f;
}

void WeightTable::set(size_t p, uint32_t influence, float w)
{
    auto& pt = points[p];
    for (Entry& e : pt)
        if (e.first == influence)
        {
            e.second = w;
            return;
        }
    if (w > 0.0f)
        pt.push_back({influence, w});
}

void WeightTable::normalize(size_t p, const std::vector<char>& locked)
{
    auto& pt = points[p];
    auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
    float fixed = 0.0f, free = 0.0f;
    for (const Entry& e : pt)
        (isLocked(e.first) ? fixed : free) += e.second;
    float room = std::max(0.0f, 1.0f - fixed);
    if (free <= 0.0f)
        return;
    float s = room / free;
    int movers = 0;
    for (const Entry& e : pt)
        movers += !isLocked(e.first) && e.second > 0.0f;
    // A rescale of one entry has only one place to go; a split between several is Lila's choice.
    const bool chose = movers > 1 && std::abs(s - 1.0f) > 1e-3f;
    for (Entry& e : pt)
        if (!isLocked(e.first))
        {
            e.second *= s;
            if (chose)
                markAutomatic(p, e.first);
        }
    std::erase_if(pt, [](const Entry& e) { return e.second <= 0.0f; });
}

void WeightTable::prune(size_t p, int maxInfluences, float threshold, const std::vector<char>& locked)
{
    auto& pt = points[p];
    auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
    std::erase_if(pt, [&](const Entry& e) { return e.second < threshold && !isLocked(e.first); });
    if (maxInfluences > 0 && int(pt.size()) > maxInfluences)
    {
        std::sort(pt.begin(), pt.end(), [&](const Entry& a, const Entry& b) {
            if (isLocked(a.first) != isLocked(b.first))
                return isLocked(a.first);
            return a.second > b.second;
        });
        pt.resize(size_t(maxInfluences));
    }
    if (p < automatic.size())
        std::erase_if(automatic[p], [&](uint32_t i) { return std::none_of(pt.begin(), pt.end(), [&](const Entry& e) { return e.first == i; }); });
    normalize(p, locked);
}

bool WeightTable::isAutomatic(size_t p, uint32_t influence) const
{
    return p < automatic.size() && std::find(automatic[p].begin(), automatic[p].end(), influence) != automatic[p].end();
}

void WeightTable::markAutomatic(size_t p, uint32_t influence)
{
    if (automatic.size() <= p)
        automatic.resize(std::max(points.size(), p + 1));
    if (!isAutomatic(p, influence))
        automatic[p].push_back(influence);
}

void WeightTable::markAuthored(size_t p, uint32_t influence)
{
    if (p < automatic.size())
        std::erase(automatic[p], influence);
}

void WeightTable::markPointAutomatic(size_t p)
{
    if (p < points.size())
        for (const Entry& e : points[p])
            markAutomatic(p, e.first);
}

void WeightTable::markPointAuthored(size_t p)
{
    if (p < automatic.size())
        automatic[p].clear();
}

size_t WeightTable::changedPoints(const WeightTable& other, float tolerance) const
{
    size_t changed = 0;
    for (size_t p = 0; p < std::max(points.size(), other.points.size()); ++p)
    {
        auto differs = [&](const WeightTable& a, const WeightTable& b) {
            if (p >= a.points.size())
                return false;
            for (const Entry& e : a.points[p])
                if (std::abs(e.second - b.get(p, e.first)) > tolerance)
                    return true;
            return false;
        };
        changed += differs(*this, other) || differs(other, *this);
    }
    return changed;
}

bool WeightTable::pointAutomatic(size_t p) const
{
    if (p >= automatic.size() || p >= points.size())
        return false;
    for (const Entry& e : points[p])
        if (e.second > 0.0f && isAutomatic(p, e.first))
            return true;
    return false;
}

std::vector<uint32_t> WeightTable::automaticPoints() const
{
    std::vector<uint32_t> out;
    for (size_t p = 0; p < std::min(points.size(), automatic.size()); ++p)
        if (pointAutomatic(p))
            out.push_back(uint32_t(p));
    return out;
}

// ------------------------------------------------------------------------------------------------ layers data

size_t SkinLayers::bytes() const
{
    size_t b = 0;
    for (const SkinLayer& l : layers)
    {
        b += l.mask.size() * 4 + l.name.size();
        for (const auto& pt : l.weights.points)
            b += pt.size() * 8;
    }
    return b;
}

json SkinLayers::toJson() const
{
    json arr = json::array();
    for (const SkinLayer& l : layers)
        arr.push_back({{"name", l.name}, {"enabled", l.enabled}, {"opacity", l.opacity}, {"weights", l.weights.pack()->toJson()}, {"mask", l.mask}});
    return {{"kind", kind()}, {"active", active}, {"layers", arr}};
}

DataPtr SkinLayers::fromJson(const json& j)
{
    auto out = std::make_shared<SkinLayers>();
    out->active = j.value("active", 0);
    if (j.contains("layers") && j["layers"].is_array())
        for (const json& lj : j["layers"])
        {
            SkinLayer l;
            l.name = lj.value("name", std::string("Layer"));
            l.enabled = lj.value("enabled", true);
            l.opacity = lj.value("opacity", 1.0f);
            if (lj.contains("mask") && lj["mask"].is_array())
                for (const json& m : lj["mask"])
                    l.mask.push_back(m.get<float>());
            if (lj.contains("weights"))
            {
                auto w = std::static_pointer_cast<const SkinWeights>(SkinWeights::fromJson(lj["weights"]));
                l.weights = WeightTable::from(w.get(), w->pointCount());
            }
            out->layers.push_back(std::move(l));
        }
    out->active = std::clamp(out->active, 0, std::max(0, int(out->layers.size()) - 1));
    return out;
}

// ------------------------------------------------------------------------------------------------ nodes

void SkinInfluenceNode::compute(const EvalContext&)
{
    auto link = std::make_shared<InfluenceLink>();
    link->prev = as<DataPtr>(kPrevious);
    link->index = uint32_t(std::max<int64_t>(0, as<int64_t>(kIndex)));
    link->matrix = as<glm::dmat4>(kMatrix) * as<glm::dmat4>(kBindPreMatrix);
    setOutput(kLink, DataPtr(std::move(link)));
}

namespace
{
struct DualQuat
{
    glm::dquat real{1, 0, 0, 0};
    glm::dquat dual{0, 0, 0, 0};
};

DualQuat toDualQuat(const glm::dmat4& m)
{
    DualQuat d;
    d.real = glm::normalize(glm::quat_cast(orthonormal(glm::dmat3(m))));
    glm::dvec3 t(m[3]);
    d.dual = glm::dquat(0.0, t.x, t.y, t.z) * d.real * 0.5;
    return d;
}
} // namespace

void SkinClusterNode::compute(const EvalContext&)
{
    LILA_ZONE();

    const MeshPtr& in = as<MeshPtr>(kInMesh);
    const auto* w = dynamic_cast<const SkinWeights*>(as<DataPtr>(kWeights).get());
    double envelope = as<double>(kEnvelope);
    if (!in || !as<bool>(kEnabled) || !w || envelope <= 0.0)
    {
        setOutput(kOutMesh, in);
        return;
    }

    glm::dmat4 geom = as<glm::dmat4>(kGeomMatrix);
    glm::dmat4 geomInv = glm::inverse(geom);
    std::vector<glm::dmat4> palette;
    std::vector<char> have;
    for (DataPtr d = as<DataPtr>(kInfluences); d;)
    {
        const auto* link = dynamic_cast<const InfluenceLink*>(d.get());
        if (!link)
            break;
        if (link->index >= palette.size())
        {
            palette.resize(link->index + 1, glm::dmat4(1.0));
            have.resize(link->index + 1, 0);
        }
        palette[link->index] = geomInv * link->matrix * geom;
        have[link->index] = 1;
        d = link->prev;
    }
    if (int64_t method = as<int64_t>(kSkinningMethod); method == kCentresOfRotation || method == kDirectDeltaMush)
    {
        setOutput(kOutMesh, skin::skinWithMethod(*this, *in, *w, palette, envelope));
        return;
    }
    bool dq = as<int64_t>(kSkinningMethod) == kDualQuaternion;
    std::vector<DualQuat> dqs;
    if (dq)
        for (const glm::dmat4& m : palette)
            dqs.push_back(toDualQuat(m));
    bool normalize = as<bool>(kNormalizeWeights);

    // Reuse the output from two computes ago when nothing holds it: only points and normals differ from the input.
    std::shared_ptr<geo::Mesh> out;
    if (olderOut && olderOut.use_count() == 1 && outSource.lock() == in)
        out = std::make_shared<geo::Mesh>(std::move(*olderOut));
    else
        out = std::make_shared<geo::Mesh>(*in, geo::Mesh::Share{});
    if (outSource.lock() != in)
        lastOut.reset();
    olderOut = std::move(lastOut);
    lastOut = out;
    outSource = in;
    size_t n = std::min<size_t>(in->pointCapacity(), w->pointCount());
    auto normals = out->cornerAttrs().get<glm::vec3>(geo::attr::kNormal);
    const auto restNormals = in->cornerAttrs().get<glm::vec3>(geo::attr::kNormal);
    std::vector<glm::dmat3> pointRot(normals.empty() ? 0 : n, glm::dmat3(1.0));

    tbb::parallel_for(tbb::blocked_range<size_t>(0, n, 512), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t p = r.begin(); p != r.end(); ++p)
        {
            if (!in->pointValid(geo::Index(p)))
                continue;
            glm::dvec3 rest = in->position(geo::Index(p));
            out->setPosition(geo::Index(p), rest);
            double total = 0.0;
            glm::dvec3 moved;
            glm::dmat3 rot(1.0);
            if (dq)
            {
                DualQuat sum{{0, 0, 0, 0}, {0, 0, 0, 0}};
                glm::dquat pivot{0, 0, 0, 0};
                for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
                {
                    uint32_t i = w->influences[k];
                    if (i >= have.size() || !have[i])
                        continue;
                    double wt = w->weights[k];
                    // Blend in one hemisphere, or opposite quaternions cancel out.
                    if (total == 0.0)
                        pivot = dqs[i].real;
                    double s = glm::dot(pivot, dqs[i].real) < 0.0 ? -wt : wt;
                    sum.real += dqs[i].real * s;
                    sum.dual += dqs[i].dual * s;
                    total += wt;
                }
                if (total <= 0.0)
                    continue;
                if (!normalize && total < 1.0)
                {
                    sum.real += glm::dquat(1, 0, 0, 0) * (1.0 - total);
                    total = 1.0;
                }
                double len = glm::length(sum.real);
                if (len < 1e-12)
                    continue;
                glm::dquat q = sum.real / len;
                glm::dquat d = sum.dual / len;
                glm::dquat t = d * glm::conjugate(q) * 2.0;
                moved = q * rest + glm::dvec3(t.x, t.y, t.z);
                rot = glm::mat3_cast(q);
            }
            else
            {
                glm::dmat4 m(0.0);
                for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
                {
                    uint32_t i = w->influences[k];
                    if (i >= have.size() || !have[i])
                        continue;
                    double wt = w->weights[k];
                    m += palette[i] * wt;
                    total += wt;
                }
                if (total <= 0.0)
                    continue;
                if (normalize)
                    m = m * (1.0 / total);
                else if (total < 1.0)
                    m += glm::dmat4(1.0) * (1.0 - total);
                moved = glm::dvec3(m * glm::dvec4(rest, 1.0));
                rot = glm::dmat3(m);
            }
            out->setPosition(geo::Index(p), glm::mix(rest, moved, envelope));
            if (!pointRot.empty())
                pointRot[p] = glm::dmat3(1.0) + (rot - glm::dmat3(1.0)) * envelope;
        }
    });

    if (!normals.empty())
    {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, normals.size(), 1024), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t c = r.begin(); c != r.end(); ++c)
            {
                if (!out->cornerValid(geo::Index(c)))
                    continue;
                normals[c] = restNormals[c];
                geo::Index p = out->cornerPoint(geo::Index(c));
                if (p >= pointRot.size())
                    continue;
                glm::dvec3 nn = glm::transpose(glm::inverse(pointRot[p])) * glm::dvec3(restNormals[c]);
                if (glm::length(nn) > 1e-12)
                    normals[c] = glm::vec3(glm::normalize(nn));
            }
        });
    }
    setOutput(kOutMesh, MeshPtr(std::move(out)));
}

// ------------------------------------------------------------------------------------------------ skin api

namespace skin
{
bool ctrlPaintsOneMinus() { return PrefStore::get().value<std::string>("general", kCtrlPaintPref, "zero") == "oneMinus"; }

float ctrlPaintTarget(float value) { return ctrlPaintsOneMinus() ? 1.0f - std::clamp(value, 0.0f, 1.0f) : invertedTarget(value); }

namespace
{
std::map<std::string, WeightHost, std::less<>>& hosts()
{
    static std::map<std::string, WeightHost, std::less<>> h;
    return h;
}

const WeightHost& skinHost()
{
    static const WeightHost h{.weights = SkinClusterNode::kWeights,
                              .layers = SkinClusterNode::kWeightLayers,
                              .geomMatrix = SkinClusterNode::kGeomMatrix,
                              .inMesh = SkinClusterNode::kInMesh,
                              .outMesh = SkinClusterNode::kOutMesh,
                              .maxInfluences = SkinClusterNode::kMaxInfluences};
    return h;
}
} // namespace

void registerWeightHost(const std::string& type, WeightHost host) { hosts()[type] = std::move(host); }

const WeightHost* weightHost(const Graph& g, NodeId node)
{
    const Node* n = g.node(node);
    if (!n)
        return nullptr;
    if (dynamic_cast<const SkinClusterNode*>(n))
        return &skinHost();
    const auto it = hosts().find(n->type().name);
    return it != hosts().end() ? &it->second : nullptr;
}

NodeId findPainted(Graph& g, NodeId mesh)
{
    if (const NodeId s = find(g, mesh); s != kNoNode)
        return s;
    for (NodeId id : modifiers::stack(g, mesh))
        if (weightHost(g, id))
            return id;
    return kNoNode;
}

int maxInfluencesOf(Graph& g, NodeId skin)
{
    const WeightHost* h = weightHost(g, skin);
    if (!h)
        return 4;
    return h->maxInfluences >= 0 ? int(g.node(skin)->as<int64_t>(h->maxInfluences)) : h->fixedMaxInfluences;
}

NodeId find(Graph& g, NodeId mesh)
{
    for (NodeId id : modifiers::stack(g, mesh))
        if (dynamic_cast<SkinClusterNode*>(g.node(id)))
            return id;
    return kNoNode;
}

NodeId resolve(Graph& g, const std::string& name, const char* cmd)
{
    Node* n = g.find(name);
    if (!n)
        throw CommandError(std::string(cmd) + ": no node named '" + name + "'");
    if (dynamic_cast<SkinClusterNode*>(n))
        return n->id();
    if (n->type().isA("mesh"))
        if (NodeId s = find(g, n->id()); s != kNoNode)
            return s;
    throw CommandError(std::string(cmd) + ": " + name + " has no skinCluster");
}

std::vector<json> forEachSkinned(const Args& a, const char* cmd, bool byPoints, const std::function<json(const Args&)>& body)
{
    Graph& g = graph();
    std::vector<std::pair<std::string, NodeId>> targets;
    std::vector<std::string> unskinned;
    for (const std::string& name : withGroupMeshes(a.objects()))
    {
        const Node& n = nodeNamed(name, cmd);
        if (rig::isJoint(n))
            continue;
        const bool skinned = dynamic_cast<const SkinClusterNode*>(&n) || (n.type().isA("mesh") && find(g, n.id()) != kNoNode);
        if (!skinned)
        {
            unskinned.push_back(name);
            continue;
        }
        const NodeId skin = resolve(g, name, cmd);
        if (std::none_of(targets.begin(), targets.end(), [&](const auto& t) { return t.second == skin; }))
            targets.push_back({name, skin});
    }
    if (targets.empty())
    {
        if (!unskinned.empty())
            resolve(g, unskinned.back(), cmd); // throws, naming it
        throw CommandError(std::string(cmd) + ": give a skinned mesh");
    }
    for (const std::string& name : unskinned)
        log::warn("{}: {} has no skinCluster, skipped", cmd, name);
    if (byPoints && a.has("vertices"))
    {
        if (targets.size() > 1)
            throw CommandError(std::string(cmd) + ": vertices are one mesh's point ids, so give one mesh");
    }
    else if (byPoints && components::mode() != ComponentMode::Object)
    {
        auto picked = [&](const auto& t) {
            const NodeId mesh = meshOf(g, t.second);
            return mesh != kNoNode && !components::pointsOf(mesh).empty();
        };
        if (std::any_of(targets.begin(), targets.end(), picked))
            std::erase_if(targets, [&](const auto& t) { return !picked(t); });
    }
    std::vector<json> out;
    for (const auto& [name, skin] : targets)
    {
        Args one = a;
        one.positional = {name};
        out.push_back(body(one));
    }
    return out;
}

int64_t sumOf(const std::vector<json>& results)
{
    int64_t sum = 0;
    for (const json& r : results)
        sum += r.is_number_integer() ? r.get<int64_t>() : 0;
    return sum;
}

NodeId meshOf(Graph& g, NodeId skin)
{
    NodeId cur = skin;
    for (int guard = 0; guard < 256; ++guard)
    {
        Node* n = g.node(cur);
        int out = n->type().attrIndex("outMesh");
        if (out < 0)
            return kNoNode;
        auto dsts = g.destinations({cur, out, -1});
        if (dsts.empty())
            return kNoNode;
        Node* d = g.node(dsts[0].node);
        if (d->type().isA("mesh"))
            return d->id();
        cur = d->id();
    }
    return kNoNode;
}

std::vector<Influence> influences(Graph& g, NodeId skin)
{
    if (const WeightHost* h = weightHost(g, skin); h && h->influences)
        return h->influences(g, skin);
    std::vector<Influence> out;
    PlugRef plug{skin, SkinClusterNode::kInfluences, -1};
    while (auto src = g.source(plug))
    {
        Node* link = g.node(src->node);
        if (!dynamic_cast<SkinInfluenceNode*>(link) || out.size() > 4096)
            break;
        Influence inf;
        inf.link = link->id();
        inf.index = uint32_t(std::max<int64_t>(0, link->as<int64_t>(SkinInfluenceNode::kIndex)));
        inf.locked = link->as<bool>(SkinInfluenceNode::kLockWeights);
        if (auto m = g.source({link->id(), SkinInfluenceNode::kMatrix, -1}))
        {
            inf.joint = m->node;
            inf.name = g.node(m->node)->name();
        }
        out.push_back(std::move(inf));
        plug = {link->id(), SkinInfluenceNode::kPrevious, -1};
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::vector<Binding> bindingsOf(Graph& g, NodeId joint)
{
    LILA_ZONE();

    const Node* n = g.node(joint);
    const int world = n ? n->type().attrIndex("worldMatrix") : -1;
    std::vector<Binding> out;
    if (world < 0)
        return out;
    for (const PlugRef& matrix : g.destinations({joint, world, -1}))
    {
        const auto* own = dynamic_cast<const SkinInfluenceNode*>(g.node(matrix.node));
        if (!own || matrix.attr != SkinInfluenceNode::kMatrix)
            continue;
        // Down the chain of influences to the skinCluster its last link feeds.
        const SkinClusterNode* cluster = nullptr;
        NodeId link = matrix.node;
        for (int guard = 0; guard < 4096 && !cluster; ++guard)
        {
            const auto next = g.destinations({link, SkinInfluenceNode::kLink, -1});
            if (next.empty())
                break;
            link = next.front().node;
            cluster = dynamic_cast<const SkinClusterNode*>(g.node(link));
        }
        if (!cluster)
            continue;
        Binding b{cluster->id(), meshOf(g, cluster->id())};
        if (const auto w = std::dynamic_pointer_cast<const SkinWeights>(cluster->as<DataPtr>(SkinClusterNode::kWeights)))
        {
            const uint32_t index = uint32_t(std::max<int64_t>(0, own->as<int64_t>(SkinInfluenceNode::kIndex)));
            for (size_t k = 0; k < w->influences.size() && !b.weighted; ++k)
                b.weighted = w->influences[k] == index && w->weights[k] > 0.0f;
        }
        out.push_back(b);
    }
    std::sort(out.begin(), out.end(), [&](const Binding& a, const Binding& b) { return g.node(a.skin)->name() < g.node(b.skin)->name(); });
    return out;
}

int64_t indexOf(const std::vector<Influence>& infs, const std::string& joint)
{
    for (const Influence& i : infs)
        if (i.name == joint || (i.joint != kNoNode && Graph::current().path(i.joint) == joint))
            return i.index;
    return -1;
}

std::vector<char> lockMask(const std::vector<Influence>& infs)
{
    std::vector<char> mask;
    for (const Influence& i : infs)
    {
        // Gaps left by removed influences count as locked: nothing may move weight into them.
        if (i.index >= mask.size())
            mask.resize(i.index + 1, 1);
        mask[i.index] = i.locked;
    }
    return mask;
}

MeshPtr inputMesh(Graph& g, NodeId skin)
{
    const WeightHost* h = weightHost(g, skin);
    return std::get<MeshPtr>(g.value({skin, h ? h->inMesh : int(SkinClusterNode::kInMesh), -1}));
}

WeightTable table(Graph& g, NodeId skin)
{
    const WeightHost* h = weightHost(g, skin);
    MeshPtr m = inputMesh(g, skin);
    const auto* w = dynamic_cast<const SkinWeights*>(std::get<DataPtr>(g.storedValue({skin, h ? h->weights : int(SkinClusterNode::kWeights), -1})).get());
    if (!w && h && h->seed)
        return h->seed(g, skin);
    return WeightTable::from(w, m ? m->pointCapacity() : (w ? w->pointCount() : 0));
}

void setWeights(Graph& g, NodeId skin, const WeightTable& t)
{
    const WeightHost* h = weightHost(g, skin);
    g.setValue({skin, h ? h->weights : int(SkinClusterNode::kWeights), -1}, DataPtr(t.pack()));
}

namespace
{
const SkinWeights* storedWeights(Graph& g, NodeId skin)
{
    const WeightHost* h = weightHost(g, skin);
    return dynamic_cast<const SkinWeights*>(std::get<DataPtr>(g.storedValue({skin, h ? h->weights : int(SkinClusterNode::kWeights), -1})).get());
}
} // namespace

WeightTable rows(Graph& g, NodeId skin, std::span<const uint32_t> points)
{
    const SkinWeights* w = storedWeights(g, skin);
    const WeightHost* h = weightHost(g, skin);
    if (!w && h && h->seed)
    {
        // Weights not stored yet: the host's seed is the whole table.
        WeightTable all = h->seed(g, skin), out;
        out.points.resize(points.size());
        for (size_t i = 0; i < points.size(); ++i)
            if (points[i] < all.points.size())
            {
                out.points[i] = all.points[points[i]];
                for (const WeightTable::Entry& e : out.points[i])
                    if (all.isAutomatic(points[i], e.first))
                        out.markAutomatic(i, e.first);
            }
        return out;
    }
    WeightTable out;
    out.points.resize(points.size());
    if (!w)
        return out;
    const bool flags = w->automatic.size() == w->weights.size() && !w->automatic.empty();
    for (size_t i = 0; i < points.size(); ++i)
        if (const uint32_t p = points[i]; p < w->pointCount())
            for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
            {
                out.points[i].push_back({w->influences[k], w->weights[k]});
                if (flags && w->automatic[k])
                    out.markAutomatic(i, w->influences[k]);
            }
    return out;
}

void setRows(Graph& g, NodeId skin, std::span<const uint32_t> points, const WeightTable& edited)
{
    const SkinWeights* w = storedWeights(g, skin);
    if (!w)
    {
        WeightTable t = table(g, skin);
        for (size_t i = 0; i < points.size(); ++i)
        {
            if (points[i] >= t.points.size())
                t.points.resize(points[i] + 1);
            t.points[points[i]] = edited.points[i];
            for (const WeightTable::Entry& e : edited.points[i])
                edited.isAutomatic(i, e.first) ? t.markAutomatic(points[i], e.first) : t.markAuthored(points[i], e.first);
        }
        setWeights(g, skin, t);
        return;
    }
    std::unordered_map<uint32_t, size_t> at;
    uint32_t count = w->pointCount();
    for (size_t i = 0; i < points.size(); ++i)
    {
        at[points[i]] = i;
        count = std::max(count, points[i] + 1);
    }
    const bool oldFlags = w->automatic.size() == w->weights.size() && !w->automatic.empty();
    auto out = std::make_shared<SkinWeights>();
    out->offsets.reserve(size_t(count) + 1);
    out->influences.reserve(w->influences.size() + points.size() * 4);
    out->weights.reserve(w->weights.size() + points.size() * 4);
    std::vector<uint8_t> flags;
    flags.reserve(out->weights.capacity());
    bool anyAutomatic = false;
    for (uint32_t p = 0; p < count; ++p)
    {
        if (auto it = at.find(p); it != at.end())
        {
            for (const WeightTable::Entry& e : edited.points[it->second])
                if (e.second > 0.0f)
                {
                    out->influences.push_back(e.first);
                    out->weights.push_back(e.second);
                    const bool a = edited.isAutomatic(it->second, e.first);
                    flags.push_back(uint8_t(a));
                    anyAutomatic |= a;
                }
        }
        else if (p < w->pointCount())
            for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
            {
                out->influences.push_back(w->influences[k]);
                out->weights.push_back(w->weights[k]);
                const bool a = oldFlags && w->automatic[k];
                flags.push_back(uint8_t(a));
                anyAutomatic |= a;
            }
        out->offsets.push_back(uint32_t(out->influences.size()));
    }
    if (anyAutomatic)
        out->automatic = std::move(flags);
    const WeightHost* h = weightHost(g, skin);
    g.setValue({skin, h ? h->weights : int(SkinClusterNode::kWeights), -1}, DataPtr(std::move(out)));
}

uint32_t addInfluence(Graph& g, NodeId skin, NodeId joint)
{
    std::vector<Influence> infs = influences(g, skin);
    uint32_t next = 0;
    for (const Influence& i : infs)
    {
        if (i.joint == joint)
            return i.index;
        next = std::max(next, i.index + 1);
    }
    g.evaluate();
    Node* link = g.createNode(*types::find("skinInfluence"), g.node(skin)->name() + "Influence", kNoNode, true);
    NodeId id = link->id();
    g.setValue({id, SkinInfluenceNode::kIndex}, int64_t(next));
    // The joint's current pose becomes its bind pose, as in Maya.
    g.setValue({id, SkinInfluenceNode::kBindPreMatrix}, glm::inverse(worldOf(*g.node(joint))));
    g.connect({joint, Transform::kWorldMatrix, -1}, {id, SkinInfluenceNode::kMatrix, -1});
    PlugRef end{skin, SkinClusterNode::kInfluences, -1};
    if (auto prev = g.source(end))
    {
        g.disconnect(end);
        g.connect(*prev, {id, SkinInfluenceNode::kPrevious, -1});
    }
    g.connect({id, SkinInfluenceNode::kLink, -1}, end);
    return next;
}
const char* outcomeName(PaintOutcome o)
{
    switch (o)
    {
    case PaintOutcome::Painted: return "painted";
    case PaintOutcome::Unchanged: return "unchanged";
    case PaintOutcome::Ambiguous: return "ambiguous";
    case PaintOutcome::NowhereToGo: return "nowhereToGo";
    case PaintOutcome::InfluenceLimit: return "influenceLimit";
    case PaintOutcome::Locked: return "locked";
    }
    return "unchanged";
}

PaintOutcome paintPoint(WeightTable& t, size_t p, PaintMode mode, bool invert, float value, float a, const std::vector<char>& locked,
                        const PaintOptions& o, bool dryRun)
{
    if (p >= t.points.size() || mode == PaintMode::Smooth)
        return PaintOutcome::Unchanged;
    auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
    // The painted joint may be locked: a lock only stops other joints' painting from moving its weight.
    const uint32_t inf = o.influence;
    int64_t chosen = o.receiver >= 0 && uint32_t(o.receiver) != inf ? o.receiver : -1;
    // With one unlocked joint besides the painted one on the whole skin, that joint is the receiver even where it has no weight yet.
    if (chosen < 0)
    {
        int64_t only = -1;
        int unlocked = 0;
        for (uint32_t i = 0; i < locked.size(); ++i)
            if (!locked[i] && i != inf)
            {
                only = i;
                ++unlocked;
            }
        if (unlocked == 1)
            chosen = only;
    }
    const bool hasReceiver = chosen >= 0;
    const auto receiver = uint32_t(std::max<int64_t>(0, chosen));
    if (hasReceiver && isLocked(receiver))
        return PaintOutcome::Locked;

    auto& pt = t.points[p];
    int present = 0;
    std::vector<uint32_t> partners;
    for (auto& [i, w] : pt)
    {
        if (w <= 0.0f)
            continue;
        ++present;
        if (!isLocked(i) && i != inf && !hasReceiver)
            partners.push_back(i);
    }
    if (hasReceiver)
        partners = {receiver};
    const float old = t.get(p, inf);
    float want = old;
    switch (mode)
    {
    case PaintMode::Add: want = invert ? old - value * a : old + value * a; break;
    case PaintMode::Replace: want = old + ((invert ? invertedTarget(value) : value) - old) * a; break;
    case PaintMode::Scale: want = old * (1.0f - a * (1.0f - value)); break;
    case PaintMode::Smooth: break;
    }
    if (std::abs(want - old) < 1e-7f)
        return PaintOutcome::Unchanged;

    // An unweighted point can only become this influence's, whole.
    if (present == 0)
    {
        if (want <= 0.0f)
            return PaintOutcome::Unchanged;
        if (!dryRun)
        {
            t.set(p, inf, 1.0f);
            t.markAuthored(p, inf);
        }
        return PaintOutcome::Painted;
    }

    float partnerSum = 0.0f;
    for (uint32_t i : partners)
        partnerSum += t.get(p, i);
    if (!hasReceiver && partners.empty())
        return want < old ? PaintOutcome::NowhereToGo : PaintOutcome::Unchanged;
    if (hasReceiver && want > old && partnerSum <= 0.0f)
        return PaintOutcome::NowhereToGo;
    if (!hasReceiver && partners.size() > 1 && o.strict)
        return PaintOutcome::Ambiguous;

    const float next = std::clamp(want, 0.0f, old + partnerSum);
    const float delta = next - old;
    if (std::abs(delta) < 1e-7f)
        return want < old ? PaintOutcome::NowhereToGo : PaintOutcome::Unchanged;

    // Slots: the painted influence may arrive or leave, and so may the one joint it trades weight with.
    int slots = present + (old <= 0.0f && next > 0.0f) - (old > 0.0f && next <= 0.0f);
    if (partners.size() == 1)
    {
        const float rw = t.get(p, partners[0]), rNext = rw - delta;
        slots += (rw <= 0.0f && rNext > 1e-6f) - (rw > 0.0f && rNext <= 1e-6f);
    }
    if (o.maxInfluences > 0 && slots > o.maxInfluences && (o.strict || hasReceiver))
        return PaintOutcome::InfluenceLimit;
    if (dryRun)
        return PaintOutcome::Painted;

    t.set(p, inf, next);
    t.markAuthored(p, inf);
    if (partners.size() == 1)
    {
        const float pw = t.get(p, partners[0]);
        t.set(p, partners[0], std::max(0.0f, pw - delta));
        t.markAuthored(p, partners[0]);
    }
    else if (partnerSum > 0.0f)
    {
        const float scale = std::max(0.0f, partnerSum - delta) / partnerSum;
        for (uint32_t i : partners)
        {
            t.set(p, i, t.get(p, i) * scale);
            t.markAutomatic(p, i);
        }
    }
    std::vector<char> keep = locked;
    keep.resize(std::max<size_t>(keep.size(), size_t(std::max(inf, receiver)) + 1), 0);
    keep[inf] = 1;
    if (hasReceiver)
        keep[receiver] = 1;
    t.prune(p, o.maxInfluences, 1e-4f, keep);
    return PaintOutcome::Painted;
}

namespace
{
/** Each listed point's edge neighbours on the rest mesh, weighted by inverse length so density doesn't bias a relax. */
std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, float>>> edgeWeights(const geo::Mesh& m, const std::vector<std::pair<uint32_t, float>>& pts)
{
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, float>>> out;
    out.reserve(pts.size());
    const double floor = std::max(1e-9, glm::length(m.bounds().size()) * 1e-6);
    for (auto [p, a] : pts)
    {
        if (p >= m.pointCapacity() || !m.pointValid(p) || out.contains(p))
            continue;
        auto& n = out[p];
        m.forEachPointEdge(p, [&](geo::Index e) {
            geo::Index q = m.edgeOtherPoint(e, p);
            n.push_back({q, float(1.0 / std::max(glm::length(m.position(q) - m.position(p)), floor))});
        });
    }
    return out;
}
} // namespace

void relaxPoints(const geo::Mesh& rest, WeightTable& t, const std::vector<std::pair<uint32_t, float>>& pts, const std::vector<char>& locked, int maxInf,
                 int iterations, const std::vector<char>* fixed)
{
    LILA_ZONE();

    auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
    auto nbrs = edgeWeights(rest, pts);
    std::vector<std::pair<uint32_t, float>> live;
    for (auto [p, a] : pts)
        if (p < t.points.size() && a > 0.0f && nbrs.contains(p) && !(fixed && p < fixed->size() && (*fixed)[p]))
            live.push_back({p, std::min(1.0f, a)});
    std::vector<std::vector<WeightTable::Entry>> result(live.size());
    for (int it = 0; it < std::max(1, iterations); ++it)
    {
        tbb::parallel_for(size_t(0), live.size(), [&](size_t k) {
            auto [p, a] = live[k];
            std::unordered_map<uint32_t, float> acc;
            float total = 0.0f;
            for (auto [q, c] : nbrs.at(p))
            {
                if (q >= t.points.size())
                    continue;
                for (auto& [i, w] : t.points[q])
                    acc[i] += w * c;
                total += c;
            }
            std::unordered_map<uint32_t, float> blended;
            float lockedSum = 0.0f;
            for (auto& [i, w] : t.points[p])
            {
                if (isLocked(i))
                    lockedSum += w;
                blended[i] += isLocked(i) ? w : w * (1.0f - a);
            }
            if (total > 0.0f)
                for (auto& [i, w] : acc)
                    if (!isLocked(i))
                        blended[i] += w / total * a;
            float free = 0.0f;
            for (auto& [i, w] : blended)
                if (!isLocked(i))
                    free += w;
            const float s = free > 0.0f ? std::max(0.0f, 1.0f - lockedSum) / free : 0.0f;
            auto& out = result[k];
            out.clear();
            for (auto& [i, w] : blended)
                if (float v = isLocked(i) ? w : w * s; v > 0.0f)
                    out.push_back({i, v});
            std::sort(out.begin(), out.end());
        });
        for (size_t k = 0; k < live.size(); ++k)
        {
            const uint32_t p = live[k].first;
            t.points[p] = result[k];
            t.prune(p, maxInf, 1e-4f, locked);
            t.markPointAuthored(p);
        }
    }
}

std::vector<glm::dmat4> objectMatrices(Graph& g, NodeId skin)
{
    g.evaluate();
    const glm::dmat4 geom = g.node(skin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix), inv = glm::inverse(geom);
    std::vector<glm::dmat4> out;
    for (const Influence& i : influences(g, skin))
    {
        const Node* link = g.node(i.link);
        if (!link)
            continue;
        if (out.size() <= i.index)
            out.resize(i.index + 1, glm::dmat4(1.0));
        out[i.index] = inv * link->as<glm::dmat4>(SkinInfluenceNode::kMatrix) * link->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix) * geom;
    }
    return out;
}

std::shared_ptr<const SkinLayers> layers(Graph& g, NodeId skin)
{
    const WeightHost* h = weightHost(g, skin);
    if (!h || h->layers < 0)
        return nullptr;
    auto l = std::dynamic_pointer_cast<const SkinLayers>(std::get<DataPtr>(g.storedValue({skin, h->layers, -1})));
    return l && !l->layers.empty() ? l : nullptr;
}

void setLayers(Graph& g, NodeId skin, std::shared_ptr<const SkinLayers> l)
{
    const WeightHost* h = weightHost(g, skin);
    if (!h || h->layers < 0)
        throw CommandError(g.node(skin)->name() + " has no weight layers");
    g.setValue({skin, h->layers, -1}, DataPtr(std::move(l)));
}

namespace
{
/** One layer's point standing in for what the layer stores, while a stroke paints it. */
struct PointOverride
{
    int layer = -1;
    const std::vector<WeightTable::Entry>* entries = nullptr;
    const std::vector<uint32_t>* automatic = nullptr;
    float mask = 0.0f;
};

void compositeAt(const SkinLayers& l, int upTo, size_t p, WeightTable& out, int maxInf, const PointOverride& ov)
{
    if (l.layers.empty() || p >= out.points.size())
        return;
    static const std::vector<WeightTable::Entry> kNoEntries;
    static const std::vector<uint32_t> kNoIds;
    auto entriesOf = [&](int k) -> const std::vector<WeightTable::Entry>& {
        if (k == ov.layer)
            return *ov.entries;
        const WeightTable& t = l.layers[size_t(k)].weights;
        return p < t.points.size() ? t.points[p] : kNoEntries;
    };
    auto autosOf = [&](int k) -> const std::vector<uint32_t>& {
        if (k == ov.layer)
            return ov.automatic ? *ov.automatic : kNoIds;
        const WeightTable& t = l.layers[size_t(k)].weights;
        return p < t.automatic.size() ? t.automatic[p] : kNoIds;
    };
    std::vector<WeightTable::Entry> acc = entriesOf(0);
    std::vector<uint32_t> autos = autosOf(0);
    bool blended = false;
    for (int k = 1; k < std::min(upTo, int(l.layers.size())); ++k)
    {
        const SkinLayer& layer = l.layers[size_t(k)];
        const float mask = k == ov.layer ? ov.mask : p < layer.mask.size() ? layer.mask[p] : 0.0f;
        const float a = layer.enabled ? layer.opacity * mask : 0.0f;
        if (a <= 0.0f)
            continue;
        const auto& top = entriesOf(k);
        const auto& topAuto = autosOf(k);
        if (a >= 1.0f)
        {
            acc = top;
            autos = topAuto;
            continue;
        }
        std::unordered_map<uint32_t, float> m;
        for (auto& [i, w] : acc)
            m[i] += w * (1.0f - a);
        for (auto& [i, w] : top)
            m[i] += w * a;
        acc.assign(m.begin(), m.end());
        std::sort(acc.begin(), acc.end());
        blended = true;
        for (uint32_t i : topAuto)
            if (std::find(autos.begin(), autos.end(), i) == autos.end())
                autos.push_back(i);
    }
    out.points[p] = std::move(acc);
    out.markPointAuthored(p);
    for (uint32_t i : autos)
        out.markAutomatic(p, i);
    // Only a blend can need pruning; a point a layer covers fully or not at all keeps its weights bit for bit.
    if (blended)
        out.prune(p, maxInf, 0.0f, {});
}
} // namespace

void compositePoint(const SkinLayers& l, int upTo, size_t p, WeightTable& out, int maxInf) { compositeAt(l, upTo, p, out, maxInf, {}); }

WeightTable composite(const SkinLayers& l, size_t pointCount, int maxInf)
{
    LILA_ZONE();

    WeightTable out;
    out.points.resize(pointCount);
    // Sized up front: markAutomatic would grow it from several threads at once.
    out.automatic.resize(pointCount);
    tbb::parallel_for(size_t(0), pointCount, [&](size_t p) { compositePoint(l, int(l.layers.size()), p, out, maxInf); });
    return out;
}

WeightEdit::WeightEdit(Graph& g, NodeId skin) : mGraph(g), mSkin(skin)
{
    mInfluences = skin::influences(g, skin);
    mLocked = lockMask(mInfluences);
    mMaxInf = maxInfluencesOf(g, skin);
    mLayers = skin::layers(g, skin);
    if (!mLayers)
    {
        mTable = skin::table(g, skin);
        return;
    }
    MeshPtr m = inputMesh(g, skin);
    const size_t n = m ? m->pointCapacity() : mLayers->layers[0].weights.points.size();
    const auto active = size_t(std::clamp(mLayers->active, 0, int(mLayers->layers.size()) - 1));
    mSeed = mLayers->layers[active].weights;
    mSeed.points.resize(n);
    mSeed.automatic.resize(n);
    if (active > 0)
    {
        const auto& mask = mLayers->layers[active].mask;
        for (size_t p = 0; p < n; ++p)
            if (p >= mask.size() || mask[p] <= 0.0f)
                compositePoint(*mLayers, int(active), p, mSeed, mMaxInf);
    }
    mTable = mSeed;
}

bool WeightEdit::changed(size_t p) const
{
    if (p >= mTable.points.size())
        return false;
    if (p >= mSeed.points.size())
        return !mTable.points[p].empty();
    return mTable.points[p] != mSeed.points[p];
}

void WeightEdit::compositeInto(size_t p, WeightTable& out) const
{
    if (p >= out.points.size() || p >= mTable.points.size())
        return;
    auto copyFlags = [&](WeightTable& dst) {
        dst.markPointAuthored(p);
        if (p < mTable.automatic.size())
            for (uint32_t i : mTable.automatic[p])
                dst.markAutomatic(p, i);
    };
    if (!mLayers)
    {
        out.points[p] = mTable.points[p];
        copyFlags(out);
        return;
    }
    // The active layer's point comes from the edit; every other point and layer is read where it is stored.
    const auto active = std::clamp(mLayers->active, 0, int(mLayers->layers.size()) - 1);
    const auto& stored = mLayers->layers[size_t(active)].mask;
    PointOverride ov{.layer = active,
                     .entries = &mTable.points[p],
                     .automatic = p < mTable.automatic.size() ? &mTable.automatic[p] : nullptr,
                     .mask = std::max(p < stored.size() ? stored[p] : 0.0f, changed(p) ? 1.0f : 0.0f)};
    compositeAt(*mLayers, int(mLayers->layers.size()), p, out, mMaxInf, ov);
}

void WeightEdit::commit()
{
    if (!mLayers)
    {
        setWeights(mGraph, mSkin, mTable);
        return;
    }
    auto l = std::make_shared<SkinLayers>(*mLayers);
    const auto active = size_t(std::clamp(l->active, 0, int(l->layers.size()) - 1));
    SkinLayer& layer = l->layers[active];
    if (active > 0)
    {
        layer.mask.resize(mTable.points.size(), 0.0f);
        for (size_t p = 0; p < mTable.points.size(); ++p)
            if (layer.mask[p] <= 0.0f && changed(p))
                layer.mask[p] = 1.0f;
    }
    layer.weights = mTable;
    const size_t n = mTable.points.size();
    setLayers(mGraph, mSkin, l);
    setWeights(mGraph, mSkin, composite(*l, n, mMaxInf));
}

void reportAutomatic(Graph& g)
{
    diagnostics::clear("skinWeights");
    for (NodeId id : g.nodes())
    {
        const Node* n = g.node(id);
        if (!n || !dynamic_cast<const SkinClusterNode*>(n))
            continue;
        const auto* w = dynamic_cast<const SkinWeights*>(std::get<DataPtr>(g.storedValue({id, SkinClusterNode::kWeights, -1})).get());
        if (!w || w->automatic.empty())
            continue;
        MeshPtr m = inputMesh(g, id);
        size_t count = 0;
        for (uint32_t p = 0; p < w->pointCount(); ++p)
        {
            if (m && (p >= m->pointCapacity() || !m->pointValid(p)))
                continue;
            for (uint32_t k = w->offsets[p]; k < w->offsets[p + 1]; ++k)
                if (w->automatic[k])
                {
                    ++count;
                    break;
                }
        }
        const NodeId mesh = meshOf(g, id);
        if (!count || mesh == kNoNode)
            continue;
        const std::string path = g.node(mesh)->path();
        diagnostics::Issue issue;
        issue.source = "skinWeights";
        issue.severity = diagnostics::Severity::Warning;
        issue.target = path;
        issue.message = std::to_string(count) + (count == 1 ? " vertex has" : " vertices have") +
                        " automatic weights (Lila chose the split). Paint, relax or settle them, or accept them.";
        issue.select = "from lila import ops\nops.selectAutomaticWeights(" + json(path).dump() + ")";
        issue.fix = "from lila import ops\nops.acceptSkinWeights(" + json(path).dump() + ")";
        diagnostics::report(std::move(issue));
    }
}
} // namespace skin

// ------------------------------------------------------------------------------------------------ binding

namespace
{
double segmentDistance(const glm::dvec3& p, const glm::dvec3& a, const glm::dvec3& b, glm::dvec3* closest = nullptr)
{
    glm::dvec3 d = b - a;
    double len2 = glm::dot(d, d);
    double t = len2 > 0.0 ? std::clamp(glm::dot(p - a, d) / len2, 0.0, 1.0) : 0.0;
    glm::dvec3 q = a + d * t;
    if (closest)
        *closest = q;
    return glm::length(p - q);
}

/** Closest-distance weights (Maya's default bind): the nearest bones by distance, falling off as 1/d^dropoff. */
WeightTable closestWeights(const geo::Mesh& world, const std::vector<SkinBone>& bones, int maxInf, double dropoff, const geo::MeshBvh* bvh)
{
    LILA_ZONE();

    WeightTable t;
    t.points.resize(world.pointCapacity());
    double scale = std::max(1e-6, glm::length(world.bounds().size()));
    tbb::parallel_for(tbb::blocked_range<geo::Index>(0, world.pointCapacity(), 256), [&](const tbb::blocked_range<geo::Index>& r) {
        std::vector<std::pair<double, uint32_t>> cand;
        for (geo::Index p = r.begin(); p != r.end(); ++p)
        {
            if (!world.pointValid(p))
                continue;
            glm::dvec3 pos = world.position(p);
            cand.clear();
            for (const SkinBone& b : bones)
            {
                double best = 1e300;
                glm::dvec3 q, bestQ;
                for (auto& [a, e] : b.segments)
                    if (double d = segmentDistance(pos, a, e, &q); d < best)
                    {
                        best = d;
                        bestQ = q;
                    }
                // Heat-lite: bones hidden behind the surface (the other leg, the torso behind an arm) don't count.
                if (bvh)
                {
                    glm::dvec3 dir = bestQ - pos;
                    if (glm::length(dir) > 1e-9 && bvh->occluded(pos + dir * 1e-3, dir, 0.997))
                        best = 1e300;
                }
                cand.push_back({best, b.index});
            }
            std::sort(cand.begin(), cand.end());
            if (cand.empty())
                continue;
            if (cand[0].first >= 1e299)
            {
                // Nothing visible: fall back to plain distance for this point.
                cand.clear();
                for (const SkinBone& b : bones)
                {
                    double best = 1e300;
                    for (auto& [a, e] : b.segments)
                        best = std::min(best, segmentDistance(pos, a, e));
                    cand.push_back({best, b.index});
                }
                std::sort(cand.begin(), cand.end());
            }
            double eps = scale * 1e-4;
            auto& pt = t.points[p];
            double sum = 0.0;
            for (size_t k = 0; k < cand.size() && int(k) < maxInf; ++k)
            {
                if (cand[k].first >= 1e299)
                    break;
                double wt = 1.0 / std::pow(std::max(cand[k].first, eps) / std::max(cand[0].first, eps), dropoff);
                pt.push_back({cand[k].second, float(wt)});
                sum += wt;
            }
            for (auto& e : pt)
                e.second = float(e.second / sum);
        }
    });
    return t;
}

/** Laplacian smoothing of weights over mesh edges, keeping the influence cap. */
void smoothWeights(const geo::Mesh& m, WeightTable& t, int iterations, int maxInf, const std::vector<char>& locked, const std::vector<uint8_t>* mask = nullptr,
                   double amount = 0.5)
{
    LILA_ZONE();

    for (int it = 0; it < iterations; ++it)
    {
        WeightTable next = t;
        // Sized up front: prune can mark weights automatic, which would grow it from several threads at once.
        next.automatic.resize(next.points.size());
        tbb::parallel_for(tbb::blocked_range<geo::Index>(0, m.pointCapacity(), 256), [&](const tbb::blocked_range<geo::Index>& r) {
            std::unordered_map<uint32_t, float> acc;
            for (geo::Index p = r.begin(); p != r.end(); ++p)
            {
                if (!m.pointValid(p) || p >= t.points.size() || (mask && (p >= mask->size() || !(*mask)[p])))
                    continue;
                acc.clear();
                int count = 0;
                m.forEachPointEdge(p, [&](geo::Index e) {
                    geo::Index o = m.edgeOtherPoint(e, p);
                    if (o >= t.points.size())
                        return;
                    for (auto& [i, wt] : t.points[o])
                        acc[i] += wt;
                    ++count;
                });
                if (count == 0)
                    continue;
                auto& pt = next.points[p];
                std::unordered_map<uint32_t, float> blended;
                for (auto& [i, wt] : t.points[p])
                    blended[i] += wt * float(1.0 - amount);
                for (auto& [i, wt] : acc)
                    blended[i] += wt / float(count) * float(amount);
                // Locked influences keep their exact value.
                for (auto& [i, wt] : blended)
                    if (i < locked.size() && locked[i])
                        wt = t.get(p, i);
                pt.assign(blended.begin(), blended.end());
                std::sort(pt.begin(), pt.end());
                next.prune(p, maxInf, 1e-4f, locked);
            }
        });
        t = std::move(next);
    }
}

geo::Mesh worldCopy(const geo::Mesh& m, const glm::dmat4& world)
{
    geo::Mesh w = m;
    for (geo::Index p = 0; p < w.pointCapacity(); ++p)
        w.setPosition(p, glm::dvec3(world * glm::dvec4(m.position(p), 1.0)));
    return w;
}

int influenceCap(int requested)
{
    int ceiling = PrefStore::get().value<int>("general", "/rig/maxInfluences", 8);
    if (ceiling > 0 && requested > ceiling)
    {
        log::warn("maxInfluences {} is above the scene limit {} (pref rig/maxInfluences), so {} is used", requested, ceiling, ceiling);
        return ceiling;
    }
    return std::max(1, requested);
}

Node& meshArg(const std::string& name, const char* cmd)
{
    Node& n = nodeNamed(name, cmd);
    if (!n.type().isA("mesh"))
        throw CommandError(std::string(cmd) + ": " + name + " is not a mesh");
    return n;
}

/**
 * copySkinWeights from the selection in a component mode: the selected mesh with nothing picked gives its weights to the
 * picked points of the others, whatever the selection order. Sets objs to source then destinations and returns each
 * destination's points; leaves objs alone when nothing is picked or kept whole.
 */
std::map<std::string, std::vector<uint32_t>> copyOntoPicked(Graph& g, std::vector<std::string>& objs)
{
    std::map<std::string, std::vector<uint32_t>> picked;
    if (components::mode() == ComponentMode::Object)
        return picked;
    const std::vector<NodeId> whole = components::wholeObjects();
    std::vector<std::string> sources, destinations;
    for (NodeId id : g.selection())
    {
        const Node* n = g.node(id);
        if (!n || !n->type().isA("mesh"))
            continue;
        if (std::vector<uint32_t> pts = components::pointsOf(id); !pts.empty())
        {
            destinations.push_back(n->path());
            picked[n->path()] = std::move(pts);
        }
        else if (whole.empty() || std::ranges::find(whole, id) != whole.end())
            sources.push_back(n->path());
    }
    if (destinations.empty() && whole.empty())
        return picked;
    if (destinations.empty())
        throw CommandError("copySkinWeights: pick the vertices that receive the weights");
    if (sources.size() != 1)
        throw CommandError("copySkinWeights: select one mesh to copy from, and pick vertices on the others");
    objs = std::move(sources);
    objs.insert(objs.end(), destinations.begin(), destinations.end());
    return picked;
}

/** Points the command works on: the vertices flag, the mesh's selected components, or every point. */
std::vector<uint32_t> pointsArg(const Args& a, Graph& g, NodeId skin, bool allIfNone)
{
    std::vector<uint32_t> out;
    if (a.has("vertices"))
    {
        for (const json& v : a.flags["vertices"])
            out.push_back(v.get<uint32_t>());
        return out;
    }
    NodeId mesh = skin::meshOf(g, skin);
    if (mesh != kNoNode && components::mode() != ComponentMode::Object)
        out = components::pointsOf(mesh);
    if (out.empty() && allIfNone)
        if (MeshPtr m = skin::inputMesh(g, skin))
            for (geo::Index p = 0; p < m->pointCapacity(); ++p)
                if (m->pointValid(p))
                    out.push_back(p);
    return out;
}

int maxInfOf(Graph& g, NodeId skin) { return int(g.node(skin)->as<int64_t>(SkinClusterNode::kMaxInfluences)); }

/** Splices a node out of a mesh stack and deletes it. */
void unlinkModifier(Graph& g, NodeId id)
{
    auto src = g.source({id, SkinClusterNode::kInMesh, -1});
    std::vector<PlugRef> dsts = g.destinations({id, SkinClusterNode::kOutMesh, -1});
    for (const PlugRef& d : dsts)
        g.disconnect(d);
    if (src)
        for (const PlugRef& d : dsts)
            g.connect(*src, d);
    g.deleteNode(id);
}

/** What addInfluence and removeInfluence act on: each skinned mesh (or skinCluster) by name, and the joints. */
struct InfluenceTargets
{
    std::vector<std::pair<std::string, NodeId>> skins;
    std::vector<NodeId> joints;
};

InfluenceTargets influenceTargets(Graph& g, const Args& a, const char* cmd)
{
    InfluenceTargets out;
    for (const std::string& name : withGroupMeshes(a.objects()))
    {
        const Node& n = nodeNamed(name, cmd);
        if (rig::isJoint(n))
        {
            if (std::find(out.joints.begin(), out.joints.end(), n.id()) == out.joints.end())
                out.joints.push_back(n.id());
            continue;
        }
        const NodeId skin = skin::resolve(g, name, cmd);
        if (std::none_of(out.skins.begin(), out.skins.end(), [&](const auto& s) { return s.second == skin; }))
            out.skins.push_back({n.path(), skin});
    }
    if (out.skins.empty() || out.joints.empty())
        throw CommandError(std::string(cmd) + ": give skinned meshes and joints");
    return out;
}

/** The influences' bones where they were bound, so a posed rig weighs the same as one at its bind pose. */
std::vector<SkinBone> bindBones(Graph& g, const std::vector<skin::Influence>& infs)
{
    std::vector<SkinBone> bones = skinBones(g, infs);
    for (SkinBone& b : bones)
    {
        auto inf = std::find_if(infs.begin(), infs.end(), [&](const skin::Influence& i) { return i.index == b.index; });
        const glm::dmat4 toBind = glm::inverse(g.node(inf->link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix)) *
                                  glm::inverse(worldOf(*g.node(inf->joint)));
        for (auto& [a, e] : b.segments)
        {
            a = glm::dvec3(toBind * glm::dvec4(a, 1.0));
            e = glm::dvec3(toBind * glm::dvec4(e, 1.0));
        }
    }
    return bones;
}

/**
 * Gives just-added influences the share a closest-distance bind would, taken from each point's unlocked weights in
 * proportion. With weight layers it goes into the base layer.
 */
void weighByDistance(Graph& g, NodeId skin, const std::set<uint32_t>& added)
{
    const MeshPtr input = skin::inputMesh(g, skin);
    if (!input)
        throw CommandError("addInfluence: " + g.node(skin)->name() + " has no geometry to weigh by distance");
    g.evaluate();
    const std::vector<skin::Influence> infs = skin::influences(g, skin);
    const std::vector<char> locked = skin::lockMask(infs);
    const int maxInf = skin::maxInfluencesOf(g, skin);
    const geo::Mesh world = worldCopy(*input, g.node(skin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix));
    const WeightTable closest = closestWeights(world, bindBones(g, infs), maxInf, 4.0, nullptr);

    auto l = skin::layers(g, skin);
    const bool layered = l && !l->layers.empty();
    auto next = layered ? std::make_shared<SkinLayers>(*l) : nullptr;
    WeightTable flat;
    if (!layered)
        flat = skin::table(g, skin);
    WeightTable& t = layered ? next->layers[0].weights : flat;

    // Distance weights never reach zero, so without a floor every point on the mesh would change.
    constexpr float kLeastShare = 0.01f;
    for (size_t p = 0; p < std::min(t.points.size(), closest.points.size()); ++p)
    {
        float share = 0.0f, free = 0.0f;
        for (const WeightTable::Entry& e : closest.points[p])
            if (added.contains(e.first) && e.second >= kLeastShare)
                share += e.second;
        auto isLocked = [&](uint32_t i) { return i < locked.size() && locked[i]; };
        for (const WeightTable::Entry& e : t.points[p])
            if (!isLocked(e.first))
                free += e.second;
        if (share <= 0.0f || free <= 0.0f)
            continue;
        for (WeightTable::Entry& e : t.points[p])
            if (!isLocked(e.first))
                e.second *= 1.0f - std::min(share, 1.0f);
        for (const WeightTable::Entry& e : closest.points[p])
            if (added.contains(e.first) && e.second >= kLeastShare)
                t.points[p].push_back({e.first, e.second * free});
        for (const WeightTable::Entry& e : t.points[p])
            if (!isLocked(e.first))
                t.markAutomatic(p, e.first);
        t.prune(p, maxInf, 1e-4f, locked);
    }
    if (layered)
    {
        skin::setLayers(g, skin, next);
        skin::setWeights(g, skin, skin::composite(*next, next->layers[0].weights.points.size(), maxInf));
    }
    else
        skin::setWeights(g, skin, flat);
}

/** The influence that takes weight a removed joint leaves behind: its closest parent among those kept, else the first. */
uint32_t heirOf(const Graph& g, const std::vector<skin::Influence>& kept, NodeId joint)
{
    for (const bool allowLocked : {false, true})
    {
        for (NodeId up = g.parent(joint); up != kNoNode; up = g.parent(up))
            for (const skin::Influence& i : kept)
                if (i.joint == up && (allowLocked || !i.locked))
                    return i.index;
        for (const skin::Influence& i : kept)
            if (allowLocked || !i.locked)
                return i.index;
    }
    return kept.front().index;
}

/** Takes the influences `gone` picks out of a skin. At least one must stay. */
void removeInfluences(Graph& g, NodeId skin, const std::function<bool(const skin::Influence&)>& gone)
{
    const std::vector<skin::Influence> infs = skin::influences(g, skin);
    const std::vector<char> locked = skin::lockMask(infs);
    std::vector<skin::Influence> kept;
    std::map<uint32_t, uint32_t> heirs;
    std::copy_if(infs.begin(), infs.end(), std::back_inserter(kept), [&](const skin::Influence& i) { return !gone(i); });
    for (const skin::Influence& i : infs)
        if (gone(i))
            heirs[i.index] = heirOf(g, kept, i.joint);

    WeightTable t = skin::table(g, skin);
    auto total = [&](size_t p) {
        float sum = 0.0f;
        for (const WeightTable::Entry& e : t.points[p])
            sum += e.second;
        return sum;
    };
    for (size_t p = 0; p < t.points.size(); ++p)
    {
        auto& pt = t.points[p];
        const float before = total(p);
        float most = 0.0f;
        uint32_t heir = 0;
        for (const WeightTable::Entry& e : pt)
            if (auto h = heirs.find(e.first); h != heirs.end() && e.second > most)
            {
                most = e.second;
                heir = h->second;
            }
        if (std::erase_if(pt, [&](const WeightTable::Entry& e) { return heirs.contains(e.first); }) == 0)
            continue;
        t.normalize(p, locked);
        // Normalizing can't fill a point left with nothing, or with locked joints only.
        const float missing = before - total(p);
        if (most <= 0.0f || missing <= 1e-5f)
            continue;
        auto it = std::find_if(pt.begin(), pt.end(), [&](const WeightTable::Entry& e) { return e.first == heir; });
        if (it != pt.end())
            it->second += missing;
        else
            pt.push_back({heir, missing});
        t.markAutomatic(p, heir);
    }
    if (auto l = skin::layers(g, skin))
    {
        auto next = std::make_shared<SkinLayers>(*l);
        for (SkinLayer& layer : next->layers)
            for (size_t p = 0; p < layer.weights.points.size(); ++p)
                if (std::erase_if(layer.weights.points[p], [&](const WeightTable::Entry& e) { return heirs.contains(e.first); }))
                    layer.weights.normalize(p, locked);
        skin::setLayers(g, skin, next);
    }
    for (const skin::Influence& i : infs)
    {
        if (!gone(i))
            continue;
        // Splice the link out of the chain.
        auto prev = g.source({i.link, SkinInfluenceNode::kPrevious, -1});
        auto dsts = g.destinations({i.link, SkinInfluenceNode::kLink, -1});
        g.deleteNode(i.link);
        if (prev)
            for (const PlugRef& d : dsts)
                g.connect(*prev, d);
    }
    skin::setWeights(g, skin, t);
}

/** Binds one unskinned mesh to the joints with skinCluster's flags. Returns the new skinCluster. */
NodeId bindMesh(Graph& g, NodeId mesh, const std::vector<NodeId>& joints, const Args& a)
{
    const int maxInf = influenceCap(a.get<int>("maxInfluences"));
    const std::string method = a.get<std::string>("method");

    // Insert at the top of the stack, after any modifiers, like a Maya deformer.
    g.evaluate();
    PlugRef top{mesh, MeshNode::kInMesh, -1};
    auto src = g.source(top);
    std::string name = a.has("name") ? a.get<std::string>("name") : "SkinCluster";
    Node* s = guarded([&] { return g.createNode(*types::find("skinCluster"), name, kNoNode, true); });
    NodeId skin = s->id();
    if (src)
    {
        g.disconnect(top);
        g.connect(*src, {skin, SkinClusterNode::kInMesh, -1});
    }
    else
    {
        Node* source = g.createNode(*types::find("meshSource"), "meshSource", kNoNode, true);
        g.setValue({source->id(), MeshSourceNode::kMesh, -1}, g.storedValue(top));
        g.setValue(top, MeshPtr());
        g.connect({source->id(), MeshSourceNode::kOutMesh, -1}, {skin, SkinClusterNode::kInMesh, -1});
    }
    g.connect({skin, SkinClusterNode::kOutMesh, -1}, top);
    g.setValue({skin, SkinClusterNode::kMaxInfluences}, int64_t(maxInf));
    g.setValue({skin, SkinClusterNode::kSkinningMethod}, skin::methodOf(a.get<std::string>("skinningMethod"), "skinCluster"));
    glm::dmat4 geom = worldOf(*g.node(mesh));
    g.setValue({skin, SkinClusterNode::kGeomMatrix}, geom);
    for (NodeId j : joints)
        skin::addInfluence(g, skin, j);

    MeshPtr input = skin::inputMesh(g, skin);
    if (!input)
        throw CommandError("skinCluster: the mesh has no geometry");
    geo::Mesh world = worldCopy(*input, geom);
    std::unique_ptr<geo::MeshBvh> bvh;
    if (method == "heatmap")
        bvh = std::make_unique<geo::MeshBvh>(world);
    g.evaluate();
    std::vector<skin::Influence> infs = skin::influences(g, skin);
    WeightTable t = closestWeights(world, skinBones(g, infs), maxInf, a.get<double>("dropoffRate"), bvh.get());
    if (method == "heatmap")
        smoothWeights(world, t, 6, maxInf, {});
    for (size_t p = 0; p < t.points.size(); ++p)
        t.markPointAutomatic(p);
    skin::setWeights(g, skin, t);
    return skin;
}

/** Upgrades a saved skinCluster call from when only the last mesh named was bound. */
json keepLastMesh(json call)
{
    const Graph& g = graph();
    const std::vector<std::string> names = Args{.positional = call.value("args", json::array())}.objects();
    if (!call.contains("args") || call["args"].empty())
        return call;
    auto isMesh = [&](const std::string& name) {
        const Node* n = g.find(name);
        return n && n->type().isA("mesh");
    };
    const auto last = std::find_if(names.rbegin(), names.rend(), isMesh);
    json kept = json::array();
    for (const std::string& name : names)
        if (!isMesh(name) || name == *last)
            kept.push_back(name);
    call["args"] = kept;
    return call;
}

void registerSkinCommandsImpl()
{
    using T = ArgType;

    ops::registerCommand({
        .name = "skinCluster",
        .doc = "Bind meshes to joints. Give the joints and the meshes in any order (or select them); a group stands for the "
               "meshes under it, and meshes already skinned are left as they are. With "
               "bindTo=\"hierarchy\" every joint below the given ones is an influence too. Weights start from "
               "closest-bone distance. method=\"heatmap\" also ignores bones hidden behind the surface and smooths. "
               "Returns the skinCluster, or a list for several meshes.",
        .positionalDoc = "joints..., meshes...",
        .flags = {
            {"maxInfluences", "mi", T::Int, 4, "Influences per point (4 is mobile-safe, Unreal desktop takes 8+).", {}, {}, 1.0},
            {"method", "m", T::String, "closest", "closest | heatmap"},
            {"dropoffRate", "dr", T::Float, 4.0, "How fast a bone's weight falls off with distance.", {}, {}, 0.0},
            {"bindTo", "bt", T::String, "hierarchy", "hierarchy | selected"},
            {"skinningMethod", "sm", T::String, "linear", "linear | dualQuaternion | centresOfRotation | directDeltaMush"},
            {"name", "n", T::String, nullptr, "Name for the skinCluster."},
        },
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = graph();
            std::vector<NodeId> meshes, joints;
            std::set<NodeId> roots;
            for (const std::string& name : withGroupMeshes(a.objects()))
            {
                const Node& n = nodeNamed(name, "skinCluster");
                if (n.type().isA("mesh"))
                {
                    // Instances share one mesh, so binding one binds them all.
                    if (roots.insert(instancing::root(g, n.id())).second)
                        meshes.push_back(n.id());
                }
                else if (rig::isJoint(n))
                    joints.push_back(n.id());
                else
                    throw CommandError("skinCluster: " + name + " is neither a joint nor a mesh");
            }
            if (meshes.empty() || joints.empty())
                throw CommandError("skinCluster: give at least one joint and a mesh");
            if (a.get<std::string>("bindTo") == "hierarchy")
            {
                size_t given = joints.size();
                for (size_t i = 0; i < given; ++i)
                    for (NodeId d : g.descendants(joints[i]))
                        if (rig::isJoint(*g.node(d)) && std::find(joints.begin(), joints.end(), d) == joints.end())
                            joints.push_back(d);
            }
            const std::string method = a.get<std::string>("method");
            if (method != "closest" && method != "heatmap")
                throw CommandError("skinCluster: method must be closest or heatmap");

            std::vector<NodeId> unskinned;
            std::string skinned;
            for (NodeId mesh : meshes)
            {
                if (skin::find(g, mesh) == kNoNode)
                    unskinned.push_back(mesh);
                else
                    skinned += (skinned.empty() ? "" : ", ") + g.path(mesh);
            }
            if (unskinned.empty())
                throw CommandError("skinCluster: already skinned: " + skinned);
            if (!skinned.empty())
                log::warn("skinCluster: already skinned, left as they are: {}", skinned);

            json out = json::array();
            for (NodeId mesh : unskinned)
                out.push_back(g.path(bindMesh(g, mesh, joints, a)));
            skin::reportAutomatic(g);
            return meshes.size() == 1 ? out[0] : out;
        },
        .version = 2,
        .upgraders = {keepLastMesh},
    });

    ops::registerCommand({
        .name = "skinPercent",
        .doc = "Set exact weights: transformValue=[[joint, weight], ...] on the given (or selected) vertices. The "
               "other unlocked influences rescale to fill the rest. Without transformValue returns "
               "[{point, weights: {joint: w}}].",
        .positionalDoc = "mesh",
        .flags = {
            {"vertices", "v", T::List, nullptr, "Point ids. Defaults to the selected vertices."},
            {"transformValue", "tv", T::Any, nullptr, "[[joint, weight], ...] or {joint: weight}"},
            {"normalize", "nrm", T::Bool, true, "Rescale the other influences so each point sums to 1."},
        },
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("skinPercent: give a skinned mesh");
            NodeId skin = skin::resolve(g, objs.back(), "skinPercent");
            auto infs = skin::influences(g, skin);
            skin::WeightEdit edit(g, skin);
            WeightTable& t = edit.table();
            std::vector<uint32_t> pts = pointsArg(a, g, skin, !a.has("transformValue"));
            for (uint32_t p : pts)
                if (p >= t.points.size())
                    throw CommandError("skinPercent: point " + std::to_string(p) + " is out of range");
            if (!a.has("transformValue"))
            {
                // A query reads the weights the skin uses, not the active layer's.
                t = skin::table(g, skin);
                std::unordered_map<uint32_t, std::string> names;
                for (const auto& i : infs)
                    names[i.index] = i.joint != kNoNode ? g.path(i.joint) : i.name;
                json out = json::array();
                for (uint32_t p : pts)
                {
                    json w = json::object();
                    for (auto& [i, wt] : t.points[p])
                        w[names.contains(i) ? names[i] : std::to_string(i)] = wt;
                    out.push_back({{"point", p}, {"weights", w}});
                }
                return out;
            }
            if (pts.empty())
                throw CommandError("skinPercent: no vertices given or selected");
            std::vector<char> locked = skin::lockMask(infs);
            std::vector<char> mask = locked;
            std::vector<std::pair<uint32_t, float>> values;
            json tv = a.flags["transformValue"];
            if (tv.is_object())
            {
                json pairs = json::array();
                for (auto& [k, v] : tv.items())
                    pairs.push_back({k, v});
                tv = pairs;
            }
            for (const json& pair : tv)
            {
                if (!pair.is_array() || pair.size() != 2)
                    throw CommandError("skinPercent: transformValue entries are [joint, weight]");
                int64_t idx = skin::indexOf(infs, pair[0].get<std::string>());
                if (idx < 0)
                    throw CommandError("skinPercent: " + pair[0].get<std::string>() + " is not an influence");
                values.push_back({uint32_t(idx), std::clamp(pair[1].get<float>(), 0.0f, 1.0f)});
                if (size_t(idx) >= mask.size())
                    mask.resize(size_t(idx) + 1, 0);
                mask[size_t(idx)] = 1;
            }
            for (uint32_t p : pts)
            {
                for (auto& [i, wt] : values)
                {
                    t.set(p, i, wt);
                    t.markAuthored(p, i);
                }
                if (a.get<bool>("normalize"))
                    t.normalize(p, mask);
            }
            edit.commit();
            skin::reportAutomatic(g);
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "copySkinWeights",
        .doc = "Copy weights from the first skinned mesh to the others. surfaceAssociation pairs points: auto uses point "
               "id when the meshes have the same points and faces, else closest point. Closest point is measured in the "
               "world or in each mesh's own space (space), the latter for a copy that was moved or rotated. Joints pair up "
               "by name (also without namespace or path) within each destination's skeleton, falling back to the nearest "
               "joint. In a component mode with no arguments, only the selected components' points receive weights, from the one "
               "selected mesh with none picked. Weights are automatic where the source's are, or where the influence limit re-splits "
               "them. Returns, per mesh, the points written and how they matched.",
        .positionalDoc = "source, destinations...",
        .flags = {{"surfaceAssociation", "sa", T::String, "auto",
                   "How points pair up: auto (point id when the meshes match, else closest point), closest point, point id or UV.",
                   {"auto", "closestPoint", "pointIndex", "uv"}},
                  {"space", "sp", T::String, "world", "Where closest points are measured: in the world, or in each mesh's own space.",
                   {"world", "object"}},
                  {"joints", "j", T::String, "name", "How joints pair up: by name falling back to the nearest, or always the nearest.",
                   {"name", "closestJoint"}},
                  {"uvSet", "uvs", T::String, "uv0", "UV set for surfaceAssociation=uv."},
                  {"vertices", "", T::List, nullptr, "Point ids of the destination that receive weights. Default: all of them."}},
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = graph();
            std::vector<std::string> objs;
            std::map<std::string, std::vector<uint32_t>> only;
            if (a.positional.empty())
                only = copyOntoPicked(g, objs);
            if (objs.empty())
                objs = sourceAndTargets(a, "copySkinWeights");
            if (objs.size() < 2)
                throw CommandError("copySkinWeights: select the mesh to copy from, then the meshes to copy to");
            const std::string uvSet = a.get<std::string>("uvSet", "uv0");
            const std::string sa = a.get<std::string>("surfaceAssociation");
            const skinio::Match match = sa == "pointIndex"     ? skinio::Match::PointIndex
                                        : sa == "uv"           ? skinio::Match::Uv
                                        : sa == "closestPoint" ? skinio::Match::ClosestPoint
                                        : sa == "auto"         ? skinio::Match::Auto
                                                               : throw CommandError("copySkinWeights: surfaceAssociation is auto, closestPoint, pointIndex or uv");
            const std::string js = a.get<std::string>("joints"), sp = a.get<std::string>("space");
            if (js != "name" && js != "closestJoint")
                throw CommandError("copySkinWeights: joints is name or closestJoint");
            if (sp != "world" && sp != "object")
                throw CommandError("copySkinWeights: space is world or object");
            if (a.has("vertices"))
            {
                if (objs.size() != 2)
                    throw CommandError("copySkinWeights: vertices needs exactly one destination");
                only[objs[1]] = a.get<std::vector<uint32_t>>("vertices");
            }
            const skinio::Space space = sp == "object" ? skinio::Space::Object : skinio::Space::World;
            const NodeId fromSkin = skin::resolve(g, objs[0], "copySkinWeights");
            const skinio::Weights from = skinio::read(g, fromSkin, uvSet, space);
            json out = json::object();
            for (size_t k = 1; k < objs.size(); ++k)
            {
                const skinio::Applied r = skinio::apply(g, from, skin::resolve(g, objs[k], "copySkinWeights"), match,
                                                        js == "closestJoint" ? skinio::Joints::Closest : skinio::Joints::Name, uvSet, space,
                                                        only.contains(objs[k]) ? &only[objs[k]] : nullptr);
                log::info("copySkinWeights: {} to {}, {} points by {}", g.node(skin::meshOf(g, fromSkin))->name(), g.node(g.find(objs[k])->id())->name(),
                          r.points, skinio::matchName(r.match));
                out[objs[k]] = {{"points", r.points}, {"match", skinio::matchName(r.match)}};
            }
            return out;
        },
    });

    ops::registerCommand({
        .name = "mirrorSkinWeights",
        .doc = "Mirror weights across a world plane through the origin: points on the source side copy to their mirror "
               "partners, with influences swapped by searchReplace (an influence with no partner maps to itself).",
        .positionalDoc = "meshes...",
        .flags = {
            {"axis", "ax", T::String, "x", "Plane normal: x mirrors across YZ."},
            {"searchReplace", "sr", T::List, json::array({"_l", "_r"}), "[search, replace] pairing left and right joints."},
            {"positiveToNegative", "ptn", T::Bool, true, "Copy from the + side to the - side."},
            {"tolerance", "tol", T::Float, 0.1, "How far a mirrored point may be from its partner, cm.", {}, {}, 0.0},
        },
        .run = [](const Args& given) -> json {
            return skin::sumOf(skin::forEachSkinned(given, "mirrorSkinWeights", false, [](const Args& a) -> json {
                LILA_ZONE();

                Graph& g = graph();
                auto objs = a.objects();
                if (objs.empty())
                    throw CommandError("mirrorSkinWeights: give a skinned mesh");
                NodeId skin = skin::resolve(g, objs.back(), "mirrorSkinWeights");
                glm::dvec3 axis;
                try
                {
                    axis = rig::axisVector(a.get<std::string>("axis"));
                }
                catch (const std::invalid_argument& e)
                {
                    throw CommandError(std::string("mirrorSkinWeights: ") + e.what());
                }
                json sr = a.flags["searchReplace"];
                std::string search = sr.size() > 0 ? sr[0].get<std::string>() : "", replace = sr.size() > 1 ? sr[1].get<std::string>() : "";
                auto infs = skin::influences(g, skin);
                std::unordered_map<uint32_t, uint32_t> partner;
                for (const auto& i : infs)
                {
                    std::string other = rig::mirrorName(i.name, search, replace);
                    if (other == i.name)
                        other = rig::mirrorName(i.name, replace, search);
                    int64_t j = skin::indexOf(infs, other);
                    partner[i.index] = j >= 0 ? uint32_t(j) : i.index;
                }
                MeshPtr m = skin::inputMesh(g, skin);
                if (!m)
                    throw CommandError("mirrorSkinWeights: the mesh has no geometry");
                geo::Mesh world = worldCopy(*m, g.node(skin)->as<glm::dmat4>(SkinClusterNode::kGeomMatrix));
                geo::SymmetryPlane plane{axis, 0.0};
                geo::SymmetryMap map = geo::SymmetryMap::build(world, plane, a.get<double>("tolerance"));
                skin::WeightEdit edit(g, skin);
                WeightTable& t = edit.table();
                double side = a.get<bool>("positiveToNegative") ? 1.0 : -1.0;
                int copied = 0;
                for (geo::Index p = 0; p < world.pointCapacity() && p < t.points.size(); ++p)
                {
                    if (!world.pointValid(p) || plane.distance(world.position(p)) * side <= 0.0)
                        continue;
                    geo::Index q = map.mirrorPoint(p);
                    if (q == geo::kInvalid || q == p || q >= t.points.size())
                        continue;
                    auto& dst = t.points[q];
                    dst.clear();
                    t.markPointAuthored(q);
                    for (auto& [i, wt] : t.points[p])
                    {
                        const uint32_t to = partner.contains(i) ? partner[i] : i;
                        dst.push_back({to, wt});
                        if (t.isAutomatic(p, i))
                            t.markAutomatic(q, to);
                    }
                    ++copied;
                }
                edit.commit();
                skin::reportAutomatic(g);
                return copied;
            }));
        },
    });

    ops::registerCommand({
        .name = "normalizeWeights",
        .doc = "Make each point's weights sum to 1 (locked influences keep their values). Defaults to every point.",
        .positionalDoc = "meshes...",
        .flags = {{"vertices", "v", T::List, nullptr, "Point ids. Defaults to the selected vertices, else all."}},
        .run = [](const Args& given) -> json {
            return skin::sumOf(skin::forEachSkinned(given, "normalizeWeights", true, [](const Args& a) -> json {
                LILA_ZONE();

                Graph& g = graph();
                auto objs = a.objects();
                if (objs.empty())
                    throw CommandError("normalizeWeights: give a skinned mesh");
                NodeId skin = skin::resolve(g, objs.back(), "normalizeWeights");
                skin::WeightEdit edit(g, skin);
                WeightTable& t = edit.table();
                const WeightTable before = t;
                for (uint32_t p : pointsArg(a, g, skin, true))
                    if (p < t.points.size())
                        t.normalize(p, edit.locked());
                const size_t changed = t.changedPoints(before);
                edit.commit();
                skin::reportAutomatic(g);
                if (changed)
                    log::info("normalizeWeights: {} vertices normalized", changed);
                else
                    log::warn("normalizeWeights: nothing to do, every vertex's weights already sum to 1");
                return changed;
            }));
        },
    });

    ops::registerCommand({
        .name = "pruneWeights",
        .doc = "Drop weights below a threshold and beyond the skin's maxInfluences, then renormalize.",
        .positionalDoc = "meshes...",
        .flags = {
            {"threshold", "t", T::Float, 0.01, "Smallest weight kept.", {}, {}, 0.0, 1.0},
            {"vertices", "v", T::List, nullptr, "Point ids. Defaults to the selected vertices, else all."},
        },
        .run = [](const Args& given) -> json {
            return skin::sumOf(skin::forEachSkinned(given, "pruneWeights", true, [](const Args& a) -> json {
                LILA_ZONE();

                Graph& g = graph();
                auto objs = a.objects();
                if (objs.empty())
                    throw CommandError("pruneWeights: give a skinned mesh");
                NodeId skin = skin::resolve(g, objs.back(), "pruneWeights");
                skin::WeightEdit edit(g, skin);
                WeightTable& t = edit.table();
                float threshold = a.get<float>("threshold");
                const WeightTable before = t;
                for (uint32_t p : pointsArg(a, g, skin, true))
                    if (p < t.points.size())
                        t.prune(p, edit.maxInfluences(), threshold, edit.locked());
                const size_t changed = t.changedPoints(before);
                edit.commit();
                skin::reportAutomatic(g);
                if (changed)
                    log::info("pruneWeights: {} vertices pruned", changed);
                else
                    log::warn("pruneWeights: nothing to do, no weight is below {} and no vertex has more than {} influences", threshold,
                              edit.maxInfluences());
                return changed;
            }));
        },
    });

    ops::registerCommand({
        .name = "skinInfo",
        .doc = "A skinned mesh's skinCluster, influences, influence limit and weight health.",
        .positionalDoc = "mesh",
        .undoable = false,
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("skinInfo: give a skinned mesh");
            NodeId skin = skin::resolve(g, objs.back(), "skinInfo");
            auto infs = skin::influences(g, skin);
            WeightTable t = skin::table(g, skin);
            json names = json::array(), locked = json::array();
            for (const auto& i : infs)
            {
                names.push_back(i.name);
                if (i.locked)
                    locked.push_back(i.name);
            }
            int maxUsed = 0, unnormalized = 0, unweighted = 0, automatic = 0;
            MeshPtr m = skin::inputMesh(g, skin);
            for (size_t p = 0; p < t.points.size(); ++p)
            {
                if (m && !m->pointValid(geo::Index(p)))
                    continue;
                maxUsed = std::max(maxUsed, int(t.points[p].size()));
                float sum = 0.0f;
                for (auto& [i, wt] : t.points[p])
                    sum += wt;
                automatic += t.pointAutomatic(p);
                if (t.points[p].empty())
                    ++unweighted;
                else if (std::abs(sum - 1.0f) > 1e-3f)
                    ++unnormalized;
            }
            NodeId mesh = skin::meshOf(g, skin);
            return {
                {"skinCluster", g.node(skin)->path()},
                {"mesh", mesh != kNoNode ? json(g.node(mesh)->path()) : json(nullptr)},
                {"influences", names},
                {"locked", locked},
                {"maxInfluences", maxInfOf(g, skin)},
                {"maxUsed", maxUsed},
                {"points", t.points.size()},
                {"unnormalized", unnormalized},
                {"unweighted", unweighted},
                {"automatic", automatic},
                {"layers", [&] {
                     json layerNames = json::array();
                     if (auto l = skin::layers(g, skin))
                         for (const SkinLayer& layer : l->layers)
                             layerNames.push_back(layer.name);
                     return layerNames;
                 }()},
            };
        },
    });

    ops::registerCommand({
        .name = "unbindSkin",
        .doc = "Remove a mesh's skinCluster and its influence links. The mesh returns to its bind shape.",
        .positionalDoc = "mesh",
        .run = [](const Args& a) -> json {
            Graph& g = graph();
            for (const std::string& name : a.objects())
            {
                Node* n = g.find(name);
                if (n && rig::isJoint(*n))
                    continue;
                NodeId skin = skin::resolve(g, name, "unbindSkin");
                std::vector<skin::Influence> infs = skin::influences(g, skin);
                unlinkModifier(g, skin);
                for (const auto& i : infs)
                    g.deleteNode(i.link);
            }
            return nullptr;
        },
    });

    ops::registerCommand({
        .name = "addInfluence",
        .doc = "Add joints to skinned meshes. Give the joints and the meshes in any order (or select them). "
               "Their current pose becomes their bind pose. Returns the joints added to each mesh, without those it already had.",
        .positionalDoc = "meshes..., joints...",
        .flags = {
            {"weights", "w", T::String, "zero",
             "zero | closest. zero leaves the mesh's weights as they are. closest gives the new joints weight by distance, taken "
             "from unlocked joints.",
             {"zero", "closest"}},
        },
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = graph();
            const std::string weights = a.get<std::string>("weights");
            if (weights != "zero" && weights != "closest")
                throw CommandError("addInfluence: weights must be zero or closest");
            const InfluenceTargets t = influenceTargets(g, a, "addInfluence");
            json out = json::object();
            for (const auto& [mesh, skin] : t.skins)
            {
                json& added = out[mesh] = json::array();
                const std::vector<skin::Influence> had = skin::influences(g, skin);
                std::set<uint32_t> indices;
                for (NodeId j : t.joints)
                {
                    if (std::any_of(had.begin(), had.end(), [&](const skin::Influence& i) { return i.joint == j; }))
                        continue;
                    indices.insert(skin::addInfluence(g, skin, j));
                    added.push_back(g.path(j));
                }
                if (weights == "closest" && !indices.empty())
                    weighByDistance(g, skin, indices);
            }
            if (weights == "closest")
                skin::reportAutomatic(g);
            return out;
        },
        .examples = {"addInfluence(\"Body\", \"upperarm_twist_l\", weights=\"closest\")"},
    });
    {
        ops::options::Override o;
        o.choices["weights"] = {{"zero", "Zero"}, {"closest", "Closest"}};
        o.choiceDocs["weights"] = {{"zero", "The mesh's weights stay as they are. Paint the new joints yourself."},
                                   {"closest", "The new joints take weight near them from the joints that aren't locked."}};
        ops::options::setOverride("addInfluence", std::move(o));
    }

    ops::registerCommand({
        .name = "removeInfluence",
        .doc = "Remove joints from skinned meshes. Give the joints and the meshes in any order (or select them). Their weight "
               "goes to each point's other influences, or to the closest parent joint left in the skin where a point has no "
               "others. Returns the joints removed from each mesh.",
        .positionalDoc = "meshes..., joints...",
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = graph();
            const InfluenceTargets t = influenceTargets(g, a, "removeInfluence");
            auto given = [&](const skin::Influence& i) { return std::find(t.joints.begin(), t.joints.end(), i.joint) != t.joints.end(); };
            for (NodeId j : t.joints)
                if (std::none_of(t.skins.begin(), t.skins.end(), [&](const auto& s) {
                        const auto infs = skin::influences(g, s.second);
                        return std::any_of(infs.begin(), infs.end(), [&](const skin::Influence& i) { return i.joint == j; });
                    }))
                    throw CommandError("removeInfluence: " + g.path(j) + " is not an influence");
            for (const auto& [mesh, skin] : t.skins)
            {
                const auto infs = skin::influences(g, skin);
                if (std::all_of(infs.begin(), infs.end(), given))
                    throw CommandError("removeInfluence: " + mesh + " would have no influences left. Use unbindSkin instead");
            }
            json out = json::object();
            for (const auto& [mesh, skin] : t.skins)
            {
                json& removed = out[mesh] = json::array();
                for (const skin::Influence& i : skin::influences(g, skin))
                    if (given(i))
                        removed.push_back(g.path(i.joint));
                if (!removed.empty())
                    removeInfluences(g, skin, given);
            }
            skin::reportAutomatic(g);
            return out;
        },
    });

    ops::registerCommand({
        .name = "goToBindPose",
        .doc = "Put joints back where they were bound. Give skinned meshes, or joints to reset every skin bound to their "
               "skeletons.",
        .positionalDoc = "objects...",
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = graph();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("goToBindPose: give a skinned mesh or a joint");
            std::vector<NodeId> skins;
            auto addSkin = [&](NodeId sk) {
                if (std::find(skins.begin(), skins.end(), sk) == skins.end())
                    skins.push_back(sk);
            };
            for (const std::string& name : objs)
            {
                Node* n = g.find(name);
                if (!n || !rig::isJoint(*n))
                {
                    addSkin(skin::resolve(g, name, "goToBindPose"));
                    continue;
                }
                // The joint's whole skeleton, from its topmost joint down.
                NodeId root = n->id();
                for (NodeId p = g.parent(root); p != kNoNode && g.node(p) && rig::isJoint(*g.node(p)); p = g.parent(p))
                    root = p;
                std::unordered_set<NodeId> skeleton{root};
                std::vector<NodeId> todo{root};
                while (!todo.empty())
                {
                    NodeId j = todo.back();
                    todo.pop_back();
                    for (NodeId c : g.children(j))
                        if (skeleton.insert(c).second)
                            todo.push_back(c);
                }
                const size_t before = skins.size();
                for (NodeId id : g.nodes())
                    if (dynamic_cast<const SkinClusterNode*>(g.node(id)))
                        for (const skin::Influence& i : skin::influences(g, id))
                            if (skeleton.contains(i.joint))
                            {
                                addSkin(id);
                                break;
                            }
                if (skins.size() == before)
                    throw CommandError("goToBindPose: no skin is bound to " + n->path() + "'s skeleton");
            }
            // Each joint once, from the first skin that has it, parents before children.
            std::unordered_set<NodeId> seen;
            std::vector<skin::Influence> infs;
            for (NodeId sk : skins)
                for (const skin::Influence& i : skin::influences(g, sk))
                    if (i.joint != kNoNode && seen.insert(i.joint).second)
                        infs.push_back(i);
            std::vector<std::pair<int, const skin::Influence*>> order;
            for (const auto& i : infs)
            {
                int depth = 0;
                for (NodeId p = g.parent(i.joint); p != kNoNode; p = g.parent(p))
                    ++depth;
                order.push_back({depth, &i});
            }
            std::stable_sort(order.begin(), order.end(), [](auto& x, auto& y) { return x.first < y.first; });
            for (auto& [depth, i] : order)
            {
                g.evaluate();
                glm::dmat4 bind = glm::inverse(g.node(i->link)->as<glm::dmat4>(SkinInfluenceNode::kBindPreMatrix));
                glm::dmat4 parent = g.node(i->joint)->as<glm::dmat4>(Transform::kParentMatrix);
                guarded([&] { Transform::setLocalMatrix(g, i->joint, glm::inverse(parent) * bind); return 0; });
            }
            return nullptr;
        },
    });
}
} // namespace

// ------------------------------------------------------------------------------------------------ registration

/** Points a duplicated mesh's joint and handle links at the copies of the joints duplicated with it. */
static void linkCopiedJoints(Graph& g, const std::unordered_map<NodeId, NodeId>& copied)
{
    for (const auto& [from, to] : copied)
    {
        const Node* mesh = g.node(to);
        if (!mesh || !mesh->type().isA("mesh") || instancing::instanceParent(g, to) != kNoNode)
            continue;
        for (NodeId mod : modifiers::stack(g, to))
            for (const char* attr : {"influences", "handles"})
            {
                const int links = g.node(mod)->type().attrIndex(attr);
                auto link = links < 0 ? std::nullopt : g.source({mod, links, -1});
                while (link && dynamic_cast<const SkinInfluenceNode*>(g.node(link->node)))
                {
                    const PlugRef matrix{link->node, SkinInfluenceNode::kMatrix, -1};
                    if (auto joint = g.source(matrix))
                        if (const auto it = copied.find(joint->node); it != copied.end())
                        {
                            joint->node = it->second;
                            g.connect(*joint, matrix, true);
                        }
                    link = g.source({link->node, SkinInfluenceNode::kPrevious, -1});
                }
            }
    }
}

/** Drops the automatic weights warning of a mesh whose skinCluster has gone. */
static void clearUnskinned(Graph& g)
{
    std::vector<NodeId> gone;
    for (const diagnostics::Issue& i : diagnostics::issues())
        if (i.source == "skinWeights" && g.node(i.node) && skin::find(g, i.node) == kNoNode)
            gone.push_back(i.node);
    for (NodeId mesh : gone)
        diagnostics::clear("skinWeights", mesh);
}

void registerSkinTypes()
{
    if (types::find("skinCluster"))
        return;
    duplicate::addFixup(linkCopiedJoints);
    data::registerKind("skinWeights", &SkinWeights::fromJson);
    data::registerKind("skinLayers", &SkinLayers::fromJson);

    NodeType inf;
    inf.name = "skinInfluence";
    inf.ownAttrs = {
        {.name = "matrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrHidden,
         .doc = "The joint's worldMatrix."},
        {.name = "bindPreMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Inverse of the joint's world matrix at bind time."},
        {.name = "index", .type = PlugType::Int, .defaultValue = int64_t(0), .flags = AttrInput | AttrStorable,
         .doc = "Influence id the weights refer to.", .minValue = 0.0},
        {.name = "lockWeights", .type = PlugType::Bool, .defaultValue = false, .flags = AttrInput | AttrStorable,
         .doc = "Painting and normalizing leave this influence's weights alone."},
        {.name = "previous", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrHidden,
         .doc = "The link before this one."},
        {.name = "link", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrOutput | AttrHidden,
         .doc = "This influence plus everything before it."},
    };
    inf.create = [] { return std::make_unique<SkinInfluenceNode>(); };
    types::registerType(std::move(inf));

    NodeType sc;
    sc.name = "skinCluster";
    sc.icon = "topology-star";
    sc.doc = "Deforms the mesh by its bound joints, each point following its joint weights. Made by Bind Skin. Paint the "
             "weights to shape how it bends.";
    sc.ownAttrs = {
        {.name = "inMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrInput | AttrHidden},
        {.name = "enabled", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable | AttrKeyable,
         .doc = "Turn skinning off without unbinding."},
        {.name = "envelope", .type = PlugType::Float, .defaultValue = 1.0, .flags = AttrInput | AttrStorable | AttrKeyable,
         .doc = "Blend between the bind shape (0) and the skinned shape (1).", .minValue = 0.0, .maxValue = 1.0},
        {.name = "skinningMethod", .type = PlugType::Enum, .defaultValue = int64_t(0), .flags = AttrInput | AttrStorable | AttrChannelBox,
         .enumNames = {"linear", "dualQuaternion", "centresOfRotation", "directDeltaMush"},
         .doc = "Unreal skins linearly. Dual quaternion keeps volume at twists. Centres of rotation keeps volume without dual "
 "quaternion bulges. Direct delta mush smooths like a delta mush in one pass. The last three export as linear "
                "weights fitted to them (bakeSkinWeights)."},
        {.name = "normalizeWeights", .type = PlugType::Bool, .defaultValue = true, .flags = AttrInput | AttrStorable,
         .doc = "Divide by each point's weight sum when skinning."},
        {.name = "maxInfluences", .type = PlugType::Int, .defaultValue = int64_t(4), .flags = AttrInput | AttrStorable,
         .doc = "Influences per point kept by binding, painting and pruning.", .minValue = 1.0},
        {.name = "geomMatrix", .type = PlugType::Matrix, .defaultValue = glm::dmat4(1.0), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "The mesh's world matrix at bind time."},
        {.name = "weights", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Per-point weights."},
        {.name = "influences", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrHidden,
         .doc = "The last skinInfluence link."},
        {.name = "outMesh", .type = PlugType::Mesh, .defaultValue = MeshPtr(), .flags = AttrOutput | AttrHidden},
        {.name = "ddmIterations", .type = PlugType::Int, .defaultValue = int64_t(20), .flags = AttrInput | AttrStorable,
         .doc = "Direct delta mush smoothing passes. More spreads the smoothing further.", .minValue = 0.0},
        {.name = "ddmSmoothStep", .type = PlugType::Float, .defaultValue = 0.5, .flags = AttrInput | AttrStorable,
         .doc = "Direct delta mush: how far each pass moves toward the neighbours, 0 to 1.", .minValue = 0.0, .maxValue = 1.0},
        {.name = "corSigma", .type = PlugType::Float, .defaultValue = 0.1, .flags = AttrInput | AttrStorable,
         .doc = "Centres of rotation: how alike two points' weights must be to share a centre.", .minValue = 0.0},
        {.name = "exportWeights", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Linear weights fitted by bakeSkinWeights keep=true, exported in place of fitting at export time."},
        {.name = "weightLayers", .type = PlugType::Data, .defaultValue = DataPtr(), .flags = AttrInput | AttrStorable | AttrHidden,
         .doc = "Weight layers whose composite is the weights (see skinLayers)."},
    };
    sc.create = [] {
        auto n = std::make_unique<SkinClusterNode>();
        n->inAttr = SkinClusterNode::kInMesh;
        n->enabledAttr = SkinClusterNode::kEnabled;
        n->outAttr = SkinClusterNode::kOutMesh;
        n->apply = [](const geo::Mesh& m, const Node&) { return m; };
        return n;
    };
    types::registerType(std::move(sc));
}

void registerSkinCommands()
{
    static bool listening = false;
    if (!listening)
    {
        listening = true;
        Graph& g = Graph::current();
        g.addListener([&g](Change c, NodeId) {
            if (c == Change::Deleted)
                clearUnskinned(g);
        });
    }
    registerSkinCommandsImpl();
    skinpaint::registerCommands();
    weightproxy::registerCommands();
    skinio::registerCommands();
}
} // namespace lila::scene
