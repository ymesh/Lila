#include "learn/Checks.h"

#include "core/Paths.h"
#include "geo/Mesh.h"
#include "ops/Command.h"
#include "scene/Graph.h"
#include "scene/MeshNodes.h"
#include "scene/Node.h"
#include "scene/Transform.h"
#include "learn/Ghosts.h"
#include "uv/Metrics.h"
#include "uv/Uv.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <unordered_map>

namespace lila::learn::checks
{
using namespace lila::scene;

namespace
{
std::vector<Node*> meshes()
{
    Graph& g = Graph::current();
    std::vector<Node*> out;
    for (NodeId id : g.nodes())
        if (Node* n = g.node(id); n && n->type().isA("mesh"))
            out.push_back(n);
    return out;
}

MeshPtr meshOf(Node* n)
{
    try
    {
        return n->as<MeshPtr>(MeshNode::kOutMesh);
    }
    catch (const std::exception&)
    {
        return nullptr;
    }
}

/** The named mesh when it exists, else every mesh. */
std::vector<Node*> candidates(const json& params)
{
    const std::string name = params.value("node", std::string());
    if (!name.empty())
        if (Node* n = Graph::current().find(name); n && n->type().isA("mesh"))
            return {n};
    return meshes();
}

std::string uvSetOf(const json& params)
{
    const std::string s = params.value("uvSet", std::string());
    return s.empty() ? uv::currentUvSet() : s;
}

bool hasUvLayer(const geo::Mesh& m, const std::string& set)
{
    const geo::Attribute* a = m.cornerAttrs().find(set);
    if (!a)
        return false;
    // A layer of all-zero uvs is no unwrap at all.
    if (a->type() != geo::AttrType::Float2)
        return false;
    for (const glm::vec2& v : a->values<glm::vec2>())
        if (v.x != 0.0f || v.y != 0.0f)
            return true;
    return false;
}

/** Runs one test per candidate mesh; the passing one, else the best score. */
template <class Fn> Result best(const Check& c, Fn&& test)
{
    Result r;
    r.id = c.id;
    std::vector<Node*> nodes = candidates(c.params);
    if (nodes.empty())
    {
        r.detail = "no mesh in the scene";
        return r;
    }
    Graph::current().evaluate();
    bool any = false;
    for (Node* n : nodes)
    {
        MeshPtr m = meshOf(n);
        if (!m)
            continue;
        Result t = test(*m);
        t.id = c.id;
        t.node = n->name();
        if (!any || t.pass > r.pass || (t.pass == r.pass && t.score > r.score))
            r = t;
        any = true;
        if (r.pass)
            break;
    }
    if (!any)
        r.detail = "no mesh with geometry";
    return r;
}

/** Texel density in px per world cm at a texture resolution, over every live face. */
double worldTexelDensity(const glm::dmat3& linear, const geo::Mesh& m, const std::string& set, double resolution)
{
    std::vector<geo::Index> faces;
    for (geo::Index f = 0; f < m.faceCapacity(); ++f)
        if (m.faceValid(f))
            faces.push_back(f);
    return uv::texelDensity(m, set, faces, resolution, linear);
}

double worldTexelDensity(Node* n, const geo::Mesh& m, const std::string& set, double resolution)
{
    return worldTexelDensity(glm::dmat3(n->as<glm::dmat4>(Transform::kWorldMatrix)), m, set, resolution);
}

double closeness(double value, double lo, double hi)
{
    if (value >= lo && value <= hi)
        return 1.0;
    const double span = std::max(1.0, hi - lo);
    const double off = value < lo ? lo - value : value - hi;
    return std::clamp(1.0 - off / (span + std::max(std::abs(lo), std::abs(hi))), 0.0, 0.99);
}

bool jsonClose(const json& a, const json& b, double tol)
{
    if (a.is_number() && b.is_number())
        return std::abs(a.get<double>() - b.get<double>()) <= tol;
    if (a.is_array() && b.is_array())
    {
        if (a.size() != b.size())
            return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (!jsonClose(a[i], b[i], tol))
                return false;
        return true;
    }
    if (a.is_boolean() && b.is_number())
        return (a.get<bool>() ? 1.0 : 0.0) == b.get<double>();
    if (a.is_number() && b.is_boolean())
        return jsonClose(b, a, tol);
    return a == b;
}

Result failed(const Check& c, std::string why)
{
    Result r;
    r.id = c.id;
    r.error = true;
    r.detail = std::move(why);
    return r;
}

std::string fmtNum(double v)
{
    std::string s = std::format("{:.3f}", v);
    while (!s.empty() && s.back() == '0')
        s.pop_back();
    if (!s.empty() && s.back() == '.')
        s.pop_back();
    return s;
}
} // namespace

std::vector<std::string> types()
{
    return {"meshExists", "faceCount", "hasUVs", "uvStretch", "uvOverlap", "texelDensity", "materialAssigned", "attribute", "nodeExists", "validation", "shape"};
}

namespace
{
/** Points along a wireframe's edges, about `spacing` apart, plus its points. */
std::vector<glm::dvec3> sampleEdges(const std::vector<glm::dvec3>& pts, const std::vector<uint32_t>& edges, double spacing)
{
    // Checks run as the learner works, so a dense mesh gets coarser samples rather than a slow check.
    double total = 0.0;
    for (size_t e = 0; e + 1 < edges.size(); e += 2)
        total += glm::length(pts[edges[e + 1]] - pts[edges[e]]);
    spacing = std::max(spacing, total / 40000.0);
    std::vector<glm::dvec3> out = pts;
    for (size_t e = 0; e + 1 < edges.size(); e += 2)
    {
        const glm::dvec3 a = pts[edges[e]], b = pts[edges[e + 1]];
        const int n = std::min(200, int(glm::length(b - a) / std::max(1e-9, spacing)));
        for (int i = 1; i < n; ++i)
            out.push_back(glm::mix(a, b, double(i) / n));
    }
    return out;
}

/** The 95th percentile of each point's distance to the nearest of `to`, capped at `cap`, found through a grid of cell `cell`. */
/** Points bucketed in cubes of `cell`, for nearest-point queries within a cell or two. */
struct PointGrid
{
    double cell = 1.0;
    std::unordered_map<int64_t, std::vector<uint32_t>> buckets;

    int64_t key(const glm::dvec3& p, int dx = 0, int dy = 0, int dz = 0) const
    {
        const int64_t x = int64_t(std::floor(p.x / cell)) + dx, y = int64_t(std::floor(p.y / cell)) + dy, z = int64_t(std::floor(p.z / cell)) + dz;
        return (x * 73856093) ^ (y * 19349663) ^ (z * 83492791);
    }

    void build(const std::vector<glm::dvec3>& pts, double c)
    {
        cell = c;
        buckets.clear();
        for (uint32_t i = 0; i < pts.size(); ++i)
            buckets[key(pts[i])].push_back(i);
    }
};

double percentile95(const std::vector<glm::dvec3>& from, const std::vector<glm::dvec3>& to, const PointGrid& grid, double cap)
{
    if (from.empty() || to.empty())
        return cap;
    auto key = [&grid](const glm::dvec3& p, int dx, int dy, int dz) { return grid.key(p, dx, dy, dz); };
    std::vector<double> d;
    d.reserve(from.size());
    for (const glm::dvec3& p : from)
    {
        double best = cap;
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz)
                    if (auto it = grid.buckets.find(key(p, dx, dy, dz)); it != grid.buckets.end())
                        for (uint32_t i : it->second)
                            best = std::min(best, glm::length(to[i] - p));
        d.push_back(best);
    }
    const size_t k = std::min(d.size() - 1, size_t(std::floor(0.95 * double(d.size() - 1))));
    std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(k), d.end());
    return d[k];
}

struct ShapeTarget
{
    std::vector<glm::dvec3> samples;
    PointGrid grid;
    double diag = 1.0;
};

struct ShapeCandidate
{
    std::string name;
    MeshPtr mesh;
    glm::dmat4 world{1.0};
};

glm::dvec3 centroidOf(const std::vector<glm::dvec3>& v)
{
    glm::dvec3 s(0.0);
    for (const glm::dvec3& p : v)
        s += p;
    return v.empty() ? s : s / double(v.size());
}

/**
 * Main-thread half of a shape check: the step's ghost of the mesh (read and sampled once, then cached) and the learner's
 * candidate meshes as immutable snapshots. False, with `done` set, when there is nothing to compare.
 */
bool prepareShape(const Check& c, const Lesson* lesson, const Step* step, std::shared_ptr<const ShapeTarget>& target,
                  std::vector<ShapeCandidate>& cands, Result& done)
{
    done = Result{};
    done.id = c.id;
    if (!lesson || !step)
    {
        done = failed(c, "a shape check needs its lesson's ghosts");
        return false;
    }
    const std::string name = c.params.value("node", std::string());
    const bool anywhere = c.params.value("anywhere", true);
    const double tolShare = c.params.value("tolerance", 0.05);

    static std::map<std::string, std::shared_ptr<const ShapeTarget>> cache;
    const std::string ghostFile = paths::toUtf8(lesson->resolve(ghosts::besideCheckpoint(step->endCheckpoint)));
    std::error_code tec;
    const auto stamp = std::filesystem::last_write_time(paths::fromUtf8(ghostFile), tec).time_since_epoch().count();
    const std::string cacheKey = std::format("{}|{}|{}|{}|{}", ghostFile, stamp, name, tolShare, anywhere);
    auto cached = cache.find(cacheKey);
    if (cached == cache.end())
    {
        std::vector<ghosts::Mesh> meshes;
        try
        {
            meshes = ghosts::read(paths::fromUtf8(ghostFile));
        }
        catch (const std::exception&)
        {
            done = failed(c, "the lesson has no ghost for this step");
            return false;
        }
        auto it = std::ranges::find_if(meshes, [&](const ghosts::Mesh& m) { return m.name == name; });
        if (it == meshes.end())
        {
            done = failed(c, "the step's ghost has no mesh " + name);
            return false;
        }
        auto t = std::make_shared<ShapeTarget>();
        std::vector<glm::dvec3> want(it->points.begin(), it->points.end());
        glm::dvec3 lo(1e300), hi(-1e300);
        for (const glm::dvec3& p : want)
            lo = glm::min(lo, p), hi = glm::max(hi, p);
        t->diag = std::max(1e-6, glm::length(hi - lo));
        t->samples = sampleEdges(want, it->edges, t->diag / 100.0);
        if (anywhere)
        {
            const glm::dvec3 cw = centroidOf(t->samples);
            for (glm::dvec3& p : t->samples)
                p -= cw;
        }
        t->grid.build(t->samples, tolShare * t->diag);
        if (cache.size() > 16)
            cache.clear();
        cached = cache.emplace(cacheKey, std::move(t)).first;
    }
    target = cached->second;

    std::vector<Node*> nodes = candidates(c.params);
    if (nodes.empty())
    {
        done.detail = "no mesh in the scene";
        return false;
    }
    Graph::current().evaluate();
    cands.clear();
    for (Node* n : nodes)
        if (MeshPtr m = meshOf(n))
            cands.push_back({n->name(), m, n->as<glm::dmat4>(Transform::kWorldMatrix)});
    if (cands.empty())
    {
        done.detail = "no mesh with geometry";
        return false;
    }
    return true;
}

/** The comparison itself, on snapshots only, so it can run on any thread. */
Result computeShape(const Check& c, const ShapeTarget& target, const std::vector<ShapeCandidate>& cands)
{
    const bool anywhere = c.params.value("anywhere", true);
    const double diag = target.diag;
    const double tol = c.params.value("tolerance", 0.05) * diag;
    Result r;
    r.id = c.id;
    bool any = false;
    for (const ShapeCandidate& cand : cands)
    {
        const geo::Mesh& m = *cand.mesh;
        std::vector<glm::dvec3> pts(m.pointCapacity(), glm::dvec3(0.0));
        std::vector<glm::dvec3> used;
        for (geo::Index p = 0; p < m.pointCapacity(); ++p)
            if (m.pointValid(p))
            {
                pts[p] = glm::dvec3(cand.world * glm::dvec4(m.position(p), 1.0));
                used.push_back(pts[p]);
            }
        std::vector<uint32_t> edges;
        for (geo::Index e = 0; e < m.edgeCapacity(); ++e)
            if (m.edgeValid(e))
                edges.push_back(m.edgePoint(e, 0)), edges.push_back(m.edgePoint(e, 1));
        std::vector<glm::dvec3> have = sampleEdges(pts, edges, diag / 100.0);
        // sampleEdges starts from every point slot; keep the live ones and the edge samples.
        have.erase(have.begin(), have.begin() + std::ptrdiff_t(pts.size()));
        have.insert(have.end(), used.begin(), used.end());
        if (anywhere)
        {
            const glm::dvec3 ch = centroidOf(have);
            for (glm::dvec3& p : have)
                p -= ch;
        }
        const double cap = 4.0 * tol;
        PointGrid haveGrid;
        haveGrid.build(have, tol);
        const double off = std::max(percentile95(have, target.samples, target.grid, cap), percentile95(target.samples, have, haveGrid, cap));
        Result t;
        t.id = c.id;
        t.node = cand.name;
        t.pass = off <= tol;
        t.score = t.pass ? 1.0 : std::clamp(1.0 - (off - tol) / (cap - tol), 0.0, 0.99);
        t.detail = std::format("off by {}% of its size, allowed {}%", int(std::round(100.0 * off / diag)),
                               int(std::round(100.0 * tol / diag)));
        if (!any || t.pass > r.pass || (t.pass == r.pass && t.score > r.score))
            r = t;
        any = true;
        if (r.pass)
            break;
    }
    return r;
}

Result shapeCheck(const Check& c, const Lesson* lesson, const Step* step)
{
    std::shared_ptr<const ShapeTarget> target;
    std::vector<ShapeCandidate> cands;
    Result done;
    if (!prepareShape(c, lesson, step, target, cands, done))
        return done;
    return computeShape(c, *target, cands);
}
} // namespace

std::string typeLabel(const std::string& type)
{
    static const std::map<std::string, std::string> names = {
        {"meshExists", "Mesh exists"},         {"faceCount", "Face count"},         {"hasUVs", "Has UVs"},
        {"uvStretch", "UV stretch"},           {"uvOverlap", "UV overlap"},         {"texelDensity", "Texel density"},
        {"materialAssigned", "Material assigned"}, {"attribute", "Attribute value"}, {"nodeExists", "Node of a type exists"},
        {"validation", "Validation passes"},   {"shape", "Shape matches"}};
    auto it = names.find(type);
    return it == names.end() ? type : it->second;
}

std::string label(const Check& c)
{
    const json& p = c.params;
    const std::string node = p.value("node", std::string());
    const std::string on = node.empty() ? std::string() : " on " + node;
    if (c.type == "meshExists")
        return node.empty() ? "A mesh exists" : "Mesh " + node + " exists";
    if (c.type == "faceCount")
        return std::format("Face count {} to {}{}", p.value("min", 0), p.value("max", 0), on);
    if (c.type == "hasUVs")
        return "Has UVs" + on;
    if (c.type == "uvStretch")
        return std::format("UV stretch under {}{}", fmtNum(p.value("max", 0.25)), on);
    if (c.type == "uvOverlap")
        return p.value("maxFaces", 0) == 0 ? "No overlapping UVs" + on : std::format("At most {} overlapping UV faces{}", p.value("maxFaces", 0), on);
    if (c.type == "materialAssigned")
    {
        const std::string mat = p.value("material", std::string());
        return (mat.empty() ? std::string("A material is assigned") : "Material " + mat + " is assigned") + on;
    }
    if (c.type == "attribute")
        return p.value("plug", std::string("?")) + " is " + p.value("value", json()).dump();
    if (c.type == "nodeExists")
        return "A " + p.value("type", std::string("?")) + " exists";
    if (c.type == "validation")
        return "Validation reports no issues";
    if (c.type == "texelDensity")
        return std::format("Texel density {} to {} px/cm{}", fmtNum(p.value("min", 0.0)), fmtNum(p.value("max", 0.0)), on);
    if (c.type == "shape")
        return std::format("Shape matches{} (within {}%)", on, int(std::round(100.0 * p.value("tolerance", 0.05))));
    return c.type;
}

Result evaluate(const Check& c)
{
    const json& p = c.params;
    try
    {
        if (c.type == "meshExists")
        {
            Result r;
            r.id = c.id;
            const std::string node = p.value("node", std::string());
            if (!node.empty())
            {
                Node* n = Graph::current().find(node);
                r.pass = n && n->type().isA("mesh");
                // A learner's mesh under another name still counts when it is the only kind of thing asked for.
                if (!r.pass && !meshes().empty())
                {
                    r.pass = true;
                    r.node = meshes().front()->name();
                }
                r.detail = r.pass ? "found" : "no mesh yet";
            }
            else
            {
                const int want = p.value("min", 1);
                const int have = int(meshes().size());
                r.pass = have >= want;
                r.detail = std::format("{} of {} meshes", have, want);
                r.score = want > 0 ? std::min(1.0, double(have) / want) : 1.0;
            }
            if (r.pass)
                r.score = 1.0;
            return r;
        }
        if (c.type == "faceCount")
        {
            const int lo = p.value("min", 0), hi = p.value("max", 1 << 30);
            return best(c, [&](const geo::Mesh& m) {
                Result r;
                const int f = int(m.numFaces());
                r.pass = f >= lo && f <= hi;
                r.score = closeness(f, lo, hi);
                r.detail = std::format("{} faces, wanted {} to {}", f, lo, hi);
                return r;
            });
        }
        if (c.type == "hasUVs")
        {
            const std::string set = uvSetOf(p);
            return best(c, [&](const geo::Mesh& m) {
                Result r;
                r.pass = hasUvLayer(m, set);
                r.score = r.pass ? 1.0 : 0.0;
                r.detail = r.pass ? "has UVs" : "no UVs in " + set;
                return r;
            });
        }
        if (c.type == "uvStretch")
        {
            const std::string set = uvSetOf(p);
            const double maxStretch = p.value("max", 0.25);
            return best(c, [&](const geo::Mesh& m) {
                Result r;
                if (!hasUvLayer(m, set))
                {
                    r.detail = "no UVs";
                    return r;
                }
                const auto d = uv::faceDistortion(m, set);
                const uv::DistortionSummary s = uv::summarize(m, d);
                r.pass = s.meanAngle <= maxStretch && s.folded == 0;
                r.score = r.pass ? 1.0 : std::clamp(maxStretch / std::max(1e-6, s.meanAngle), 0.0, 0.99);
                r.detail = std::format("stretch {}, wanted under {}{}", fmtNum(s.meanAngle), fmtNum(maxStretch),
                                       s.folded ? std::format(", {} flipped faces", s.folded) : std::string());
                return r;
            });
        }
        if (c.type == "uvOverlap")
        {
            const std::string set = uvSetOf(p);
            const size_t allowed = size_t(std::max(0, p.value("maxFaces", 0)));
            return best(c, [&](const geo::Mesh& m) {
                Result r;
                if (!hasUvLayer(m, set))
                {
                    r.detail = "no UVs";
                    return r;
                }
                std::vector<uint8_t> flags;
                const size_t n = uv::overlappingFaces(m, set, flags);
                r.pass = n <= allowed;
                r.score = r.pass ? 1.0 : std::clamp(1.0 - double(n - allowed) / std::max<double>(1, m.numFaces()), 0.0, 0.99);
                r.detail = std::format("{} overlapping faces", n);
                return r;
            });
        }
        if (c.type == "validation")
        {
            Result r;
            r.id = c.id;
            json call = json::object();
            if (p.contains("validators") && p["validators"].is_array())
                call["args"] = p["validators"];
            const json counts = ops::execute("validate", call);
            const std::string severity = p.value("severity", std::string("warning"));
            int found = counts.value("error", 0);
            if (severity != "error")
                found += counts.value("warning", 0);
            if (severity == "info")
                found += counts.value("info", 0);
            r.pass = found == 0;
            r.score = r.pass ? 1.0 : 1.0 / (1.0 + found);
            r.detail = found == 1 ? "1 issue in Validation" : std::format("{} issues in Validation", found);
            return r;
        }
        if (c.type == "texelDensity")
        {
            const std::string set = uvSetOf(p);
            const double lo = p.value("min", 0.0), hi = p.value("max", 1e12), res = p.value("resolution", 1024.0);
            Result r;
            r.id = c.id;
            Graph::current().evaluate();
            bool any = false;
            for (Node* n : candidates(p))
            {
                MeshPtr m = meshOf(n);
                if (!m || !hasUvLayer(*m, set))
                    continue;
                const double d = worldTexelDensity(n, *m, set, res);
                Result t;
                t.id = c.id;
                t.node = n->name();
                t.pass = d >= lo && d <= hi;
                t.score = closeness(d, lo, hi);
                t.detail = std::format("{} px/cm at {}, wanted {} to {}", fmtNum(d), int(res), fmtNum(lo), fmtNum(hi));
                if (!any || t.pass > r.pass || (t.pass == r.pass && t.score > r.score))
                    r = t;
                any = true;
                if (r.pass)
                    break;
            }
            if (!any)
                r.detail = "no mesh with UVs";
            return r;
        }
        if (c.type == "materialAssigned")
        {
            const std::string want = p.value("material", std::string());
            Result r;
            r.id = c.id;
            std::vector<Node*> nodes = candidates(p);
            if (nodes.empty())
            {
                r.detail = "no mesh in the scene";
                return r;
            }
            for (Node* n : nodes)
            {
                const json slots = ops::execute("listMaterials", {{"args", {n->path()}}});
                for (const json& o : slots)
                    for (const json& s : o.value("slots", json::array()))
                        if (s.value("material", false) && (want.empty() || s.value("slot", std::string()) == want))
                        {
                            r.pass = true;
                            r.score = 1.0;
                            r.node = n->name();
                            r.detail = "material " + s.value("slot", std::string());
                            return r;
                        }
            }
            r.detail = want.empty() ? "no material assigned" : want + " not assigned";
            return r;
        }
        if (c.type == "attribute")
        {
            Result r;
            r.id = c.id;
            const std::string plug = p.value("plug", std::string());
            if (plug.empty())
                return failed(c, "attribute check without a plug");
            json value;
            try
            {
                value = ops::execute("getAttr", {{"args", {plug}}});
            }
            catch (const std::exception&)
            {
                r.detail = plug + " not found";
                return r;
            }
            r.pass = jsonClose(value, p.value("value", json()), p.value("tolerance", 1e-3));
            r.score = r.pass ? 1.0 : 0.0;
            r.detail = plug + " is " + value.dump();
            return r;
        }
        if (c.type == "nodeExists")
        {
            Result r;
            r.id = c.id;
            const std::string type = p.value("type", std::string());
            const int want = p.value("min", 1);
            int have = 0;
            Graph& g = Graph::current();
            for (NodeId id : g.nodes())
                if (Node* n = g.node(id); n && n->type().isA(type))
                    ++have;
            r.pass = have >= want;
            r.score = r.pass ? 1.0 : (want > 0 ? double(have) / want : 0.0);
            r.detail = std::format("{} {}", have, type);
            return r;
        }
        return failed(c, "unknown check type '" + c.type + "'");
    }
    catch (const std::exception& e)
    {
        return failed(c, e.what());
    }
}

bool structural(const Check& c)
{
    return c.type == "meshExists" || c.type == "hasUVs" || c.type == "materialAssigned" || c.type == "nodeExists" || c.type == "validation";
}

std::vector<Result> evaluate(const Step& step, bool structuralOnly, const Lesson* lesson)
{
    std::vector<Result> out;
    for (const Check& c : step.checks)
        if (c.state == "accepted" && (!structuralOnly || structural(c)))
            out.push_back(c.type == "shape" ? shapeCheck(c, lesson, &step) : evaluate(c));
    return out;
}

std::function<Result()> deferred(const Check& c, const Lesson* lesson, const Step* step)
{
    if (c.type != "shape")
        return {};
    std::shared_ptr<const ShapeTarget> target;
    auto cands = std::make_shared<std::vector<ShapeCandidate>>();
    Result done;
    if (!prepareShape(c, lesson, step, target, *cands, done))
        return [done] { return done; };
    return [c, target, cands] { return computeShape(c, *target, *cands); };
}

bool allPass(const std::vector<Result>& results)
{
    return std::ranges::all_of(results, [](const Result& r) { return r.pass; });
}

json summarize()
{
    return summarizeDeferred()();
}

std::function<json()> summarizeDeferred()
{
    struct Entry
    {
        std::string name;
        MeshPtr mesh;
        glm::dmat3 linear{1.0};
        json e;
    };
    std::vector<Entry> entries;
    Graph& g = Graph::current();
    g.evaluate();
    const std::string set = uv::currentUvSet();
    for (Node* n : meshes())
    {
        MeshPtr m = meshOf(n);
        json e = {{"faces", m ? int(m->numFaces()) : 0}, {"uvs", m && hasUvLayer(*m, set)}};
        json mats = json::array();
        try
        {
            for (const json& o : ops::execute("listMaterials", {{"args", {n->path()}}}))
                for (const json& s : o.value("slots", json::array()))
                    if (s.value("material", false))
                        mats.push_back(s.value("slot", std::string()));
        }
        catch (const std::exception&)
        {
        }
        e["materials"] = mats;
        entries.push_back({n->name(), m, glm::dmat3(n->as<glm::dmat4>(Transform::kWorldMatrix)), std::move(e)});
    }
    return [entries = std::move(entries), set]() mutable {
        tbb::parallel_for(size_t(0), entries.size(), [&](size_t i) {
            Entry& entry = entries[i];
            const MeshPtr& m = entry.mesh;
            json& e = entry.e;
            if (m)
            {
                // Tells a reshaped mesh (moved points, same counts) from an untouched one.
                uint64_t h = 1469598103934665603ull;
                for (geo::Index p = 0; p < m->pointCapacity(); ++p)
                    if (m->pointValid(p))
                        for (int k = 0; k < 3; ++k)
                        {
                            const int64_t q = int64_t(std::llround(m->position(p)[k] * 1000.0));
                            for (int b = 0; b < 8; ++b)
                            {
                                h ^= uint64_t(q >> (8 * b)) & 0xff;
                                h *= 1099511628211ull;
                            }
                        }
                e["hash"] = std::format("{:016x}", h);
            }
            if (m && e.value("uvs", false))
            {
                std::vector<uint8_t> flags;
                e["overlaps"] = uv::overlappingFaces(*m, set, flags);
                e["texel"] = worldTexelDensity(entry.linear, *m, set, 1024.0);
                e["stretch"] = uv::summarize(*m, uv::faceDistortion(*m, set)).meanAngle;
            }
        });
        json out = {{"meshes", json::object()}};
        for (Entry& entry : entries)
            out["meshes"][entry.name] = std::move(entry.e);
        return out;
    };
}

std::vector<Check> suggest(const json& before, const json& after, const std::vector<Call>& calls)
{
    std::vector<Check> out;
    int next = 1;
    auto add = [&](std::string type, json params) {
        Check c;
        c.id = std::format("c{}", next++);
        c.type = std::move(type);
        c.params = std::move(params);
        c.state = "suggested";
        out.push_back(std::move(c));
    };
    const json bm = before.is_object() ? before.value("meshes", json::object()) : json::object();
    const json am = after.is_object() ? after.value("meshes", json::object()) : json::object();

    std::set<std::string> uvTouched, matTouched;
    bool anyUvCommand = false, anyMaterialCommand = false;
    for (const Call& c : calls)
    {
        anyUvCommand = anyUvCommand || c.command.starts_with("uv");
        anyMaterialCommand = anyMaterialCommand || c.command.find("aterial") != std::string::npos;
    }

    for (auto& [name, a] : am.items())
    {
        const bool created = !bm.contains(name);
        const json b = created ? json::object() : bm[name];
        const int faces = a.value("faces", 0);
        if (created)
            add("meshExists", {{"node", name}});
        // A new or reshaped mesh in a modelling step: its form against the step's ghost.
        if (!anyUvCommand && !anyMaterialCommand && (created || b.value("faces", -1) != faces || a.value("hash", std::string()) != b.value("hash", std::string())))
            add("shape", {{"node", name}, {"tolerance", 0.05}, {"anywhere", true}});
        if (created || b.value("faces", -1) != faces)
        {
            // A third either side: room for the learner's own take without accepting something else entirely.
            int lo = std::max(1, int(std::floor(faces * 0.67)));
            int hi = std::max(lo, int(std::ceil(faces * 1.5)));
            // The count before the step must not pass, or the step ticks before the learner does anything.
            if (const int had = b.value("faces", -1); had >= 0)
            {
                if (faces > had)
                    lo = std::max(lo, had + 1);
                else if (faces < had)
                    hi = std::min(hi, had - 1);
            }
            add("faceCount", {{"node", name}, {"min", lo}, {"max", hi}});
        }
        // Primitives arrive with UVs, so UV checks only follow a step that worked on UVs.
        if (a.value("uvs", false) && anyUvCommand && uvTouched.insert(name).second)
        {
            add("hasUVs", {{"node", name}});
            const double stretch = a.value("stretch", 0.0);
            add("uvStretch", {{"node", name}, {"max", std::max(0.1, std::ceil(stretch * 2.0 * 100.0) / 100.0)}});
            add("uvOverlap", {{"node", name}, {"maxFaces", a.value("overlaps", 0)}});
            if (const double texel = a.value("texel", 0.0); texel > 0.0)
                add("texelDensity", {{"node", name}, {"min", std::round(texel * 50.0) / 100.0}, {"max", std::round(texel * 200.0) / 100.0}, {"resolution", 1024}});
        }
        const json mats = a.value("materials", json::array());
        if (!mats.empty() && (anyMaterialCommand || mats != b.value("materials", json::array())) && matTouched.insert(name).second)
            add("materialAssigned", {{"node", name}, {"material", mats.front()}});
    }

    std::set<std::string> plugs;
    for (const Call& c : calls)
    {
        if (c.command != "setAttr")
            continue;
        const json args = c.call.value("args", json::array());
        if (args.size() >= 2 && args[0].is_string() && plugs.insert(args[0].get<std::string>()).second)
            add("attribute", {{"plug", args[0]}, {"value", args[1]}, {"tolerance", 1e-3}});
    }
    return out;
}
} // namespace lila::learn::checks
