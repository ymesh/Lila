#include "ops/Command.h"
#include "core/Log.h"
#include "core/Profile.h"
#include "core/Workspace.h"
#include "link/UnrealLink.h"
#include "scene/Anim.h"
#include "scene/Graph.h"
#include "scene/Rig.h"
#include "scene/Skin.h"
#include "scene/Take.h"
#include "scene/MeshCache.h"
#include "scene/MeshNodes.h"
#include "scene/Transform.h"
#include "nedo/FleshSettle.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <queue>

namespace lila::link
{
namespace
{
using scene::Graph;
using scene::NodeId;

fs::path resolveFolder(const std::string& s)
{
    fs::path p(s);
    if (p.is_relative())
        p = (Workspace::get().isOpen() ? Workspace::get().root() : fs::current_path()) / p;
    return p.lexically_normal();
}

/** Synchronous importAsset; returns the asset of the given class (a skeletal import also makes a skeleton and a physics
 *  asset, in no set order), or the first one when no class is given. */
std::string importInto(RpcClient& client, const fs::path& file, json mapping, json& log, const std::string& wantClass = {})
{
    RpcResult r = client.call("importAsset", importParams(file, mapping), importCallOptions());
    if (!r.ok)
        throw CommandError("exportMLDeformer: importing " + file.filename().string() + " failed: " + r.error);
    const json errors = r.result.value("errors", json::array());
    if (!errors.empty())
        throw CommandError("exportMLDeformer: importing " + file.filename().string() + ": " + errors.dump());
    for (const json& w : r.result.value("warnings", json::array()))
        log.push_back(w);
    const json assets = r.result.value("assets", json::array());
    if (assets.empty() || !assets[0].is_string())
        throw CommandError("exportMLDeformer: Unreal imported nothing from " + file.filename().string());
    if (!wantClass.empty())
        for (const json& asset : assets)
            if (asset.is_string())
                if (RpcResult info = client.call("assetInfo", {{"path", asset}}); info.ok && info.result.value("class", std::string()) == wantClass)
                    return asset.get<std::string>();
    return assets[0].get<std::string>();
}
/** The skin's joint matrices acting on world-space points in metres, by influence id. */
std::vector<glm::dmat4> jointMatrices(Graph& g, NodeId mesh, NodeId skin)
{
    const glm::dmat4 world = g.node(mesh)->as<glm::dmat4>(scene::Transform::kWorldMatrix);
    const glm::dmat4 toMesh = glm::inverse(world);
    std::vector<glm::dmat4> out = scene::skin::objectMatrices(g, skin);
    for (glm::dmat4& m : out)
    {
        m = world * m * toMesh;
        m[3] = glm::dvec4(glm::dvec3(m[3]) / 100.0, 1.0);
    }
    return out;
}

using JointWeights = std::vector<std::pair<uint32_t, float>>;

/** Tells points that are close through the air but far along the skin (two fingers) from true neighbours. */
class SkinDistance
{
public:
    SkinDistance(const std::vector<glm::vec3>& points, const std::vector<std::array<int, 3>>& tris, float slack)
        : mPoints(points), mSlack(slack), mNext(points.size()), mReach(points.size())
    {
        for (const auto& t : tris)
            for (size_t k = 0; k < 3; ++k)
            {
                mNext[size_t(t[k])].push_back(t[(k + 1) % 3]);
                mNext[size_t(t[k])].push_back(t[(k + 2) % 3]);
            }
    }
    /** True when the way along the skin isn't much longer than the straight line. */
    bool near(int a, int b)
    {
        const float limit = kDetour * glm::length(mPoints[size_t(a)] - mPoints[size_t(b)]) + mSlack;
        const std::vector<float>& reach = from(a);
        return reach[size_t(b)] <= limit;
    }

private:
    static constexpr float kDetour = 3.f;

    const std::vector<float>& from(int a)
    {
        std::vector<float>& reach = mReach[size_t(a)];
        if (!reach.empty())
            return reach;
        reach.assign(mPoints.size(), std::numeric_limits<float>::infinity());
        reach[size_t(a)] = 0.f;
        std::priority_queue<std::pair<float, int>, std::vector<std::pair<float, int>>, std::greater<>> open;
        open.push({0.f, a});
        while (!open.empty())
        {
            const auto [d, p] = open.top();
            open.pop();
            if (d > reach[size_t(p)])
                continue;
            for (int n : mNext[size_t(p)])
                if (const float to = d + glm::length(mPoints[size_t(n)] - mPoints[size_t(p)]); to < reach[size_t(n)])
                {
                    reach[size_t(n)] = to;
                    open.push({to, n});
                }
        }
        return reach;
    }

    const std::vector<glm::vec3>& mPoints;
    float mSlack = 0.f;
    std::vector<std::vector<int>> mNext;
    std::vector<std::vector<float>> mReach;
};

/** Whether the straight way from a place inside the mesh to a point on its skin leaves the mesh first. */
bool crossesGap(const nedo::DistanceGrid& sdf, const glm::vec3& from, const glm::vec3& to)
{
    // Stops short of the skin, where the distance is about zero.
    constexpr int kSteps = 12;
    for (int k = 0; k < kSteps - 1; ++k)
        if (sdf.sample(glm::mix(from, to, float(k) / float(kSteps))) > 0.f)
            return true;
    return false;
}

/**
 * The mesh points a place belongs to, nearest first. Inside the mesh only skin reached without crossing a gap counts: the
 * middle of a plump finger can be nearer the next finger's skin than its own.
 */
std::vector<std::pair<float, int>> ownPoints(const nedo::DistanceGrid& sdf, const std::vector<glm::vec3>& points, const glm::vec3& at, size_t count)
{
    std::vector<std::pair<float, int>> d(points.size());
    for (size_t p = 0; p < points.size(); ++p)
        d[p] = {glm::length(points[p] - at), int(p)};
    std::sort(d.begin(), d.end());
    std::vector<std::pair<float, int>> out;
    if (sdf.sample(at) < 0.f)
        for (size_t i = 0; i < d.size() && out.size() < count; ++i)
            if (!crossesGap(sdf, at, points[size_t(d[i].second)]))
                out.push_back(d[i]);
    if (out.empty())
        out.assign(d.begin(), d.begin() + std::ptrdiff_t(std::min(count, d.size())));
    return out;
}

/**
 * Splits the lattice where it bridges the gap between surfaces that only sit side by side, such as two fingers closer
 * than a cell. A tet across the gap becomes one copy per side, and each copy brings its own stand-ins for the other
 * side's nodes (virtual nodes, Molino et al. 2004). Returns, per node of the split lattice, the mesh point it belongs to,
 * as ~point for a stand-in.
 */
std::vector<int> splitBridges(nedo::TetLattice& lattice, const nedo::DistanceGrid& sdf, const std::vector<glm::vec3>& points, SkinDistance& skin)
{
    std::vector<int> nearest(lattice.points.size());
    tbb::parallel_for(size_t(0), nearest.size(), [&](size_t i) { nearest[i] = ownPoints(sdf, points, lattice.points[i], 1).front().second; });
    const auto nearestTo = [&](const glm::vec3& place) { return ownPoints(sdf, points, place, 1).front().second; };
    // Whether the straight way between two places leaves the mesh and comes back in through skin that isn't connected
    // nearby: the two faces of a gap.
    const auto bridges = [&](const glm::vec3& a, int nearA, const glm::vec3& b, int nearB) {
        constexpr int kSteps = 12;
        const auto at = [&](int k) { return glm::mix(a, b, float(k) / float(kSteps)); };
        int out = 0, in = kSteps;
        while (out <= kSteps && sdf.sample(at(out)) <= 0.f)
            ++out;
        if (out > kSteps)
            return false;
        while (in > out && sdf.sample(at(in)) <= 0.f)
            --in;
        const int leaves = out == 0 ? nearA : nearestTo(at(out - 1));
        const int enters = in == kSteps ? nearB : nearestTo(at(in + 1));
        return !skin.near(leaves, enters);
    };
    struct Copy
    {
        std::array<int, 4> nodes{};
        std::array<bool, 4> real{};
    };
    std::vector<Copy> copies;
    for (const auto& t : lattice.tets)
    {
        std::array<int, 4> side{0, 1, 2, 3};
        for (size_t a = 0; a < 4; ++a)
            for (size_t b = a + 1; b < 4; ++b)
                if (side[a] != side[b] &&
                    !bridges(lattice.points[size_t(t[a])], nearest[size_t(t[a])], lattice.points[size_t(t[b])], nearest[size_t(t[b])]))
                {
                    const int from = side[b];
                    for (int& v : side)
                        if (v == from)
                            v = side[a];
                }
        for (int k = 0; k < 4; ++k)
            if (std::find(side.begin(), side.end(), k) != side.end())
            {
                Copy c{t, {}};
                for (size_t n = 0; n < 4; ++n)
                    c.real[n] = side[n] == k;
                copies.push_back(c);
            }
    }
    // Copies that share a real node are one piece of material there, so they share all their common corners.
    std::vector<int> parent(copies.size() * 4);
    std::iota(parent.begin(), parent.end(), 0);
    const auto root = [&](int i) {
        while (parent[size_t(i)] != i)
            i = parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
        return i;
    };
    std::vector<std::vector<int>> around(lattice.points.size());
    for (size_t c = 0; c < copies.size(); ++c)
        for (size_t n = 0; n < 4; ++n)
            if (copies[c].real[n])
                around[size_t(copies[c].nodes[n])].push_back(int(c));
    for (const std::vector<int>& ring : around)
    {
        std::map<int, int> corner;
        for (int c : ring)
            for (int n = 0; n < 4; ++n)
            {
                const auto [at, fresh] = corner.try_emplace(copies[size_t(c)].nodes[size_t(n)], c * 4 + n);
                if (!fresh)
                    parent[size_t(root(c * 4 + n))] = root(at->second);
            }
    }
    nedo::TetLattice out;
    std::vector<int> id(parent.size(), -1), owner, tetHome;
    for (size_t c = 0; c < copies.size(); ++c)
    {
        const Copy& copy = copies[c];
        const int homeNode = copy.nodes[size_t(std::find(copy.real.begin(), copy.real.end(), true) - copy.real.begin())];
        const int home = nearest[size_t(homeNode)];
        std::array<int, 4> t{};
        for (size_t n = 0; n < 4; ++n)
        {
            int& at = id[size_t(root(int(c * 4 + n)))];
            if (at < 0)
            {
                at = int(out.points.size());
                out.points.push_back(lattice.points[size_t(copy.nodes[n])]);
                owner.push_back(~home);
            }
            if (copy.real[n])
                owner[size_t(at)] = nearest[size_t(copy.nodes[n])];
            t[n] = at;
        }
        out.tets.push_back(t);
        tetHome.push_back(homeNode);
    }
    // Embed each point in the tet it is most inside, on its own side.
    out.pointTet.assign(points.size(), 0);
    out.pointWeights.assign(points.size(), glm::vec4(1.f, 0.f, 0.f, 0.f));
    std::vector<float> best(points.size(), -std::numeric_limits<float>::infinity());
    for (size_t n = 0; n < out.tets.size(); ++n)
    {
        const auto& t = out.tets[n];
        const glm::vec3 p0 = out.points[size_t(t[0])];
        const glm::mat3 inv = glm::inverse(glm::mat3(out.points[size_t(t[1])] - p0, out.points[size_t(t[2])] - p0, out.points[size_t(t[3])] - p0));
        for (size_t p = 0; p < points.size(); ++p)
        {
            const glm::vec3 b = inv * (points[p] - p0);
            const glm::vec4 w(1.f - b.x - b.y - b.z, b);
            const float inside = std::min({w.x, w.y, w.z, w.w});
            const int home = tetHome[n];
            if (inside <= best[p] || inside < -2.f || bridges(points[p], int(p), lattice.points[size_t(home)], nearest[size_t(home)]))
                continue;
            best[p] = inside;
            out.pointTet[p] = int(n);
            out.pointWeights[p] = w;
        }
    }
    lattice = std::move(out);
    return owner;
}

/** Joint weights for each lattice node, blended from the part's nearest points at rest on its own side of any gap. */
std::vector<JointWeights> latticeWeights(const scene::WeightTable& table, const std::vector<int>& points, const std::vector<glm::vec3>& rest,
                                         const std::vector<glm::vec3>& nodes, const std::vector<int>& owner, const nedo::DistanceGrid& sdf)
{
    std::vector<JointWeights> out(nodes.size());
    tbb::parallel_for(size_t(0), nodes.size(), [&](size_t i) {
        // A node in the open, or standing in for one across a gap, moves as the skin it belongs to.
        const int skin = owner[i] < 0 ? ~owner[i] : owner[i];
        const bool inside = owner[i] >= 0 && sdf.sample(nodes[i]) < 0.f;
        const std::vector<std::pair<float, int>> d = inside ? ownPoints(sdf, rest, nodes[i], 4) : std::vector<std::pair<float, int>>{{1.f, skin}};
        float sum = 0.f;
        for (const auto& [distance, p] : d)
            for (const auto& [joint, w] : table.points[size_t(points[size_t(p)])])
            {
                const float add = w / std::max(distance, 1e-5f);
                auto at = std::find_if(out[i].begin(), out[i].end(), [&](const auto& e) { return e.first == joint; });
                if (at == out[i].end())
                    out[i].push_back({joint, add});
                else
                    at->second += add;
                sum += add;
            }
        for (auto& e : out[i])
            e.second /= std::max(sum, 1e-12f);
    });
    return out;
}

/**
 * The nodes that follow the joints exactly: those deeper than depth, and the centreline of parts too thin to have any
 * (fingers), where no neighbour is deeper.
 */
std::vector<char> coreNodes(const nedo::TetLattice& lattice, const std::vector<int>& owner, const nedo::DistanceGrid& sdf, float depth, float cell)
{
    // A stand-in node lies in empty space as far as its own side is concerned.
    std::vector<float> distance;
    for (size_t i = 0; i < lattice.points.size(); ++i)
        distance.push_back(owner[i] < 0 ? cell : sdf.sample(lattice.points[i]));
    std::vector<float> deepest = distance;
    for (const auto& t : lattice.tets)
        for (int a : t)
            for (int b : t)
                deepest[size_t(a)] = std::min(deepest[size_t(a)], distance[size_t(b)]);
    std::vector<char> core;
    for (size_t i = 0; i < distance.size(); ++i)
        core.push_back(distance[i] < -depth || (distance[i] < -0.25f * cell && distance[i] <= deepest[i] + 0.15f * cell));
    return core;
}

/** One closed shell of the mesh with its own lattice, so shells that only sit near each other aren't glued together. */
struct SoftPart
{
    std::vector<int> points; // mesh point ids
    nedo::TetLattice lattice;
    std::vector<JointWeights> weights; // per lattice node
    std::unique_ptr<nedo::FleshSettle> flesh;
};

/** An open point (a belt, a hair card) that moves with the soft point under it at rest. */
struct Rider
{
    int point = -1;
    int carrier = -1;
};

/** Connected shells as mesh point ids and triangles, and whether each is closed. */
struct Shell
{
    std::vector<int> points;
    std::vector<std::array<int, 3>> tris; // indices into points
    bool closed = true;
};

std::vector<Shell> shellsOf(const std::vector<std::array<int, 3>>& tris, size_t pointCount)
{
    std::vector<int> parent(pointCount);
    std::iota(parent.begin(), parent.end(), 0);
    const auto root = [&](int i) {
        while (parent[size_t(i)] != i)
            i = parent[size_t(i)] = parent[size_t(parent[size_t(i)])];
        return i;
    };
    std::map<std::pair<int, int>, int> edges;
    for (const auto& t : tris)
        for (int k = 0; k < 3; ++k)
        {
            const int a = t[size_t(k)], b = t[size_t((k + 1) % 3)];
            parent[size_t(root(a))] = root(b);
            ++edges[{std::min(a, b), std::max(a, b)}];
        }
    std::vector<int> shellOf(pointCount, -1), local(pointCount, -1);
    std::vector<Shell> out;
    for (const auto& t : tris)
    {
        int& shell = shellOf[size_t(root(t[0]))];
        if (shell < 0)
        {
            shell = int(out.size());
            out.emplace_back();
        }
        Shell& s = out[size_t(shell)];
        std::array<int, 3> l{};
        for (size_t k = 0; k < 3; ++k)
        {
            int& at = local[size_t(t[k])];
            if (at < 0)
            {
                at = int(s.points.size());
                s.points.push_back(t[k]);
            }
            l[k] = at;
        }
        s.tris.push_back(l);
    }
    for (const auto& [edge, uses] : edges)
        if (uses == 1)
            out[size_t(shellOf[size_t(root(edge.first))])].closed = false;
    return out;
}

/**
 * A soft-body solve of the mesh over frames [start, end]. Each closed shell fills with a lattice of tets whose nodes
 * follow the joints. The core (deeper than depth inside the surface, or the centreline of thinner parts) is held there, while the rest settles
 * elastically, so flesh keeps its volume and bulges where joints fold. What the settling moved is added to the
 * posed surface, so parts that stay rigid keep their exact shape however coarse the lattice is. Open shells move with
 * the soft surface under them. Frames are unrelated poses, so each settles from its own skinned lattice. Baked as a
 * meshCache on top of the stack.
 */
NodeId bakeSoftBodyPoses(Graph& g, NodeId mesh, NodeId skin, int64_t start, int64_t end, double fps, double depthCm, int settle, double cellCm,
                         const std::vector<std::string>& skip)
{
    constexpr int kSettleSweeps = 20;
    auto worldPoints = [&](double frame) {
        g.setTime(frame / fps);
        g.evaluate();
        const scene::Node* n = g.node(mesh);
        const scene::MeshPtr& m = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        const glm::dmat4& w = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
        std::vector<glm::vec3> pts(m ? m->pointCapacity() : 0);
        for (size_t i = 0; i < pts.size(); ++i)
            pts[i] = glm::vec3(glm::dvec3(w * glm::dvec4(m->position(geo::Index(i)), 1.0)) / 100.0);
        return pts;
    };
    const double saved = g.time();
    const std::vector<glm::vec3> rest = worldPoints(double(start));
    std::vector<glm::dmat4> fromRest = jointMatrices(g, mesh, skin);
    for (glm::dmat4& m : fromRest)
        m = glm::inverse(m);
    const scene::MeshPtr& m0 = g.node(mesh)->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
    std::vector<std::array<int, 3>> tris;
    for (geo::Index f = 0; f < m0->faceCapacity(); ++f)
    {
        if (!m0->faceValid(f))
            continue;
        const std::vector<geo::Index> c = m0->faceCorners(f);
        for (size_t k = 1; k + 1 < c.size(); ++k)
            tris.push_back({int(m0->cornerPoint(c[0])), int(m0->cornerPoint(c[k])), int(m0->cornerPoint(c[k + 1]))});
    }
    const auto packed = g.node(skin)->as<scene::DataPtr>(scene::SkinClusterNode::kWeights);
    const scene::WeightTable table = scene::WeightTable::from(dynamic_cast<const scene::SkinWeights*>(packed.get()), rest.size());

    // How much of each point's settling shows: none on the skipped joints and those below them.
    std::vector<char> skipped(fromRest.size(), 0);
    size_t matched = 0;
    for (const scene::skin::Influence& i : scene::skin::influences(g, skin))
        for (NodeId j = i.joint; j != scene::kNoNode; j = g.parent(j))
            if (std::find(skip.begin(), skip.end(), g.node(j)->name()) != skip.end() && i.index < skipped.size())
            {
                skipped[i.index] = 1;
                ++matched;
                break;
            }
    if (!skip.empty() && matched == 0)
        throw CommandError("exportMLDeformer: none of the skip joints is one the skin uses");
    std::vector<float> shows(rest.size(), 1.f);
    for (size_t p = 0; p < table.points.size(); ++p)
        for (const auto& [joint, w] : table.points[p])
            if (joint < skipped.size() && skipped[joint])
                shows[p] = std::max(0.f, shows[p] - w);

    std::vector<std::unique_ptr<SoftPart>> parts;
    std::vector<int> loose, carriers;
    for (Shell& shell : shellsOf(tris, rest.size()))
    {
        auto part = std::make_unique<SoftPart>();
        std::vector<glm::vec3> pts;
        glm::vec3 lo(1e30f), hi(-1e30f);
        for (int p : shell.points)
        {
            pts.push_back(rest[size_t(p)]);
            lo = glm::min(lo, pts.back());
            hi = glm::max(hi, pts.back());
        }
        std::vector<char> held;
        std::vector<int> owner;
        std::unique_ptr<SkinDistance> along;
        std::unique_ptr<nedo::DistanceGrid> sdf;
        bool soft = shell.closed;
        if (soft)
        {
            const float cell = cellCm > 0.0 ? float(cellCm / 100.0) : std::clamp(glm::length(hi - lo) / 40.f, 0.01f, 0.1f);
            part->lattice = nedo::TetLattice::fill(pts, shell.tris, cell);
            sdf = std::make_unique<nedo::DistanceGrid>(nedo::DistanceGrid::fromTriangles(pts, shell.tris, cell * 0.2f, cell * 2.f));
            along = std::make_unique<SkinDistance>(pts, shell.tris, cell * 2.f);
            owner = splitBridges(part->lattice, *sdf, pts, *along);
            held = coreNodes(part->lattice, owner, *sdf, float(depthCm / 100.0), cell);
            soft = std::find(held.begin(), held.end(), char(1)) != held.end();
        }
        if (!soft)
        {
            loose.insert(loose.end(), shell.points.begin(), shell.points.end());
            continue;
        }
        part->weights = latticeWeights(table, shell.points, pts, part->lattice.points, owner, *sdf);
        part->flesh = std::make_unique<nedo::FleshSettle>(part->lattice, std::move(held));
        part->points = std::move(shell.points);
        carriers.insert(carriers.end(), part->points.begin(), part->points.end());
        parts.push_back(std::move(part));
    }
    if (parts.empty())
        throw CommandError("exportMLDeformer: the mesh has no closed part thicker than depth for a soft-body solve");
    std::vector<Rider> riders;
    for (int p : loose)
        riders.push_back({p, *std::min_element(carriers.begin(), carriers.end(), [&](int a, int b) {
                              return glm::length(rest[size_t(a)] - rest[size_t(p)]) < glm::length(rest[size_t(b)] - rest[size_t(p)]);
                          })});

    auto samples = std::make_shared<scene::MeshCacheSamples>();
    for (int64_t f = start; f <= end; ++f)
    {
        std::vector<glm::vec3> posed = worldPoints(double(f));
        std::vector<glm::dmat4> joints = jointMatrices(g, mesh, skin);
        for (size_t j = 0; j < joints.size(); ++j)
            joints[j] = joints[j] * fromRest[j];
        std::vector<glm::vec3> moved(posed.size(), glm::vec3(0.f));
        tbb::parallel_for(size_t(0), parts.size(), [&](size_t n) {
            const SoftPart& part = *parts[n];
            std::vector<glm::vec3> skinned(part.lattice.points.size());
            for (size_t i = 0; i < skinned.size(); ++i)
            {
                const glm::dvec4 p(glm::dvec3(part.lattice.points[i]), 1.0);
                glm::dvec3 to(0.0);
                for (const auto& [j, w] : part.weights[i])
                    to += double(w) * glm::dvec3(joints[j] * p);
                skinned[i] = glm::vec3(to);
            }
            const std::vector<glm::vec3> before = part.lattice.embed(skinned);
            const std::vector<glm::vec3> after = part.lattice.embed(part.flesh->solve(skinned, settle * kSettleSweeps));
            for (size_t i = 0; i < part.points.size(); ++i)
                moved[size_t(part.points[i])] = after[i] - before[i];
        });
        for (const Rider& r : riders)
            moved[size_t(r.point)] = moved[size_t(r.carrier)];
        const glm::dmat4 inv = glm::inverse(g.node(mesh)->as<glm::dmat4>(scene::Transform::kWorldMatrix));
        std::vector<glm::dvec3> local(posed.size());
        for (size_t i = 0; i < posed.size(); ++i)
            local[i] = glm::dvec3(inv * glm::dvec4(glm::dvec3(posed[i] + shows[i] * moved[i]) * 100.0, 1.0));
        samples->add(double(f) / fps, local);
    }
    g.setTime(saved);
    g.evaluate();
    return scene::meshCache::create(g, mesh, samples, "SoftBodyPoses");
}
} // namespace

void registerMlDeformerCommands()
{
    using T = ArgType;
    ops::registerCommand({
        .name = "exportMLDeformer",
        .doc = "Training data for an Unreal ML Deformer. It uses a range-of-motion take (or the given take). The skinned mesh is a skeletal "
               "FBX (its non-linear skinning fitted to linear weights), with the take as an animation FBX and the full deformer stack over it "
               "as an Alembic geometry cache. When connected to Unreal it imports all three and creates the ML Deformer asset on them. "
               "You start the training in the ML Deformer editor. Returns {files, take, frames, assets}.",
        .positionalDoc = "mesh",
        .flags = {{"take", "", T::String, nullptr, "Take to train on. By default a new range-of-motion take is made."},
                  {"poses", "", T::Int, 400, "Random range-of-motion poses (with sweep poses first when sweep is on).", {}, {}, 0.0},
                  {"angle", "", T::Float, 45.0, "Degrees each joint turns either way in the range of motion.", {}, {}, 0.0, 180.0},
                  {"sweep", "", T::Bool, true, "Range of motion starts with one joint, one axis at a time."},
                  {"seed", "", T::Int, 1, "Seed of the random poses."},
                  {"folder", "fo", T::String, nullptr, "Where the files go. Relative paths are under the workspace. Default the Unreal cache folder."},
                  {"contentPath", "cp", T::String, nullptr, "Unreal folder for the assets, like /Game/Characters/Hero/MLDeformer."},
                  {"send", "", T::Bool, true, "Import into the connected Unreal editor and create the ML Deformer asset."},
                  {"save", "", T::Bool, true, "Save the Unreal assets afterwards."},
                  {"simulate", "sim", T::String, "none",
                   "none trains on the deformer stack as it is. softBody settles soft flesh over the skinning per pose, so the "
                   "cache carries the volume and the bulges at folded joints (baked as a meshCache on the mesh).",
                   {"none", "softBody"}},
                  {"stiffness", "", T::Float, 2e4, "No effect: flesh settles until nothing pulls on it, and stiffness cancels out of that.", {}, {}, 100.0},
                  {"depth", "", T::Float, 2.0, "With softBody: how far under the surface the flesh follows the skinning exactly, cm.", {}, {}, 0.0},
                  {"settle", "", T::Int, 3, "With softBody: how long each pose settles. Raise it if bulges look unfinished.", {}, {}, 1.0, 100.0},
                  {"cell", "", T::Float, 0.0, "With softBody: spacing of the simulated lattice, cm. 0 picks it per shell from its size.", {}, {}, 0.0},
                  {"skip", "", T::List, nullptr, "With softBody: joints whose skin, and that of the joints below them, stays as skinned, such as hands whose fingers touch."}},
        .undoable = true,
        .run = [](const Args& a) -> json {
            LILA_ZONE();

            Graph& g = Graph::current();
            auto objs = a.objects();
            if (objs.empty())
                throw CommandError("exportMLDeformer: give a skinned mesh");
            const NodeId skin = scene::skin::resolve(g, objs.back(), "exportMLDeformer");
            const NodeId mesh = scene::skin::meshOf(g, skin);
            const std::string name = g.node(mesh)->name();
            NodeId root = scene::kNoNode;
            for (const scene::skin::Influence& i : scene::skin::influences(g, skin))
                if (i.joint != scene::kNoNode && root == scene::kNoNode)
                {
                    root = i.joint;
                    while (g.parent(root) != scene::kNoNode && scene::rig::isJoint(*g.node(g.parent(root))))
                        root = g.parent(root);
                }
            if (root == scene::kNoNode)
                throw CommandError("exportMLDeformer: " + name + "'s skin has no joints");

            std::string take;
            int64_t start = 0, end = 0;
            const double fps = std::max(scene::anim::playback().fps, 1e-6);
            if (a.has("take"))
            {
                take = a.get<std::string>("take");
                NodeId t = scene::kNoNode;
                for (NodeId id : scene::anim::takes(g))
                    if (g.node(id)->name() == take)
                        t = id;
                if (t == scene::kNoNode)
                    throw CommandError("exportMLDeformer: no take named " + take);
                scene::anim::setActiveTake(g, t);
                start = int64_t(std::llround(g.node(t)->as<double>(scene::anim::TakeNode::kStart) * fps));
                end = int64_t(std::llround(g.node(t)->as<double>(scene::anim::TakeNode::kEnd) * fps));
            }
            else
            {
                json rom = ops::execute("rangeOfMotion", {{"args", {g.node(mesh)->path()}},
                                                          {"randomPoses", a.get<int>("poses")},
                                                          {"angle", a.get<double>("angle")},
                                                          {"sweep", a.get<bool>("sweep")},
                                                          {"seed", a.get<int>("seed")},
                                                          {"name", name + "_ROM"}});
                take = rom["take"].get<std::string>();
                start = rom["start"].get<int64_t>();
                end = rom["end"].get<int64_t>();
            }

            const fs::path folder = a.has("folder") ? resolveFolder(a.get<std::string>("folder")) : cacheDir() / "mldeformer" / name;
            fs::create_directories(folder);
            const fs::path meshFile = folder / (name + ".fbx"), animFile = folder / (name + "_" + take + ".fbx"),
                           cacheFile = folder / (name + "_" + take + ".abc");
            const std::string meshPath = g.node(mesh)->path(), rootPath = g.node(root)->path();
            ops::execute("exportFbx", {{"args", {meshFile.generic_string(), meshPath, rootPath}}, {"kind", "skeletal"}, {"animation", false}});
            // After the FBX, whose linear weights are fitted to the skinning alone.
            json simulated;
            if (a.get<std::string>("simulate") == "softBody")
            {
                std::vector<std::string> skip;
                if (a.has("skip"))
                    skip = a.get<std::vector<std::string>>("skip");
                const NodeId cache = bakeSoftBodyPoses(g, mesh, skin, start, end, fps, a.get<double>("depth"), a.get<int>("settle"),
                                                       a.get<double>("cell"), skip);
                simulated = g.node(cache)->name();
            }
            ops::execute("exportFbx", {{"args", {animFile.generic_string(), rootPath}},
                                       {"kind", "animation"},
                                       {"start", double(start)},
                                       {"end", double(end)},
                                       {"take", take}});
            ops::execute("exportAlembic", {{"args", {meshPath}}, {"path", cacheFile.generic_string()}, {"start", double(start)}, {"end", double(end)}});

            json out = {{"files", {meshFile.generic_string(), animFile.generic_string(), cacheFile.generic_string()}},
                        {"take", take},
                        {"frames", end - start + 1},
                        {"assets", json::object()}};
            if (!simulated.is_null())
                out["simulated"] = simulated;
            if (!a.get<bool>("send"))
                return out;
            if (!Link::get().connected())
            {
                log::warn("exportMLDeformer: not connected to Unreal, so it only wrote the training files to {}", folder.generic_string());
                out["sent"] = false;
                return out;
            }
            std::shared_ptr<RpcClient> client = Link::get().client();
            if (!client)
                throw CommandError("exportMLDeformer: not connected to Unreal");
            const std::string cp = a.has("contentPath") ? a.get<std::string>("contentPath") : "/Game/MLDeformer/" + name;
            const bool save = a.get<bool>("save");
            json warnings = json::array();
            const std::string skel = importInto(*client, meshFile, {{"contentPath", cp + "/SK_" + name}, {"kind", "skeletal"}, {"save", save}}, warnings,
                                            "SkeletalMesh");
            RpcResult info = client->call("assetInfo", {{"path", skel}});
            const std::string skeleton = info.ok ? info.result.value("skeleton", std::string()) : std::string();
            json animMapping = {{"contentPath", cp + "/A_" + name + "_" + take}, {"kind", "animation"}, {"save", save}};
            if (!skeleton.empty())
                animMapping["skeleton"] = skeleton;
            const std::string anim = importInto(*client, animFile, animMapping, warnings);
            const std::string cache = importInto(*client, cacheFile, {{"contentPath", cp + "/GC_" + name + "_" + take}, {"kind", "geometryCache"}, {"save", save}},
                                                 warnings);
            RpcResult made = client->call("createMLDeformer",
                                          {{"path", cp + "/MLD_" + name}, {"skeletalMesh", skel}, {"animSequence", anim}, {"geometryCache", cache}, {"save", save}},
                                          60000);
            if (!made.ok)
                throw CommandError("exportMLDeformer: creating the ML Deformer failed: " + made.error);
            out["assets"] = {{"skeletalMesh", skel}, {"animSequence", anim}, {"geometryCache", cache}, {"mlDeformer", made.result.value("asset", std::string())},
                             {"model", made.result.value("model", std::string())}};
            out["warnings"] = warnings;
            out["sent"] = true;
            return out;
        },
    });
}
} // namespace lila::link
